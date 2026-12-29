# Latency

## What contributes to latency

Stage | Adds
----- | ----
Sensor readout and JPEG encoding | About one camera frame period. The air unit starts sending before the frame is complete
WiFi transmission and FEC | A few ms. FEC waits for a full block of packets. After a lost packet, all later frames wait for the rest of the block; with large blocks and a low bitrate this can take over 100 ms
WiFi output queue | 0 to ~15 ms. Grows when frames are larger than the link can carry (GS stats: Wifi Load near 100%)
JPEG decoding on the GS | A few ms, depends on the platform and resolution
Waiting for display refresh | 0 to 1 refresh period (16.7 ms at 60 Hz)
OS compositor buffering | 0 to 2 refresh periods (Android, desktop compositors)
Display scanout | 0 to 1 refresh period, top to bottom of the screen
Pixel response | <1 ms OLED, a few ms LCD

Camera frames and display refreshes are not synchronized, so the latency varies by about one camera frame plus one refresh period. The exceptions, with *Refresh rate* on *Auto*, are the Analog mode, with an NTSC camera on a Radxa and with NTSC and PAL cameras on a Raspberry Pi 4, and the Walksnail Avatar mode on both.

With *Auto* the Radxa and the Raspberry Pi 4 show a camera with 50 fps at 50 Hz, if the display offers it. The results below for 50 fps with a 60 Hz display were measured at a fixed 60 Hz.

## Measurements

**All measurements were made in min latency mode**: the ground station shows the newest picture as soon as possible, as with *Refresh rate* on *Auto / Min latency* or a fixed rate. *Auto / Even motion* adds up to one refresh period, about 16 ms at 60 Hz.

All results and graphs below are glass-to-glass latency measured with the [Latency Measurement Tool](/doc/latency_meter.md), a small device based on an ESP8266 board (WeMos D1 mini, [source code](/tools/latency_meter_d1mini)). A white LED is placed in front of the air unit camera and a light sensor (SFH 5711) is placed on the ground station screen. The device turns the LED on and measures the time until the sensor sees the screen become bright.

Each graph is a histogram of all trials of one measurement. The dashed line is the median.

### Samsung Galaxy S20 FE GS, ESP32 RAW Broadcast

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Sensor in the middle of the screen.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 169    | 42.5 ms | **58.0 ms** | 59.7 ms | 92.4 ms
800x456 30 fps  | 161    | 38.3 ms | **60.5 ms** | 61.5 ms | 97.7 ms
800x456 50 fps (Higher FPS Modes) | 161 | 33.3 ms | **45.2 ms** | 46.0 ms | 67.4 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/s20fe_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/s20fe_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s20fe_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, ESP32 RAW Broadcast, ESP32-S3 + OV5640 air unit

Air unit: Seeed XIAO ESP32-S3 Sense + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Strong (6/12). Sensor in the middle of the screen.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
640x480 30 fps  | 209 | 35.3 ms | **57.4 ms** | 58.7 ms | 169.0 ms
800x456 30 fps  | 198 | 34.2 ms | **56.5 ms** | 61.1 ms | 200.0 ms
800x456 50 fps (Higher FPS Modes) | 202 | 30.1 ms | **45.0 ms** | 47.4 ms | 124.4 ms

