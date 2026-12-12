// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

// =============================================================================
// live_receiver - m110_app_decode's live mode: the shipped receive path from a
// WAV, the tool playing the host (live_receiver.hpp). The order of work per
// block is the terminal's (ModemAudioService::process_audio,
// StreamingTurboWorker::decode_loop and the system tests' receive_harness),
// single-threaded and paced by the file.
// =============================================================================

#include "live_receiver.hpp"
#include "json_text.hpp"
#include "process_cpu_time.hpp"

#include "modem/common/types.hpp"
#include "modem/m110a/body_receive_stream.hpp"
#include "modem/m110a/body_waveform.hpp"
#include "modem/m110a/burst_completion.hpp"
#include "modem/m110a/burst_events.hpp"
#include "modem/m110a/receive_input_stage.hpp"
#include "modem/m110a/receive_prefix_fingerprint.hpp"
#include "modem/m110a/receive_rules.hpp"
#include "modem/m110a/serial_burst_capture.hpp"
#include "modem/m110a/streaming_burst_decoder.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace campaign_tools
{
namespace
{

using ::modem::common::BodyInterleave;
using ::modem::common::DataRate;
using ::modem::common::IQSample;
using ::modem::common::SampleSpan;
using ::modem::common::Status;
using ::modem::m110a::AudioRequest;
using ::modem::m110a::AudioRequestKind;
using ::modem::m110a::BeginReport;
using ::modem::m110a::BodyMode;
using ::modem::m110a::BodyReceiveBurstContext;
using ::modem::m110a::BodyReceiveBurstEnd;
using ::modem::m110a::BodyReceiveBurstTap;
using ::modem::m110a::BodyReceiveEvent;
using ::modem::m110a::BodyReceiveEventSink;
using ::modem::m110a::BodyReceiveEventType;
using ::modem::m110a::BodyReceiveFault;
using ::modem::m110a::BodyReceiveState;
using ::modem::m110a::BodyReceiveStream;
using ::modem::m110a::BodyReceiveStreamConfig;
using ::modem::m110a::BodyReceiveWorkspace;
using ::modem::m110a::BurstEnd;
using ::modem::m110a::BurstId;
using ::modem::m110a::BurstRoute;
using ::modem::m110a::BurstSnapshot;
using ::modem::m110a::CaptureWindow;
using ::modem::m110a::DecodeSink;
using ::modem::m110a::DualCounters;
using ::modem::m110a::HoldAction;
using ::modem::m110a::HoldRelease;
using ::modem::m110a::HostActions;
using ::modem::m110a::LaneId;
using ::modem::m110a::RouteLine;
using ::modem::m110a::RouteReport;
using ::modem::m110a::SecondPassOutcome;
using ::modem::m110a::SecondPassSkip;
using ::modem::m110a::SerialBurstAudioCapture;
using ::modem::m110a::StreamingBurstDecoder;
using ::modem::m110a::StreamingBurstDecoderOptions;
using ::modem::m110a::TurboWindowDecode;
using ::modem::m110a::WindowPlan;
using ::modem::m110a::WindowReport;

[[nodiscard]] const char* skip_name(SecondPassSkip skip) noexcept
{
    switch (skip)
    {
    case SecondPassSkip::none:
        return "none";
    case SecondPassSkip::off:
        return "off";
    case SecondPassSkip::route:
        return "route";
    case SecondPassSkip::strong:
        return "strong";
    case SecondPassSkip::gap:
        return "gap";
    case SecondPassSkip::no_agreement:
        return "no_agreement";
    case SecondPassSkip::streamed:
        return "streamed";
    case SecondPassSkip::truncated:
        return "truncated";
    case SecondPassSkip::prepare_failed:
        return "prepare_failed";
    case SecondPassSkip::decode_failed:
        return "decode_failed";
    }
    return "unknown";
}

// An agreement as counts, as the class reports it: agreeing over counted.
[[nodiscard]] double agreement_ratio(std::size_t agreeing, std::size_t counted) noexcept
{
    return counted == 0U ? 0.0 : static_cast<double>(agreeing) / static_cast<double>(counted);
}

// One delivered window's figures, for the record (the windows' agreements pooled make the
// windowed product's figure).
struct WindowFigure
{
    std::size_t agreeing{};
    std::size_t counted{};
    std::size_t emitted_blocks{};
};

// The host's cost of one completion: wall and CPU time around complete_audio, and the
// capture position when the request was first seen and when it was served.
struct CompletionCost
{
    bool measured{};
    double wall_ms{};
    double cpu_ms{};
    std::uint64_t requested_written{};
    std::uint64_t completed_written{};
};

// The host's block (audio_frames_per_block) and the second lane's end wait, as
// the worker has them.
constexpr std::size_t block_samples = 240U;
constexpr std::uint64_t sample_rate_hz = ::modem::m110a::body_audio_sample_rate_hz;
constexpr std::uint64_t blocks_per_second = sample_rate_hz / block_samples;
constexpr std::size_t history_symbols = 8192U;
constexpr std::size_t maximum_stream_symbols = 12U * 1000U * 1000U;
constexpr std::uint64_t shadow_end_samples = sample_rate_hz / 4U;
constexpr BurstId no_burst = 0U;
constexpr BurstId any_burst = 0xFFFFFFFFU;
constexpr std::uint64_t held_release_limit_samples = 240U * sample_rate_hz;

const char* interleave_name(BodyInterleave interleave) noexcept
{
    return interleave == BodyInterleave::long_block ? "long" : "short";
}

const char* fault_name(BodyReceiveFault fault) noexcept
{
    switch (fault)
    {
    case BodyReceiveFault::none:
        return "none";
    case BodyReceiveFault::data_overflow:
        return "data_overflow";
    case BodyReceiveFault::missing_eom:
        return "missing_eom";
    case BodyReceiveFault::loss_of_lock:
        return "loss_of_lock";
    case BodyReceiveFault::maximum_duration:
        return "maximum_duration";
    case BodyReceiveFault::stream_discontinuity:
        return "stream_discontinuity";
    case BodyReceiveFault::training_failure:
        return "training_failure";
    case BodyReceiveFault::new_preamble:
        return "new_preamble";
    case BodyReceiveFault::dcd_hold_timeout:
        return "dcd_hold_timeout";
    default:
        return "internal_error";
    }
}

const char* route_name(BurstRoute route) noexcept
{
    switch (route)
    {
    case BurstRoute::whole_block:
        return "whole_block";
    case BurstRoute::adaptive_payload:
        return "adaptive_payload";
    default:
        return "windowed";
    }
}

const char* line_name(RouteLine line) noexcept
{
    switch (line)
    {
    case RouteLine::dual_counters:
        return "dual_counters";
    case RouteLine::whole_block_audio_unavailable:
        return "whole_block_audio_unavailable";
    case RouteLine::whole_block_repair_unavailable:
        return "whole_block_repair_unavailable";
    case RouteLine::whole_block_decode_failed:
        return "whole_block_decode_failed";
    case RouteLine::whole_block_delivered:
        return "whole_block_delivered";
    case RouteLine::whole_block_probe_delivered:
        return "whole_block_probe_delivered";
    case RouteLine::gap_skipped:
        return "gap_skipped";
    case RouteLine::gap_capture_unavailable:
        return "gap_capture_unavailable";
    case RouteLine::gap_several_rejected:
        return "gap_several_rejected";
    case RouteLine::gap_single_rejected:
        return "gap_single_rejected";
    case RouteLine::gap_several_delivered:
        return "gap_several_delivered";
    case RouteLine::gap_single_delivered:
        return "gap_single_delivered";
    case RouteLine::gap_inconclusive:
        return "gap_inconclusive";
    case RouteLine::gap_75_several_unresolved:
        return "gap_75_several_unresolved";
    case RouteLine::gap_75_phase_unresolved:
        return "gap_75_phase_unresolved";
    case RouteLine::gap_75_replay_conflicts:
        return "gap_75_replay_conflicts";
    case RouteLine::gap_75_several_delivered:
        return "gap_75_several_delivered";
    case RouteLine::gap_75_single_delivered:
        return "gap_75_single_delivered";
    case RouteLine::gap_75_inconclusive:
        return "gap_75_inconclusive";
    case RouteLine::watch_started:
        return "watch_started";
    case RouteLine::watch_limit:
        return "watch_limit";
    case RouteLine::repair_begins:
        return "repair_begins";
    default:
        return "unknown";
    }
}

// The receiver's static workspace, the host reference profile (as
// m110_app_decode's whole-burst mode and the terminal size it).
struct ReceiverStorage
{
    std::vector<IQSample> half_symbol_ring = std::vector<IQSample>(32768U);
    std::vector<IQSample> training_half_symbols = std::vector<IQSample>(2U * BodyReceiveStream::maximum_training_symbols);
    std::vector<IQSample> symbol_scratch = std::vector<IQSample>(16384U);
    std::vector<std::uint8_t> expected_tribits = std::vector<std::uint8_t>(BodyReceiveStream::maximum_training_symbols);
    std::vector<IQSample> frame_window = std::vector<IQSample>(160U);
    std::vector<IQSample> equalized_scratch = std::vector<IQSample>(64U);
    std::vector<std::int8_t> metric_bank = std::vector<std::int8_t>(2U * 23040U);
    std::vector<std::uint64_t> viterbi_window = std::vector<std::uint64_t>(::modem::common::StreamingViterbiK7::default_traceback_depth);

    [[nodiscard]] BodyReceiveWorkspace view() noexcept
    {
        BodyReceiveWorkspace workspace{};
        workspace.half_symbol_ring = half_symbol_ring;
        workspace.training_half_symbols = training_half_symbols;
        workspace.symbol_scratch = symbol_scratch;
        workspace.expected_tribits = expected_tribits;
        workspace.frame_window = frame_window;
        workspace.equalized_scratch = equalized_scratch;
        workspace.metric_bank = metric_bank;
        workspace.viterbi_window = viterbi_window;
        return workspace;
    }
};

// The host's receive profile (receive_profile.cpp: host_receive_options +
// apply_turbo_receive_profile, as ModemReceiveStream::initialize maps it onto
// the core).
BodyReceiveStreamConfig primary_config(const LiveReceiverOptions& options) noexcept
{
    BodyReceiveStreamConfig config{};
    config.seed_channel_estimate = true;
    config.anchor_minimum_path_delay_symbols = 3U;
    config.loss_of_lock_frames = 1000000U;
    config.maximum_payload_octets = options.maximum_payload_octets;
    config.dcd_hold_equivalent_octets = options.dcd_hold_equivalent_octets;
    config.eom_maximum_bit_errors_uncoded = options.whole_block_4800 ? 2U : 0U;
    config.preamble_callback_budget_cycles = 0U;
    config.timing_track_enabled = true;
    config.release_on_new_preamble = true;
    config.decode_payload = true;
    if (options.group_error >= 0.0F)
    {
        config.loss_of_lock_group_error = options.group_error;
    }
    if (options.group_margin >= -1.0F)
    {
        config.loss_of_lock_group_margin = options.group_margin;
    }
    return config;
}

// The second receiver's (second_receive_options): the type-1 timing loop, no
// new-preamble release (the primary owns the burst's end), no FEC of its own.
BodyReceiveStreamConfig second_config(BodyReceiveStreamConfig primary) noexcept
{
    primary.timing_track_enabled = false;
    primary.release_on_new_preamble = false;
    // Its own DFE and Viterbi path on the PC (SME 2026-10-31, 224600Z): its EOM bounds the
    // burst where the windows run past it, and its payload is a candidate of the selection.
    primary.decode_payload = true;
    return primary;
}

// What the host keeps of a burst for its report.
struct GapRecord
{
    bool reported{};
    std::uint64_t sample{};
    std::uint32_t report_frames{};
    bool relocked{};
    int missing_half_symbols{};
    bool validated{};
};

struct BurstRecord
{
    BurstId sequence{};
    std::size_t index{};
    BodyMode mode{};
    std::uint64_t begin_sample{};
    std::uint64_t begin_block{};
    BurstRoute route{BurstRoute::windowed};
    bool armed{};
    bool paired{};
    std::vector<std::uint8_t> octets;
    std::vector<std::uint8_t> adaptive_octets; // the receiver's own (75 bps) octets, part of octets
    std::optional<std::uint64_t> dcd_block{};
    std::optional<std::uint64_t> no_dcd_block{};
    bool ended{};
    BodyReceiveFault end_reason{BodyReceiveFault::none};
    bool stream_eom{};
    std::size_t blocks{};
    std::size_t locked_blocks{};
    std::uint64_t message_bits{};
    bool message_ended{}; // the windows read the EOM
    bool selected{};
    bool whole_burst_chosen{};
    double windowed_figure{};
    double whole_figure{};
    std::size_t windowed_octets{};
    std::size_t whole_octets{};
    bool repair_delivered{};
    bool repair_gave_up{};
    std::size_t repair_fill{};
    std::vector<std::string> lines;
    std::vector<GapRecord> gaps;
    // The two-lane selection (lane_selection.hpp) and the candidates it left unresolved,
    // offered after the product (counted by hash and size; the product is what reached
    // the octets above).
    ::modem::m110a::LaneSelection lanes{};
    std::uint32_t lanes_screen_us{}; // the screen's wall time at the windows' end, the whole decodes' over each lane, and the passes' (D5)
    std::uint32_t lanes_whole_us{};
    std::uint32_t lanes_pass_us{};
    std::uint32_t stream_payload_us{}; // the second receiver's processing time over the burst (decode_payload on)
    struct Alternate
    {
        std::size_t candidate{};
        std::size_t octets{};
        std::uint64_t hash{};
        std::vector<std::uint8_t> bytes;        // in the clear, as the delivered payload_hex is: the scoring tool reads them
        ::modem::m110a::AlternateLabel label{}; // what the candidate is (the monitor's sidecar says the same)
    };
    std::vector<Alternate> alternates;
    float timing_rate_ppm{};
    int timing_rate_mode{};
    std::size_t late_octets{};
    DualCounters dual{};
    bool closed{};
    // The second pass ( phase 3): the class's outcome, whether a begin
    // dropped it, each delivered window's figures, and the selection's and the pass's cost.
    SecondPassOutcome second_pass{};
    bool second_pass_dropped{}; // always false since D9: a begin hands the burst to a job
    std::vector<WindowFigure> windows;
    CompletionCost selection_cost{};
    CompletionCost second_pass_cost{};
    // The completion job (two-lane D9): the burst's end in capture samples, whether the job
    // was queued (cut short at the next burst's begin when its windows were not done), its
    // first delivery's capture position (the delay from the end, in audio time), whether
    // the deadline delivered main's product, the jobs waiting ahead of it when it was
    // posted, and the job's run cost.
    std::uint64_t end_sample{};      // the primary's end
    std::uint64_t end_last_sample{}; // the last lane's end (the second lane's own after the primary's loss of lock)
    bool completion_queued{};
    bool completion_cut_short{};
    bool completion_first_delivered{};
    std::uint64_t completion_first_delivery_sample{};
    bool completion_deadline_hit{};
    const char* completion_first_delivery{"none"}; // how the first delivery was claimed: job, deadline or stop (the monitor's sidecar)
    std::size_t completion_jobs_waiting{};
    CompletionCost completion_cost{};
};

// One command of a lane's tap, in arrival order (the worker's Command).
enum class CommandKind : std::uint8_t
{
    symbol,
    begin,
    block,
    input_gain,
    capture_gap,
    capture_relock,
    end,
    payload // a receiver's own decoded octets, a chunk per command: the second's
            // (decode_payload), and the primary's held 75 bps burst ()
};

struct Command
{
    CommandKind kind{CommandKind::symbol};
    std::uint64_t index{};
    std::array<std::uint8_t, BodyReceiveEvent::payload_capacity> payload{};
    std::size_t payload_size{};
    IQSample early{};
    IQSample on_time{};
    float gain_factor{};
    std::uint64_t sample{};
    std::uint32_t estimated_missing_frames{};
    int missing_half_symbols{};
    bool validate_gap{};
    std::size_t adaptive_prefix_octets{};
    std::uint64_t adaptive_prefix_fingerprint{};
    BodyReceiveFault reason{BodyReceiveFault::none};
    bool eom{};
    std::uint64_t message_bits{};
    std::size_t locked_blocks{};
    BurstId burst{};
    BurstSnapshot snapshot{};
};

// The audio clock in samples heard, with no wall clock: a wait is over once its
// samples have been heard, or once the capture and its tail are over (the
// host's "audio stopped").
class SampleClock
{
public:
    struct Wait
    {
        std::uint64_t until{};
    };

    void heard(std::uint64_t samples) noexcept { mHeard += samples; }
    void stop() noexcept { mStopped = true; }
    [[nodiscard]] Wait wait_for(std::uint64_t samples) const noexcept { return Wait{mHeard + samples}; }
    [[nodiscard]] bool over(Wait wait) const noexcept { return mHeard >= wait.until || mStopped; }

private:
    std::uint64_t mHeard{};
    bool mStopped{};
};

class LiveHost;

// The tap of one receiver: every hook becomes a command for the decode side.
class LaneTap final : public BodyReceiveBurstTap
{
public:
    LaneTap(LiveHost& host, LaneId lane) noexcept : mHost(host), mLane(lane) {}
    void on_symbol(std::uint64_t symbol_index, IQSample early, IQSample on_time) noexcept override;
    void on_input_gain(std::uint64_t first_symbol_index, float factor) noexcept override;
    void on_burst_begin(const BodyReceiveBurstContext& burst) noexcept override;
    void on_block_complete(std::size_t block_index) noexcept override;
    void on_capture_gap(std::uint64_t symbol_index, std::uint32_t estimated_missing_frames) noexcept override;
    void on_capture_relock(std::uint64_t symbol_index, int missing_half_symbols) noexcept override;
    void on_burst_ended(const BodyReceiveBurstEnd& end) noexcept override;

private:
    LiveHost& mHost;
    LaneId mLane;
};

// The second receiver's events never reach the DTE: its decoded octets go to the decode
// thread as payload commands, in order with its tap's commands (the same audio thread).
class SecondSink final : public BodyReceiveEventSink
{
public:
    explicit SecondSink(std::vector<Command>& commands) : mCommands(commands) {}
    [[nodiscard]] Status on_event(const BodyReceiveEvent& event) noexcept override
    {
        if (event.type == BodyReceiveEventType::decoded_data && event.size != 0U)
        {
            Command command{};
            command.kind = CommandKind::payload;
            command.payload_size = std::min(event.size, event.payload.size());
            std::copy_n(event.payload.begin(), command.payload_size, command.payload.begin());
            mCommands.push_back(command);
        }
        return Status::success();
    }

private:
    std::vector<Command>& mCommands;
};

class LiveHost final : public BodyReceiveEventSink, public DecodeSink
{
public:
    LiveHost(const LiveReceiverOptions& options, std::FILE* out) : mOptions(options), mOut(out), mPrimaryTap(*this, LaneId::primary), mSecondTap(*this, LaneId::second) {}

    [[nodiscard]] bool start()
    {
        const auto capacity = mOptions.capture_seconds * static_cast<std::size_t>(sample_rate_hz);
        if (!mCapture.configure(mOptions.whole_block_4800 ? capacity : capacity).is_ok())
        {
            std::fprintf(stderr, "the capture ring did not configure\n");
            return false;
        }
        StreamingBurstDecoderOptions decoder_options{};
        decoder_options.capture_enabled = mCapture.enabled();
        decoder_options.capture_capacity_samples = mCapture.capacity();
        decoder_options.history_symbols = history_symbols;
        decoder_options.maximum_stream_symbols = maximum_stream_symbols;
        decoder_options.second_pass = mOptions.second_pass;
        decoder_options.lane_selection_options.deliver_all = mOptions.deliver_all;
        decoder_options.lane_selection_options.figure = mOptions.lanes_figure == "pass"    ? ::modem::m110a::LaneScreenFigure::pass_stream
                                                        : mOptions.lanes_figure == "probe" ? ::modem::m110a::LaneScreenFigure::probe_fit_stream
                                                                                           : ::modem::m110a::LaneScreenFigure::best_stream;
        // The completion job's deadline (two-lane D9), in audio time after the burst's end.
        decoder_options.completion_deadline_samples = static_cast<std::uint64_t>(mOptions.completion_deadline_seconds * static_cast<double>(sample_rate_hz));
        // The lanes' passes decode the clock-corrected capture with the second receiver's held
        // stream feeding one turbo window (the offline path, core lane_stream_pass.hpp).
        decoder_options.pass_stream = second_config(primary_config(mOptions));
        mDecoder.emplace(static_cast<DecodeSink&>(*this), decoder_options);
        if (!mOptions.completion_inline)
        {
            mCompletionThread = std::thread{[this] { completion_loop(); }};
        }

        // The input stage ahead of the ring and both receivers ( phase 1,
        // : the band-limiting pre-filter always, the canceller as the option says): one
        // conditioned stream, one coordinate system.
        ::modem::m110a::ReceiveInputSettings stage_settings{};
        stage_settings.cw_cancel = mOptions.cw_cancel;
        mStage.configure(stage_settings, block_samples); // the stage keeps the host grid

        const auto primary = primary_config(mOptions);
        mPrimary.set_burst_tap(&mPrimaryTap);
        if (!mPrimary.initialize(primary, mPrimaryStorage.view()).is_ok())
        {
            std::fprintf(stderr, "the primary receiver did not initialize\n");
            return false;
        }
        if (mOptions.second_receiver)
        {
            mSecond = std::make_unique<BodyReceiveStream>();
            mSecond->set_burst_tap(&mSecondTap);
            if (!mSecond->initialize(second_config(primary), mSecondStorage.view()).is_ok())
            {
                std::fprintf(stderr, "the second receiver did not initialize\n");
                return false;
            }
        }
        return true;
    }

    // ---- the audio thread's order of work per block ----

    void announce_gap(std::uint32_t report_frames) noexcept
    {
        // reported_capture_gap (platform/capture_timeline.hpp): the frames as the
        // position evidence and the timing evidence both. The stage hands the gap back
        // where the conditioned stream reaches it; the receivers hear it then.
        mStage.announce_capture_gap(report_frames, report_frames);
        ++mGapsAnnounced;
    }

    void play_block(SampleSpan raw)
    {
        // The input stage first: the ring and both receivers take the conditioned block,
        // and a device event comes back due at its place in it (before the whole block
        // with nothing enabled, as before).
        const auto conditioned = mStage.process(raw);
        std::size_t fed = 0U;
        for (const auto& event : mStage.due_events())
        {
            if (event.offset > fed)
            {
                play_conditioned(conditioned.subspan(fed, event.offset - fed));
                fed = event.offset;
            }
            if (event.kind == ::modem::m110a::ReceiveInputEvent::Kind::capture_gap)
            {
                mPrimary.notify_capture_gap(event.report_frames, event.lower_bound_frames);
                if (mSecond)
                {
                    mSecond->notify_capture_gap(event.report_frames, event.lower_bound_frames);
                }
            }
            else
            {
                mPrimary.notify_discontinuity();
                if (mSecond)
                {
                    mSecond->notify_discontinuity();
                }
            }
        }
        if (fed < conditioned.size())
        {
            play_conditioned(conditioned.subspan(fed));
        }
    }

    void play_conditioned(SampleSpan block)
    {
        if (block.empty())
        {
            return; // the stage holds its first 0.75 s back
        }
        // The worker's service point: the audio heard, the capture ring, the
        // finished octets to the DTE.
        pace_while_jobs_run(block.size());
        mClock.heard(block.size());
        mCapture.push(block);
        drain_to_dte();

        // The primary receiver, as ModemReceiveStream::process_block wraps the
        // core: the release the worker asked for, the held NO DCD, then the block
        // and its events.
        consume_release_request();
        age_held_release(block.size());
        if (!mPrimary.process_audio_block(block, *this).is_ok())
        {
            mStatus = std::unexpected{"the primary receiver failed on block " + std::to_string(mBlocks)};
            return;
        }
        const bool primary_open = mPrimary.state() != BodyReceiveState::search;

        if (mSecond)
        {
            consume_second_release_request();
            const auto second_started = std::chrono::steady_clock::now();
            static_cast<void>(mSecond->process_audio_block(block, mDropSink)); // a failure leaves the primary running alone
            mSecondStreamNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - second_started).count());
            follow_primary(primary_open, block.size());
        }

        // The decode thread, run until it is idle: the harness's wait_until_idle.
        run_until_idle();
        close_finished_bursts();
        ++mBlocks;
    }

    // The capture and its tail are over: the host's waits end as its audio clock
    // would end them.
    void finish()
    {
        mClock.stop();
        run_until_idle();
        // The completion jobs still running or queued finish (the capture is over, so no
        // deadline falls now); then the thread stops and whatever is left goes out as it is.
        for (unsigned waited = 0U; mDecoder && mDecoder->jobs_outstanding() != 0U && waited < 600U; ++waited)
        {
            if (!pass())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
            }
        }
        stop_completion_thread();
        if (mDecoder)
        {
            mClaimKind = "stop";
            mDeadlineHits += static_cast<std::uint32_t>(mDecoder->finish_jobs_now());
            mClaimKind = "job";
            settle_dte();
            mHeld.clear(); // the stop leaves no NO DCD held (the terminal's clear_receiver_release_holds)
            settle_dte();
            if (!mCompletionQueue.empty() || !mOctetQueue.empty())
            {
                // Octets the DTE never took: the records would be short of them, so the run fails.
                mStatus = std::unexpected{"the finish left " + std::to_string(mCompletionQueue.size() + mOctetQueue.size()) + " chunk(s) that never reached the DTE"};
            }
        }
        for (auto& burst : mBursts)
        {
            if (!burst.closed)
            {
                close_burst(burst, false);
            }
        }
    }

    // Quiet: the receiver back in search, nothing reaching the DTE for quiet_blocks, and no
    // completion job outstanding (its delivery is activity still to come; the tail's limit bounds it).
    [[nodiscard]] bool quiet_for(std::uint64_t quiet_blocks) const noexcept
    {
        return mPrimary.state() == BodyReceiveState::search && mBlocks > mLastActivityBlock + quiet_blocks && (!mDecoder || mDecoder->jobs_outstanding() == 0U);
    }
    // The host owns the diagnostic until its next failure or destruction.
    [[nodiscard]] const std::expected<void, std::string>& status() const noexcept { return mStatus; }
    [[nodiscard]] std::uint64_t blocks() const noexcept { return mBlocks; }
    [[nodiscard]] bool stop_requested() const noexcept { return mStop; }
    [[nodiscard]] const ::modem::m110a::BodyReceiveCounters& primary_counters() const noexcept { return mPrimary.counters(); }

    [[nodiscard]] LiveReceiverSummary summary() const noexcept
    {
        LiveReceiverSummary summary{};
        summary.bursts = mBursts.size();
        summary.exact_payloads = mExactPayloads;
        summary.late_octets = mLateOctets;
        summary.blocks = mBlocks;
        if (mDecoder)
        {
            const auto counters = mDecoder->selection_counters();
            summary.second_pass_runs = counters.second_pass_runs;
            summary.second_pass_chosen = counters.second_pass_chosen;
            summary.second_pass_dropped = counters.second_pass_dropped;
            summary.second_pass_failed = counters.second_pass_failed;
            summary.completion_jobs = counters.completion_jobs;
            summary.completion_cut_short = counters.completion_cut_short;
            summary.completion_deadline_hits = counters.completion_deadline_hits;
            summary.completion_max_depth = std::max(counters.completion_max_depth, mMaxJobDepth);
        }
        summary.stage_delay_samples = mStage.delay_samples();
#if M110_CW_TONE_CANCELLER
        if (mStage.settings().cw_cancel)
        {
            summary.cw_births = mStage.canceller().births();
            summary.cw_refused = mStage.canceller().refusals();
            summary.cw_cancelled_samples = mStage.canceller().cancelled_samples();
            summary.cw_lines = cw_born_lines(mStage.canceller());
        }
#endif
        return summary;
    }

    // ---- the primary receiver's events (ModemReceiveStream::translate) ----

    [[nodiscard]] Status on_event(const BodyReceiveEvent& event) noexcept override
    {
        switch (event.type)
        {
        case BodyReceiveEventType::dcd_asserted:
            mAdaptiveOwnsCurrentBurst = event.mode.data_rate == DataRate::bps75;
            // With the second pass and the capture on, the class holds a 75 bps
            // burst's octets to its end for pass 2 ,
            // as the terminal's receiver asks its worker
            // (holds_adaptive_payload): they go to the class alone.
            mAdaptiveHeldByHost = mAdaptiveOwnsCurrentBurst && mOptions.second_pass && mCapture.enabled();
            mSuppressAdaptive75AfterGap = false;
            mLastCaptureGapEstimateFrames = 0U;
            mAdaptive75ForwardedOctets = 0U;
            mAdaptive75ForwardedFingerprint = ::modem::m110a::receive_prefix_fingerprint_seed;
            if (auto* burst = find_burst(mCurrentBurst); burst != nullptr)
            {
                burst->mode = event.mode;
            }
            if (mHeldReleaseValid && held(mHeldReleaseSequence))
            {
                // The previous burst's NO DCD is held for its completion job (D9): this
                // burst's DCD waits behind it, until that job's first delivery or its
                // deadline, as the terminal's receiver defers it.
                mDeferred.push_back(DeferredEvent{true, mCurrentBurst, BodyReceiveFault::none});
                return Status::success();
            }
            if (mHeldReleaseValid)
            {
                flush_held_release();
            }
            release_holds_before(mCurrentBurst);
            emit_dcd(mCurrentBurst);
            return Status::success();

        case BodyReceiveEventType::decoded_data:
        {
            if (mAdaptiveHeldByHost && event.size != 0U)
            {
                // A held 75 bps burst (): its octets to the class, in order
                // with the tap's commands, and nowhere else.
                Command command{};
                command.kind = CommandKind::payload;
                command.burst = mCurrentBurst;
                command.payload_size = std::min(event.size, event.payload.size());
                std::copy_n(event.payload.begin(), command.payload_size, command.payload.begin());
                mPrimaryCommands.push_back(command);
                return Status::success();
            }
            // The worker owns the DTE payload: the adaptive bytes are dropped, except
            // the 75 bps stream's, and those too once a validated 75 bps relock
            // withholds them.
            if (!mAdaptiveOwnsCurrentBurst || mSuppressAdaptive75AfterGap)
            {
                return Status::success();
            }
            const std::span<const std::uint8_t> octets{event.payload.data(), std::min(event.size, event.payload.size())};
            deliver(mCurrentBurst, octets, false);
            for (const auto octet : octets)
            {
                mAdaptive75ForwardedFingerprint = ::modem::m110a::extend_receive_prefix_fingerprint(mAdaptive75ForwardedFingerprint, octet);
            }
            mAdaptive75ForwardedOctets += octets.size();
            return Status::success();
        }

        case BodyReceiveEventType::dcd_released:
            if (!mDeferred.empty())
            {
                mDeferred.push_back(DeferredEvent{false, mCurrentBurst, event.fault}); // in order behind the deferred DCD
                return Status::success();
            }
            if (held(mCurrentBurst))
            {
                // A host decoder still owes this burst its payload: the NO DCD waits
                // for the data.
                mHeldRelease = event;
                mHeldReleaseSequence = mCurrentBurst;
                mHeldReleaseValid = true;
                mHeldReleaseSamples = 0U;
                return Status::success();
            }
            record_no_dcd(mCurrentBurst, event.fault);
            return Status::success();

        case BodyReceiveEventType::fault:
            if (auto* burst = find_burst(mCurrentBurst); burst != nullptr)
            {
                burst->end_reason = event.fault;
            }
            return Status::success();

        case BodyReceiveEventType::diagnostic:
            return Status::success();
        }
        return Status::success();
    }

    // ---- the decode sink (the worker's octets ring, drained on the audio
    // thread) ----

    [[nodiscard]] std::size_t octets(BurstId burst, std::span<const std::uint8_t> octets) noexcept override
    {
        mOctetQueue.push_back({burst, std::vector<std::uint8_t>(octets.begin(), octets.end()), false});
        return octets.size();
    }
    // A completion job's delivery (D9): its own queue, drained ahead of the live windows'.
    [[nodiscard]] std::size_t completion_octets(BurstId burst, std::span<const std::uint8_t> octets, bool first_chunk) noexcept override
    {
        mCompletionQueue.push_back({burst, std::vector<std::uint8_t>(octets.begin(), octets.end()), first_chunk});
        if (auto* record = find_burst(burst); first_chunk && record != nullptr)
        {
            record->completion_first_delivery = mClaimKind;
        }
        return octets.size();
    }
    [[nodiscard]] std::size_t alternate_octets(BurstId burst, std::span<const std::uint8_t> candidate, std::size_t index, const ::modem::m110a::AlternateLabel& label) noexcept override
    {
        if (auto* record = find_burst(burst); record != nullptr)
        {
            record->alternates.push_back({index, candidate.size(), ::modem::m110a::receive_prefix_fingerprint(candidate), std::vector<std::uint8_t>(candidate.begin(), candidate.end()), label});
            std::fprintf(mOut, "alternate_payload burst=%zu candidate=%zu octets=%zu hex=", record->index, index, candidate.size());
            for (const auto byte : candidate)
            {
                std::fprintf(mOut, "%02x", static_cast<unsigned>(byte));
            }
            std::fprintf(mOut, "\n");
        }
        return candidate.size();
    }
    // The class owes the burst nothing more: its second pass is decided, run or skipped.
    void burst_settled(BurstId burst) noexcept override
    {
        if (mDecoder && mDecoder->last_job() != nullptr && mDecoder->last_job()->burst() == burst)
        {
            return; // the job's records were kept at job_done
        }
        if (mDecoder && mDecoder->burst() == burst)
        {
            if (auto* record = find_burst(burst); record != nullptr)
            {
                record->second_pass = mDecoder->second_pass_outcome();
                record->lanes = mDecoder->lane_selection();
                record->lanes_screen_us = mDecoder->selection_counters().lanes_screen_microseconds;
                record->lanes_whole_us = mDecoder->selection_counters().lanes_whole_microseconds;
                record->lanes_pass_us = mDecoder->selection_counters().lanes_pass_microseconds;
            }
        }
    }

    // ---- the taps' commands ----

    void push_primary(const Command& command) { mPrimaryCommands.push_back(command); }
    void push_second(const Command& command) { mSecondCommands.push_back(command); }

    void tap_burst_begin(LaneId lane, const BodyReceiveBurstContext& burst)
    {
        const auto sample = mCapture.written();
        if (lane == LaneId::second)
        {
            mSecondStreamNs = 0U;
        }
        Command command{};
        command.kind = CommandKind::begin;
        command.sample = sample;
        if (lane == LaneId::primary)
        {
            // ModemReceiveStream assigns the sequence here, before the receiver's DCD
            // for the burst.
            mCurrentBurst = ++mBurstSequence;
            mNewestBurst = mCurrentBurst;
            mProducerSnapshot = ::modem::m110a::snapshot_burst(burst, sample, mOptions.whole_block_4800 && ::modem::m110a::whole_block_route(burst.mode.data_rate, mCapture.enabled()));
            mCaptureReportFrames = 0U;
            command.burst = mCurrentBurst;
            command.snapshot = mProducerSnapshot;
            if (mCapture.enabled())
            {
                const auto lead = SerialBurstAudioCapture::lead_samples(burst.mode.interleave);
                mCapture.hold(sample >= lead ? sample - lead : 0U);
            }
            BurstRecord record{};
            record.sequence = mCurrentBurst;
            record.index = mBursts.size();
            record.mode = burst.mode;
            record.begin_sample = sample;
            record.begin_block = mBlocks;
            mBursts.push_back(std::move(record));
            print_begin(mBursts.back(), burst);
            mPrimaryCommands.push_back(command);
        }
        else
        {
            command.snapshot = ::modem::m110a::snapshot_burst(burst, sample, false);
            mSecondCommands.push_back(command);
        }
    }

    void tap_capture_gap(std::uint64_t symbol_index, std::uint32_t estimated_missing_frames)
    {
        mLastCaptureGapEstimateFrames = estimated_missing_frames;
        mCaptureReportFrames = estimated_missing_frames;
        Command command{};
        command.kind = CommandKind::capture_gap;
        command.index = symbol_index;
        command.sample = mCapture.written();
        command.estimated_missing_frames = estimated_missing_frames;
        mPrimaryCommands.push_back(command);
        if (auto* burst = find_burst(mCurrentBurst); burst != nullptr)
        {
            burst->gaps.push_back(GapRecord{true, command.sample, estimated_missing_frames, false, 0, false});
        }
    }

    void tap_capture_relock(std::uint64_t symbol_index, int missing_half_symbols)
    {
        // ModemReceiveStream's guard on the 75 bps stream, then the worker's
        // validation decision (the core's rule) and its hold, set here before the
        // command, as on the audio thread.
        if (mAdaptiveOwnsCurrentBurst && ::modem::m110a::probe_step_exceeds_report(mLastCaptureGapEstimateFrames, missing_half_symbols))
        {
            mSuppressAdaptive75AfterGap = true;
        }
        Command command{};
        command.kind = CommandKind::capture_relock;
        command.index = symbol_index;
        command.sample = mCapture.written();
        command.missing_half_symbols = missing_half_symbols;
        command.adaptive_prefix_octets = mAdaptiveOwnsCurrentBurst ? mAdaptive75ForwardedOctets : 0U;
        command.adaptive_prefix_fingerprint = mAdaptiveOwnsCurrentBurst ? mAdaptive75ForwardedFingerprint : ::modem::m110a::receive_prefix_fingerprint_seed;
        command.validate_gap = ::modem::m110a::gap_validation_wanted(mProducerSnapshot.mode.data_rate, mCaptureReportFrames, missing_half_symbols, mCapture.enabled());
        if (command.validate_gap)
        {
            set_release_hold(mCurrentBurst, true);
        }
        mPrimaryCommands.push_back(command);
        if (auto* burst = find_burst(mCurrentBurst); burst != nullptr && !burst->gaps.empty())
        {
            burst->gaps.back().relocked = true;
            burst->gaps.back().missing_half_symbols = missing_half_symbols;
            burst->gaps.back().validated = command.validate_gap;
        }
    }

    void tap_burst_ended(LaneId lane, const BodyReceiveBurstEnd& end)
    {
        if (lane == LaneId::primary)
        {
            mPrimaryLastFault = end.reason; // the follower's tail rule reads it at the primary's close
        }
        else if (auto* burst = find_burst(mCurrentBurst); burst != nullptr)
        {
            burst->stream_payload_us = static_cast<std::uint32_t>(std::min<std::uint64_t>(mSecondStreamNs / 1000U, UINT32_MAX));
        }
        Command command{};
        command.kind = CommandKind::end;
        command.reason = end.reason;
        command.eom = end.eom_found;
        command.index = end.blocks_completed;
        command.message_bits = end.message_bits;
        command.locked_blocks = end.locked_blocks;
        command.sample = mCapture.written();
        if (lane == LaneId::primary)
        {
            mCapture.release();
            if (::modem::m110a::burst_end_holds_release(mProducerSnapshot.mode.data_rate, mAdaptiveHeldByHost))
            {
                set_release_hold(mCurrentBurst, true);
            }
            if (auto* burst = find_burst(mCurrentBurst); burst != nullptr)
            {
                burst->ended = true;
                burst->end_reason = end.reason;
                burst->stream_eom = end.eom_found;
                burst->blocks = end.blocks_completed;
                burst->locked_blocks = end.locked_blocks;
                burst->message_bits = end.message_bits;
                burst->timing_rate_ppm = mPrimary.frontend_timing_rate() / 20.0F * 1.0e6F;
                burst->timing_rate_mode = static_cast<int>(mPrimary.frontend_timing_rate_mode());
            }
            mPrimaryCommands.push_back(command);
        }
        else
        {
            mSecondCommands.push_back(command);
        }
    }

