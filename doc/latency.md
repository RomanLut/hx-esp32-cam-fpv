# Latency

## What contributes to latency

Stage | Adds
----- | ----
Sensor readout and JPEG encoding | About one camera frame period. The air unit starts sending before the frame is complete
WiFi transmission and FEC | A few ms. FEC waits for a full block of packets
WiFi output queue | 0 to ~15 ms. Grows when frames are larger than the link can carry (GS stats: Wifi Load near 100%)
JPEG decoding on the GS | A few ms, depends on the platform and resolution
Waiting for display refresh | 0 to 1 refresh period (16.7 ms at 60 Hz)
OS compositor buffering | 0 to 2 refresh periods (Android, desktop compositors)
Display scanout | 0 to 1 refresh period, top to bottom of the screen
Pixel response | <1 ms OLED, a few ms LCD

Camera frames and display refreshes are not synchronized, so the latency varies by about one camera frame plus one refresh period.

## Measurements

### Samsung Galaxy S20 FE GS, RAW Broadcast

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Sensor in the middle of the screen.

Measured with the [Latency Measurement Tool](/doc/latency_meter.md), LED on -> screen bright:

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 169    | 42.5 ms | **58.0 ms** | 59.7 ms | 92.4 ms
800x456 30 fps  | 161    | 38.3 ms | **60.5 ms** | 61.5 ms | 97.7 ms
800x456 50 fps (Higher FPS Modes) | 161 | 33.3 ms | **45.2 ms** | 46.0 ms | 67.4 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/s20fe_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/s20fe_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s20fe_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, RAW Broadcast, ESP32-S3 + OV5640 air unit

Air unit: Seeed XIAO ESP32-S3 Sense + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Strong (6/12). Sensor in the middle of the screen.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
640x480 30 fps  | 209 | 35.3 ms | **57.4 ms** | 58.7 ms | 169.0 ms
800x456 30 fps  | 198 | 34.2 ms | **56.5 ms** | 61.1 ms | 200.0 ms
800x456 50 fps (Higher FPS Modes) | 202 | 30.1 ms | **45.0 ms** | 47.4 ms | 124.4 ms

| | |
|---|---|
| ![640x480 30 fps](/doc/images/latency/s3_s20fe_640x480_30.svg) | ![800x456 30 fps](/doc/images/latency/s3_s20fe_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s3_s20fe_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, RAW Broadcast, ESP32-S3 + OV3660 air unit

Air unit: Seeed XIAO ESP32-S3 Sense + OV3660, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Strong (6/12). Sensor in the middle of the screen.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
640x480 30 fps  | 196 | 37.4 ms | **60.3 ms** | 65.8 ms | 422.6 ms
800x456 30 fps  | 192 | 34.8 ms | **61.2 ms** | 63.5 ms | 151.9 ms
800x456 50 fps (Higher FPS Modes) | 201 | 28.6 ms | **44.9 ms** | 45.8 ms | 105.9 ms

| | |
|---|---|
| ![640x480 30 fps](/doc/images/latency/s3_ov3660_s20fe_640x480_30.svg) | ![800x456 30 fps](/doc/images/latency/s3_ov3660_s20fe_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s3_ov3660_s20fe_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, RAW Broadcast, ESP32-CAM + OV2640 air unit

Air unit: ESP32-CAM + OV2640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Strong (6/12). Sensor in the middle of the screen.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
640x480 30 fps  | 196 | 36.7 ms | **65.9 ms** | 75.6 ms | 580.5 ms
800x456 30 fps  | 192 | 34.0 ms | **63.3 ms** | 72.2 ms | 584.5 ms
800x456 40 fps (Higher FPS (overclock)) | 200 | 32.4 ms | **54.9 ms** | 62.1 ms | 143.7 ms

| | |
|---|---|
| ![640x480 30 fps](/doc/images/latency/esp32cam_s20fe_640x480_30.svg) | ![800x456 30 fps](/doc/images/latency/esp32cam_s20fe_800x456_30.svg) |
| ![800x456 40 fps](/doc/images/latency/esp32cam_s20fe_800x456_40.svg) | |

### Radxa ZERO 3W GS, RAW Broadcast, Monitor, 1280x720

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). 60 Hz monitor, sensor in the center of the screen. Video drawn by the GPU (Video Layer: Off), lens correction and image stabilization disabled.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 163 | 50.4 ms | **71.4 ms** | 72.1 ms | 116.1 ms
800x456 30 fps  | 161 | 47.0 ms | **74.0 ms** | 72.7 ms | 97.3 ms
800x456 50 fps (Higher FPS Modes) | 169 | 38.2 ms | **57.4 ms** | 57.3 ms | 86.5 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/radxa_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/radxa_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/radxa_800x456_50.svg) | |

