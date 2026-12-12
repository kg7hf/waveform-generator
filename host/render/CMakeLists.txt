# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

add_executable(signal_lab_render signal_lab_render.cpp live_replay.cpp "${WFG_ROOT}/common/live_protocol.cpp"
    "${WFG_ROOT}/common/host_critical_error.cpp")
target_include_directories(signal_lab_render PRIVATE "${WFG_ROOT}")
target_link_libraries(signal_lab_render PRIVATE wfg_signal_lab wfg_pcm24_artifact)
target_compile_features(signal_lab_render PRIVATE cxx_std_23)
if(MSVC)
    target_compile_options(signal_lab_render PRIVATE /W4 /WX /permissive-)
else()
    target_compile_options(signal_lab_render PRIVATE -Wall -Wextra -Wpedantic -Werror ${WFG_SIGNAL_LAB_COMPILE_OPTIONS})
endif()
set_target_properties(signal_lab_render PROPERTIES ENABLE_EXPORTS OFF)
# File names reach main() as written, wildcards included (cmake/wfg_noglob.cmake).
include("${WFG_ROOT}/cmake/wfg_noglob.cmake")
wfg_take_arguments_as_written(signal_lab_render)

option(WFG_BUILD_MODEM_CORE_ALE "Build the offline ALE example using installed ModemCore" OFF)
if(WFG_BUILD_MODEM_CORE_ALE)
    add_subdirectory("${WFG_ROOT}/examples/modem-core-ale" "${CMAKE_CURRENT_BINARY_DIR}/modem-core-ale")
endif()

option(WFG_BUILD_M110_TOOLS "Build offline M110 tools using installed ModemCore" OFF)
if(WFG_BUILD_M110_TOOLS)
    add_subdirectory("${WFG_ROOT}/host/tools" "${CMAKE_CURRENT_BINARY_DIR}/m110-tools")
endif()
