#!/bin/sh
# Builds and runs the host unit tests (Linux / WSL). Optional argument: test name filter.
#   wsl -d Ubuntu -- sh tests/unit/run_host_tests.sh [filter]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=${GS_UNIT_TEST_BUILD_DIR:-/tmp/gs_unit_tests_build}
cmake -S "$HERE" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Debug > /dev/null
cmake --build "$BUILD"
"$BUILD/gs_unit_tests" "$@"