### Radxa ZERO 3W GS, RAW Broadcast, Monitor, 1920x1080

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). 60 Hz monitor, sensor in the center of the screen. Video drawn by the GPU (Video Layer: Off), lens correction and image stabilization disabled. The last column is the median with 1280x720 output, measured in the same session.

Mode | Trials | min | **median** | mean | max | median at 1280x720 output
---- | ------ | --- | ---------- | ---- | --- | ---
1280x720 30 fps | 165 | 52.7 ms | **76.0 ms** | 75.8 ms | 100.2 ms | 67.2 ms
800x456 30 fps  | 165 | 48.5 ms | **70.8 ms** | 70.6 ms | 99.8 ms | 67.1 ms
800x456 50 fps (Higher FPS Modes) | 165 | 40.6 ms | **58.2 ms** | 58.8 ms | 79.5 ms | 54.6 ms

With the GPU drawing the video, 1920x1080 output adds about 4-9 ms: the GPU needs more time per frame, so more frames miss a display refresh and wait for the next one. The video layer (next section) removes this difference.

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/radxa_1080p_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/radxa_1080p_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/radxa_1080p_800x456_50.svg) | |

### Radxa ZERO 3W GS, RAW Broadcast, Monitor, Video Layer

*GS Display -> Screen -> Video Layer: On* (the default on Radxa) shows the video on its own layer of the display controller, without the GPU. Same air unit, link settings and monitor as above, lens correction and image stabilization disabled.

Output | Mode | Trials | min | **median** | mean | max | median with Video Layer: Off
------ | ---- | ------ | --- | ---------- | ---- | --- | ---
1280x720  | 1280x720 30 fps | 165 | 37.5 ms | **63.0 ms** | 63.7 ms | 165.1 ms | 71.3 ms
1920x1080 | 1280x720 30 fps | 165 | 41.2 ms | **62.2 ms** | 63.0 ms | 120.0 ms | 76.2 ms
1920x1080 | 800x456 30 fps  | 165 | 32.6 ms | **62.9 ms** | 62.9 ms | 98.3 ms | 70.8 ms
1920x1080 | 800x456 50 fps (Higher FPS Modes) | 165 | 29.1 ms | **49.9 ms** | 49.9 ms | 74.3 ms | 58.2 ms

The video layer saves about 8 ms with 1280x720 output and 8-14 ms with 1920x1080 output, so both outputs now have the same latency. For the 1280x720 30 fps mode, On and Off were measured in alternating blocks; for 800x456, Off is the result from the 1920x1080 section above.

**Lens correction and image stabilization have to be disabled** to get these numbers: the display controller can only scale the picture, so with either of them enabled the GS draws the video with the GPU and the latency is that of *Video Layer: Off* or higher. The same applies to VR mode, vertical flip, postprocessing on the GPU and OpenIPC video. The GS switches by itself; the *Display* line in the Screen menu shows "video layer" while it is in use.

| | |
|---|---|
| ![1280x720 output, 1280x720 30 fps](/doc/images/latency/radxa_layer_1280x720_30.svg) | ![1920x1080 output, 1280x720 30 fps](/doc/images/latency/radxa_1080p_layer_1280x720_30.svg) |
| ![1920x1080 output, 800x456 30 fps](/doc/images/latency/radxa_1080p_layer_800x456_30.svg) | ![1920x1080 output, 800x456 50 fps](/doc/images/latency/radxa_1080p_layer_800x456_50.svg) |