| | |
|---|---|
| ![640x480 30 fps](/doc/images/latency/s3_s20fe_640x480_30.svg) | ![800x456 30 fps](/doc/images/latency/s3_s20fe_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s3_s20fe_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, ESP32 RAW Broadcast, ESP32-S3 + OV3660 air unit

Air unit: Seeed XIAO ESP32-S3 Sense + OV3660, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Strong (6/12). Sensor in the middle of the screen.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
640x480 30 fps  | 196 | 37.4 ms | **60.3 ms** | 65.8 ms | 422.6 ms
800x456 30 fps  | 192 | 34.8 ms | **61.2 ms** | 63.5 ms | 151.9 ms
800x456 50 fps (Higher FPS Modes) | 201 | 28.6 ms | **44.9 ms** | 45.8 ms | 105.9 ms

| | |
|---|---|
| ![640x480 30 fps](/doc/images/latency/s3_ov3660_s20fe_640x480_30.svg) | ![800x456 30 fps](/doc/images/latency/s3_ov3660_s20fe_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s3_ov3660_s20fe_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, ESP32 RAW Broadcast, ESP32-CAM + OV2640 air unit

Air unit: ESP32-CAM + OV2640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Strong (6/12). Sensor in the middle of the screen.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
640x480 30 fps  | 196 | 36.7 ms | **65.9 ms** | 75.6 ms | 580.5 ms
800x456 30 fps  | 192 | 34.0 ms | **63.3 ms** | 72.2 ms | 584.5 ms
800x456 40 fps (Higher FPS (overclock)) | 200 | 32.4 ms | **54.9 ms** | 62.1 ms | 143.7 ms

| | |
|---|---|
| ![640x480 30 fps](/doc/images/latency/esp32cam_s20fe_640x480_30.svg) | ![800x456 30 fps](/doc/images/latency/esp32cam_s20fe_800x456_30.svg) |
| ![800x456 40 fps](/doc/images/latency/esp32cam_s20fe_800x456_40.svg) | |

### Samsung Galaxy S20 FE GS, ESP32 APFPV

Air unit: ESP32-C5 + OV5640, ESP32 APFPV mode, WiFi rate Auto, FEC Weak (6/8). Sensor in the middle of the screen.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 170 | 37.3 ms | **54.5 ms** | 55.1 ms | 75.1 ms
800x456 30 fps  | 166 | 38.5 ms | **55.2 ms** | 56.0 ms | 80.9 ms
800x456 50 fps (Higher FPS Modes) | 175 | 30.0 ms | **45.5 ms** | 45.4 ms | 59.6 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/s20fe_apfpv_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/s20fe_apfpv_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s20fe_apfpv_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, OpenIPC WFB-ng

Air unit: RunCam WiFiLink (SSC338Q + IMX415), OpenIPC WFB-ng mode, H.265, channel 161, 20 MHz. RTL8812AU USB adapter. Display refresh rate 120 Hz, sensor in the middle of the screen. Lens correction and image stabilization disabled.

Stream | Vertical Sync | Trials | min | **median** | mean | max
------ | ------------- | ------ | --- | ---------- | ---- | ---
1920x1080 60 fps | Enabled  | 165 | 35.0 ms | **48.5 ms** | 49.6 ms | 123.5 ms
1280x720 60 fps  | Enabled  | 167 | 29.4 ms | **43.2 ms** | 45.7 ms | 159.8 ms
1280x720 120 fps | Enabled  | 165 | 27.7 ms | **37.7 ms** | 39.0 ms | 85.5 ms
1280x720 120 fps | Disabled | 166 | 28.6 ms | **37.2 ms** | 38.2 ms | 77.3 ms

1280x720 120 fps has the lowest latency. Vertical Sync makes no difference.

At 120 fps the GS skips a frame when it would only wait behind an earlier one, because a 120 Hz display has no free refresh to catch up after a delay. About 13% of the frames were skipped, so about 104 frames per second were shown. Without skipping (earlier versions) the median was 62.3 ms, or 48.9 ms with Vertical Sync disabled.

The camera saw only the LED in the dark, so the stream was below 1 Mbit/s. A detailed scene at the full bitrate adds transmission time. The camera settings were changed for the test in the same way as for the Radxa WFB-ng measurements below.

| | |
|---|---|
| ![1920x1080 60 fps](/doc/images/latency/s20fe_wfbng_1920x1080_60.svg) | ![1280x720 60 fps](/doc/images/latency/s20fe_wfbng_1280x720_60.svg) |
| ![1280x720 120 fps](/doc/images/latency/s20fe_wfbng_1280x720_120.svg) | ![1280x720 120 fps, Vertical Sync disabled](/doc/images/latency/s20fe_wfbng_1280x720_120_novsync.svg) |

### Radxa ZERO 3W GS, ESP32 RAW Broadcast, Monitor

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). 60 Hz monitor, sensor in the center of the screen. Lens correction and image stabilization disabled. The last column is the median with lens correction enabled. The latency with Skyzone SKY03O goggles instead of the monitor is about 8 ms less.

HDMI Output | Stream | Trials | min | **median** | mean | max | median with lens correction enabled
----------- | ------ | ------ | --- | ---------- | ---- | --- | ---
1920x1080 60 Hz | 1280x720 30 fps | 165 | 41.2 ms | **62.2 ms** | 63.0 ms | 120.0 ms | 91.8 ms
1920x1080 60 Hz | 800x456 30 fps  | 165 | 32.6 ms | **62.9 ms** | 62.9 ms | 98.3 ms | 98.9 ms
1920x1080 60 Hz | 800x456 50 fps (Higher FPS Modes) | 165 | 29.1 ms | **49.9 ms** | 49.9 ms | 74.3 ms | 90.6 ms
1280x720 60 Hz  | 1280x720 30 fps | 165 | 37.5 ms | **63.0 ms** | 63.7 ms | 165.1 ms | 74.0 ms
1280x720 60 Hz  | 800x456 30 fps  | 330 | 41.8 ms | **69.5 ms** | 68.9 ms | 98.1 ms | 76.2 ms
1280x720 60 Hz  | 800x456 50 fps (Higher FPS Modes) | 165 | 29.1 ms | **51.6 ms** | 51.0 ms | 71.6 ms | 61.5 ms

Lens correction adds about 7-11 ms with 1280x720 output and 30-41 ms with 1920x1080 output. At 1920x1080 drawing a corrected frame takes longer than one display refresh, so the video is also limited to about 30 fps. Use 1280x720 output with lens correction.

| | |
|---|---|
| ![HDMI 1920x1080 60 Hz, 1280x720 30 fps](/doc/images/latency/radxa_1080p_1280x720_30.svg) | ![HDMI 1280x720 60 Hz, 1280x720 30 fps](/doc/images/latency/radxa_1280x720_30.svg) |
| ![HDMI 1920x1080 60 Hz, 800x456 30 fps](/doc/images/latency/radxa_1080p_800x456_30.svg) | ![HDMI 1280x720 60 Hz, 800x456 30 fps](/doc/images/latency/radxa_800x456_30.svg) |
| ![HDMI 1920x1080 60 Hz, 800x456 50 fps](/doc/images/latency/radxa_1080p_800x456_50.svg) | ![HDMI 1280x720 60 Hz, 800x456 50 fps](/doc/images/latency/radxa_800x456_50.svg) |

### Radxa ZERO 3W GS + Skyzone 03X, ESP32 RAW Broadcast

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Skyzone 03X goggles on the Radxa HDMI output, sensor on the lens. Lens correction and image stabilization disabled. The last column is the median with lens correction enabled.

HDMI Output | Stream | Trials | min | **median** | mean | max | median with lens correction enabled
----------- | ------ | ------ | --- | ---------- | ---- | --- | ---
1920x1080 60 Hz | 1280x720 30 fps | 165 | 35.7 ms | **54.6 ms** | 54.8 ms | 70.6 ms | 79.5 ms
1920x1080 60 Hz | 800x456 30 fps  | 165 | 32.6 ms | **53.0 ms** | 52.8 ms | 84.9 ms | 88.5 ms
1920x1080 60 Hz | 800x456 50 fps (Higher FPS Modes) | 165 | 28.4 ms | **41.8 ms** | 41.4 ms | 65.2 ms | 78.3 ms
1280x720 60 Hz  | 1280x720 30 fps | 166 | 36.4 ms | **53.8 ms** | 53.8 ms | 82.3 ms | 65.4 ms
1280x720 60 Hz  | 800x456 30 fps  | 165 | 35.6 ms | **52.2 ms** | 53.5 ms | 78.8 ms | 62.3 ms
1280x720 60 Hz  | 800x456 50 fps (Higher FPS Modes) | 166 | 27.1 ms | **40.9 ms** | 40.7 ms | 52.0 ms | 53.2 ms

Both outputs have the same latency with lens correction disabled. Lens correction adds about 10-12 ms with 1280x720 output and 25-37 ms with 1920x1080 output, where it also limits the video to about 30 fps. Use 1280x720 output with lens correction.

| | |
|---|---|
| ![HDMI 1920x1080 60 Hz, 1280x720 30 fps](/doc/images/latency/radxa_skyzone_1080p_1280x720_30.svg) | ![HDMI 1280x720 60 Hz, 1280x720 30 fps](/doc/images/latency/radxa_skyzone_1280x720_30.svg) |
| ![HDMI 1920x1080 60 Hz, 800x456 30 fps](/doc/images/latency/radxa_skyzone_1080p_800x456_30.svg) | ![HDMI 1280x720 60 Hz, 800x456 30 fps](/doc/images/latency/radxa_skyzone_800x456_30.svg) |
| ![HDMI 1920x1080 60 Hz, 800x456 50 fps](/doc/images/latency/radxa_skyzone_1080p_800x456_50.svg) | ![HDMI 1280x720 60 Hz, 800x456 50 fps](/doc/images/latency/radxa_skyzone_800x456_50.svg) |

### Radxa ZERO 3W GS + Skyzone 03X, OpenIPC WFB-ng

Air unit: RunCam WiFiLink (SSC338Q + IMX415), OpenIPC WFB-ng mode, H.265, channel 161, 20 MHz. Skyzone 03X goggles on the Radxa HDMI output, sensor on the lens. Lens correction and image stabilization disabled. The last column is the median with lens correction enabled (75 trials).

HDMI Output | Stream | Trials | min | **median** | mean | max | median with lens correction enabled
----------- | ------ | ------ | --- | ---------- | ---- | --- | ---
1920x1080 60 Hz | 1920x1080 60 fps | 165 | 33.4 ms | **43.2 ms** | 43.8 ms | 119.6 ms | 78.5 ms
1920x1080 60 Hz | 1280x720 60 fps  | 165 | 31.3 ms | **41.2 ms** | 41.7 ms | 63.4 ms | 78.1 ms
1920x1080 60 Hz | 1280x720 120 fps | 166 | 25.0 ms | **32.9 ms** | 33.5 ms | 80.9 ms | 68.2 ms
1280x720 60 Hz  | 1920x1080 60 fps | 165 | 33.3 ms | **44.5 ms** | 44.5 ms | 68.4 ms | 53.9 ms
1280x720 60 Hz  | 1280x720 60 fps  | 166 | 29.5 ms | **38.8 ms** | 39.9 ms | 194.3 ms | 52.3 ms
1280x720 60 Hz  | 1280x720 120 fps | 165 | 26.3 ms | **34.0 ms** | 35.0 ms | 66.8 ms | 47.4 ms

1280x720 120 fps has 5-8 ms lower latency than 1280x720 60 fps, although the display shows 60 frames per second.

Lens correction adds about 9-14 ms with 1280x720 output and 35-37 ms with 1920x1080 output, where it also limits the video to about 30 fps. Use 1280x720 output with lens correction.

The camera saw only the LED in the dark, so the stream was below 1 Mbit/s. A detailed scene at the full bitrate (up to 19 Mbit/s) adds transmission time.

Camera settings changed for the test: highest analog gain 1x, slow shutter off, minimum QP 30, longest exposure 8 ms at 120 fps (16 ms at 60 fps). With the default settings the LED flashes in the dark make the encoder drop frames and the latency grows to more than 100 ms. The sensor switches to its 120 fps mode only after majestic is restarted.

| | |
|---|---|
| ![HDMI 1920x1080 60 Hz, 1920x1080 60 fps](/doc/images/latency/radxa_skyzone_wfbng_1080p_1920x1080_60.svg) | ![HDMI 1280x720 60 Hz, 1920x1080 60 fps](/doc/images/latency/radxa_skyzone_wfbng_1920x1080_60.svg) |
| ![HDMI 1920x1080 60 Hz, 1280x720 60 fps](/doc/images/latency/radxa_skyzone_wfbng_1080p_1280x720_60.svg) | ![HDMI 1280x720 60 Hz, 1280x720 60 fps](/doc/images/latency/radxa_skyzone_wfbng_1280x720_60.svg) |
| ![HDMI 1920x1080 60 Hz, 1280x720 120 fps](/doc/images/latency/radxa_skyzone_wfbng_1080p_1280x720_120.svg) | ![HDMI 1280x720 60 Hz, 1280x720 120 fps](/doc/images/latency/radxa_skyzone_wfbng_1280x720_120.svg) |

### Radxa ZERO 3W GS, Analog, Monitor

NTSC camera with an analog 5.8 GHz video transmitter, received by one RTL8812BU in [Analog mode](/doc/analog.md). Monitor, sensor in the center of the screen. The latency with Skyzone SKY03O goggles instead of the monitor is about 8 ms less.

HDMI Output | Picture settings | Trials | min | **median** | mean | max
----------- | ---------------- | ------ | --- | ---------- | ---- | ---
1920x1080 60 Hz | Default | 212 | 47.7 ms | **61.3 ms** | 61.5 ms | 76.1 ms
1280x720 60 Hz | Default | 120 | 46.6 ms | **61.3 ms** | 61.0 ms | 77.8 ms
1920x1080 50 Hz | Default | 125 | 52.5 ms | **72.7 ms** | 73.3 ms | 101.3 ms
1280x720 50 Hz | Default | 61 | 51.2 ms | **71.0 ms** | 70.3 ms | 87.4 ms
1920x1080 60 Hz | Upscaling: Sharp | 57 | 46.1 ms | **61.2 ms** | 61.5 ms | 75.5 ms
1280x720 60 Hz | Upscaling: Sharp | 55 | 44.5 ms | **60.7 ms** | 60.8 ms | 73.1 ms

Use a 60 Hz output with an NTSC camera. 1920x1080 is as fast as 1280x720.

With *Refresh rate* on *Auto* the GS keeps the display in step with the camera: every picture is finished about 3.6 ms before the display takes it. Before that was added, a picture waited 3 to 17 ms and the median was 69 to 70 ms. At 50 Hz this is not possible with an NTSC camera, and one of six pictures is not shown.

Latency with a PAL camera was not measured on the Radxa.

| | |
|---|---|
| ![HDMI 1920x1080 60 Hz](/doc/images/latency/radxa_analog_1080p_60.svg) | ![HDMI 1280x720 60 Hz](/doc/images/latency/radxa_analog_720p_60.svg) |
| ![HDMI 1920x1080 50 Hz](/doc/images/latency/radxa_analog_1080p_50.svg) | ![HDMI 1280x720 50 Hz](/doc/images/latency/radxa_analog_720p_50.svg) |

### Raspberry Pi 4 GS, ESP32 RAW Broadcast, Monitor, HDMI 1280x720

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8), one RTL8812BU. 60 Hz monitor (1280x720), sensor in the center of the screen. Processor clock 1000 MHz. Postprocessing on CPU (the Raspberry Pi 4 default), JPEG deblocking ON, adaptive dithering MED. Lens correction and image stabilization disabled. The last column is the median with lens correction enabled (69-76 trials), with the values of a wide-angle lens (k1 = -0.31). The latency with Skyzone SKY03O goggles instead of the monitor is about 8 ms less.

