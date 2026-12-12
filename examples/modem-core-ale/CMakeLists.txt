# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

find_package(ModemCore 0.3 CONFIG REQUIRED COMPONENTS M141)
add_executable(wfg_ale_file ale_file.cpp "${WFG_ROOT}/common/host_critical_error.cpp")
target_include_directories(wfg_ale_file PRIVATE "${WFG_ROOT}")
target_link_libraries(wfg_ale_file PRIVATE Modem::M141 wfg_signal_lab wfg_pcm24_artifact)
include("${WFG_ROOT}/cmake/wfg_noglob.cmake")
wfg_take_arguments_as_written(wfg_ale_file)
if(BUILD_TESTING)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    add_test(NAME wfg-ale-offline
        COMMAND "${Python3_EXECUTABLE}" "${WFG_ROOT}/tests/test_ale_offline.py"
            --ale "$<TARGET_FILE:wfg_ale_file>" --renderer "$<TARGET_FILE:signal_lab_render>")
endif()