private:
    struct QueuedOctets
    {
        BurstId burst{};
        std::vector<std::uint8_t> octets;
        bool first{}; // a completion job's first delivery: the burst's NO DCD may go out after it
    };

    // An event deferred behind a held NO DCD: a DCD, or a NO DCD with its fault.
    struct DeferredEvent
    {
        bool dcd{};
        BurstId burst{};
        BodyReceiveFault fault{BodyReceiveFault::none};
    };

    // ---- the DTE side: the late rule, the holds, the release request ----

    // A chunk goes to the DTE once its burst's DCD is out and while its NO DCD is not: late
    // (dropped, counted) after the NO DCD; waiting (kept, the queue's order held) before the
    // DCD, which a held NO DCD of an earlier burst defers.
    enum class ChunkFate : std::uint8_t
    {
        deliver,
        late,
        wait
    };

    [[nodiscard]] ChunkFate chunk_fate(BurstId sequence) noexcept
    {
        const auto* burst = find_burst(sequence);
        if (burst != nullptr && burst->no_dcd_block.has_value())
        {
            return ChunkFate::late;
        }
        return sequence <= mNewestDcd ? ChunkFate::deliver : ChunkFate::wait;
    }

    void drain_queue(std::vector<QueuedOctets>& queue)
    {
        std::size_t taken = 0U;
        for (auto& chunk : queue)
        {
            const auto fate = chunk_fate(chunk.burst);
            if (fate == ChunkFate::wait)
            {
                break;
            }
            ++taken;
            if (fate == ChunkFate::late)
            {
                mLateOctets += chunk.octets.size();
                if (auto* burst = find_burst(chunk.burst); burst != nullptr)
                {
                    burst->late_octets += chunk.octets.size();
                }
                continue;
            }
            deliver(chunk.burst, chunk.octets, true);
            if (chunk.first)
            {
                mDeliveredFirst.push_back(chunk.burst);
                if (auto* burst = find_burst(chunk.burst); burst != nullptr && !burst->completion_first_delivered)
                {
                    burst->completion_first_delivered = true;
                    burst->completion_first_delivery_sample = mCapture.written();
                }
            }
        }
        queue.erase(queue.begin(), queue.begin() + ::modem::common::to_offset(taken));
    }

    void drain_to_dte()
    {
        drain_queue(mCompletionQueue); // the jobs' deliveries first: their bursts are the older ones
        drain_queue(mOctetQueue);
    }

    // The DTE's side to quiescence: a drain lifts a hold, the held NO DCD goes out, the next
    // burst's deferred DCD follows it, and that burst's chunks drain on the next round.
    void settle_dte()
    {
        for (std::size_t round = 0U; round < settle_rounds_limit; ++round)
        {
            const auto queued = mCompletionQueue.size() + mOctetQueue.size();
            const auto held = std::pair{mHeldReleaseValid, mHeldReleaseSequence};
            drain_to_dte();
            lift_delivered_holds();
            age_held_release(0U); // a NO DCD held for a job that finished after the audio: out now
            if (queued == mCompletionQueue.size() + mOctetQueue.size() && held == std::pair{mHeldReleaseValid, mHeldReleaseSequence})
            {
                return;
            }
        }
    }

    // A burst whose first delivery reached the DTE: its NO DCD may go out.
    void lift_delivered_holds()
    {
        for (const auto sequence : mDeliveredFirst)
        {
            set_release_hold(sequence, false);
        }
        mDeliveredFirst.clear();
    }

    void deliver(BurstId sequence, std::span<const std::uint8_t> octets, bool from_worker)
    {
        if (auto* burst = find_burst(sequence); burst != nullptr)
        {
            burst->octets.insert(burst->octets.end(), octets.begin(), octets.end());
            if (!from_worker)
            {
                burst->adaptive_octets.insert(burst->adaptive_octets.end(), octets.begin(), octets.end());
            }
        }
        mLastActivityBlock = mBlocks;
    }

    [[nodiscard]] bool held(BurstId burst) const noexcept { return std::ranges::find(mHeld, burst) != mHeld.end(); }
    void set_release_hold(BurstId burst, bool hold)
    {
        if (hold)
        {
            if (!held(burst))
            {
                mHeld.push_back(burst);
            }
        }
        else
        {
            std::erase(mHeld, burst);
        }
    }
    void release_holds_before(BurstId burst)
    {
        std::erase_if(mHeld, [burst](BurstId held_burst) { return held_burst < burst; });
    }
    void clear_release_holds() noexcept { mHeld.clear(); }

    void flush_held_release()
    {
        record_no_dcd(mHeldReleaseSequence, mHeldRelease.fault);
        mHeldReleaseValid = false;
        flush_deferred();
    }

    // The DTE sees a burst's DCD: from here its octets may go out, and an earlier burst's
    // are late.
    void emit_dcd(BurstId sequence)
    {
        mNewestDcd = sequence;
        if (auto* burst = find_burst(sequence); burst != nullptr)
        {
            burst->dcd_block = mBlocks;
        }
        mLastActivityBlock = mBlocks;
    }

    // The events deferred behind a held NO DCD, in order, once it went out: a DCD goes out;
    // a NO DCD of a burst held for its own job becomes the held one (the rest stay deferred).
    void flush_deferred()
    {
        while (!mDeferred.empty())
        {
            const auto deferred = mDeferred.front();
            mDeferred.pop_front();
            if (deferred.dcd)
            {
                release_holds_before(deferred.burst);
                emit_dcd(deferred.burst);
                continue;
            }
            if (held(deferred.burst))
            {
                mHeldRelease.fault = deferred.fault;
                mHeldReleaseSequence = deferred.burst;
                mHeldReleaseValid = true;
                mHeldReleaseSamples = 0U;
                return;
            }
            record_no_dcd(deferred.burst, deferred.fault);
        }
    }

    // The hold's limit, as the terminal's (StreamingTurboWorker::limit_new_job_holds): a
    // burst's own once its job is made, its last end past the primary's plus the deadline
    // and a margin; before that the second lane's tail limit plus the deadline and the
    // margin; without a deadline the capture ring's span as before.
    [[nodiscard]] std::uint64_t hold_limit_samples(BurstId burst) const noexcept
    {
        const auto own = std::ranges::find_if(mOwnHoldLimits, [burst](const auto& limit) { return limit.first == burst; });
        if (own != mOwnHoldLimits.end())
        {
            return own->second;
        }
        const auto deadline = mDecoder ? mDecoder->completion_deadline_samples() : 0U;
        return deadline != 0U ? mDecoder->second_tail_limit_samples() + deadline + hold_margin_samples : held_release_limit_samples;
    }

    // A new job's burst gets its own hold limit (the terminal's rule).
    void limit_new_job_holds()
    {
        if (mDecoder->completion_deadline_samples() == 0U)
        {
            return;
        }
        for (const auto& job : mDecoder->jobs())
        {
            if (mLimitedBurst != no_burst && job->burst() <= mLimitedBurst)
            {
                continue;
            }
            mLimitedBurst = job->burst();
            // From the primary's end to the job's own deadline (its last end plus the bound or the burst's length), and the margin.
            const auto to_deadline = job->deadline_sample() > job->end_primary_sample() ? job->deadline_sample() - job->end_primary_sample() : 0U;
            std::erase_if(mOwnHoldLimits, [this](const auto& limit) { return limit.first + own_hold_limits_kept <= mLimitedBurst; }); // the old bursts' limits go
            mOwnHoldLimits.emplace_back(job->burst(), to_deadline + hold_margin_samples);
        }
    }

    void age_held_release(std::size_t samples)
    {
        if (mHeldReleaseValid)
        {
            mHeldReleaseSamples += samples;
            if (mHeldReleaseSamples > hold_limit_samples(mHeldReleaseSequence) && held(mHeldReleaseSequence))
            {
                set_release_hold(mHeldReleaseSequence, false);
                ++mHoldTimeouts;
            }
        }
        if (mHeldReleaseValid && !held(mHeldReleaseSequence))
        {
            flush_held_release();
        }
    }

    void record_no_dcd(BurstId sequence, BodyReceiveFault fault)
    {
        if (auto* burst = find_burst(sequence); burst != nullptr)
        {
            burst->no_dcd_block = mBlocks;
            if (fault != BodyReceiveFault::none)
            {
                burst->end_reason = fault;
            }
        }
        mLastActivityBlock = mBlocks;
    }

    void request_release(BurstId burst) noexcept { mReleaseRequested = burst; }

    void consume_release_request()
    {
        const auto requested = std::exchange(mReleaseRequested, no_burst);
        if (requested != no_burst && (requested == any_burst || requested == mCurrentBurst) && mPrimary.data_carrier_detected())
        {
            static_cast<void>(mPrimary.abort_burst(*this, BodyReceiveFault::none));
        }
    }

    void consume_second_release_request()
    {
        const auto requested = std::exchange(mSecondReleaseRequested, no_burst);
        if (requested != no_burst && mSecond && mSecond->data_carrier_detected())
        {
            static_cast<void>(mSecond->abort_burst(mDropSink, BodyReceiveFault::none));
        }
    }

    // SecondReceiverFollower: the second's burst is released when the primary's
    // ends, and when it has held a burst two seconds with the primary idle. Two-lane D2
    // (the terminal's second_receiver_follower, mirrored): when the primary's burst ends
    // on a LOSS OF LOCK the transmission is still on the air, so the second receiver
    // keeps its burst (the tail) until its own end, the moment the primary acquires a
    // new burst, or the tail's cap; the primary never waits for it.
    void follow_primary(bool primary_open, std::size_t samples) noexcept
    {
        constexpr std::uint64_t orphan_limit_samples = 2U * sample_rate_hz;
        constexpr std::uint64_t tail_limit_samples = 120U * sample_rate_hz;
        const auto state = mSecond->state();
        const bool second_in_burst = state != BodyReceiveState::search && state != BodyReceiveState::acquire;
        if (mSecondPrimaryOpen && !primary_open)
        {
            mSecondTail = mPrimaryLastFault == BodyReceiveFault::loss_of_lock && second_in_burst;
            mSecondTailSamples = 0U;
            if (!mSecondTail)
            {
                mSecondReleaseRequested = any_burst;
            }
        }
        else if (!mSecondPrimaryOpen && primary_open && mSecondTail)
        {
            mSecondReleaseRequested = any_burst; // the primary acquired a new burst: the tail ends now
            mSecondTail = false;
        }
        mSecondPrimaryOpen = primary_open;
        if (mSecondTail)
        {
            if (!second_in_burst)
            {
                mSecondTail = false; // the second receiver ended its burst on its own
            }
            else
            {
                mSecondTailSamples += samples;
                if (mSecondTailSamples > tail_limit_samples)
                {
                    mSecondReleaseRequested = any_burst;
                    mSecondTail = false;
                }
            }
            mSecondOrphanSamples = 0U;
            return;
        }
        if (!primary_open && second_in_burst)
        {
            mSecondOrphanSamples += samples;
            if (mSecondOrphanSamples > orphan_limit_samples)
            {
                mSecondReleaseRequested = any_burst;
                mSecondOrphanSamples = 0U;
            }
        }
        else
        {
            mSecondOrphanSamples = 0U;
        }
    }

    // ---- the decode thread (StreamingTurboWorker::decode_loop), one pass ----

    void run_until_idle()
    {
        while (pass())
        {
        }
    }

    [[nodiscard]] bool pass()
    {
        auto& decoder = *mDecoder;
        // Phase 1: the second receiver's commands first, then the primary's.
        bool drained = !mSecondCommands.empty() || !mPrimaryCommands.empty();
        for (const auto& command : mSecondCommands)
        {
            handle_second(command);
        }
        mSecondCommands.clear();
        std::vector<Command> commands;
        commands.swap(mPrimaryCommands);
        for (const auto& command : commands)
        {
            handle_primary(command);
        }

        // Phase 2: the capture position (and the jobs' deadlines), the requests, the
        // completion jobs, the settle, one window.
        bool worked = false;
        mClaimKind = "deadline"; // a first delivery inside tick() is a deadline's
        const auto tick = decoder.tick(mCapture.written());
        mClaimKind = "job";
        log_release(tick.released, "the burst outgrew the capture");
        for (const auto& deadline : tick.deadlines)
        {
            ++mDeadlineHits;
            if (auto* burst = find_burst(deadline.burst); burst != nullptr)
            {
                burst->completion_deadline_hit = true;
                burst->lines.push_back("completion_deadline octets=" + std::to_string(deadline.octets));
            }
        }
        worked = serve_requests(false) || worked;
        worked = post_jobs() || worked;
        limit_new_job_holds();
        worked = collect_jobs() || worked;
        static_cast<void>(decoder.drain_deliveries());
        mMaxJobDepth = std::max(mMaxJobDepth, static_cast<std::uint32_t>(decoder.jobs_outstanding()));
        drain_to_dte();
        lift_delivered_holds();

        if (decoder.ended() && !mBurstSettled && !decoder.owes_more())
        {
            mBurstSettled = true;
            release_hold_after_drain();
        }
        if (mReleasePending && mOctetQueue.empty())
        {
            mReleasePending = false;
            set_release_hold(mReleasePendingBurst, false);
        }
        if (decoder.armed() && !decoder.finalized() && !decoder.capture_gap_pending() && !decoder.validation_requested())
        {
            if (decoder.ended() && mClock.over(mShadowEndWait))
            {
                decoder.second_lane_wait_expired();
            }
            worked = run_windows_due() || worked;
        }
        return drained || worked;
    }

    void handle_second(const Command& command)
    {
        auto& decoder = *mDecoder;
        switch (command.kind)
        {
        case CommandKind::symbol:
        {
            const std::array<IQSample, 2U> pair{command.early, command.on_time};
            decoder.symbols(LaneId::second, command.index, pair);
            break;
        }
        case CommandKind::begin:
        {
            const auto report = decoder.begin(LaneId::second, no_burst, command.snapshot);
            if (report.paired)
            {
                if (auto* burst = find_burst(decoder.burst()); burst != nullptr)
                {
                    burst->paired = true;
                }
            }
            break;
        }
        case CommandKind::block:
            decoder.block_complete(LaneId::second, static_cast<std::size_t>(command.index));
            break;
        case CommandKind::end:
            static_cast<void>(decoder.end(LaneId::second, BurstEnd{command.reason, command.eom, static_cast<std::size_t>(command.index), 0U, command.locked_blocks, command.sample}));
            break;
        case CommandKind::payload:
            decoder.append_lane_payload(LaneId::second, std::span<const std::uint8_t>{command.payload.data(), command.payload_size});
            break;
        case CommandKind::input_gain:
            decoder.input_gain(LaneId::second, command.index, command.gain_factor);
            break;
        default:
            break; // capture events reach the decoder through the primary's tap only
        }
    }

    void handle_primary(const Command& command)
    {
        auto& decoder = *mDecoder;
        switch (command.kind)
        {
        case CommandKind::symbol:
        {
            const std::array<IQSample, 2U> pair{command.early, command.on_time};
            decoder.symbols(LaneId::primary, command.index, pair);
            break;
        }
        case CommandKind::begin:
            handle_begin(command);
            break;
        case CommandKind::block:
            decoder.block_complete(LaneId::primary, static_cast<std::size_t>(command.index));
            break;
        case CommandKind::input_gain:
            decoder.input_gain(LaneId::primary, command.index, command.gain_factor);
            break;
        case CommandKind::payload:
        {
            // A held 75 bps burst's octets (): the class holds them or sends
            // them on; any it does not take (its begin was not the class's) go to
            // the DTE as the receiver sent them.
            const std::span<const std::uint8_t> octets{command.payload.data(), command.payload_size};
            if (!decoder.take_adaptive_octets(command.burst, octets))
            {
                deliver(command.burst, octets, false);
            }
            break;
        }
        case CommandKind::capture_gap:
            log_release(decoder.capture_gap(LaneId::primary, command.sample, command.estimated_missing_frames), "a capture gap");
            break;
        case CommandKind::capture_relock:
        {
            const auto relock = decoder.capture_relock(LaneId::primary, command.index, command.sample, command.missing_half_symbols, command.validate_gap, command.adaptive_prefix_octets,
                                                       command.adaptive_prefix_fingerprint);
            if (relock.armed_75)
            {
                note(std::string{"gap_75_armed reported="} + std::to_string(relock.armed.reported_frames) + " inferred_half=" + std::to_string(relock.armed.missing_half_symbols) +
                     " prefix=" + std::to_string(relock.armed.prefix_octets));
            }
            break;
        }
        case CommandKind::end:
        {
            mShadowEndWait = mClock.wait_for(shadow_end_samples);
            const BurstEnd end{command.reason, command.eom, static_cast<std::size_t>(command.index), command.message_bits, command.locked_blocks, command.sample};
            if (auto* burst = find_burst(mBurst); burst != nullptr)
            {
                burst->end_sample = command.sample;
            }
            const auto report = decoder.end(LaneId::primary, end);
            if (report.lift_hold_now)
            {
                set_release_hold(mBurst, false); // released at a gap, and nothing here can repair it
            }
            static_cast<void>(serve_requests(true));
            break;
        }
        }
    }

    void handle_begin(const Command& command)
    {
        auto& decoder = *mDecoder;
        const auto previous = decoder.burst();
        mBurst = command.burst;
        mBurstSettled = false;
        auto snapshot = command.snapshot;
        snapshot.capture_sample = command.sample;
        const auto report = decoder.begin(LaneId::primary, mBurst, snapshot);
        if (report.repair_withheld)
        {
            note("gap_repair_withheld previous_burst=" + std::to_string(report.withheld_burst));
            ++mFailedGapValidations;
            set_release_hold(report.withheld_burst, false);
        }
        if (report.completion_queued)
        {
            if (auto* burst = find_burst(previous); burst != nullptr)
            {
                burst->completion_queued = true;
                burst->completion_cut_short = report.completion_cut_short;
                burst->lines.push_back(report.completion_cut_short ? "completion_queued cut_short" : "completion_queued");
            }
        }
        if (auto* burst = find_burst(mBurst); burst != nullptr)
        {
            burst->route = report.route;
            burst->armed = report.armed;
            burst->paired = burst->paired || report.paired;
        }
        if (report.route == BurstRoute::whole_block && report.hold_from_begin)
        {
            set_release_hold(mBurst, true);
        }
    }

    [[nodiscard]] bool run_windows_due()
    {
        auto& decoder = *mDecoder;
        bool worked = false;
        for (;;)
        {
            const auto result = decoder.plan_window();
            if (result.finalize_done)
            {
                record_dual(result.dual);
                return true;
            }
            if (!result.plan)
            {
                return worked;
            }
            const auto report = run_window(*result.plan);
            worked = true;
            if (report.windows_done)
            {
                record_dual(report.dual);
                return true;
            }
            if (!result.plan->finalizing)
            {
                return true; // one window a pass while the burst runs
            }
        }
    }

    [[nodiscard]] WindowReport run_window(const WindowPlan& plan)
    {
        auto& decoder = *mDecoder;
        for (std::size_t index = 0U; index < plan.job_count; ++index)
        {
            mLaneDecodes[index].ok = false;
            static_cast<void>(decoder.run_job(plan.jobs[index],
                                              mLaneDecodes[index])); // the lanes in turn, on this thread
        }
        const auto report = decoder.commit_window(plan, std::span<const TurboWindowDecode>{mLaneDecodes}.first(plan.job_count));
        if (auto* burst = find_burst(mBurst); burst != nullptr)
        {
            if (report.range.message_ended)
            {
                burst->message_ended = true;
            }
            if (report.emitted_blocks != 0U)
            {
                burst->windows.push_back(WindowFigure{report.agreement.agreeing, report.agreement.counted, report.emitted_blocks});
            }
        }
        return report;
    }

    // ---- the class's audio requests (serve_requests / serve_request) ----

    [[nodiscard]] bool serve_requests(bool immediate_only)
    {
        bool worked = false;
        while (const auto request = mDecoder->audio_request())
        {
            if (request->sequence != mArmedSequence)
            {
                mArmedSequence = request->sequence;
                mArmedWritten = mCapture.written();
                mRouteWait = mClock.wait_for(request->wait_samples.value_or(0U));
            }
            if ((immediate_only && !request->immediate) || !request_due(*request))
            {
                return worked;
            }
            serve_request(*request);
            worked = true;
        }
        return worked;
    }

    [[nodiscard]] bool request_due(const AudioRequest& request) const noexcept
    {
        if (!request.ready)
        {
            return false;
        }
        if (request.immediate || request.open_ended || mCapture.written() >= request.last_sample)
        {
            return true;
        }
        return request.wait_samples.has_value() && mClock.over(mRouteWait);
    }

    void serve_request(const AudioRequest& request)
    {
        const auto last = request.open_ended ? mCapture.written() : request.last_sample;
        const auto window = mCapture.copy(request.first_sample, last, mCaptureAudio);
        const auto wall_started = std::chrono::steady_clock::now();
        const auto cpu_started = process_cpu_ms();
        const auto report = mDecoder->complete_audio(request, mCaptureAudio, CaptureWindow{window.first_sample, window.last_sample, window.truncated, window.dropped});
        CompletionCost cost{};
        cost.measured = true;
        cost.wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wall_started).count();
        cost.cpu_ms = process_cpu_ms() - cpu_started;
        cost.requested_written = mArmedWritten;
        cost.completed_written = mCapture.written();
        if (request.kind == AudioRequestKind::selection || request.kind == AudioRequestKind::second_pass || request.kind == AudioRequestKind::second_pass_watch)
        {
            return; // the job took its audio, or its 75 bps end watch a step
                    // (); its records come with the job (record_job)
        }
        static_cast<void>(cost);
        apply_report(report);
    }

    // ---- the completion jobs (two-lane D9) ----

    // The jobs that have their audio, to the completion thread (or run here with
    // --completion-inline, the board's way).
    [[nodiscard]] bool post_jobs()
    {
        bool worked = false;
        while (auto job = mDecoder->runnable_job())
        {
            if (auto* burst = find_burst(job->burst()); burst != nullptr)
            {
                burst->completion_jobs_waiting = mDecoder->jobs_outstanding() - 1U;
            }
            if (mOptions.completion_inline)
            {
                mDone.emplace_back(job, run_job(*job));
            }
            else
            {
                {
                    const std::lock_guard lock{mCompletionMutex};
                    mPosted.push_back(job);
                }
                mCompletionWake.notify_all();
            }
            worked = true;
        }
        return worked;
    }

    // The tool feeds its capture faster than real time; a completion job on its thread runs
    // in wall time, and its deadline is audio time (the terminal's real-time clock), so while
    // a job is outstanding the feed is paced to real time from the moment the job appeared:
    // the delays and the deadline then read as the terminal's would. Inline jobs need none.
    void pace_while_jobs_run(std::size_t samples)
    {
        if (mOptions.completion_inline || !mDecoder || mDecoder->jobs_outstanding() == 0U)
        {
            mPaceAnchored = false;
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!mPaceAnchored)
        {
            mPaceAnchored = true;
            mPaceWallStart = now;
            mPaceAudioSamples = 0U;
        }
        mPaceAudioSamples += samples;
        const auto audio_elapsed = std::chrono::microseconds{static_cast<long long>(mPaceAudioSamples * 1000000ULL / sample_rate_hz)};
        const auto due = mPaceWallStart + audio_elapsed;
        if (due > now)
        {
            std::this_thread::sleep_for(due - now);
        }
    }

    [[nodiscard]] CompletionCost run_job(::modem::m110a::BurstCompletion& job)
    {
        const auto wall_started = std::chrono::steady_clock::now();
        const auto cpu_started = process_cpu_ms();
        job.run(mDecoder->completion_workspace());
        CompletionCost cost{};
        cost.measured = true;
        cost.wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wall_started).count();
        cost.cpu_ms = process_cpu_ms() - cpu_started;
        cost.completed_written = mCapture.written();
        return cost;
    }

    void completion_loop()
    {
        std::unique_lock lock{mCompletionMutex};
        for (;;)
        {
            mCompletionWake.wait(lock, [this] { return mCompletionStopping || !mPosted.empty(); });
            if (mPosted.empty())
            {
                return;
            }
            auto job = mPosted.front();
            mPosted.pop_front();
            lock.unlock();
            const auto cost = run_job(*job);
            lock.lock();
            mFinished.emplace_back(std::move(job), cost);
        }
    }

    void stop_completion_thread()
    {
        {
            const std::lock_guard lock{mCompletionMutex};
            mCompletionStopping = true;
        }
        mCompletionWake.notify_all();
        if (mCompletionThread.joinable())
        {
            mCompletionThread.join();
        }
        static_cast<void>(collect_jobs());
    }

    // The jobs that ran: their records, then the class folds them (and drains their
    // deliveries into the completion queue).
    [[nodiscard]] bool collect_jobs()
    {
        {
            const std::lock_guard lock{mCompletionMutex};
            for (auto& finished : mFinished)
            {
                mDone.push_back(std::move(finished));
            }
            mFinished.clear();
        }
        bool worked = false;
        for (auto& [job, cost] : mDone)
        {
            record_job(*job, cost);
            mDecoder->job_done(job);
            worked = true;
        }
        mDone.clear();
        return worked;
    }

    void record_job(const ::modem::m110a::BurstCompletion& job, const CompletionCost& cost)
    {
        auto* burst = find_burst(job.burst());
        if (burst == nullptr)
        {
            return;
        }
        const auto& outcome = job.selection_outcome();
        if (job.selection_hold())
        {
            burst->selected = true;
            burst->whole_burst_chosen = outcome.choice == ::modem::m110a::BurstChoice::whole_burst;
            burst->windowed_figure = outcome.windowed.mean_mismatch;
            burst->whole_figure = outcome.whole.mean_mismatch;
            burst->windowed_octets = outcome.windowed_octets;
            burst->whole_octets = outcome.whole_octets;
            burst->message_ended = burst->message_ended || outcome.eom_found;
        }
        burst->second_pass = job.second_pass_outcome();
        burst->lanes = job.lane_selection();
        burst->lanes_screen_us = job.counters().lanes_screen_microseconds;
        burst->lanes_whole_us = job.counters().lanes_whole_microseconds;
        burst->lanes_pass_us = job.counters().lanes_pass_microseconds;
        burst->selection_cost = cost;
        burst->second_pass_cost = cost;
        burst->completion_cost = cost;
        burst->end_sample = job.end_primary_sample();
        burst->end_last_sample = job.end_last_sample();
    }

    void apply_report(const RouteReport& report)
    {
        execute_actions(report.actions);
        auto* burst = find_burst(mBurst);
        for (std::size_t index = 0U; index < report.line_count && index < report.lines.size(); ++index)
        {
            const auto line = report.lines[index];
            if (burst != nullptr)
            {
                burst->lines.push_back(line_name(line));
                switch (line)
                {
                case RouteLine::gap_single_delivered:
                case RouteLine::gap_several_delivered:
                case RouteLine::gap_75_single_delivered:
                case RouteLine::gap_75_several_delivered:
                case RouteLine::whole_block_delivered:
                case RouteLine::whole_block_probe_delivered:
                    burst->repair_delivered = true;
                    burst->repair_fill = report.gap.fill;
                    burst->message_ended = burst->message_ended || report.gap.eom_bit_errors == 0U;
                    break;
                case RouteLine::gap_single_rejected:
                case RouteLine::gap_several_rejected:
                case RouteLine::gap_inconclusive:
                case RouteLine::gap_skipped:
                case RouteLine::gap_capture_unavailable:
                case RouteLine::gap_75_inconclusive:
                case RouteLine::gap_75_phase_unresolved:
                case RouteLine::gap_75_several_unresolved:
                case RouteLine::gap_75_replay_conflicts:
                    burst->repair_gave_up = true;
                    break;
                case RouteLine::dual_counters:
                    burst->dual = report.dual;
                    break;
                default:
                    break;
                }
            }
        }
    }

    void execute_actions(const HostActions& actions)
    {
        switch (actions.hold)
        {
        case HoldAction::hold:
            set_release_hold(mBurst, true);
            break;
        case HoldAction::lift_now:
            set_release_hold(mBurst, false);
            break;
        case HoldAction::lift_after_drain:
            release_hold_after_drain();
            break;
        case HoldAction::none:
            break;
        }
        if (actions.failed_validation)
        {
            ++mFailedGapValidations;
        }
        if (actions.request_release)
        {
            request_release(mBurst);
        }
    }

    void release_hold_after_drain() noexcept
    {
        mReleasePending = true;
        mReleasePendingBurst = mBurst;
    }

    void log_release(const HoldRelease& release, const char* reason)
    {
        if (release.released)
        {
            note(std::string{"held_output_streamed octets="} + std::to_string(release.octets) + " reason=" + reason);
        }
    }

    void record_dual(const DualCounters& dual)
    {
        if (auto* burst = find_burst(mBurst); burst != nullptr)
        {
            burst->dual = dual;
        }
    }

    void note(std::string line)
    {
        if (auto* burst = find_burst(mBurst); burst != nullptr)
        {
            burst->lines.push_back(std::move(line));
        }
    }

    // ---- the report ----

    [[nodiscard]] BurstRecord* find_burst(BurstId sequence) noexcept
    {
        for (auto& burst : mBursts)
        {
            if (burst.sequence == sequence)
            {
                return &burst;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::span<const std::uint8_t> expected_for(std::size_t index) const noexcept
    {
        if (mOptions.expected.empty())
        {
            return {};
        }
        return mOptions.expected[std::min(index, mOptions.expected.size() - 1U)];
    }

    void print_begin(const BurstRecord& record, const BodyReceiveBurstContext& burst)
    {
        const auto& report = mPrimary.last_anchor_report();
        std::fprintf(mOut,
                     "burst=%zu start=%.3f timing=live correlation=%.4f "
                     "frequency_offset_hz=%.2f preamble_symbol=%llu "
                     "first_body_symbol=%llu mode=%u/%s sequence=%u\n",
                     record.index, static_cast<double>(record.begin_sample) / static_cast<double>(sample_rate_hz), static_cast<double>(report.normalized_correlation),
                     static_cast<double>(report.frequency_offset_hz), static_cast<unsigned long long>(report.first_preamble_symbol), static_cast<unsigned long long>(report.first_body_symbol),
                     static_cast<unsigned>(burst.mode.data_rate), interleave_name(burst.mode.interleave), static_cast<unsigned>(record.sequence));
        if (burst.delay_spread_estimated)
        {
            std::fprintf(mOut, "  delay_spread_symbols=%zu\n", burst.delay_spread_symbols);
        }
        std::fprintf(mOut, "  stream_geometry feedforward_taps=%zu cursor=%zu block_limit=%zu\n", burst.feedforward_taps, burst.cursor, burst.block_limit);
    }

    // A burst is reported once its NO DCD is out and the decoder owes it nothing
    // more (or a newer burst began, which withholds whatever was still owed).
    void close_finished_bursts()
    {
        for (auto& burst : mBursts)
        {
            if (burst.closed || !burst.no_dcd_block)
            {
                continue;
            }
            const bool newer_begun = mNewestBurst > burst.sequence;
            const bool settled = mDecoder->burst() == burst.sequence && mDecoder->ended() && !mDecoder->owes_more() && mOctetQueue.empty();
            if (newer_begun || settled)
            {
                close_burst(burst, true);
            }
        }
    }

    void close_burst(BurstRecord& burst, bool settled)
    {
        burst.closed = true;
        const auto expected = expected_for(burst.index);
        // The delivered candidate's EOM: pass 2's when rule C chose it, else what the windows,
        // the selection, the repair or the stream read. Exact stays the payload and that EOM.
        const bool eom_found = burst.second_pass.ran && burst.second_pass.chose_second ? burst.second_pass.second_exact_eom : burst.message_ended || burst.stream_eom;
        const auto& octets = burst.octets;
        std::fprintf(mOut, "burst=%zu close route=%s armed=%d paired=%d sequence=%u\n", burst.index, route_name(burst.route), burst.armed ? 1 : 0, burst.paired ? 1 : 0,
                     static_cast<unsigned>(burst.sequence));
        std::fprintf(mOut,
                     "  stream_release=%s stream_eom_found=%d stream_blocks=%zu "
                     "locked_blocks=%zu message_bits=%llu dcd_block=%lld no_dcd_block=%lld "
                     "settled=%d\n",
                     fault_name(burst.end_reason), burst.stream_eom ? 1 : 0, burst.blocks, burst.locked_blocks, static_cast<unsigned long long>(burst.message_bits),
                     burst.dcd_block ? static_cast<long long>(*burst.dcd_block) : -1LL, burst.no_dcd_block ? static_cast<long long>(*burst.no_dcd_block) : -1LL, settled ? 1 : 0);
        std::fprintf(mOut,
                     "  selection=%s windowed_figure=%.4f whole_figure=%.4f "
                     "windowed_octets=%zu whole_octets=%zu dual_windows=%zu "
                     "dual_from_second=%zu dual_switches=%zu\n",
                     !burst.selected            ? "none"
                     : burst.whole_burst_chosen ? "whole_burst"
                                                : "windowed",
                     burst.windowed_figure, burst.whole_figure, burst.windowed_octets, burst.whole_octets, burst.dual.windows, burst.dual.from_second, burst.dual.switches);
        std::fprintf(mOut, "  gaps=%zu", burst.gaps.size());
        for (const auto& gap : burst.gaps)
        {
            std::fprintf(mOut,
                         " [source=%s sample=%llu report_frames=%u relocked=%d "
                         "missing_half_symbols=%d validated=%d]",
                         gap.reported ? "reported" : "detected", static_cast<unsigned long long>(gap.sample), gap.report_frames, gap.relocked ? 1 : 0, gap.missing_half_symbols, gap.validated ? 1 : 0);
        }
        std::fprintf(mOut,
                     " repair_delivered=%d repair_gave_up=%d repair_fill=%zu "
                     "late_octets=%zu\n",
                     burst.repair_delivered ? 1 : 0, burst.repair_gave_up ? 1 : 0, burst.repair_fill, burst.late_octets);
        std::fprintf(mOut, "  timing_rate_ppm=%.2f timing_rate_mode=%d\n", static_cast<double>(burst.timing_rate_ppm), burst.timing_rate_mode);
        print_second_pass_line(burst);
        for (const auto& line : burst.lines)
        {
            std::fprintf(mOut, "  route_line=%s\n", line.c_str());
        }
        std::fprintf(mOut, "  payload_hex=");
        for (const auto byte : octets)
        {
            std::fprintf(mOut, "%02x", static_cast<unsigned>(byte));
        }
        std::fprintf(mOut, "\n  eom=%s eom_bit_errors=%zu\n", eom_found ? "found" : "not-found", eom_found ? 0U : ::modem::m110a::body_eom_bits + 1U);
        bool exact = false;
        std::size_t bit_errors = 0U;
        if (!expected.empty())
        {
            const auto compared = std::min(expected.size(), octets.size());
            for (std::size_t byte = 0U; byte < compared; ++byte)
            {
                bit_errors += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(expected[byte] ^ octets[byte])));
            }
            exact = eom_found && std::equal(octets.begin(), octets.end(), expected.begin(), expected.end());
            std::fprintf(mOut,
                         "  exact_payload=%s expected_bytes=%zu received_bytes=%zu "
                         "bit_errors=%zu compared_bits=%zu missing_bytes=%zu\n",
                         exact ? "yes" : "no", expected.size(), octets.size(), bit_errors, compared * 8U, expected.size() > compared ? expected.size() - compared : 0U);
            mExactPayloads += exact ? 1U : 0U;
        }
        if (mOptions.json != nullptr)
        {
            print_json(burst, settled, eom_found, exact, bit_errors, expected.size());
        }
        if (mOptions.single_burst)
        {
            mStop = true;
        }
    }

    void print_json(const BurstRecord& burst, bool settled, bool eom_found, bool exact, std::size_t bit_errors, std::size_t expected_size)
    {
        auto* json = mOptions.json;
        std::fprintf(json,
                     "{\"burst\":%zu,\"sequence\":%u,\"mode\":\"%u/"
                     "%s\",\"route\":\"%s\",\"armed\":%s,\"paired\":%s,\"begin_sample\":%"
                     "llu,\"begin_block\":%llu,\"dcd_block\":%lld,"
                     "\"no_dcd_block\":%lld,\"end_reason\":\"%s\",\"stream_eom\":%s,"
                     "\"blocks\":%zu,\"locked_blocks\":%zu,\"message_bits\":%llu,\"eom\":%s,"
                     "\"octets\":%zu,"
                     "\"adaptive_octets\":%zu,\"expected_octets\":%zu,\"exact\":%s,\"bit_"
                     "errors\":%zu,\"selection\":\"%s\",\"windowed_figure\":%.6f,\"whole_"
                     "figure\":%.6f,"
                     "\"windowed_octets\":%zu,\"whole_octets\":%zu,\"dual\":{\"windows\":%"
                     "zu,\"from_second\":%zu,\"switches\":%zu},\"repair\":{\"delivered\":%s,"
                     "\"gave_up\":%s,"
                     "\"fill\":%zu},\"late_octets\":%zu,\"timing_rate_ppm\":%.3f,\"timing_"
                     "rate_mode\":%d,\"settled\":%s,\"gaps\":[",
                     burst.index, static_cast<unsigned>(burst.sequence), static_cast<unsigned>(burst.mode.data_rate), interleave_name(burst.mode.interleave), route_name(burst.route),
                     burst.armed ? "true" : "false", burst.paired ? "true" : "false", static_cast<unsigned long long>(burst.begin_sample), static_cast<unsigned long long>(burst.begin_block),
                     burst.dcd_block ? static_cast<long long>(*burst.dcd_block) : -1LL, burst.no_dcd_block ? static_cast<long long>(*burst.no_dcd_block) : -1LL, fault_name(burst.end_reason),
                     burst.stream_eom ? "true" : "false", burst.blocks, burst.locked_blocks, static_cast<unsigned long long>(burst.message_bits), eom_found ? "true" : "false", burst.octets.size(),
                     burst.adaptive_octets.size(), expected_size, exact ? "true" : "false", bit_errors,
                     !burst.selected            ? "none"
                     : burst.whole_burst_chosen ? "whole_burst"
                                                : "windowed",
                     burst.windowed_figure, burst.whole_figure, burst.windowed_octets, burst.whole_octets, burst.dual.windows, burst.dual.from_second, burst.dual.switches,
                     burst.repair_delivered ? "true" : "false", burst.repair_gave_up ? "true" : "false", burst.repair_fill, burst.late_octets, static_cast<double>(burst.timing_rate_ppm),
                     burst.timing_rate_mode, settled ? "true" : "false");
        for (std::size_t index = 0U; index < burst.gaps.size(); ++index)
        {
            const auto& gap = burst.gaps[index];
            std::fprintf(json,
                         "%s{\"source\":\"%s\",\"sample\":%llu,\"report_frames\":%u,"
                         "\"relocked\":%s,\"missing_half_symbols\":%d,\"validated\":%s}",
                         index == 0U ? "" : ",", gap.reported ? "reported" : "detected", static_cast<unsigned long long>(gap.sample), gap.report_frames, gap.relocked ? "true" : "false",
                         gap.missing_half_symbols, gap.validated ? "true" : "false");
        }
        std::fprintf(json, "],\"lines\":[");
        for (std::size_t index = 0U; index < burst.lines.size(); ++index)
        {
            std::fprintf(json, "%s\"%s\"", index == 0U ? "" : ",", json_escape(burst.lines[index]).c_str());
        }
        std::fprintf(json, "]");
        print_json_second_pass(json, burst);
        print_json_completion(json, burst);
        std::fprintf(json, "}\n");
    }

    void print_second_pass_line(const BurstRecord& burst) const
    {
        const auto& pass = burst.second_pass;
        if (pass.skip == SecondPassSkip::off)
        {
            return;
        }
        std::fprintf(mOut,
                     "  second_pass ran=%d skip=%s dropped=%d product=%s exact_eom=%d agreement=%.6f (%zu/%zu) octets=%zu second exact_eom=%d agreement=%.6f (%zu/%zu) "
                     "octets=%zu clock_ppm=%.3f quality=%.3f windows=%zu converged=%d anchored=%d choice=%s wall_ms=%.1f cpu_ms=%.1f\n",
                     pass.ran ? 1 : 0, skip_name(pass.skip), burst.second_pass_dropped ? 1 : 0, pass.product_whole_burst ? "whole_burst" : "windowed", pass.product_exact_eom ? 1 : 0,
                     agreement_ratio(pass.product_agreeing, pass.product_counted), pass.product_agreeing, pass.product_counted, pass.product_octets, pass.second_exact_eom ? 1 : 0,
                     agreement_ratio(pass.second_agreeing, pass.second_counted), pass.second_agreeing, pass.second_counted, pass.second_octets, pass.clock_error_ppm,
                     static_cast<double>(pass.clock_quality), pass.clock_windows, pass.clock_converged ? 1 : 0, pass.anchored ? 1 : 0, pass.chose_second ? "second_pass" : "product",
                     burst.second_pass_cost.wall_ms, burst.second_pass_cost.cpu_ms);
    }

    static void print_json_cost(std::FILE* json, const char* name, const CompletionCost& cost)
    {
        std::fprintf(json, ",\"%s\":{\"measured\":%s,\"wall_ms\":%.9g,\"cpu_ms\":%.9g,\"requested_written\":%llu,\"completed_written\":%llu}", name, cost.measured ? "true" : "false", cost.wall_ms,
                     cost.cpu_ms, static_cast<unsigned long long>(cost.requested_written), static_cast<unsigned long long>(cost.completed_written));
    }

    // The completion job (D9): queued, cut short, the first delivery's delay from the burst's
    // end in audio milliseconds (-1: none yet), the deadline's delivery, the jobs ahead of
    // it, its run's cost.
    static void print_json_completion(std::FILE* json, const BurstRecord& burst)
    {
        const auto delay_ms = [&burst](std::uint64_t end)
        {
            return burst.completion_first_delivered && burst.completion_first_delivery_sample >= end
                       ? static_cast<double>(burst.completion_first_delivery_sample - end) * 1000.0 / static_cast<double>(sample_rate_hz)
                       : -1.0;
        };
        const auto end_last = std::max(burst.end_last_sample, burst.end_sample);
        std::fprintf(json,
                     ",\"completion\":{\"queued\":%s,\"cut_short\":%s,\"end_primary\":%llu,\"end_last\":%llu,\"first_delivery_ms\":%.1f,\"first_delivery_from_last_ms\":%.1f,\"deadline_hit\":%s,"
                     "\"first_delivery\":\"%s\",\"jobs_waiting\":%zu,\"run_wall_ms\":%.3f,\"run_cpu_ms\":%.3f}",
                     burst.completion_queued ? "true" : "false", burst.completion_cut_short ? "true" : "false", static_cast<unsigned long long>(burst.end_sample),
                     static_cast<unsigned long long>(end_last), delay_ms(burst.end_sample), delay_ms(end_last), burst.completion_deadline_hit ? "true" : "false", burst.completion_first_delivery,
                     burst.completion_jobs_waiting, burst.completion_cost.measured ? burst.completion_cost.wall_ms : -1.0, burst.completion_cost.measured ? burst.completion_cost.cpu_ms : -1.0);
    }

    static void print_json_second_pass(std::FILE* json, const BurstRecord& burst)
    {
        const auto& pass = burst.second_pass;
        std::fprintf(json,
                     ",\"second_pass\":{\"ran\":%s,\"skip\":\"%s\",\"dropped\":%s,\"product_route\":\"%s\",\"product_exact_eom\":%s,\"product_agreeing\":%zu,"
                     "\"product_counted\":%zu,\"product_agreement\":%.9g,\"product_octets\":%zu,\"product_hash\":\"%016llx\",\"second_exact_eom\":%s,\"second_agreeing\":%zu,"
                     "\"second_counted\":%zu,\"second_agreement\":%.9g,\"second_octets\":%zu,\"second_hash\":\"%016llx\",\"clock_ppm\":%.9g,\"clock_quality\":%.9g,"
                     "\"clock_windows\":%zu,\"clock_converged\":%s,\"preamble_sample\":%llu,\"reference_offset\":%lld,\"anchored\":%s,\"choice\":\"%s\",\"error\":\"%s\"}",
                     pass.ran ? "true" : "false", skip_name(pass.skip), burst.second_pass_dropped ? "true" : "false", pass.product_whole_burst ? "whole_burst" : "windowed",
                     pass.product_exact_eom ? "true" : "false", pass.product_agreeing, pass.product_counted, agreement_ratio(pass.product_agreeing, pass.product_counted), pass.product_octets,
                     static_cast<unsigned long long>(pass.product_hash), pass.second_exact_eom ? "true" : "false", pass.second_agreeing, pass.second_counted,
                     agreement_ratio(pass.second_agreeing, pass.second_counted), pass.second_octets, static_cast<unsigned long long>(pass.second_hash), pass.clock_error_ppm,
                     static_cast<double>(pass.clock_quality), pass.clock_windows, pass.clock_converged ? "true" : "false", static_cast<unsigned long long>(pass.preamble_sample),
                     static_cast<long long>(pass.reference_offset), pass.anchored ? "true" : "false", pass.chose_second ? "second_pass" : "product", json_escape(pass.error_message).c_str());
        std::fprintf(json, ",\"windows\":[");
        for (std::size_t index = 0U; index < burst.windows.size(); ++index)
        {
            const auto& window = burst.windows[index];
            std::fprintf(json, "%s{\"agreeing\":%zu,\"counted\":%zu,\"emitted_blocks\":%zu}", index == 0U ? "" : ",", window.agreeing, window.counted, window.emitted_blocks);
        }
        std::fprintf(json, "]");
        std::fprintf(json, ",\"pass_stream\":{\"blocks\":%zu,\"eom\":%s,\"end\":\"%s\"}", pass.pass_stream_blocks, pass.pass_stream_eom ? "true" : "false", fault_name(pass.pass_stream_end));
        print_json_cost(json, "selection_cost", burst.selection_cost);
        print_json_cost(json, "second_pass_cost", burst.second_pass_cost);
        print_json_lanes(json, burst);
    }

    // The two-lane selection: the rule that decided, the winner, each lane's product (size
    // and hash) and screen figures, the differing block ranges, and the candidates offered
    // after the product.
    static void print_json_lanes(std::FILE* json, const BurstRecord& burst)
    {
        const auto& lanes = burst.lanes;
        std::fprintf(json,
                     ",\"lanes\":{\"ran\":%s,\"rule\":\"%s\",\"winner\":\"%s\",\"deliver_both\":%s,\"exact_eom_both\":%s,\"differing_blocks\":%zu,\"octets\":[%zu,%zu],"
                     "\"hashes\":[\"%016llx\",\"%016llx\"],\"probe_fit\":[%.4f,%.4f],\"scores\":[",
                     lanes.ran ? "true" : "false", ::modem::m110a::lane_rule_name(lanes.rule), lanes.winner == ::modem::m110a::ReceiveLane::shadow ? "second" : "primary",
                     lanes.deliver_both ? "true" : "false", lanes.exact_eom_both ? "true" : "false", lanes.differing_blocks, lanes.octets[0], lanes.octets[1],
                     static_cast<unsigned long long>(lanes.hashes[0]), static_cast<unsigned long long>(lanes.hashes[1]), lanes.probe_fit[0], lanes.probe_fit[1]);
        for (std::size_t lane = 0U; lane < 2U; ++lane)
        {
            const auto& score = lanes.scores[lane];
            std::fprintf(json, "%s{\"measured\":%s,\"figure\":%.4f,\"on_own\":%.4f,\"on_other\":%.4f,\"best\":%.4f,\"on_probe_fit_stream\":%.4f,\"pass_stream_measured\":%s,\"on_pass_stream\":%.4f}",
                         lane == 0U ? "" : ",", score.measured ? "true" : "false", score.figure, score.on_own, score.on_other, score.best, score.on_probe_fit_stream,
                         score.pass_stream_measured ? "true" : "false", score.on_pass_stream);
        }
        std::fprintf(json, "],\"ranges\":[");
        for (std::size_t range = 0U; range < lanes.range_count; ++range)
        {
            std::fprintf(json, "%s[%zu,%zu]", range == 0U ? "" : ",", lanes.ranges[range].first, lanes.ranges[range].last);
        }
        // Every candidate the selection saw (the lanes' products, the arbitrated windows, the
        // whole-burst decode, the passes), and the delivery order by candidate index.
        std::fprintf(json, "],\"judged\":%zu,\"delivered_by_rule\":%zu,\"screen_us\":%u,\"whole_us\":%u,\"pass_us\":%u,\"stream_payload_us\":%u,\"candidates\":[", lanes.judged,
                     lanes.delivered_by_rule, burst.lanes_screen_us, burst.lanes_whole_us, burst.lanes_pass_us, burst.stream_payload_us);
        for (std::size_t index = 0U; index < lanes.candidates; ++index)
        {
            std::fprintf(json,
                         "%s{\"source\":\"%s\",\"octets\":%zu,\"hash\":\"%016llx\",\"duplicate\":%s,\"exact_eom\":%s,\"agreement\":%.4f,\"measured\":%s,\"figure\":%.4f,\"on_own\":%.4f,\"on_other\":%."
                         "4f,\"pass_stream_measured\":%s,\"on_pass_stream\":%.4f}",
                         index == 0U ? "" : ",", ::modem::m110a::lane_source_name(lanes.sources[index]), lanes.octets[index], static_cast<unsigned long long>(lanes.hashes[index]),
                         lanes.duplicate[index] ? "true" : "false", lanes.exact_eom[index] ? "true" : "false", static_cast<double>(lanes.agreement[index]),
                         lanes.scores[index].measured ? "true" : "false", lanes.scores[index].figure, lanes.scores[index].on_own, lanes.scores[index].on_other,
                         lanes.scores[index].pass_stream_measured ? "true" : "false", lanes.scores[index].on_pass_stream);
        }
        std::fprintf(json, "],\"order\":[");
        for (std::size_t index = 0U; index < lanes.order_count; ++index)
        {
            std::fprintf(json, "%s%zu", index == 0U ? "" : ",", lanes.order[index]);
        }
        std::fprintf(json, "],\"alternates\":[");
        for (std::size_t index = 0U; index < burst.alternates.size(); ++index)
        {
            const auto& alternate = burst.alternates[index];
            std::fprintf(json, "%s{\"candidate\":%zu,\"octets\":%zu,\"hash\":\"%016llx\",\"source\":\"%s\",\"figure\":%.4f,\"exact_eom\":%s,\"octets_hex\":\"", index == 0U ? "" : ",",
                         alternate.candidate, alternate.octets, static_cast<unsigned long long>(alternate.hash), ::modem::m110a::lane_source_name(alternate.label.source), alternate.label.figure,
                         alternate.label.exact_eom ? "true" : "false");
            for (const auto byte : alternate.bytes)
            {
                std::fprintf(json, "%02x", static_cast<unsigned>(byte));
            }
            std::fprintf(json, "\"}");
        }
        std::fprintf(json, "]}");
    }

    const LiveReceiverOptions& mOptions;
    std::FILE* mOut;
    std::expected<void, std::string> mStatus{};

    // The receivers, their taps and storage; the capture ring; the decoder.
    LaneTap mPrimaryTap;
    LaneTap mSecondTap;
    SecondSink mDropSink{mSecondCommands};
    std::uint64_t mSecondStreamNs{}; // the second receiver's processing time in the current burst (its DFE and Viterbi path included)
    ReceiverStorage mPrimaryStorage{};
    ReceiverStorage mSecondStorage{};
    BodyReceiveStream mPrimary{};
    std::unique_ptr<BodyReceiveStream> mSecond{};
    ::modem::m110a::ReceiveInputStage mStage{};
    SerialBurstAudioCapture mCapture{};
    std::optional<StreamingBurstDecoder> mDecoder{};
    std::vector<float> mCaptureAudio;
    std::array<TurboWindowDecode, ::modem::m110a::lane_count> mLaneDecodes{};

    // The audio side (ModemReceiveStream and the worker's tap).
    BurstId mBurstSequence{};
    BurstId mCurrentBurst{};
    BurstId mNewestBurst{};
    BurstSnapshot mProducerSnapshot{};
    std::uint32_t mCaptureReportFrames{};
    bool mAdaptiveOwnsCurrentBurst{};
    bool mAdaptiveHeldByHost{}; // the class holds this 75 bps burst's octets
                                // for pass 2 ()
    bool mSuppressAdaptive75AfterGap{};
    std::uint32_t mLastCaptureGapEstimateFrames{};
    std::size_t mAdaptive75ForwardedOctets{};
    std::uint64_t mAdaptive75ForwardedFingerprint{::modem::m110a::receive_prefix_fingerprint_seed};
    std::vector<BurstId> mHeld;
    BodyReceiveEvent mHeldRelease{};
    BurstId mHeldReleaseSequence{};
    bool mHeldReleaseValid{};
    std::uint64_t mHeldReleaseSamples{};
    std::uint32_t mHoldTimeouts{};
    BurstId mReleaseRequested{no_burst};
    BurstId mSecondReleaseRequested{no_burst};
    bool mSecondPrimaryOpen{};
    std::uint64_t mSecondOrphanSamples{};
    BodyReceiveFault mPrimaryLastFault{BodyReceiveFault::none};
    bool mSecondTail{};
    std::uint64_t mSecondTailSamples{};
    std::vector<Command> mPrimaryCommands;
    std::vector<Command> mSecondCommands;
    std::vector<QueuedOctets> mOctetQueue;
    std::vector<QueuedOctets> mCompletionQueue; // the jobs' deliveries (D9)
    std::vector<BurstId> mDeliveredFirst;       // bursts whose first delivery reached the DTE this pass
    std::deque<DeferredEvent> mDeferred;        // the DTE events deferred behind a held NO DCD
    BurstId mNewestDcd{};                       // the newest burst whose DCD the DTE has seen
    std::size_t mLateOctets{};
    // The completion thread and its queues (the decode side posts, collects).
    std::thread mCompletionThread;
    std::mutex mCompletionMutex;
    std::condition_variable mCompletionWake;
    std::deque<std::shared_ptr<::modem::m110a::BurstCompletion>> mPosted;
    std::vector<std::pair<std::shared_ptr<::modem::m110a::BurstCompletion>, CompletionCost>> mFinished;
    std::vector<std::pair<std::shared_ptr<::modem::m110a::BurstCompletion>, CompletionCost>> mDone;
    bool mCompletionStopping{};
    std::uint32_t mDeadlineHits{};
    std::uint32_t mMaxJobDepth{};
    // How a first delivery is being claimed (completion_octets): a deadline inside tick(), the
    // stop inside finish_jobs_now(), else the job's own.
    const char* mClaimKind{"job"};
    // The bursts' own hold limits (limit_new_job_holds), the newest burst given one.
    static constexpr std::uint64_t hold_margin_samples = 5U * sample_rate_hz;
    static constexpr BurstId own_hold_limits_kept = 16U;
    static constexpr std::size_t settle_rounds_limit = 256U; // the finish's DTE rounds: one or two bursts move per round
    std::vector<std::pair<BurstId, std::uint64_t>> mOwnHoldLimits;
    BurstId mLimitedBurst{no_burst};
    bool mPaceAnchored{};
    std::chrono::steady_clock::time_point mPaceWallStart{};
    std::uint64_t mPaceAudioSamples{};
    std::size_t mGapsAnnounced{};

    // The decode side (the worker's decode thread).
    SampleClock mClock{};
    BurstId mBurst{no_burst};
    bool mBurstSettled{};
    bool mReleasePending{};
    BurstId mReleasePendingBurst{};
    SampleClock::Wait mShadowEndWait{};
    SampleClock::Wait mRouteWait{};
    std::uint32_t mArmedSequence{};
    std::uint64_t mArmedWritten{}; // the capture position when the armed request was first seen
    std::uint32_t mFailedGapValidations{};

    // The report.
    std::vector<BurstRecord> mBursts;
    std::uint64_t mBlocks{};
    std::uint64_t mLastActivityBlock{};
    std::size_t mExactPayloads{};
    bool mStop{};
};