Stream | Trials | min | **median** | mean | max | median with lens correction enabled
------ | ------ | --- | ---------- | ---- | --- | --------------------------------------
1280x720 30 fps | 76 | 37.2 ms | **69.9 ms** | 71.6 ms | 135.8 ms | 67.4 ms
800x456 30 fps  | 68 | 37.4 ms | **64.1 ms** | 66.7 ms | 115.5 ms | 69.8 ms
800x456 50 fps (Higher FPS Modes) | 76 | 32.7 ms | **60.4 ms** | 58.8 ms | 83.6 ms | 65.4 ms

With postprocessing on CPU the video goes to the screen without the GPU. With postprocessing on GPU the median at 1280x720 30 fps was 123.2 ms (175 trials).

Lens correction runs on the CPU as well and adds little: measured one right after the other, 1-3 ms at 800x456. The medians of separate runs differ by a few ms, so the 1280x720 stream even looks faster with it. On the GPU (postprocessing on GPU, image stabilization or VR mode) lens correction is much slower: the medians were 108.3 ms, 87.3 ms and 73.4 ms for the three streams.

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/rpi4_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/rpi4_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/rpi4_800x456_50.svg) | |

### Raspberry Pi 4 GS, OpenIPC WFB-ng, Monitor, HDMI 1280x720

