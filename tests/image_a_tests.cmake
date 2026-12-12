# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

option(WFG_ENABLE_IMAGE_A_TESTS "Run historical Image A CUT rows using the exact external card" OFF)
set(WFG_FSRAND_WAV "" CACHE FILEPATH "Retained Image A FSRAND.WAV; required only for WFG_ENABLE_IMAGE_A_TESTS")

add_test(NAME wfg-image-a-fixture-contract
    COMMAND "${Python3_EXECUTABLE}" -B -m unittest tests.test_image_a_fixture -v
    WORKING_DIRECTORY "${WFG_ROOT}")

if(WFG_ENABLE_IMAGE_A_TESTS)
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${WFG_ROOT}/tests/image_a_fixture.py"
                    --fixture "${WFG_FSRAND_WAV}"
        RESULT_VARIABLE image_a_result OUTPUT_VARIABLE image_a_output ERROR_VARIABLE image_a_error)
    if(NOT image_a_result EQUAL 0)
        message(FATAL_ERROR "${image_a_error}${image_a_output}")
    endif()
    add_test(NAME wfg-image-a-cut-host
        COMMAND "${Python3_EXECUTABLE}" -B -m unittest tests.image_a_cut -v
        WORKING_DIRECTORY "${WFG_ROOT}")
    set_tests_properties(wfg-image-a-cut-host PROPERTIES LABELS "historical;image-a"
        ENVIRONMENT "WFG_FSRAND_WAV=${WFG_FSRAND_WAV};WFG_CUT_PREDICTOR=$<TARGET_FILE:wfg_cut_schedule_tests>")
endif()

function(wfg_add_image_a_player target variant)
    if(WFG_ENABLE_IMAGE_A_TESTS)
        add_test(NAME wfg-image-a-player-${variant}
            COMMAND "${Python3_EXECUTABLE}" -B "${WFG_ROOT}/tests/image_a_fixture.py"
                    --fixture "${WFG_FSRAND_WAV}" --run "$<TARGET_FILE:${target}>" "[.image-a]")
        set_tests_properties(wfg-image-a-player-${variant} PROPERTIES LABELS "historical;image-a")
    endif()
endfunction()
