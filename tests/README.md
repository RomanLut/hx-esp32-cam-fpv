# Tests

## Unit tests (`tests/unit`)

Host tests for shared air/GS code. Linux or WSL with CMake, Ninja and a C++20 compiler;
they build with AddressSanitizer and UndefinedBehaviorSanitizer. The mode switch tests
also need `libsodium-dev`, `libusb-1.0-0-dev`, `pkg-config` and the submodules
`OpenCV/OpenCV` and `external/PixelPilot`; without them they are left out and the script says so.

```sh
wsl -d Ubuntu -- sh tests/unit/run_host_tests.sh            # all tests
wsl -d Ubuntu -- sh tests/unit/run_host_tests.sh OpenIpcMp4  # name filter
```

| Suite | Covers |
|---|---|
| `test_msp.cpp` | MSP v1/v2 stream parser (resync, jumbo frames, checksums), DisplayPort decoding |
| `test_transport_kind.cpp` | Persisted transport mode ids (round trip, unknown ids), which modes are OpenIPC modes |
| `test_openipc_wfb_frame.cpp` | wfb-ng 802.11 framing: channel ids, FCS handling, foreign/short frames |
| `test_openipc_wfb_link.cpp` | wfb-ng link with real keys and encryption: the camera's FEC as the Statistics show it, before the first session key and after a change (in `gs_mode_switch_tests`) |
| `test_openipc_access_unit.cpp` | H.264/H.265 access unit assembly, keyframes, parameter sets, RTP timestamps, size limit |
| `test_openipc_config.cpp` | OpenIPC settings defaults (including the lens profile and the APFPV access point), range clamping, OSD layout reset |
| `test_openipc_telemetry.cpp` | MSP DisplayPort OSD, MAVLink decoding (battery voltage/current, unknown current hidden, RC/radio RSSI) and virtual OSD layout, protocol detection and MSP -> MAVLink takeover |
| `test_openipc_mp4.cpp` | MP4 recorder and fragmented MP4 reader round trip (real H.265 parameter sets), RTP-timed samples, frame interval per recording, a new file when the stream parameters change (resolution), the end of a recording when the codec changes or the last picture cannot be written, picture size from the SPS (H.264 and H.265), what an H.264 SPS tells about reordered pictures and how the GS changes it for the Raspberry Pi 4, truncated files, header duration patching (boxes too short for their version are left untouched) |
| `test_openipc_playback_pacing.cpp` | MP4 playback: pacing at 1x, faster speeds and pause, single steps, stop |
| `test_playback_speed.cpp` | Playback speed bounds: the speed table, no reverse for MP4, an ended MP4 staying at 0x, errors |
| `test_openipc_camera_control.cpp` | Tunnel TCP client against a scripted camera on its own thread (request/reply, lost SYN, request and reply segments, end at Content-Length, refusal, timeout, cancel); majestic config.json parsing, setting bodies, HTTP requests and replies, Basic auth; the camera password order, wrong and unreachable cases, a change read back, a change the camera ignored; the APFPV firmware's controls (settings each API takes, air_man_ap video modes, the flip page) against a fake camera; the camera's radio settings (STBC, LDPC): saved, in effect after a restart, a lost reply that is no restart, a camera switched off and on, firmware without them |
| `test_compositor_pacer.cpp` | Live video frame skipping: 60/120 fps on a 120 Hz compositor with late latch reports, backlog, jitter, missing timing |
| `test_display_sync.cpp` | Keeping the refresh of the display in step with an analog camera (Radxa, Raspberry Pi 4): from every start phase, a camera that starts again, the range of the display clock, a PAL camera at 50 Hz |
| `test_video_rate.cpp` | The camera's rate for the refresh rate Auto (Linux GS): telling PAL from NTSC, ESP32 and OpenIPC cameras with lost pictures, no reception, a camera that starts again |
| `test_screen_texture_map.cpp` | Placing decoder video on the headset screen without the renderer (direct video): letterbox, stretch, crop, zoom, codec padding rows, Image Flip |
| `test_turned_rows.cpp` | Image Flip without the GPU (Radxa): turning the rows of a picture, for every width |
| `test_nv12_picture.cpp` | Lens correction of OpenIPC pictures on the processor (Raspberry Pi 4): the layouts of the hardware decoders for H.265 (columns) and H.264 (rows), colors, lens correction compared with the formula of the video shader, sharing the work between threads |
| `test_plane_turns.cpp` | OSD and video on the Raspberry Pi display: never both in one refresh, an empty refresh after both had to be sent together, the longest wait of the OSD |
| `test_recordings.cpp` | AVI recordings cut off by a crash: size and frame rate in the header from the first frame on, every whole frame played, files of older versions with the numbers of another recording; a full storage, a failed write, flush or close ends the recording with a report; files of the same second, repeated frames at the end of the index (in `gs_mode_switch_tests`) |
| `test_mode_switch.cpp` | Switching the GS mode, without a camera or a USB adapter: every mode to every other with and without a receiving adapter, many switches in one session, an adapter unplugged before the switch, the saved mode, leaving the Analog mode while a USB transfer is being submitted, the last good analog picture that stays when the camera goes away, on another channel and without the adapter, and is marked as an old one, the high detail with and without USB 3, also when it does not work; a step that hangs ends the run with its name |
| `test_analog.cpp` | Analog video decoder with a computed camera (`analog_signal.cpp`): NTSC and PAL, color, color that stays with a weak signal, a black edge beside a bright picture, noise, the share of good lines when the camera goes away, three seconds of snow without a signal and a clean picture right after it, snow also when the lines had just moved, the same camera known again after the snow, a transmitter whose frequency runs away, black and white that stay right while somebody moves, lost blocks, receiver errors, a camera that changes, height of both fields, stretching to 16:9, brightness, contrast and saturation of the menu, sharp upscaling and sharpness on the processor compared with the formula of the video shader, fine detail told from color by the neighbouring lines at 10 MS/s, rows that are shown before the field is complete, pictures left out when there is no time for them or given up when something else is shown; channel table and receiver gain |
| `test_avatar_statistics.cpp` | Statistics overlay of the Walksnail Avatar mode: text for a good and a weak reception and without an adapter, and its size on a small display |
| `test_analog_statistics.cpp` | Statistics overlay of the Analog mode: text and graphs for a normal reception, without a signal, without color, with a dead antenna, with lost blocks, with a USB or a ground station that is too slow, and without an adapter; their size on a small display; the processor time of a thread, and the time of a picture to the display |
| `test_mode_switch.cpp` (`AnalogSamplesAreRecorded`) | Analog mode: a recording of the raw samples with a video beside it, over a change of the channel, without an adapter, a video of the user that goes on, leaving the mode; the file gives the same picture again |
| `test_mode_switch.cpp` (`AnalogIsRecordedAndPlayed`) | Analog mode, NTSC and PAL, 4:3 and 16:9: record, change the channel, leave the mode, play the file and compare its pictures |
| `test_iq_repair.cpp` | Analog mode: samples that the adapter lost because USB was too slow are found and recomputed, good ones stay |
| `test_spectrum.cpp` | Spectrum mode: bands and keys, passes over a band, signals with their names and channels, an overloaded receiver, recognizing analog video, Avatar, DJI and HDZero; the picture of a computed analog camera, NTSC and PAL, black and white and in color, with a camera whose quartz is off or whose color carrier is weak |
| `test_menu_keyboard.cpp` | On-screen keyboard: column-by-column walk with wrap-around, typing, Aa, Space, Del, OK, length limit, unique keys |