Air unit: RunCam WiFiLink (SSC338Q + IMX415), OpenIPC WFB-ng mode, H.265, channel 161, 20 MHz, one RTL8812AU. 60 Hz monitor (1280x720), sensor in the center of the screen. Processor clock 1000 MHz. Lens correction and image stabilization disabled. The last column is the median with lens correction enabled (50-68 trials), with the values of a wide-angle lens (k1 = -0.31). The latency with Skyzone SKY03O goggles instead of the monitor is about 8 ms less.

Stream | Trials | min | **median** | mean | max | median with lens correction enabled
------ | ------ | --- | ---------- | ---- | --- | --------------------------------------
1920x1080 60 fps | 149 | 38.7 ms | **56.7 ms** | 59.9 ms | 147.2 ms | 62.8 ms
1280x720 60 fps  | 68 | 34.5 ms | **49.3 ms** | 50.0 ms | 88.9 ms | 52.8 ms
1280x720 120 fps | 71 | 33.9 ms | **43.5 ms** | 44.4 ms | 71.2 ms | 48.1 ms

H.265 is decoded in the hardware of the Raspberry Pi 4 (about 6 ms for a 1920x1080 picture, 3.5 ms for 1280x720), and the pictures go to the screen without the GPU. Lens correction runs on the CPU. H.265 needs the *libavcodec-dev* package of Raspberry Pi OS, which contains the hardware decoder; with another one the GS decodes on the CPU, at only about 15 fps with 1920x1080.

