// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#include "common/host_critical_error.hpp"
#include "host/render/stream_wav.hpp"
#include "modem/m141/modulation/ale_tx_render.hpp"
#include "modem/m141/rx/receive_stream.hpp"
#include "modem/m141/words/ale_frame.hpp"
#include "modem/m141/words/ale_word.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string_view>

namespace
{
// This is an offline example, with a fixed eight-word transmission. Static
// buffers keep the caller-owned render and receiver storage off the stack.
constexpr int exit_failure = 1;
constexpr std::size_t repetitions = 8U;
constexpr std::size_t sample_capacity = repetitions * modem::m141::ale_symbols_per_word * modem::m141::ale_samples_per_symbol;
constexpr std::uint64_t maximum_input_frames = 60U * signal_lab::sample_rate_hz;
std::array<float, sample_capacity> samples{};
std::array<std::uint8_t, repetitions * modem::m141::ale_symbols_per_word> symbols{};
modem::m141::Ale2GReceiveStream receiver;

class WordSink final : public modem::m141::Ale2GWordSink
{
public:
    explicit WordSink(std::string_view address) noexcept : mExpected{modem::m141::ale_pack_word(modem::m141::Ale2GWordType::twas, address[0], address[1], address[2])} {}

    void on_word(const modem::m141::Ale2GReceivedWord& word) noexcept override
    {
        ++accepted;
        if (word.word == mExpected)
        {
            ++matched;
        }
    }
    std::size_t accepted{};
    std::size_t matched{};

private:
    std::uint32_t mExpected{};
};

[[nodiscard]] m110::Status generate(const std::string& path, std::string_view address)
{
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error || exists)
    {
        return {m110::StatusCode::io_error, "output already exists or cannot be inspected"};
    }
    modem::m141::Ale2GFrame frame;
    const auto built = modem::m141::ale_build_sounding(frame, modem::m141::Ale2GWordType::twas, address, 1U);
    if (!built.is_ok())
    {
        return {m110::StatusCode::invalid_argument, built.message};
    }
    const auto rendered = modem::m141::render_ale_playback_into(frame, repetitions, {samples, symbols});
    if (!rendered.has_value())
    {
        return {m110::StatusCode::invalid_configuration, rendered.error().message};
    }
    waveform_generator::render::WavSpool output;
    if (const auto opened = output.open(); !opened.is_ok())
    {
        return opened;
    }
    const std::span<const float> waveform{samples.data(), rendered.value()};
    for (std::size_t offset = 0U; offset < waveform.size();)
    {
        const auto count = std::min(signal_lab::engine_block_frames, waveform.size() - offset);
        if (const auto written = output.append(waveform.subspan(offset, count)); !written.is_ok())
        {
            return written;
        }
        offset += count;
    }
    if (const auto published = output.publish(path); !published.is_ok())
    {
        return published;
    }
    std::printf("Generated %zu frames at 48000 Hz, mono PCM24\n", rendered.value());
    return m110::Status::success();
}

[[nodiscard]] m110::Status check(const std::string& path, std::string_view address)
{
    waveform_generator::render::WavSource input;
    if (const auto opened = input.open(path); !opened.is_ok())
    {
        return opened;
    }
    if (input.frames() == 0U || input.frames() > maximum_input_frames)
    {
        return {m110::StatusCode::invalid_argument, "input must contain between one frame and 60 seconds"};
    }
    WordSink sink{address};
    if (const auto opened = receiver.open({}, &sink); !opened.is_ok())
    {
        return {m110::StatusCode::invalid_configuration, opened.message};
    }
    std::array<float, signal_lab::engine_block_frames> block{};
    for (std::uint64_t offset = 0U; offset < input.frames();)
    {
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(block.size(), input.frames() - offset));
        const auto part = std::span{block}.first(count);
        if (const auto read = input.read(offset, part); !read.is_ok())
        {
            return read;
        }
        receiver.process_audio(part);
        offset += count;
    }
    // Acquisition can consume initial words. Require recovery, not an exact count.
    if (sink.matched == 0U || sink.accepted != sink.matched || receiver.statistics().samples_consumed != input.frames())
    {
        return {m110::StatusCode::invalid_argument, "expected sounding not recovered or another word was accepted"};
    }
    std::printf("Recovered %zu matching TWAS words from %llu frames\n", sink.matched, static_cast<unsigned long long>(input.frames()));
    return m110::Status::success();
}
} // namespace

int main(int argc, char** argv)
{
    m110::install_host_critical_error_handler("wfg_ale_file", exit_failure);
    if (argc != 4)
    {
        std::fprintf(stderr, "Usage: wfg_ale_file generate|check FILE.wav ABC\n");
        return 2;
    }
    const std::string_view command{argv[1]};
    const std::string_view address{argv[3]};
    if ((command != "generate" && command != "check") || address.size() != 3U ||
        !std::ranges::all_of(address, [](char value) { return (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9'); }))
    {
        std::fprintf(stderr, "Use generate or check and exactly three uppercase letters or digits\n");
        return 2;
    }
    const auto result = command == "generate" ? generate(argv[2], address) : check(argv[2], address);
    if (!result.is_ok())
    {
        std::fprintf(stderr, "wfg_ale_file: %s\n", result.message);
        return exit_failure;
    }
    return 0;
}
