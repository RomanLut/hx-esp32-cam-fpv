---
name: build-esp32c5
description: Build, rebuild, clean, flash, or package OTA and merged artifacts for the repository's air_firmware_esp32c5 target on Windows. Use for ESP32-C5 PlatformIO compilation, USB Serial/JTAG upload, firmware_ota creation, factory/merged image creation, or troubleshooting Windows command-line-too-long failures in this project.
---

# Build ESP32-C5 Firmware

Build with plain PlatformIO. `scripts/build-esp32c5.ps1` only flashes.

## Build

Run from the repository root, in PowerShell. Git Bash does not work: the ESP-IDF tool installer refuses it.

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run -d air_firmware_esp32c5
```

This needs PlatformIO Core 6.2. The first build downloads about 7 GB of tools into `~/.platformio-c5`.

Never run this target concurrently with any ESP32 firmware build or clean. Do not set `PLATFORMIO_CORE_DIR`: it overrides the `core_dir` of the project.

Do not clean routinely. Add `-t clean` only when CMake regeneration is proven necessary, such as a build-directory/source-path mismatch or missing generated CMake metadata. After a timed-out PlatformIO call, inspect PlatformIO, Python, CMake, Ninja, and RISC-V compiler processes and wait until the original process exits before taking another action.

## Flash

First place the C5 in USB download mode. Enumerate only present ports; never choose a historical/absent COM device.

```powershell
& '.\.codex\skills\build-esp32c5\scripts\build-esp32c5.ps1'
```

The script auto-selects one present Espressif VID `303A` port. If multiple are present, pass `-Port COMx`. If none is present, do not infer that the connected board is missing: the running application intentionally reassigns the USB pins to UART. Require ROM download mode, usually by holding BOOT, tapping RESET, then releasing BOOT.

Flash with direct esptool using `--before no-reset`; PlatformIO's default upload reasserts its own reset sequence after the user has already established download mode. Force UTF-8 Python output because esptool 5.3's Unicode progress bar raises `UnicodeEncodeError` under this machine's CP1251 console before completing the write.

After upload, the helper checks USB state. The native USB COM port disappearing normally means the application booted because the firmware reassigns those pins to UART. If the COM port remains, the helper connects without a stub and requests the C5 watchdog reset:

```powershell
& "$env:USERPROFILE\.platformio-c5\penv\Scripts\python.exe" -m esptool --chip esp32c5 --port COMx --no-stub --before no-reset --after watchdog-reset chip-id
```

Treat disappearance after the watchdog reset as expected application startup. Verify `boot:0x19 (SPI_FAST_FLASH_BOOT)` and ESP-IDF application logs when serial remains available. Do not use the watchdog reset through the flasher stub.

## Package OTA artifacts

After a successful build, run from the repository root, with the version made of `FW_VERSION` (`components/common/packets.h`) and `PACKET_VERSION` (`components/common/fec.h`), joined by a dot:

```powershell
& "$env:USERPROFILE\.platformio-c5\penv\Scripts\python.exe" .github\scripts\package_firmware.py --project air_firmware_esp32c5 --version <FW_VERSION>.<PACKET_VERSION> --output-dir firmware_artifacts\air_firmware_esp32c5
```

GitHub Actions uses the same script. It creates these files:

- `air_firmware_esp32c5_ota.bin`: application-only OTA image.
- `air_firmware_esp32c5_merged.bin`: complete image for offset `0x0`.
- `air_firmware_esp32c5_manifest.json`: ESP Web Tools manifest.
- `air_firmware_esp32c5.zip`: packaged release artifacts.

Report the build/upload outcome and the OTA path and SHA-256. When requested, open Explorer with the OTA file selected.

## Why the project has its own tools folder

- The pioarduino platform of this target deletes other versions of its tools from the shared `~/.platformio`, and builds for ESP8266 or older ESP32 platforms put theirs back. `core_dir = ~/.platformio-c5` in `platformio.ini` keeps them apart.
- ESP-IDF's linker generator repeats the framework directory about 60 times in one command, and Windows `cmd.exe` allows 8,191 characters. A hashed package path once made it 8,654. With `~/.platformio-c5` it is about 6,300. Keep that path short: a `core_dir` inside the project would exceed the limit again.
