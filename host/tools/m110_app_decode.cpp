// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#include "common/host_critical_error.hpp"

// Offline application receiver for 48 kHz mono WAV captures.
//
// Both profiles feed the streaming body receiver in 240-sample strides. The
// adaptive profile delivers its DFE/Viterbi payload. The SISO profile retains
// the tapped half-symbol stream and runs the core's whole-burst turbo decoder;
// it selects the adaptive copy only when that copy alone has an exact EOM.
// Output is capped by --maximum-payload-octets in either case.
//
// SISO defaults: four turbo iterations, channel re-estimation enabled, seeded
// channel estimate, a three-symbol minimum anchor delay, two-bit turbo EOM
// tolerance and exact adaptive EOM matching. Its loss-of-lock and unproductive
// release backstops are disabled unless explicitly configured. At capture end
// an open burst is finalized so the turbo decoder sees its completed blocks.
//
// The output and exit-status contract is described in README.md. The optional
// live profile uses the same core streaming decoder through live_receiver.

#include "burst_reference.hpp"
#include "capture_edits.hpp"
#include "channel_fit.hpp"
#include "json_text.hpp"
#include "live_receiver.hpp"
#include "modem/m110a/body_receive_stream.hpp"
#include "modem/m110a/body_waveform.hpp"
#include "modem/m110a/demapper.hpp"
#include "modem/m110a/receive_input_stage.hpp"
#include "modem/m110a/serial_burst_capture.hpp"
#include "modem/m110a/serial_burst_decode.hpp"
#include "modem/m110a/streaming_burst_decoder.hpp"
#include "modem/m110a/transmitter.hpp"
#include "modem/m110a/turbo_burst_decoder.hpp"
#include "modem/m110a/turbo_equalizer.hpp"
#include "modem/m110a/two_pass_receiver.hpp"
#include "modem/m110a/two_pass_selection.hpp"
#include "sha256.hpp"
#include "whole_burst_delivery.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

constexpr std::size_t capture_block_samples = 240U;
// The tapped-stream history the burst buffer is seeded from: at least the
// receiver's own 4096-symbol ring, since the training that ends in
// on_burst_begin may lag the boundary by up to the ring.
constexpr std::size_t history_symbols = 8192U;
// The linear burst buffer starts this many symbols before the body boundary
// (the preamble tail the engine cancels as known symbols).
constexpr std::size_t preamble_reach_symbols = modem::m110a::turbo_burst_preamble_tail_symbols;
// The engine's neighbour window past a block's last symbol (lag_maximum_ at
// the {32,6} geometry); a probe waits for it so its values are the batch
// schedule's.
constexpr std::size_t lag_reach_symbols = 16U;
constexpr std::size_t turbo_loss_of_lock_frames_disabled = 1000000U;
constexpr float two_pi = 6.2831853071795864769F;

// Where the report goes: stdout, or a null sink while the two-pass receiver's second pass
// runs its own receiver (only the selected pass prints under the rx_decode contract).
std::FILE* g_out = stdout;

[[nodiscard]] std::FILE* null_sink()
{
#ifdef _WIN32
    static std::FILE* sink = std::fopen("NUL", "w");
#else
    static std::FILE* sink = std::fopen("/dev/null", "w");
#endif
    return sink != nullptr ? sink : stdout;
}

bool read_exact(std::ifstream& input, void* destination, std::size_t size)
{
    return static_cast<bool>(input.read(static_cast<char*>(destination), static_cast<std::streamsize>(size)));
}

bool skip_bytes(std::ifstream& input, std::uint32_t size)
{
    input.seekg(size, std::ios::cur);
    return input.good();
}

// The rx_decode WAV contract: 48 kHz mono, PCM16, PCM24 or IEEE float32.
bool read_supported_wav(const char* path, std::vector<float>& samples)
{
    std::ifstream input{path, std::ios::binary};
    std::array<char, 4> id{};
    std::uint32_t riff_size{};

    if (!input || !read_exact(input, id.data(), id.size()) || std::memcmp(id.data(), "RIFF", 4U) != 0 || !read_exact(input, &riff_size, sizeof(riff_size)) ||
        !read_exact(input, id.data(), id.size()) || std::memcmp(id.data(), "WAVE", 4U) != 0)
    {
        return false;
    }

    std::uint16_t format{};
    std::uint16_t channels{};
    std::uint32_t sample_rate_hz{};
    std::uint16_t bits_per_sample{};
    std::vector<char> data;

    while (input && (format == 0U || data.empty()))
    {
        std::uint32_t chunk_size{};

        if (!read_exact(input, id.data(), id.size()) || !read_exact(input, &chunk_size, sizeof(chunk_size)))
        {
            break;
        }

        if (std::memcmp(id.data(), "fmt ", 4U) == 0)
        {
            std::uint32_t byte_rate{};
            std::uint16_t block_alignment{};

            if (chunk_size < 16U || !read_exact(input, &format, sizeof(format)) || !read_exact(input, &channels, sizeof(channels)) || !read_exact(input, &sample_rate_hz, sizeof(sample_rate_hz)) ||
                !read_exact(input, &byte_rate, sizeof(byte_rate)) || !read_exact(input, &block_alignment, sizeof(block_alignment)) || !read_exact(input, &bits_per_sample, sizeof(bits_per_sample)) ||
                (chunk_size > 16U && !skip_bytes(input, chunk_size - 16U)))
            {
                return false;
            }
        }
        else if (std::memcmp(id.data(), "data", 4U) == 0)
        {
            data.resize(chunk_size);

            if (!read_exact(input, data.data(), data.size()))
            {
                return false;
            }

            if ((chunk_size & 1U) != 0U && !skip_bytes(input, 1U))
            {
                return false;
            }
        }
        else if (!skip_bytes(input, chunk_size))
        {
            return false;
        }
    }

    if (channels != 1U || sample_rate_hz != modem::m110a::body_audio_sample_rate_hz || data.empty())
    {
        return false;
    }

    if (format == 3U && bits_per_sample == 32U && data.size() % sizeof(float) == 0U)
    {
        samples.resize(data.size() / sizeof(float));
        std::memcpy(samples.data(), data.data(), data.size());
        return true;
    }

    if (format == 1U && bits_per_sample == 16U && data.size() % sizeof(std::int16_t) == 0U)
    {
        samples.resize(data.size() / sizeof(std::int16_t));

        for (std::size_t index = 0U; index < samples.size(); ++index)
        {
            std::int16_t sample{};
            std::memcpy(&sample, data.data() + index * sizeof(sample), sizeof(sample));
            samples[index] = static_cast<float>(sample) / 32768.0F;
        }

        return true;
    }

    if (format == 1U && bits_per_sample == 24U && data.size() % 3U == 0U)
    {
        samples.resize(data.size() / 3U);

        for (std::size_t index = 0U; index < samples.size(); ++index)
        {
            const auto offset = index * 3U;
            const auto byte0 = static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset]));
            const auto byte1 = static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 1U]));
            const auto byte2 = static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 2U]));
            auto sample = static_cast<std::int32_t>(byte0 | (byte1 << 8U) | (byte2 << 16U));

            if ((sample & 0x00800000) != 0)
            {
                sample |= static_cast<std::int32_t>(0xFF000000U);
            }

            samples[index] = static_cast<float>(sample) / 8388608.0F;
        }

        return true;
    }

    return false;
}

bool read_file(const char* path, std::vector<std::uint8_t>& bytes)
{
    std::ifstream input{path, std::ios::binary};

    if (!input)
    {
        return false;
    }

    bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    return true;
}

const char* interleave_name(modem::common::BodyInterleave interleave) noexcept
{
    switch (interleave)
    {
    case modem::common::BodyInterleave::long_block:
        return "long";

    case modem::common::BodyInterleave::short_block:
        return "short";

    default:
        return "zero";
    }
}

const char* timing_rate_mode_name(modem::m110a::TimingRateMode mode) noexcept
{
    switch (mode)
    {
    case modem::m110a::TimingRateMode::tracking:
        return "tracking";
    case modem::m110a::TimingRateMode::frozen:
        return "frozen";
    case modem::m110a::TimingRateMode::held:
    default:
        return "held";
    }
}

const char* fault_name(modem::m110a::BodyReceiveFault fault) noexcept
{
    switch (fault)
    {
    case modem::m110a::BodyReceiveFault::none:
        return "none";

    case modem::m110a::BodyReceiveFault::data_overflow:
        return "data_overflow";

    case modem::m110a::BodyReceiveFault::missing_eom:
        return "missing_eom";

    case modem::m110a::BodyReceiveFault::loss_of_lock:
        return "loss_of_lock";

    case modem::m110a::BodyReceiveFault::maximum_duration:
        return "maximum_duration";

    case modem::m110a::BodyReceiveFault::stream_discontinuity:
        return "stream_discontinuity";

    case modem::m110a::BodyReceiveFault::training_failure:
        return "training_failure";

    case modem::m110a::BodyReceiveFault::new_preamble:
        return "new_preamble";

    default:
        return "internal_error";
    }
}

std::size_t count_symbol_errors(modem::common::IQSampleSpan equalized, modem::common::BitSpan expected) noexcept
{
    const auto count = std::min(equalized.size(), expected.size());
    std::size_t errors{};

    for (std::size_t index = 0U; index < count; ++index)
    {
        errors += modem::m110a::psk8_hard_demapper(equalized[index]) == expected[index] ? 0U : 1U;
    }

    return errors + std::max(equalized.size(), expected.size()) - count;
}

void print_symbol_error_profile(modem::common::IQSampleSpan equalized, modem::common::BitSpan expected) noexcept
{
    constexpr std::size_t profile_symbols = 720U;
    const auto count = std::min(equalized.size(), expected.size());
    std::fprintf(g_out, "  reference_symbol_error_profile=");

    for (std::size_t first = 0U; first < count; first += profile_symbols)
    {
        const auto chunk = std::min(profile_symbols, count - first);
        const auto errors = count_symbol_errors(equalized.subspan(first, chunk), expected.subspan(first, chunk));
        std::fprintf(g_out, "%s%zu/%zu", first == 0U ? "" : ",", errors, chunk);
    }

    std::fprintf(g_out, "\n");
}

// The transmitted body tribits of the expected payload in a mode (rx_decode's
// make_reference_transmission): the turbo observer's per-block symbol-error
// diagnostics compare the equalized symbols with them.
bool make_reference_tribits(modem::m110a::BodyMode mode, std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& body_tribits)
{
    body_tribits.clear();
    const auto plan_result = modem::m110a::body_transmission_plan(mode, payload.size());

    if (!plan_result)
    {
        return false;
    }

    const auto plan = plan_result.value();
    std::vector<std::uint8_t> framed(plan.framed_bits);
    std::vector<std::uint8_t> transmitted(plan.transmitted_symbols);
    std::vector<std::uint8_t> coded(plan.block.coded_bits);
    std::vector<std::uint8_t> matrix(plan.block.coded_bits);
    std::vector<std::uint8_t> interleaved(plan.block.coded_bits);
    std::vector<float> audio(plan.audio_samples);
    const auto status = modem::m110a::generate_body_transmission_audio(plan, payload, {framed, transmitted, coded, matrix, interleaved}, audio);

    if (!status.is_ok())
    {
        return false;
    }

    body_tribits.assign(transmitted.begin() + static_cast<std::ptrdiff_t>(plan.preamble_symbols), transmitted.end());
    return true;
}

enum class Engine : std::uint8_t
{
    adaptive,
    siso,
};

struct Options
{
    const char* capture{};
    std::vector<std::uint8_t> expected;
    bool expect_enabled{};
    std::size_t minimum_exact{1U};
    bool minimum_exact_set{};
    std::size_t maximum_clipped{std::numeric_limits<std::size_t>::max()};
    bool single_burst{};           // stop after the first burst (--single-burst, or --two-pass in whole-burst mode)
    bool single_burst_requested{}; // --single-burst itself: the only form the live mode takes
    Engine engine{Engine::siso};
    // The whole-block 4800 route (the product default under the turbo engine):
    // a 4800 burst's captured audio is decoded at burst end by the whole-block
    // entry (data-aided re-anchor + geometry race + sequence detector). off =
    // the streaming receiver's own 4800 bytes.
    bool whole_block_4800{true};
    bool cw_cancel{};              // the input stage's canceller (--cw-cancel)
    bool no_cw_cancel{};           // --no-cw-cancel: the live mode's before side
    std::string conditioned_out{}; // --conditioned-out: pass 1's conditioned capture as raw float32
    // : the 75 bps group quality thresholds for the live mode's receivers
    // (the whole-burst mode's go straight into config); left at the sentinels, the core's defaults stand.
    float group_error{-1.0F};
    float group_margin{-2.0F};
    // The re-encode check : the octets a decode of this capture delivered, framed and
    // encoded again and compared with the body symbols the receiver's own front end produced.
    bool reencode{};
    std::vector<std::uint8_t> reencode_octets{};
    std::string reencode_out{};     // --reencode-out: the JSON report (m110-reencode-check/2)
    std::string reencode_symbols{}; // --reencode-symbols: a desk-check dump, <path>.rx.c64 (the carrier-corrected tapped symbols) and <path>.ref.c64 (the reference), complex float32
    std::size_t reencode_taps{};    // --reencode-taps: the channel fit's taps; 0 = from the burst's delay spread
    std::size_t reencode_burst{};   // --reencode-burst: the burst (index in this capture) the octets belong to; every other burst is not screened
    bool reencode_gap{};            // --reencode-gap: the capture is known to hold a gap inside the burst (a clip's sidecar says so): not screened
    // The re-encode screen compares decoded data with the received symbols.
    // Its threshold is an experimental heuristic, not a payload correctness
    // verdict. A short or unequally decoded body is suspect regardless of the
    // score. Captures with gaps or unbound payloads are not screened.
    float reencode_threshold{0.45F};
    bool payload_hex{}; // --payload-hex: the passes' octets in the clear on the two_pass_payload lines (their SHA-256 otherwise)
    std::size_t silence_blocks{400U};
    bool profile{};
    bool diag_turbo{};
    // Turbo engine options (rx_decode's names and defaults).
    std::size_t turbo_iterations{4U};
    bool turbo_reestimate{true};
    modem::m110a::TurboSeedFrequency turbo_seed_frequency{modem::m110a::TurboSeedFrequency::arbitrate};
    bool turbo_noise_fitted{};
    modem::m110a::TurboProbeRows turbo_rows{modem::m110a::TurboProbeRows::automatic};
    std::size_t turbo_eom_errors{2U};
    // Genie data-aided channel estimation. Turbo
    // engine only: feeds solve_anchor's CIR least-squares rows the TRUE
    // transmitted symbols (perfect data-aided estimation) while detection/decoding
    // stay on the real beliefs. Requires --expect-file (the reference tribits).
    bool genie_data_aided_ce{};
    // --genie-reject-wrong : oracle-gated reject of decision-directed CE
    // rows whose data symbol's MAP decision is wrong (no substitution). Requires
    // --expect-file; isolates wrong-but-confident decision contamination in the CE.
    bool genie_reject_wrong{};
    // --genie-support : dominant/truncated-CIR genie. Path to a
    // cir_maximum_taps-byte active-tap mask (1 = estimate this T/2 tap, 0 = force 0);
    // the CIR LS then estimates only the active dimensions. Truth-free coefficients.
    std::string genie_support_path;
    // Errors-in-variables / EM channel estimation (--turbo-eiv).
    bool eiv_channel_estimation{};
    // Strict EM: uniform (noise-only) weighting (--turbo-eiv-strict).
    bool eiv_uniform_weight{};
    // Forward/backward CIR smoothing strength (--turbo-cir-smoothing F).
    float turbo_cir_smoothing{0.0F};
    // Adaptive (Doppler-aware) smoothing sensitivity (--turbo-cir-adaptive F).
    float turbo_cir_adaptive{0.0F};
    // noise-floor-relative adaptive smoothing (--turbo-cir-noise-aware).
    bool turbo_cir_noise_aware{};
    // robust/outlier-gated CIR LS threshold K (--turbo-cir-robust K; 0 = off).
    float turbo_cir_robust{0.0F};
    // Fast-fade cutoff: disable smoothing when rel exceeds this (--turbo-cir-cutoff; 0=off).
    float turbo_cir_cutoff{0.0F};
    // Physical-channel projection: --genie-phys <file> injects
    // the per-anchor T/2 CIRs from a prior dump (a G-DA-CE run on the noise-free
    // waveform) as the known channel; --genie-phys-dump <file> writes this
    // decode's converged per-anchor CIRs for that purpose. Turbo engine only.
    std::string genie_phys_path;
    std::string genie_phys_dump_path;
    // --genie-phys-reref: re-reference the injected CIR into this run's carrier
    // frame using the dump's per-anchor theta_start. Off = inject
    // taps verbatim (self-inject identity test, where the frames already match).
    bool genie_phys_reref{};
    // --erasure a-b[,c-d]...: the fade erasure bound's measurement (terminal 's fade
    // case, the 144212Z clip). Clip seconds; the body symbols under each range are
    // erased at the turbo decoder (TurboEqualizerOptions::erasure_mask) on every
    // iteration, so the decoder sees no channel evidence for them while the equalizer
    // runs as it does. Whole-burst siso mode only (the burst tap's engine); the live
    // receiver has no such seam. The mask is derived per burst from the burst's
    // first_body_symbol and printed as an erasure line.
    std::vector<std::pair<double, double>> erasure_seconds;
    // --genie-sync (G-sync rung): force this run's per-anchor carrier frame (theta_start +
    // frequency) to the dump run's, instead of re-referencing into this run's own (unreliable
    // at the brink) frame. Used with --genie-phys to make cross-run injection valid at the cliff.
    bool genie_sync{};
    // The two-pass receiver (): after the first burst's decode, pass 2
    // rebuilds the burst from its bytes, measures the transmit clock, re-samples the capture
    // and decodes it again with the timing tracker off; rule C keeps one of the two. Implies
    // --single-burst. The search is the core's: grid (every 250 ppm to the limit, 1000
    // by default) or fine1500 (one search over +-1500 ppm, the fine-search profile).
    bool two_pass{};
    bool timing_rate_bound_given{}; // --timing-rate-bound was given, so --timing-rate-hold keeps it
    // Pass 2 is anchored on pass 1's preamble, as the streaming decoder anchors it ().
    // --two-pass-anchor-sample N: a test seam that names the anchor's capture sample instead.
    std::optional<std::uint64_t> two_pass_anchor_sample{};
    double two_pass_clock_offset_ppm{}; // --two-pass-clock-offset-ppm: a test seam for pass 2's tolerance
    modem::m110a::ClockSearch two_pass_search{modem::m110a::ClockSearch::grid};
    std::uint32_t two_pass_grid_ppm{modem::m110a::default_grid_limit_ppm};
    // Streaming receiver configuration and which fields the command line set.
    modem::m110a::BodyReceiveStreamConfig config{};
    bool anchor_minimum_set{};
    bool loss_of_lock_frames_set{};
    bool unproductive_release_set{};
    bool seed_set{};
    // The live mode ( step 3): the shipped receive path from the WAV, the tool
    // playing the host (live_receiver.hpp); the capture edits it takes (capture_edits.hpp); its
    // per-burst JSON lines. The whole-burst mode above is unchanged.
    bool receiver_live{};
    bool second_receiver{true};
    bool deliver_all{};               // --deliver-all: every judged lane candidate is delivered (the gate's counterfactuals)
    bool completion_inline{};         // --completion-inline: the completion jobs run on the decode side (the board's way)
    std::string lanes_figure{"best"}; // --lanes-figure best|probe|pass: the screen's figure (pass: the stream pass's symbols lead when it ran)
    double completion_deadline_seconds{static_cast<double>(
        ::modem::m110a::completion_deadline_bound_seconds)}; // --completion-deadline <s>: the backstop's bound (the core's), main's product out by then whatever the job decided (0 = none)
    bool second_pass{true};
    std::vector<campaign_tools::CaptureEdit> edits;
    std::string json_path;
};

bool parse_size(const char* text, std::size_t& value)
{
    const std::string_view view{text};
    const auto result = std::from_chars(view.data(), view.data() + view.size(), value);
    return result.ec == std::errc{} && result.ptr == view.data() + view.size();
}

bool parse_float(const char* text, float& value)
{
    char* end{};
    value = std::strtof(text, &end);
    return end != text && *end == '\0';
}

// A double from all of the text, or false.
bool parse_double(std::string_view text, double& value)
{
    const auto* end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, value);
    return error == std::errc{} && stop == end;
}

// --erasure's ranges: a-b[,c-d]... in clip seconds, each 0 <= a < b.
bool parse_erasure_ranges(std::string_view text, std::vector<std::pair<double, double>>& ranges)
{
    ranges.clear();

    while (!text.empty())
    {
        const auto comma = text.find(',');
        const auto item = text.substr(0U, comma);
        const auto dash = item.find('-');
        double from{};
        double to{};

        if (dash == std::string_view::npos || !parse_double(item.substr(0U, dash), from) || !parse_double(item.substr(dash + 1U), to) || from < 0.0 || !(from < to))
        {
            return false;
        }

        ranges.emplace_back(from, to);

        if (comma == std::string_view::npos)
        {
            break;
        }

        text.remove_prefix(comma + 1U);
    }

    return !ranges.empty();
}

