cmake_minimum_required(VERSION 3.15)

# Set the toolchain file for vcpkg on Windows (only if VCPKG_ROOT is set;
# on mingw we get libusb from pkg-config directly).
if(WIN32 AND NOT "$ENV{VCPKG_ROOT}" STREQUAL "")
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
endif()

project(devourer)

enable_testing()

# ---------------------------------------------------------------------------
# Per-chip build options. All default ON (backward compatible: a plain
# `cmake -S . -B build` builds every chip). Turn off the ones you don't need to
# drop their firmware blobs + generated PHY tables and shrink the binary — e.g.
# an 8812AU-only build:
#   cmake -S . -B build -DDEVOURER_8814=OFF \
#         -DDEVOURER_JAGUAR2_8822B=OFF -DDEVOURER_JAGUAR2_8821C=OFF \
#         -DDEVOURER_JAGUAR3_8822C=OFF -DDEVOURER_JAGUAR3_8822E=OFF
# ---------------------------------------------------------------------------
option(DEVOURER_JAGUAR1       "RTL8812AU / 8811AU / 8821AU (Jaguar1 core)"      ON)
option(DEVOURER_8814          "RTL8814AU (4T4R; requires DEVOURER_JAGUAR1)"     ON)
option(DEVOURER_JAGUAR2_8822B "RTL8822BU (Jaguar2, rtl8822b, 2T2R USB)"         ON)
option(DEVOURER_JAGUAR2_8821C "RTL8811CU / 8821CU (Jaguar2, rtl8821c, 1T1R)"    ON)
option(DEVOURER_JAGUAR3_8822C "RTL8812CU / 8822CU (Jaguar3, rtl8822c)"          ON)
option(DEVOURER_JAGUAR3_8822E "RTL8812EU / 8822EU (Jaguar3, rtl8822e)"          ON)
option(DEVOURER_8733B         "RTL8731BU / RTL8733BU USB support"               ON)
# Kestrel — the Wi-Fi 6 / 802.11ax generation (Realtek "G6 phl" architecture,
# vendor trees reference/rtl8852bu + reference/rtl8852cu): monitor RX, TX
# injection and channel/BW on-air validated on both chips (see
# src/kestrel/CLAUDE.md).
option(DEVOURER_KESTREL_8852B "RTL8852BU / 8832BU (Kestrel 11ax, G6)"           ON)
option(DEVOURER_KESTREL_8852C "RTL8852CU / 8832CU (Kestrel 11ax, G6)"           ON)
# PCIe transport (vfio-pci). Linux-only. One transport, two DMA planes chosen
# by PCI device id: the HalMAC-generation 88xx buffer-descriptor rings (the
# RTL8821CE on the Jaguar2 HAL) and the AX HAXI TXBD/WD-page + RXQ/RPQ rings
# (the RTL8852CE on the Kestrel HAL). Each plane compiles with its chip group,
# so DEVOURER_PCIE=ON needs at least one of DEVOURER_JAGUAR2_8821C /
# DEVOURER_KESTREL_8852C. The RTL8822BE (Jaguar2, DEVOURER_JAGUAR2_8822B) and
# RTL8822CE (Jaguar3, DEVOURER_JAGUAR3_8822C) ride the same 88xx rings behind
# their HALs' is_usb() gates; the RTL8852BE (DEVOURER_KESTREL_8852B) is the
# AX plane's second ring engine
# (7 channels, its own register bank); Jaguar1 PCIe
# parts (RTL8812AE/8821AE) CANNOT — pre-HalMAC silicon with the older
# rtlwifi-style own-bit descriptor DMA, a different engine.
# OFF by default — libusb-only builds are bit-identical.
option(DEVOURER_PCIE          "PCIe transport via vfio-pci (Linux; RTL8821CE, RTL8822BE, RTL8822CE, RTL8852BE, RTL8852CE)"  OFF)
# MediaTek MT7612U / MT7662U — the first non-Realtek part. Compiles the
# src/mt7612u subtree (its own C++ library with a C ABI, landed unwired in #412)
# into libdevourer along with Mt7612uRadio, the IRadio backend WiFiDriver
# constructs for a MediaTek adapter. OFF by default, but it DOES count as chip
# support in the "No chip support selected" check below: with the backend behind
# it an MT7612U-only build opens, receives and transmits, which is exactly what
# that check exists to require.
#
# Turning it on also compiles the subtree across the whole platform matrix —
# gcc, clang, MSVC, mingw, macOS — where it was previously only ever built by
# its own Makefile, on Linux. The option does NOT gate the factory's MediaTek id
# gate, which is unconditional: with it OFF, such an adapter is refused rather
# than misdetected as Realtek.
option(DEVOURER_MT7612U       "MediaTek MT7612U / MT7662U (2T2R 11ac USB)"      OFF)
# MediaTek MT7610U / MT7630U / MT7650U (the mt76x0 MAC, 1T1R 11ac USB). Compiles
# the src/mt76x0u subtree into libdevourer along with Mt76x0uRadio. RECEIVE-ONLY
# by design (monitor capture): bring-up (cold and warm), 20/40 MHz channel set
# with calibration, and the RX ring, measured against the kernel's mt76x0u on
# the same adapter (docs/mt76x0u.md). OFF by default; like DEVOURER_MT7612U it
# counts as chip support in the "No chip support selected" check below, and the
# factory's MediaTek id gate stays unconditional: with this OFF an MT76x0U
# adapter is refused by name.
option(DEVOURER_MT76X0U       "MediaTek MT7610U / MT7630U / MT7650U (1T1R 11ac USB, receive-only)" OFF)

# Compile-time diagnostics floor (src/logger.h). Calls below the floor —
# including their argument expressions at DVR_TRACE/DVR_DEBUG sites — compile
# to nothing. Empty (the default) keeps the NDEBUG-derived behavior: release
# builds drop trace/debug, debug builds keep everything. Example production
# firmware build: -DDEVOURER_LOG_MAX_LEVEL=WARN
set(DEVOURER_LOG_MAX_LEVEL "" CACHE STRING
    "Compile-time log floor: TRACE, DEBUG, INFO, WARN, ERROR or SILENT (empty = NDEBUG-derived)")
set_property(CACHE DEVOURER_LOG_MAX_LEVEL PROPERTY STRINGS
    "" TRACE DEBUG INFO WARN ERROR SILENT)
if(NOT DEVOURER_LOG_MAX_LEVEL STREQUAL "")
    set(_devourer_ll_valid TRACE DEBUG INFO WARN ERROR SILENT)
    if(NOT DEVOURER_LOG_MAX_LEVEL IN_LIST _devourer_ll_valid)
        message(FATAL_ERROR
            "DEVOURER_LOG_MAX_LEVEL=${DEVOURER_LOG_MAX_LEVEL} — must be one of "
            "TRACE, DEBUG, INFO, WARN, ERROR, SILENT (or empty).")
    endif()
endif()

if(DEVOURER_8814 AND NOT DEVOURER_JAGUAR1)
    message(FATAL_ERROR
        "DEVOURER_8814=ON requires DEVOURER_JAGUAR1=ON (8814 reuses the Jaguar1 HAL).")
endif()
# Convenience: the shared Jaguar2 HAL compiles when either chip variant is on.
if(DEVOURER_JAGUAR2_8822B OR DEVOURER_JAGUAR2_8821C)
    set(DEVOURER_JAGUAR2 ON)
else()
    set(DEVOURER_JAGUAR2 OFF)
endif()
# Convenience: the shared Jaguar3 port compiles when either variant is on.
if(DEVOURER_JAGUAR3_8822C OR DEVOURER_JAGUAR3_8822E)
    set(DEVOURER_JAGUAR3 ON)
else()
    set(DEVOURER_JAGUAR3 OFF)
endif()
# Convenience: the shared Kestrel HAL compiles when either variant is on.
if(DEVOURER_KESTREL_8852B OR DEVOURER_KESTREL_8852C)
    set(DEVOURER_KESTREL ON)
else()
    set(DEVOURER_KESTREL OFF)
endif()
if(NOT DEVOURER_JAGUAR1 AND NOT DEVOURER_JAGUAR2 AND NOT DEVOURER_JAGUAR3
   AND NOT DEVOURER_8733B
   AND NOT DEVOURER_KESTREL
   AND NOT DEVOURER_MT7612U
   AND NOT DEVOURER_MT76X0U)
    message(FATAL_ERROR
        "No chip support selected. Enable at least one of DEVOURER_JAGUAR1 / "
        "DEVOURER_JAGUAR2_8822B / DEVOURER_JAGUAR2_8821C / DEVOURER_JAGUAR3_8822C "
        "/ DEVOURER_JAGUAR3_8822E / DEVOURER_8733B / DEVOURER_KESTREL_8852B "
        "/ DEVOURER_KESTREL_8852C / DEVOURER_MT7612U / DEVOURER_MT76X0U.")
endif()
if(DEVOURER_PCIE)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "DEVOURER_PCIE=ON requires Linux (vfio-pci).")
    endif()
    if(NOT DEVOURER_JAGUAR2_8821C AND NOT DEVOURER_JAGUAR2_8822B
       AND NOT DEVOURER_JAGUAR3_8822C AND NOT DEVOURER_KESTREL_8852B
       AND NOT DEVOURER_KESTREL_8852C)
        message(FATAL_ERROR
            "DEVOURER_PCIE=ON requires DEVOURER_JAGUAR2_8821C=ON (RTL8821CE), "
            "DEVOURER_JAGUAR2_8822B=ON (RTL8822BE) or DEVOURER_JAGUAR3_8822C=ON "
            "(RTL8822CE) — all on the 88xx buffer-descriptor DMA plane — or "
            "DEVOURER_KESTREL_8852B=ON / DEVOURER_KESTREL_8852C=ON (RTL8852BE / "
            "RTL8852CE, the AX DMA plane) — a PCIe build without any of them has "
            "no usable chip. Jaguar1 PCIe parts "
            "(RTL8812AE/8821AE) are out of reach of this transport: pre-HalMAC "
            "silicon with rtlwifi-style own-bit descriptor DMA, a different "
            "engine entirely.")
    endif()
endif()

# ---------------------------------------------------------------------------
# Sanitizers. Off by default; the value applies to the library, the examples
# and the selftests alike, so `ctest` and an on-hardware demo run share one
# instrumented build. The vendored halbb/halrf C is exempted from UBSan below
# (unaligned loads / signed shifts are pervasive in Realtek's sources and are
# not ours to fix).
#   cmake -S . -B build-asan -DDEVOURER_SANITIZE=address+undefined
# ---------------------------------------------------------------------------
set(DEVOURER_SANITIZE "" CACHE STRING
    "Sanitizer build: address, address+undefined, thread (empty = off)")
set_property(CACHE DEVOURER_SANITIZE PROPERTY STRINGS
    "" address address+undefined thread)
if(NOT DEVOURER_SANITIZE STREQUAL "")
    if(MSVC)
        # MSVC ships AddressSanitizer only — no UBSan, no TSan, no LSan.
        # Degrade loudly rather than silently building something weaker than
        # the caller asked for.
        if(NOT DEVOURER_SANITIZE STREQUAL "address")
            message(FATAL_ERROR
                "DEVOURER_SANITIZE=${DEVOURER_SANITIZE} is unsupported on MSVC — "
                "it implements /fsanitize=address only. Use "
                "-DDEVOURER_SANITIZE=address, or build with GCC/Clang for "
                "undefined/thread.")
        endif()
        add_compile_options(/fsanitize=address)
        # ASan is incompatible with the runtime checks and with incremental
        # linking; both are on by default in Debug.
        add_compile_options($<$<CONFIG:Debug>:/Oy->)
        add_link_options(/INCREMENTAL:NO)
    else()
        if(DEVOURER_SANITIZE STREQUAL "address")
            set(_devourer_san "address")
        elseif(DEVOURER_SANITIZE STREQUAL "address+undefined")
            set(_devourer_san "address,undefined")
        elseif(DEVOURER_SANITIZE STREQUAL "thread")
            set(_devourer_san "thread")
        else()
            message(FATAL_ERROR
                "DEVOURER_SANITIZE=${DEVOURER_SANITIZE} — must be one of "
                "address, address+undefined, thread (or empty).")
        endif()
        add_compile_options(-fsanitize=${_devourer_san} -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${_devourer_san})
    endif()
    message(STATUS "devourer: sanitizer build (${DEVOURER_SANITIZE})")
endif()

# Find pkg-config and then use it to locate libusb.
# esp32-cam-fpv local patch: an embedding build without pkg-config (the Android
# NDK GS apps) defines the PkgConfig::libusb imported target itself first.
if(NOT TARGET PkgConfig::libusb)
find_package(PkgConfig REQUIRED)
pkg_check_modules(libusb REQUIRED IMPORTED_TARGET libusb-1.0)
endif()

add_library(devourer
    # --- generation-agnostic core (always compiled) ---
    src/logger.h
    src/Event.h
    hal/basic_types.h
    hal/hal_com_reg.h
    src/ieee80211_radiotap.h
    src/HalmacCfgParam.cpp
    src/HalmacCfgParam.h
    src/ParsedRadioPacket.cpp
    src/Radiotap.c
    src/RadiotapBuilder.cpp
    src/RadiotapBuilder.h
    src/Transport.h
    src/RtlAdapter.cpp
    src/RtlAdapter.h
    src/RtlUsbAdapter.h # compat alias shim (RtlUsbAdapter = RtlAdapter)
    src/UsbTransport.cpp
    src/UsbTransport.h
    src/UsbDeviceLock.cpp
    src/UsbDeviceLock.h
    src/UsbOpen.cpp
    src/UsbOpen.h
    src/SelectedChannel.h
    src/RateDefinitions.h
    src/RxPacket.h
    src/TxDescBits.h
    src/BeamformingSounder.h
    src/TxMode.cpp
    src/TxMode.h
    src/TxPower.cpp
    src/TxPower.h
    src/TxStats.h
    src/ThermalStatus.h
    src/TxCaps.h
    src/LinkHealth.cpp
    src/LinkHealth.h
    src/RxQuality.h
    src/chanmig/ChannelScore.cpp
    src/chanmig/ChannelScore.h
    src/chanmig/MigGate.cpp
    src/chanmig/MigGate.h
    src/chanmig/ChannelDef.h
    src/chanmig/ActiveLink.h
    src/chanmig/EvidenceStore.h
    src/chanmig/ScanPlan.h
    src/chanmig/SurveyRecord.h
    src/chanmig/SurveyJsonl.h
    src/chanmig/JsonlLite.h
    src/chanmig/MigTypes.h
    src/chanmig/MigWire.h
    src/chanmig/MigConfig.h
    src/chanmig/MigClock.h
    src/chanmig/MigProposer.h
    src/chanmig/MigResponder.h
    src/sensing/SenseWindow.h
    src/sensing/SenseWindow.cpp
    src/sensing/SurveyFrameAgg.h
    src/sensing/DwellExecutor.h
    src/hopset/HopsetState.h
    src/hopset/HopsetTypes.h
    src/hopset/HopsetWire.h
    src/StreamTelemetry.h
    src/hopset/HopsetAuthority.h
    src/hopset/HopsetFollower.h
    src/hopset/HopsetPolicy.h
    src/hopset/HopsetSense.h
    src/hopset/HopsetFusion.h
    src/hopset/HopsetEvents.h
    src/IRadio.h
    src/IRtlRadio.h
    src/SignalStop.cpp
    src/SignalStop.h
    src/WiFiDriver.cpp
    src/WiFiDriver.h
    src/registry_priv.h
    # LA-mode (phydm logic-analyzer) IQ capture — one implementation serves
    # all three generations (LaRegs carries the per-chip parameters).
    src/LaCapture.cpp
    src/LaCapture.h
    # phydm check_positive table walker — shared by Jaguar1 and Jaguar2
    # (both use the older addr/value + check_positive table format).
    src/PhyTableLoader.cpp
    src/PhyTableLoader.h
)

