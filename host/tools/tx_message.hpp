// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#pragma once

#include "modem/m110a/body_waveform.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace modem_app
{

using ::modem::common::BodyInterleave;
using ::modem::common::DataRate;
using ::modem::common::Status;
using ::modem::m110a::BodyMode;

[[nodiscard]] bool parse_data_rate(std::string_view text, DataRate& data_rate) noexcept;
[[nodiscard]] bool parse_interleave(std::string_view text, BodyInterleave& interleave) noexcept;
[[nodiscard]] std::string join_arguments(int argc, char** argv, int first_argument);
[[nodiscard]] Status read_binary_file(std::string_view path, std::vector<std::uint8_t>& payload);
[[nodiscard]] std::vector<std::uint8_t> message_bits_lsb_first(std::span<const std::uint8_t> message);
[[nodiscard]] std::vector<std::uint8_t> message_bits_lsb_first(std::string_view message);
[[nodiscard]] Status generate_message_audio(BodyMode mode, std::span<const std::uint8_t> message, std::vector<float>& audio, std::size_t& body_blocks);
[[nodiscard]] Status generate_message_audio(BodyMode mode, std::string_view message, std::vector<float>& audio, std::size_t& body_blocks);

} // namespace modem_app