H.264 is decoded by another part of the chip, also up to 1920x1080 at 60 fps, but it takes longer: about 11 ms for a 1280x720 picture and 23 ms for 1920x1080. For the lowest latency set the camera to H.265.

Image stabilization uses the GPU. With a 1920x1080 stream it shows only 11-14 fps on the Raspberry Pi 4: use 1280x720 with it. VR mode does not use the GPU and shows 1920x1080 at 60 fps. More combinations: [tests/rpi4.md](/tests/rpi4.md).

The largest values come from lost packets: the camera saw only the LED in the dark and sent about one packet per picture, so repairing a lost packet took several pictures. The camera settings were the same as in the Radxa test above. Latency at the full bitrate was not measured; larger pictures take longer to send and to decode.

| | |
|---|---|
| ![1920x1080 60 fps](/doc/images/latency/rpi4_wfbng_1920x1080_60.svg) | ![1280x720 60 fps](/doc/images/latency/rpi4_wfbng_1280x720_60.svg) |
| ![1280x720 120 fps](/doc/images/latency/rpi4_wfbng_1280x720_120.svg) | |

### Raspberry Pi 4 GS, Analog, Monitor, HDMI 1280x720

PAL camera with an analog 5.8 GHz video transmitter, channel A3, received by one RTL8812BU in [Analog mode](/doc/analog.md). Monitor (1280x720), sensor in the center of the screen. Processor clock 1000 MHz. The latency with Skyzone SKY03O goggles instead of the monitor is about 8 ms less.

