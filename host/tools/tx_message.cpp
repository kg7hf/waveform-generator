// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#include "tx_message.hpp"

#include "modem/common/bits.hpp"
#include "modem/common/convert.hpp"
#include "modem/m110a/transmitter.hpp"

#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <span>
#include <utility>

namespace modem_app
{

using ::modem::common::bit_at;
using ::modem::common::BodyInterleave;
using ::modem::common::DataRate;
using ::modem::common::narrow;
using ::modem::common::Status;
using ::modem::common::StatusCode;
using ::modem::m110a::body_transmission_plan;
using ::modem::m110a::BodyMode;
using ::modem::m110a::generate_body_transmission_audio;

bool parse_data_rate(std::string_view text, DataRate& data_rate) noexcept
{
    int value{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);

    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
    {
        return false;
    }

    switch (value)
    {
    case 75:
        data_rate = DataRate::bps75;
        return true;

    case 150:
        data_rate = DataRate::bps150;
        return true;

    case 300:
        data_rate = DataRate::bps300;
        return true;

    case 600:
        data_rate = DataRate::bps600;
        return true;

    case 1200:
        data_rate = DataRate::bps1200;
        return true;

    case 2400:
        data_rate = DataRate::bps2400;
        return true;

    case 4800:
        data_rate = DataRate::bps4800;
        return true;

    default:
        return false;
    }
}

bool parse_interleave(std::string_view text, BodyInterleave& interleave) noexcept
{
    if (text == "short")
    {
        interleave = BodyInterleave::short_block;
        return true;
    }

    if (text == "long")
    {
        interleave = BodyInterleave::long_block;
        return true;
    }

    if (text == "zero")
    {
        interleave = BodyInterleave::zero;
        return true;
    }

    return false;
}

std::string join_arguments(int argc, char** argv, int first_argument)
{
    std::string joined;

    for (int index = first_argument; index < argc; ++index)
    {
        if (!joined.empty())
        {
            joined += ' ';
        }

        joined += argv[index];
    }

    return joined;
}

Status read_binary_file(std::string_view path, std::vector<std::uint8_t>& payload)
{
    const std::string file_path{path};
    std::ifstream input(file_path, std::ios::binary | std::ios::ate);

    if (!input)
    {
        return {StatusCode::io_error, "failed to open binary payload"};
    }

    const std::streamoff end = input.tellg();

    if (end <= 0 || std::cmp_greater(end, std::numeric_limits<std::streamsize>::max()))
    {
        return {StatusCode::invalid_argument, "binary payload must be non-empty and addressable"};
    }

    payload.resize(narrow<std::size_t>(end));
    input.seekg(0, std::ios::beg);

    if (!input.read(reinterpret_cast<char*>(payload.data()), narrow<std::streamsize>(payload.size())))
    {
        payload.clear();
        return {StatusCode::io_error, "failed to read complete binary payload"};
    }

    return Status::success();
}

std::vector<std::uint8_t> message_bits_lsb_first(std::span<const std::uint8_t> message)
{
    std::vector<std::uint8_t> bits;
    bits.reserve(message.size() * 8U);

    for (const auto byte : message)
    {
        for (std::uint8_t bit = 0U; bit < 8U; ++bit)
        {
            bits.push_back(bit_at(byte, bit));
        }
    }

    return bits;
}

std::vector<std::uint8_t> message_bits_lsb_first(std::string_view message)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve(message.size());

    for (const auto character : message)
    {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }

    return message_bits_lsb_first(bytes);
}

Status generate_message_audio(BodyMode mode, std::span<const std::uint8_t> message, std::vector<float>& audio, std::size_t& body_blocks)
{
    const auto plan_result = body_transmission_plan(mode, message.size());

    if (!plan_result)
    {
        return plan_result.error();
    }

    const auto plan = plan_result.value();
    std::vector<std::uint8_t> framed(plan.framed_bits);
    std::vector<std::uint8_t> transmitted(plan.transmitted_symbols);
    std::vector<std::uint8_t> coded(plan.block.coded_bits);
    std::vector<std::uint8_t> matrix(plan.block.coded_bits);
    std::vector<std::uint8_t> interleaved(plan.block.coded_bits);
    audio.resize(plan.audio_samples);
    body_blocks = plan.body_blocks;
    return generate_body_transmission_audio(plan, message, {framed, transmitted, coded, matrix, interleaved}, audio);
}

Status generate_message_audio(BodyMode mode, std::string_view message, std::vector<float>& audio, std::size_t& body_blocks)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve(message.size());

    for (const auto character : message)
    {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }

    return generate_message_audio(mode, bytes, audio, body_blocks);
}

} // namespace modem_app