`suites.cmake` adds the OpenIPC and playback suites and the sources they test.

`mode_switch.cmake` builds `test_mode_switch.cpp` as a program of its own
(`gs_mode_switch_tests`): the menu's `switchActiveTransport()` with the Android transport
manager and every transport of the app. Only libusb, Devourer's radios
(`fake_usb_radio.cpp`) and the platform side (`mode_switch_platform.cpp`) are fakes. A fake
radio records register writes after its USB connection was closed: on a real adapter such a
write never returns, which froze the GS when leaving Wi-Fi Channel Scan. Linux uses the same
transports, but its transport manager (USB ports, kernel drivers) is not covered.

## Device tests (`tests/device`)

End-to-end tests of a headset GS (Oculus Go by default) driven through its MCP server
(port 17654) over adb. Node.js only, no packages.

Setup:

- The GS app is installed and running on the headset; adb reaches it (`adb connect`).
- A USB Wi-Fi adapter is attached to the headset.
- An OpenIPC camera runs, with one of two firmwares (`--firmware`):
  - `wfb` (default): it transmits wfb-ng on the GS's OpenIPC channel (link id 7669206,
    the GS's `gs.key` matching the camera's key). The suite uses the "OpenIPC WFB-ng"
    mode.
  - `apfpv`: it runs the apfpv firmware's access point "OpenIPC", made open with
    static addresses by PixelPilot's `tools/apfpv-open-static-cam.sh`. The suite uses
    the "OpenIPC APFPV" mode. `apfpv-adapter` checks video on each available USB
    adapter and Auto. Attach two radios to test the handoff between slots.
    `apfpv-camera-channel` moves the camera's access point to
    channel 157 (165 when it is on 157) and back.

  Tests written for the other firmware are skipped (`--list` shows each test's
  firmware). The camera needs airflow: a hot apfpv camera lowers its bitrate and frame
  rate below what the video tests accept.