void LaneTap::on_symbol(std::uint64_t symbol_index, IQSample early, IQSample on_time) noexcept
{
    Command command{};
    command.kind = CommandKind::symbol;
    command.index = symbol_index;
    command.early = early;
    command.on_time = on_time;
    if (mLane == LaneId::primary)
    {
        mHost.push_primary(command);
    }
    else
    {
        mHost.push_second(command);
    }
}

void LaneTap::on_input_gain(std::uint64_t first_symbol_index, float factor) noexcept
{
    Command command{};
    command.kind = CommandKind::input_gain;
    command.index = first_symbol_index;
    command.gain_factor = factor;
    if (mLane == LaneId::primary)
    {
        mHost.push_primary(command);
    }
    else
    {
        mHost.push_second(command);
    }
}

void LaneTap::on_burst_begin(const BodyReceiveBurstContext& burst) noexcept
{
    mHost.tap_burst_begin(mLane, burst);
}

void LaneTap::on_block_complete(std::size_t block_index) noexcept
{
    Command command{};
    command.kind = CommandKind::block;
    command.index = block_index;
    if (mLane == LaneId::primary)
    {
        mHost.push_primary(command);
    }
    else
    {
        mHost.push_second(command);
    }
}

void LaneTap::on_capture_gap(std::uint64_t symbol_index, std::uint32_t estimated_missing_frames) noexcept
{
    if (mLane == LaneId::primary)
    {
        mHost.tap_capture_gap(symbol_index, estimated_missing_frames);
    }
}