HDMI Output | Picture settings | Trials | min | **median** | mean | max
----------- | ---------------- | ------ | --- | ---------- | ---- | ---
1280x720 50 Hz | Default | 83 | 56.1 ms | **72.0 ms** | 71.6 ms | 86.6 ms

With *Refresh rate* on *Auto* and a PAL camera the GS switches the display to 50 Hz and keeps it in step with the camera: every picture is finished 6 ms before the display shows it. At 60 Hz a picture waited 13 ms in half of the cases and up to 21 ms.

A PAL camera takes 20 ms for a picture, an NTSC camera 16.7 ms, so the values of the Radxa with an NTSC camera are not comparable. Latency with an NTSC camera was not measured on the Raspberry Pi 4.

| | |
|---|---|
| ![HDMI 1280x720 50 Hz](/doc/images/latency/rpi4_analog_720p_50.svg) | |

### Raspberry Pi Zero 2W GS, ESP32 RAW Broadcast, Monitor, HDMI 1280x720

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). 60 Hz monitor (1280x720), sensor in the center of the screen. Postprocessing on GPU (the Raspberry Pi default), JPEG deblocking ON, adaptive dithering MED. The latency with Skyzone SKY03O goggles instead of the monitor is about 8 ms less.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 169 | 103.9 ms | **137.4 ms** | 137.1 ms | 170.6 ms
800x456 30 fps  | 180 | 68.1 ms | **89.1 ms** | 89.9 ms | 117.8 ms
800x456 50 fps (Higher FPS Modes) | 190 | 63.1 ms | **81.0 ms** | 81.4 ms | 112.2 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/rpi02w_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/rpi02w_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/rpi02w_800x456_50.svg) | |

### Oculus Go GS, ESP32 RAW Broadcast

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Curved screen, sensor on the lens, image stabilization disabled.

Display refresh rate | Stream | Lens correction | Trials | min | **median** | mean | max
-------------------- | ------ | --------------- | ------ | --- | ---------- | ---- | ---
60 Hz | 1280x720 30 fps                    | disabled | 120 | 44.7 ms | **65.9 ms** | 66.9 ms | 92.2 ms
60 Hz | 1280x720 30 fps                    | enabled  | 120 | 48.1 ms | **74.3 ms** | 73.9 ms | 94.5 ms
60 Hz | 800x456 30 fps                     | disabled | 120 | 43.0 ms | **66.9 ms** | 67.3 ms | 123.7 ms
60 Hz | 800x456 30 fps                     | enabled  | 120 | 46.1 ms | **69.9 ms** | 72.3 ms | 114.9 ms
60 Hz | 800x456 50 fps (Higher FPS Modes)  | disabled | 121 | 39.4 ms | **52.9 ms** | 54.4 ms | 82.1 ms
60 Hz | 800x456 50 fps (Higher FPS Modes)  | enabled  | 121 | 42.1 ms | **60.1 ms** | 59.9 ms | 78.9 ms
72 Hz | 1280x720 30 fps                    | disabled | 120 | 40.0 ms | **63.6 ms** | 63.5 ms | 86.9 ms
72 Hz | 1280x720 30 fps                    | enabled  | 121 | 46.9 ms | **69.8 ms** | 69.8 ms | 98.9 ms
72 Hz | 800x456 30 fps                     | disabled | 120 | 39.7 ms | **60.4 ms** | 62.1 ms | 113.9 ms
72 Hz | 800x456 30 fps                     | enabled  | 120 | 40.5 ms | **63.4 ms** | 64.5 ms | 92.0 ms
72 Hz | 800x456 50 fps (Higher FPS Modes)  | disabled | 120 | 32.0 ms | **49.6 ms** | 49.6 ms | 71.2 ms
72 Hz | 800x456 50 fps (Higher FPS Modes)  | enabled  | 120 | 38.2 ms | **54.6 ms** | 55.6 ms | 84.4 ms