void print_usage()
{
    std::fprintf(
        stderr,
        "usage: m110_app_decode <capture.wav> [--expect-ascii <text> | --expect-file <path>] [--minimum-exact <count>] [--maximum-clipped <count>]\n"
        "       [--single-burst] [--engine adaptive|siso] [--turbo-iterations N] [--turbo-reestimate on|off]\n"
        "       [--turbo-seed-frequency arbitrate|tracker|acquisition] [--turbo-noise held|fitted] [--turbo-rows auto|clean|weighted] [--diag-turbo]\n"
        "       [--eom-errors N] [--stream-eom-errors N] [--anchor earliest|acquired] [--anchor-minimum N] [--anchor-maximum N] [--seed on|off] [--maximum-payload-octets N]\n"
        "       [--loss-of-lock-frames N] [--loss-of-lock-error F] [--silence-blocks N] [--profile]\n"
        "       [--cw-cancel] [--no-cw-cancel] [--conditioned-out <path.f32>] [--timing-track] [--timing-track-ki F] [--timing-rate-bound F] [--timing-rate-hold F] [--whole-block-4800 on|off]\n"
        "       [--group-error F] [--group-margin F]   (the 75 bps group quality thresholds; the stream_summary and live_summary carry the group histograms)\n"
        "       [--reencode <octets.bin>] [--reencode-out <report.json>] [--reencode-taps N] [--reencode-threshold F] [--reencode-burst N] [--reencode-gap] [--payload-hex]\n"
        "         (the octets re-encoded against the tapped body symbols after the receiver's own sync; reencode/reencode_block lines)\n"
        "       [--turbo-cir-smoothing F] [--turbo-cir-adaptive F] [--turbo-cir-noise-aware] [--turbo-cir-robust K] [--turbo-cir-cutoff F]\n"
        "       [--erasure a-b[,c-d]...]   (clip seconds erased at the turbo decoder: the fade erasure bound; whole-burst siso mode)\n"
        "       [--unproductive-release-frames N] [--release-on-new-preamble on|off]   (modem-core; siso default backstop 0, adaptive 250)\n"
        "       [--two-pass] [--two-pass-search fine1500|grid] [--two-pass-grid-ppm N] [--two-pass-anchor-sample N] [--two-pass-clock-offset-ppm N]\n"
        "         (pass 2 from pass 1's bytes, rule C)\n"
        "       [--receiver whole-burst|live] [--second-receiver on|off] [--deliver-all] [--second-pass on|off] [--cut <frame>:<frames>[:announced[=N]]]... [--insert "
        "<frame>:<frames>[:zeros|repeat]]...\n"
        "       [--json <path>]   (the product's live receive path from the WAV, this tool as the host)\n"
        "       (--impulse-* is rejected: the impulse blanker was removed from modem-core)\n"
        "\n"
        "The application's receiver stack (BodyReceiveStream, 240-sample strides) as a decoder; prints the m110_rx_decode contract.\n"
        "  --engine siso (default): the whole-burst turbo engine from the receiver's burst tap; the payload is\n"
        "      the turbo decoder's. PC-profile defaults for this engine: seed-only channel estimate on, anchor minimum path delay 3,\n"
        "      turbo EOM tolerance 2 (--eom-errors), receiver DFE EOM matcher exact (--stream-eom-errors 0), and the receiver's\n"
        "      loss-of-lock release DISABLED (--loss-of-lock-frames 1000000): a short probe-error release budget releases on\n"
        "      governed 1 Hz fades and would cut the bursts the turbo engine exists to decode; a burst whose EOM the DFE never reads\n"
        "      runs to the receiver's block cap or the end of the capture (ended by an explicit abort). --equalizer is an alias.\n"
        "  --engine adaptive: the receiver's own DFE + Viterbi bytes (package C; the embedded profile's calibration).\n"
        "  --single-burst: stop after the first burst that reached the body (the campaign contract). Bursts are numbered 0, 1, ...\n"
        "  --minimum-exact defaults to 1 with an expectation, 0 without. --force-mode is not available: the receiver autobauds.\n"
        "  --receiver live: both receivers, the streaming burst decoder, the arbiter, the selection and the capture routes run from the WAV\n"
        "      with this tool as the host, paced by the file. --cut and --insert edit the capture in memory before the receiver sees it\n"
        "      (frames in the original capture; a cut is unannounced unless :announced, an insertion is never announced). --json writes\n"
        "      one line per burst. The whole-burst mode (the default) is unchanged.\n"
        "  --two-pass: the two-pass receiver on the first burst (implies --single-burst). Pass 1 is this decoder as configured; its\n"
        "      bytes rebuild the burst, the transmit clock is measured against it, the capture is re-sampled onto the clock and\n"
        "      decoded again with the timing tracker off; rule C (an exact EOM, then the re-encode agreement, the product only on a\n"
        "      strictly higher one) picks the pass whose verdict prints. Lines two_pass pass=1|2, two_pass_clock and two_pass_choice\n"
        "      carry each pass's figures and the clock; the search is grid (every 250 ppm to --two-pass-grid-ppm, 1000) or fine1500.\n");
}

bool parse_options(int argc, char** argv, Options& options)
{
    if (argc < 2)
    {
        return false;
    }

    options.capture = argv[1];

    for (int index = 2; index < argc; ++index)
    {
        const std::string_view option{argv[index]};
        const auto value = [&]() -> const char*
        {
            if (index + 1 >= argc)
            {
                std::fprintf(stderr, "%s needs a value\n", argv[index]);
                return nullptr;
            }

            return argv[++index];
        };

        if (option == "--expect-ascii")
        {
            const auto* text = value();

            if (text == nullptr || options.expect_enabled)
            {
                return false;
            }

            const std::string_view view{text};
            options.expected.assign(view.begin(), view.end());
            options.expect_enabled = true;
        }
        else if (option == "--expect-file")
        {
            const auto* path = value();

            if (path == nullptr || options.expect_enabled || !read_file(path, options.expected))
            {
                std::fprintf(stderr, "failed to read expected payload %s\n", path != nullptr ? path : "<missing>");
                return false;
            }

            options.expect_enabled = true;
        }
        else if (option == "--minimum-exact")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.minimum_exact))
            {
                return false;
            }

            options.minimum_exact_set = true;
        }
        else if (option == "--maximum-clipped")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.maximum_clipped))
            {
                return false;
            }
        }
        else if (option == "--single-burst")
        {
            options.single_burst = true;
            options.single_burst_requested = true;
        }
        else if (option == "--receiver")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            if (text != nullptr && std::string_view{text} == "live")
            {
                options.receiver_live = true;
            }
            else if (text != nullptr && std::string_view{text} == "whole-burst")
            {
                options.receiver_live = false;
            }
            else
            {
                std::fprintf(stderr, "--receiver expects whole-burst|live\n");
                return false;
            }
        }
        else if (option == "--second-pass")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            if (text != nullptr && std::string_view{text} == "on")
            {
                options.second_pass = true;
            }
            else if (text != nullptr && std::string_view{text} == "off")
            {
                options.second_pass = false;
            }
            else
            {
                std::fprintf(stderr, "--second-pass expects on|off\n");
                return false;
            }
        }
        else if (option == "--second-receiver")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            if (text != nullptr && std::string_view{text} == "on")
            {
                options.second_receiver = true;
            }
            else if (text != nullptr && std::string_view{text} == "off")
            {
                options.second_receiver = false;
            }
            else
            {
                std::fprintf(stderr, "--second-receiver expects on|off\n");
                return false;
            }
        }
        else if (option == "--deliver-all")
        {
            options.deliver_all = true;
        }
        else if (option == "--completion-inline")
        {
            options.completion_inline = true;
        }
        else if (option == "--lanes-figure")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            if (text == nullptr || (std::string_view{text} != "best" && std::string_view{text} != "probe" && std::string_view{text} != "pass"))
            {
                std::fprintf(stderr, "--lanes-figure expects best|probe|pass\n");
                return false;
            }
            options.lanes_figure = text;
        }
        else if (option == "--completion-deadline")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            if (text == nullptr || std::sscanf(text, "%lf", &options.completion_deadline_seconds) != 1 || options.completion_deadline_seconds < 0.0)
            {
                std::fprintf(stderr, "--completion-deadline expects seconds (0 = none)\n");
                return false;
            }
        }
        else if (option == "--cut" || option == "--insert")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            const auto parsed = option == "--cut" ? campaign_tools::parse_cut(text) : campaign_tools::parse_insert(text);
            if (!parsed)
            {
                // The parser's message already names the option.
                if (text == nullptr)
                {
                    std::fprintf(stderr, "%s: expects a value\n", option == "--cut" ? "--cut" : "--insert");
                }
                else
                {
                    std::fprintf(stderr, "%s\n", parsed.error().c_str());
                }
                return false;
            }
            options.edits.push_back(*parsed);
        }
        else if (option == "--json")
        {
            const char* text = index + 1 < argc ? argv[++index] : nullptr;
            if (text == nullptr)
            {
                std::fprintf(stderr, "--json expects a path\n");
                return false;
            }
            options.json_path = text;
        }
        else if (option == "--whole-block-4800")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "on")
            {
                options.whole_block_4800 = true;
            }
            else if (choice == "off")
            {
                options.whole_block_4800 = false;
            }
            else
            {
                return false;
            }
        }
        else if (option == "--force-mode")
        {
            std::fprintf(stderr, "--force-mode is not available: the streaming receiver autobauds from the preamble\n");
            return false;
        }
        else if (option == "--engine" || option == "--equalizer")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "adaptive")
            {
                options.engine = Engine::adaptive;
            }
            else if (choice == "siso")
            {
                options.engine = Engine::siso;
            }
            else
            {
                std::fprintf(stderr, "%s expects adaptive|siso\n", argv[index - 1]);
                return false;
            }
        }
        else if (option == "--turbo-iterations")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.turbo_iterations) || options.turbo_iterations == 0U)
            {
                return false;
            }
        }
        else if (option == "--turbo-reestimate")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "on")
            {
                options.turbo_reestimate = true;
            }
            else if (choice == "off")
            {
                options.turbo_reestimate = false;
            }
            else
            {
                std::fprintf(stderr, "--turbo-reestimate expects on|off\n");
                return false;
            }
        }
        else if (option == "--genie-ce" || option == "--genie-da-ce")
        {
            // Unified genie-ladder flag (shared with 110D Appendix-D, see
            // the comparison). --genie-da-ce is the
            // deprecated alias, kept byte-exact so existing harnesses/drivers still run.
            options.genie_data_aided_ce = true;
        }
        else if (option == "--genie-reject-wrong")
        {
            options.genie_reject_wrong = true;
        }
        else if (option == "--genie-support")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--genie-support expects a tap-mask file path\n");
                return false;
            }

            options.genie_support_path = text;
        }
        else if (option == "--turbo-eiv")
        {
            options.eiv_channel_estimation = true;
        }
        else if (option == "--turbo-eiv-strict")
        {
            options.eiv_channel_estimation = true;
            options.eiv_uniform_weight = true;
        }
        else if (option == "--turbo-cir-smoothing")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--turbo-cir-smoothing expects a value\n");
                return false;
            }

            options.turbo_cir_smoothing = std::strtof(text, nullptr);
        }
        else if (option == "--turbo-cir-adaptive")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--turbo-cir-adaptive expects a value\n");
                return false;
            }

            options.turbo_cir_adaptive = std::strtof(text, nullptr);
        }
        else if (option == "--turbo-cir-noise-aware")
        {
            options.turbo_cir_noise_aware = true;
        }
        else if (option == "--turbo-cir-robust")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--turbo-cir-robust expects a value (K threshold, e.g. 6)\n");
                return false;
            }

            options.turbo_cir_robust = std::strtof(text, nullptr);
        }
        else if (option == "--turbo-cir-cutoff")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--turbo-cir-cutoff expects a value (rel threshold, e.g. 2)\n");
                return false;
            }

            options.turbo_cir_cutoff = std::strtof(text, nullptr);
        }
        else if (option == "--genie-phys")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--genie-phys expects a CIR dump file path\n");
                return false;
            }

            options.genie_phys_path = text;
        }
        else if (option == "--genie-phys-dump")
        {
            const auto* text = value();

            if (text == nullptr)
            {
                std::fprintf(stderr, "--genie-phys-dump expects an output file path\n");
                return false;
            }

            options.genie_phys_dump_path = text;
        }
        else if (option == "--erasure")
        {
            const auto* text = value();

            if (text == nullptr || !parse_erasure_ranges(text, options.erasure_seconds))
            {
                std::fprintf(stderr, "--erasure expects a-b[,c-d]... in clip seconds, each a < b\n");
                return false;
            }
        }
        else if (option == "--genie-phys-reref")
        {
            options.genie_phys_reref = true;
        }
        else if (option == "--genie-sync")
        {
            options.genie_sync = true;
        }
        else if (option == "--turbo-seed-frequency")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "arbitrate")
            {
                options.turbo_seed_frequency = modem::m110a::TurboSeedFrequency::arbitrate;
            }
            else if (choice == "tracker")
            {
                options.turbo_seed_frequency = modem::m110a::TurboSeedFrequency::tracker;
            }
            else if (choice == "acquisition")
            {
                options.turbo_seed_frequency = modem::m110a::TurboSeedFrequency::acquisition;
            }
            else
            {
                std::fprintf(stderr, "--turbo-seed-frequency expects arbitrate|tracker|acquisition\n");
                return false;
            }
        }
        else if (option == "--turbo-noise")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "held")
            {
                options.turbo_noise_fitted = false;
            }
            else if (choice == "fitted")
            {
                options.turbo_noise_fitted = true;
            }
            else
            {
                std::fprintf(stderr, "--turbo-noise expects held|fitted\n");
                return false;
            }
        }
        else if (option == "--turbo-rows")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "auto")
            {
                options.turbo_rows = modem::m110a::TurboProbeRows::automatic;
            }
            else if (choice == "clean")
            {
                options.turbo_rows = modem::m110a::TurboProbeRows::clean;
            }
            else if (choice == "weighted")
            {
                options.turbo_rows = modem::m110a::TurboProbeRows::weighted;
            }
            else
            {
                std::fprintf(stderr, "--turbo-rows expects auto|clean|weighted\n");
                return false;
            }
        }
        else if (option == "--diag-turbo")
        {
            options.diag_turbo = true;
        }
        else if (option == "--eom-errors")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.turbo_eom_errors) || options.turbo_eom_errors > modem::m110a::body_eom_bits)
            {
                return false;
            }
        }
        else if (option == "--stream-eom-errors")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.config.eom_maximum_bit_errors))
            {
                return false;
            }
        }
        else if (option == "--anchor")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "earliest")
            {
                options.config.anchor_earliest_path = true;
            }
            else if (choice == "acquired")
            {
                options.config.anchor_earliest_path = false;
            }
            else
            {
                std::fprintf(stderr, "--anchor expects earliest|acquired\n");
                return false;
            }
        }
        else if (option == "--anchor-minimum")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.config.anchor_minimum_path_delay_symbols))
            {
                return false;
            }

            options.anchor_minimum_set = true;
        }
        else if (option == "--anchor-maximum")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.config.anchor_maximum_path_delay_symbols))
            {
                return false;
            }
        }
        else if (option == "--seed")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "on")
            {
                options.config.seed_channel_estimate = true;
            }
            else if (choice == "off")
            {
                options.config.seed_channel_estimate = false;
            }
            else
            {
                std::fprintf(stderr, "--seed expects on|off\n");
                return false;
            }

            options.seed_set = true;
        }
        else if (option == "--loss-of-lock-frames")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.config.loss_of_lock_frames))
            {
                return false;
            }

            options.loss_of_lock_frames_set = true;
        }
        else if (option == "--loss-of-lock-error")
        {
            const auto* text = value();

            if (text == nullptr || !parse_float(text, options.config.loss_of_lock_probe_error))
            {
                return false;
            }
        }
        else if (option == "--maximum-payload-octets")
        {
            // Raise the receiver's block cap for a long continuous run (default
            // 4096 octets ~= 13.6 s at 2400 bps). A continuous-stream BER dwell
            // (one preamble, the 2047 pattern streamed for minutes-to-an-hour,
            // one EOM) needs the block cap at or above the transmitted payload
            // so the burst ends at its real EOM rather than the default cap.
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.config.maximum_payload_octets))
            {
                return false;
            }
        }
        else if (option.starts_with("--impulse-"))
        {
            // PORT (modem-core): the flag-gated pre-RRC impulse blanker was REMOVED from
            // modem-core (BodyReceiveStreamConfig has no impulse_blank_* fields). Reject every
            // --impulse-* flag loudly instead of silently decoding without a blanker.
            std::fprintf(stderr, "%s: the impulse blanker was removed from modem-core; impulse is tested with NO blanker\n", argv[index]);
            return false;
        }
        else if (option == "--unproductive-release-frames")
        {
            // PORT (modem-core): the hard dead-lock backstop (BodyReceiveStreamConfig::
            // unproductive_release_frames, product default 250; 0 = off).
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.config.unproductive_release_frames))
            {
                return false;
            }

            options.unproductive_release_set = true;
        }
        else if (option == "--release-on-new-preamble")
        {
            // Release on a new preamble is enabled by default.
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};

            if (choice == "on")
            {
                options.config.release_on_new_preamble = true;
            }
            else if (choice == "off")
            {
                options.config.release_on_new_preamble = false;
            }
            else
            {
                std::fprintf(stderr, "--release-on-new-preamble expects on|off\n");
                return false;
            }
        }
        else if (option == "--cw-cancel")
        {
            // The input stage's tracking CW canceller ( phase 1), ahead of the
            // capture and of every receiver path, behind the stage's band-limiting pre-filter
            // (, always on); off by default in whole-burst mode, on in live mode as the host
            // has it. The conditioned stream arrives 0.75 s later; its positions are the raw
            // capture's.
            options.cw_cancel = true;
        }
        else if (option == "--no-cw-cancel")
        {
            // The live mode's switch for the canceller's before side: the stage runs its
            // pre-filter alone.
            options.cw_cancel = false;
            options.no_cw_cancel = true;
        }
        else if (option == "--conditioned-out" && index + 1 < argc)
        {
            // Whole-burst mode: the conditioned capture pass 1 made (the stage's output, raw
            // little-endian float32, one sample per raw sample), for a desk check of the stage.
            options.conditioned_out = argv[++index];
        }
        else if (option == "--group-error" || option == "--group-margin")
        {
            // : the 75 bps group quality thresholds; 0 (error) and a
            // negative value (margin) switch a test off, as in the core.
            const auto* text = value();
            float parsed{};

            if (text == nullptr || !parse_float(text, parsed))
            {
                std::fprintf(stderr, "%s expects a value\n", std::string{option}.c_str());
                return false;
            }

            (option == "--group-error" ? options.config.loss_of_lock_group_error : options.config.loss_of_lock_group_margin) = parsed;
            (option == "--group-error" ? options.group_error : options.group_margin) = parsed;
        }
        else if (option == "--reencode")
        {
            const auto* path = value();

            if (path == nullptr || !read_file(path, options.reencode_octets))
            {
                std::fprintf(stderr, "failed to read the re-encode octets %s\n", path != nullptr ? path : "<missing>");
                return false;
            }

            options.reencode = true;
        }
        else if (option == "--reencode-out" && index + 1 < argc)
        {
            options.reencode_out = argv[++index];
        }
        else if (option == "--reencode-symbols" && index + 1 < argc)
        {
            options.reencode_symbols = argv[++index];
        }
        else if (option == "--reencode-taps")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.reencode_taps) || options.reencode_taps > 32U)
            {
                std::fprintf(stderr, "--reencode-taps expects 1..32\n");
                return false;
            }
        }
        else if (option == "--reencode-threshold")
        {
            const auto* text = value();

            if (text == nullptr || !parse_float(text, options.reencode_threshold))
            {
                std::fprintf(stderr, "--reencode-threshold expects a value\n");
                return false;
            }
        }
        else if (option == "--reencode-burst")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.reencode_burst))
            {
                std::fprintf(stderr, "--reencode-burst expects the burst's index in the capture\n");
                return false;
            }
        }
        else if (option == "--payload-hex")
        {
            options.payload_hex = true;
        }
        else if (option == "--reencode-gap")
        {
            options.reencode_gap = true;
        }
        else if (option == "--timing-track")
        {
            // Flag-gated type-2 symbol-timing tracker. Adds a rate integrator to the
            // Gardner loop so a constant sample-clock (ppm) offset is tracked with zero
            // steady-state timing error, extending clock tolerance to >= +/-1000 ppm.
            // Off by default (byte-exact type-1 loop).
            options.config.timing_track_enabled = true;
        }
        else if (option == "--timing-track-ki")
        {
            const auto* text = value();
            if (text == nullptr || !parse_float(text, options.config.timing_track_integral_gain))
            {
                return false;
            }
            options.config.timing_track_enabled = true;
        }
        else if (option == "--timing-rate-bound")
        {
            // The rate integrator's cap, samples per symbol beyond 20 (100 ppm is 0.002): the
            // bound experiment of 2026-10-31, after the live tracker walked to -0.025 on fading
            // NVIS bursts whose clocks are tens of ppm. The product's default is the step budget
            // (0.20). Absent on trees without the field, where the flag is accepted and ignored.
            const auto* text = value();
            float bound = 0.0F;
            if (text == nullptr || !parse_float(text, bound) || !(bound >= 0.0F))
            {
                std::fprintf(stderr, "--timing-rate-bound expects a rate in samples per symbol (0.002 is 100 ppm)\n");
                return false;
            }
            const auto apply_bound = [&](auto& cfg)
            {
                using Cfg = std::remove_reference_t<decltype(cfg)>;
                if constexpr (requires(Cfg& x) { x.timing_track_rate_bound; })
                {
                    cfg.timing_track_rate_bound = bound;
                }
            };
            apply_bound(options.config);
            options.timing_rate_bound_given = true;
            options.config.timing_track_enabled = true;
        }
        else if (option == "--timing-rate-hold")
        {
            // Lane B's cheap check (SME 2026-10-31): the integrator holds at F (samples per
            // symbol beyond 20, the input's clock: -0.0012 for a +60 ppm pass-2 estimate) and
            // tracks from it within --timing-rate-bound around it; with no bound given the hold
            // is fixed (bound 0). Absent on trees without the field: accepted and ignored.
            const auto* text = value();
            float center = 0.0F;
            if (text == nullptr || !parse_float(text, center))
            {
                std::fprintf(stderr, "--timing-rate-hold expects a rate in samples per symbol (0.002 is 100 ppm)\n");
                return false;
            }
            const auto apply_center = [&](auto& cfg)
            {
                using Cfg = std::remove_reference_t<decltype(cfg)>;
                if constexpr (requires(Cfg& x) {
                                  x.timing_track_rate_center;
                                  x.timing_track_rate_bound;
                              })
                {
                    cfg.timing_track_rate_center = center;
                    if (!options.timing_rate_bound_given)
                    {
                        cfg.timing_track_rate_bound = 0.0F;
                    }
                }
            };
            apply_center(options.config);
            options.config.timing_track_enabled = true;
        }
        else if (option == "--timing-track-settled-ki" || option == "--timing-track-retire-rate" || option == "--timing-track-learning-symbols" || option == "--timing-track-mean-from-symbols" ||
                 option == "--timing-track-early-judge-symbols" || option == "--timing-track-early-retire-rate" || option == "--timing-track-judge-interval-symbols" ||
                 option == "--timing-track-engage-points")
        {
            // Schedule fields of the  branch (fix/issue15-timing-rate-freeze); absent on main, where the
            // flags are accepted and ignored so one tool source builds against both trees.
            const auto* text = value();
            if (text == nullptr)
            {
                return false;
            }
            float f = 0.0F;
            const bool text_option = option.ends_with("-symbols") || option == "--timing-track-engage-points";
            if (!text_option && !parse_float(text, f))
            {
                return false;
            }
            bool bad_value = false;
            // A generic lambda keeps the field references dependent, so a tree without a field
            // (main has none; f675257 has no settled gain) still compiles.
            const auto apply = [&](auto& cfg) -> bool
            {
                using Cfg = std::remove_reference_t<decltype(cfg)>;
                if constexpr (requires(Cfg& x) { x.timing_track_settled_integral_gain; })
                {
                    if (option == "--timing-track-settled-ki")
                    {
                        cfg.timing_track_settled_integral_gain = f;
                        return true;
                    }
                }
                if constexpr (requires(Cfg& x) {
                                  x.timing_track_retire_rate;
                                  x.timing_track_learning_symbols;
                              })
                {
                    if (option == "--timing-track-retire-rate")
                    {
                        cfg.timing_track_retire_rate = f;
                        return true;
                    }
                    if (option == "--timing-track-learning-symbols")
                    {
                        cfg.timing_track_learning_symbols = static_cast<std::size_t>(std::strtoull(text, nullptr, 10));
                        return true;
                    }
                }
                if constexpr (requires(Cfg& x) { x.timing_track_mean_from_symbols; })
                {
                    if (option == "--timing-track-mean-from-symbols")
                    {
                        cfg.timing_track_mean_from_symbols = static_cast<std::size_t>(std::strtoull(text, nullptr, 10));
                        return true;
                    }
                }
                if constexpr (requires(Cfg& x) { x.timing_track_engage_points; })
                {
                    if (option == "--timing-track-engage-points")
                    {
                        // "symbols:rate,symbols:rate,..." in rising symbol order (the engage-on-evidence
                        // tree, fix/timing-engage-on-evidence); unused points are zeroed, and a point
                        // with no symbols ends the list.
                        auto points = cfg.timing_track_engage_points;
                        for (auto& point : points)
                        {
                            point = {};
                        }
                        std::size_t index = 0U;
                        const char* cursor = text;
                        while (*cursor != '\0')
                        {
                            char* end = nullptr;
                            const auto symbols = std::strtoull(cursor, &end, 10);
                            if (index >= points.size() || end == cursor || *end != ':')
                            {
                                bad_value = true;
                                return true;
                            }
                            cursor = end + 1;
                            const auto rate = std::strtod(cursor, &end);
                            if (end == cursor || (*end != ',' && *end != '\0'))
                            {
                                bad_value = true;
                                return true;
                            }
                            points[index].symbols = static_cast<std::size_t>(symbols);
                            points[index].rate = static_cast<float>(rate);
                            ++index;
                            cursor = *end == ',' ? end + 1 : end;
                        }
                        if (index == 0U)
                        {
                            bad_value = true;
                            return true;
                        }
                        cfg.timing_track_engage_points = points;
                        return true;
                    }
                }
                if constexpr (requires(Cfg& x) {
                                  x.timing_track_early_judge_symbols;
                                  x.timing_track_early_retire_rate;
                              })
                {
                    if (option == "--timing-track-early-judge-symbols")
                    {
                        cfg.timing_track_early_judge_symbols = static_cast<std::size_t>(std::strtoull(text, nullptr, 10));
                        return true;
                    }
                    if (option == "--timing-track-early-retire-rate")
                    {
                        cfg.timing_track_early_retire_rate = f;
                        return true;
                    }
                }
                if constexpr (requires(Cfg& x) { x.timing_track_judge_interval_symbols; })
                {
                    if (option == "--timing-track-judge-interval-symbols")
                    {
                        cfg.timing_track_judge_interval_symbols = static_cast<std::size_t>(std::strtoull(text, nullptr, 10));
                        return true;
                    }
                }
                return false;
            };
            if (!apply(options.config))
            {
                std::fprintf(stderr, "note: %.*s ignored: this modem-core has no such timing field\n", static_cast<int>(option.size()), option.data());
            }
            if (bad_value)
            {
                std::fprintf(stderr, "error: %.*s expects symbols:rate[,symbols:rate...] with the symbols rising\n", static_cast<int>(option.size()), option.data());
                return false;
            }
            options.config.timing_track_enabled = true;
        }
        else if (option == "--silence-blocks")
        {
            const auto* text = value();

            if (text == nullptr || !parse_size(text, options.silence_blocks))
            {
                return false;
            }
        }
        else if (option == "--profile")
        {
            // Per-stride cost of the search/acquire pipeline in rdtsc ticks
            // (package C): the candidate scan is the acquisition stage; the
            // consensus decision, precursor accumulation and commit are the
            // preamble stage.
            options.profile = true;
            options.config.cycle_counter = []() noexcept { return static_cast<std::uint32_t>(__builtin_ia32_rdtsc()); };
        }
        else if (option == "--two-pass")
        {
            options.two_pass = true;
        }
        else if (option == "--two-pass-search")
        {
            const auto* text = value();
            const std::string_view choice{text != nullptr ? text : ""};
            if (choice == "fine1500")
            {
                options.two_pass_search = modem::m110a::ClockSearch::fine_1500;
            }
            else if (choice == "grid")
            {
                options.two_pass_search = modem::m110a::ClockSearch::grid;
            }
            else
            {
                std::fprintf(stderr, "--two-pass-search needs fine1500|grid\n");
                return false;
            }
            options.two_pass = true;
        }
        else if (option == "--two-pass-grid-ppm")
        {
            const auto* text = value();
            std::size_t ppm = 0U;
            if (text == nullptr || !parse_size(text, ppm) || ppm == 0U)
            {
                return false;
            }
            options.two_pass_grid_ppm = static_cast<std::uint32_t>(ppm);
            options.two_pass = true;
        }
        else if (option == "--two-pass-anchor-sample")
        {
            // A test seam (): pass 2's clock alignment is searched around this capture
            // sample instead of pass 1's preamble.
            const auto* text = value();
            std::size_t sample = 0U;
            if (text == nullptr || !parse_size(text, sample))
            {
                return false;
            }
            options.two_pass_anchor_sample = sample;
            options.two_pass = true;
        }
        else if (option == "--two-pass-clock-offset-ppm")
        {
            // A test seam (): pass 2 re-samples on the measured clock plus N ppm, so a sweep
            // can measure the clock error pass 2 tolerates.
            const auto* text = value();
            float offset = 0.0F;
            if (text == nullptr || !parse_float(text, offset))
            {
                return false;
            }
            options.two_pass_clock_offset_ppm = static_cast<double>(offset);
            options.two_pass = true;
        }
        else
        {
            std::fprintf(stderr, "unknown option %s\n", argv[index]);
            return false;
        }
    }

    if (options.two_pass)
    {
        options.single_burst = true; // pass 2 works on the first burst's capture
    }

    if (!options.minimum_exact_set)
    {
        options.minimum_exact = options.expect_enabled ? 1U : 0U;
    }

    // The PC-profile defaults of the turbo path (see the file comment).
    if (options.engine == Engine::siso)
    {
        if (!options.seed_set)
        {
            options.config.seed_channel_estimate = true;
        }

        if (!options.anchor_minimum_set)
        {
            options.config.anchor_minimum_path_delay_symbols = 3U;
        }

        if (!options.loss_of_lock_frames_set)
        {
            options.config.loss_of_lock_frames = turbo_loss_of_lock_frames_disabled;
        }

        // PORT (modem-core): the dead-lock backstop (unproductive_release_frames, product
        // default 250) is a second loss-of-lock release that would cut
        // the burst the turbo engine exists to decode exactly as the loss-of-lock release
        // would (the reason the PC profile disables that one), so the turbo profile disables
        // it too unless --unproductive-release-frames is given. The adaptive engine keeps
        // the product default.
        if (!options.unproductive_release_set)
        {
            options.config.unproductive_release_frames = 0U;
        }
    }

    return true;
}