void LaneTap::on_capture_relock(std::uint64_t symbol_index, int missing_half_symbols) noexcept
{
    if (mLane == LaneId::primary)
    {
        mHost.tap_capture_relock(symbol_index, missing_half_symbols);
    }
}

void LaneTap::on_burst_ended(const BodyReceiveBurstEnd& end) noexcept
{
    mHost.tap_burst_ended(mLane, end);
}

} // namespace

#if M110_CW_TONE_CANCELLER
std::string group_quality_line(const ::modem::m110a::BodyReceiveCounters& counters)
{
    std::string line = "groups=" + std::to_string(counters.groups_observed) + " bad_groups=" + std::to_string(counters.bad_groups) + " group_error_bins=";
    for (std::size_t bin = 0U; bin < counters.group_error_bins.size(); ++bin)
    {
        line += (bin == 0U ? "" : ",") + std::to_string(counters.group_error_bins[bin]);
    }
    line += " group_margin_bins=";
    for (std::size_t bin = 0U; bin < counters.group_margin_bins.size(); ++bin)
    {
        line += (bin == 0U ? "" : ",") + std::to_string(counters.group_margin_bins[bin]);
    }
    return line;
}

std::string cw_born_lines(const ::modem::m110a::CwToneCanceller& canceller)
{
    std::string lines;
    for (const auto& event : canceller.events())
    {
        if (event.kind != ::modem::m110a::CwTrackEvent::Kind::birth)
        {
            continue;
        }
        std::array<char, 32> text{};
        const int written = std::snprintf(text.data(), text.size(), "%.1f", event.hz);
        if (written <= 0)
        {
            continue;
        }
        if (!lines.empty())
        {
            lines += ',';
        }
        lines.append(text.data(), static_cast<std::size_t>(written));
    }
    return lines.empty() ? std::string{"none"} : lines;
}
#endif