Lens correction adds 3-8 ms to the median. For the lowest latency, keep it disabled and use the 72 Hz refresh rate.

| | |
|---|---|
| ![60 Hz, 1280x720 30 fps, lens correction disabled](/doc/images/latency/go_1280x720_30.svg) | ![60 Hz, 1280x720 30 fps, lens correction enabled](/doc/images/latency/go_lens_1280x720_30.svg) |
| ![60 Hz, 800x456 30 fps, lens correction disabled](/doc/images/latency/go_800x456_30.svg) | ![60 Hz, 800x456 30 fps, lens correction enabled](/doc/images/latency/go_lens_800x456_30.svg) |
| ![60 Hz, 800x456 50 fps, lens correction disabled](/doc/images/latency/go_800x456_50.svg) | ![60 Hz, 800x456 50 fps, lens correction enabled](/doc/images/latency/go_lens_800x456_50.svg) |
| ![72 Hz, 1280x720 30 fps, lens correction disabled](/doc/images/latency/go_72hz_1280x720_30.svg) | ![72 Hz, 1280x720 30 fps, lens correction enabled](/doc/images/latency/go_72hz_lens_1280x720_30.svg) |
| ![72 Hz, 800x456 30 fps, lens correction disabled](/doc/images/latency/go_72hz_800x456_30.svg) | ![72 Hz, 800x456 30 fps, lens correction enabled](/doc/images/latency/go_72hz_lens_800x456_30.svg) |
| ![72 Hz, 800x456 50 fps, lens correction disabled](/doc/images/latency/go_72hz_800x456_50.svg) | ![72 Hz, 800x456 50 fps, lens correction enabled](/doc/images/latency/go_72hz_lens_800x456_50.svg) |

### Oculus Go GS, OpenIPC WFB-ng

Air unit: RunCam WiFiLink (SSC338Q + IMX415), OpenIPC WFB-ng mode, H.265, channel 161, 20 MHz. Curved screen, sensor on the lens, image stabilization disabled.

Display refresh rate | Stream | Lens correction | Trials | min | **median** | mean | max
-------------------- | ------ | --------------- | ------ | --- | ---------- | ---- | ---
60 Hz | 1280x720 60 fps  | disabled | 120 | 48.0 ms | **67.7 ms** | 71.3 ms | 220.1 ms
60 Hz | 1280x720 60 fps  | enabled  | 120 | 57.2 ms | **75.2 ms** | 76.0 ms | 228.2 ms
60 Hz | 1280x720 120 fps | disabled | 120 | 45.8 ms | **57.2 ms** | 59.4 ms | 184.9 ms
60 Hz | 1280x720 120 fps | enabled  | 120 | 54.1 ms | **65.0 ms** | 65.7 ms | 102.4 ms
72 Hz | 1280x720 60 fps  | disabled | 120 | 48.8 ms | **63.9 ms** | 65.9 ms | 197.6 ms
72 Hz | 1280x720 60 fps  | enabled  | 120 | 53.4 ms | **69.0 ms** | 70.2 ms | 135.6 ms
72 Hz | 1280x720 120 fps | disabled | 120 | 44.0 ms | **53.0 ms** | 55.1 ms | 130.2 ms
72 Hz | 1280x720 120 fps | enabled  | 120 | 48.8 ms | **58.7 ms** | 59.9 ms | 88.5 ms

Lens correction adds 5-8 ms to the median. For the lowest latency, keep it disabled and use the 72 Hz refresh rate.

