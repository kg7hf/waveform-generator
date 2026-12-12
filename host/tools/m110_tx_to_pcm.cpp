// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#include "common/host_critical_error.hpp"

#include "tx_message.hpp"

#include "modem/common/bits.hpp"
#include "modem/common/convert.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace modem_app
{

using ::modem::common::bits;
using ::modem::common::narrow;
using ::modem::common::round_to;
using ::modem::common::Status;
using ::modem::common::StatusCode;
using ::modem::common::widen;
using ::modem::m110a::body_audio_sample_rate_hz;

// Quantize to the little-endian sample payload written to disk. 16-bit keeps the original
// float arithmetic so an existing capture reproduces bit for bit; 24-bit scales in double,
// because a float carries ~24 mantissa bits and its product would jitter the last LSB at 2^23.
static std::vector<std::uint8_t> quantize_pcm(std::span<const float> audio, std::uint16_t bits_per_sample)
{
    const std::size_t width = bits_per_sample / 8U;
    std::vector<std::uint8_t> pcm(audio.size() * width);

    for (std::size_t index = 0U; index < audio.size(); ++index)
    {
        std::int32_t value = 0;

        if (bits_per_sample == 16U)
        {
            const auto scaled = std::clamp(audio[index] * 32767.0F, -32768.0F, 32767.0F);
            value = round_to<std::int32_t>(scaled);
        }
        else
        {
            const double scaled = std::clamp(widen<double>(audio[index]) * 8388607.0, -8388608.0, 8388607.0);
            value = round_to<std::int32_t>(scaled);
        }

        // Little-endian two's-complement bytes of the sample.
        for (unsigned byte = 0U; byte < width; ++byte)
        {
            pcm[index * width + byte] = bits<8, std::uint8_t>(value, 8U * byte);
        }
    }

    return pcm;
}

static bool write_all(std::FILE* file, const void* data, std::size_t bytes) noexcept
{
    return std::fwrite(data, 1U, bytes, file) == bytes;
}

template <typename Value> static bool write_value(std::FILE* file, const Value& value) noexcept
{
    return write_all(file, &value, sizeof(value));
}

static Status write_raw_pcm(const char* path, std::span<const std::uint8_t> pcm) noexcept
{
    auto* file = std::fopen(path, "wb");

    if (file == nullptr)
    {
        return {StatusCode::io_error, "failed to open PCM output"};
    }

    const auto wrote_all = write_all(file, pcm.data(), pcm.size());
    const auto close_result = std::fclose(file);

    if (!wrote_all || close_result != 0)
    {
        return {StatusCode::io_error, "failed to write complete PCM output"};
    }

    return Status::success();
}

// The 44-byte canonical header (RIFF / fmt 16 / data): format tag 1 (integer PCM), mono, with
// the block alignment and byte rate following the depth. 24-bit stays under format tag 1 rather
// than WAVE_FORMAT_EXTENSIBLE - that is what this repository's readers (tools/modem/app_decode.cpp,
// tools/modem/rx_decode.cpp) and the common audio tools accept.
static Status write_pcm_wav(const char* path, std::span<const std::uint8_t> pcm, std::uint16_t bits_per_sample) noexcept
{
    constexpr std::uint16_t pcm_format = 1U;
    constexpr std::uint16_t channel_count = 1U;
    const auto block_alignment = narrow<std::uint16_t>(channel_count * bits_per_sample / 8U);
    const std::uint32_t byte_rate = body_audio_sample_rate_hz * block_alignment;

    if (pcm.size() > std::numeric_limits<std::uint32_t>::max() - 36U)
    {
        return {StatusCode::invalid_argument, "WAV output exceeds the RIFF size limit"};
    }

    const auto data_size = narrow<std::uint32_t>(pcm.size());
    const auto riff_size = 36U + data_size;
    const std::uint32_t format_size = 16U;
    auto* file = std::fopen(path, "wb");

    if (file == nullptr)
    {
        return {StatusCode::io_error, "failed to open WAV output"};
    }

    const auto wrote_all = write_all(file, "RIFF", 4U) && write_value(file, riff_size) && write_all(file, "WAVEfmt ", 8U) && write_value(file, format_size) && write_value(file, pcm_format) &&
                           write_value(file, channel_count) && write_value(file, body_audio_sample_rate_hz) && write_value(file, byte_rate) && write_value(file, block_alignment) &&
                           write_value(file, bits_per_sample) && write_all(file, "data", 4U) && write_value(file, data_size) && write_all(file, pcm.data(), pcm.size());
    const auto close_result = std::fclose(file);

    if (!wrote_all || close_result != 0)
    {
        return {StatusCode::io_error, "failed to write complete WAV output"};
    }

    return Status::success();
}

static bool has_wav_extension(std::string_view path) noexcept
{
    return path.ends_with(".wav") || path.ends_with(".WAV");
}

} // namespace modem_app