// Caller-owned receiver workspace with the application's reference sizes
// (app/modem_receiver.hpp); a tool may allocate.
struct Workspace
{
    // 32768 IQSamples = 16384 symbols (~6.8 s): the host reference retains the
    // whole long-interleave preamble (24 segments = 11,520 symbols) so the
    // delay-spread estimator integrates all of it, matching the
    // batch receiver (the reference 8192/4096-symbol ring held ~0.6 s of usable
    // preamble tail, missing a 1 Hz-faded 5 ms echo on ~5% of 2400V bursts).
    std::vector<modem::common::IQSample> half_symbol_ring = std::vector<modem::common::IQSample>(32768U);
    std::vector<modem::common::IQSample> training_half_symbols = std::vector<modem::common::IQSample>(2U * modem::m110a::BodyReceiveStream::maximum_training_symbols);
    // 16384 IQSamples holds the full long-interleave preamble (11,520 on-time
    // symbols) frozen for the delay-spread estimate; also covers the candidate
    // window and training-tail uses. (Reference embedded profile keeps the small
    // scratch and degrades to the training-window estimate.)
    std::vector<modem::common::IQSample> symbol_scratch = std::vector<modem::common::IQSample>(16384U);
    std::vector<std::uint8_t> expected_tribits = std::vector<std::uint8_t>(modem::m110a::BodyReceiveStream::maximum_training_symbols);
    std::vector<modem::common::IQSample> frame_window = std::vector<modem::common::IQSample>(160U);
    std::vector<modem::common::IQSample> equalized_scratch = std::vector<modem::common::IQSample>(64U);
    std::vector<std::int8_t> metric_bank = std::vector<std::int8_t>(2U * 23040U);
    std::vector<std::uint64_t> viterbi_window = std::vector<std::uint64_t>(modem::common::StreamingViterbiK7::default_traceback_depth);

    [[nodiscard]] modem::m110a::BodyReceiveWorkspace view() noexcept
    {
        modem::m110a::BodyReceiveWorkspace workspace{};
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

// The receiver's own events for the burst in flight (the DFE bytes).
struct BurstCollector final : modem::m110a::BodyReceiveEventSink
{
    std::vector<std::uint8_t> bytes;
    modem::m110a::BodyMode mode{};
    modem::m110a::BodyReceiveFault fault{modem::m110a::BodyReceiveFault::none};
    bool asserted{};
    bool released{};
    std::size_t faults{};

    void clear() noexcept
    {
        bytes.clear();
        fault = modem::m110a::BodyReceiveFault::none;
        asserted = false;
        released = false;
        faults = 0U;
    }

    [[nodiscard]] modem::common::Status on_event(const modem::m110a::BodyReceiveEvent& event) noexcept override;
};

modem::common::Status BurstCollector::on_event(const modem::m110a::BodyReceiveEvent& event) noexcept
{
    auto& burst = *this;

    switch (event.type)
    {
    case modem::m110a::BodyReceiveEventType::dcd_asserted:
        burst.bytes.clear();
        burst.mode = event.mode;
        burst.fault = modem::m110a::BodyReceiveFault::none;
        burst.asserted = true;
        burst.released = false;
        break;

    case modem::m110a::BodyReceiveEventType::decoded_data:
        burst.bytes.insert(burst.bytes.end(), event.payload.begin(), event.payload.begin() + event.size);
        break;

    case modem::m110a::BodyReceiveEventType::dcd_released:
        burst.fault = event.fault;
        burst.released = true;
        break;

    case modem::m110a::BodyReceiveEventType::fault:
        ++burst.faults;
        break;

    default:
        break;
    }

    return modem::common::Status::success();
}

#if M110_BODY_RECEIVER_CIR_ENGINE

struct TurboObserverContext final : modem::m110a::TurboIterationObserver
{
    const modem::m110a::BodyBlockPlan* plan{};
    modem::common::BitSpan reference{};
    bool diag{};
    float last_agreement{}; // the last iteration's decoder_agreement: rule C's figure for the pass

    void on_iteration(const modem::m110a::TurboIterationReport& report) noexcept override;
};

// rx_decode's per-iteration diagnostics of the turbo loop, verbatim: the
// decoder's decision churn, the a-priori variance, the LMMSE gain, the
// per-block raw symbol errors against the reference transmission, and (with
// --diag-turbo) every anchor's solve.
void TurboObserverContext::on_iteration(const modem::m110a::TurboIterationReport& report) noexcept
{
    last_agreement = report.decoder_agreement;
    const auto& observer = *this;
    std::fprintf(g_out, "  turbo_iteration=%zu blocks=%zu changed_bits=%zu mean_apriori_variance=%.4f mean_symbol_gain=%.4f decoder_agreement=%.3f\n", report.iteration, report.blocks,
                 report.changed_bits, static_cast<double>(report.mean_apriori_variance), static_cast<double>(report.mean_symbol_gain), static_cast<double>(report.decoder_agreement));
    const auto symbols = observer.plan->transmitted_symbols;

    for (std::size_t block = 0U; block < report.blocks; ++block)
    {
        if ((block + 1U) * symbols > observer.reference.size())
        {
            break;
        }

        const auto errors = count_symbol_errors(report.equalized.subspan(block * symbols, symbols), observer.reference.subspan(block * symbols, symbols));
        std::fprintf(g_out, "  turbo_iteration=%zu block=%zu reference_symbol_errors=%zu/%zu\n", report.iteration, block, errors, symbols);
    }

    if (!observer.diag || report.frames_per_block == 0U)
    {
        return;
    }

    const auto frame_symbols = static_cast<std::size_t>(observer.plan->unknown_symbols_per_probe) + observer.plan->known_symbols_per_probe;

    for (std::size_t index = 0U; index < report.anchors.size(); ++index)
    {
        const auto& anchor = report.anchors[index];
        const auto channel = report.anchor_channel.subspan(index * report.anchor_taps, report.support);
        std::array<std::size_t, 3U> strongest{};
        std::size_t found = 0U;

        for (std::size_t rank = 0U; rank < strongest.size(); ++rank)
        {
            float best = -1.0F;

            for (std::size_t tap = 0U; tap < channel.size(); ++tap)
            {
                bool taken = false;

                for (std::size_t previous = 0U; previous < found; ++previous)
                {
                    taken = taken || strongest[previous] == tap;
                }

                if (!taken && std::norm(channel[tap]) > best)
                {
                    best = std::norm(channel[tap]);
                    strongest[rank] = tap;
                }
            }

            if (best >= 0.0F)
            {
                ++found;
            }
        }

        std::size_t frame_errors = 0U;
        std::size_t frame_count = 0U;

        if (index > 0U)
        {
            const auto block = (index - 1U) / report.frames_per_block;
            const auto frame = (index - 1U) % report.frames_per_block;
            const auto first = block * symbols + frame * frame_symbols;

            if (first + frame_symbols <= observer.reference.size() && first + frame_symbols <= report.equalized.size())
            {
                frame_errors = count_symbol_errors(report.equalized.subspan(first, frame_symbols), observer.reference.subspan(first, frame_symbols));
                frame_count = frame_symbols;
            }
        }

        std::fprintf(g_out, "  turbo_anchor iteration=%zu index=%zu position=%.1f rows=%u held=%d lambda=%.2f noise=%.4f noise_eff=%.4f power=%.3f freq=%.5f next=%.5f taps=", report.iteration, index,
                     static_cast<double>(anchor.position), static_cast<unsigned>(anchor.rows), anchor.held ? 1 : 0, static_cast<double>(anchor.lambda), static_cast<double>(anchor.noise_variance),
                     static_cast<double>(anchor.noise_effective), static_cast<double>(anchor.channel_power), static_cast<double>(anchor.frequency), static_cast<double>(anchor.next_frequency));

        for (std::size_t rank = 0U; rank < found; ++rank)
        {
            const auto tap = strongest[rank];
            std::fprintf(g_out, "%s%zu:%.3f:%.0f", rank == 0U ? "" : ",", tap, static_cast<double>(std::abs(channel[tap])), static_cast<double>(std::arg(channel[tap]) * 180.0F / 3.14159265F));
        }

        std::fprintf(g_out, " errors=%zu/%zu\n", frame_errors, frame_count);
    }
}

// The schedule's decisions, in rx_decode's words. A streaming host runs the
// search itself (probe per completed block), so search_complete never
// arrives from the core; the EOM-bounded re-run does.
struct TurboScheduleTrace final : modem::m110a::TurboBurstScheduleObserver
{
    void on_schedule(const modem::m110a::TurboBurstScheduleReport& report) noexcept override;
};

void TurboScheduleTrace::on_schedule(const modem::m110a::TurboBurstScheduleReport& report) noexcept
{
    if (report.event == modem::m110a::TurboBurstScheduleEvent::search_complete)
    {
        std::fprintf(g_out, "  turbo_blocks=%zu available_blocks=%zu\n", report.blocks, report.available_blocks);
        return;
    }

    std::fprintf(g_out, "  turbo_blocks_eom=%zu (iteration 1 found no EOM; re-running on the EOM-bounded burst)\n", report.blocks);
}

// The host side of the whole-burst turbo engine behind the receiver's burst
// tap: T/2 retention, per-burst storage, the incremental probe schedule and
// the final passes.
// Physical-channel CIR dump/load. The dump
// is a decode's converged per-anchor T/2 channel STATE (e.g. a G-DA-CE run on the
// noise-free waveform); --genie-phys loads the CIR taps and injects them as
// the known channel. The artifact records the full per-anchor state -- absolute
// symbol position, carrier phase/frequency and noise -- alongside the taps, so a
// clean-run dump and a noisy-run dump can be checked to refer to the SAME physical
// instant (anchor k <-> anchor k) rather than assuming index equality (the
// acquisition-alignment gate). Only the CIR taps cross the injection boundary, so
// G-phys stays a channel-only genie; the noisy run keeps its own acquisition.
//
// Binary, little-endian:
//   magic "M110GPc2"
//   int32 taps_per_anchor (= cir_maximum_taps)
//   int32 anchors_total, int32 block_count, int32 first_body_symbol
//   taps:  anchors_total * taps_per_anchor * complex<float>(re, im)   [injected]
//   meta:  anchors_total * { int32 anchor_index; float position, theta_start,
//                            frequency, next_frequency, noise_variance,
//                            noise_effective, channel_power; int32 rows, held }
constexpr char genie_phys_magic[8] = {'M', '1', '1', '0', 'G', 'P', 'c', '2'};

bool dump_anchor_channels(const std::string& path, std::span<const modem::common::IQSample> anchor_channel, std::span<const modem::m110a::TurboAnchor> anchors, std::size_t block_count,
                          std::size_t first_body_symbol)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");

    if (file == nullptr)
    {
        return false;
    }

    const std::int32_t taps = static_cast<std::int32_t>(modem::common::cir_maximum_taps);
    const std::int32_t total = static_cast<std::int32_t>(anchor_channel.size() / modem::common::cir_maximum_taps);
    const std::int32_t blocks = static_cast<std::int32_t>(block_count);
    const std::int32_t body = static_cast<std::int32_t>(first_body_symbol);
    std::fwrite(genie_phys_magic, 1U, 8U, file);
    std::fwrite(&taps, sizeof taps, 1U, file);
    std::fwrite(&total, sizeof total, 1U, file);
    std::fwrite(&blocks, sizeof blocks, 1U, file);
    std::fwrite(&body, sizeof body, 1U, file);
    std::fwrite(anchor_channel.data(), sizeof(modem::common::IQSample), anchor_channel.size(), file);

    for (std::size_t index = 0U; index < anchors.size(); ++index)
    {
        const auto& anchor = anchors[index];
        const std::int32_t anchor_index = static_cast<std::int32_t>(index);
        const float position = anchor.position;
        const float theta_start = anchor.theta_start;
        const float frequency = anchor.frequency;
        const float next_frequency = anchor.next_frequency;
        const float noise_variance = anchor.noise_variance;
        const float noise_effective = anchor.noise_effective;
        const float channel_power = anchor.channel_power;
        const std::int32_t rows = static_cast<std::int32_t>(anchor.rows);
        const std::int32_t held = anchor.held ? 1 : 0;
        std::fwrite(&anchor_index, sizeof anchor_index, 1U, file);
        std::fwrite(&position, sizeof position, 1U, file);
        std::fwrite(&theta_start, sizeof theta_start, 1U, file);
        std::fwrite(&frequency, sizeof frequency, 1U, file);
        std::fwrite(&next_frequency, sizeof next_frequency, 1U, file);
        std::fwrite(&noise_variance, sizeof noise_variance, 1U, file);
        std::fwrite(&noise_effective, sizeof noise_effective, 1U, file);
        std::fwrite(&channel_power, sizeof channel_power, 1U, file);
        std::fwrite(&rows, sizeof rows, 1U, file);
        std::fwrite(&held, sizeof held, 1U, file);
    }

    std::fclose(file);
    return true;
}

// Loads the injected CIR taps and (from the metadata) the per-anchor theta_start
// used for carrier-frame re-referencing. theta_out is one value per anchor.
bool load_anchor_channels(const std::string& path, std::vector<modem::common::IQSample>& taps_out, std::vector<float>& theta_out, std::vector<float>& freq_out)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");

    if (file == nullptr)
    {
        std::fprintf(stderr, "--genie-phys: cannot open %s\n", path.c_str());
        return false;
    }

    char magic[8]{};
    std::int32_t taps{};
    std::int32_t total{};
    std::int32_t blocks{};
    std::int32_t body{};
    const bool header_ok = std::fread(magic, 1U, 8U, file) == 8U && std::memcmp(magic, genie_phys_magic, 8U) == 0 && std::fread(&taps, sizeof taps, 1U, file) == 1U &&
                           std::fread(&total, sizeof total, 1U, file) == 1U && std::fread(&blocks, sizeof blocks, 1U, file) == 1U && std::fread(&body, sizeof body, 1U, file) == 1U &&
                           taps == static_cast<std::int32_t>(modem::common::cir_maximum_taps) && total >= 0;

    if (!header_ok)
    {
        std::fprintf(stderr, "--genie-phys: %s is not a taps=%zu M110GPc2 CIR dump\n", path.c_str(), modem::common::cir_maximum_taps);
        std::fclose(file);
        return false;
    }

    taps_out.assign(static_cast<std::size_t>(total) * modem::common::cir_maximum_taps, modem::common::IQSample{});
    bool ok = std::fread(taps_out.data(), sizeof(modem::common::IQSample), taps_out.size(), file) == taps_out.size();

    // Per-anchor metadata record (see dump_anchor_channels): int32 anchor_index,
    // then 7 floats {position, theta_start, frequency, next_frequency,
    // noise_variance, noise_effective, channel_power}, then int32 rows, held.
    theta_out.assign(static_cast<std::size_t>(total), 0.0F);
    freq_out.assign(static_cast<std::size_t>(total), 0.0F);

    for (std::int32_t index = 0; index < total && ok; ++index)
    {
        std::int32_t anchor_index{};
        float meta[7]{};
        std::int32_t rows{};
        std::int32_t held{};
        ok = std::fread(&anchor_index, sizeof anchor_index, 1U, file) == 1U && std::fread(meta, sizeof(float), 7U, file) == 7U && std::fread(&rows, sizeof rows, 1U, file) == 1U &&
             std::fread(&held, sizeof held, 1U, file) == 1U;
        theta_out[static_cast<std::size_t>(index)] = meta[1]; // theta_start
        freq_out[static_cast<std::size_t>(index)] = meta[2];  // frequency (for --genie-sync)
    }

    std::fclose(file);

    if (!ok)
    {
        std::fprintf(stderr, "--genie-phys: %s truncated\n", path.c_str());
        taps_out.clear();
        theta_out.clear();
        freq_out.clear();
        return false;
    }

    return true;
}

struct TurboHost
{
    // Fixed for the run.
    modem::m110a::TurboEqualizerOptions engine_options{};
    std::size_t eom_maximum_bit_errors{2U};
    bool diag{};
    // G-phys: when set, finish_burst dumps the converged per-anchor CIR store
    // to this path (--genie-phys-dump). Empty = no dump.
    std::string genie_phys_dump_path;
    // G-phys inject: per-anchor CIRs loaded from --genie-phys; engine_options.
    // genie_phys_channel spans this, so it must outlive every decode.
    std::vector<modem::common::IQSample> genie_phys_storage;
    // Per-anchor theta_start from the dump, for carrier-frame re-referencing
    // (--genie-phys-reref); engine_options.genie_phys_theta spans this.
    std::vector<float> genie_phys_theta_storage;
    // Per-anchor frequency from the dump, for carrier-frame forcing (--genie-sync);
    // engine_options.genie_phys_frequency spans this.
    std::vector<float> genie_phys_frequency_storage;
    // G-support active-tap mask (--genie-support); engine_options.genie_support_mask spans this.
    std::vector<std::uint8_t> genie_support_storage;
    // --erasure: the clip-second ranges, the per-burst mask they give (engine_options.
    // erasure_mask spans it) and the line that reports it.
    std::vector<std::pair<double, double>> erasure_seconds;
    std::vector<std::uint8_t> erasure_storage;
    std::string erasure_report;

    // Retention of the tapped stream ([2k] = early, [2k + 1] = on-time of
    // absolute symbol k, masked), so the burst buffer can start 64 symbols
    // before the body boundary however far the training lagged it.
    std::vector<modem::common::IQSample> history = std::vector<modem::common::IQSample>(2U * history_symbols);
    std::uint64_t next_symbol{};