### Radxa ZERO 3W GS + Skyzone 03X, RAW Broadcast, 1280x720

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Radxa HDMI output 1280x720 60 Hz to Skyzone 03X goggles, sensor on the lens.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 160 | 43.4 ms | **64.1 ms** | 68.2 ms | 184.1 ms
800x456 30 fps  | 160 | 42.7 ms | **59.8 ms** | 59.7 ms | 91.7 ms
800x456 50 fps (Higher FPS Modes) | 273 | 33.4 ms | **47.7 ms** | 47.8 ms | 61.2 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/radxa_skyzone_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/radxa_skyzone_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/radxa_skyzone_800x456_50.svg) | |

### Raspberry Pi Zero 2W GS, RAW Broadcast, Monitor, 1280x720

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). 60 Hz monitor (1280x720), sensor in the center of the screen. Postprocessing on GPU (the Raspberry Pi default), JPEG deblocking ON, adaptive dithering MED.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 169 | 103.9 ms | **137.4 ms** | 137.1 ms | 170.6 ms
800x456 30 fps  | 180 | 68.1 ms | **89.1 ms** | 89.9 ms | 117.8 ms
800x456 50 fps (Higher FPS Modes) | 190 | 63.1 ms | **81.0 ms** | 81.4 ms | 112.2 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/rpi02w_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/rpi02w_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/rpi02w_800x456_50.svg) | |

### Oculus Go GS, RAW Broadcast

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Display refresh rate 60 Hz, sensor on the lens.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 162 | 43.6 ms | **68.1 ms** | 67.3 ms | 116.7 ms
800x456 30 fps  | 161 | 41.8 ms | **68.6 ms** | 68.3 ms | 95.4 ms
800x456 50 fps (Higher FPS Modes) | 168 | 40.5 ms | **58.7 ms** | 59.5 ms | 111.0 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/go_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/go_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/go_800x456_50.svg) | |

### Oculus Quest 2 GS, RAW Broadcast

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Sensor on the lens.

Display refresh rate | Mode | Trials | min | **median** | mean | max
-------------------- | ---- | ------ | --- | ---------- | ---- | ---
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

### Sony Xperia XA2 Ultra GS, RAW Broadcast

Air unit: ESP32-C5 + OV5640, RAW Broadcast mode, WiFi rate MCS3L 26 Mbps, FEC Weak (6/8). Display refresh rate 60 Hz, GS pipeline RGB888, sensor in the middle of the screen.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 152 | 58.3 ms | **82.9 ms** | 82.5 ms | 108.5 ms
800x456 30 fps  | 153 | 53.0 ms | **80.8 ms** | 80.7 ms | 143.7 ms
800x456 50 fps (Higher FPS Modes) | 260 | 43.5 ms | **64.3 ms** | 64.8 ms | 95.3 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/xa2u_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/xa2u_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/xa2u_800x456_50.svg) | |

### Samsung Galaxy S20 FE GS, APFPV

Air unit: ESP32-C5 + OV5640, APFPV mode, WiFi rate Auto, FEC Weak (6/8). Sensor in the middle of the screen.

Mode | Trials | min | **median** | mean | max
---- | ------ | --- | ---------- | ---- | ---
1280x720 30 fps | 170 | 37.3 ms | **54.5 ms** | 55.1 ms | 75.1 ms
800x456 30 fps  | 166 | 38.5 ms | **55.2 ms** | 56.0 ms | 80.9 ms
800x456 50 fps (Higher FPS Modes) | 175 | 30.0 ms | **45.5 ms** | 45.4 ms | 59.6 ms

| | |
|---|---|
| ![1280x720 30 fps](/doc/images/latency/s20fe_apfpv_1280x720_30.svg) | ![800x456 30 fps](/doc/images/latency/s20fe_apfpv_800x456_30.svg) |
| ![800x456 50 fps](/doc/images/latency/s20fe_apfpv_800x456_50.svg) | |