- An esp32-cam-fpv air unit transmits on the GS's ESP32 RAW Broadcast channel
  (`raw-video`, `mode-switching`).
- For the telemetry tests (wfb-ng), the PC reaches the camera over Ethernet: the tests
  send MSP and MAVLink to the camera's telemetry `wfb_tx` input (UDP 14551), which
  forwards them to the GS like a flight controller's telemetry.
  `openipc-telemetry-forwarding` checks that this telemetry is forwarded (to the GS
  UART / BLE share) and that bytes queued as GS UART input (`gs_inject_telemetry`)
  are sent to the camera; the GS counters show it (`openipc_telemetry` in the
  snapshot), the camera side is not checked.

Before the first test the runner waits up to 2 minutes for video from each camera the
selected tests need. A camera that does not show up ends the run with exit code 2 and
`CAMERA NOT FOUND: start ...`, without running any test.

```sh
node tests/device/gs_device_tests.js --adb <adb> --serial 192.168.3.28:5555
node tests/device/gs_device_tests.js --firmware apfpv     # camera with apfpv firmware
node tests/device/gs_device_tests.js --list
node tests/device/gs_device_tests.js --only openipc-search,raw-video
node tests/device/gs_device_tests.js --no-camera          # skip the telemetry tests
```

Options: `--camera HOST` (default 192.168.1.10), `--telemetry-port PORT` (14551),
`--package` / `--activity` (default `com.esp32camfpv.gogs` / `.MainActivity`).

The tests change GS state: they switch modes, record a clip into the recordings folder
(it stays there), retune for the search test, restart the app several times, switch the
OpenIPC camera's OSD font and back (checked in `gs.ini` through `run-as`: stored in the
camera's `[openipc_camera_<key>]` section, the GS font unchanged), move an OSD element of
the camera and toggle its OSD (stored for the camera, the `[openipc]` default layout
unchanged), write a wrong
`apfpv_channel` into `gs.ini` with the app stopped (`apfpv-search`), move the APFPV
camera's channel and back, move and hide MAVLink OSD elements and reset
the layout, and run a lens calibration (with no chessboard in view it fails and leaves
the OpenIPC lens profile as it was; with one in view it would replace the profile).