    // The burst in flight.
    bool active{};
    bool armed{};
    std::string unavailable;
    std::uint64_t buffer_first_symbol{};
    std::size_t first_body_symbol{};
    std::size_t buffer_symbol_cap{};
    std::vector<modem::common::IQSample> stream;
    modem::m110a::BodyBlockPlan plan{};
    std::size_t block_capacity{};
    std::array<std::uint8_t, modem::m110a::turbo_burst_preamble_tail_symbols> tail{};
    std::size_t tail_size{};
    modem::m110a::BodyAdaptiveReceiver::CirChannelSeed seed{};
    std::size_t feedforward_taps{};
    std::size_t cursor{};

    // Caller-owned storage (turbo_burst_layout), re-sized per burst.
    std::vector<float> apriori_bits;
    std::vector<float> demapper_extrinsic;
    std::vector<float> coded_extrinsic;
    std::vector<float> coded_apriori;
    std::vector<float> interleaver_scratch;
    std::vector<float> decoder_channel;
    std::vector<float> decoder_extrinsic;
    std::vector<float> alpha_scratch;
    std::vector<std::uint8_t> previous_decoded;
    std::vector<std::uint8_t> scramble;
    std::vector<modem::common::IQSample> symbol_mean;
    std::vector<float> symbol_variance;
    std::vector<modem::common::IQSample> anchor_channel;
    std::vector<modem::m110a::TurboAnchor> anchors;
    std::vector<std::uint8_t> decoded;
    std::vector<modem::common::IQSample> equalized;
    // ~30 KiB of solver scratch: heap, as rx_decode keeps it.
    std::vector<modem::m110a::TurboEqualizer> engine = std::vector<modem::m110a::TurboEqualizer>(1U);
    modem::m110a::TurboBurstDecoder decoder;
    TurboObserverContext observer{};
    TurboScheduleTrace schedule_trace{};
    std::vector<std::uint8_t> reference_tribits;

    // The schedule.
    std::size_t completed_blocks{};
    std::size_t next_probe{1U};
    bool eom_found{};
    std::size_t eom_blocks{};
    std::vector<std::pair<std::size_t, std::size_t>> probe_trace;
    std::string probe_failure;
    bool ended{};
    modem::m110a::BodyReceiveFault end_reason{modem::m110a::BodyReceiveFault::none};
    bool end_eom_found{};
    std::size_t end_blocks{};
    bool finished{};
    modem::m110a::TurboBurstResult result{};
    std::string finish_failure;
    std::vector<std::uint8_t> payload;
    double probe_seconds{};
    double finish_seconds{};
    double total_probe_seconds{};
    double total_finish_seconds{};
    std::size_t total_probes{};

    void reset_burst() noexcept
    {
        active = false;
        armed = false;
        unavailable.clear();
        stream.clear();
        completed_blocks = 0U;
        next_probe = 1U;
        eom_found = false;
        eom_blocks = 0U;
        probe_trace.clear();
        probe_failure.clear();
        ended = false;
        end_reason = modem::m110a::BodyReceiveFault::none;
        end_eom_found = false;
        end_blocks = 0U;
        finished = false;
        result = modem::m110a::TurboBurstResult{};
        finish_failure.clear();
        payload.clear();
        probe_seconds = 0.0;
        finish_seconds = 0.0;
        observer.last_agreement = 0.0F;
    }

    // The receiver scaled its ring by factor from first_symbol_index on (BodyReceiveBurstTap::on_input_gain,
    // input_normalization.hpp): the retained symbols from there are scaled too, and the burst's stream if one
    // is being collected, so the engine's buffer stays in one domain. Without this the symbols tapped before the
    // gain was announced (the training span, and with it the preamble tail the engine cancels as known symbols)
    // stayed at the raw level beside a scaled body: a step of 1/gain that grew as the input got quieter, so the
    // whole-burst decode depended on the input level .
    void on_input_gain(std::uint64_t first_symbol_index, float factor)
    {
        const auto oldest = next_symbol > history_symbols ? next_symbol - history_symbols : 0U;
        for (auto symbol = std::max(first_symbol_index, oldest); symbol < next_symbol; ++symbol)
        {
            history[static_cast<std::size_t>(2U * symbol) & (2U * history_symbols - 1U)] *= factor;
            history[static_cast<std::size_t>(2U * symbol + 1U) & (2U * history_symbols - 1U)] *= factor;
        }
        if (active)
        {
            const auto from = first_symbol_index > buffer_first_symbol ? static_cast<std::size_t>(2U * (first_symbol_index - buffer_first_symbol)) : 0U;
            for (auto half = from; half < stream.size(); ++half)
            {
                stream[half] *= factor;
            }
        }
    }

    void on_symbol(std::uint64_t index, modem::common::IQSample early, modem::common::IQSample on_time)
    {
        history[static_cast<std::size_t>(2U * index) & (2U * history_symbols - 1U)] = early;
        history[static_cast<std::size_t>(2U * index + 1U) & (2U * history_symbols - 1U)] = on_time;
        next_symbol = index + 1U;

        if (active && stream.size() / 2U < buffer_symbol_cap)
        {
            stream.push_back(early);
            stream.push_back(on_time);
            run_ready_probes(false);
        }
    }

    // --erasure: the mask over this burst's body symbols from the clip-second ranges. Body
    // symbol k is stream symbol body_first_stream_symbol + k, and the front end counts the
    // clip's symbols from its first sample at the nominal rate, so clip second t is stream
    // symbol t * 2400 (the clock offset moves that by under a symbol over a burst). Ranges
    // before the body or past the buffer's blocks are clipped.
    void apply_erasure(std::uint64_t body_first_stream_symbol)
    {
        engine_options.erasure_mask = {};
        erasure_storage.clear();
        erasure_report.clear();

        if (erasure_seconds.empty())
        {
            return;
        }

        const auto symbols = block_capacity * plan.transmitted_symbols;
        erasure_storage.assign(symbols, 0U);
        std::size_t erased{};

        for (const auto& [from_seconds, to_seconds] : erasure_seconds)
        {
            const auto baud = static_cast<double>(modem::m110a::body_symbol_rate_baud);
            const auto from_stream = static_cast<std::uint64_t>(std::llround(from_seconds * baud));
            const auto to_stream = static_cast<std::uint64_t>(std::llround(to_seconds * baud));
            const auto first = from_stream > body_first_stream_symbol ? std::min<std::size_t>(static_cast<std::size_t>(from_stream - body_first_stream_symbol), symbols) : 0U;
            const auto last = to_stream > body_first_stream_symbol ? std::min<std::size_t>(static_cast<std::size_t>(to_stream - body_first_stream_symbol), symbols) : 0U;

            for (auto index = first; index < last; ++index)
            {
                erased += erasure_storage[index] == 0U ? 1U : 0U;
                erasure_storage[index] = 1U;
            }

            char range[96];
            std::snprintf(range, sizeof range, "%s%.3f-%.3f=%zu-%zu", erasure_report.empty() ? "ranges=" : ",", from_seconds, to_seconds, first, last);
            erasure_report += range;
        }

        engine_options.erasure_mask = std::span<const std::uint8_t>{erasure_storage};
        char summary[160];
        std::snprintf(summary, sizeof summary, " body_first_stream_symbol=%llu erased=%zu block_symbols=%zu fraction_of_block=%.4f", static_cast<unsigned long long>(body_first_stream_symbol), erased,
                      plan.transmitted_symbols, static_cast<double>(erased) / static_cast<double>(plan.transmitted_symbols));
        erasure_report += summary;
    }

    // on_burst_begin: snapshot the burst, seed the linear buffer from the
    // history, size the storage and configure the decoder.
    void begin(const modem::m110a::BodyReceiveBurstContext& burst, std::span<const std::uint8_t> expected)
    {
        reset_burst();
        plan = burst.plan;
        block_capacity = burst.block_limit;
        feedforward_taps = burst.feedforward_taps;
        cursor = burst.cursor;
        seed = burst.seed;
        // Diagnostic (env M110_FORCE_FREQ_HZ, opt-in like M110_WINDOW_EXPERIMENT): fix the
        // turbo seed carrier/acquisition frequency at a known-correct value in Hz, bypassing
        // the acquisition estimate that a CW tone can pull. Isolates acquisition-pull loss
        // from in-band interference (a G-sync-style probe). Unset -> no effect, goldens exact.
        if (const char* force_hz = std::getenv("M110_FORCE_FREQ_HZ"); force_hz != nullptr)
        {
            const float hz = static_cast<float>(std::atof(force_hz));
            const float omega = hz * two_pi / static_cast<float>(modem::m110a::body_symbol_rate_baud);
            const float was_hz = seed.carrier_frequency * static_cast<float>(modem::m110a::body_symbol_rate_baud) / two_pi;
            seed.carrier_frequency = omega;
            seed.acquisition_frequency = omega;
            std::fprintf(g_out, "  force_frequency_hz=%.2f was_carrier_hz=%.2f\n", static_cast<double>(hz), static_cast<double>(was_hz));
        }
        tail_size = std::min(burst.preamble_tail.size(), tail.size());
        const auto tail_view = burst.preamble_tail.last(tail_size);
        std::copy(tail_view.begin(), tail_view.end(), tail.begin());

        const auto start = burst.first_body_symbol >= preamble_reach_symbols ? burst.first_body_symbol - preamble_reach_symbols : 0U;
        first_body_symbol = static_cast<std::size_t>(burst.first_body_symbol - start);

        if (next_symbol < burst.first_body_symbol || next_symbol - start > history_symbols)
        {
            unavailable = "the burst boundary is outside the retained tapped stream";
            return;
        }

        for (auto symbol = start; symbol < next_symbol; ++symbol)
        {
            stream.push_back(history[static_cast<std::size_t>(2U * symbol) & (2U * history_symbols - 1U)]);
            stream.push_back(history[static_cast<std::size_t>(2U * symbol + 1U) & (2U * history_symbols - 1U)]);
        }

        buffer_first_symbol = start;
        buffer_symbol_cap = first_body_symbol + block_capacity * plan.transmitted_symbols + 4U * lag_reach_symbols;
        active = true;
        apply_erasure(burst.first_body_symbol);

        if (!seed.seeded)
        {
            unavailable = "no preamble channel seed (seed_channel_estimate off)";
            return;
        }

        const auto layout_result = modem::m110a::turbo_burst_layout(plan, block_capacity);

        if (!layout_result)
        {
            unavailable = layout_result.error().message;
            return;
        }

        const auto& layout = layout_result.value();
        apriori_bits.assign(layout.apriori_bits, 0.0F);
        demapper_extrinsic.assign(layout.demapper_extrinsic, 0.0F);
        coded_extrinsic.assign(layout.coded_extrinsic, 0.0F);
        coded_apriori.assign(layout.coded_apriori, 0.0F);
        interleaver_scratch.assign(layout.interleaver_scratch, 0.0F);
        decoder_channel.assign(layout.decoder_channel, 0.0F);
        decoder_extrinsic.assign(layout.decoder_extrinsic, 0.0F);
        alpha_scratch.assign(layout.alpha_scratch, 0.0F);
        previous_decoded.assign(layout.previous_decoded, 0U);
        scramble.assign(layout.scramble, 0U);
        symbol_mean.assign(layout.symbol_mean, modem::common::IQSample{});
        symbol_variance.assign(layout.symbol_variance, 0.0F);
        anchor_channel.assign(layout.anchor_channel, modem::common::IQSample{});
        anchors.assign(layout.anchors, modem::m110a::TurboAnchor{});
        decoded.assign(layout.decoded, 0U);
        equalized.assign(layout.equalized, modem::common::IQSample{});
        const modem::m110a::TurboEqualizerWorkspace workspace{apriori_bits,  demapper_extrinsic, coded_extrinsic, coded_apriori, interleaver_scratch, decoder_channel, decoder_extrinsic,
                                                              alpha_scratch, previous_decoded,   scramble,        symbol_mean,   symbol_variance,     anchor_channel,  anchors};

        if (!expected.empty() && !make_reference_tribits(burst.mode, expected, reference_tribits))
        {
            reference_tribits.clear();
        }

        observer.plan = &plan;
        observer.reference = modem::common::BitSpan{reference_tribits};
        observer.diag = diag;
        modem::m110a::TurboBurstOptions options{};
        options.engine = engine_options;
        if ((options.engine.genie_data_aided_ce || options.engine.genie_reject_wrong) && !reference_tribits.empty())
        {
            // G-DA-CE / G-reject-wrong: hand the whole-burst true transmitted tribits to
            // solve_anchor (G-DA-CE substitutes them as CIR rows; G-reject-wrong uses them
            // only as an oracle to drop wrong-decision rows). Per-burst; see the engine option.
            options.engine.genie_reference = modem::common::BitSpan{reference_tribits};
        }
        options.engine.observer = &observer;
        options.eom_maximum_bit_errors = eom_maximum_bit_errors;
        options.eom_bounded_rerun = true;
        options.schedule_observer = &schedule_trace;
        const modem::m110a::TurboBurstInputs inputs{seed, feedforward_taps, cursor, plan, block_capacity, modem::common::BitSpan{tail.data(), tail_size}};
        const modem::m110a::TurboBurstStorage storage{workspace, decoded, equalized, &engine.front()};
        const auto status = decoder.configure(inputs, storage, options);

        if (!status.is_ok())
        {
            unavailable = status.message;
            return;
        }

        armed = true;
    }

    void block_complete(std::size_t block_index)
    {
        completed_blocks = std::max(completed_blocks, block_index + 1U);
        run_ready_probes(false);
    }

    void end(modem::m110a::BodyReceiveFault reason, bool stream_eom_found, std::size_t blocks_completed) noexcept
    {
        ended = true;
        end_reason = reason;
        end_eom_found = stream_eom_found;
        end_blocks = blocks_completed;
    }

    // The batch schedule, time-shifted: one memoized no-prior pass per
    // completed block in order, stopping at the first count whose decode
    // carries the EOM. Without `force` a pass waits until the buffer holds
    // the block plus the engine's lag reach.
    void run_ready_probes(bool force)
    {
        while (armed && !eom_found && next_probe <= completed_blocks)
        {
            const auto needed = first_body_symbol + next_probe * plan.transmitted_symbols + (force ? 0U : lag_reach_symbols);

            if (stream.size() / 2U < needed)
            {
                break;
            }

            const auto started = std::chrono::steady_clock::now();
            const auto probe = decoder.probe(modem::common::IQSampleSpan{stream}, first_body_symbol, next_probe);
            const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            probe_seconds += elapsed;
            total_probe_seconds += elapsed;
            ++total_probes;

            if (!probe)
            {
                probe_failure = probe.error().message;
                armed = false;
                break;
            }

            probe_trace.emplace_back(next_probe, probe.value().eom_bit_errors);

            if (probe.value().eom_found)
            {
                eom_found = true;
                eom_blocks = next_probe;
            }

            ++next_probe;
        }
    }

    // At the receiver's release: the remaining probes (the buffer holds
    // every completed block; the reach past the last one is normally there
    // too), then the final loop over the block count the search settled on.
    bool finish_burst()
    {
        active = false;

        if (!armed)
        {
            return false;
        }

        const auto available = ended ? end_blocks : completed_blocks;

        if (available == 0U)
        {
            finish_failure = "no interleaver block completed before the burst ended";
            armed = false;
            return false;
        }

        completed_blocks = std::max(completed_blocks, available);
        run_ready_probes(true);

        if (!armed)
        {
            return false;
        }

        const auto block_count = eom_found ? eom_blocks : available;
        std::fprintf(g_out, "  turbo_blocks=%zu available_blocks=%zu\n", block_count, available);
        const auto started = std::chrono::steady_clock::now();
        const auto outcome = decoder.finish(modem::common::IQSampleSpan{stream}, first_body_symbol, block_count, eom_found);
        finish_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        total_finish_seconds += finish_seconds;

        if (!outcome)
        {
            finish_failure = outcome.error().message;
            armed = false;
            return false;
        }

        result = outcome.value();

        // G-phys: dump this decode's converged per-anchor CIR store (e.g. a
        // G-DA-CE run on the noise-free waveform) for later injection.
        if (!genie_phys_dump_path.empty())
        {
            if (dump_anchor_channels(genie_phys_dump_path, anchor_channel, anchors, result.blocks, first_body_symbol))
            {
                std::fprintf(g_out, "  genie_phys_dump=%s anchors=%zu taps=%zu blocks=%zu first_body_symbol=%zu\n", genie_phys_dump_path.c_str(),
                             anchor_channel.size() / modem::common::cir_maximum_taps, modem::common::cir_maximum_taps, result.blocks, first_body_symbol);
            }
            else
            {
                std::fprintf(stderr, "  genie_phys_dump FAILED to write %s\n", genie_phys_dump_path.c_str());
            }
        }

        payload.resize(result.payload_octets);

        if (!payload.empty() && !decoder.copy_payload(0U, payload).is_ok())
        {
            finish_failure = "payload copy failed";
            armed = false;
            return false;
        }

        run_window_experiment();
        run_window_chain();
        finished = true;
        return true;
    }

    // The full sliding-window scheduler, self-seeded (env M110_WINDOW_CHAIN="W,Gf,Gb"):
    // decode window 0 from the real preamble seed, then each later window from the
    // PREVIOUS window's converged anchor at its own start block (no golden crib),
    // emitting W blocks per window with Gf front / Gb back guard. Diffs every
    // emitted interior block against the whole-burst golden. This is exactly the
    // scheduler the streaming worker will run; a 0 here means it reproduces the
    // whole-burst decode at bounded per-window cost.
    void run_window_chain()
    {
        const char* env = std::getenv("M110_WINDOW_CHAIN");
        if (env == nullptr || !armed)
        {
            return;
        }

        long W = 6, Gf = 2, Gb = 1;
        if (std::sscanf(env, "%ld,%ld,%ld", &W, &Gf, &Gb) < 1 || W <= 0 || Gf < 0 || Gb < 0)
        {
            std::fprintf(g_out, "WINDOW_CHAIN bad spec %s\n", env);
            return;
        }

        const auto info = plan.information_bits;
        const auto tx = plan.transmitted_symbols;
        const auto fpb = decoder.layout().engine.frames_per_block;
        const auto golden_span = decoder.decoded_bits();
        std::vector<std::uint8_t> golden(golden_span.begin(), golden_span.end());
        const auto golden_blocks = info != 0U ? golden.size() / info : 0U;
        if (golden_blocks < 4U)
        {
            std::fprintf(g_out, "WINDOW_CHAIN golden too short (%zu blocks)\n", golden_blocks);
            return;
        }
        const std::size_t last_emit = golden_blocks - 2U; // avoid the EOM/flush tail

        const modem::m110a::TurboEqualizerWorkspace workspace{apriori_bits,  demapper_extrinsic, coded_extrinsic, coded_apriori, interleaver_scratch, decoder_channel, decoder_extrinsic,
                                                              alpha_scratch, previous_decoded,   scramble,        symbol_mean,   symbol_variance,     anchor_channel,  anchors};
        modem::m110a::TurboBurstOptions opt{};
        opt.engine = engine_options;
        opt.eom_maximum_bit_errors = 0U;
        opt.eom_bounded_rerun = false;
        const modem::m110a::TurboBurstStorage storage{workspace, decoded, equalized, &engine.front()};

        modem::m110a::BodyAdaptiveReceiver::CirChannelSeed carry{}; // built after each window, used by the next
        std::size_t mism = 0U, total = 0U, windows = 0U;

        for (std::size_t emit_start = 0U; emit_start < last_emit; emit_start += static_cast<std::size_t>(W))
        {
            const auto emit_end = std::min(emit_start + static_cast<std::size_t>(W), last_emit);
            const std::size_t win_first = emit_start == 0U ? 0U : emit_start - static_cast<std::size_t>(Gf);
            const std::size_t win_last = std::min(emit_end + static_cast<std::size_t>(Gb), golden_blocks);
            const std::size_t win_blocks = win_last - win_first;

            const modem::m110a::TurboBurstInputs inputs = emit_start == 0U
                                                              ? modem::m110a::TurboBurstInputs{seed, feedforward_taps, cursor, plan, block_capacity, modem::common::BitSpan{tail.data(), tail_size}}
                                                              : modem::m110a::TurboBurstInputs{carry, feedforward_taps, cursor, plan, block_capacity, modem::common::BitSpan{tail.data(), 0U}};

            if (!decoder.configure(inputs, storage, opt).is_ok())
            {
                std::fprintf(g_out, "WINDOW_CHAIN configure failed at emit_start=%zu\n", emit_start);
                return;
            }
            const auto outcome = decoder.finish(modem::common::IQSampleSpan{stream}, first_body_symbol + win_first * tx, win_blocks, false);
            if (!outcome)
            {
                std::fprintf(g_out, "WINDOW_CHAIN finish failed at emit_start=%zu: %s\n", emit_start, outcome.error().message);
                return;
            }
            const auto wbits = decoder.decoded_bits();

            // Diagnostic: log the first few windows' seed source, channel geometry,
            // and changed-bit count so an offline window-chain run can be diffed
            // against the live worker's per-window seed (STW_WIN) - the two must
            // agree window-for-window when the audio is faithful.
            if (emit_start <= 3U * static_cast<std::size_t>(W))
            {
                const auto& s = emit_start == 0U ? seed : carry;
                float power = 0.0F;
                for (std::size_t i = 0U; i < modem::common::cir_maximum_taps; ++i)
                {
                    power += std::norm(s.channel[i]);
                }
                std::fprintf(g_out, "OFF_WIN emit=[%zu,%zu) src=%s seed_pow=%.4f noise=%.4f freq=%.5f anchor=%.1f first_body=%zu ff_taps=%zu cursor=%zu win_blocks=%zu changed=%zu\n", emit_start,
                             emit_end, emit_start == 0U ? "preamble" : "carry", static_cast<double>(power), static_cast<double>(s.noise_variance), static_cast<double>(s.carrier_frequency),
                             static_cast<double>(s.anchor_symbol), first_body_symbol, feedforward_taps, cursor, win_blocks, outcome.value().engine.changed_bits);
            }

            // Carry the anchor at the NEXT window's first block (emit_end - Gf).
            const std::size_t next_win_first = emit_end >= static_cast<std::size_t>(Gf) ? emit_end - static_cast<std::size_t>(Gf) : 0U;
            if (next_win_first >= win_first && (next_win_first - win_first) < win_blocks)
            {
                const auto ai = 1U + (next_win_first - win_first) * fpb;
                const auto& a = anchors[ai];
                for (std::size_t i = 0U; i < modem::common::cir_maximum_taps; ++i)
                {
                    carry.channel[i] = anchor_channel[ai * modem::common::cir_maximum_taps + i];
                }
                carry.precursor = seed.precursor;
                carry.noise_variance = a.noise_variance;
                carry.anchor_symbol = 0.0F;
                carry.carrier_phase = a.theta_start;
                carry.carrier_frequency = a.next_frequency;
                carry.acquisition_frequency = seed.acquisition_frequency;
                carry.seeded = true;
            }

            for (std::size_t b = emit_start; b < emit_end; ++b)
            {
                const auto local = (b - win_first) * info;
                const auto gbase = b * info;
                for (std::size_t i = 0U; i < info; ++i)
                {
                    ++total;
                    mism += wbits[local + i] != golden[gbase + i] ? 1U : 0U;
                }
            }
            ++windows;
        }

        std::fprintf(g_out, "WINDOW_CHAIN W=%ld Gf=%ld Gb=%ld windows=%zu emit_blocks=%zu mism=%zu/%zu ber=%.3e\n", W, Gf, Gb, windows, last_emit, mism, total,
                     total != 0U ? static_cast<double>(mism) / static_cast<double>(total) : 0.0);
    }

