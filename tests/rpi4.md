# Ground station on the Raspberry Pi 4: which settings are fast enough

Measured on 2026-12-28 with a Raspberry Pi 4 (Raspberry Pi OS Buster 32 bit from the RubyFPV image, processor at 1000 MHz) and an RTL8812BU adapter on USB 3.

- **good**: at least 95 % of the pictures of the video reach the display. **slow**: fewer.
- The number is the pictures shown per second. *Cores* is the processor time of the whole system; the Raspberry Pi 4 has 4 cores.
- 154 combinations, 107 good and 47 slow. The processor stayed below 68 °C and was never throttled.

## Summary

| Setting | Verdict |
|---|---|
| Analog PAL: Normal or High detail, 4:3 or 16:9, upscaling, sharpness, Image Flip, recording | good |
| VR mode | good |
| H.265 up to 1920x1080 at 60 fps, also with lens correction | good |
| H.264 up to 1280x720 at 60 fps or 1920x1080 at 30 fps, also with lens correction | good |
| H.264, 1920x1080 at 60 fps | at the limit: mostly 52 to 58 pictures per second, see below. H.265 is better |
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

Refresh rate 60 Hz. Played from files with 12 Mbit/s: the decoder and the display work as with a live camera, the radio does not.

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

1920x1080 at 60 fps: the chip needs longer for a picture than the time between two, and not always the same. In a playback at 60 fps on a 60 Hz screen it is chance how the pictures fall between the refreshes. When they come just at the time of a refresh, some are too late and are left out. So the normal view gave 57 to 59 in most runs, but also 50 and 36. This was not measured with a live camera.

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

- a live OpenIPC or ESP32 camera, together with the radio
- NTSC cameras (60 pictures per second)
- lens correction of the pictures of an ESP32 camera
- the Walksnail Avatar mode

## Found with this test

The ground station did not free the memory of the H.265 decoder, 15 MB for 1920x1080 each time a video ended or a stream started again. On the 1920x1080 screen the fourth video stayed black, until a restart of the ground station. This is fixed, and every row that had failed was measured again with the fix.
