# Playback

## Introduction

Playback lets the GS open recorded video files from local GS storage and replay them through the normal video display path.

While the *Playback* menu is open or a file plays, the GS receives nothing, in every mode. All of the processor is free for the playback then. A running GS recording ends when you open the menu. When you leave the menu, the GS connects again, which takes a few seconds. The ESP32 APFPV mode keeps the Wi-Fi connection to the camera, only the video stops.

During playback the GS hides live overlays. The playback bar shows speed, elapsed time, progress and total duration. Any OSD already in the video remains visible.

The ground station plays two kinds of recordings.

* AVI files from ESP32 cameras and Analog receivers without a supported hardware encoder
* Fragmented MP4 files from OpenIPC, Walksnail Avatar and Analog receivers with hardware encoding. Analog uses H.265 on Radxa ZERO 3 with Rockchip MPP and supported Android, Meta Quest and Oculus Go devices. Raspberry Pi 4 uses H.264.

Press `Down` to jump back five seconds or `Up` to jump forward five seconds. Seeking works in both AVI and MP4 while playing or paused, including on the last picture. Press `Right` to resume from pause. Only AVI supports reverse speeds.

On Android, Meta Quest and Oculus Go, MP4 playback above 1x leaves out pictures the display has no time for. If the decoder is too slow for the selected speed, only keyframes are shown. An Oculus Go plays 1080p60 smoothly up to 4x; at 8x it shows only keyframes.

On Linux (Radxa, Raspberry Pi, PC) only MP4 files recorded by a ground station can be played. For other files, such as those from the camera's SD card, the GS shows `mp4_not_from_gs`.

A Raspberry Pi 4 decodes H.265 and H.264 up to 1920x1080 at 60 fps in its video chip. This was tested with both, and with 768x576 at 50 fps as in recordings of the Analog mode. Hardware playback and seeking on Radxa ZERO 3 were tested with an Analog H.265 recording at 320×240 and 60 fps.


## Keys

| Key | Function |
|---|---|
| `Up` / `Down` | Jump forward / back five seconds. On Oculus Go, tap Volume + / Volume −. |
| `Enter` | Stop playback and return to the Playback menu. On Oculus Go, hold Volume − for a second: the first time stops the picture, the second time returns to the menu. |
| `Left` | Decrease playback speed. |
| `Right` | Increase playback speed. On Oculus Go, hold Volume + for a second. |
| `Space` | Pause. When paused, step forward one frame. |
| `AIR REC` / `R` (Oculus Go: hold **Volume +** for 5 seconds) | Stop playback and open delete confirmation for the selected/playing file. |
| `GS REC` / `G` | No action in the Playback menu or during playback. |
