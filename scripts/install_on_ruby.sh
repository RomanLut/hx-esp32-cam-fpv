#!/usr/bin/env bash
set -euo pipefail

# Function to determine the number of make jobs based on free memory
get_make_jobs() {
    local threshold="$1"
    local low_jobs="$2"
    local high_jobs="$3"
    
    FREE_MEMORY=$(free -m | awk '/^Mem:/{print $4}')
    if [ "$FREE_MEMORY" -lt "$threshold" ]; then
        echo "$low_jobs"
    else
        echo "$high_jobs"
    fi
}

version_ge() {
    [ "$1" = "$2" ] && return 0
    [ "$(printf "%s\n%s\n" "$1" "$2" | sort -V | tail -n 1)" = "$1" ]
}

ensure_legacy_ruby_apt_sources() {
    if ! grep -q "raspbian.raspberrypi.org/raspbian/ buster" /etc/apt/sources.list 2>/dev/null; then
        return
    fi

    echo "Detected legacy RubyFPV buster apt source. Switching to Debian archive mirrors."

    cat <<'EOF' | sudo tee /etc/apt/sources.list > /dev/null
deb [trusted=yes] http://archive.debian.org/debian buster main contrib non-free
deb [trusted=yes] http://archive.debian.org/debian-security buster/updates main contrib non-free
EOF

    cat <<'EOF' | sudo tee /etc/apt/apt.conf.d/99archive-no-check-valid-until > /dev/null
Acquire::Check-Valid-Until false;
EOF
}

cmake_satisfies_min_version() {
    local required_version="3.18.0"
    local current_version=""

    if ! command -v cmake >/dev/null 2>&1; then
        return 1
    fi

    current_version=$(cmake --version | head -n 1 | awk '{print $3}')
    version_ge "$current_version" "$required_version"
}

sudo timedatectl set-ntp true
ensure_legacy_ruby_apt_sources

IS_RADXA=false

COMPATIBLE_FILE="/proc/device-tree/compatible"

if [ -f "$COMPATIBLE_FILE" ]; then
    COMPATIBLE_CONTENT=$(tr -d '\000' < "$COMPATIBLE_FILE")

    # Check if the content contains "radxa,zero3"
    if echo "$COMPATIBLE_CONTENT" | grep -q "radxa,zero3"; then
        IS_RADXA=true
    fi
fi

if [ "$IS_RADXA" = true ]; then
    HOME_DIRECTORY="/home/radxa"
    MAKE_JOBS=$(get_make_jobs 512 1 4)
else
    HOME_DIRECTORY="/home/pi"
    MAKE_JOBS=1
fi

echo "HOME_DIRECTORY=$HOME_DIRECTORY"
echo "MAKE_JOBS=$MAKE_JOBS"

sudo apt update

sudo apt install --no-install-recommends -y libdrm-dev libgbm-dev libgles2-mesa-dev libpcap-dev libts-dev libfreetype6-dev build-essential autoconf automake libtool libasound2-dev libudev-dev libdbus-1-dev libxext-dev libsdl2-dev dkms git aircrack-ng cmake

# Devourer (userspace RTL USB driver) and the OpenIPC WFB-ng/video backend.
sudo apt install --no-install-recommends -y ninja-build libusb-1.0-0-dev libsodium-dev libavcodec-dev libavutil-dev libswscale-dev

if [ "$IS_RADXA" = true ]; then
    # Hardware H.265/H.264 decoding of OpenIPC video (from the Radxa apt repository):
    # the ZERO 3 CPU decodes 1080p H.265 in software at only ~11 fps.
    sudo apt install --no-install-recommends -y librockchip-mpp-dev librga-dev
fi

if [ "$IS_RADXA" = false ]; then
    sudo apt install --no-install-recommends -y raspberrypi-kernel-headers
fi

SDL2_VERSION="2.32.10"
SDL2_ARCHIVE="SDL2-$SDL2_VERSION.tar.gz"
SDL2_SOURCE_DIR="$HOME_DIRECTORY/SDL2-$SDL2_VERSION"

cd "$HOME_DIRECTORY"
if [ ! -f "$SDL2_ARCHIVE" ]; then
    wget "https://www.libsdl.org/release/$SDL2_ARCHIVE"
fi
if [ ! -d "$SDL2_SOURCE_DIR" ]; then
    tar zxf "$SDL2_ARCHIVE"
fi

cd "$SDL2_SOURCE_DIR"
./autogen.sh
./configure --disable-video-rpi --enable-video-kmsdrm --enable-video-x11 --disable-video-opengl

# Radxa's distro SDL 2.0.14 accepts swap interval 0 but still waits roughly two
# display periods per KMSDRM swap. SDL 2.32.10 uses async DRM page flips when the
# driver supports them, allowing a 60 Hz mode to present every 50 fps camera frame.
make -j"$MAKE_JOBS"
sudo make install

cd "$HOME_DIRECTORY"
if [ ! -d esp32-cam-fpv/.git ]; then
    git clone -b release --recursive --shallow-submodules https://github.com/RomanLut/esp32-cam-fpv
fi
cd esp32-cam-fpv

MAKE_JOBS="$MAKE_JOBS" bash scripts/install_ruby_rtl8812au_driver.sh

if [ -f OpenCV/OpenCVWrapper/scripts/build_linux.sh ]; then
    BUILD_WRAPPER_SCRIPT="OpenCV/OpenCVWrapper/scripts/build_linux.sh"
elif [ -f OpenCVWrapper/scripts/build_linux.sh ]; then
    BUILD_WRAPPER_SCRIPT="OpenCVWrapper/scripts/build_linux.sh"
else
    echo "ERROR: OpenCV wrapper build script not found."
    exit 1
fi

TOTAL_MEM_MB=$(free -m | awk '/^Mem:/{print $2}')

if ! cmake_satisfies_min_version; then
    echo "Skipping OpenCV wrapper build: cmake >= 3.18.0 is required."
elif [ "$TOTAL_MEM_MB" -lt 512 ]; then
    echo "Skipping OpenCV wrapper build: total memory is ${TOTAL_MEM_MB} MB (< 512 MB)."
else
    BUILD_JOBS="$MAKE_JOBS" bash "$BUILD_WRAPPER_SCRIPT"
fi

cd gs
make -j"$MAKE_JOBS"

PROFILE_FILE="/root/.profile"

sudo sed -i \
    -e 's|^\./ruby_start|#&|' \
    -e 's|^echo "Launch done."|#&|' \
    -e '\|/esp32-cam-fpv/scripts/boot_selection\.sh|d' \
    "$PROFILE_FILE"

echo "$HOME_DIRECTORY/esp32-cam-fpv/scripts/boot_selection.sh" | sudo tee -a "$PROFILE_FILE"

sudo reboot