constexpr int exit_failure = 1;

int main(int argc, char** argv)
{
    m110::install_host_critical_error_handler("m110_tx_to_pcm", exit_failure);
    // Options lead, because every argument after the output path is joined into the message.
    // M110-SRS-001 §35 / M110-TX-002 make the audio transmit interface 24-bit at 48 kS/s, so a
    // .wav defaults to 24. The headerless .pcm path cannot announce its depth and its consumer
    // (the retired brain_core harness, RXAUDIOINJECT) documented signed 16-bit, so raw stays 16
    // unless --bits asks otherwise.
    int first = 1;
    std::uint16_t wav_bits = 24U;
    std::uint16_t raw_bits = 16U;

    while (first + 1 < argc && std::string_view{argv[first]} == "--bits")
    {
        const std::string_view value{argv[first + 1]};

        if (value != "16" && value != "24")
        {
            std::fprintf(stderr, "invalid --bits: %s (16|24)\n", argv[first + 1]);
            return 2;
        }

        wav_bits = value == "16" ? 16U : 24U;
        raw_bits = wav_bits;
        first += 2;
    }

    if (argc - first < 4)
    {
        std::fprintf(stderr, "usage: m110_tx_to_pcm [--bits 16|24] <75|150|300|600|1200|2400|4800> <short|long|zero> <output.pcm|output.wav> <message>\n"
                             "       m110_tx_to_pcm [--bits 16|24] <rate> <interleave> <output.pcm|output.wav> --file <binary-payload>\n"
                             "       (.wav defaults to 24-bit; headerless .pcm defaults to 16-bit)\n");
        return 2;
    }

    modem::common::DataRate data_rate{};
    modem::common::BodyInterleave interleave{};

    if (!modem_app::parse_data_rate(argv[first], data_rate) || !modem_app::parse_interleave(argv[first + 1], interleave))
    {
        std::fprintf(stderr, "invalid data rate or interleave\n");
        return 2;
    }

    std::vector<float> audio;
    std::size_t blocks{};
    std::vector<std::uint8_t> binary_payload;
    modem::common::Status generate_status;

    if (std::string_view{argv[first + 3]} == "--file")
    {
        const auto read_status =
            argc - first == 5 ? modem_app::read_binary_file(argv[first + 4], binary_payload) : modem::common::Status{modem::common::StatusCode::invalid_argument, "binary payload path is missing"};

        if (!read_status.is_ok())
        {
            std::fprintf(stderr, "failed to read binary payload from %s: %s\n", argc - first >= 5 ? argv[first + 4] : "<missing path>", read_status.message);
            return 2;
        }

        generate_status = modem_app::generate_message_audio({data_rate, interleave}, binary_payload, audio, blocks);
    }
    else
    {
        generate_status = modem_app::generate_message_audio({data_rate, interleave}, modem_app::join_arguments(argc, argv, first + 3), audio, blocks);
    }

    if (!generate_status.is_ok())
    {
        std::fprintf(stderr, "failed to generate transmission: %s\n", generate_status.message);
        return 1;
    }

    const auto wav_output = modem_app::has_wav_extension(argv[first + 2]);
    std::vector<float> padded_audio;

    if (wav_output)
    {
        padded_audio.resize(audio.size() + modem::m110a::body_audio_sample_rate_hz);
        std::copy(audio.begin(), audio.end(), padded_audio.begin());
    }

    const auto bits_per_sample = wav_output ? wav_bits : raw_bits;
    const auto pcm = modem_app::quantize_pcm(wav_output ? std::span<const float>{padded_audio} : std::span<const float>{audio}, bits_per_sample);
    const auto write_status = wav_output ? modem_app::write_pcm_wav(argv[first + 2], pcm, bits_per_sample) : modem_app::write_raw_pcm(argv[first + 2], pcm);

    if (!write_status.is_ok())
    {
        std::fprintf(stderr, "%s\n", write_status.message);
        return 1;
    }

    std::fprintf(stderr, "wrote %zu waveform samples at %u Hz, %u-bit (%zu body blocks) to %s%s\n", audio.size(), static_cast<unsigned>(modem::m110a::body_audio_sample_rate_hz), bits_per_sample,
                 blocks, argv[first + 2], wav_output ? " with one second of trailing silence" : "");
    return 0;
}
