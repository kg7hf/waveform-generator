// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

// Choose the delivered whole-burst copy and bound its length.
// The SISO route retains both the turbo decode and the stream's adaptive decode.
// An exact adaptive EOM wins only when the turbo copy has no exact EOM. Where
// both agree, or neither is exact, the turbo copy remains the selected copy.
// The receiver supplies no comparable decoder-agreement score for arbitration.
// delivered_octets caps either copy at the operator's maximum payload length.
// These pure functions do not modify either payload or perform any decoding.
#pragma once

#include <algorithm>
#include <cstddef>

namespace campaign_tools
{

enum class WholeBurstCopy
{
    turbo,  // the whole-burst turbo decoder's copy
    stream, // the streaming receiver's own copy
};

// An exact EOM wins over none; otherwise the turbo copy.
[[nodiscard]] constexpr WholeBurstCopy choose_whole_burst_copy(bool turbo_exact_eom, bool stream_exact_eom) noexcept
{
    return stream_exact_eom && !turbo_exact_eom ? WholeBurstCopy::stream : WholeBurstCopy::turbo;
}

// The octets the route prints: the copy's own length, never past the payload cap.
[[nodiscard]] constexpr std::size_t delivered_octets(std::size_t copy_octets, std::size_t maximum_payload_octets) noexcept
{
    return std::min(copy_octets, maximum_payload_octets);
}

} // namespace campaign_tools