    // Scoping experiment (env M110_WINDOW_EXPERIMENT="s,W,Gf,Gb"): after the
    // whole-burst golden decode, rebuild a mid-stream CirChannelSeed from the
    // golden anchor at block s, re-decode a window [s, s+Gf+W+Gb) seeded from it
    // (empty tail: no known symbols precede a data window), and diff the emit
    // region [Gf, Gf+W) against the golden bits at blocks [s+Gf, s+Gf+W). This
    // validates the interior-block entry point (seed carry + guard convergence)
    // against the whole-burst golden before any streaming worker is built.
    void run_window_experiment()
    {
        const char* env = std::getenv("M110_WINDOW_EXPERIMENT");
        if (env == nullptr || !armed)
        {
            return;
        }

        long s = 0, W = 0, Gf = 1, Gb = 1;
        if (std::sscanf(env, "%ld,%ld,%ld,%ld", &s, &W, &Gf, &Gb) < 2 || s < 0 || W <= 0 || Gf < 0 || Gb < 0)
        {
            std::fprintf(g_out, "WINDOW_EXP bad spec %s\n", env);
            return;
        }

        const auto info = plan.information_bits;
        const auto tx = plan.transmitted_symbols;
        const auto fpb = decoder.layout().engine.frames_per_block;

        const auto golden_span = decoder.decoded_bits();
        std::vector<std::uint8_t> golden(golden_span.begin(), golden_span.end());
        const auto golden_blocks = info != 0U ? golden.size() / info : 0U;
        const auto window_blocks = static_cast<std::size_t>(Gf + W + Gb);
        if (static_cast<std::size_t>(s) + window_blocks > golden_blocks)
        {
            std::fprintf(g_out, "WINDOW_EXP window s=%ld +%zu exceeds golden_blocks=%zu\n", s, window_blocks, golden_blocks);
            return;
        }

        // Rebuild the seed from the golden anchor at (block s, frame 0).
        const auto anchor_index = 1U + static_cast<std::size_t>(s) * fpb;
        const auto& a = anchors[anchor_index];
        modem::m110a::BodyAdaptiveReceiver::CirChannelSeed wseed{};
        for (std::size_t i = 0U; i < modem::common::cir_maximum_taps; ++i)
        {
            wseed.channel[i] = anchor_channel[anchor_index * modem::common::cir_maximum_taps + i];
        }
        wseed.precursor = seed.precursor;
        wseed.noise_variance = a.noise_variance;
        wseed.anchor_symbol = 0.0F;
        wseed.carrier_phase = a.theta_start;
        wseed.carrier_frequency = a.next_frequency;
        wseed.acquisition_frequency = seed.acquisition_frequency;
        wseed.seeded = true;

        const modem::m110a::TurboEqualizerWorkspace workspace{apriori_bits,  demapper_extrinsic, coded_extrinsic, coded_apriori, interleaver_scratch, decoder_channel, decoder_extrinsic,
                                                              alpha_scratch, previous_decoded,   scramble,        symbol_mean,   symbol_variance,     anchor_channel,  anchors};
        modem::m110a::TurboBurstOptions opt{};
        opt.engine = engine_options;
        opt.eom_maximum_bit_errors = 0U;
        opt.eom_bounded_rerun = false;
        const modem::m110a::TurboBurstInputs inputs{wseed, feedforward_taps, cursor, plan, block_capacity, modem::common::BitSpan{tail.data(), 0U}};
        const modem::m110a::TurboBurstStorage storage{workspace, decoded, equalized, &engine.front()};
        if (!decoder.configure(inputs, storage, opt).is_ok())
        {
            std::fprintf(g_out, "WINDOW_EXP configure failed\n");
            return;
        }

        const auto first_body_window = first_body_symbol + static_cast<std::size_t>(s) * tx;
        const auto outcome = decoder.finish(modem::common::IQSampleSpan{stream}, first_body_window, window_blocks, false);
        if (!outcome)
        {
            std::fprintf(g_out, "WINDOW_EXP finish failed: %s\n", outcome.error().message);
            return;
        }

        const auto wbits = decoder.decoded_bits();
        std::size_t mism = 0U, total = 0U;
        for (long b = 0; b < W; ++b)
        {
            const auto wbase = (static_cast<std::size_t>(Gf) + static_cast<std::size_t>(b)) * info;
            const auto gbase = (static_cast<std::size_t>(s) + static_cast<std::size_t>(Gf) + static_cast<std::size_t>(b)) * info;
            for (std::size_t i = 0U; i < info; ++i)
            {
                ++total;
                mism += wbits[wbase + i] != golden[gbase + i] ? 1U : 0U;
            }
        }
        std::fprintf(g_out, "WINDOW_EXP s=%ld W=%ld Gf=%ld Gb=%ld golden_blocks=%zu emit_blocks=[%ld,%ld) mism=%zu/%zu ber=%.3e\n", s, W, Gf, Gb, golden_blocks, s + Gf, s + Gf + W, mism, total,
                     total != 0U ? static_cast<double>(mism) / static_cast<double>(total) : 0.0);
    }
};

#endif // M110_BODY_RECEIVER_CIR_ENGINE

// The burst line the acquisition printed, and what happened to it since.
struct BurstHeader
{
    bool valid{};
    bool begun{};
    bool released{};
    std::size_t index{};
    modem::m110a::BodyReceiveAnchorReport report{};
    modem::m110a::BodyReceiveFault end_reason{modem::m110a::BodyReceiveFault::none};
    bool ended{};
};

// The re-encode check's collector : the receiver's on-time body symbols for
// each burst, in the tap's own index space, from the burst's first body symbol on, so body
// symbol k is on_time[k]. on_burst_begin may lag that symbol by up to the receiver's ring, so
// the last symbols are kept and the burst's first ones copied out of them, as the turbo host
// does. Collection goes on past the burst's end: the symbols the front end keeps producing
// after a loss of lock say whether the signal was still there.
struct ReencodeBurst
{
    modem::m110a::BodyMode mode{};
    modem::m110a::BodyBlockPlan plan{};
    std::uint64_t first_body_symbol{};
    std::size_t symbol_limit{};
    float input_gain{1.0F};
    float training_frequency_hz{};
    std::size_t delay_spread_symbols{};
    bool delay_spread_estimated{};
    std::vector<modem::common::IQSample> on_time;
    bool unavailable{}; // the body boundary was behind the retained history
    bool gap{};         // a capture gap inside the burst: not screened (the alignment track cannot cross it)
    bool ended{};
    modem::m110a::BodyReceiveFault reason{modem::m110a::BodyReceiveFault::none};
    bool eom_found{};
    std::size_t blocks_completed{};
};

struct ReencodeCollector
{
    static constexpr std::size_t history_mask = history_symbols - 1U;
    static constexpr std::size_t symbol_cap = 1U << 20U; // 437 s of body at most per burst
    std::vector<modem::common::IQSample> history = std::vector<modem::common::IQSample>(history_symbols);
    std::uint64_t next_symbol{};
    std::vector<ReencodeBurst> bursts;
    bool active{};

    void on_symbol(std::uint64_t index, modem::common::IQSample on_time)
    {
        history[static_cast<std::size_t>(index) & history_mask] = on_time;
        next_symbol = index + 1U;

        if (!active)
        {
            return;
        }

        auto& burst = bursts.back();

        if (burst.on_time.size() < burst.symbol_limit && index == burst.first_body_symbol + burst.on_time.size())
        {
            burst.on_time.push_back(on_time);
        }
    }

    void begin(const modem::m110a::BodyReceiveBurstContext& context)
    {
        active = false;
        ReencodeBurst burst;
        burst.mode = context.mode;
        burst.plan = context.plan;
        burst.first_body_symbol = context.first_body_symbol;
        burst.symbol_limit = std::min(symbol_cap, std::max<std::size_t>(context.block_limit, 1U) * context.plan.transmitted_symbols);
        burst.input_gain = context.input_gain;
        burst.training_frequency_hz = context.training_frequency_hz;
        burst.delay_spread_symbols = context.delay_spread_symbols;
        burst.delay_spread_estimated = context.delay_spread_estimated;

        if (next_symbol > context.first_body_symbol)
        {
            if (next_symbol - context.first_body_symbol > history_symbols)
            {
                burst.unavailable = true;
            }
            else
            {
                for (auto symbol = context.first_body_symbol; symbol < next_symbol && burst.on_time.size() < burst.symbol_limit; ++symbol)
                {
                    burst.on_time.push_back(history[static_cast<std::size_t>(symbol) & history_mask]);
                }
            }
        }

        bursts.push_back(std::move(burst));
        active = !bursts.back().unavailable;
    }

    void end(modem::m110a::BodyReceiveFault reason, bool eom_found, std::size_t blocks_completed)
    {
        if (bursts.empty() || bursts.back().ended)
        {
            return;
        }

        auto& burst = bursts.back();
        burst.ended = true;
        burst.reason = reason;
        burst.eom_found = eom_found;
        burst.blocks_completed = blocks_completed;
    }

    void on_capture_gap()
    {
        if (!bursts.empty() && !bursts.back().ended)
        {
            bursts.back().gap = true;
        }
    }

    // The receiver scaled its ring by factor from first_symbol_index on (on_input_gain): the
    // retained symbols from there follow, so the collected body stays in one domain. Without
    // this a gain step inside a block puts its two halves at different levels and the first
    // block of a burst reads low.
    void on_input_gain(std::uint64_t first_symbol_index, float factor)
    {
        const auto oldest = next_symbol > history_symbols ? next_symbol - history_symbols : 0U;

        for (auto index = std::max(first_symbol_index, oldest); index < next_symbol; ++index)
        {
            history[static_cast<std::size_t>(index) & history_mask] *= factor;
        }

        if (!active)
        {
            return;
        }

        auto& burst = bursts.back();
        const auto first = first_symbol_index > burst.first_body_symbol ? static_cast<std::size_t>(first_symbol_index - burst.first_body_symbol) : 0U;

        for (auto k = first; k < burst.on_time.size(); ++k)
        {
            burst.on_time[k] *= factor;
        }
    }
};

struct App final : modem::m110a::BodyReceiveBurstTap
{
    Options options;
    Workspace workspace;
    modem::m110a::BodyReceiveStream stream;
    BurstCollector collector;
    // The stream's event sink is the collector itself (a typed interface).
    BurstCollector& sink = collector;
#if M110_BODY_RECEIVER_CIR_ENGINE
    TurboHost turbo;
#endif
    bool turbo_enabled{};

    // Printing state.
    BurstHeader header{};
    modem::m110a::BodyReceiveAnchorReport last_printed{};
    bool printed_any{};
    std::size_t next_burst_index{};
    std::size_t decoded_bursts{};
    std::size_t exact_payloads{};
    bool stop{};
    std::size_t blocks_processed{};
    std::size_t tap_symbols{};
    std::uint64_t last_symbol_index{}; // the newest tapped symbol: anchors a symbol index to the capture position

    // Per-burst tap facts for the adaptive path's diagnostics.
    std::size_t burst_blocks_completed{};
    bool burst_tap_ended{};
    modem::m110a::BodyReceiveFault burst_tap_reason{modem::m110a::BodyReceiveFault::none};
    bool burst_tap_eom{};
    modem::m110a::BodyMode burst_mode{};
    modem::common::DataRate burst_rate{};

    // The input stage ahead of the receiver ( phase 1, : the band-limiting
    // pre-filter always, the canceller with --cw-cancel), and the conditioned audio it made: the
    // capture every route reads (the whole-block 4800 route, the second pass), so their
    // positions and the stream's count the same samples. Pass 2's App bypasses its stage: the
    // audio it is given is already conditioned, and the filter must not run twice.
    modem::m110a::ReceiveInputStage stage{};
    bool bypass_stage{};
    std::vector<float> capture_audio{};
    ReencodeCollector reencode{}; // --reencode: the tapped body symbols per burst
    std::uint64_t samples_fed{};
    bool whole_block_burst{};
    std::uint64_t whole_block_begin_sample{};
    std::uint64_t whole_block_end_sample{};
    std::optional<std::uint64_t> burst_preamble_sample{}; // the burst's first preamble sample, when it can be placed
    std::uint64_t burst_end_sample{};                     // the capture position at the burst's end
    std::uint64_t whole_block_probe_sample{};             // EOM probe cadence (mirrors the worker)

    struct StageProfile
    {
        std::uint64_t total{};
        std::uint32_t maximum{};
        std::size_t strides{};
    };
    StageProfile scan_profile{};
    StageProfile decision_profile{};
    StageProfile callback_profile{};

    // The two-pass receiver: with defer_verdict the burst's verdict is kept here instead of
    // printed, so the selected pass prints under the rx_decode contract once both are in.
    struct PassVerdict
    {
        std::vector<std::uint8_t> bytes;
        bool eom_found{};
        std::size_t eom_bit_errors{};
        float agreement{}; // the turbo decoder's last re-encode agreement; 0 where it decoded nothing (75 bps, 4800 bps, the stream's bytes)
        modem::m110a::BodyMode mode{};
        std::size_t blocks{};
        // Where the burst lay in the capture: its first preamble sample, which anchors pass 2,
        // and its end.
        std::optional<std::uint64_t> preamble_sample{};
        std::uint64_t end_sample{};
    };
    bool defer_verdict{};
    float pending_agreement{}; // set before each verdict by the route that produced it
    std::optional<PassVerdict> deferred;

    void print_deferred(const PassVerdict& verdict)
    {
        defer_verdict = false;
        print_verdict(verdict.bytes, verdict.eom_found, verdict.eom_bit_errors);
    }

    void on_symbol(std::uint64_t symbol_index, modem::common::IQSample early, modem::common::IQSample on_time) noexcept override
    {
        auto& app = *this;
        ++app.tap_symbols;
        app.last_symbol_index = symbol_index;

        if (app.options.reencode)
        {
            app.reencode.on_symbol(symbol_index, on_time);
        }
#if M110_BODY_RECEIVER_CIR_ENGINE
        app.turbo.on_symbol(symbol_index, early, on_time);
#else
        static_cast<void>(symbol_index);
        static_cast<void>(early);
        static_cast<void>(on_time);
#endif
    }

    void on_capture_gap(std::uint64_t symbol_index, std::uint32_t estimated_missing_frames) noexcept override
    {
        static_cast<void>(symbol_index);
        static_cast<void>(estimated_missing_frames);
        if (options.reencode)
        {
            reencode.on_capture_gap();
        }
    }

    void on_input_gain(std::uint64_t first_symbol_index, float factor) noexcept override
    {
        auto& app = *this;

        if (app.options.reencode)
        {
            app.reencode.on_input_gain(first_symbol_index, factor);
        }
#if M110_BODY_RECEIVER_CIR_ENGINE
        app.turbo.on_input_gain(first_symbol_index, factor);
#endif
    }

    void on_burst_begin(const modem::m110a::BodyReceiveBurstContext& burst) noexcept override
    {
        auto& app = *this;
        app.begin_burst(burst);

        if (app.options.reencode)
        {
            app.reencode.begin(burst);
        }
    }

    void on_block_complete(std::size_t block_index) noexcept override
    {
        auto& app = *this;
        app.burst_blocks_completed = std::max(app.burst_blocks_completed, block_index + 1U);
#if M110_BODY_RECEIVER_CIR_ENGINE
        if (app.turbo_enabled)
        {
            app.turbo.block_complete(block_index);
        }
#endif
    }

    void on_burst_end(modem::m110a::BodyReceiveFault reason, bool eom_found, std::size_t blocks_completed) noexcept override
    {
        auto& app = *this;
        app.burst_tap_ended = true;
        app.burst_tap_reason = reason;
        app.burst_tap_eom = eom_found;
        app.burst_blocks_completed = blocks_completed;

        if (app.options.reencode)
        {
            app.reencode.end(reason, eom_found, blocks_completed);
        }
        app.whole_block_end_sample = app.samples_fed + modem::m110a::SerialBurstAudioCapture::tail_samples();
        app.burst_end_sample = app.samples_fed;
        app.header.ended = true;
        app.header.end_reason = reason;
#if M110_BODY_RECEIVER_CIR_ENGINE
        if (app.turbo_enabled)
        {
            app.turbo.end(reason, eom_found, blocks_completed);
        }
#endif
    }

    [[nodiscard]] modem::m110a::BodyReceiveBurstTap* tap() noexcept { return this; }

    // A commit the acquisition made: rx_decode's burst line. Finishes the
    // previous header first if it never reached a payload.
    void print_header(const modem::m110a::BodyReceiveAnchorReport& report)
    {
        close_dangling_header();
        header = BurstHeader{};
        header.valid = true;
        header.index = next_burst_index++;
        header.report = report;
        last_printed = report;
        printed_any = true;
        std::fprintf(g_out,
                     "burst=%zu start=%.3f timing=streaming correlation=%.4f frequency_offset_hz=%.2f preamble_symbol=%llu detected_segment=%llu countdown=%u "
                     "first_body_symbol=%llu supporting_segments=%zu mode=%u/%s\n",
                     header.index, static_cast<double>(report.first_preamble_symbol) / static_cast<double>(modem::m110a::body_symbol_rate_baud), static_cast<double>(report.normalized_correlation),
                     static_cast<double>(report.frequency_offset_hz), static_cast<unsigned long long>(report.first_preamble_symbol), static_cast<unsigned long long>(report.representative_segment),
                     static_cast<unsigned>(report.preamble_countdown), static_cast<unsigned long long>(report.first_body_symbol), report.supporting_segments,
                     static_cast<unsigned>(report.mode.data_rate), interleave_name(report.mode.interleave));
    }

    void close_dangling_header()
    {
        if (!header.valid || header.released)
        {
            return;
        }

        if (!header.begun)
        {
            std::fprintf(g_out, "  decode=failed reason=training_failure\n");
        }
        else
        {
            std::fprintf(g_out, "  decode=failed reason=%s\n", header.ended ? fault_name(header.end_reason) : "unreleased");
        }

        header.valid = false;
    }

    [[nodiscard]] static bool same_commit(const modem::m110a::BodyReceiveAnchorReport& a, const modem::m110a::BodyReceiveAnchorReport& b) noexcept
    {
        return a.first_body_symbol == b.first_body_symbol && a.representative_segment == b.representative_segment && a.supporting_segments == b.supporting_segments &&
               a.frequency_offset_hz == b.frequency_offset_hz && a.normalized_correlation == b.normalized_correlation && a.first_preamble_symbol == b.first_preamble_symbol;
    }

    void begin_burst(const modem::m110a::BodyReceiveBurstContext& burst)
    {
        const auto& report = stream.last_anchor_report();

        if (!printed_any || !same_commit(last_printed, report) || !header.valid || header.begun)
        {
            print_header(report);
        }

        header.begun = true;
        burst_blocks_completed = 0U;
        burst_tap_ended = false;
        burst_tap_reason = modem::m110a::BodyReceiveFault::none;
        burst_tap_eom = false;
        burst_mode = burst.mode;
        // The burst's first preamble sample, as the streaming decoder places it (): the
        // capture position less the symbols tapped since the preamble began, counted back at
        // the nominal rate. The burst context's first_body_symbol counts in the tap's index
        // space (the anchor report's symbols count from the receiver's own origin, so they
        // cannot place it). A count back past the capture's first sample by no more than a
        // clock's share of the preamble places it there; farther, it is not placed.
        const auto preamble_symbols = modem::m110a::body_preamble_symbols(burst.mode.interleave);
        burst_preamble_sample.reset();
        if (last_symbol_index + 1U + preamble_symbols >= burst.first_body_symbol)
        {
            const auto back = (last_symbol_index + 1U + preamble_symbols - burst.first_body_symbol) * modem::m110a::body_audio_samples_per_symbol;
            if (samples_fed >= back)
            {
                burst_preamble_sample = samples_fed - back;
            }
            else if (back - samples_fed <= modem::m110a::preamble_count_back_limit_samples)
            {
                burst_preamble_sample = 0U;
            }
        }
        burst_rate = burst.mode.data_rate;
        // The whole-block 4800 route mirrors the app: under the turbo engine a 4800
        // burst is decoded from its captured audio at burst end (the turbo engine
        // does not carry the uncoded mode).
        whole_block_burst = options.whole_block_4800 && turbo_enabled && burst.mode.data_rate == modem::common::DataRate::bps4800;
        whole_block_begin_sample = samples_fed;
        whole_block_probe_sample = samples_fed;
        const auto& anchor = report.anchor;
        std::fprintf(g_out,
                     "  stream_first_body_symbol=%llu stream_representative_segment=%llu winner_first_body_symbol=%llu winner_supporting_segments=%zu consensus_reanchored=%d "
                     "consensus_shift=%llu\n",
                     static_cast<unsigned long long>(report.first_body_symbol), static_cast<unsigned long long>(report.representative_segment),
                     static_cast<unsigned long long>(report.winner_first_body_symbol), report.winner_supporting_segments, report.consensus_reanchored ? 1 : 0,
                     static_cast<unsigned long long>(report.winner_first_body_symbol - report.first_body_symbol));

        if (burst.delay_spread_estimated)
        {
            std::fprintf(g_out, "  delay_spread_symbols=%zu\n", burst.delay_spread_symbols);
        }

        std::fprintf(g_out, "  training_frequency_hz=%.2f\n", static_cast<double>(burst.training_frequency_hz));
        std::fprintf(g_out,
                     "  anchor_precursor_lag=%zu anchor_precursor_fraction=%.3f anchor_precursor_candidates=%zu anchor_precursor_segments=%zu anchor_walk_segments=%zu "
                     "anchor_walk_rejected=%zu:%zu:%zu:%zu anchor_reanchored=%d anchor_reanchored_lag=%zu\n",
                     anchor.precursor_lag, static_cast<double>(anchor.precursor_fraction), anchor.precursor_candidates, anchor.precursor_segments, anchor.walk_segments, anchor.walk_rejected_frequency,
                     anchor.walk_rejected_correlation, anchor.walk_rejected_invalid, anchor.walk_rejected_mode, anchor.reanchored ? 1 : 0, anchor.reanchored_lag);
        std::fprintf(g_out, "  anchor_precursor_powers=");

        for (std::size_t lag = 0U; lag < anchor.precursor_powers.size(); ++lag)
        {
            std::fprintf(g_out, "%s%.3f", lag == 0U ? "" : ",", static_cast<double>(anchor.precursor_powers[lag]));
        }

        std::fprintf(g_out, "\n");
        std::fprintf(g_out, "  stream_geometry feedforward_taps=%zu cursor=%zu block_limit=%zu transmitted_symbols=%zu information_bits=%zu\n", burst.feedforward_taps, burst.cursor, burst.block_limit,
                     burst.plan.transmitted_symbols, burst.plan.information_bits);
        const char* anchor_rule = options.config.anchor_earliest_path ? "earliest" : "acquired";

#if M110_BODY_RECEIVER_CIR_ENGINE
        if (whole_block_burst)
        {
            std::fprintf(g_out, "  whole_block_4800=armed capture_begin_sample=%llu\n", static_cast<unsigned long long>(whole_block_begin_sample));
        }
        else if (turbo_enabled)
        {
            turbo.begin(burst, options.expect_enabled ? std::span<const std::uint8_t>{options.expected} : std::span<const std::uint8_t>{});
            const auto& seed = burst.seed;
            std::fprintf(g_out, "  turbo_seed seeded=%d precursor=%zu noise_variance=%.4f anchor_symbol=%.1f carrier_frequency_hz=%.2f acquisition_frequency_hz=%.2f\n", seed.seeded ? 1 : 0,
                         seed.precursor, static_cast<double>(seed.noise_variance), static_cast<double>(seed.anchor_symbol),
                         static_cast<double>(seed.carrier_frequency * static_cast<float>(modem::m110a::body_symbol_rate_baud) / two_pi),
                         static_cast<double>(seed.acquisition_frequency * static_cast<float>(modem::m110a::body_symbol_rate_baud) / two_pi));

            if (turbo.armed)
            {
                std::fprintf(g_out, "  equalizer_engine=siso anchor=%s\n", anchor_rule);
                std::fprintf(g_out, "  turbo_buffer first_symbol=%llu first_body_symbol=%zu block_capacity=%zu\n", static_cast<unsigned long long>(turbo.buffer_first_symbol), turbo.first_body_symbol,
                             turbo.block_capacity);

                if (!turbo.erasure_report.empty())
                {
                    std::fprintf(g_out, "  erasure %s\n", turbo.erasure_report.c_str());
                }

                return;
            }

            std::fprintf(g_out, "  turbo_unavailable=%s\n", turbo.unavailable.c_str());
        }
#endif

        std::fprintf(g_out, "  equalizer_engine=adaptive anchor=%s\n", anchor_rule);
    }

