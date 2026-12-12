// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

// =============================================================================
// process_cpu_time - the process's CPU time, user and kernel, in milliseconds, for
// the live tool's cost fields ( phase 3: pass 2's cost is measured and
// reported, never gated). Its own translation unit, so the platform header's macros never
// reach the modem headers.
// =============================================================================
#pragma once

namespace campaign_tools
{

[[nodiscard]] double process_cpu_ms() noexcept;

} // namespace campaign_tools