target_compile_features(devourer PUBLIC cxx_std_20)

# PUBLIC: logger.h is header-only, so the library and its consumers must agree
# on the compile-time log floor (ODR).
if(NOT DEVOURER_LOG_MAX_LEVEL STREQUAL "")
    target_compile_definitions(devourer PUBLIC
        DEVOURER_LOG_MAX_LEVEL=DEVOURER_LL_${DEVOURER_LOG_MAX_LEVEL})
endif()

# Link devourer with libusb as found via pkg-config.
target_link_libraries(devourer PUBLIC PkgConfig::libusb)

# Android (Termux / NDK): the diagnostics plane routes to logcat via
# __android_log_write (src/logger.h), which lives in the system `log` library.
if(ANDROID)
    target_link_libraries(devourer PUBLIC log)
endif()

target_include_directories(devourer PUBLIC hal)
target_include_directories(devourer PUBLIC hal/phydm/rtl8814a)
target_include_directories(devourer PUBLIC hal/phydm/rtl8822c)
target_include_directories(devourer PUBLIC hal/phydm/rtl8822e)
target_include_directories(devourer PUBLIC hal/phydm/rtl8822b)
target_include_directories(devourer PUBLIC hal/phydm/rtl8821c)
target_include_directories(devourer PUBLIC src)

# --- per-chip source groups (see options above) ---
if(DEVOURER_JAGUAR1)
    target_sources(devourer PRIVATE
        hal/hal8812a_fw.c hal/hal8812a_fw.h
        hal/hal8821a_fw.c hal/hal8821a_fw.h
        hal/Hal8812PwrSeq.c hal/Hal8812PwrSeq.h
        hal/Hal8821APwrSeq.c hal/Hal8821APwrSeq.h
        hal/Hal8812a_TxPwrTrack.cpp hal/Hal8812a_TxPwrTrack.h
        hal/Hal8812PhyReg.h hal/Hal8821PhyReg.h
        hal/rtl8812a_hal.h hal/rtl8812a_recv.h hal/rtl8812a_spec.h
        src/Firmware.h
        src/jaguar1/RtlJaguarDevice.cpp src/jaguar1/RtlJaguarDevice.h
        src/jaguar1/HalModule.cpp src/jaguar1/HalModule.h
        src/jaguar1/RadioManagementModule.cpp src/jaguar1/RadioManagementModule.h
        src/jaguar1/EepromManager.cpp src/jaguar1/EepromManager.h
        src/jaguar1/FirmwareManager.cpp src/jaguar1/FirmwareManager.h
        src/jaguar1/Iqk8812a.cpp src/jaguar1/Iqk8812a.h
        src/jaguar1/PhydmWatchdog.cpp src/jaguar1/PhydmWatchdog.h
        src/jaguar1/PowerTracking8812a.cpp src/jaguar1/PowerTracking8812a.h
        src/jaguar1/FrameParser.cpp src/jaguar1/FrameParser.h
        # NB: PhyTableLoader was promoted to src/ (shared with Jaguar2).
        src/jaguar1/BbDbgportReader.cpp src/jaguar1/BbDbgportReader.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR1=1)
endif()

if(DEVOURER_8814)
    target_sources(devourer PRIVATE
        hal/hal8814a_fw.c hal/hal8814a_fw.h
        hal/Hal8814PwrSeq.c hal/Hal8814PwrSeq.h
        hal/Hal8814PhyReg.h
        hal/phydm/rtl8814a/Hal8814_PhyTables.c
        hal/phydm/rtl8814a/Hal8814_PhyTables.h
        src/jaguar1/Iqk8814a.cpp src/jaguar1/Iqk8814a.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_8814=1)
endif()

# --- Jaguar2 (RTL8822BU / RTL8811CU-8821CU) ---
# Hybrid: HalMAC firmware/MAC-init/pwr-seq (like Jaguar3) + the older
# check_positive phydm table format (shared src/PhyTableLoader, like Jaguar1).
# Multi-chip via ChipVariant strategy dispatch (Jaguar2PhyTables / Jaguar2-
# Calibration), mirroring the Jaguar3 8822C/8822E split. The shared block below
# holds the orchestrator/HAL/halmac/strategy-trio + the per-variant dispatcher
# .cpp files (self-guarded on DEVOURER_HAVE_JAGUAR2_8822B/_8821C); each chip's
# firmware blob + generated tables live in its own variant block.
if(DEVOURER_JAGUAR2)
    target_sources(devourer PRIVATE
        src/jaguar2/RtlJaguar2Device.cpp src/jaguar2/RtlJaguar2Device.h
        src/jaguar2/HalJaguar2.cpp src/jaguar2/HalJaguar2.h
        src/jaguar2/HalmacJaguar2Fw.cpp src/jaguar2/HalmacJaguar2Fw.h
        src/jaguar2/HalmacJaguar2MacInit.cpp src/jaguar2/HalmacJaguar2MacInit.h
        src/jaguar2/HalmacJaguar2Regs.h
        src/jaguar2/FrameParserJaguar2.h
        src/jaguar2/ChipVariant.h
        src/jaguar2/Jaguar2PhyTables.h
        src/jaguar2/Jaguar2Calibration.h
        src/jaguar2/Phy8822bTables.cpp
        src/jaguar2/Halrf8822b.cpp src/jaguar2/Halrf8822b.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR2=1)
endif()

# 8822B variant data (2T2R): firmware blob + generated phydm tables + txpwr_lmt.
if(DEVOURER_JAGUAR2_8822B)
    target_sources(devourer PRIVATE
        hal/hal8822b_fw.c hal/hal8822b_fw.h
        hal/phydm/rtl8822b/Hal8822b_PhyTables.c hal/phydm/rtl8822b/Hal8822b_PhyTables.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR2_8822B=1)
endif()

# 8821C variant (1T1R): per-variant dispatcher impls (Phy8821cTables / Halrf8821c)
# + firmware blob + generated phydm tables. Mirrors the Jaguar3 8822E block.
if(DEVOURER_JAGUAR2_8821C)
    target_sources(devourer PRIVATE
        src/jaguar2/Phy8821cTables.cpp
        src/jaguar2/Halrf8821c.cpp src/jaguar2/Halrf8821c.h
        hal/hal8821c_fw.c hal/hal8821c_fw.h
        hal/phydm/rtl8821c/Hal8821c_PhyTables.c hal/phydm/rtl8821c/Hal8821c_PhyTables.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR2_8821C=1)
endif()

# --- MediaTek USB transport (shared) ---
# The USB transport both MediaTek backends share (src/mt76usb): compiled once
# when either is on.
if(DEVOURER_MT7612U OR DEVOURER_MT76X0U)
    target_sources(devourer PRIVATE
        src/mt76usb/usb.cpp
        src/mt76usb/ring.cpp
        src/mt76usb/mt76usb.h)
endif()

# --- MediaTek MT7612U (MT7662 MAC) ---
# Note the option gates only the COMPILE. Mt7612uUsbIds.h is header-only and is
# included unconditionally by WiFiDriver.cpp, so a default OFF build still
# refuses MediaTek adapters and still runs the mt7612u_usb_ids test; it just
# links none of the subtree.
# The subtree is self-contained: it talks to libusb directly rather than through
# RtlAdapter/ITransport, because 32-bit registers and an in-band MCU over EP8/EP5
# do not fit the Realtek shape. Its public surface is the C ABI in
# include/mt7612u/mt7612u.h; nothing here exports its internal headers, so the
# include directory is PRIVATE until the backend needs it.
if(DEVOURER_MT7612U)
    target_sources(devourer PRIVATE
        src/mt7612u/async.cpp
        src/mt7612u/beacon.cpp
        src/mt7612u/caps.cpp
        src/mt7612u/eeprom.cpp
        src/mt7612u/fw.cpp
        src/mt7612u/init.cpp
        src/mt7612u/mcu.cpp
        src/mt7612u/phy.cpp
        src/mt7612u/radiotap.cpp
        src/mt7612u/rx.cpp
        src/mt7612u/station.cpp
        src/mt7612u/tx.cpp
        src/mt7612u/usb.cpp
        src/mt7612u/Mt7612uRadio.cpp src/mt7612u/Mt7612uRadio.h
        src/mt7612u/Mt7612uMapping.h
        src/mt7612u/Mt7612uRxQueue.h
        src/mt7612u/Mt7612uTsfRead.h
        src/mt7612u/StationIdentity.h
        src/mt7612u/internal.h
        src/mt7612u/regs.h
        src/mt7612u/initvals.h
        src/mt7612u/Mt7612uUsbIds.h)  # listed for IDEs; compiled unconditionally
    target_include_directories(devourer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u)
    # PUBLIC: Mt7612uRadio.h is reached as "mt7612u/Mt7612uRadio.h" and pulls in
    # <mt7612u/mt7612u.h>, so a consumer compiling against this target needs the
    # subtree's public include root too.
    target_include_directories(devourer PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u/include)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_MT7612U=1)
endif()

# --- MediaTek MT76x0U (mt76x0 MAC: MT7610U / MT7630U / MT7650U) ---
# Same shape as the MT7612U subtree above: self-contained, libusb directly, C
# ABI in include/mt76x0u/mt76x0u.h. Its internal symbols carry an mt0_ prefix
# (mt7612u's are mt_) so both subtrees link into one libdevourer.
# Mt76x0uUsbIds.h and ../MediatekProbe.h are header-only and compiled
# unconditionally by WiFiDriver.cpp.
if(DEVOURER_MT76X0U)
    target_sources(devourer PRIVATE
        src/mt76x0u/async.cpp
        src/mt76x0u/chan.cpp
        src/mt76x0u/eeprom.cpp
        src/mt76x0u/fw.cpp
        src/mt76x0u/init.cpp
        src/mt76x0u/mac.cpp
        src/mt76x0u/mcu.cpp
        src/mt76x0u/phy.cpp
        src/mt76x0u/rx.cpp
        src/mt76x0u/usb.cpp
        src/mt76x0u/Mt76x0uRadio.cpp src/mt76x0u/Mt76x0uRadio.h
        src/mt76x0u/Mt76x0uMapping.h
        src/mt76x0u/internal.h
        src/mt76x0u/initvals.h
        src/mt76x0u/phy.h
        src/mt76x0u/regs.h
        src/mt76x0u/Mt76x0uUsbIds.h)  # listed for IDEs; compiled unconditionally
    target_include_directories(devourer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u)
    target_include_directories(devourer PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_MT76X0U=1)
endif()

# --- PCIe transport (vfio-pci; see src/PcieTransport.h) ---
if(DEVOURER_PCIE)
    target_sources(devourer PRIVATE
        src/PcieTransport.cpp src/PcieTransport.h src/PcieDmaPlane.h
        src/PcieDmaUtil.h)
    if(DEVOURER_JAGUAR2_8821C OR DEVOURER_JAGUAR2_8822B OR DEVOURER_JAGUAR3_8822C)
        target_sources(devourer PRIVATE src/PcieDma88xx.cpp src/PcieDma88xx.h)
    endif()
    if(DEVOURER_KESTREL_8852B OR DEVOURER_KESTREL_8852C)
        target_sources(devourer PRIVATE src/PcieDmaAx.cpp src/PcieDmaAx.h)
    endif()
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_PCIE=1)
endif()

if(DEVOURER_JAGUAR3)
    # Shared Jaguar3 port (compiled when either variant is on). Phy8822cTables.cpp
    # and Halrf8822c.cpp also carry the make_jaguar3_*() dispatchers, so they are
    # always built when Jaguar3 is on; their per-variant bodies are #if-guarded.
    target_sources(devourer PRIVATE
        src/jaguar3/Jaguar3PhyTables.h
        src/jaguar3/Jaguar3Calibration.h
        src/jaguar3/ChipVariant.h
        src/jaguar3/RtlJaguar3Device.cpp src/jaguar3/RtlJaguar3Device.h
        src/jaguar3/HalJaguar3.cpp src/jaguar3/HalJaguar3.h
        src/jaguar3/HalmacJaguar3Fw.cpp src/jaguar3/HalmacJaguar3Fw.h
        src/jaguar3/HalmacJaguar3MacInit.cpp src/jaguar3/HalmacJaguar3MacInit.h
        src/jaguar3/HalmacJaguar3Regs.h
        src/jaguar3/RadioManagementJaguar3.cpp src/jaguar3/RadioManagementJaguar3.h
        src/jaguar3/PhydmRuntimeJaguar3.cpp src/jaguar3/PhydmRuntimeJaguar3.h
        src/jaguar3/FrameParserJaguar3.h
        src/jaguar3/PhyTableLoaderJaguar3.cpp src/jaguar3/PhyTableLoaderJaguar3.h
        src/jaguar3/Phy8822cTables.cpp
        src/jaguar3/Halrf8822c.cpp src/jaguar3/Halrf8822c.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR3=1)
endif()

if(DEVOURER_JAGUAR3_8822C)
    target_sources(devourer PRIVATE
        hal/hal8822c_fw.c hal/hal8822c_fw.h
        hal/phydm/rtl8822c/Hal8822c_PhyTables.c hal/phydm/rtl8822c/Hal8822c_PhyTables.h
        hal/phydm/rtl8822c/Hal8822c_IqkNctl.c hal/phydm/rtl8822c/Hal8822c_IqkNctl.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR3_8822C=1)
