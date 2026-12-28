# Ground station on a phone (Galaxy S20 FE): which settings are fast enough

Measured on 2026-12-28 with a Samsung Galaxy S20 FE (SM-G780G, Snapdragon 865, Android 13, 120 Hz screen of 2400x1080) and an RTL8812BU adapter on USB 2. The same test for the Raspberry Pi 4: [rpi4.md](/tests/rpi4.md).

- **good**: at least 95 % of the pictures of the video reach the display. **slow**: fewer.
- The number is the pictures shown per second, counted by Android's display service.
- *Cores* is the processor time of the app; the phone has 8 cores. The decoder chip for H.264 and H.265 and Android's own work are not in it. *GPU* is the load of the graphics processor, which stayed at its lowest clock of 305 MHz all the time.
- 114 combinations, all good. The surface of the phone stayed below 37 °C.

## Summary

| Setting | Verdict |
|---|---|
| Analog NTSC, Normal detail: every setting, also with VR and recording | good |
| Analog, High detail | not possible with this phone and cable: the adapter stays with USB 2. The processor would be fast enough |
| H.265 and H.264 up to 1280x720 at 120 fps and 1920x1080 at 90 fps, with VR, lens correction and stabilization | good |
| ESP32 video (JPEG) up to 1280x720 at 50 fps and 800x456 at 60 fps, with VR and stabilization | good |
| Image stabilization of live Analog video | does nothing, see below |

## Analog mode, live NTSC camera on L2 (60 pictures per second)

The signal was about 33 dB. No line of 157 000 bad in 10 seconds and no block lost, in every row. The recordings have 60 pictures per second too, none of them repeated.

| Settings | Shown | Cores | GPU |
|---|---|---|---|
| 4:3, Smooth upscaling | good, 60 | 0.6 | 3 % |
| 16:9, Smooth upscaling | good, 60 | 0.5 | 3 % |
| 4:3, Sharp upscaling | good, 60 | 0.6 | 12 % |
| 16:9, Sharp upscaling | good, 60 | 0.6 | 16 % |
| 4:3, Smooth upscaling, Sharpness +2 | good, 60 | 0.6 | 13 % |
| 4:3, Sharp upscaling, Sharpness +2 | good, 60 | 0.6 | 13 % |
| 4:3, VR | good, 60 | 0.6 | 17 % |
| 16:9, VR | good, 60 | 0.6 | 13 % |
| 4:3, VR, Sharpness +2 | good, 60 | 0.6 | 17 % |
| 4:3, recording | good, 60 | 0.6 | 12 % |
| 16:9, recording | good, 60 | 0.7 | 16 % |
| 4:3, VR, recording | good, 60 | 0.6 | 17 % |
| 4:3, Image Flip | good, 60 | 0.6 | 13 % |
| 4:3, Vertical Sync off | good, 60 | 0.6 | 12 % |
| 4:3, the menu page *Playback* open | good, 60 | 0.6 | 13 % |

Upscaling is Sharp where the row does not say it.

## OpenIPC mode, H.265 and H.264

Played from files with 12 Mbit/s: the decoder and the display work as with a live camera, the radio does not.

