# Playback

## Introduction

Playback lets the GS open recorded video files from local GS storage and replay them through the normal video display path.

While the *Playback* menu is open or a file plays, the GS receives nothing, in every mode. All of the processor is free for the playback then. A running GS recording ends when you open the menu. When you leave the menu, the GS connects again, which takes a few seconds. The ESP32 APFPV mode keeps the Wi-Fi connection to the camera, only the video stops.

The flight OSD is hidden while a file plays: it would show the values of the last connection.

All ground stations play both kinds of recordings:

* AVI files, recorded in the ESP32 and Analog modes
* MP4 files (H.264 and H.265), recorded in the OpenIPC and Walksnail Avatar modes, and in the Analog mode on the Raspberry Pi 4

MP4 files play forward only: `Left` slows down to the pause and does not go backwards. At the end the last picture stays on the screen.

On Linux (Radxa, Raspberry Pi, PC) only MP4 files recorded by a ground station can be played. For other files, such as those from the camera's SD card, the GS shows `mp4_not_from_gs`.

A Raspberry Pi 4 decodes H.265 and H.264 up to 1920x1080 at 60 fps in its video chip. This was tested with both, and with 768x576 at 50 fps as in recordings of the Analog mode. Playback of MP4 files on the Radxa has not been tested yet.


## Keys

| Key | Function |
|---|---|
| `Up` / `Down` | Stop playback and return to the Playback menu. |
| `Enter` | Stop playback and return to the Playback menu. |
| `Left` | Decrease playback speed. |
| `Right` | Increase playback speed. |
| `Space` | Pause/resume. When paused, step forward one frame. |
| `AIR REC` / `R` (Oculus Go: hold **Volume +** for 5 seconds) | Stop playback and open delete confirmation for the selected/playing file. |
| `GS REC` / `G` | No action in the Playback menu or during playback. |