    [[nodiscard]] const char* adaptive_fec_name() const noexcept { return burst_rate == modem::common::DataRate::bps4800 ? "none" : "viterbi"; }

    void print_verdict(std::span<const std::uint8_t> bytes, bool eom_found, std::size_t eom_bit_errors)
    {
        if (defer_verdict)
        {
            deferred = PassVerdict{
                std::vector<std::uint8_t>(bytes.begin(), bytes.end()), eom_found, eom_bit_errors, pending_agreement, burst_mode, burst_blocks_completed, burst_preamble_sample, burst_end_sample};
            return;
        }

        std::fprintf(g_out, "  payload_hex=");

        for (const auto byte : bytes)
        {
            std::fprintf(g_out, "%02x", static_cast<unsigned>(byte));
        }

        std::fprintf(g_out, "\n  payload_ascii=");

        for (const auto byte : bytes)
        {
            std::fputc(byte >= 0x20U && byte <= 0x7EU ? static_cast<int>(byte) : '.', g_out);
        }

        std::fprintf(g_out, "\n  eom=%s eom_bit_errors=%zu\n", eom_found ? "found" : "not-found", eom_bit_errors);

        if (options.expect_enabled)
        {
            const auto& expected = options.expected;
            const auto compared = std::min(expected.size(), bytes.size());
            std::size_t bit_errors = 0U;

            for (std::size_t byte = 0U; byte < compared; ++byte)
            {
                bit_errors += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(expected[byte] ^ bytes[byte])));
            }

            // rx_decode's rule: an exact EOM and the expected octets.
            const bool exact = eom_found && eom_bit_errors == 0U && std::equal(bytes.begin(), bytes.end(), expected.begin(), expected.end());
            std::fprintf(g_out, "  exact_payload=%s expected_bytes=%zu received_bytes=%zu bit_errors=%zu compared_bits=%zu missing_bytes=%zu\n", exact ? "yes" : "no", expected.size(), bytes.size(),
                         bit_errors, compared * 8U, expected.size() > compared ? expected.size() - compared : 0U);
            exact_payloads += exact ? 1U : 0U;
        }
    }

    [[nodiscard]] std::size_t stream_bit_errors(std::span<const std::uint8_t> bytes) const noexcept
    {
        const auto& expected = options.expected;
        const auto compared = std::min(expected.size(), bytes.size());
        std::size_t bit_errors = 0U;

        for (std::size_t byte = 0U; byte < compared; ++byte)
        {
            bit_errors += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(expected[byte] ^ bytes[byte])));
        }

        return bit_errors + 8U * (expected.size() > compared ? expected.size() - compared : 0U);
    }

#if M110_BODY_RECEIVER_CIR_ENGINE
    // The whole-block 4800 route (the product default under the turbo engine):
    // decode the captured burst audio with the whole-block entry - the same call
    // the app's worker makes - and print its verdict under the rx_decode
    // contract. false = fall back to the stream bytes.
    bool release_whole_block()
    {
        const auto lead = modem::m110a::SerialBurstAudioCapture::lead_samples(burst_mode.interleave);
        const auto first = whole_block_begin_sample >= lead ? whole_block_begin_sample - lead : 0U;
        const auto last = std::min<std::uint64_t>(whole_block_end_sample, capture_audio.size());

        if (last <= first)
        {
            std::fprintf(g_out, "  whole_block_failed=capture_window_empty\n");
            return false;
        }

        modem::m110a::SerialBurstDecodeOptions decode{};
        decode.acquisition_start_symbols = modem::m110a::SerialBurstAudioCapture::acquisition_scan_symbols();
        const auto result = modem::m110a::decode_serial_burst(std::span<const float>{capture_audio}.subspan(static_cast<std::size_t>(first), static_cast<std::size_t>(last - first)), decode);

        if (!result)
        {
            std::fprintf(g_out, "  whole_block_failed=%s\n", result.error().message);
            return false;
        }

        const auto& decoded = result.value();
        std::fprintf(g_out,
                     "  whole_block_4800=decoded capture_samples=%llu whole_block_delay_spread=%zu provisional=%d reanchor_shift=%zu geometry=%s mean_probe_error=%.4f "
                     "original_mean=%.4f\n",
                     static_cast<unsigned long long>(last - first), decoded.delay_spread_symbols, decoded.provisional ? 1 : 0, decoded.reanchor_shift,
                     decoded.geometry == 1   ? "short"
                     : decoded.geometry == 2 ? "long"
                                             : "auto",
                     static_cast<double>(decoded.mean_probe_error), static_cast<double>(decoded.original_mean_probe_error));
        std::fprintf(g_out, "  fec_engine=none\n");
        std::fprintf(g_out, "  decoded_blocks=%zu\n", decoded.blocks);
        const auto& dfe = collector;
        const bool dfe_eom = dfe.fault == modem::m110a::BodyReceiveFault::none;
        std::fprintf(g_out, "  stream_release=%s stream_faults=%zu stream_eom_found=%d stream_blocks=%zu stream_bytes=%zu timing_rate=%.5f timing_rate_mode=%s", fault_name(dfe.fault), dfe.faults,
                     dfe_eom ? 1 : 0, burst_blocks_completed, dfe.bytes.size(), static_cast<double>(stream.frontend_timing_rate()), timing_rate_mode_name(stream.frontend_timing_rate_mode()));

        if (options.expect_enabled)
        {
            std::fprintf(g_out, " stream_bit_errors=%zu stream_exact=%d", stream_bit_errors(dfe.bytes),
                         dfe_eom && std::equal(dfe.bytes.begin(), dfe.bytes.end(), options.expected.begin(), options.expected.end()) ? 1 : 0);
        }

        std::fprintf(g_out, "\n");
        pending_agreement = 0.0F; // the uncoded mode has no re-encode agreement
        const std::span<const std::uint8_t> copy{decoded.payload};
        print_verdict(copy.first(campaign_tools::delivered_octets(copy.size(), options.config.maximum_payload_octets)), decoded.eom_found, decoded.eom_bit_errors);
        return true;
    }
#endif

    // The receiver released the burst: the final passes, then the payload.
    void release_burst()
    {
#if M110_BODY_RECEIVER_CIR_ENGINE
        if (whole_block_burst && release_whole_block())
        {
            whole_block_burst = false;
            header.released = true;
            header.valid = false;
            ++decoded_bursts;
            turbo.reset_burst();

            if (options.single_burst)
            {
                stop = true;
            }

            return;
        }
#endif
        whole_block_burst = false;

        if (!header.valid || !header.begun)
        {
            // A release without a begin (cannot happen: the tap's begin
            // precedes DCD); report what the receiver delivered anyway.
            const auto& report = stream.last_anchor_report();
            print_header(report);
            header.begun = true;
            std::fprintf(g_out, "  equalizer_engine=adaptive anchor=%s\n", options.config.anchor_earliest_path ? "earliest" : "acquired");
        }

        const auto& dfe = collector;
        const bool dfe_eom = dfe.fault == modem::m110a::BodyReceiveFault::none;
        bool turbo_payload = false;

#if M110_BODY_RECEIVER_CIR_ENGINE
        if (turbo_enabled && turbo.active)
        {
            turbo_payload = turbo.finish_burst();

            if (turbo_payload)
            {
                const auto& result = turbo.result;
                std::fprintf(g_out,
                             "  turbo_iterations_run=%zu turbo_early_exit=%d turbo_reestimate=%s turbo_seed_frequency=%s turbo_seed_used=%s turbo_seed_scores=%.3f:%.3f turbo_noise=%s "
                             "turbo_rows=%s turbo_changed_bits=%zu\n",
                             result.engine.iterations_run, result.engine.early_exit ? 1 : 0, options.turbo_reestimate ? "on" : "off",
                             options.turbo_seed_frequency == modem::m110a::TurboSeedFrequency::arbitrate ? "arbitrate"
                             : options.turbo_seed_frequency == modem::m110a::TurboSeedFrequency::tracker ? "tracker"
                                                                                                         : "acquisition",
                             result.engine.seed_frequency_used == modem::m110a::TurboSeedFrequency::tracker ? "tracker" : "acquisition", static_cast<double>(result.engine.seed_arbitration_score),
                             static_cast<double>(result.engine.seed_arbitration_other), options.turbo_noise_fitted ? "fitted" : "held",
                             options.turbo_rows == modem::m110a::TurboProbeRows::automatic ? "auto"
                             : options.turbo_rows == modem::m110a::TurboProbeRows::clean   ? "clean"
                                                                                           : "weighted",
                             result.engine.changed_bits);
                const auto equalized_final = turbo.decoder.equalized_symbols();
                const auto reference = modem::common::BitSpan{turbo.reference_tribits};
                const auto symbols = turbo.plan.transmitted_symbols;

                for (std::size_t block = 0U; block < result.blocks; ++block)
                {
                    if (!reference.empty() && (block + 1U) * symbols <= reference.size())
                    {
                        const auto expected_block = reference.subspan(block * symbols, symbols);
                        const auto equalized_block = equalized_final.subspan(block * symbols, symbols);
                        const auto symbol_errors = count_symbol_errors(equalized_block, expected_block);
                        std::fprintf(g_out, "  block=%zu reference_symbol_errors=%zu/%zu\n", block, symbol_errors, symbols);

                        if (symbol_errors != 0U)
                        {
                            print_symbol_error_profile(equalized_block, expected_block);
                        }
                    }
                }

                std::fprintf(g_out, "  fec_engine=turbo_siso\n");
                std::fprintf(g_out, "  decoded_blocks=%zu\n", result.blocks);
            }
            else
            {
                std::fprintf(g_out, "  turbo_failed=%s\n",
                             !turbo.probe_failure.empty()    ? turbo.probe_failure.c_str()
                             : !turbo.finish_failure.empty() ? turbo.finish_failure.c_str()
                                                             : turbo.unavailable.c_str());
            }

            std::fprintf(g_out, "  turbo_probes=");

            for (std::size_t index = 0U; index < turbo.probe_trace.size(); ++index)
            {
                std::fprintf(g_out, "%s%zu:%zu", index == 0U ? "" : ",", turbo.probe_trace[index].first, turbo.probe_trace[index].second);
            }

            std::fprintf(g_out, " turbo_probe_eom_blocks=%zu turbo_probe_seconds=%.2f turbo_finish_seconds=%.2f turbo_buffer_symbols=%zu\n", turbo.eom_found ? turbo.eom_blocks : 0U,
                         turbo.probe_seconds, turbo.finish_seconds, turbo.stream.size() / 2U);
        }
#endif

        if (!turbo_payload)
        {
            std::fprintf(g_out, "  fec_engine=%s\n", adaptive_fec_name());
            std::fprintf(g_out, "  decoded_blocks=%zu\n", burst_blocks_completed);
        }

        // The receiver's own outcome (the embedded path's bytes), never under
        // a name the campaign's payload/eom/exact regexes could match.
        std::fprintf(g_out, "  stream_release=%s stream_faults=%zu stream_eom_found=%d stream_blocks=%zu stream_bytes=%zu timing_rate=%.5f timing_rate_mode=%s", fault_name(dfe.fault), dfe.faults,
                     dfe_eom ? 1 : 0, burst_blocks_completed, dfe.bytes.size(), static_cast<double>(stream.frontend_timing_rate()), timing_rate_mode_name(stream.frontend_timing_rate_mode()));

        if (options.expect_enabled)
        {
            std::fprintf(g_out, " stream_bit_errors=%zu stream_exact=%d", stream_bit_errors(dfe.bytes),
                         dfe_eom && std::equal(dfe.bytes.begin(), dfe.bytes.end(), options.expected.begin(), options.expected.end()) ? 1 : 0);
        }

        std::fprintf(g_out, "\n");

        // The delivered copy: the turbo decoder's unless only the receiver's has an exact EOM, cut
        // to the payload cap (whole_burst_delivery.hpp). The receiver's copy is already capped by
        // its own configuration; the turbo copy is whole blocks.
        const auto cap = options.config.maximum_payload_octets;
#if M110_BODY_RECEIVER_CIR_ENGINE
        const bool turbo_exact_eom = turbo_payload && turbo.result.eom_found && turbo.result.eom_bit_errors == 0U;
        const bool deliver_turbo = turbo_payload && campaign_tools::choose_whole_burst_copy(turbo_exact_eom, dfe_eom) == campaign_tools::WholeBurstCopy::turbo;

        if (turbo_payload)
        {
            std::fprintf(g_out, "  whole_burst_copy=%s turbo_exact_eom=%d stream_exact_eom=%d\n", deliver_turbo ? "turbo" : "stream", turbo_exact_eom ? 1 : 0, dfe_eom ? 1 : 0);
        }

        if (deliver_turbo)
        {
            pending_agreement = turbo.observer.last_agreement;
            const std::span<const std::uint8_t> copy{turbo.payload};
            print_verdict(copy.first(campaign_tools::delivered_octets(copy.size(), cap)), turbo.result.eom_found, turbo.result.eom_bit_errors);
        }
        else
#endif
        {
            pending_agreement = 0.0F;
            const std::span<const std::uint8_t> copy{dfe.bytes};
            print_verdict(copy.first(campaign_tools::delivered_octets(copy.size(), cap)), dfe_eom, dfe_eom ? 0U : modem::m110a::body_eom_bits + 1U);
        }

        header.released = true;
        header.valid = false;
        ++decoded_bursts;
#if M110_BODY_RECEIVER_CIR_ENGINE
        turbo.reset_burst();
#endif

        if (options.single_burst)
        {
            stop = true;
        }
    }

    // After every receiver call: the payload for a released burst, then the
    // acquisition line for a new commit (the report is rewritten at every
    // commit; one that differs from the last printed is a new burst - two
    // commits with identical positions, correlation and frequency are not
    // distinguished, which no real capture produces).
    void after_call()
    {
        const auto& report = stream.last_anchor_report();

        if (collector.released)
        {
            release_burst();
            collector.clear();
        }

        if (report.valid && (!printed_any || !same_commit(last_printed, report)))
        {
            print_header(report);
        }
    }

    void step(std::span<const float> block)
    {
        const auto state_before = stream.state();
        const auto status = stream.process_audio_block(block, sink);
        ++blocks_processed;

        if (!status.is_ok())
        {
            std::fprintf(g_out, "process_audio_block failed at block %zu: %s\n", blocks_processed, status.message);
        }

        if (options.profile && (state_before == modem::m110a::BodyReceiveState::search || state_before == modem::m110a::BodyReceiveState::acquire))
        {
            const auto& sample = stream.last_cycle_sample();
            const auto scan = sample.stage_cycles[static_cast<std::size_t>(modem::m110a::BodyReceiveCycleStage::acquisition)];
            const auto decision = sample.stage_cycles[static_cast<std::size_t>(modem::m110a::BodyReceiveCycleStage::preamble)];
            scan_profile.total += scan;
            scan_profile.maximum = std::max(scan_profile.maximum, scan);
            ++scan_profile.strides;
            decision_profile.total += decision;
            decision_profile.maximum = std::max(decision_profile.maximum, decision);
            ++decision_profile.strides;
            callback_profile.total += sample.total_cycles;
            callback_profile.maximum = std::max(callback_profile.maximum, sample.total_cycles);
            ++callback_profile.strides;
        }

        after_call();

#if M110_BODY_RECEIVER_CIR_ENGINE
        // EOM probe (mirrors StreamingTurboWorker::probe_whole_block): the streaming
        // walk's own EOM match is unreliable on a fading uncoded burst, so while a
        // 4800 burst is open the captured audio is decoded whole-block at a growing
        // cadence and the first decode that finds the EOM ends the burst - the
        // release then prints the whole-block verdict as the app would emit it.
        if (whole_block_burst && header.valid && header.begun && !header.released && !header.ended)
        {
            const auto now = samples_fed + block.size();
            const auto span = now - whole_block_begin_sample;
            constexpr std::uint64_t minimum_span = 2U * static_cast<std::uint64_t>(modem::m110a::body_audio_sample_rate_hz);
            const auto interval = std::max<std::uint64_t>(minimum_span, span / 4U);

            if (span >= minimum_span && now >= whole_block_probe_sample + interval)
            {
                whole_block_probe_sample = now;
                const auto lead = modem::m110a::SerialBurstAudioCapture::lead_samples(burst_mode.interleave);
                const auto first = whole_block_begin_sample >= lead ? whole_block_begin_sample - lead : 0U;
                const auto last = std::min<std::uint64_t>(now, capture_audio.size());

                if (last > first)
                {
                    modem::m110a::SerialBurstDecodeOptions decode{};
                    decode.acquisition_start_symbols = modem::m110a::SerialBurstAudioCapture::acquisition_scan_symbols();
                    const auto probe =
                        modem::m110a::decode_serial_burst(std::span<const float>{capture_audio}.subspan(static_cast<std::size_t>(first), static_cast<std::size_t>(last - first)), decode);

                    if (probe && probe.value().eom_found)
                    {
                        std::fprintf(g_out, "  whole_block_probe=eom probe_samples=%llu blocks=%zu\n", static_cast<unsigned long long>(last - first), probe.value().blocks);
                        static_cast<void>(stream.abort_burst(sink, modem::m110a::BodyReceiveFault::none));
                        after_call();
                    }
                }
            }
        }
#endif
    }
};

// The turbo engine's options from the command line, for a pass's receiver. False on a
// genie file that cannot be read.
bool configure_turbo(App& app)
{
    auto& options = app.options;
#if M110_BODY_RECEIVER_CIR_ENGINE
    app.turbo_enabled = options.engine == Engine::siso;
    // Mirror the app: the whole-block 4800 route tolerates 2 EOM bit errors on the
    // streaming walk to END a 4800 burst (the payload comes from the whole-block decode).
    options.config.eom_maximum_bit_errors_uncoded = options.whole_block_4800 && app.turbo_enabled ? 2U : 0U;
    app.turbo.engine_options.iterations = options.turbo_iterations;
    app.turbo.engine_options.reestimate = options.turbo_reestimate;
    app.turbo.engine_options.seed_frequency = options.turbo_seed_frequency;
    app.turbo.engine_options.hold_seed_noise_iteration_one = !options.turbo_noise_fitted;
    app.turbo.engine_options.probe_rows = options.turbo_rows;
    app.turbo.engine_options.genie_data_aided_ce = options.genie_data_aided_ce;
    app.turbo.engine_options.genie_reject_wrong = options.genie_reject_wrong;

    if (!options.genie_support_path.empty())
    {
        // G-support: load the cir_maximum_taps-byte active-tap mask (1 = estimate this tap).
        std::FILE* file = std::fopen(options.genie_support_path.c_str(), "rb");

        if (file == nullptr)
        {
            std::fprintf(stderr, "--genie-support: cannot open %s\n", options.genie_support_path.c_str());
            return false;
        }

        app.turbo.genie_support_storage.assign(modem::common::cir_maximum_taps, 0U);
        const bool ok = std::fread(app.turbo.genie_support_storage.data(), 1U, modem::common::cir_maximum_taps, file) == modem::common::cir_maximum_taps;
        std::fclose(file);

        if (!ok)
        {
            std::fprintf(stderr, "--genie-support: %s must be %zu bytes\n", options.genie_support_path.c_str(), modem::common::cir_maximum_taps);
            return false;
        }

        app.turbo.engine_options.genie_support = true;
        app.turbo.engine_options.genie_support_mask = std::span<const std::uint8_t>{app.turbo.genie_support_storage};
        std::fprintf(g_out, "genie_support=%s active_taps=%d/%zu\n", options.genie_support_path.c_str(),
                     static_cast<int>(std::count(app.turbo.genie_support_storage.begin(), app.turbo.genie_support_storage.end(), std::uint8_t{1})), modem::common::cir_maximum_taps);
    }
    app.turbo.engine_options.eiv_channel_estimation = options.eiv_channel_estimation;
    app.turbo.engine_options.eiv_uniform_weight = options.eiv_uniform_weight;
    app.turbo.engine_options.cir_smoothing = options.turbo_cir_smoothing;
    app.turbo.engine_options.cir_smoothing_adaptive = options.turbo_cir_adaptive;
    app.turbo.engine_options.cir_smoothing_noise_aware = options.turbo_cir_noise_aware;
    app.turbo.engine_options.cir_smoothing_cutoff = options.turbo_cir_cutoff;
    app.turbo.engine_options.cir_robust = options.turbo_cir_robust;
    app.turbo.genie_phys_dump_path = options.genie_phys_dump_path;
    app.turbo.erasure_seconds = options.erasure_seconds;

    if (!options.genie_phys_path.empty())
    {
        if (!load_anchor_channels(options.genie_phys_path, app.turbo.genie_phys_storage, app.turbo.genie_phys_theta_storage, app.turbo.genie_phys_frequency_storage))
        {
            return false;
        }

        app.turbo.engine_options.genie_phys_inject = true;
        app.turbo.engine_options.genie_phys_channel = modem::common::IQSampleSpan{app.turbo.genie_phys_storage};

        if (options.genie_phys_reref)
        {
            app.turbo.engine_options.genie_phys_theta = std::span<const float>{app.turbo.genie_phys_theta_storage};
        }

        // --genie-sync: force the clean dump's per-anchor carrier frame
        // (theta_start + frequency) into the noisy decode's solve_anchor, so the
        // signal is derotated in the true/clean frame and the injected clean CIR
        // needs no re-referencing (the reref delta collapses to ~0). Unblocks the
        // G-phys brink waterfall where the noisy per-anchor frame is unreliable.
        if (options.genie_sync)
        {
            app.turbo.engine_options.genie_phys_force_frame = true;
            app.turbo.engine_options.genie_phys_theta = std::span<const float>{app.turbo.genie_phys_theta_storage};
            app.turbo.engine_options.genie_phys_frequency = std::span<const float>{app.turbo.genie_phys_frequency_storage};
        }

        std::fprintf(g_out, "genie_phys=%s anchors=%zu taps=%zu reref=%d sync=%d\n", options.genie_phys_path.c_str(), app.turbo.genie_phys_storage.size() / modem::common::cir_maximum_taps,
                     modem::common::cir_maximum_taps, options.genie_phys_reref ? 1 : 0, options.genie_sync ? 1 : 0);
    }

    app.turbo.eom_maximum_bit_errors = options.turbo_eom_errors;
    app.turbo.diag = options.diag_turbo;
#else
    if (options.engine == Engine::siso)
    {
        std::fprintf(stderr, "--engine siso needs the CIR engine (M110_BODY_RECEIVER_CIR_ENGINE) compiled in\n");
        return false;
    }
#endif
    return true;
}

