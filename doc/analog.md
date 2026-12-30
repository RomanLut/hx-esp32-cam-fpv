# Analog video

Use your ground station’s USB Wi-Fi adapter to receive **5.8 GHz analog FPV video**. You don’t need a separate analog receiver. The ground station detects NTSC (60 fps) or PAL (50 fps) automatically. Audio isn’t supported.

![A camera and transmitter send video over 5.8 GHz to a Wi-Fi adapter connected to the ground station by USB.](images/analog/setup.svg)

## Find your camera

1. Plug in an **RTL8812BU**, **RTL8822BU** or **RTL8812EU** adapter. USB 2 is enough. Turn on the camera and video transmitter. With two adapters connected, choose the one to receive with in **Ground Station Settings → Wifi and UART Settings → TX Adapter**.
2. Open **Search & Connect → Mode → Analog**.
3. Choose **Channel** if you know the transmitter frequency. Otherwise, select **Search…** to scan all 48 channels in about two seconds.

| Select Analog | Find a signal |
| :---: | :---: |
| ![Mode menu with Analog selected](images/analog/mode.png) | ![Connect menu showing channel A1 at 5865 MHz and Search highlighted](images/analog/connect.png) |

### Search

Search stops at the first strong analog signal. Press **Enter twice** to find the next camera. Press any key during a scan to cancel. If you cancel or the scan finds nothing, you return to your original channel.

**Before flying**, check the picture and range on the ground. We haven’t compared the range with a dedicated analog receiver.

## Picture

Open **Picture…** from the Analog menu. You’ll see changes as you make them.

![Analog main menu with Picture highlighted](images/analog/main.png)

### Aspect

Some cameras transmit video in **4:3** and others in **16:9**. Select the aspect ratio that matches your camera’s output. This setting also applies to recordings.

### Detail

- **Smooth** uses bilinear upscaling without edge filtering.
- **Normal** follows edges while upscaling to keep outlines and text clear.
- **High** captures twice as many samples per line. It needs an RTL8812BU or RTL8822BU with a USB 3 port and cable and roughly doubles CPU use. If USB 3 is unavailable, the receiver uses Normal.

### Finer Details

Shown for **Smooth** and **Normal**, **On** by default. It shows finer detail over USB 2 while the signal is strong, at the picture size of High. The receiver changes by itself: to finer detail above about 24 dB SNR, and back when the signal gets weak. It needs an RTL8812BU or RTL8822BU on a Linux ground station and up to twice the CPU time of the decoder. **Off** saves that time and makes recordings smaller.

### Sharpness

On Radxa, all three modes adjust sharpness at **768 × 576 for PAL** or **640 × 480 for NTSC** before scaling to the screen. **0** leaves the chosen Detail mode unchanged. Use **+1** or **+2** for sharper edges, or **−1** or **−2** to soften a noisy picture.

<details>
<summary>Compare capture resolutions</summary>

| Camera | Smooth and Normal | High |
| --- | --- | --- |
| NTSC | 320 × 240 | 640 × 480 |
| PAL | 384 × 288 | 768 × 576 |

High captures twice as many samples per line.

With Finer Details, Smooth and Normal have the picture size of High while the signal is strong. Recordings then have that size all the time.

</details>

## Latency

![Median latency on Radxa ZERO 3W with NTSC was 61.3 ms at 60 Hz for both resolutions and 71.0 to 72.7 ms at 50 Hz. Raspberry Pi 4 with PAL measured 72.0 ms at 720p and 50 Hz.](images/analog/latency.svg)

## Keys

With the menu closed, use the arrow keys, ground station buttons or Oculus Go touchpad.

| Action | Keys or buttons | Oculus Go volume buttons |
| --- | --- | --- |
| Open menu | Up, Down or Enter | Tap either button |
| Previous / next channel | Left / Right | Hold − / + for 0.3 to under 5 seconds |
| Start or stop recording | G or GS REC | Hold − for 5 seconds |

## Recording

**GS REC** means recording is active. With the DIY VRX 2 button layout, hold REC for at least one second and release to start or stop recording.

Radxa ZERO 3 with Rockchip MPP records H.265 in fragmented MP4 with a keyframe every half second. Android, Meta Quest and Oculus Go use hardware H.265 in fragmented MP4 with a one-second keyframe interval when MediaCodec supports NV12 or I420 input. Raspberry Pi 4 uses H.264 MP4. Systems without a supported hardware encoder use MJPEG AVI.

Open **Ground Station Settings → Playback** to play a recording. Press **Up** to jump forward five seconds or **Down** to jump back five seconds in AVI or MP4. You can also seek while paused or at the end of the recording. Press **Enter** to return to the file list.

Watch clips under [Ground Station Settings → Playback](playback.md).

## Statistics

| Reading | How to interpret it |
| --- | --- |
| Samples | Expect 5 MS/s in Normal or 10 MS/s in High. A lower rate points to the USB connection. **pairs** means that a strong signal is received with finer detail. |
| USB busy | Near 100% is common on USB 2. Above 100%, samples are lost. |
| Lost blocks | USB counts blocks that never arrived. GS counts blocks the ground station couldn’t process. Both cover the last minute. |
| Gain A/B | 66 dB suggests a very weak signal. At 0 dB the transmitter may be too close. |
| Level A/B | Below about 8 dB, the image breaks up. A strong level without video may be another transmitter. |
| SNR A/B | Higher is better. If one antenna consistently reads much lower, check its connection. |
| Sync | Shows the percentage of usable lines and how often the receiver regained sync. Frequent relocks with good SNR can indicate a camera power issue. |
| Sync/burst MHz | The tested cameras had a 1.8–2.1 MHz sync pulse. Almost no color burst suggests a monochrome source. |
| Color | Color fades below −7 dB and disappears below −11 dB. |
| Pictures/s | Compare incoming frames with displayed frames. Expect about 50 for PAL or 60 for NTSC. |
| CPU load | Each percentage refers to one core. A value near 100% can explain dropped frames. |
| Delay ms | Time from the last received sample to decoding and display. This excludes the camera and transmitter. |
| GS Temperature | Above 80 °C, the processor may slow down. |
