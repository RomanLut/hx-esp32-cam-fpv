# OpenIPC video

Your ground station (GS) can receive and record OpenIPC video with a [supported USB Wi-Fi adapter](wifi_cards.md). Choose **OpenIPC WFB-ng** or **OpenIPC APFPV** to match your camera’s firmware.

## Connect your camera

1. Plug the adapter into the ground station and power on the camera.
2. Open **Search & Connect → Mode** and select **OpenIPC WFB-ng** or **OpenIPC APFPV**.
3. Select **Search**. WFB-ng saves the first matching channel. APFPV joins the camera’s Wi-Fi network automatically, which can take up to 40 seconds.

| WFB-ng | APFPV |
| :---: | :---: |
| ![OpenIPC WFB-ng with Search selected](images/openipc/wfb-search.png) | ![OpenIPC APFPV with Search selected](images/openipc/apfpv-search.png) |

**No video?** Open **Ground Station Settings → Link and Wifi Settings**.

- **WFB-ng** — Match **GS Bandwidth** to the camera’s channel width (20 or 40 MHz). If you use a custom link ID or key, check that the ground station has the matching settings.
- **APFPV** — Check **APFPV Adapter** and the network name. The default is `OpenIPC`. On Android, the app uses the USB adapter, so you can leave the phone’s Wi-Fi settings alone.

## Camera settings

| Open the camera menu | Select Picture |
| :---: | :---: |
| ![OpenIPC main menu with Camera Settings selected](images/openipc/main.png) | ![WFB-ng Camera Settings showing Picture, Link, OSD and Record on Camera](images/openipc/camera.png) |

| Menu | What you can change |
| --- | --- |
| **Picture** (WFB-ng) | Choose resolution, frame rate and codec (H.264 or H.265). Flip or mirror the image. |
| **Picture** (APFPV) | Choose a **Video Mode** preset or use **Flip Image**. Changing presets briefly interrupts video. |
| **OSD** | Select a font and position MAVLink data. |

## Recording

Press **G** or **GS REC** to start or stop recording an MP4 on the ground station. Watch clips under [Ground Station Settings → Playback](playback.md).

To record on the camera’s SD card, use **Camera Settings → Record on Camera**.

## Latency

![Median camera-to-screen latency for 720p WFB-ng video at 60 and 120 fps on four ground stations](images/openipc/latency.svg)

[See the measurements and test setups](latency.md#measurements) · [Read the status line](osd_menu.md#openipc-camera)