// The receiver on a capture: its tap, its workspace, its configuration.
bool start_receiver(App& app, std::span<const float> samples)
{
    const auto& options = app.options;
    app.stream.set_burst_tap(app.tap());
    modem::m110a::ReceiveInputSettings stage_settings{};
    stage_settings.cw_cancel = options.cw_cancel;
    app.stage.configure(stage_settings, capture_block_samples); // the stage keeps this grid
    app.capture_audio.clear();
    app.capture_audio.reserve(samples.size() + options.silence_blocks * capture_block_samples + app.stage.delay_samples());
    const auto initialized = app.stream.initialize(options.config, app.workspace.view());

    if (!initialized.is_ok())
    {
        std::fprintf(stderr, "receiver initialize failed: %s\n", initialized.message);
        return false;
    }
    return true;
}

// The capture through the receiver in the application's strides, then the silence, then a
// burst still open is ended as the audio device stopping would end it.
void run_capture(App& app, std::span<const float> samples)
{
    const auto& options = app.options;
    std::array<float, capture_block_samples> block{};

    // Every block through the input stage first; the conditioned block is what the receiver
    // hears and what the capture keeps.
    // After a --single-burst stop the receiver hears nothing more, but on --two-pass the rest
    // of the capture is still conditioned into capture_audio, the audio any live pass 2 would
    // have after the release (: a 75 bps pass 1 the group gate
    // released after three blocks left pass 2 only those three). At 75 bps this models a
    // pass 2 the product does not run: the streaming decoder skips it on every route but the
    // windowed one (modem/m110a/streaming_burst_decoder.cpp, SecondPassSkip::route).
    const auto feed = [&app](std::span<const float> raw)
    {
        // Empty while the stage holds its delay back; then one out per one in.
        const auto conditioned = app.bypass_stage ? raw : app.stage.process(raw);
        if (conditioned.empty())
        {
            return;
        }
        app.capture_audio.insert(app.capture_audio.end(), conditioned.begin(), conditioned.end());
        if (app.stop)
        {
            return;
        }
        app.step(conditioned);
        app.samples_fed += conditioned.size();
    };
    const bool keep_capture = options.two_pass;

    for (std::size_t offset = 0U; offset < samples.size() && (!app.stop || keep_capture); offset += capture_block_samples)
    {
        const auto count = std::min(capture_block_samples, samples.size() - offset);

        for (std::size_t index = 0U; index < count; ++index)
        {
            block[index] = samples[offset + index];
        }

        feed(std::span<const float>{block.data(), count});
    }

    block = {};

    for (std::size_t silent = 0U; silent < options.silence_blocks && (!app.stop || keep_capture); ++silent)
    {
        feed(block);
    }

    // The capture is over: a burst still in the body (its EOM never read
    // by the DFE and loss of lock disabled) ends now, as the audio device
    // stopping would end it, so the turbo decode runs on its completed
    // blocks and the verdict is printed.
    if (!app.stop && (app.stream.state() == modem::m110a::BodyReceiveState::body || app.stream.state() == modem::m110a::BodyReceiveState::tail))
    {
        const auto aborted = app.stream.abort_burst(app.sink, modem::m110a::BodyReceiveFault::stream_discontinuity);

        if (!aborted.is_ok())
        {
            std::fprintf(g_out, "abort_burst failed: %s\n", aborted.message);
        }

        app.after_call();
    }

    app.close_dangling_header();
}

[[nodiscard]] modem::m110a::PassFigure figure_of(const App::PassVerdict& verdict)
{
    return modem::m110a::PassFigure{verdict.eom_found && verdict.eom_bit_errors == 0U, verdict.agreement};
}

// One pass's figures for the two-pass report, never under a name the campaign's payload /
// eom / exact regexes match.
void print_pass(const App& app, int pass, const App::PassVerdict& verdict)
{
    const auto& expected = app.options.expected;
    const auto compared = std::min(expected.size(), verdict.bytes.size());
    std::size_t bit_errors = 0U;
    for (std::size_t byte = 0U; byte < compared; ++byte)
    {
        bit_errors += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(expected[byte] ^ verdict.bytes[byte])));
    }
    const bool exact = app.options.expect_enabled && verdict.eom_found && verdict.eom_bit_errors == 0U && std::equal(verdict.bytes.begin(), verdict.bytes.end(), expected.begin(), expected.end());
    std::fprintf(g_out, "two_pass pass=%d mode=%u/%s blocks=%zu bytes=%zu eom_exact=%d eom_bit_errors=%zu agreement=%.3f exact=%d bit_errors=%zu missing=%zu\n", pass,
                 static_cast<unsigned>(verdict.mode.data_rate), interleave_name(verdict.mode.interleave), verdict.blocks, verdict.bytes.size(), figure_of(verdict).exact_eom ? 1 : 0,
                 verdict.eom_bit_errors, static_cast<double>(verdict.agreement), exact ? 1 : 0, bit_errors, expected.size() > compared ? expected.size() - compared : 0U);
    // Each pass's own octets, so an offline reader can compare the passes (the
    // live-capture bank's "confirmed" label needs two independent decodes agreeing). The
    // delivered payload_hex below is the chosen pass's alone.
    // The octets are ciphertext: their SHA-256 by default, the hex only on --payload-hex.
    if (app.options.payload_hex)
    {
        std::fprintf(g_out, "two_pass_payload pass=%d octets=%zu eom=%s eom_bit_errors=%zu hex=", pass, verdict.bytes.size(), verdict.eom_found ? "found" : "not-found", verdict.eom_bit_errors);
        for (const auto byte : verdict.bytes)
        {
            std::fprintf(g_out, "%02x", static_cast<unsigned>(byte));
        }
        std::fprintf(g_out, "\n");
        return;
    }
    campaign_tools::Sha256 digest;
    digest.update(std::as_bytes(std::span<const std::uint8_t>{verdict.bytes}));
    std::fprintf(g_out, "two_pass_payload pass=%d octets=%zu eom=%s eom_bit_errors=%zu sha256=%s\n", pass, verdict.bytes.size(), verdict.eom_found ? "found" : "not-found", verdict.eom_bit_errors,
                 digest.finish_hex().c_str());
}

// The two-pass receiver () on the first burst: pass 2 from pass 1's bytes,
// its own receiver with the timing tracker off on the re-sampled capture, then rule C.
// The re-encode check's report . For every burst the collector holds: the
// decoded octets framed and encoded again (burst_reference), aligned with the tapped body
// symbols at the burst's first body symbol, each block's residual carrier ramp taken out on
// its probes, and per block the gain-only correlation over all symbols, over the data
// symbols and over the probes, a channel fitted on the probe rows alone and the fraction of
// the data symbols' power it explains (the measure a wrong decode cannot pass by matching
// the probes), and the per-frame data correlation for the report. A block the receiver
// never equalized (after a loss of lock) is still measured and marked equalized=0. The
// verdict is the data correlation of every received block against the threshold.
std::string g_reencode_entries; // JSON objects for the report, comma separated

constexpr double reencode_pi = 3.14159265358979323846;
constexpr int reencode_first_lag = -2; // two precursor taps, as the receiver's geometry allows

// One block's measures.
struct ReencodeBlock
{
    bool equalized{};
    double c_all{};
    double c_data{};
    double c_probe{};
    double c_data_frames{};                     // frame-coherent with the alignment tracked on the probes: the verdict's figure
    double c_probe_frames{};                    // the same for the probes alone: the sync check
    campaign_tools::TrackedCorrelation track{}; // the alignment's walk over the block (symbols)
    double fit_data{};
    double fit_all{};
    campaign_tools::PhaseRamp ramp{};
    campaign_tools::ChannelFit fit{};
    std::string frames_json; // the per-frame data correlations
};

// The rows of one block: every symbol, the data symbols, the probes, and the rows the channel
// fit may use (the probe rows whose regressors are all probes; every row for a mode without
// probes). Built for the block and cleared after it, so the whole-burst arrays stay small.
struct ReencodeRows
{
    std::vector<std::uint8_t> all;
    std::vector<std::uint8_t> data;
    std::vector<std::uint8_t> probe;
    std::vector<std::uint8_t> fit;
    std::vector<std::uint8_t> frame;

    explicit ReencodeRows(std::size_t symbols) : all(symbols), data(symbols), probe(symbols), fit(symbols), frame(symbols) {}

    void set(std::size_t first, std::size_t count, campaign_tools::Rows known, campaign_tools::Rows known_regressors, bool probes)
    {
        for (std::size_t k = first; k < first + count; ++k)
        {
            all[k] = 1U;
            data[k] = known[k] != 0U ? 0U : 1U;
            probe[k] = known[k];
            fit[k] = probes ? known_regressors[k] : 1U;
        }
    }

    void clear(std::size_t first, std::size_t count)
    {
        for (std::size_t k = first; k < first + count; ++k)
        {
            all[k] = 0U;
            data[k] = 0U;
            probe[k] = 0U;
            fit[k] = 0U;
        }
    }
};

// The data correlation of each frame of the block, as a JSON array body.
std::string reencode_frames_json(campaign_tools::Symbols flat, campaign_tools::Symbols expected, ReencodeRows& rows, std::size_t first, std::size_t count, std::size_t frame_symbols)
{
    std::string frames_json;

    for (std::size_t frame_first = first; frame_first < first + count; frame_first += frame_symbols)
    {
        const auto frame_last = std::min(frame_first + frame_symbols, first + count);

        for (std::size_t k = frame_first; k < frame_last; ++k)
        {
            rows.frame[k] = rows.data[k];
        }

        char text[32];
        std::snprintf(text, sizeof text, "%s%.3f", frames_json.empty() ? "" : ",", campaign_tools::normalized_correlation(flat, expected, rows.frame));
        frames_json += text;

        for (std::size_t k = frame_first; k < frame_last; ++k)
        {
            rows.frame[k] = 0U;
        }
    }

    return frames_json;
}

// Block `block` of the burst: its carrier ramp (read on the probes where the mode has them)
// taken out into `flat`, then the correlations and the probe-fitted channel.
ReencodeBlock measure_reencode_block(const campaign_tools::BurstReference& reference, campaign_tools::Symbols received, std::span<modem::common::IQSample> flat, ReencodeRows& rows,
                                     campaign_tools::Rows known_regressors, campaign_tools::ChannelFitOptions fit_options, std::span<const campaign_tools::ChunkAgreement> track, std::size_t block,
                                     std::size_t blocks_completed)
{
    using campaign_tools::Rows;
    const auto count = reference.plan.transmitted_symbols;
    const auto first = block * count;
    const bool probes = reference.known_symbols != 0U;
    const campaign_tools::Symbols expected{reference.symbols.data(), flat.size()};
    const Rows known{reference.known.data(), flat.size()};
    rows.set(first, count, known, known_regressors, probes);

    ReencodeBlock measured;
    measured.equalized = block < blocks_completed;
    const auto block_received = received.subspan(first, count);
    const auto block_expected = expected.subspan(first, count);
    const Rows ramp_rows = probes ? Rows{rows.probe}.subspan(first, count) : Rows{};
    measured.ramp = campaign_tools::estimate_phase_ramp(block_received, block_expected, ramp_rows);
    campaign_tools::remove_phase_ramp(block_received, measured.ramp, flat.subspan(first, count));
    const campaign_tools::Symbols flat_view{flat.data(), flat.size()};
    const auto frame_symbols = reference.plan.frame_symbols() != 0U ? reference.plan.frame_symbols() : 32U;
    measured.c_all = campaign_tools::normalized_correlation(flat_view, expected, rows.all);
    measured.c_data = campaign_tools::normalized_correlation(flat_view, expected, rows.data);
    measured.c_probe = probes ? campaign_tools::normalized_correlation(flat_view, expected, rows.probe) : 0.0;
    // Frame-coherent with the alignment tracked (the verdict's figure): a fading channel turns
    // its phase inside a 4.8 s long-interleave block, a body start can sit a symbol off the tap,
    // and a clock offset walks the stream a symbol every few seconds; each 40-symbol frame keeps
    // its phase, and the track (one over the whole burst, read here for this block's chunks)
    // follows the lag.
    measured.track = campaign_tools::aggregate_tracked(track);
    measured.c_data_frames = measured.track.data;
    measured.c_probe_frames = measured.track.probe;
    measured.fit = campaign_tools::fit_channel(flat_view, expected, fit_options, rows.fit);
    measured.fit_data = measured.fit.solved ? 1.0 - campaign_tools::residual_fraction(flat_view, expected, measured.fit, rows.data) : 0.0;
    measured.fit_all = measured.fit.solved ? 1.0 - campaign_tools::residual_fraction(flat_view, expected, measured.fit, rows.all) : 0.0;
    measured.frames_json = reencode_frames_json(flat_view, expected, rows, first, count, frame_symbols);
    rows.clear(first, count);
    return measured;
}

// The fitted taps as "lag:dB,..." for the line and as JSON objects for the report.
void reencode_taps_text(const campaign_tools::ChannelFit& fit, std::string& text_out, std::string& json_out)
{
    for (std::size_t tap = 0U; tap < fit.taps.size(); ++tap)
    {
        const auto magnitude = std::abs(fit.taps[tap]);
        const auto db = magnitude > 0.0 ? 20.0 * std::log10(magnitude) : -200.0;
        const auto degrees = std::arg(fit.taps[tap]) * 180.0 / reencode_pi;
        const auto lag = fit.first_lag + static_cast<int>(tap);
        char text[96];
        std::snprintf(text, sizeof text, "%s%d:%.1f", tap == 0U ? "" : ",", lag, db);
        text_out += text;
        std::snprintf(text, sizeof text, "%s{\"lag\":%d,\"db\":%.2f,\"degrees\":%.1f}", tap == 0U ? "" : ",", lag, db, degrees);
        json_out += text;
    }
}

// One block's line and its JSON object (appended to blocks_json).
void print_reencode_block(int pass, std::size_t burst_index, std::size_t block, const ReencodeBlock& measured, std::string& blocks_json)
{
    const auto frequency_hz = measured.ramp.radians_per_symbol * static_cast<double>(modem::m110a::body_symbol_rate_baud) / (2.0 * reencode_pi);
    std::string taps_text;
    std::string taps_json;

    if (measured.fit.solved)
    {
        reencode_taps_text(measured.fit, taps_text, taps_json);
    }

    std::fprintf(g_out,
                 "reencode_block pass=%d burst=%zu block=%zu equalized=%d c_data_frames=%.3f c_probe_frames=%.3f lag_first=%d lag_last=%d c=%.3f c_data=%.3f c_probe=%.3f fit_data=%.3f "
                 "fit_all=%.3f fit_rows=%zu frequency_hz=%.2f taps_db=%s\n",
                 pass, burst_index, block, measured.equalized ? 1 : 0, measured.c_data_frames, measured.c_probe_frames, measured.track.lag_first, measured.track.lag_last, measured.c_all,
                 measured.c_data, measured.c_probe, measured.fit_data, measured.fit_all, measured.fit.rows, frequency_hz, measured.fit.solved ? taps_text.c_str() : "unsolved");
    char head[512];
    std::snprintf(head, sizeof head,
                  "%s{\"block\":%zu,\"equalized\":%s,\"c_data_frames\":%.4f,\"c_probe_frames\":%.4f,\"lag_first\":%d,\"lag_last\":%d,\"lag_minimum\":%d,\"lag_maximum\":%d,\"c\":%.4f,"
                  "\"c_data\":%.4f,\"c_probe\":%.4f,\"fit_data\":%.4f,\"fit_all\":%.4f,\"fit_rows\":%zu,\"frequency_hz\":%.3f,\"phase_degrees\":%.1f,",
                  block == 0U ? "" : ",", block, measured.equalized ? "true" : "false", measured.c_data_frames, measured.c_probe_frames, measured.track.lag_first, measured.track.lag_last,
                  measured.track.lag_minimum, measured.track.lag_maximum, measured.c_all, measured.c_data, measured.c_probe, measured.fit_data, measured.fit_all, measured.fit.rows, frequency_hz,
                  measured.ramp.phase_radians * 180.0 / reencode_pi);
    blocks_json += head;
    blocks_json += "\"taps\":[" + taps_json + "],\"frames_c_data\":[" + measured.frames_json + "]}";
}

// The burst's summary over its blocks.
struct ReencodeSummary
{
    std::size_t blocks_expected{};
    std::size_t blocks_received{};
    std::size_t blocks_equalized{};
    std::size_t taps{};
    double c_frames_min{}; // frame-coherent data correlation: the verdict's figure
    double c_frames_median{};
    double c_data_min{};
    double c_data_median{};
    double fit_data_min{};
    const char* screen{"suspect"}; // consistent | suspect | not_screened
    const char* reason{""};        // consistent: ""; suspect: below_threshold | short | unequalized; not_screened: capture_gap | other_burst | unavailable
    // The alignment's walk over the burst, the capture clock against the transmitter's: the last
    // block's last lag less the first block's first lag, in symbols and in parts per million of the span.
    int lag_first{};
    int lag_last{};
    double clock_walk_ppm{};
};

void print_reencode_summary(const Options& options, int pass, std::size_t burst_index, const ReencodeBurst& burst, const ReencodeSummary& summary, const std::string& blocks_json)
{
    std::fprintf(g_out,
                 "reencode pass=%d burst=%zu mode=%u/%s octets=%zu blocks_expected=%zu blocks_received=%zu blocks_equalized=%zu symbols_tapped=%zu first_body_symbol=%llu "
                 "input_gain=%.4f training_frequency_hz=%.2f delay_spread_symbols=%zu taps=%zu first_lag=%d threshold=%.2f c_frames_min=%.3f c_frames_median=%.3f c_data_min=%.3f "
                 "c_data_median=%.3f fit_data_min=%.3f end=%u eom=%d screen=%s reason=%s\n",
                 pass, burst_index, static_cast<unsigned>(burst.mode.data_rate), interleave_name(burst.mode.interleave), options.reencode_octets.size(), summary.blocks_expected,
                 summary.blocks_received, summary.blocks_equalized, burst.on_time.size(), static_cast<unsigned long long>(burst.first_body_symbol), static_cast<double>(burst.input_gain),
                 static_cast<double>(burst.training_frequency_hz), burst.delay_spread_symbols, summary.taps, reencode_first_lag, static_cast<double>(options.reencode_threshold), summary.c_frames_min,
                 summary.c_frames_median, summary.c_data_min, summary.c_data_median, summary.fit_data_min, static_cast<unsigned>(burst.reason), burst.eom_found ? 1 : 0, summary.screen,
                 summary.reason);
    std::fprintf(g_out, "reencode_screen pass=%d burst=%zu screen=%s reason=%s clock_walk_symbols=%d clock_walk_ppm=%.0f\n", pass, burst_index, summary.screen, summary.reason,
                 summary.lag_last - summary.lag_first, summary.clock_walk_ppm);

    if (options.reencode_out.empty())
    {
        return;
    }

    char head[768];
    std::snprintf(head, sizeof head,
                  "%s{\"pass\":%d,\"burst\":%zu,\"mode\":\"%u/%s\",\"blocks_expected\":%zu,\"blocks_received\":%zu,\"blocks_equalized\":%zu,\"symbols_tapped\":%zu,"
                  "\"first_body_symbol\":%llu,\"input_gain\":%.5f,\"training_frequency_hz\":%.3f,\"delay_spread_symbols\":%zu,\"delay_spread_estimated\":%s,\"taps\":%zu,\"first_lag\":%d,"
                  "\"threshold\":%.3f,\"c_frames_min\":%.4f,\"c_frames_median\":%.4f,\"c_data_min\":%.4f,\"c_data_median\":%.4f,\"fit_data_min\":%.4f,\"end_reason\":%u,"
                  "\"eom_found\":%s,\"screen\":\"%s\",\"screen_reason\":\"%s\",\"clock_walk_symbols\":%d,\"clock_walk_ppm\":%.1f,\"blocks\":[",
                  g_reencode_entries.empty() ? "" : ",", pass, burst_index, static_cast<unsigned>(burst.mode.data_rate), interleave_name(burst.mode.interleave), summary.blocks_expected,
                  summary.blocks_received, summary.blocks_equalized, burst.on_time.size(), static_cast<unsigned long long>(burst.first_body_symbol), static_cast<double>(burst.input_gain),
                  static_cast<double>(burst.training_frequency_hz), burst.delay_spread_symbols, burst.delay_spread_estimated ? "true" : "false", summary.taps, reencode_first_lag,
                  static_cast<double>(options.reencode_threshold), summary.c_frames_min, summary.c_frames_median, summary.c_data_min, summary.c_data_median, summary.fit_data_min,
                  static_cast<unsigned>(burst.reason), burst.eom_found ? "true" : "false", summary.screen, summary.reason, summary.lag_last - summary.lag_first, summary.clock_walk_ppm);
    g_reencode_entries += head;
    g_reencode_entries += blocks_json;
    g_reencode_entries += "]}";
}

// --reencode-symbols: the symbols the measures see and the reference, one complex float32 each,
// for a desk check (the first burst of pass 1).
void dump_reencode_symbols(const Options& options, int pass, std::size_t burst_index, campaign_tools::Symbols received, const campaign_tools::BurstReference& reference, std::size_t symbols)
{
    if (options.reencode_symbols.empty() || burst_index != 0U || pass != 1)
    {
        return;
    }

    const auto dump = [](const std::string& path, std::span<const modem::common::IQSample> values)
    {
        if (std::FILE* file = std::fopen(path.c_str(), "wb"); file != nullptr)
        {
            std::fwrite(values.data(), sizeof(modem::common::IQSample), values.size(), file);
            std::fclose(file);
        }
    };
    dump(options.reencode_symbols + ".rx.c64", received);
    dump(options.reencode_symbols + ".ref.c64", std::span<const modem::common::IQSample>{reference.symbols.data(), symbols});
    std::fprintf(g_out, "reencode_symbols=%s symbols=%zu\n", options.reencode_symbols.c_str(), symbols);
}

// The alignment track over the whole burst : chunks of at most 16 frames that
// divide a block, each chunk's lag within +-3 of the previous one's, guided by the probes; with
// the chunks a block holds, so a block's figures read its own chunks.
struct ReencodeTrack
{
    std::vector<campaign_tools::ChunkAgreement> chunks;
    std::size_t chunks_per_block{};
};

ReencodeTrack reencode_track(const campaign_tools::BurstReference& reference, campaign_tools::Symbols received, std::size_t symbols)
{
    constexpr std::size_t maximum_chunk_frames = 16U;
    constexpr int maximum_lag = 3;
    const auto frame_symbols = reference.plan.frame_symbols() != 0U ? reference.plan.frame_symbols() : 32U;
    const auto frames_per_block = reference.plan.transmitted_symbols / frame_symbols;
    const auto chunk_frames = campaign_tools::chunk_frames_for(frames_per_block, maximum_chunk_frames);
    ReencodeTrack track;
    track.chunks_per_block = frames_per_block / chunk_frames;
    track.chunks = campaign_tools::track_alignment(received, campaign_tools::Symbols{reference.symbols.data(), symbols}, campaign_tools::Rows{reference.known.data(), symbols}, frame_symbols,
                                                   chunk_frames, maximum_lag);
    return track;
}