endif()

if(DEVOURER_JAGUAR3_8822E)
    target_sources(devourer PRIVATE
        hal/hal8822e_fw.c hal/hal8822e_fw.h
        hal/phydm/rtl8822e/Hal8822e_PhyTables.c hal/phydm/rtl8822e/Hal8822e_PhyTables.h
        src/jaguar3/Phy8822eTables.cpp
        src/jaguar3/Halrf8822e.cpp src/jaguar3/Halrf8822e.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_JAGUAR3_8822E=1)
endif()

# RTL8733B is an 802.11n HALMAC 87xx part, not a Jaguar3 variant. Keep the
# backend isolated: it has its own power/FW/MAC/PHY path, descriptors, and
# conservative capabilities.
if(DEVOURER_8733B)
    target_sources(devourer PRIVATE
        src/rtl8733b/Rtl8733bDevice.cpp src/rtl8733b/Rtl8733bDevice.h
        src/rtl8733b/Rtl8733bBringup.cpp src/rtl8733b/Rtl8733bBringup.h
        src/rtl8733b/Halmac8733bMac.cpp src/rtl8733b/Halmac8733bMac.h
        src/rtl8733b/Phy8733b.cpp src/rtl8733b/Phy8733b.h
        src/rtl8733b/Rtl8733bUsbIds.h
        hal/hal8733b_fw.c hal/hal8733b_fw.h
        hal/hal8733b_tables.c hal/hal8733b_tables.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_8733B=1)
endif()

# --- Kestrel (Wi-Fi 6 / 802.11ax: RTL8852BU / RTL8852CU) ---
# Fourth generation, ported from the vendor "G6 phl" trees (reference/
# rtl8852bu, reference/rtl8852cu): mac_ax MAC/FW plane, halbb PHY tables,
# halrf calibration. Dispatched PID-first in WiFiDriver (the 0x00FC byte is
# R_AX_SYS_CHIPINFO on this silicon — see src/kestrel/ChipVariant.h). Shared
# core below; per-variant firmware blobs + tables live in their variant
# blocks.
if(DEVOURER_KESTREL)
    target_sources(devourer PRIVATE
        src/kestrel/ChipVariant.h
        src/kestrel/KestrelUsbIds.h
        src/kestrel/MacRegAx.h
        src/kestrel/HalKestrel.cpp src/kestrel/HalKestrel.h
        src/kestrel/KestrelFw.cpp src/kestrel/KestrelFw.h
        src/kestrel/KestrelFwSched.cpp
        src/kestrel/KestrelLe.h
        src/kestrel/RtlKestrelDevice.cpp src/kestrel/RtlKestrelDevice.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_KESTREL=1)
endif()

if(DEVOURER_KESTREL_8852B)
    target_sources(devourer PRIVATE
        # Generated by tools/extract_8852b_fw.py (two NICCE images, cut-selected
        # at runtime: CBV -> u2, CCV+ -> u3). Consumed by KestrelFw.
        hal/hal8852b_fw.c hal/hal8852b_fw.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_KESTREL_8852B=1)
endif()

if(DEVOURER_KESTREL_8852C)
    target_sources(devourer PRIVATE
        # Generated by tools/extract_8852c_fw.py (two NIC images, cut-selected
        # at runtime: CAV -> u1, CBV+ -> u2).
        hal/hal8852c_fw.c hal/hal8852c_fw.h)
    target_compile_definitions(devourer PUBLIC DEVOURER_HAVE_KESTREL_8852C=1)
endif()

# Vendored halbb/halrf G6 planes — Realtek's baseband + RF-calibration C
# compiled VERBATIM behind a thin shim (hal/halbb/hal_headers_le.h supplies a
# minimal PHL surface) + a C glue layer (kestrel_halbb_glue.h /
# kestrel_halrf_glue.h), instead of hand-transcribed C++. One chip-agnostic
# core (vendored from reference/rtl8852cu by tools/vendor_hal{bb,rf}_8852c.sh)
# carries the vendor's own per-chip runtime dispatch; the per-chip backends
# (halbb_8852b/halrf_8852b from reference/rtl8852bu, halbb_8852c/halrf_8852c
# from reference/rtl8852cu) join it per the DEVOURER_KESTREL_* options. All
# compilers: the vendor C is portable (audited: no GNU-only constructs); the
# dead-code stripping is -ffunction-sections/--gc-sections on GNU/Clang and
# /Gy + /OPT:REF on MSVC.
if(DEVOURER_KESTREL)
    if(MSVC)
        set(_kestrel_vendor_cflags /W0 /Gy)
    else()
        set(_kestrel_vendor_cflags -w -ffunction-sections -fdata-sections)
        # Realtek's sources are full of unaligned loads, signed shifts and
        # out-of-range enum stores. They are vendored verbatim (edit the
        # extractors, never these files), so UBSan on them reports noise we
        # would never act on and drowns the findings from our own code.
        if(DEVOURER_SANITIZE MATCHES "undefined")
            list(APPEND _kestrel_vendor_cflags -fno-sanitize=undefined)
        endif()
    endif()

    file(GLOB KESTREL_HALBB_C "${CMAKE_CURRENT_SOURCE_DIR}/hal/halbb/g6/vendor/*.c")
    file(GLOB KESTREL_HALRF_C "${CMAKE_CURRENT_SOURCE_DIR}/hal/halrf/g6/vendor/*.c")
    if(DEVOURER_KESTREL_8852B)
        file(GLOB _halbb_8852b "${CMAKE_CURRENT_SOURCE_DIR}/hal/halbb/g6/vendor/halbb_8852b/*.c")
        file(GLOB _halrf_8852b "${CMAKE_CURRENT_SOURCE_DIR}/hal/halrf/g6/vendor/halrf_8852b/*.c")
        list(APPEND KESTREL_HALBB_C ${_halbb_8852b})
        list(APPEND KESTREL_HALRF_C ${_halrf_8852b})
        list(APPEND _kestrel_halbb_defs CONFIG_RTL8852B=1 BB_8852B_SUPPORT=1)
        list(APPEND _kestrel_halrf_defs CONFIG_RTL8852B=1 RF_8852B_SUPPORT=1)
    endif()
    if(DEVOURER_KESTREL_8852C)
        file(GLOB _halbb_8852c "${CMAKE_CURRENT_SOURCE_DIR}/hal/halbb/g6/vendor/halbb_8852c/*.c")
        file(GLOB _halrf_8852c "${CMAKE_CURRENT_SOURCE_DIR}/hal/halrf/g6/vendor/halrf_8852c/*.c")
        list(APPEND KESTREL_HALBB_C ${_halbb_8852c})
        list(APPEND KESTREL_HALRF_C ${_halrf_8852c})
        list(APPEND _kestrel_halbb_defs CONFIG_RTL8852C=1 BB_8852C_SUPPORT=1)
        list(APPEND _kestrel_halrf_defs CONFIG_RTL8852C=1 RF_8852C_SUPPORT=1)
    endif()

    add_library(kestrel_halbb OBJECT
        ${KESTREL_HALBB_C}
        hal/halbb/g6/kestrel_halbb_glue.c
        hal/halbb/g6/kestrel_halbb_helpers.c)
    set_target_properties(kestrel_halbb PROPERTIES C_STANDARD 11
        POSITION_INDEPENDENT_CODE ON)
    target_include_directories(kestrel_halbb PRIVATE
        hal/halbb hal/halbb/g6
        hal/halbb/g6/vendor
        hal/halbb/g6/vendor/halbb_8852b hal/halbb/g6/vendor/halbb_8852c)
    # HALBB_DBCC_SUPPORT / HALBB_FW_OFLD_SUPPORT / HALBB_DBG_TRACE_SUPPORT are
    # #ifdef-tested in the vendor code, so being OFF means staying UNDEFINED —
    # a `=0` define still compiles the feature branches in (with fw-offload
    # compiled in, the 8852B BBCR writer routes every table write through the
    # fwofld wrapper and applies nothing).
    target_compile_definitions(kestrel_halbb PRIVATE
        ${_kestrel_halbb_defs}
        PLATFOM_IS_LITTLE_ENDIAN=1)
    target_compile_options(kestrel_halbb PRIVATE ${_kestrel_vendor_cflags})
    target_sources(devourer PRIVATE $<TARGET_OBJECTS:kestrel_halbb>)
    # C++ side includes only kestrel_halbb_glue.h (opaque handle + bridge).
    target_include_directories(devourer PRIVATE hal/halbb/g6)
    # Strip unreferenced vendored sections at link. ld64 (macOS) spells it
    # -dead_strip; MSVC's /OPT:REF is implied in Release via /Gy.
    if(APPLE)
        target_link_options(devourer INTERFACE -Wl,-dead_strip)
    elseif(NOT MSVC)
        target_link_options(devourer INTERFACE -Wl,--gc-sections)
    endif()

    # Vendored halrf-G6 RF calibrations (DACK / RX-DCK / IQK / LCK-RCK / efuse
    # trim + TSSI-DE load), compiled VERBATIM behind the SAME shim
    # (hal/halrf/hal_headers_le.h just reuses the halbb one + the bridge's
    # RF-register plane). Driven via kestrel_halrf_glue.h.
    add_library(kestrel_halrf OBJECT
        ${KESTREL_HALRF_C}
        hal/halrf/g6/kestrel_halrf_glue.c
        hal/halrf/g6/kestrel_halrf_helpers.c)
    set_target_properties(kestrel_halrf PROPERTIES C_STANDARD 11
        POSITION_INDEPENDENT_CODE ON)
    target_include_directories(kestrel_halrf PRIVATE
        hal/halrf hal/halbb hal/halbb/g6
        hal/halrf/g6/vendor
        hal/halrf/g6/vendor/halrf_8852b hal/halrf/g6/vendor/halrf_8852c
        hal/halbb/g6/vendor
        hal/halbb/g6/vendor/halbb_8852b hal/halbb/g6/vendor/halbb_8852c)
    target_compile_definitions(kestrel_halrf PRIVATE
        ${_kestrel_halrf_defs} PLATFOM_IS_LITTLE_ENDIAN=1
        KESTREL_HALRF_PRESENT=1)
    target_compile_options(kestrel_halrf PRIVATE ${_kestrel_vendor_cflags})
    target_sources(devourer PRIVATE $<TARGET_OBJECTS:kestrel_halrf>)
    target_include_directories(devourer PRIVATE hal/halrf/g6)
endif()

# esp32-cam-fpv local patch: the GS vendors only src/ and hal/, so an embedding
# build stops here, after the library targets and before the examples, tests
# and tools that reference the directories it does not carry.
if(DEVOURER_LIBRARY_ONLY)
    return()
endif()


# pcieprobe — staged PCIe bring-up driver for the RTL8821CE / RTL8822BE / RTL8822CE / RTL8852BE / RTL8852CE
# milestones (id/MMIO sanity -> power-on + EFUSE -> firmware download). rxdemo's
# DEVOURER_PCIE_BDF branch is the full-RX consumer; this probe validates the
# layers below it one at a time. Linux/vfio only.
if(DEVOURER_PCIE)
    add_executable(pcieprobe
        examples/pcieprobe/main.cpp
    )
    target_link_libraries(pcieprobe PUBLIC devourer)
endif()

# kestrel_tbtt_probe — bench probe for the AX beacon TBTT vs port-TSF semantics
# (two RTL8852CEs: one beacons, the other reads the on-air egress TSF). The
# ground truth behind Kestrel's PinBeaconTbtt.
if(DEVOURER_PCIE AND DEVOURER_KESTREL_8852C)
    add_executable(kestrel_tbtt_probe
        tests/kestrel_tbtt_probe.cpp
    )
    target_link_libraries(kestrel_tbtt_probe PUBLIC devourer)
endif()
# pcie_ptp_tsf_discipline — the AP-beacon → PTP loop for TSF-locked-TBTT parts
# (actuator = the TSF itself); sibling of tests/pcie_ptp_beacon.cpp.
if(DEVOURER_PCIE)
    add_executable(pcie_ptp_tsf_discipline
        tests/pcie_ptp_tsf_discipline.cpp
    )
    target_link_libraries(pcie_ptp_tsf_discipline PUBLIC devourer)
endif()
# beacon_phase_observer — on-air check that PTP-disciplined nodes hold their
# beacons on one timebase (one receiver, one clock, every node's beacon).
if(DEVOURER_PCIE)
    add_executable(beacon_phase_observer
        tests/beacon_phase_observer.cpp
    )
    target_link_libraries(beacon_phase_observer PUBLIC devourer)
endif()
# M0 contract probes (docs/scheduled-mac.md), USB or PCIe through
# examples/common/radio_open.h (DEVOURER_PCIE_BDF selects the vfio radio).
# POSIX bench tools (unistd.h / _exit), so not on Windows.
if(NOT WIN32)
foreach(m0probe dl_departure_tx txegress_witness beacon_update_probe ue_rx_probe)
    add_executable(${m0probe}
        tests/${m0probe}.cpp
        examples/common/env_config.cpp
    )
    target_include_directories(${m0probe} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/examples/common
        ${CMAKE_CURRENT_SOURCE_DIR}/examples/tdma)
    target_link_libraries(${m0probe} PUBLIC devourer)
endforeach()
endif()