| | |
|---|---|
| ![60 Hz, 1280x720 60 fps, lens correction disabled](/doc/images/latency/go_wfbng_60hz_1280x720_60.svg) | ![60 Hz, 1280x720 60 fps, lens correction enabled](/doc/images/latency/go_wfbng_60hz_lens_1280x720_60.svg) |
| ![60 Hz, 1280x720 120 fps, lens correction disabled](/doc/images/latency/go_wfbng_60hz_1280x720_120.svg) | ![60 Hz, 1280x720 120 fps, lens correction enabled](/doc/images/latency/go_wfbng_60hz_lens_1280x720_120.svg) |
| ![72 Hz, 1280x720 60 fps, lens correction disabled](/doc/images/latency/go_wfbng_1280x720_60.svg) | ![72 Hz, 1280x720 60 fps, lens correction enabled](/doc/images/latency/go_wfbng_lens_1280x720_60.svg) |
| ![72 Hz, 1280x720 120 fps, lens correction disabled](/doc/images/latency/go_wfbng_1280x720_120.svg) | ![72 Hz, 1280x720 120 fps, lens correction enabled](/doc/images/latency/go_wfbng_lens_1280x720_120.svg) |

The camera saw only the LED in the dark, so the stream was below 1 Mbit/s. A detailed scene at the full bitrate adds transmission time. The camera settings were changed for the test in the same way as for the Radxa WFB-ng measurements above.

The rare trials above 100 ms happen with lens correction enabled and disabled, and come from the radio link, not from the display. When a packet is lost, WFB-ng holds the following packets until the FEC block can be repaired. The camera's adaptive link used blocks of 10+5 packets, and this dark scene needs only 1-2 packets per frame, so one block spans up to about 10 frames. In a separate recording, 18 of 19 video gaps matched such a wait. With 2+1 blocks the longest gap fell from 332 ms (80 s recorded) to 99 ms (65 s recorded), but small blocks protect less against several lost packets in a row.

### Oculus Quest 2 GS, ESP32 RAW Broadcast

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Sensor on the lens.

Display refresh rate | Stream | Trials | min | **median** | mean | max
-------------------- | ------ | ------ | --- | ---------- | ---- | ---
120 Hz | 1280x720 30 fps | 169 | 30.0 ms | **53.3 ms** | 55.2 ms | 193.0 ms
120 Hz | 800x456 30 fps  | 166 | 23.7 ms | **49.1 ms** | 50.1 ms | 91.5 ms
120 Hz | 800x456 50 fps (Higher FPS Modes) | 268 | 23.2 ms | **40.0 ms** | 40.3 ms | 78.7 ms
60 Hz  | 1280x720 30 fps | 162 | 40.4 ms | **62.3 ms** | 64.5 ms | 174.6 ms
60 Hz  | 800x456 30 fps  | 167 | 38.5 ms | **63.5 ms** | 62.4 ms | 104.7 ms
60 Hz  | 800x456 50 fps (Higher FPS Modes) | 288 | 32.6 ms | **50.8 ms** | 50.9 ms | 86.1 ms

| | |
|---|---|
| ![120 Hz 1280x720 30 fps](/doc/images/latency/quest2_1280x720_30.svg) | ![60 Hz 1280x720 30 fps](/doc/images/latency/quest2_60hz_1280x720_30.svg) |
| ![120 Hz 800x456 30 fps](/doc/images/latency/quest2_800x456_30.svg) | ![60 Hz 800x456 30 fps](/doc/images/latency/quest2_60hz_800x456_30.svg) |
| ![120 Hz 800x456 50 fps](/doc/images/latency/quest2_800x456_50.svg) | ![60 Hz 800x456 50 fps](/doc/images/latency/quest2_60hz_800x456_50.svg) |

### Sony Xperia XA2 Ultra GS, ESP32 RAW Broadcast

Air unit: ESP32-C5 + OV5640, ESP32 RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Display refresh rate 60 Hz, GS pipeline RGB888, sensor in the middle of the screen.

Stream | Trials | min | **median** | mean | max
------ | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 152 | 58.3 ms | **82.9 ms** | 82.5 ms | 108.5 ms
800x456 30 fps  | 153 | 53.0 ms | **80.8 ms** | 80.7 ms | 143.7 ms
800x456 50 fps (Higher FPS Modes) | 260 | 43.5 ms | **64.3 ms** | 64.8 ms | 95.3 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/xa2u_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/xa2u_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/xa2u_800x456_50.svg) | |