| Video and settings | H.265 | Cores | GPU | H.264 | Cores | GPU |
|---|---|---|---|---|---|---|
| 1280x720, 30 fps, normal | good, 30 | 0.3 | 3 % | good, 30 | 0.3 | 3 % |
| 1280x720, 30 fps, VR | good, 30 | 0.3 | 4 % | good, 30 | 0.3 | 3 % |
| 1280x720, 30 fps, lens correction | good, 30 | 0.3 | 3 % | good, 30 | 0.3 | 3 % |
| 1280x720, 30 fps, VR + lens correction | good, 30 | 0.3 | 3 % | good, 30 | 0.3 | 3 % |
| 1280x720, 30 fps, stabilization | good, 30 | 0.5 | 4 % | good, 30 | 0.5 | 4 % |
| 1280x720, 30 fps, VR + stabilization | good, 30 | 0.5 | 4 % | good, 30 | 0.5 | 4 % |
| 1280x720, 30 fps, lens correction + stabilization | good, 30 | 0.5 | 5 % | good, 30 | 0.5 | 5 % |
| 1280x720, 60 fps, normal | good, 60 | 0.3 | 5 % | good, 60 | 0.4 | 5 % |
| 1280x720, 60 fps, VR | good, 60 | 0.3 | 6 % | good, 60 | 0.4 | 6 % |
| 1280x720, 60 fps, lens correction | good, 60 | 0.4 | 7 % | good, 60 | 0.3 | 6 % |
| 1280x720, 60 fps, VR + lens correction | good, 60 | 0.3 | 6 % | good, 60 | 0.3 | 6 % |
| 1280x720, 60 fps, stabilization | good, 60 | 0.6 | 7 % | good, 60 | 0.5 | 6 % |
| 1280x720, 60 fps, VR + stabilization | good, 60 | 0.6 | 6 % | good, 60 | 0.6 | 7 % |
| 1280x720, 60 fps, lens correction + stabilization | good, 60 | 0.5 | 8 % | good, 60 | 0.6 | 8 % |
| 1280x720, 120 fps, normal | good, 118 | 0.5 | 8 % | good, 118 | 0.5 | 9 % |
| 1280x720, 120 fps, VR | good, 118 | 0.5 | 9 % | good, 118 | 0.5 | 10 % |
| 1280x720, 120 fps, lens correction | good, 118 | 0.5 | 12 % | good, 118 | 0.6 | 13 % |
| 1280x720, 120 fps, VR + lens correction | good, 118 | 0.5 | 11 % | good, 118 | 0.5 | 12 % |
| 1280x720, 120 fps, stabilization | good, 118 | 0.9 | 12 % | good, 118 | 0.8 | 12 % |
| 1280x720, 120 fps, VR + stabilization | good, 118 | 0.8 | 11 % | good, 118 | 0.9 | 12 % |
| 1280x720, 120 fps, lens correction + stabilization | good, 118 | 0.8 | 15 % | good, 118 | 0.8 | 15 % |
| 1920x1080, 30 fps, normal | good, 30 | 0.3 | 5 % | good, 30 | 0.3 | 5 % |
| 1920x1080, 30 fps, VR | good, 30 | 0.3 | 6 % | good, 30 | 0.3 | 7 % |
| 1920x1080, 30 fps, lens correction | good, 30 | 0.3 | 5 % | good, 30 | 0.3 | 5 % |
| 1920x1080, 30 fps, VR + lens correction | good, 30 | 0.3 | 5 % | good, 30 | 0.3 | 5 % |
| 1920x1080, 30 fps, stabilization | good, 30 | 0.5 | 6 % | good, 30 | 0.5 | 6 % |
| 1920x1080, 30 fps, VR + stabilization | good, 30 | 0.5 | 7 % | good, 30 | 0.5 | 7 % |
| 1920x1080, 30 fps, lens correction + stabilization | good, 30 | 0.5 | 6 % | good, 30 | 0.5 | 6 % |
| 1920x1080, 60 fps, normal | good, 60 | 0.3 | 7 % | good, 60 | 0.3 | 9 % |
| 1920x1080, 60 fps, VR | good, 60 | 0.3 | 9 % | good, 60 | 0.4 | 10 % |
| 1920x1080, 60 fps, lens correction | good, 60 | 0.4 | 8 % | good, 60 | 0.4 | 9 % |
| 1920x1080, 60 fps, VR + lens correction | good, 60 | 0.3 | 8 % | good, 60 | 0.4 | 9 % |
| 1920x1080, 60 fps, stabilization | good, 60 | 0.6 | 8 % | good, 60 | 0.6 | 9 % |
| 1920x1080, 60 fps, VR + stabilization | good, 60 | 0.6 | 9 % | good, 60 | 0.6 | 9 % |
| 1920x1080, 60 fps, lens correction + stabilization | good, 60 | 0.6 | 10 % | good, 60 | 0.6 | 10 % |
| 1920x1080, 90 fps, normal | good, 90 | 0.5 | 10 % | good, 90 | 0.4 | 11 % |
| 1920x1080, 90 fps, VR | good, 90 | 0.4 | 13 % | good, 90 | 0.4 | 13 % |
| 1920x1080, 90 fps, lens correction | good, 90 | 0.5 | 12 % | good, 90 | 0.4 | 12 % |
| 1920x1080, 90 fps, VR + lens correction | good, 90 | 0.4 | 11 % | good, 90 | 0.4 | 13 % |
| 1920x1080, 90 fps, stabilization | good, 90 | 0.8 | 12 % | good, 90 | 0.9 | 12 % |
| 1920x1080, 90 fps, VR + stabilization | good, 90 | 0.8 | 12 % | good, 90 | 0.8 | 13 % |
| 1920x1080, 90 fps, lens correction + stabilization | good, 90 | 0.8 | 14 % | good, 90 | 0.8 | 14 % |

120 fps: 118 is all the screen can show. It is called 120 Hz, but a new picture came every 8.46 ms, without a gap.

## ESP32 video (JPEG)

Recordings with a test picture, played by the ground station. A live camera gives the same work, without the radio.

| Settings | 800x456, 60 fps | Cores | GPU | 1280x720, 30 fps | Cores | GPU | 1280x720, 50 fps | Cores | GPU |
|---|---|---|---|---|---|---|---|---|---|
| normal | good, 60 | 0.5 | 5 % | good, 30 | 0.6 | 4 % | good, 50 | 0.7 | 7 % |
| VR | good, 60 | 0.5 | 8 % | good, 30 | 0.6 | 8 % | good, 50 | 0.6 | 12 % |
| stabilization | good, 60 | 0.8 | 6 % | good, 30 | 0.8 | 5 % | good, 50 | 0.9 | 8 % |
| VR + stabilization | good, 60 | 0.7 | 8 % | good, 30 | 0.8 | 7 % | good, 50 | 0.9 | 12 % |
| no deblocking, no dithering | good, 60 | 0.5 | 3 % | good, 30 | 0.6 | 2 % | good, 50 | 0.6 | 3 % |

## High detail

It needs USB 3. The phone has it, but the adapter came back with USB 2 when it was asked to change, also when asked again. The cable between them is the likely reason; no other one was tried. The ground station shows *Can not set USB3.0 mode, change Detail to Normal* and goes on with the normal detail, at 60 pictures per second.

Its decoder alone was tested with two recordings of 10 MS/s: 19 % (NTSC) and 21 % (PAL) of one core.

## Not measured

- PAL cameras (50 pictures per second)
- a live OpenIPC or ESP32 camera, together with the radio
- the Walksnail Avatar mode

## Found with this test

- The menu page *Playback* read the folder and the size of every file again at each picture. With 70 recordings only 36 of 60 pictures per second were shown while the page was open, in the worst second 20. Now it reads them when the page opens, and all 60 are shown.
- *Image Stabilization* has no effect on live Analog video, on no device: the pictures do not go through it. It works with OpenIPC and ESP32 video.
