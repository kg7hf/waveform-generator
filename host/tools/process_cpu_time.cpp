// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#include "process_cpu_time.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#else
#include <ctime>
#endif

namespace campaign_tools
{

#if defined(_WIN32)
namespace
{

// A FILETIME counts 100 ns ticks.
constexpr double ticks_per_millisecond = 10000.0;

[[nodiscard]] std::uint64_t ticks(const FILETIME& time) noexcept
{
    return (std::uint64_t{time.dwHighDateTime} << 32U) | std::uint64_t{time.dwLowDateTime};
}

} // namespace
#endif

double process_cpu_ms() noexcept
{
#if defined(_WIN32)
    // The UCRT's clock() counts wall time since the process began, not CPU time.
    FILETIME creation{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exited, &kernel, &user) == 0)
    {
        return 0.0;
    }
    return static_cast<double>(ticks(kernel) + ticks(user)) / ticks_per_millisecond;
#else
    constexpr double milliseconds_per_second = 1000.0;
    return milliseconds_per_second * static_cast<double>(std::clock()) / static_cast<double>(CLOCKS_PER_SEC);
#endif
}

} // namespace campaign_tools