# kestrelprobe — staged USB bring-up prober for the Kestrel (RTL8852B/C):
# AX identity (die-id/cut) -> power-on + EFUSE -> firmware download, the
# pcieprobe sibling. Validates each layer before the demos use it.
if(DEVOURER_KESTREL)
    add_executable(kestrelprobe
        examples/kestrelprobe/main.cpp
    )
    target_link_libraries(kestrelprobe PUBLIC devourer PRIVATE PkgConfig::libusb)
    # DeviceSession.h (shared teardown-order holder) lives in examples/common/.
    target_include_directories(kestrelprobe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
endif()

# cellcaps — print the AdapterCaps that gate a cell node (USB or, with
# DEVOURER_PCIE, vfio PCIe). examples/common/radio_open.h selects the radio;
# a POSIX bench tool (libusb + _exit), like the other radio_open probes.
if(NOT WIN32)
    add_executable(cellcaps examples/cellcaps/main.cpp examples/common/env_config.cpp)
    target_link_libraries(cellcaps PUBLIC devourer PRIVATE PkgConfig::libusb)
    target_include_directories(cellcaps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
endif()

# rtl8733bprobe — staged USB bring-up prober for the RTL8733B (HALMAC 87xx),
# the pcieprobe/kestrelprobe sibling: identity -> power-on + EFUSE -> firmware
# -> MAC/PHY -> TSSI audit stages, used alongside normal factory dispatch. It
# never substitutes for the production IRadio path.
if(DEVOURER_8733B)
    add_executable(rtl8733bprobe
        examples/rtl8733bprobe/main.cpp
    )
    target_link_libraries(rtl8733bprobe PUBLIC devourer PRIVATE PkgConfig::libusb)
    # DeviceSession.h (shared teardown-order holder) lives in examples/common/.
    target_include_directories(rtl8733bprobe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
endif()

# mt7612uprobe — the MediaTek bring-up harness, the rtl8733bprobe/kestrelprobe
# sibling: one subcommand per verified hardware gate (registers, firmware, MAC,
# channel, TX, RX, ACK responder, the wedge experiments). Same source the
# subtree's own Makefile builds as ./bringup, built here so the chip-specific
# tool is not the one part of this backend that only a second build system can
# produce — and so it picks up CMAKE_C_COMPILER and DEVOURER_SANITIZE, which
# shelling out to that Makefile would silently ignore.
#
# It talks to the C library directly, NOT through Mt7612uRadio: it predates the
# backend and its whole purpose is to exercise the layer underneath one. It
# never substitutes for the production IRadio path.
# UNIX-only, unlike its kestrelprobe/rtl8733bprobe siblings. Those are portable
# C++; this one is the hardware bench harness and uses <unistd.h>,
# <sys/resource.h> and getrusage() unguarded, so on the MSVC cell of the
# multi-platform matrix - which now passes DEVOURER_MT7612U=ON - an unguarded
# add_executable would put it in `all` and break the build. The LIBRARY is
# MSVC-clean; this tool is not, and does not need to be.
if(DEVOURER_MT7612U AND UNIX)
    add_executable(mt7612uprobe
        src/mt7612u/tools/bringup.cpp
    )
    target_link_libraries(mt7612uprobe PRIVATE devourer PkgConfig::libusb)
    target_include_directories(mt7612uprobe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u)
endif()

# mt76x0u_recover — the MT76x0U reset probe (tools/mt76x0u_recover.cpp): one
# step per argument against the C library and its internal header. Built here
# so CI compiles it against internal.h rather than letting it rot as a
# hand-built tool.
if(DEVOURER_MT76X0U)
    add_executable(mt76x0u_recover tools/mt76x0u_recover.cpp)
    target_link_libraries(mt76x0u_recover PRIVATE devourer PkgConfig::libusb)
    target_include_directories(mt76x0u_recover PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
endif()

# reglat — register round-trip latency microbench (USB ctrl-xfer vs PCIe MMIO).
# Times RtlAdapter::rtw_read32; the PCIe path compiles only with DEVOURER_PCIE
# (inherited via the devourer PUBLIC DEVOURER_HAVE_PCIE define). See its header.
add_executable(reglat tests/reglat.cpp)
target_link_libraries(reglat PUBLIC devourer PRIVATE PkgConfig::libusb)

add_executable(rxdemo
    examples/rx/main.cpp
    examples/common/env_config.cpp
    examples/common/usb_select.cpp
)
target_link_libraries(rxdemo PUBLIC devourer)
target_include_directories(rxdemo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

add_executable(txdemo
    examples/tx/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(txdemo PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(txdemo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# examples/common/env_config.cpp headless: the env-var -> DeviceConfig map
# every demo shares. No device, no libusb calls.
add_executable(EnvConfigSelftest
    tests/env_config_selftest.cpp
    examples/common/env_config.cpp
)
target_link_libraries(EnvConfigSelftest PUBLIC devourer)
target_include_directories(EnvConfigSelftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
add_test(NAME env_config COMMAND EnvConfigSelftest)

# dwell-1 A/B injection over the firmware channel switch (issue #272 data
# plane): one admitted data-frame opportunity per wall-clock slot, with
# bounded admission so a frame for context A can never air on B.
add_executable(dwelltx
    examples/dwelltx/main.cpp
    examples/common/env_config.cpp
    examples/common/usb_select.cpp
)
target_link_libraries(dwelltx PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(dwelltx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# Pre-modulator subcarrier PoC: transmits PSDU bytes shaped by
# tools/precoder/encode_subcarriers.py so chosen OFDM data subcarriers carry
# chosen bits. Single-stream BPSK / HT MCS0 / BCC on 8812/8821/8811.
add_executable(precoder
    examples/precoder/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(precoder PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(precoder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# Stream-link TX: reads length-prefixed PSDU bodies from stdin and transmits
# one probe-request per body. Driven by tools/precoder/stream_tx.py — the
# C++/Python split keeps libusb out of the framing math.
add_executable(streamtx
    examples/streamtx/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(streamtx PUBLIC devourer PRIVATE PkgConfig::libusb)
# stream_stdin.h (shared binary-stdin framing) lives in examples/common/.
target_include_directories(streamtx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# SVC-T UEP injector: maps each HEVC NAL's temporal_id -> a robust/fast TxMode
# (svc_tx.h), so base/IDR layers fly robust and enhancement layers ride fast.
add_executable(svctx
    examples/svctx/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(svctx PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(svctx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# tdma — burst-level bandwidth TDMA demo (docs/narrowband.md). Alternates
# narrowband/wide BURSTS via FastSetBandwidth; roles tx / rx-sync (lockstep,
# wallclock or TX-marker sync) / rx-camp (fixed band). tdma.h is header-only.
add_executable(tdma
    examples/tdma/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(tdma PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(tdma PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/common
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/tdma)

# timesync — LTE-eNB-style over-the-air time distribution. One MASTER broadcasts
# its hardware TSF; SLAVES lock to it from the beacons alone (no GPS at the
# slaves). Reuses the tdma TD frame tag. timesync.h is header-only.
add_executable(timesync
    examples/timesync/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(timesync PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(timesync PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/common
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/tdma
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/timesync)

# Stream-link DUPLEX: one binary, one chip, both directions. Combines the RX
# loop from rxdemo and the stdin-driven TX from streamtx —
# stdin = length-prefixed PSDU bodies, stdout = <devourer-stream> lines.
# tools/precoder/tun_p2p.py spawns this for --mode=duplex.
add_executable(duplex
    examples/duplex/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(duplex PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(duplex PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# txpower — reference consumer of the runtime TX-power API
# (IRadio::SetTxPowerOffsetQdb / SetTxPowerIndexOverride / GetTxPowerState /
# GetThermalStatus): opens one adapter, steps the knobs from CLI args (no env
# vars), and prints machine-readable state markers. The register-level
# validation driver for tests/txpwr_offset_regcheck.sh and the shape of an
# adaptive-link controller's power leg.
add_executable(txpower
    examples/txpower/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(txpower PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(txpower PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# sense — Wi-Fi motion/presence sensor from beamforming reports. Drives
# two adapters (a sounder + a beamformee) on one host, self-captures the reports,
# decodes the per-tone Givens angles (src/BfReportDecode.h), and shows a live
# motion readout. See examples/sense/README.md and docs/beamforming-victim-sensing.md.
add_executable(sense
    examples/sense/main.cpp
    examples/common/env_config.cpp
)
target_link_libraries(sense PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(sense PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# doctor — adapter health triage (src/AdapterHealth.h): EFUSE read-stability
# probe + firmware-boot outcome + RX smoke, classified into
# HEALTHY / SUSPECT / FAILING with reasons. Detects dying dongles that
# enumerate and init green but read stochastic EFUSE garbage / never boot the
# MCU (the #205 failure mode). Pure CLI; exit code carries the verdict. See
# docs/adapter-doctor.md.
# chanmig — the coordinated channel-migration endpoint (ground proposes /
# drone commits). Duplex RX+TX on one adapter, the pure Mig* state machines
# driving an authenticated control protocol over own 802.11 frames.
add_executable(chanmig
    examples/chanmig/main.cpp
    examples/common/env_config.cpp
    examples/common/usb_select.cpp
)
target_link_libraries(chanmig PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(chanmig PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

# chanscout — the passive second-adapter ground spectrum scout (adaptive
# channel migration): plan-driven candidate dwells with counter-hygiene
# discard barriers, emitting versioned survey.dwell / scout.health JSONL
# while a separate primary receiver owns the video channel. Pure logic in
# src/chanmig/ (selftested); this binary is the device I/O shell.
add_executable(chanscout
    examples/chanscout/main.cpp
    examples/common/env_config.cpp
    examples/common/usb_select.cpp
)
target_link_libraries(chanscout PUBLIC devourer PRIVATE PkgConfig::libusb)
target_include_directories(chanscout PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

add_executable(doctor
    examples/doctor/main.cpp
)
# caps_event.h (shared adapter.caps emitter) lives in examples/common/.
target_include_directories(doctor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
target_link_libraries(doctor PUBLIC devourer PRIVATE PkgConfig::libusb)

# chipstate — read a chip's registers without touching it: no USB reset, no
# bring-up, no calibration. The only way to inspect the state a previous
# session left behind, since every other entry point reconfigures the chip on
# the way in and destroys exactly that evidence.
add_executable(chipstate
    examples/chipstate/main.cpp
)
target_include_directories(chipstate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
target_link_libraries(chipstate PUBLIC devourer PRIVATE PkgConfig::libusb)

# The in-tree caller for the carrier-sense gate split. Needs hardware, so it is
# a tool rather than an add_test — tests/cca_gates_regcheck.sh drives it and
# cross-checks the registers with chipstate.
add_executable(CcaGatesProbe
    tests/cca_gates_probe.cpp
)
target_include_directories(CcaGatesProbe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
target_link_libraries(CcaGatesProbe PUBLIC devourer PRIVATE PkgConfig::libusb)

# The in-tree caller for IRtlRadio::SetWideTxIgiFloor and GetTxQueuePages:
# floods a 40 MHz tune and walks the floor, reporting rate, failed sends,
# witness RX and the PUB TX queue's fill per step.
# Needs hardware, so a tool rather than an add_test.
add_executable(IgiFloorProbe
    tests/igi_floor_probe.cpp
)
target_include_directories(IgiFloorProbe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
target_link_libraries(IgiFloorProbe PUBLIC devourer PRIVATE PkgConfig::libusb)

# On-air driver for IRadio::ArmChannelBusy, through the public contract only
# (arm + GetChannelBusy). tests/busy_window_probe.sh runs its arms and asserts
# the separations; a spoiled window must come back INVALID with its reason,
# never as a plausible number.
add_executable(BusyWindowProbe
    tests/busy_window_probe.cpp
)
target_include_directories(BusyWindowProbe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
target_link_libraries(BusyWindowProbe PUBLIC devourer PRIVATE PkgConfig::libusb)

# Bench driver for the StopRxLoop contract on IRadio.h: a stop issued while
# Init() is still bringing the chip up must end Init without a loop, and a
# stale stop must not refuse the next loop. tests/stop_during_init.sh runs the
# matrix; a hung Init is reported as DEADLOCK, never waited out.
add_executable(StopDuringInitProbe
    tests/stop_during_init_probe.cpp
)
target_include_directories(StopDuringInitProbe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
target_link_libraries(StopDuringInitProbe PUBLIC devourer PRIVATE PkgConfig::libusb)

# Headless regression guard for the binary-stdin framing shared by the two
# stream demos above (examples/common/stream_stdin.h). No libusb, no radio — just the
# set_stdin_binary() + read_exact() path, so a text-mode regression (e.g. the
# _setmode gate slipping back to _MSC_VER, which is invisible to a build-only
# check) fails `ctest` on the Windows/mingw jobs. See tests/stream_stdin_test.cmake.
add_executable(StreamStdinSelftest
    examples/common/stream_stdin_selftest.cpp
)
target_compile_features(StreamStdinSelftest PRIVATE cxx_std_20)
target_include_directories(StreamStdinSelftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)

add_test(
    NAME stream_stdin_binary
    COMMAND ${CMAKE_COMMAND}
            -DSELFTEST_EXE=$<TARGET_FILE:StreamStdinSelftest>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/stream_stdin_test.cmake
)

# Headless guard for the ToneMask tone-index math (src/ToneMask.h) — the fc
# derivation + subcarrier enumeration behind DEVOURER_RX_CSI_MASK /
# DEVOURER_RX_NBI. Pure math only; the register encodings are hardware-checked
# via the apply-time readback logging.
add_executable(ToneMaskSelftest
    tests/tone_mask_selftest.cpp
)
target_link_libraries(ToneMaskSelftest PRIVATE devourer)

add_test(NAME tone_mask_math COMMAND ToneMaskSelftest)

# Headless guard for the Kestrel station address-CAM encoder shared by the
# 8852B's addr_cam H2C and the 8852C's host write; expected words are
# hardware read-backs (src/kestrel/KestrelAddrCam.h).
add_executable(KestrelAddrCamSelftest
    tests/kestrel_addr_cam_selftest.cpp
)
target_link_libraries(KestrelAddrCamSelftest PRIVATE devourer)

add_test(NAME kestrel_addr_cam COMMAND KestrelAddrCamSelftest)

# Headless guard for the radio contract: a radio implementing only IRadio's
# pure-virtual core must compile without any Realtek type, its not-ported
# defaults must hold, and it must not be an IRtlRadio. A Realtek-typed pure
# virtual added to IRadio stops this compiling, which is the point.
add_executable(RadioIfaceSelftest
    tests/radio_iface_selftest.cpp
)
target_link_libraries(RadioIfaceSelftest PRIVATE devourer)

add_test(NAME radio_iface COMMAND RadioIfaceSelftest)

# Headless guard for the MediaTek USB-id gate. CreateRadio consults it BEFORE
# the Realtek SYS_CFG2 read, so an id it wrongly claims is refused outright with
# no second chance. This pins the one property that makes that safe: the
# MediaTek pair set never claims a device a Realtek table owns. Header-only, so
# it costs a compile and no hardware.
add_executable(Mt7612uUsbIdsSelftest
    tests/mt7612u_usb_ids_selftest.cpp
)
target_link_libraries(Mt7612uUsbIdsSelftest PRIVATE devourer)

add_test(NAME mt7612u_usb_ids COMMAND Mt7612uUsbIdsSelftest)

# The MT76x0U id gate and the MediaTek chip-family router (MediatekProbe.h):
# no Realtek id claimed, the MT7612U overlap is exactly the flagged id, and
# family routing matches mt76x02.h. Header-only, runs with the option OFF.
add_executable(Mt76x0uUsbIdsSelftest
    tests/mt76x0u_usb_ids_selftest.cpp
)
target_link_libraries(Mt76x0uUsbIdsSelftest PRIVATE devourer)
add_test(NAME mt76x0u_usb_ids COMMAND Mt76x0uUsbIdsSelftest)

# MT76x0U RX descriptor -> devourer translations (Mt76x0uMapping.h).
# Header-only, so it runs with the option OFF too, like mt7612u_mapping.
add_executable(Mt76x0uMappingSelftest
    tests/mt76x0u_mapping_selftest.cpp
)
target_link_libraries(Mt76x0uMappingSelftest PRIVATE devourer)
target_include_directories(Mt76x0uMappingSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
add_test(NAME mt76x0u_mapping COMMAND Mt76x0uMappingSelftest)

# Headless guard for the MT7612U <-> devourer descriptor translations. Pure
# lookups, so no hardware and no subtree compile — this cell runs whether or
# not DEVOURER_MT7612U is on, which is the point: the header it covers is the
# one place a wrong RSSI base or a per-chain copy that publishes the noise
# floor would be introduced, and both have happened.
add_executable(Mt7612uMappingSelftest
    tests/mt7612u_mapping_selftest.cpp
)
target_link_libraries(Mt7612uMappingSelftest PRIVATE devourer)
target_include_directories(Mt7612uMappingSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u/include)

add_test(NAME mt7612u_mapping COMMAND Mt7612uMappingSelftest)

# Headless guard for the RX hand-off queue, the one piece of backend BEHAVIOUR
# (as opposed to descriptor lookups) that can be exercised without a radio. Its
# two load-bearing properties - a full ring drops the newest frame and counts
# it, and a popped slot outlives the lock so user code can run unlocked - are
# both invisible on a healthy bench and both turn into a wedge, a reorder or a
# use-after-free when broken. Like the mapping cell it compiles regardless of
# DEVOURER_MT7612U: it is header-only and needs no libusb.
add_executable(Mt7612uRxQueueSelftest
    tests/mt7612u_rx_queue_selftest.cpp
)
# The first selftest in the tree to use <thread> directly. It links today
# without this because libdevourer already pulls the thread runtime in, and on
# glibc >= 2.34 pthread is part of libc anyway — but that is two accidents, not
# a dependency, and this costs nothing.
find_package(Threads REQUIRED)
target_link_libraries(Mt7612uRxQueueSelftest PRIVATE devourer Threads::Threads)

add_test(NAME mt7612u_rx_queue COMMAND Mt7612uRxQueueSelftest)

# Headless guard for the MT7612U coherent TSF read. The two register halves are
# not latched, so the read order is the whole correctness argument, and on a
# bench a wrong order only shows for a few hundred microseconds every 71.6 min.
# The cell sweeps a scripted counter across the low-word wrap and requires the
# pre-fix order to tear in the same sweep. Header-only; no libusb.
add_executable(Mt7612uTsfReadSelftest
    tests/mt7612u_tsf_read_selftest.cpp
)
target_link_libraries(Mt7612uTsfReadSelftest PRIVATE devourer)

add_test(NAME mt7612u_tsf_read COMMAND Mt7612uTsfReadSelftest)

# The C entry points' failure contract, which the cell above cannot reach: a
# failed read must be distinguishable from a value, because 0xffffffff is a
# legitimate register word on this part. Needs the subtree's symbols, so it is
# gated on DEVOURER_MT7612U (CI's MediaTek jobs turn it on).
if(DEVOURER_MT7612U)
    add_executable(Mt7612uTsfApiSelftest
        tests/mt7612u_tsf_api_selftest.cpp
    )
    target_link_libraries(Mt7612uTsfApiSelftest PRIVATE devourer)
    target_include_directories(Mt7612uTsfApiSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u/include)

    add_test(NAME mt7612u_tsf_api COMMAND Mt7612uTsfApiSelftest)

    # The async RX ring's completion callback, driven with hand-filled
    # transfers through a test hook: the parse runs under the ring lock, and a
    # parser that counts an invalid PHY under that lock self-deadlocks. The
    # cell fails itself after 2 s; TIMEOUT is the backstop.
    add_executable(Mt7612uRxRingSelftest tests/mt7612u_rx_ring_selftest.cpp)
    target_link_libraries(Mt7612uRxRingSelftest PRIVATE devourer
                          PkgConfig::libusb Threads::Threads)
    target_include_directories(Mt7612uRxRingSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u/include)
    add_test(NAME mt7612u_rx_ring COMMAND Mt7612uRxRingSelftest)
    set_tests_properties(mt7612u_rx_ring PROPERTIES TIMEOUT 10)
endif()

# The MT76x0U RX ring's completion bookkeeping, through the same kind of test
# hook: raw delivery outside the ring lock, empty/error/cancelled accounting,
# and a stranded slot that must touch nothing.
if(DEVOURER_MT76X0U)
    add_executable(Mt76x0uRxRingSelftest tests/mt76x0u_rx_ring_selftest.cpp)
    target_link_libraries(Mt76x0uRxRingSelftest PRIVATE devourer
                          PkgConfig::libusb Threads::Threads)
    target_include_directories(Mt76x0uRxRingSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
    add_test(NAME mt76x0u_rx_ring COMMAND Mt76x0uRxRingSelftest)
    set_tests_properties(mt76x0u_rx_ring PROPERTIES TIMEOUT 10)

    # Firmware image parsing, upload-chunk framing and the MCU register-pair
    # encoding, pinned to mt76x0/usb_mcu.c and mt76x02_usb_mcu.c. Given a
    # directory with mt7610e.bin / mt7610u.bin it also checks the real images;
    # CI has none, so that part reports itself skipped.
    set(DEVOURER_MT76X0U_TEST_FW_DIR "" CACHE PATH
        "Directory with mt7610e.bin / mt7610u.bin for mt76x0u_fw (optional)")
    add_executable(Mt76x0uFwSelftest tests/mt76x0u_fw_selftest.cpp)
    target_link_libraries(Mt76x0uFwSelftest PRIVATE devourer PkgConfig::libusb)
    target_include_directories(Mt76x0uFwSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
    add_test(NAME mt76x0u_fw
             COMMAND Mt76x0uFwSelftest "${DEVOURER_MT76X0U_TEST_FW_DIR}")

    # EFUSE decode (sign-and-magnitude offsets, band masks, wifit3's LNA-gain
    # vectors), the RF patch overrides and generated-table spot values.
    add_executable(Mt76x0uEepromSelftest tests/mt76x0u_eeprom_selftest.cpp)
    target_link_libraries(Mt76x0uEepromSelftest PRIVATE devourer PkgConfig::libusb)
    target_include_directories(Mt76x0uEepromSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
    add_test(NAME mt76x0u_eeprom COMMAND Mt76x0uEepromSelftest)

    # Channel math: every entry of a real hop list, HT40 groups and centers,
    # refusals, radar flag, monitor filter value.
    add_executable(Mt76x0uChanSelftest tests/mt76x0u_chan_selftest.cpp)
    target_link_libraries(Mt76x0uChanSelftest PRIVATE devourer PkgConfig::libusb)
    target_include_directories(Mt76x0uChanSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
    add_test(NAME mt76x0u_chan COMMAND Mt76x0uChanSelftest)

    # Transfer-log harness: the library driven against a chip model over a
    # pipe (tests/mt76x0u_wire_model.py). Not a test itself; the model's
    # cases below are.
    add_executable(mt76x0u_wire_harness tests/mt76x0u_wire_harness.cpp)
    target_link_libraries(mt76x0u_wire_harness PRIVATE devourer PkgConfig::libusb)
    target_include_directories(mt76x0u_wire_harness PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mt76x0u/include)
endif()

# --- src/sta/: the device-free 802.11 station core -------------------------
# Header-only and pure: no libusb, no device, no IRadio. Every target below is
# standalone (it does not link `devourer`, so it does not inherit that
# target's PUBLIC cxx_std_20) and asks for C++20 itself - the station headers
# use inline variables and nested namespaces, which MSVC rejects below C++17.
#
# The crypto cells need a CryptoOps implementation, and
# tests/openssl_crypto_ops.h is the one complete implementation in the tree;
# the modules themselves link nothing. OpenSSL is optional for the library,
# so those cells are gated on it - loudly. A gated-out test is not "Not Run",
# it is simply never registered, so nothing downstream can notice it missing:
# DEVOURER_REQUIRE_STA_CRYPTO_TESTS=ON turns the warning into a configure
# error, and CI sets it on every job that runs ctest.
option(DEVOURER_REQUIRE_STA_CRYPTO_TESTS
       "Fail configure when OpenSSL is missing and the station crypto selftests would be skipped"
       OFF)
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
    # src/sta/Eapol.h and src/sta/Supplicant.h - the station half of the
    # WPA2-PSK key exchange.
    #
    # It also carries tests/eapol_kernel_vectors.h: the four EAPOL-Key frames
    # hostapd and wpa_supplicant actually exchanged over a virtual rig, with
    # the PTK wpa_supplicant derived and the GTK it installed. That is the
    # only thing in the tree that pins the PRF, the EAPOL MIC and the GTK KDE
    # layout against software that has never read this repository - the
    # fixture authenticator in the same file cannot, because it shares an
    # author with the code it tests. Regenerate with
    # tests/eapol_capture_vectors.sh; checked in, so ctest needs no rig.
    #
    # Two of its cells pin the rules a supplicant is most easily wrong about:
    # a forged EAPOL-Key MIC is rejected, and an equal-counter replayed group
    # rekey installs nothing (it is answered as a retransmission). It also
    # carries the IEEE 802.11i Annex H.4 passphrase-to-PSK known answers.
    add_executable(SupplicantSelftest tests/supplicant_selftest.cpp)
    target_include_directories(SupplicantSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(SupplicantSelftest PRIVATE OpenSSL::Crypto)
    target_compile_features(SupplicantSelftest PRIVATE cxx_std_20)
    add_test(NAME supplicant COMMAND SupplicantSelftest)

    # src/sta/StationSm.h - the association state machine. Its timeouts are
    # assertable at all only because the clock is an argument.
    add_executable(StationSmSelftest tests/station_sm_selftest.cpp)
    target_include_directories(StationSmSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(StationSmSelftest PRIVATE OpenSSL::Crypto)
    target_compile_features(StationSmSelftest PRIVATE cxx_std_20)
    add_test(NAME station_sm COMMAND StationSmSelftest)

    # src/sta/Ccmp.h - the 802.11 CCMP framing. The vectors
    # (tests/ccmp_gen_vectors.py) pin the CIPHER against a third
    # implementation; they do NOT independently pin the framing, because
    # generator and header share one author's reading - a zero CCM nonce
    # Flags octet passes them. See the note atop tests/ccmp_selftest.cpp.
    # tests/ccmp_kernel_vectors.h closes that gap from the other side: frames
    # the LINUX KERNEL encrypted, at all eight TIDs, captured off a virtual
    # two-radio rig by tests/ccmp_capture_vectors.sh. Checked in, so this
    # target stays hardware-free and needs neither hwsim nor root.
    # Also pins the AAD masking rules, the 48-bit PN packing, and the replay
    # gate's `<=` (a `<` there admits a replayed PN, a KRACK-class defect).
    add_executable(CcmpSelftest tests/ccmp_selftest.cpp)
    target_include_directories(CcmpSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(CcmpSelftest PRIVATE OpenSSL::Crypto)
    target_compile_features(CcmpSelftest PRIVATE cxx_std_20)
    add_test(NAME ccmp_framing COMMAND CcmpSelftest)

    # tests/sta_client.cpp - the station client over IRadio + src/sta: scan,
    # join, the WPA2-PSK four-way, CCMP and a TAP data plane. Built under its
    # real name for tests/sta_client_onair.sh; the target name ends in
    # "Selftest" so the `selftests` aggregate collects it, and `--self-test`
    # runs its headless cells before libusb is touched (no adapter, no root).
    # Linux-only: the data plane is a TAP device (<linux/if_tun.h>).
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(StaClientSelftest
            tests/sta_client.cpp
            examples/common/env_config.cpp
            examples/common/usb_select.cpp)
        set_target_properties(StaClientSelftest PROPERTIES OUTPUT_NAME sta_client)
        target_link_libraries(StaClientSelftest PUBLIC devourer
                              PRIVATE OpenSSL::Crypto)
        target_include_directories(StaClientSelftest PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/tests
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/common)
        add_test(NAME sta_client_headless COMMAND StaClientSelftest --self-test)
    endif()
else()
    # Said out loud: without OpenSSL the station's crypto ACCEPTANCE cells are
    # not built, and a green ctest here has run none of them.
    if(DEVOURER_REQUIRE_STA_CRYPTO_TESTS)
        message(FATAL_ERROR "OpenSSL not found, and "
                            "DEVOURER_REQUIRE_STA_CRYPTO_TESTS=ON: the station "
                            "crypto selftests (supplicant, station_sm, "
                            "ccmp_framing, sta_client_headless) cannot be "
                            "built")
    endif()
    message(WARNING "OpenSSL not found: the station crypto selftests "
                    "(supplicant, station_sm, ccmp_framing, "
                    "sta_client_headless) are NOT built on this host")
endif()

# tests/ccmp_vectors.h is GENERATED by tests/ccmp_gen_vectors.py; --check
# regenerates it in memory and byte-compares, so a hand edit or a generator
# change that was not re-run fails here. Skipped (77) where
# python-cryptography is not installed. The kernel-capture headers
# (ccmp_kernel_vectors.h, eapol_kernel_vectors.h) have no such cell: their
# input is a hwsim capture that is not in the tree.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(
        NAME ccmp_vectors_generated
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/ccmp_gen_vectors.py --check
    )
    set_tests_properties(ccmp_vectors_generated PROPERTIES SKIP_RETURN_CODE 77)
endif()

# src/sta/Dot11.h - management/data frame builders and the IE walker. Pure and
# header-only, so this needs neither OpenSSL nor libusb and runs in every CI
# job. Covers the IE walker against truncated and hostile lengths, the
# builders' exact wire bytes, and the 12-bit sequence counter.
add_executable(Dot11Selftest tests/dot11_selftest.cpp)
target_include_directories(Dot11Selftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(Dot11Selftest PRIVATE cxx_std_20)
add_test(NAME dot11_frames COMMAND Dot11Selftest)

# src/sta/BssTable.h - the scan result, and which BSS is worth joining. The
# two cells that matter are select(), which must not offer a BSS this station
# cannot finish a handshake with, and observe(), which must not invent a BSS
# out of a frame that is not a beacon - every management frame shares the
# same 24-byte header, so a deauth handed to parse_beacon reads its reason
# code as part of a timestamp.
add_executable(BssTableSelftest tests/bss_table_selftest.cpp)
target_include_directories(BssTableSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_features(BssTableSelftest PRIVATE cxx_std_20)
add_test(NAME bss_table COMMAND BssTableSelftest)

# The MT7612U station-identity decision and the ownership hand-off
# (src/mt7612u/StationIdentity.h), in the style of
# tests/ack_responder_selftest.cpp. The policy is split from the register I/O
# so it can run here: its failure modes (a failed read that fails open, a
# failed read-back taken for a moved identity) are decisions, not writes, and
# are not visible in a register trace. Hardware coverage is
# `mt7612uprobe staid`. Header-only and pure, so it needs no link against the
# library.
if(DEVOURER_MT7612U)
    add_executable(Mt7612uStationSelftest tests/mt7612u_station_selftest.cpp)
    target_include_directories(Mt7612uStationSelftest PRIVATE
                               ${CMAKE_CURRENT_SOURCE_DIR}/src/mt7612u)
    target_compile_features(Mt7612uStationSelftest PRIVATE cxx_std_20)
    add_test(NAME mt7612u_station_identity COMMAND Mt7612uStationSelftest)
endif()

# Headless guard for the TX quiesce seam (ITransport::quiesce_tx via
# RtlAdapter): the explicit "stop TX and wait it out" call every device makes
# before anything is released. UsbTransport's cancel/drain is validated on
# hardware under ASan — the test header says what it does and does not cover.
add_executable(TxQuiesceSelftest
    tests/tx_quiesce_selftest.cpp
)
target_link_libraries(TxQuiesceSelftest PRIVATE devourer PkgConfig::libusb)

add_test(NAME tx_quiesce_seam COMMAND TxQuiesceSelftest)

# Headless guard for the ACK-responder recipe (src/AckResponder.h): the arm,
# the gate-only clear staying gate-only, and the retarget seam. This test does
# not model silicon or instantiate Rtl8733bDevice; those are covered by the
# RTL8733B-only `disarmed` phase in ack_txreport_matrix.sh. Its legacy `off`
# phase remains a never-armed control.
add_executable(AckResponderSelftest
    tests/ack_responder_selftest.cpp
)
target_link_libraries(AckResponderSelftest PRIVATE devourer PkgConfig::libusb)

add_test(NAME ack_responder_recipe COMMAND AckResponderSelftest)

# Headless guard for the Realtek station arm (src/StationArm.h over the
# AckResponder.h station recipe) - the Jaguar1/2/3 half of
# IRadio::SetStationIdentity: the exact registers armed and restored, every
# refusal writing nothing, and readback catching a write that did not land.
# Built only when a backend that uses it is. Silicon behaviour is on-air only:
# tests/realtek_station_onair.sh.
if(DEVOURER_JAGUAR1 OR DEVOURER_JAGUAR2_8822B OR DEVOURER_JAGUAR2_8821C OR
   DEVOURER_JAGUAR3_8822C OR DEVOURER_JAGUAR3_8822E)
    add_executable(StationArmSelftest tests/station_arm_selftest.cpp)
    target_link_libraries(StationArmSelftest PRIVATE devourer PkgConfig::libusb)
    add_test(NAME station_arm COMMAND StationArmSelftest)
endif()

# Headless guard for the windowed RX-receipt primitives (src/cell/RxReceipt.h):
# TLV round-trip, ring eviction, late accounting, ledger merge idempotence,
# strict-parse rejections. The on-air halves are tests/receipt_verify.py over
# an arq_e2e run.
add_executable(ReceiptSelftest
    tests/receipt_selftest.cpp
)
target_link_libraries(ReceiptSelftest PRIVATE devourer)

add_test(NAME receipt_roundtrip COMMAND ReceiptSelftest)

# Headless guard for the active idle-noise-floor math (src/NoiseFloorMath.h): the
# phydm sign/pwdb helpers the Jaguar1 0x0FA0 debug-port measurement uses. Pure
# math, header-only.
add_executable(NoiseFloorMathSelftest tests/noise_floor_math_selftest.cpp)
target_include_directories(NoiseFloorMathSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Standalone like NhmEnvMathSelftest below: the header's absolute NHM table is
# an inline constexpr variable, which MSVC rejects below /std:c++17.
target_compile_features(NoiseFloorMathSelftest PRIVATE cxx_std_20)

add_test(NAME noise_floor_math COMMAND NoiseFloorMathSelftest)

# Headless guard for src/BulkOutTimeout.h: under
# DeviceConfig::Tx::no_cancel_multipkt a multi-packet bulk-OUT data send gets
# no timeout (a cancel mid-transfer lets another sender's queued bytes splice
# into the packet and wedges the Realtek TXDMA). Pure, header-only.
add_executable(BulkOutTimeoutSelftest tests/bulk_out_timeout_selftest.cpp)
target_include_directories(BulkOutTimeoutSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_test(NAME bulk_out_timeout COMMAND BulkOutTimeoutSelftest)

# Headless guard for the NHM utility reduction (src/NhmEnvMath.h): bucket
# weights, the rounded ratio helper shared with CLM, and the noise-floor-cluster
# exclusion that makes nhm_env_ratio usable where the naive ratio rails. Pure
# math, header-only.
add_executable(NhmEnvMathSelftest tests/nhm_env_math_selftest.cpp)
target_include_directories(NhmEnvMathSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Standalone (does not link `devourer`, so it does not inherit that target's
# PUBLIC cxx_std_20) and the header uses inline constexpr variables, which MSVC
# rejects below /std:c++17.
target_compile_features(NhmEnvMathSelftest PRIVATE cxx_std_20)

add_test(NAME nhm_env_math COMMAND NhmEnvMathSelftest)

# Headless guard for the busy-NHM register composers (src/jaguar3/NhmBusyMath.h)
# and the absolute threshold table they program (src/NoiseFloorMath.h).
add_executable(NhmBusySelftest tests/nhm_busy_selftest.cpp)
target_link_libraries(NhmBusySelftest PRIVATE devourer)
add_test(NAME nhm_busy_math COMMAND NhmBusySelftest)

# Headless guard for the vendor-neutral ChannelBusy conversions (src/RxSense.h):
# the Realtek RxEnergy reduction and the MediaTek channel-timer ratio. Pure
# arithmetic, header-only. The load-bearing case is the refusal — a counter that
# was never armed must report NO reading, never 0% busy.
add_executable(ChannelBusySelftest tests/channel_busy_selftest.cpp)
target_include_directories(ChannelBusySelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(ChannelBusySelftest PRIVATE cxx_std_20)

add_test(NAME channel_busy_math COMMAND ChannelBusySelftest)

# Headless guard for the CLM busy-window state machine (src/BusyWindow.h) with
# mocked register access — the clamp, the CLM-only arm sequence (NHM's half of
# the shared period dword must not move), the period-bounded ratio, and every
# way a window stops describing the caller's dwell. Those refusals are the
# point: on the 11AC map a spoiled window reads 3-4 points high, which no
# consumer can tell from a real channel.
add_executable(BusyWindowSelftest tests/busy_window_selftest.cpp)
target_include_directories(BusyWindowSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(BusyWindowSelftest PRIVATE cxx_std_20)

add_test(NAME busy_window_state COMMAND BusyWindowSelftest)

# The IGI write a changed wide-TX floor implies (src/jaguar3/IgiFloor.h).
add_executable(IgiFloorSelftest tests/igi_floor_selftest.cpp)
target_include_directories(IgiFloorSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(IgiFloorSelftest PRIVATE cxx_std_20)

add_test(NAME igi_floor COMMAND IgiFloorSelftest)

# Headless round-trip guard for the 802.11ax HE TX radiotap path
# (src/RadiotapBuilder.cpp build_he + the shared Radiotap.c field-23 size entry
# + src/ieee80211_radiotap.h HE masks): parse an HE spec -> build -> iterate ->
# decode, mirroring the Kestrel send_packet HE parser. Generation-neutral core.
add_executable(HeRadiotapSelftest
    tests/he_radiotap_selftest.cpp
)
target_link_libraries(HeRadiotapSelftest PRIVATE devourer)
target_include_directories(HeRadiotapSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_test(NAME he_radiotap COMMAND HeRadiotapSelftest)

# Headless guard for the radiotap TX_FLAGS NOACK choice - the flag that
# decides whether a unicast frame is retried (MT7612U: NOACK disables the
# hardware retry). Every builder layout, default and both explicit settings.
add_executable(RadiotapNoackSelftest
    tests/radiotap_noack_selftest.cpp
)
target_link_libraries(RadiotapNoackSelftest PRIVATE devourer)
target_include_directories(RadiotapNoackSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME radiotap_noack COMMAND RadiotapNoackSelftest)

# Headless guard for TxMode::no_agg's wire form - the devourer-private
# TX_FLAGS bit that keeps a frame out of an A-MPDU (RadiotapTxFlags.h). Every
# builder layout, NOACK both ways, and the /NOAGG parse token.
add_executable(RadiotapNoaggSelftest
    tests/radiotap_noagg_selftest.cpp
)
target_link_libraries(RadiotapNoaggSelftest PRIVATE devourer)
target_include_directories(RadiotapNoaggSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME radiotap_noagg COMMAND RadiotapNoaggSelftest)

# Headless round-trip guard for the 802.11ax Trigger frame path (src/TriggerTwt.h
# build_basic_trigger + he_ru_alloc, src/TriggerParse.h parse_trigger): build ->
# parse a Basic Trigger, RU-allocation golden vectors. Generation-neutral (the
# fw F2P encoders are guarded separately below); the on-air half (witness decode
# of an fw-aired trigger) is tier-A validation.
add_executable(TriggerParseSelftest tests/trigger_parse_selftest.cpp)
target_compile_features(TriggerParseSelftest PRIVATE cxx_std_20)
target_include_directories(TriggerParseSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME trigger_parse COMMAND TriggerParseSelftest)

# Headless guard for the Kestrel (11ax) RX descriptor parser
# (src/kestrel/FrameParserKestrel.h): rxd field extraction + aggregate walk
# (on-air decode is hardware-validated out-of-band). Compiled only when a
# Kestrel variant is built (the header is under a compiled group).
if(DEVOURER_KESTREL)
    add_executable(KestrelRxParseSelftest tests/kestrel_rxparse_selftest.cpp)
    target_link_libraries(KestrelRxParseSelftest PRIVATE devourer)
    target_include_directories(KestrelRxParseSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME kestrel_rxparse COMMAND KestrelRxParseSelftest)

    add_executable(KestrelTxReportSelftest tests/kestrel_txreport_selftest.cpp)
    target_link_libraries(KestrelTxReportSelftest PRIVATE devourer)
    target_include_directories(KestrelTxReportSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME kestrel_txreport COMMAND KestrelTxReportSelftest)

    # Golden-bytes guard for the trigger-UL + TWT H2C content encoders
    # (src/kestrel/SchedEncode.h): each config's emitted LE dwords vs the
    # hand-computed vendor SET_WORD layout (F2P v0/v1, TWT, UL_FIXINFO).
    add_executable(KestrelSchedSelftest tests/kestrel_sched_selftest.cpp)
    target_compile_features(KestrelSchedSelftest PRIVATE cxx_std_20)
    target_include_directories(KestrelSchedSelftest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME kestrel_sched COMMAND KestrelSchedSelftest)
endif()

add_executable(RadiotapTxFlagsSelftest tests/radiotap_txflags_selftest.cpp)
target_compile_features(RadiotapTxFlagsSelftest PRIVATE cxx_std_20)
target_link_libraries(RadiotapTxFlagsSelftest PRIVATE devourer)
add_test(NAME radiotap_txflags COMMAND RadiotapTxFlagsSelftest)

# Headless guard for the burst-TDMA example's pure logic (examples/tdma/tdma.h):
# the TsfClock host<->TSF least-squares fit, the frame-tag round-trip, and the
# schedule phase math. No hardware — the tsf_probe / tsf_tdoa_probe /
# tdma_tsf_test harnesses that need real adapters stay manual (out-of-band).
add_executable(TdmaTsfSelftest
    tests/tdma_tsf_selftest.cpp
)
target_link_libraries(TdmaTsfSelftest PRIVATE devourer)
target_include_directories(TdmaTsfSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/tdma)

add_test(NAME tdma_tsf_math COMMAND TdmaTsfSelftest)

# Headless guard for the timesync example's pure logic (examples/timesync/
# timesync.h): the LinFit master<->local fit (ppm recovery + prediction), the
# inter-slave agreement bound, and the 32->64-bit TSF Recon wrap. No hardware —
# the master/slave demo that needs real adapters stays manual (out-of-band).
add_executable(TimesyncSelftest
    tests/timesync_selftest.cpp
)
target_link_libraries(TimesyncSelftest PRIVATE devourer)
target_include_directories(TimesyncSelftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/common
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/tdma
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/timesync)

add_test(NAME timesync_math COMMAND TimesyncSelftest)

# Headless guard for the JSONL event emitter (src/Event.h) — the machine
# event stream every test script parses (docs/logging.md): first-field
# serialization guarantee, escaping, spill + truncation paths.
add_executable(LogEventSelftest
    tests/log_event_selftest.cpp
)
target_link_libraries(LogEventSelftest PRIVATE devourer)

add_test(NAME log_event_json COMMAND LogEventSelftest)

# Headless guard for the sweep/hop bin-list grammar (src/SweepSpec.h) — the
# channel-list / channel-range / MHz-range parsing behind DEVOURER_RX_SWEEP and
# DEVOURER_HOP_CHANNELS, so a grammar regression fails `ctest` instead of only
# surfacing on a radio.
add_executable(SweepSpecSelftest
    tests/sweep_spec_selftest.cpp
)
target_link_libraries(SweepSpecSelftest PRIVATE devourer)

add_test(NAME sweep_spec_math COMMAND SweepSpecSelftest)

add_executable(HopScheduleSelftest tests/hop_schedule_selftest.cpp)
target_link_libraries(HopScheduleSelftest PRIVATE devourer)
add_test(NAME hop_schedule_math COMMAND HopScheduleSelftest)

# Adaptive-hopset gates (src/hopset/): schedule derivation KATs + exact-once
# masked coverage + stateless direct join; wire codec known-answer bytes, MAC
# tamper/truncation sweeps, and replay rules; the authority/follower pure
# machines through a lossy LinkSim failure matrix; and the process-level
# synchronized-activation / missed-commit-recovery run.
add_executable(HopsetScheduleSelftest tests/hopset_schedule_selftest.cpp)
target_link_libraries(HopsetScheduleSelftest PRIVATE devourer)
add_test(NAME hopset_schedule_math COMMAND HopsetScheduleSelftest)

add_executable(HopsetWireSelftest tests/hopset_wire_selftest.cpp)
target_link_libraries(HopsetWireSelftest PRIVATE devourer)
add_test(NAME hopset_wire_kat COMMAND HopsetWireSelftest)

# Headless guard for src/StreamTelemetry.h (the addr3 per-frame field + the
# timing marker IE): known-answer bytes, version rejection, TSF unwrap, latency.
add_executable(StreamTelemetrySelftest tests/stream_telemetry_selftest.cpp)
target_link_libraries(StreamTelemetrySelftest PRIVATE devourer)
add_test(NAME stream_telemetry_kat COMMAND StreamTelemetrySelftest)

add_executable(HopsetProtoSelftest tests/hopset_proto_selftest.cpp)
target_link_libraries(HopsetProtoSelftest PRIVATE devourer)
add_test(NAME hopset_proto_matrix COMMAND HopsetProtoSelftest)

add_executable(HopsetActivationSelftest tests/hopset_activation_selftest.cpp)
target_link_libraries(HopsetActivationSelftest PRIVATE devourer)
add_test(NAME hopset_activation_sync COMMAND HopsetActivationSelftest)

# Receiver-driven exclusion gates: keyed recovery-probe placement (KATs +
# one-probe-per-window + inertness), the pure exclusion/restoration policy
# over its threshold / hysteresis / anti-herding matrix, and the end-to-end
# policy -> proposal -> commit -> activation -> probe -> restoration arc.
add_executable(HopsetProbeSelftest tests/hopset_probe_selftest.cpp)
target_link_libraries(HopsetProbeSelftest PRIVATE devourer)
add_test(NAME hopset_probe_placement COMMAND HopsetProbeSelftest)

add_executable(HopsetPolicySelftest tests/hopset_policy_selftest.cpp)
target_link_libraries(HopsetPolicySelftest PRIVATE devourer)
add_test(NAME hopset_policy_matrix COMMAND HopsetPolicySelftest)

add_executable(HopsetAdaptiveE2eSelftest tests/hopset_adaptive_e2e_selftest.cpp)
target_link_libraries(HopsetAdaptiveE2eSelftest PRIVATE devourer)
add_test(NAME hopset_adaptive_e2e COMMAND HopsetAdaptiveE2eSelftest)

# Transmitter-side sensing gates: the evidence classifier (admission, the
# stricter thresholds, sensor-absent and pre/post separation, anti-herding
# floors) and the endpoint-fusion policy (the veto's scope, failsafe gating,
# mode precedence, conflict surfacing).
add_executable(HopsetSenseSelftest tests/hopset_sense_selftest.cpp)
target_link_libraries(HopsetSenseSelftest PRIVATE devourer)
add_test(NAME hopset_sense_matrix COMMAND HopsetSenseSelftest)

add_executable(HopsetFusionSelftest tests/hopset_fusion_selftest.cpp)
target_link_libraries(HopsetFusionSelftest PRIVATE devourer)
add_test(NAME hopset_fusion_policy COMMAND HopsetFusionSelftest)

# Headless guard for the TX-power offset quantization (src/TxPower.h) — the
# qdB->index-step rounding/clamping behind SetTxPowerOffsetQdb, so a rounding
# regression fails `ctest` instead of only surfacing as a wrong on-air level.
add_executable(TxPowerQuantSelftest
    tests/txpower_quant_selftest.cpp
)
target_link_libraries(TxPowerQuantSelftest PRIVATE devourer)

add_test(NAME txpower_quant_math COMMAND TxPowerQuantSelftest)

# Headless guard for the per-rate TX-power diff packing (src/TxPower.h) — the
# pack_rate_diff_word helper used to format 0x3a00-table entries, so a packing
# regression fails `ctest` instead of only surfacing as wrong per-rate TXAGC.
add_executable(RateDiffsSelftest
    tests/rate_diffs_selftest.cpp
)
target_link_libraries(RateDiffsSelftest PRIVATE devourer)

add_test(NAME rate_diffs COMMAND RateDiffsSelftest)

# Headless guard for the link-health classifier (src/LinkHealth.h) — the
# sensor-tuple -> verdict mapping behind <devourer-linkhealth>, with cases
# drawn from real on-air data (the saturation-knee + AWGN-interference sweeps).
# A misclassification fails `ctest` instead of only surfacing as bad advice.
add_executable(LinkHealthSelftest
    tests/link_health_selftest.cpp
)
target_link_libraries(LinkHealthSelftest PRIVATE devourer)

add_test(NAME link_health_classify COMMAND LinkHealthSelftest)

# Headless guard for the adapter-health classifier + EFUSE-stability probe
# loop (src/AdapterHealth.h) — the verdict mapping behind examples/doctor,
# with cases encoding the verdicts measured on a real dying unit vs its
# healthy twin (#205). A misgrade fails `ctest` instead of only surfacing as
# a wrong retire-or-keep call.
add_executable(AdapterHealthSelftest
    tests/adapter_health_selftest.cpp
)
target_link_libraries(AdapterHealthSelftest PRIVATE devourer)

add_test(NAME adapter_health_classify COMMAND AdapterHealthSelftest)

# Headless guard for the RX link-quality feed (src/RxQuality.h) — the aggregate
# math + passive noise-floor formula + verdict fuse behind GetRxQuality().
add_executable(RxQualitySelftest
    tests/rx_quality_selftest.cpp
)
target_link_libraries(RxQualitySelftest PRIVATE devourer)

add_test(NAME rx_quality_derive COMMAND RxQualitySelftest)

# Headless guard for the TX-capability derivation (src/TxCaps.h) — the
# STBC-needs-2-chains rule the send_packet 1T1R guard relies on.
add_executable(TxCapsSelftest
    tests/tx_caps_selftest.cpp
)
target_link_libraries(TxCapsSelftest PRIVATE devourer)

add_test(NAME tx_caps_derive COMMAND TxCapsSelftest)

# Headless guard for the adapter-capabilities API pure logic (src/AdapterCaps.h
# bw mask / gen names, the ActiveRxPaths classifier + accumulator in
# src/RxQuality.h, and the extended freq<->chan mapping in src/ChannelFreq.h).
add_executable(AdapterCapsSelftest
    tests/adapter_caps_selftest.cpp
)
target_link_libraries(AdapterCapsSelftest PRIVATE devourer)

add_test(NAME adapter_caps_derive COMMAND AdapterCapsSelftest)

if(DEVOURER_8733B)
    add_executable(Rtl8733bEfuseSelftest
        tests/rtl8733b_efuse_selftest.cpp
    )
    target_link_libraries(Rtl8733bEfuseSelftest PRIVATE devourer)
    add_test(NAME rtl8733b_efuse_parse COMMAND Rtl8733bEfuseSelftest)

    add_executable(Rtl8733bPhyTableSelftest
        tests/rtl8733b_phy_table_selftest.cpp
    )
    target_link_libraries(Rtl8733bPhyTableSelftest PRIVATE devourer)
    add_test(NAME rtl8733b_phy_tables COMMAND Rtl8733bPhyTableSelftest)

    add_executable(Rtl8733bRxParseSelftest
        tests/rtl8733b_rx_parse_selftest.cpp
    )
    target_link_libraries(Rtl8733bRxParseSelftest PRIVATE devourer)
    add_test(NAME rtl8733b_rx_parse COMMAND Rtl8733bRxParseSelftest)

    add_executable(Rtl8733bTxDescSelftest
        tests/rtl8733b_tx_desc_selftest.cpp
    )
    target_link_libraries(Rtl8733bTxDescSelftest PRIVATE devourer)
    add_test(NAME rtl8733b_tx_desc COMMAND Rtl8733bTxDescSelftest)

    add_executable(Rtl8733bTxPwrSelftest
        tests/rtl8733b_txpwr_selftest.cpp
    )
    target_link_libraries(Rtl8733bTxPwrSelftest PRIVATE devourer)
    add_test(NAME rtl8733b_txpwr COMMAND Rtl8733bTxPwrSelftest)
endif()

# Headless guard for the per-UE RX attribution seed (src/cell/UeRxAttribution.h)
# — TA extraction over the addr2-carrying frame types, the per-TA windowed
# aggregate folding, drain semantics, and the bounded-table eviction accounting
# the M1 UeRegistry will build on.
add_executable(UeRxAttributionSelftest
    tests/ue_rx_attribution_selftest.cpp
)
target_link_libraries(UeRxAttributionSelftest PRIVATE devourer)

add_test(NAME ue_rx_attribution_derive COMMAND UeRxAttributionSelftest)

# Headless guard for the M1 cell core (src/cell/SlotGrid.h, GrantMap.h):
# airtime + slot budget, fixed-grid phase math, grant-map IE round trip and
# rejects, the receiver's epoch / effective-superframe rules.
add_executable(CellSelftest
    tests/cell_selftest.cpp
)
target_link_libraries(CellSelftest PRIVATE devourer)
add_test(NAME cell_core COMMAND CellSelftest)

# Headless guard for the M4 cell core (src/cell/TsfDiscipline.h,
# SyncHealth.h): the discipline loop against a simulated radio + PHC (true
# on-air TBTT phase), its bracket filter / write-failure re-anchor / ledger
# axis, and the lock / degrade / lose / recover rules.
add_executable(CellM4Selftest
    tests/cell_m4_selftest.cpp
)
target_link_libraries(CellM4Selftest PRIVATE devourer)
add_test(NAME cell_m4 COMMAND CellM4Selftest)

# Headless guard for the M5 cell core (src/cell/Coord.h, F1.h): the CU's
# coordination planner on the rig layout and random scenarios, the F1
# messages (round trips, tags, malformed input) and the DU's failure model.
add_executable(CellM5Selftest
    tests/cell_m5_selftest.cpp
)
target_link_libraries(CellM5Selftest PRIVATE devourer)
add_test(NAME cell_m5 COMMAND CellM5Selftest)

# Headless guard for the M6 cell core (src/cell/Handover.h): the L3
# measurement filter, the A3 (CHO) trigger with hysteresis / time-to-trigger /
# dwell (a noisy cell-edge crossing: raw RSSI ping-pongs, filtered A3 moves
# once), DAPS sequence dedup, and the F1 v2 measurement fields.
add_executable(CellM6Selftest
    tests/cell_m6_selftest.cpp
)
target_link_libraries(CellM6Selftest PRIVATE devourer)
add_test(NAME cell_m6 COMMAND CellM6Selftest)

# Headless guard for the M1 cell node's pure logic (examples/cell/cell.h).
add_executable(CellNodeSelftest
    tests/cell_node_selftest.cpp
)
target_link_libraries(CellNodeSelftest PRIVATE devourer)
target_include_directories(CellNodeSelftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/cell)
add_test(NAME cell_node COMMAND CellNodeSelftest)

# cell — the M1 (#255) reference DU / UE / witness node (examples/cell/main.cpp).
# POSIX bench tool like the M0 probes (radio_open.h), so not on Windows.
if(NOT WIN32)
    add_executable(cell
        examples/cell/main.cpp
        examples/common/env_config.cpp
    )
    target_link_libraries(cell PUBLIC devourer)
    target_include_directories(cell PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/examples/common
        ${CMAKE_CURRENT_SOURCE_DIR}/examples/cell)
    # CELL_PSK authenticates the cell with HMAC-SHA1 — the scheduling-frame
    # tags (cell.h CellMac) and the M3 RACH (src/cell/Rach.h) both take the
    # primitive injected. Without OpenSSL the cell runs unauthenticated and
    # cannot RACH.
    if(OpenSSL_FOUND)
        target_link_libraries(cell PRIVATE OpenSSL::Crypto)
        target_compile_definitions(cell PRIVATE DEVOURER_CELL_OPENSSL=1)
    endif()
endif()

# ran-controller — the M5 (#259) CU (tools/ran-controller/main.cpp): F1
# reports in, src/cell/Coord.h plans, schedules out. Header-only on the
# library side: it never opens a radio, so it builds without libusb on a
# controller host. POSIX sockets, so not on Windows.
if(NOT WIN32)
    add_executable(ran-controller tools/ran-controller/main.cpp)
    target_include_directories(ran-controller PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(ran-controller PRIVATE cxx_std_20)
    if(OpenSSL_FOUND)
        target_link_libraries(ran-controller PRIVATE OpenSSL::Crypto)
        target_compile_definitions(ran-controller PRIVATE DEVOURER_CELL_OPENSSL=1)
    endif()
endif()

# Headless guard for the M2 cell core (src/cell/Harq.h, LinkAdapt.h): HARQ
# receiver dedup/window, sender ACK/NACK/timeout/attempt limit/span, a lossy-
# channel HARQ-vs-baseline simulation, and the link-adaptation rate rules.
add_executable(CellM2Selftest
    tests/cell_m2_selftest.cpp
)
target_link_libraries(CellM2Selftest PRIVATE devourer)
add_test(NAME cell_m2 COMMAND CellM2Selftest)

# Headless guard for the M3 cell core (src/cell/Rach.h, UeRegistry.h): the
# pool, the msgA/msgB formats and their auth/freshness rejects, duplicates,
# exhaustion, the client's backoff rules, and a multi-UE contention run.
add_executable(CellM3Selftest
    tests/cell_m3_selftest.cpp
)
target_link_libraries(CellM3Selftest PRIVATE devourer)
add_test(NAME cell_m3 COMMAND CellM3Selftest)

# Headless guard for the TsfSync one-way time-distribution fit (src/TsfSync.h):
# skew/offset recovery from beacon {egress, arrival} TSF pairs, clock
# translation, the local 32-bit TSF wrap, and the Packet::TxEgressTsf pick.
add_executable(TsfSyncSelftest
    tests/tsf_sync_selftest.cpp
)
target_link_libraries(TsfSyncSelftest PRIVATE devourer)

add_test(NAME tsf_sync_math COMMAND TsfSyncSelftest)

# Headless guard for the Jaguar2 per-packet TX-power quantizer
# (jaguar2::txpkt_pwr_step_for_db) — dB delta -> the descriptor TXPWR_OFSET LUT
# step. Gated on Jaguar2 being built (the header is behind DEVOURER_HAVE_JAGUAR2).
if(DEVOURER_JAGUAR2_8822B OR DEVOURER_JAGUAR2_8821C)
    add_executable(TxPktPwrSelftest
        tests/txpkt_pwr_selftest.cpp
    )
    target_link_libraries(TxPktPwrSelftest PRIVATE devourer)
    target_include_directories(TxPktPwrSelftest PRIVATE src)
    add_test(NAME txpkt_pwr_quant COMMAND TxPktPwrSelftest)
endif()

# Headless guard for the Jaguar3 per-packet power-bank planner (the
# TxPktPwrBanks.h LRU/encode policy) + the descriptor bit positions of
# TXPWR_OFSET_TYPE (8822C, incl. the bit30 ANTSEL_EN_V1 hazard) and the 8814A
# TX_POWER_OFFSET. The planner header is HAL-agnostic; the descriptor parts
# self-gate on the DEVOURER_HAVE_JAGUAR1/3 defines the library exports.
add_executable(TxPktBankSelftest
    tests/txpkt_bank_selftest.cpp
)
target_link_libraries(TxPktBankSelftest PRIVATE devourer)
target_include_directories(TxPktBankSelftest PRIVATE src)
add_test(NAME txpkt_bank_policy COMMAND TxPktBankSelftest)

# Headless guard for the Jaguar2/Jaguar3 RX PHY-status gate: the descriptor
# PHYST bit (DW0 bit 26) that keeps A-MPDU subframes' reserved-but-unwritten
# drvinfo bytes out of the RF EMAs, plus the PhyStsFill tier each parser
# returns (which fields it actually filled). Both parsers are header-only and
# self-contained, so the test builds whenever either generation is selected.
if(DEVOURER_JAGUAR3 OR DEVOURER_JAGUAR2_8822B OR DEVOURER_JAGUAR2_8821C)
    add_executable(RxPhystSelftest tests/rx_physt_selftest.cpp)
    target_link_libraries(RxPhystSelftest PRIVATE devourer)
    target_include_directories(RxPhystSelftest PRIVATE src)
    add_test(NAME rx_physt_bit COMMAND RxPhystSelftest)
endif()

# Headless guard for the USB TX-aggregation URB packing (src/TxAggPlan.h) —
# block alignment, the never-a-bulk-multiple boundary shim, the OQT
# descs-per-bulk guard, the frame/byte caps — plus the HalMAC descriptor agg
# fields (DMA_TXAGG_NUM placement and PKT_OFFSET checksum coverage; those
# parts self-gate on the DEVOURER_HAVE_JAGUAR2/3 defines the library exports).
add_executable(TxAggSelftest
    tests/txagg_selftest.cpp
)
target_link_libraries(TxAggSelftest PRIVATE devourer)
target_include_directories(TxAggSelftest PRIVATE src)
add_test(NAME txagg_pack COMMAND TxAggSelftest)

# Headless guard for the ReadPacketBuffer window bound (src/PktBufWindow.h,
# generation-neutral) and the Jaguar3 QSEL -> bulk-OUT map (incl. the
# <3-endpoint fallback to endpoint 0, src/jaguar3/TxQueueMap.h). Built on
# every configuration like TxAggSelftest: it links `devourer` only for the
# DEVOURER_HAVE_* defines, and its Jaguar3 cases self-gate on
# DEVOURER_HAVE_JAGUAR3.
add_executable(TxQueueSelftest tests/txqueue_selftest.cpp)
target_link_libraries(TxQueueSelftest PRIVATE devourer)
target_include_directories(TxQueueSelftest PRIVATE src)
add_test(NAME txqueue_map COMMAND TxQueueSelftest)

# Headless guard for the monitor RX filter knobs (src/RxFilter.h): the RCR
# and RXFLTMAP1 values drop_ctrl / own_addr_only produce, and that the
# defaults leave both as the monitor setups always wrote them.
add_executable(RxFilterSelftest tests/rx_filter_selftest.cpp)
target_link_libraries(RxFilterSelftest PRIVATE devourer)
target_include_directories(RxFilterSelftest PRIVATE src)
add_test(NAME rx_filter COMMAND RxFilterSelftest)

# Headless guard for the AC-queue register arithmetic (src/AcTxQueue.h) behind
# DeviceConfig::Tx::be_fast_retry / ac_lifetime_us.
add_executable(AcTxQueueSelftest tests/ac_tx_queue_selftest.cpp)
target_link_libraries(AcTxQueueSelftest PRIVATE devourer PkgConfig::libusb)
target_include_directories(AcTxQueueSelftest PRIVATE src)
add_test(NAME ac_tx_queue COMMAND AcTxQueueSelftest)

# Headless guard for the beamforming-report decoder (src/BfReportDecode.h) — the
# LSB-first Givens-angle unpacking + per-tone variance behind sense. It
# decodes a real captured VHT MU report and checks the angles against an offline
# reference, so a port regression fails `ctest` instead of only on a radio.
add_executable(BfReportDecodeSelftest
    examples/sense/bf_report_decode_selftest.cpp
)
target_link_libraries(BfReportDecodeSelftest PRIVATE devourer)

add_test(NAME bf_report_decode COMMAND BfReportDecodeSelftest)

# Headless guards for the adaptive-channel-migration data model (src/chanmig/):
# ChannelDef grid legality + the scan-plan grammar; the pure dwell scheduler
# (coverage, revisit priority, starvation, round advancement); and the
# evidence-store fold path (counter wrap, staleness, width coverage, mixed
# calibration domains) + the survey.dwell JSONL round-trip + the JsonlLite
# event-line scanner. A regression here surfaces as a silently-wrong channel
# ranking on-air, so it fails `ctest` instead.
add_executable(ChanDefSelftest tests/chan_def_selftest.cpp)
target_link_libraries(ChanDefSelftest PRIVATE devourer)
add_test(NAME chan_def_grid COMMAND ChanDefSelftest)

add_executable(ScanPlanSelftest tests/scan_plan_selftest.cpp)
target_link_libraries(ScanPlanSelftest PRIVATE devourer)
add_test(NAME scan_plan_policy COMMAND ScanPlanSelftest)

add_executable(SurveyAggSelftest tests/survey_agg_selftest.cpp)
target_link_libraries(SurveyAggSelftest PRIVATE devourer)
add_test(NAME survey_aggregate COMMAND SurveyAggSelftest)

# The executor gate (src/sensing/): the dwell phase machine against a scripted
# fake radio and a scripted clock — discard-barrier ordering, the FastRetune
# width-restoration rule after a full-width dwell, counter plausibility at the
# exact ceiling, the read-failure latch, the retune-throw paths, frame
# attribution as configuration, a non-Realtek radio still producing evidence,
# and round/seq bookkeeping against the real ScanScheduler. This loop was demo
# code until now; a regression in it used to be findable only on air.
add_executable(DwellExecSelftest tests/dwell_exec_selftest.cpp)
target_link_libraries(DwellExecSelftest PRIVATE devourer)

add_test(NAME dwell_executor COMMAND DwellExecSelftest)

# The #277 gate: the RecommendEngine's two-leg policy over the issue's ten
# offline scenarios (recommend / hold-healthy / weak!=congestion / saturation
# / broad-degradation / overlap ordering / burst no-flap / stale / cooldown /
# scout-down) plus age/cooldown/tie-break/generation/policy-hash edges.
add_executable(ChanScoreSelftest tests/chan_score_selftest.cpp)
target_link_libraries(ChanScoreSelftest PRIVATE devourer)
add_test(NAME chan_score_policy COMMAND ChanScoreSelftest)

# The #278 wire gate: known-answer bytes + MAC for every migration message,
# the tamper/truncation sweeps, header rejects, the 96-byte bound, and the
# ReplayWindow epoch/generation/nonce rules — so the authenticated control
# protocol's encoding and key derivation can never silently drift.
add_executable(ChanMigWireSelftest tests/chanmig_wire_selftest.cpp)
target_link_libraries(ChanMigWireSelftest PRIVATE devourer)
add_test(NAME chanmig_wire_kat COMMAND ChanMigWireSelftest)

# The #278 convergence gate: the proposer + responder pure state machines
# coupled through a drop/duplicate/reorder/delay LinkSim, driving the failure
# matrix — every row must converge both endpoints to a shared channel in
# {source,target,rescue}, never a lasting split-brain.
add_executable(ChanMigProtoSelftest tests/chanmig_proto_selftest.cpp)
target_link_libraries(ChanMigProtoSelftest PRIVATE devourer)
add_test(NAME chanmig_proto_matrix COMMAND ChanMigProtoSelftest)

# PeerClock: skew recovery + residual-percentile-derived activation guard.
add_executable(ChanMigClockSelftest tests/chanmig_clock_selftest.cpp)
target_link_libraries(ChanMigClockSelftest PRIVATE devourer)
add_test(NAME chanmig_clock_math COMMAND ChanMigClockSelftest)

# The #279 gate: the conservative autonomous-migration policy over the issue's
# 13-scenario matrix (interferer appears/persists/leaves, burst, herding, rank
# alternation, all-degrade, out-of-range, saturation, scout-stall, recover-
# pre-commit, dest-occupied, cap-exhaustion) + mode/operator overrides + the
# determinism guarantee (every scenario decided twice, identically).
add_executable(ChanMigGateSelftest tests/chanmig_gate_selftest.cpp)
target_link_libraries(ChanMigGateSelftest PRIVATE devourer)
add_test(NAME chanmig_gate_policy COMMAND ChanMigGateSelftest)

# ChanMigReplay: replay a recorded gate-input trace through the SHIPPING
# MigGate policy (no re-implementation), for the #279 shadow / metrics runs.
add_executable(ChanMigReplay tests/chanmig_replay_main.cpp)
target_link_libraries(ChanMigReplay PRIVATE devourer)

# Headless guard for the per-tone interference localizer's detection +
# frequency-mapping math (tests/rx_tone_localize.py). Pure Python, no hardware:
# synthetic psi-variance spikes / SNR notches must localize to the right tone
# group. The RF-side capture path is validated out-of-band (tests/rx_tone_localize.sh).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(
        NAME rx_tone_localize_math
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/rx_tone_localize.py --self-test
    )

    # FCS-presence handling in tools/bf_report_decode.py. The C++ trim has the
    # bf_report_decode cell; this covers the Python one, which is where both
    # review-found regressions actually were - a dropped None guard that turned
    # a skippable malformed event into an uncaught TypeError across three
    # tools, and an unconditional trailing-byte reservation in parse_mu_snr.
    add_test(
        NAME bf_report_fcs
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/bf_report_fcs_selftest.py
    )

    # Headless guard for the LA-capture CSI math (tools/la_csi.py): synthetic
    # L-LTF through a known 2-tap channel + CFO + AWGN must locate, correct,
    # and recover |H(k)| with correlation > 0.99. Skips (77) without numpy.
    add_test(
        NAME la_csi_math
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/la_csi.py --selftest
    )
    set_tests_properties(la_csi_math PROPERTIES SKIP_RETURN_CODE 77)

    # Headless guard for the M1 cell KPI analysis (tests/cell_2ue_analyze.py):
    # a synthetic in-slot run passes; a UE uplink moved into the other UE's
    # slot is flagged out-of-slot and as an overlap; a missed uplink counts.
    add_test(
        NAME cell_2ue_analyze
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/cell_2ue_analyze.py --selftest
    )

    # Headless guard for the M5 coordination KPIs (tests/ran_coord_analyze.py):
    # a synthetic planned run passes; the uncoordinated one (a DL on the other
    # cell's beacon) fails on delivery and on witness cross-cell overlaps.
    add_test(
        NAME ran_coord_analyze
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/ran_coord_analyze.py --selftest
    )

    # Headless guard for the 2.4 GHz-VHT waterfall's decode + crossing math
    # (tests/nitroqam_waterfall.py). The DESC_RATE decode is what proves which
    # modulation a frame actually arrived as, and a bench link that tops out
    # below 256-QAM never produces a 256-QAM txhit, a legacy fallback, or a
    # threshold crossing — so those paths need a headless case.
    add_test(
        NAME nitroqam_decode_math
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/nitroqam_waterfall.py --self-test
    )

    # The two MediaTek artifacts that are transcriptions of reference/mt76 —
    # the USB-id gate table and the generated MAC initvals. Both were
    # hand-checked once and then trusted; the id table was wrong the first time
    # (11 of 16 entries, from the host kernel tree rather than the pinned one)
    # and nothing caught it. Both SKIP (77) when the submodule is absent, which
    # is the case in CI: `actions/checkout` here does not fetch submodules, so
    # these are bench cells, not CI cells. Anyone who can regenerate initvals.h
    # can run them.
    add_test(
        NAME mt7612u_usb_ids_vs_mt76
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/mt7612u_usb_ids_vs_mt76.py
    )
    set_tests_properties(mt7612u_usb_ids_vs_mt76 PROPERTIES SKIP_RETURN_CODE 77)

    add_test(
        NAME mt7612u_initvals_generated
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/extract_mt7612u_tables.py --check
    )
    set_tests_properties(mt7612u_initvals_generated PROPERTIES SKIP_RETURN_CODE 77)

    add_test(
        NAME mt76x0u_usb_ids_vs_mt76
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/mt76x0u_usb_ids_vs_mt76.py
    )
    set_tests_properties(mt76x0u_usb_ids_vs_mt76 PROPERTIES SKIP_RETURN_CODE 77)

    add_test(
        NAME mt76x0u_initvals_generated
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/extract_mt76x0u_tables.py --check
    )
    set_tests_properties(mt76x0u_initvals_generated PROPERTIES SKIP_RETURN_CODE 77)

    # The library's USB transfer sequence against a scripted MT7610U: cold
    # boot (upload, Q_SELECT first, chunk placement, per-band calibration),
    # warm (running firmware kept) and forced (reset + re-upload). Uses a
    # synthetic firmware image, so it needs nothing from linux-firmware.
    if(DEVOURER_MT76X0U)
        add_test(
            NAME mt76x0u_wire
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/mt76x0u_wire_model.py
                    $<TARGET_FILE:mt76x0u_wire_harness>
        )
        set_tests_properties(mt76x0u_wire PROPERTIES TIMEOUT 120)
    endif()
endif()

# --- selftest aggregate ----------------------------------------------------
# `cmake --build build --target selftests` builds every headless test binary in
# one go. The mingw CI job builds this instead of a hand-maintained target list:
# it can't build the whole tree (some examples aren't mingw targets), yet `ctest`
# runs every registered test, so a binary missing from the build is a "Not Run"
# failure. Collected by naming convention — every selftest target ends in
# "Selftest" — so a newly-added selftest is picked up automatically and can never
# be silently skipped. Must sit AFTER all *Selftest targets are defined.
add_custom_target(selftests)
get_directory_property(_dvr_targets BUILDSYSTEM_TARGETS)
foreach(_dvr_t IN LISTS _dvr_targets)
    if(_dvr_t MATCHES "Selftest$")
        add_dependencies(selftests ${_dvr_t})
    endif()
endforeach()
# Not a selftest itself but the device side of one: the mt76x0u_wire test runs
# tests/mt76x0u_wire_model.py against this binary, so the aggregate must build
# it or that registered test fails on a selftests-only build (the mingw job).
if(TARGET mt76x0u_wire_harness)
    add_dependencies(selftests mt76x0u_wire_harness)
endif()