The settings are put back afterwards: the runner copies `gs.ini` aside (`run-as`, so a
debuggable build) before the first test and, after the last one, a failed recovery or
Ctrl+C, stops the app, restores the copy and starts the app again. Mode, channels, OSD
layout, fonts and lens settings are then as before the run. A run that is killed cannot
restore; the next run finds the copy, keeps it and restores it at its end. The suite
does not start while a ground recording runs (its app restarts and mode switches would
end it). Within the run, a test also undoes
its own changes when it fails (lens correction Enabled, OSD font, OSD layout), so the
following tests start from the usual state.

After a failed test the runner cancels a calibration, stops a playback, stops a
recording and closes the menu. If that recovery fails, it is printed under the test's result and the
remaining tests are not run (counted as not run; the run fails).

`--only` rejects names that are not in `--list` and tests for the other `--firmware`,
and a run whose filters select no test fails.

The snapshot (`gs_device.js snap`) includes `calibration` (active, capture requested,
captured frames), `recording` (a ground recording is armed or running), `video` (`openipc_decoded_frames`: pictures output by the live
decoder, restarting at 0 with each decoder; `external_frames_shown`: decoded pictures the
renderer latched and drawn, live or MP4 playback), `openipc_telemetry` (bytes
forwarded camera -> GS, sent and not sent GS -> camera, whether the mode has an uplink),
`openipc_stats` (the rows of the OpenIPC Statistics overlay as name -> value strings:
video format, frame rate, bitrate, packet and uplink counters, APFPV join state; the
tests read video and counters there, the menus only show short status lines),
`openipc_camera_settings` (the OpenIPC camera's video settings: state such as `ready` or
`need_password`, the status message, `api` (`majestic` or `apfpv`), the APFPV
`video_mode` and number of `video_modes`, size, fps, bitrate in kbit/s, codec, flip,
mirror, `records` (camera-side recording on); never the password),
`pending_injected_keys` and
`delivered_injected_keys`. The video tests require both video counters to advance; the
record test requires the recording to start and stop with G, a new Playback entry and
that playback opens that file. RAW video must show completed (received or FEC-restored)
frames in three different stats periods. `openipc-camera-settings` toggles Mirror on the
camera and back (APFPV firmware: Flip Image, and checks the video mode rows);
`openipc-camera-record` switches Record on Camera on and back off (only the setting:
the test camera has no SD card); `openipc-camera-password` (Go app only) takes the password stored for
the camera when Camera Settings loaded, makes every known password wrong in gs.ini,
types the right one on the on-screen keyboard with DOWN/UP/RIGHT, G and R, and puts
the passwords back. `Gs.key()` waits
for each press to reach the menu and sends it again if a focus loss dropped it (switching
to RAW re-enumerates the USB adapter, which restarts the activity).

`gs_device.js` is also a small command line tool for the same MCP server:

```sh
node tests/device/gs_device.js menu                  # title, selection, lines
node tests/device/gs_device.js goto "Ground Station" "Playback"
node tests/device/gs_device.js keys ESCAPE
node tests/device/gs_device.js snap
node tests/device/gs_device.js inject-telemetry fe0900...   # bytes as GS UART input
```

Menu lines are captured only while the menu is drawn, and long pages capture only the
items on screen; `Gs.select()` navigates by the `[*]` marker for that reason.

## Avatar with half the samples (`tests/avatar_fold`)

A recorder, a link with a real VTX and an offline test for receiving the whole video of a Walksnail Avatar VTX over USB 2, with 10 MS/s instead of 20. See [its README](/tests/avatar_fold/README.md).

## Raspberry Pi 4 (`tests/rpi4.md`)

Which modes and settings of the ground station are fast enough on a Raspberry Pi 4, on a 1280x720 and a 1920x1080 screen: [results](/tests/rpi4.md).

## Galaxy S20 FE (`tests/s20fe.md`)

The same for the Android app on a phone: [results](/tests/s20fe.md).
