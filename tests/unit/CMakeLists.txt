# Host unit tests for shared air/GS code (run in WSL or on Linux):
#   tests/unit/run_host_tests.sh
cmake_minimum_required(VERSION 3.16)
project(gs_unit_tests CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(REPO_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(CC ${REPO_ROOT}/components/common)
set(GS_SHARED ${REPO_ROOT}/components_gs/shared)
set(GS_OPENIPC ${REPO_ROOT}/components_gs/openipc)

add_executable(gs_unit_tests
    test_main.cpp
    test_msp.cpp
    ${CC}/msp_stream_parser.cpp
    ${CC}/msp_displayport.cpp
)

# The OpenIPC and playback suites and the sources they test (a missing file is an error).
include(${CMAKE_CURRENT_LIST_DIR}/suites.cmake)

target_include_directories(gs_unit_tests PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${CC} ${GS_SHARED} ${GS_OPENIPC}/cpp)
# A sanitizer report aborts the run (non-zero exit) instead of only printing.
target_compile_options(gs_unit_tests PRIVATE -Wall -Wextra -g -fsanitize=address,undefined -fno-sanitize-recover=all)
target_link_options(gs_unit_tests PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all)
if(ANDROID)
    # The NDK ships ASan only as a separate runtime that must be pushed with the test;
    # run the Android build without sanitizers.
    target_compile_options(gs_unit_tests PRIVATE -fno-sanitize=all)
    target_link_options(gs_unit_tests PRIVATE -fno-sanitize=all)
endif()

# Switching the GS mode on fake USB radios (its own program: it links the whole transport stack).
include(${CMAKE_CURRENT_LIST_DIR}/mode_switch.cmake)
