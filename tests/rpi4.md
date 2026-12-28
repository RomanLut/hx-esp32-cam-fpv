# Ground station on the Raspberry Pi 4: which settings are fast enough

Measured on 2026-12-28 with a Raspberry Pi 4 (Raspberry Pi OS Buster 32 bit from the RubyFPV image, processor at 1000 MHz) and an RTL8812BU adapter on USB 3.

- **good**: at least 95 % of the pictures of the video reach the display. **slow**: fewer.
- The number is the pictures shown per second. *Cores* is the processor time of the whole system; the Raspberry Pi 4 has 4 cores.
- 154 combinations, 107 good and 47 slow, not counting the test with a live OpenIPC camera. The processor stayed below 68 °C and was never throttled.

## Summary

| Setting | Verdict |
|---|---|
| Analog PAL: Normal or High detail, 4:3 or 16:9, upscaling, sharpness, Image Flip, recording | good |
| VR mode | good |
| H.265 up to 1920x1080 at 60 fps, also with lens correction | good |
| H.264 up to 1280x720 at 60 fps or 1920x1080 at 30 fps, also with lens correction | good |
| H.264, 1920x1080 at 60 fps | at the limit: mostly 52 to 58 pictures per second, see below. H.265 is better |
| Live OpenIPC camera, 30 fps | good |
| Live OpenIPC camera, 60 fps | every picture is decoded and recorded, but only 47 to 56 per second are shown: they arrive unevenly, see [below](#openipc-mode-live-camera) |
| Walksnail Avatar VTX, 1080p at 60 fps, with the processor at 1500 MHz | good at 16 Mbit/s: 59 of 60 pictures per second are shown, see [below](#walksnail-avatar-live-vtx) |
| Image stabilization | **slow**, except for 768x576 recordings: it needs the GPU |
| Postprocessing (deblocking, dithering) on the GPU | **slow**: leave it on *CPU*, the default on this board |

The screen size makes a difference only for H.264 with 1920x1080 at 60 fps.

## Analog mode, live PAL camera (50 pictures per second)

Refresh rate *Auto*, which is 50 Hz here. In the *recording* rows the ground station also writes an MP4 file; every file has all 50 pictures per second, also where the display is slow.

| Settings | Screen 1280x720 | Cores | Screen 1920x1080 | Cores |
|---|---|---|---|---|
| High detail, 4:3 | good, 50 | 2.0 | good, 50 | 2.3 |
| High detail, 16:9 | good, 50 | 2.0 | good, 50 | 2.1 |
| Normal detail, 4:3 | good, 50 | 1.2 | good, 50 | 1.0 |
| Normal detail, 16:9 | good, 50 | 1.2 | good, 50 | 1.1 |
| Normal detail, 4:3, Sharp upscaling | good, 50 | 1.8 | good, 50 | 1.6 |
| Normal detail, 16:9, Sharp upscaling | good, 50 | 1.9 | good, 50 | 1.6 |
| Normal detail, 4:3, Sharpness +2 | good, 50 | 1.7 | good, 50 | 1.5 |
| Normal detail, 4:3, Sharp upscaling, Sharpness +2 | good, 50 | 2.0 | good, 50 | 1.8 |
| High detail, 4:3, VR | good, 50 | 2.0 | good, 49 | 2.4 |
| High detail, 16:9, VR | good, 50 | 2.1 | good, 50 | 2.3 |
| Normal detail, 4:3, VR | good, 50 | 1.1 | good, 50 | 1.2 |
| High detail, 4:3, stabilization | **slow**, 13 | 2.8 | **slow**, 12 | 3.0 |
| High detail, 4:3, VR + stabilization | **slow**, 12 | 2.8 | **slow**, 12 | 3.0 |
| High detail, 4:3, recording | good, 50 | 2.5 | good, 50 | 2.7 |
| High detail, 16:9, recording | good, 50 | 2.5 | good, 50 | 2.7 |
| High detail, 4:3, VR, recording | good, 50 | 2.5 | good, 49 | 2.8 |
| Normal detail, 4:3, recording | good, 50 | 1.4 | good, 50 | 1.4 |
| Normal detail, 4:3, Sharp upscaling, recording | good, 50 | 2.1 | good, 50 | 1.9 |
| High detail, 4:3, stabilization, recording | **slow**, 7 | 3.5 | **slow**, 6 | 3.6 |
| High detail, 4:3, Image Flip | good, 50 | 2.0 | good, 49 | 2.3 |
| High detail, 4:3, refresh rate fixed at 60 Hz | good, 50 | 2.1 | good, 50 | 2.3 |

*Upscaling* and *Sharpness* have no effect with High detail. In the first 10 to 15 seconds after the start about 4 % of the pictures are left out, until the display is in step with the camera; the table shows the time after it.

## OpenIPC mode, H.265

Refresh rate 60 Hz. Played from files with 12 Mbit/s: the decoder and the display work as with a live camera, the radio does not. For the radio see [Live camera](#openipc-mode-live-camera).

| Video and settings | Screen 1280x720 | Cores | Screen 1920x1080 | Cores |
|---|---|---|---|---|
| 1280x720, 30 fps, normal | good, 30 | 0.3 | good, 30 | 0.1 |
| 1280x720, 30 fps, VR | good, 30 | 0.4 | good, 30 | 0.4 |
| 1280x720, 30 fps, lens correction | good, 30 | 0.6 | good, 30 | 0.5 |
| 1280x720, 30 fps, VR + lens correction | good, 30 | 0.7 | good, 30 | 0.7 |
| 1280x720, 30 fps, stabilization | **slow**, 28 | 1.7 | **slow**, 27 | 1.7 |
| 1280x720, 30 fps, VR + stabilization | **slow**, 27 | 1.6 | **slow**, 26 | 1.7 |
| 1280x720, 60 fps, normal | good, 60 | 0.3 | good, 58 | 0.1 |
| 1280x720, 60 fps, VR | good, 59 | 0.7 | good, 60 | 0.7 |
| 1280x720, 60 fps, lens correction | good, 59 | 1.1 | good, 59 | 0.8 |
| 1280x720, 60 fps, VR + lens correction | good, 59 | 1.3 | good, 59 | 0.9 |
| 1280x720, 60 fps, stabilization | **slow**, 27 | 2.0 | **slow**, 26 | 2.0 |
| 1280x720, 60 fps, VR + stabilization | **slow**, 26 | 1.9 | **slow**, 26 | 1.9 |
| 1920x1080, 30 fps, normal | good, 30 | 0.2 | good, 30 | 0.1 |
| 1920x1080, 30 fps, VR | good, 30 | 0.7 | good, 30 | 0.7 |
| 1920x1080, 30 fps, lens correction | good, 30 | 0.7 | good, 30 | 1.1 |
| 1920x1080, 30 fps, VR + lens correction | good, 30 | 0.9 | good, 30 | 1.5 |
| 1920x1080, 30 fps, stabilization | **slow**, 12 | 1.9 | **slow**, 12 | 2.0 |
| 1920x1080, 30 fps, VR + stabilization | **slow**, 12 | 1.9 | **slow**, 12 | 1.9 |
| 1920x1080, 60 fps, normal | good, 60 | 0.1 | good, 58 | 0.2 |
| 1920x1080, 60 fps, VR | good, 59 | 1.4 | good, 59 | 1.4 |
| 1920x1080, 60 fps, lens correction | good, 59 | 1.8 | good, 58 | 3.0 |
| 1920x1080, 60 fps, VR + lens correction | good, 59 | 0.9 | good, 60 | 1.4 |
| 1920x1080, 60 fps, stabilization | **slow**, 11 | 2.0 | **slow**, 11 | 2.0 |
| 1920x1080, 60 fps, VR + stabilization | **slow**, 11 | 2.0 | **slow**, 11 | 2.0 |

## OpenIPC mode, H.264

Played like H.265. The video chip decodes it.

| Video and settings | Screen 1280x720 | Cores | Screen 1920x1080 | Cores |
|---|---|---|---|---|
| 1280x720, 30 fps, normal | good, 30 | 0.1 | good, 30 | 0.1 |
| 1280x720, 30 fps, VR | good, 30 | 0.3 | good, 30 | 0.3 |
| 1280x720, 30 fps, lens correction | good, 30 | 0.6 | good, 30 | 0.5 |
| 1280x720, 30 fps, VR + lens correction | good, 30 | 0.3 | good, 30 | 0.5 |
| 1280x720, 30 fps, stabilization | **slow**, 26 | 1.5 | **slow**, 26 | 1.6 |
| 1280x720, 30 fps, VR + stabilization | **slow**, 27 | 1.6 | **slow**, 25 | 1.6 |
| 1280x720, 60 fps, normal | good, 58 | 0.1 | good, 59 | 0.1 |
| 1280x720, 60 fps, VR | good, 58 | 0.3 | good, 58 | 0.7 |
| 1280x720, 60 fps, lens correction | good, 60 | 1.2 | good, 60 | 1.2 |
| 1280x720, 60 fps, VR + lens correction | good, 58 | 0.6 | good, 58 | 0.8 |
| 1280x720, 60 fps, stabilization | **slow**, 24 | 2.0 | **slow**, 22 | 2.0 |
| 1280x720, 60 fps, VR + stabilization | **slow**, 24 | 2.0 | **slow**, 22 | 2.0 |
| 1920x1080, 30 fps, normal | good, 30 | 0.1 | good, 30 | 0.1 |
| 1920x1080, 30 fps, VR | good, 30 | 0.5 | good, 30 | 0.6 |
| 1920x1080, 30 fps, lens correction | good, 30 | 0.6 | good, 30 | 1.3 |
| 1920x1080, 30 fps, VR + lens correction | good, 30 | 0.4 | good, 30 | 0.5 |
| 1920x1080, 30 fps, stabilization | **slow**, 11 | 1.8 | **slow**, 9 | 1.8 |
| 1920x1080, 30 fps, VR + stabilization | **slow**, 10 | 1.7 | **slow**, 9 | 1.8 |
| 1920x1080, 60 fps, normal | good, 58 | 0.1 | **slow**, 36 | 0.1 |
| 1920x1080, 60 fps, VR | **slow**, 54 | 1.6 | **slow**, 53 | 1.8 |
| 1920x1080, 60 fps, lens correction | good, 58 | 1.4 | **slow**, 54 | 2.8 |
| 1920x1080, 60 fps, VR + lens correction | good, 58 | 1.0 | **slow**, 54 | 1.6 |
| 1920x1080, 60 fps, stabilization | **slow**, 8 | 2.3 | **slow**, 8 | 2.4 |
| 1920x1080, 60 fps, VR + stabilization | **slow**, 8 | 2.4 | **slow**, 8 | 2.4 |

1920x1080 at 60 fps: the chip needs longer for a picture than the time between two, and not always the same. In a playback at 60 fps on a 60 Hz screen it is chance how the pictures fall between the refreshes. When they come just at the time of a refresh, some are too late and are left out. So the normal view gave 57 to 59 in most runs, but also 50 and 36. With a live camera 49 to 53 are shown, see the next section.

## OpenIPC mode, live camera

A RunCam WiFiLink (WFB-ng firmware) on channel 161 with 20 MHz, received with an RTL8812BU adapter on a USB 2 port, RSSI about -42 dBm. The camera chooses the bitrate itself (Adaptive Link), mostly 14 to 24 Mbit/s. Refresh rate 60 Hz, 8 to 12 seconds for each number.

The tables show the pictures per second on the display. **Bold**: fewer than 95 % of the pictures that were decoded, or of the refreshes for 120 fps.

Screen 1280x720:

| Video | Decoded | Normal | VR | Lens correction | VR + lens correction | Recording | Stabilization |
|---|---|---|---|---|---|---|---|
| H.265, 1920x1080, 60 fps | 57-60 | **56** | **53** | **54** | **52** | **53** | **12** |
| H.265, 1920x1080, 30 fps | 32 | 32 | 32 | 32 | 32 | 32 | **12** |
| H.265, 1280x720, 120 fps | 118-119 | **56** | - | 58 | 57 | 57 | **27** |
| H.265, 1280x720, 60 fps | 59-60 | **48** | **47** | **50** | **54** | **47** | **27** |
| H.265, 1280x720, 30 fps | 32 | 32 | 32 | 31 | 32 | 32 | **27** |
| H.264, 1920x1080, 60 fps | 59-60 | **53** | **51** | **50** | **48** | **52** | **8** |
| H.264, 1920x1080, 30 fps | 32 | 32 | 32 | 32 | 31 | 32 | **11** |
| H.264, 1280x720, 60 fps | 59-60 | **53** | **52** | **52** | **54** | **53** | **24** |
| H.264, 1280x720, 30 fps | 32 | 32 | 32 | 31 | 31 | 32 | **26** |

Screen 1920x1080:

| Video | Normal | VR + lens correction |
|---|---|---|
| H.265, 1920x1080, 60 fps | **53** | **53** |
| H.265, 1920x1080, 30 fps | 31 | 31 |
| H.265, 1280x720, 60 fps | **51** | **54** |
| H.265, 1280x720, 30 fps | 32 | 30 |
| H.264, 1920x1080, 60 fps | **49** | **52** |
| H.264, 1920x1080, 30 fps | 32 | 32 |
| H.264, 1280x720, 60 fps | **55** | **51** |
| H.264, 1280x720, 30 fps | 31 | 30 |

- *Decoded* is without stabilization. With 30 fps the camera sends 32 to 33 pictures per second.
- Lens correction with H.265, 1920x1080 at 60 fps on the 1920x1080 screen needs 2.9 cores, everything else less.
- The recordings had 59 to 60 pictures per second at 60 fps, 119 at 120 fps and 32 at 30 fps, so practically every picture that was received.
- 120 fps needs an exposure time of 8 ms on the camera. With its normal 16 ms it sends only 62 pictures per second.
- With stabilization the bitrate of the camera fell to 0.5 to 4 Mbit/s with 1920x1080 at 60 fps and with 1280x720 at 120 fps, and to 7 Mbit/s with H.265, 1280x720 at 60 fps, so the picture is also coarser. With 30 fps it stayed normal. The cause is not known.

### Why pictures are missing at 60 fps

The time between two pictures was measured with H.265, 1920x1080 at 60 fps, 1942 pictures:

| Time between two pictures | 5 % are below | Median | 5 % are above |
|---|---|---|---|
| By the time stamps of the camera | 16.7 ms | 16.7 ms | 16.7 ms |
| When they reach the decoder | 9.1 ms | 16.7 ms | 25.5 ms |
| When they leave the decoder | 9.1 ms | 16.7 ms | 25.5 ms |

The decoder needs 6.8 to 9.1 ms and adds nothing to it: the pictures become uneven before it, in the encoder of the camera or on the radio link. This test cannot tell these two apart. The largest 10 % of the pictures arrive about 10 ms later than the small ones.

The display takes one picture at each refresh, every 16.7 ms, and always the newest, for a low latency. When two arrive between two refreshes, the older one is left out, and at another refresh there is no new one. No refresh was missed because the Raspberry Pi was too slow. When this was measured, the OSD also needed a refresh for itself from time to time, which took 1 or 2 pictures per second. It does not any more, but the test was not repeated.

At 30 fps this does not matter, as there are two refreshes for each picture. At 120 fps nearly every refresh has a new picture. A buffer would show all pictures at 60 fps, but adds up to a refresh of latency.

## Walksnail Avatar, live VTX

Measured with the processor at 1500 MHz, all other tests with 1000 MHz. A VTX with 1080p at 60 fps on 5735 MHz next to the ground station, received with an RTL8822BU adapter on a USB 2 port, screen 1280x720 at 60 Hz, without lens correction. Mean values of two minutes, where nothing else is said:

| | First version | Second version | Now (50 seconds) |
|---|---|---|---|
| Video | 5.7 Mbit/s | 16 Mbit/s | 16 Mbit/s |
| Pictures per second received / shown | 60 / 49 to 52 | 60 / 48 to 56 | 60 / 59.4 |
| Time that a complete picture waits for the display | not measured | 18 ms | 10 ms |
| Pieces of the signal that were left out, once connected | 26 % | none | none |
| Blocks lost | not counted | 0.2 % | 0.1 % |
| Time for each piece | 9.5 ms | 3.3 to 4.6 ms | 3.2 ms |
| Beacons that were late | 40 to 54 in 10 s | none | none |
| Cores | 3.5 | 2.3 | 2.1 |
| Processor | 58 °C | 63 °C, not throttled | 65 °C, not throttled |

- The VTX confirms all settings, and starts and stops its own recording.
- A recording of 8 seconds had 491 pictures, 60 per second. It was played with 60 per second.
- With 24 Mbit/s the processor just keeps up, but all four cores are full and only 49 to 56 pictures per second are shown. So the ground station stays at 16 Mbit/s, or goes back to it after three seconds.
- Pictures were missing for three reasons. The OSD took a refresh from the video at each change; now it changes while the display is at another part of the screen. The refreshes and the pictures were not in step; now the pixel clock of the display follows the pictures. And a piece of the signal with errors took up to 47 ms, while all pictures behind it waited; most of the pictures that are still missing are due to that.
- After connecting it takes about 10 seconds until the display is in step. Until then 50 to 57 pictures per second are shown.

## Playback of recordings

The MP4 file has the format of a 16:9 recording of the Analog mode (768x576) with a test picture, played on a 60 Hz screen. The AVI file was played in the Analog mode. It is a recording of an ESP32 camera, so its rows also show how fast the pictures of these cameras are processed.

| Recording and settings | Screen 1280x720 | Cores | Screen 1920x1080 | Cores |
|---|---|---|---|---|
| Analog, MP4 (H.264), 50 fps, normal | good, 50 | 0.1 | good, 50 | 0.1 |
| Analog, MP4 (H.264), 50 fps, VR | good, 50 | 0.7 | good, 50 | 0.7 |
| Analog, MP4 (H.264), 50 fps, stabilization | good, 49 | 1.8 | good, 49 | 1.7 |
| AVI (JPEG), 1280x720, 30 fps, normal | good, 30 | 1.8 | good, 30 | 1.8 |
| AVI (JPEG), 1280x720, 30 fps, VR | good, 30 | 1.8 | good, 30 | 1.9 |
| AVI (JPEG), 1280x720, 30 fps, stabilization | **slow**, 16 | 2.4 | **slow**, 14 | 2.4 |
| AVI (JPEG), 1280x720, 30 fps, no deblocking, no dithering | good, 30 | 1.0 | good, 30 | 1.1 |
| AVI (JPEG), 1280x720, 30 fps, postprocessing on the GPU | **slow**, 12 | 1.4 | **slow**, 12 | 1.4 |

## Not measured

- a live ESP32 camera, together with the radio
- a live OpenIPC camera with VR + stabilization, except H.265, 1920x1080 at 60 fps on the 1280x720 screen: 12
- NTSC cameras (60 pictures per second)
- lens correction of the pictures of an ESP32 camera
- the Walksnail Avatar mode with lens correction, VR mode or stabilization, and with the adapter on USB 3

## Found with this test

The ground station did not free the memory of the H.265 decoder, 15 MB for 1920x1080 each time a video ended or a stream started again. On the 1920x1080 screen the fourth video stayed black, until a restart of the ground station. This is fixed, and every row that had failed was measured again with the fix.