LiveReceiverSummary run_live_receiver(const LiveReceiverOptions& options, std::span<const float> samples, std::FILE* out)
{
    // The host and its receivers on the heap: the workspaces are large.
    auto host = std::make_unique<LiveHost>(options, out);
    if (!host->start())
    {
        return {};
    }

    std::fprintf(out,
                 "receiver=live second_receiver=%d second_pass=%d whole_block_4800=%d cw_cancel=%d "
                 "capture_seconds=%zu maximum_payload_octets=%zu announced_gaps=%zu\n",
                 options.second_receiver ? 1 : 0, options.second_pass ? 1 : 0, options.whole_block_4800 ? 1 : 0, options.cw_cancel ? 1 : 0, options.capture_seconds, options.maximum_payload_octets,
                 options.announced.size());

    // The capture, a block at a time; an announced gap is raised at the boundary
    // of the block its position falls in, before that block, as the file source
    // reports its mock cut.
    std::array<float, block_samples> block{};
    std::size_t next_gap = 0U;
    for (std::size_t offset = 0U; offset < samples.size() && host->status().has_value() && !host->stop_requested(); offset += block_samples)
    {
        while (next_gap < options.announced.size() && options.announced[next_gap].at_sample < offset + block_samples)
        {
            host->announce_gap(options.announced[next_gap].report_frames);
            ++next_gap;
        }
        const auto count = std::min(block_samples, samples.size() - offset);
        std::copy_n(samples.begin() + static_cast<std::ptrdiff_t>(offset), count, block.begin());
        std::fill(block.begin() + static_cast<std::ptrdiff_t>(count), block.end(), 0.0F);
        host->play_block(block);
    }

    // The tail: silence until the receivers are back in search and the DTE is
    // quiet, within the bounds.
    const auto seconds_to_blocks = [](double seconds) { return static_cast<std::uint64_t>(std::ceil(seconds * static_cast<double>(blocks_per_second))); };
    const auto minimum_tail = seconds_to_blocks(options.minimum_tail_seconds);
    const auto settle = seconds_to_blocks(options.settle_seconds);
    const auto maximum_tail = std::max(minimum_tail, seconds_to_blocks(options.maximum_tail_seconds));
    block = {};
    bool settled = false;
    for (std::uint64_t tail = 0U; tail < maximum_tail && host->status().has_value() && !host->stop_requested(); ++tail)
    {
        host->play_block(block);
        if (tail + 1U >= minimum_tail && host->quiet_for(settle))
        {
            settled = true;
            break;
        }
    }
    host->finish();

    if (!host->status().has_value())
    {
        std::fprintf(stderr, "%s\n", host->status().error().c_str());
    }
    auto summary = host->summary();
    summary.settled = settled;
    std::fprintf(out,
                 "live_summary bursts=%zu exact_payloads=%zu late_octets=%zu "
                 "blocks=%llu settled=%d second_pass_runs=%u second_pass_chosen=%u second_pass_dropped=%u second_pass_failed=%u "
                 "completion_jobs=%u completion_cut_short=%u deadline_hits=%u max_job_depth=%u\n",
                 summary.bursts, summary.exact_payloads, summary.late_octets, static_cast<unsigned long long>(summary.blocks), settled ? 1 : 0, summary.second_pass_runs, summary.second_pass_chosen,
                 summary.second_pass_dropped, summary.second_pass_failed, summary.completion_jobs, summary.completion_cut_short, summary.completion_deadline_hits, summary.completion_max_depth);
    std::fprintf(out, "%s\n", group_quality_line(host->primary_counters()).c_str());
    return summary;
}

} // namespace campaign_tools
