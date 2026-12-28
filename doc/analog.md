# Analog video

Use your ground station’s USB Wi-Fi adapter to receive **5.8 GHz analog FPV video**. You don’t need a separate analog receiver. The ground station detects NTSC (60 fps) or PAL (50 fps) automatically. Audio isn’t supported.

![A camera and transmitter send video over 5.8 GHz to a Wi-Fi adapter connected to the ground station by USB.](images/analog/setup.svg)

## Find your camera

1. Plug in an **RTL8812BU**, **RTL8822BU** or **RTL8812EU** adapter. USB 2 is enough. Turn on the camera and video transmitter.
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

| Open the picture controls | Adjust the image |
| :---: | :---: |
| ![Analog main menu with Picture highlighted](images/analog/main.png) | ![Picture menu with aspect, upscaling, detail, sharpness, brightness, contrast and saturation controls](images/analog/picture.png) |

### Aspect

Some cameras transmit video in **4:3** and others in **16:9**. Select the aspect ratio that matches your camera’s output. This setting also applies to recordings.

For clearer text, try **Upscaling → Sharp**. If the picture stutters, choose **Smooth**. For a noisy picture, lower **Sharpness**.

### High detail

Leave **Detail** on **Normal** unless you have an RTL8812BU or RTL8822BU with a USB 3 port and cable. **High** can reveal finer edges but roughly doubles CPU use. The RTL8812EU and Oculus Go support Normal only.

<details>
<summary>Compare Normal and High resolutions</summary>

| Camera | Normal | High |
| --- | --- | --- |
| NTSC | 320 × 240 | 640 × 480 |
| PAL | 384 × 288 | 768 × 576 |

High captures twice as many samples per line.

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

**GS REC** means recording is active. The ground station saves AVI files, or H.264 MP4 files on a Raspberry Pi 4.

Watch clips under [Ground Station Settings → Playback](playback.md).

## Statistics

| Reading | How to interpret it |
| --- | --- |
| Samples | Expect 5 MS/s in Normal or 10 MS/s in High. A lower rate points to the USB connection. |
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
