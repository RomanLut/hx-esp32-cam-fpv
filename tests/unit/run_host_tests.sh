#!/bin/sh
# Builds and runs the host unit tests (Linux / WSL). Optional argument: test name filter.
#   wsl -d Ubuntu -- sh tests/unit/run_host_tests.sh [filter]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=${GS_UNIT_TEST_BUILD_DIR:-/tmp/gs_unit_tests_build}
cmake -S "$HERE" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Debug > /dev/null
cmake --build "$BUILD"

# Exit code 2 of a test program: no test of it matches the filter.
unit=0
"$BUILD/gs_unit_tests" "$@" || unit=$?

# The transports log every step: the full output goes to a file, the results to the screen.
modes=2
if [ -x "$BUILD/gs_mode_switch_tests" ]
then
    modes=0
    LOG="$BUILD/gs_mode_switch_tests.log"
    "$BUILD/gs_mode_switch_tests" "$@" > "$LOG" 2>&1 || modes=$?
    grep -vE '^\((D|I|W|E)\) ' "$LOG" || true
    echo "Log: $LOG"
else
    echo "gs_mode_switch_tests was not built (needs pkg-config, libsodium-dev, libusb-1.0-0-dev and the submodules external/PixelPilot and OpenCV/OpenCV): mode switching is NOT tested"
fi

if [ $unit -eq 2 ] && [ $modes -eq 2 ]
then
    echo "No test matches the filter"
    exit 1
fi
[ $unit -eq 0 ] || [ $unit -eq 2 ] || exit 1
[ $modes -eq 0 ] || [ $modes -eq 2 ] || exit 1
