# Vendored devourer

Userspace USB Wi-Fi driver used by the Android, Oculus Quest and Oculus Go ground
stations for raw-broadcast and Wi-Fi scan.

- Upstream: https://github.com/OpenIPC/devourer
- Commit: `ae18ffe12653ba88b12427f1c162c457606a4bef` (2026-12-10)
- Imported: `src/`, `hal/`, `LICENSE`, `README.md`, `CMakeLists.txt`, taken with
  `git archive <commit> src hal LICENSE README.md CMakeLists.txt`. Upstream's
  `docs/`, `tests/`, `tools/`, `examples/` and `reference/` are not vendored.

Upstream's own notes (`README.md`, and the `CLAUDE.md` files in `src/` subfolders)
are reference material for that codebase.

## Build

The Android apps build this directory through its own `CMakeLists.txt`
(`components_gs/android_shared/cmake/gs_android_native.cmake`), so the source list
and the `DEVOURER_HAVE_*` defines follow upstream. That file selects the chip
families: everything USB except the receive-only MT76x0U.

The MT7612U backend loads its firmware (`mt7662.bin`, `mt7662_rom_patch.bin`) from
a directory at runtime. The files come from linux-firmware (`mediatek/`, licence
`LICENSES/LICENCE.ralink-a-mediatek-company-firmware`) and live in
`components_gs/android_shared/assets/mt7612u_firmware`; `GsActivityBase` copies
them to the app files dir and passes that path through `DeviceConfig`. The Linux GS
build (`gs/radio/CMakeLists.txt`) copies them to `gs/build/usb/mt7612u_firmware`.

## Local patches

Each is marked `esp32-cam-fpv local patch` in the source. Re-apply them on every
resync, then check whether upstream has fixed the underlying issue.

1. `CMakeLists.txt`: skip the pkg-config lookup when the embedding build already
   defines `PkgConfig::libusb` (the NDK has no pkg-config), and `return()` after the
   library targets when `DEVOURER_LIBRARY_ONLY` is set (examples and tests are not
   vendored).
2. `src/jaguar1/RadioManagementModule.h`: initialise `_currentChannel`,
   `_currentChannelBw`, `current_band_type` and the 40/80 MHz offsets. Uninitialised,
   a replugged RTL8821AU reopened in the same process reused the previous object's
   memory, the stale channel matched the requested one, the RF 0x18 channel write was
   skipped and the adapter stayed on ch42 instead of ch44 (no RX, no TX).
3. Sticky RX stop (`src/IRadio.h` contract, `Init()` and `StartRxLoop()` in
   `src/jaguar1`, `jaguar2`, `jaguar3`, `kestrel`, `mt7612u`, `rtl8733b`): upstream
   clears a `StopRxLoop()` issued before `Init()` / `StartRxLoop()` as stale. On USB
   hot-unplug the GS can stop an adapter right after its RX thread started, before
   that clear; the loop then started anyway and the GS hung in `join()`. Patched so a
   stop is never cleared on entry. The GS never restarts RX on the same device object.
4. `src/UsbTransport.cpp` (`bulk_send`): the per-frame success line is logged at debug
   instead of info. The GS runs devourer's logger at Info, and the OpenIPC uplink
   (adaptive link and tunnel, ~50 frames/s) flooded logcat with one line per frame.
5. `src/IRadio.h` and `start_rx_loop()` of every backend: `RxLoopStarted()` tells when the
   bring-up inside the blocking `Init()` is over. The Wi-Fi channel scan retuned after a
   fixed second instead, in the middle of the RTL8812AU's calibration.
6. `src/DeviceConfig.h` and `src/jaguar3/RadioManagementJaguar3.cpp`:
   `tuning.skip_spur_elimination` keeps the RTL8822E's notch and CSI mask off. The Walksnail
   Avatar mode records the baseband samples, and one of its channels has them (5795 MHz,
   40 MHz wide).

Not carried over from the previous vendored copy (fixed upstream): composite-device
interface selection in `UsbTransport`, and the Jaguar2 RCR `APP_FCS` bit. The old
Jaguar2 firmware-download `LS` descriptor bit was dropped: upstream documents that
the vendor 8822B download descriptor does not set it.