// One burst of the collector against the octets: the reference, the blocks, the summary.
// A burst the screen does not judge: the octets belong to another burst of the capture, a
// capture gap sits inside it, or its body boundary was behind the retained history.
void print_reencode_not_screened(const Options& options, int pass, std::size_t burst_index, const ReencodeBurst& burst, const char* reason)
{
    ReencodeSummary summary;
    summary.screen = "not_screened";
    summary.reason = reason;
    print_reencode_summary(options, pass, burst_index, burst, summary, std::string{});
}

void report_reencode_burst(const Options& options, int pass, std::size_t burst_index, const ReencodeBurst& burst)
{
    if (burst_index != options.reencode_burst)
    {
        print_reencode_not_screened(options, pass, burst_index, burst, "other_burst");
        return;
    }
    if (burst.unavailable)
    {
        print_reencode_not_screened(options, pass, burst_index, burst, "unavailable");
        return;
    }
    if (burst.gap || options.reencode_gap)
    {
        // The alignment track cannot cross a gap: one the receiver announced (the live path's
        // capture edits, the host's gap notices), or one the clip's sidecar recorded (--reencode-gap).
        print_reencode_not_screened(options, pass, burst_index, burst, "capture_gap");
        return;
    }

    const auto reference_result = campaign_tools::make_burst_reference(burst.mode, options.reencode_octets);

    if (!reference_result)
    {
        std::fprintf(g_out, "reencode pass=%d burst=%zu error=%s\n", pass, burst_index, reference_result.error().message);
        return;
    }

    const auto& reference = reference_result.value();
    ReencodeSummary summary;
    summary.blocks_expected = reference.blocks;
    summary.blocks_received = std::min(reference.blocks, burst.on_time.size() / reference.plan.transmitted_symbols);
    summary.taps = options.reencode_taps != 0U ? options.reencode_taps : std::clamp<std::size_t>(burst.delay_spread_symbols + 3U, 4U, 16U);
    const auto symbols = summary.blocks_received * reference.plan.transmitted_symbols;
    const campaign_tools::ChannelFitOptions fit_options{reencode_first_lag, summary.taps};
    // The tapped symbols sit at the front end's fixed carrier: the acquisition's frequency is
    // still on them (the equalizer takes it out downstream). Taken out here first, so the
    // per-block ramp estimate (whose range is +-37 Hz) sees only the residual.
    std::vector<modem::common::IQSample> carrier_corrected(symbols);
    const campaign_tools::PhaseRamp acquired_carrier{static_cast<double>(burst.training_frequency_hz) * 2.0 * reencode_pi / static_cast<double>(modem::m110a::body_symbol_rate_baud), 0.0};
    campaign_tools::remove_phase_ramp(campaign_tools::Symbols{burst.on_time.data(), symbols}, acquired_carrier, carrier_corrected);
    const campaign_tools::Symbols received{carrier_corrected};

    dump_reencode_symbols(options, pass, burst_index, received, reference, symbols);
    const auto known_regressors = campaign_tools::known_rows(campaign_tools::Rows{reference.known.data(), symbols}, fit_options);
    const auto [track, chunks_per_block] = reencode_track(reference, received, symbols);
    std::vector<modem::common::IQSample> flat(symbols);
    ReencodeRows rows{symbols};
    std::vector<double> c_data_values;
    std::vector<double> c_frames_values;
    std::string blocks_json;
    summary.fit_data_min = 1.0;

    for (std::size_t block = 0U; block < summary.blocks_received; ++block)
    {
        const auto block_track = std::span<const campaign_tools::ChunkAgreement>{track}.subspan(block * chunks_per_block, chunks_per_block);
        const auto measured = measure_reencode_block(reference, received, flat, rows, known_regressors, fit_options, block_track, block, burst.blocks_completed);
        summary.blocks_equalized += measured.equalized ? 1U : 0U;
        summary.fit_data_min = std::min(summary.fit_data_min, measured.fit_data);
        c_data_values.push_back(measured.c_data);
        c_frames_values.push_back(measured.c_data_frames);

        if (block == 0U)
        {
            summary.lag_first = measured.track.lag_first;
        }

        summary.lag_last = measured.track.lag_last;
        print_reencode_block(pass, burst_index, block, measured, blocks_json);
    }

    std::sort(c_data_values.begin(), c_data_values.end());
    summary.c_data_min = c_data_values.empty() ? 0.0 : c_data_values.front();
    summary.c_data_median = c_data_values.empty() ? 0.0 : c_data_values[c_data_values.size() / 2U];
    summary.fit_data_min = c_data_values.empty() ? 0.0 : summary.fit_data_min;
    std::sort(c_frames_values.begin(), c_frames_values.end());
    summary.c_frames_min = c_frames_values.empty() ? 0.0 : c_frames_values.front();
    summary.c_frames_median = c_frames_values.empty() ? 0.0 : c_frames_values[c_frames_values.size() / 2U];
    // The screen: consistent only when every block the octets need was received and
    // equalized and the figure clears the threshold; the reason names the first failing rule.
    if (summary.blocks_received < summary.blocks_expected)
    {
        summary.reason = "short";
    }
    else if (summary.blocks_equalized < summary.blocks_received)
    {
        summary.reason = "unequalized";
    }
    else if (summary.blocks_received == 0U || summary.c_frames_min < static_cast<double>(options.reencode_threshold))
    {
        summary.reason = "below_threshold";
    }
    else
    {
        summary.screen = "consistent";
    }
    summary.clock_walk_ppm = symbols != 0U ? static_cast<double>(summary.lag_last - summary.lag_first) / static_cast<double>(symbols) * 1.0e6 : 0.0;
    print_reencode_summary(options, pass, burst_index, burst, summary, blocks_json);
}

void report_reencode(App& app, int pass)
{
    if (!app.options.reencode)
    {
        return;
    }

    if (app.reencode.bursts.empty())
    {
        std::fprintf(g_out, "reencode pass=%d bursts=0\n", pass);
        return;
    }

    for (std::size_t burst_index = 0U; burst_index < app.reencode.bursts.size(); ++burst_index)
    {
        report_reencode_burst(app.options, pass, burst_index, app.reencode.bursts[burst_index]);
    }
}

void write_reencode_report(const Options& options)
{
    if (!options.reencode || options.reencode_out.empty())
    {
        return;
    }

    std::FILE* out = std::fopen(options.reencode_out.c_str(), "wb");

    if (out == nullptr)
    {
        std::fprintf(stderr, "failed to write the re-encode report %s\n", options.reencode_out.c_str());
        return;
    }

    std::fprintf(
        out,
        "{\"schema\":\"m110-reencode-check/3\",\"framing\":\"the octets are framed as this transmitter frames them (the EOM word, the flush, the block padding); a sender framing them otherwise fails "
        "its tail blocks, and the screen does not know\",\"screen\":\"re-encode screen on the tracked frame-coherent data agreement: consistent with the received signal, or suspect (below_threshold, "
        "short: fewer blocks received than the octets need, unequalized: a block the receiver never equalized), or not_screened (capture_gap, other_burst, unavailable); "
        "CP's verdict overrides it where there is one; a correlation cannot tell a near-miss decode from a weak clean one\",\"capture\":\"%s\",\"octets\":%zu,\"threshold\":%.3f,"
        "\"results\":[%s]}\n",
        campaign_tools::json_escape(options.capture).c_str(), options.reencode_octets.size(), static_cast<double>(options.reencode_threshold), g_reencode_entries.c_str());
    std::fclose(out);
    std::fprintf(g_out, "reencode_out=%s\n", options.reencode_out.c_str());
}

void run_second_pass(App& first)
{
    // Pass 2 reads the conditioned capture pass 1 made (the stage ran once, ahead of
    // everything); its own App runs no stage.
    const std::span<const float> samples{first.capture_audio};
    const auto& options = first.options;
    if (!first.deferred)
    {
        std::fprintf(g_out, "two_pass=skipped reason=no_acquisition\n");
        return;
    }
    const auto pass1 = *first.deferred;
    print_pass(first, 1, pass1);

    // Pass 2 is anchored on pass 1's preamble, or on the sample a test names; with neither it
    // does not run (prepare_second_pass returns unavailable, and the product stands).
    modem::m110a::FirstPassDecode first_pass{pass1.mode, pass1.bytes, pass1.eom_found, pass1.blocks};
    const auto anchor = options.two_pass_anchor_sample ? options.two_pass_anchor_sample : pass1.preamble_sample;
    if (anchor)
    {
        first_pass.first_preamble_sample = modem::common::narrow<std::size_t>(*anchor);
        if (pass1.end_sample > *anchor)
        {
            first_pass.end_sample = modem::common::narrow<std::size_t>(pass1.end_sample);
        }
    }
    modem::m110a::SecondPassOptions second_options{};
    second_options.clock.search = options.two_pass_search;
    second_options.clock.grid_limit_ppm = options.two_pass_grid_ppm;
    second_options.clock_offset_ppm = options.two_pass_clock_offset_ppm;
    modem::m110a::TwoPassWorkspace workspace;
    std::vector<float> resampled(samples.size());
    const auto prepare_started = std::chrono::steady_clock::now();
    const auto prepared = modem::m110a::prepare_second_pass(samples, first_pass, second_options, workspace, resampled);
    const auto prepare_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - prepare_started).count();
    if (!prepared)
    {
        std::fprintf(g_out, "two_pass=failed reason=%s prepare_ms=%lld\n", prepared.error().message, static_cast<long long>(prepare_ms));
        std::fprintf(g_out, "two_pass_choice=product\n");
        first.print_deferred(pass1);
        return;
    }
    const auto& report = prepared.value();
    std::fprintf(g_out,
                 "two_pass_clock est_ppm=%.2f quality=%.3f windows=%zu converged=%d reference_offset=%lld reference_octets=%zu reference_samples=%zu length_from_capture=%d "
                 "search=%s grid_limit_ppm=%u bounds=%d preamble_sample=%llu end_sample=%llu clock_offset_ppm=%.3f prepare_ms=%lld\n",
                 report.clock.ratio.error_ppm(), static_cast<double>(report.clock.quality), report.clock.windows, report.clock.converged ? 1 : 0, static_cast<long long>(report.clock.reference_offset),
                 report.reference_octets, report.reference_samples, report.length_from_capture ? 1 : 0, options.two_pass_search == modem::m110a::ClockSearch::grid ? "grid" : "fine1500",
                 options.two_pass_grid_ppm, first_pass.first_preamble_sample ? 1 : 0, static_cast<unsigned long long>(first_pass.first_preamble_sample.value_or(0U)),
                 static_cast<unsigned long long>(pass1.end_sample), options.two_pass_clock_offset_ppm, static_cast<long long>(prepare_ms));

    // Pass 2: a fresh receiver on the re-sampled capture, the type-1 timing loop (the
    // tracker off), the same engine; its report stays quiet.
    auto second_storage = std::make_unique<App>();
    auto& second = *second_storage;
    second.options = options;
    second.options.config.timing_track_enabled = false;
    second.options.cw_cancel = false;
    second.bypass_stage = true;         // the capture is pass 1's conditioned audio
    second.options.silence_blocks = 0U; // the capture already carries pass 1's silence tail
    second.defer_verdict = true;
    const auto decode_started = std::chrono::steady_clock::now();
    g_out = null_sink();
    const bool ran = configure_turbo(second) && start_receiver(second, resampled);
    if (ran)
    {
        run_capture(second, resampled);
    }
    g_out = stdout;
    const auto decode_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - decode_started).count();
    report_reencode(second, 2);

    auto choice = modem::m110a::TwoPassChoice::product;
    if (!ran || !second.deferred)
    {
        std::fprintf(g_out, "two_pass pass=2 acquired=0 decode_ms=%lld\n", static_cast<long long>(decode_ms));
    }
    else
    {
        print_pass(first, 2, *second.deferred);
        std::fprintf(g_out, "two_pass_decode_ms=%lld\n", static_cast<long long>(decode_ms));
        choice = modem::m110a::choose_two_pass(figure_of(pass1), figure_of(*second.deferred));
    }
    std::fprintf(g_out, "two_pass_choice=%s\n", choice == modem::m110a::TwoPassChoice::product ? "product" : "second_pass");
    first.print_deferred(choice == modem::m110a::TwoPassChoice::product ? pass1 : *second.deferred);
}

// The live mode: the capture edited in memory as asked, then the shipped receive path with this
// tool as the host (live_receiver.hpp). Prints a capture= line and the per-burst report under the
// rx_decode contract; the exit status follows --minimum-exact as the whole-burst mode's does.
int run_live_mode(const Options& options, std::vector<float>& samples, float peak_dbfs, std::size_t clipped_samples)
{
    campaign_tools::LiveReceiverOptions live{};
    live.whole_block_4800 = options.whole_block_4800;
    live.second_receiver = options.second_receiver;
    live.group_error = options.group_error;
    live.group_margin = options.group_margin;
    live.deliver_all = options.deliver_all;
    live.completion_inline = options.completion_inline;
    live.lanes_figure = options.lanes_figure;
    live.completion_deadline_seconds = options.completion_deadline_seconds;
    live.second_pass = options.second_pass;
    live.cw_cancel = !options.no_cw_cancel; // the host's receive profile, unless --no-cw-cancel
    // The host's payload cap unless the command line raised the tool's own above it.
    live.maximum_payload_octets = std::max<std::size_t>(options.config.maximum_payload_octets, 1200000U);
    live.dcd_hold_equivalent_octets = options.config.dcd_hold_equivalent_octets;
    // Only an explicit --single-burst stops the live run at the first burst's close. --two-pass
    // implies it in whole-burst mode (pass 2 works on the first burst's capture), but the live
    // mode's second pass is the decoder's own, so the flag has no live meaning; with it the run
    // stopped at the first burst's close and without it covered the capture, and the same file
    // gave records of a different length by a flag that changed nothing it decoded. Now the run
    // covers the capture and the settle tail to the end unless the stop is asked for.
    live.single_burst = options.single_burst_requested;
    if (options.expect_enabled)
    {
        live.expected.push_back(options.expected);
    }
    const auto original_samples = samples.size();
    if (const auto edited = campaign_tools::apply_edits(samples, options.edits, live.announced); !edited)
    {
        std::fprintf(stderr, "capture edits: %s\n", edited.error().c_str());
        return 2;
    }
    std::FILE* json = nullptr;
    if (!options.json_path.empty())
    {
        json = std::fopen(options.json_path.c_str(), "w");
        if (json == nullptr)
        {
            std::fprintf(stderr, "--json: cannot write %s\n", options.json_path.c_str());
            return 2;
        }
        live.json = json;
    }

    std::fprintf(g_out,
                 "capture=%s samples=%zu edited_samples=%zu edits=%zu peak=%.1f_dBFS clipped_samples=%zu engine=siso receiver=live whole_block_4800=%d second_receiver=%d "
                 "maximum_payload_octets=%zu\n",
                 options.capture, original_samples, samples.size(), options.edits.size(), static_cast<double>(peak_dbfs), clipped_samples, options.whole_block_4800 ? 1 : 0,
                 options.second_receiver ? 1 : 0, live.maximum_payload_octets);
    for (const auto& edit : options.edits)
    {
        std::fprintf(g_out, "edit kind=%s at_frame=%llu frames=%u announced=%d report_frames=%u\n",
                     edit.kind == campaign_tools::EditKind::cut            ? "cut"
                     : edit.kind == campaign_tools::EditKind::insert_zeros ? "insert_zeros"
                                                                           : "insert_repeat",
                     static_cast<unsigned long long>(edit.at_frame), edit.frames, edit.announced ? 1 : 0, edit.report_frames);
    }

    const auto summary = campaign_tools::run_live_receiver(live, samples, g_out);
    if (json != nullptr)
    {
        std::fclose(json);
    }
    std::fprintf(g_out, "summary decoded_bursts=%zu exact_payloads=%zu stage_delay=%zu cw_births=%u cw_refused=%u cw_cancelled=%llu cw_lines=%s", summary.bursts, summary.exact_payloads,
                 summary.stage_delay_samples, summary.cw_births, summary.cw_refused, static_cast<unsigned long long>(summary.cw_cancelled_samples), summary.cw_lines.c_str());
    if (options.expect_enabled)
    {
        std::fprintf(g_out, " required_exact_payloads=%zu", options.minimum_exact);
    }
    const bool audio_quality_passed = clipped_samples <= options.maximum_clipped;
    std::fprintf(g_out, " clipped_samples=%zu maximum_clipped_samples=%zu audio_quality=%s\n", clipped_samples, options.maximum_clipped, audio_quality_passed ? "pass" : "fail");
    return summary.exact_payloads >= options.minimum_exact && audio_quality_passed ? 0 : 1;
}

} // namespace

constexpr int exit_failure = 1;

int main(int argc, char** argv)
{
    m110::install_host_critical_error_handler("m110_app_decode", exit_failure);
    // The receiver, its workspace and the turbo storage: heap, off main's stack.
    const auto app_storage = std::make_unique<App>();
    auto& app = *app_storage;

    if (!parse_options(argc, argv, app.options))
    {
        print_usage();
        return 2;
    }

    auto& options = app.options;
    if (!configure_turbo(app))
    {
        return 1;
    }

    std::vector<float> samples;

    if (!read_supported_wav(options.capture, samples))
    {
        std::fprintf(stderr, "failed to read 48-kHz mono PCM16/PCM24/IEEE-float32 WAV %s\n", options.capture);
        return 1;
    }

    const auto peak = std::abs(std::ranges::max(samples, {}, [](float sample) { return std::abs(sample); }));
    const auto clipped_samples = static_cast<std::size_t>(std::ranges::count_if(samples, [](float sample) { return std::abs(sample) >= 0.999F; }));
    const auto peak_dbfs = peak > 0.0F ? 20.0F * std::log10(peak) : -std::numeric_limits<float>::infinity();

    if (options.receiver_live)
    {
        return run_live_mode(options, samples, peak_dbfs, clipped_samples);
    }

    if (!start_receiver(app, samples))
    {
        return 1;
    }

    std::fprintf(g_out,
                 "capture=%s samples=%zu peak=%.1f_dBFS clipped_samples=%zu engine=%s anchor=%s anchor_minimum=%zu anchor_maximum=%zu seed_channel_estimate=%d "
                 "stream_eom_errors=%zu turbo_eom_errors=%zu loss_of_lock_frames=%zu loss_of_lock_error=%.2f turbo_iterations=%zu unproductive_release_frames=%zu "
                 "release_on_new_preamble=%d cw_cancel=%d timing_track=%d maximum_payload_octets=%zu\n",
                 options.capture, samples.size(), static_cast<double>(peak_dbfs), clipped_samples, options.engine == Engine::siso ? "siso" : "adaptive",
                 options.config.anchor_earliest_path ? "earliest" : "acquired", options.config.anchor_minimum_path_delay_symbols, options.config.anchor_maximum_path_delay_symbols,
                 options.config.seed_channel_estimate ? 1 : 0, options.config.eom_maximum_bit_errors, options.turbo_eom_errors, options.config.loss_of_lock_frames,
                 static_cast<double>(options.config.loss_of_lock_probe_error), options.turbo_iterations, options.config.unproductive_release_frames, options.config.release_on_new_preamble ? 1 : 0,
                 options.cw_cancel ? 1 : 0, options.config.timing_track_enabled ? 1 : 0, options.config.maximum_payload_octets);

    app.defer_verdict = options.two_pass; // the verdict waits for rule C
    run_capture(app, samples);
    report_reencode(app, 1);
    if (!options.conditioned_out.empty())
    {
        if (std::FILE* out = std::fopen(options.conditioned_out.c_str(), "wb"); out != nullptr)
        {
            std::fwrite(app.capture_audio.data(), sizeof(float), app.capture_audio.size(), out);
            std::fclose(out);
            std::fprintf(g_out, "conditioned_out=%s samples=%zu\n", options.conditioned_out.c_str(), app.capture_audio.size());
        }
    }

    if (options.two_pass)
    {
        run_second_pass(app);
    }

    if (options.profile)
    {
        const auto mean = [](const App::StageProfile& profile) noexcept { return profile.strides != 0U ? static_cast<double>(profile.total) / static_cast<double>(profile.strides) : 0.0; };
        std::fprintf(g_out,
                     "profile search_acquire_strides=%zu scan_mean_ticks=%.0f scan_max_ticks=%u decision_mean_ticks=%.0f decision_max_ticks=%u "
                     "callback_mean_ticks=%.0f callback_max_ticks=%u\n",
                     app.scan_profile.strides, mean(app.scan_profile), app.scan_profile.maximum, mean(app.decision_profile), app.decision_profile.maximum, mean(app.callback_profile),
                     app.callback_profile.maximum);
    }

    const auto& counters = app.stream.counters();
    std::fprintf(g_out,
                 "stream_summary blocks=%zu tap_symbols=%zu bursts_completed=%u training_failures=%u candidates_rejected=%u unsupported_designators=%u loss_of_lock=%u "
                 "missing_eom=%u data_overflows=%u maximum_duration=%u discontinuities=%u frontend_clipped=%u final_state=%u max_bad_frames=%zu "
                 "new_preamble_releases=%u",
                 app.blocks_processed, app.tap_symbols, counters.bursts_completed, counters.training_failures, counters.candidates_rejected, counters.unsupported_designators, counters.loss_of_lock,
                 counters.missing_eom, counters.data_overflows, counters.maximum_duration_exceeded, counters.stream_discontinuities, app.stream.frontend_clipped_samples(),
                 static_cast<unsigned>(app.stream.state()), counters.maximum_consecutive_bad_frames, counters.new_preamble_releases);
    std::fprintf(g_out, " stage_delay=%zu %s", app.stage.delay_samples(), campaign_tools::group_quality_line(counters).c_str());
#if M110_CW_TONE_CANCELLER
    if (app.stage.settings().cw_cancel)
    {
        // cw_lines: the frequency of every line born, in Hz, so a birth on a CW-free render
        // can be read (for diagnosing a spurious cancellation track).
        const auto& canceller = app.stage.canceller();
        std::fprintf(g_out, " cw_births=%u cw_refused=%u cw_tracks=%zu cw_cancelled=%llu cw_first_birth=%llu cw_lines=%s", canceller.births(), canceller.refusals(), canceller.tracks().size(),
                     static_cast<unsigned long long>(canceller.cancelled_samples()), static_cast<unsigned long long>(canceller.first_birth_sample()), campaign_tools::cw_born_lines(canceller).c_str());
    }
#endif
#if M110_BODY_RECEIVER_CIR_ENGINE
    std::fprintf(g_out, " turbo_probes=%zu turbo_probe_seconds=%.2f turbo_finish_seconds=%.2f", app.turbo.total_probes, app.turbo.total_probe_seconds, app.turbo.total_finish_seconds);
#endif
    std::fprintf(g_out, "\n");

    write_reencode_report(options);
    std::fprintf(g_out, "summary decoded_bursts=%zu exact_payloads=%zu", app.decoded_bursts, app.exact_payloads);

    if (options.expect_enabled)
    {
        std::fprintf(g_out, " required_exact_payloads=%zu", options.minimum_exact);
    }

    const bool audio_quality_passed = clipped_samples <= options.maximum_clipped;
    std::fprintf(g_out, " clipped_samples=%zu maximum_clipped_samples=%zu audio_quality=%s\n", clipped_samples, options.maximum_clipped, audio_quality_passed ? "pass" : "fail");
    return app.exact_payloads >= options.minimum_exact && audio_quality_passed ? 0 : 1;
}
