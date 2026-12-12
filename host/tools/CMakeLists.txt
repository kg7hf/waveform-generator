# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

find_package(ModemCore 0.3 CONFIG REQUIRED COMPONENTS M110A)
find_package(Threads REQUIRED)

# The full application decoder includes both whole-burst and live receive paths.
# Check the installed package's definitions; do not silently omit an engine.
include(CMakePushCheckState)
include(CheckCXXSourceCompiles)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES Modem::M110A)
unset(WFG_M110_TOOLS_CORE_READY CACHE)
check_cxx_source_compiles("
#include <modem/m110a/body_receive_stream.hpp>
#if !M110_BODY_RECEIVER_CIR_ENGINE || !M110_CW_TONE_CANCELLER
#error M110 tools require the CIR engine and CW canceller
#endif
int main() { return 0; }
" WFG_M110_TOOLS_CORE_READY)
cmake_pop_check_state()
if(NOT WFG_M110_TOOLS_CORE_READY)
    message(FATAL_ERROR "WFG_BUILD_M110_TOOLS requires installed ModemCore with M110_BODY_RECEIVER_CIR_ENGINE=ON and M110_CW_TONE_CANCELLER=ON")
endif()

add_executable(m110_tx_to_pcm m110_tx_to_pcm.cpp tx_message.cpp)
add_executable(m110_app_decode m110_app_decode.cpp sha256.cpp live_receiver.cpp
    capture_edits.cpp burst_reference.cpp channel_fit.cpp process_cpu_time.cpp)
target_link_libraries(m110_app_decode PRIVATE Threads::Threads)
include("${WFG_ROOT}/cmake/wfg_noglob.cmake")
foreach(tool IN ITEMS m110_tx_to_pcm m110_app_decode)
    target_sources(${tool} PRIVATE "${WFG_ROOT}/common/host_critical_error.cpp" "${WFG_ROOT}/common/status.cpp")
    target_include_directories(${tool} PRIVATE "${WFG_ROOT}")
    target_compile_features(${tool} PRIVATE cxx_std_23)
    target_link_libraries(${tool} PRIVATE Modem::M110A)
    wfg_take_arguments_as_written(${tool})
endforeach()
