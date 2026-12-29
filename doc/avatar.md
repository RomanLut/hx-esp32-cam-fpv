# Walksnail Avatar

<img src="images/walksnail_avatar_hd_mini_1s_lite.png" width="420" alt="Walksnail Avatar HD Mini 1S Lite kit with camera, video transmitter, antenna and accessories">

Watch live video from your **Walksnail Avatar video transmitter (VTX)** without goggles or a VRX. The ground station shows the flight controller’s on-screen display (OSD). Audio isn’t supported.

## Pairing

Plug in an **RTL8812BU**, **RTL8822BU** or **RTL8812EU** USB Wi-Fi adapter. USB 2 is enough.

**RTL8812BU and RTL8822BU give the best picture**, with video up to **24 Mbit/s**. They receive with both antennas at once. **RTL8812EU** is limited to **16 Mbit/s** and uses one antenna at a time, switching to the stronger one.

Tested with firmware version **39.44.27** on the VTX and the VRX.

Only the **20 MHz** video signal is supported. The **40 MHz** mode isn’t, with any adapter.

Open **Search & Connect → Mode → Walksnail Avatar**.

Pairing can take up to a minute.

### Pairing air unit to this GS

**Binding replaces the VTX’s current pairing.** To keep using your goggles, follow the [goggles instructions](#keep-your-existing-goggles-pairing) instead.

1. Turn on the VTX and leave any goggles off.
2. Select **Search & Connect → Bind VTX**.
3. When prompted, press the **bind button** on the VTX. Its LED should turn red. Keep the VTX powered on while it restarts and the ground station checks the video.

### Clone existing Avatar goggles or VRX pairing

1. Turn on the VTX and goggles and wait until you see video in the goggles.
2. Select **Search & Connect → Clone Goggles Pairing**.
3. When prompted, turn off the goggles.

**Never use the goggles and the ground station at the same time.** Both send to the VTX with the same ID and disturb each other. Turn off one before you turn on the other.

If you change channels with the goggles, select the same frequency under **Search & Connect → Channel**. The ground station supports **5735, 5770, 5805 and 5839 MHz**.

## Picture

In Avatar system, Camera setings are stored on googles/VRX. 

The ground station saves camera and VTX settings separately for each VTX and applies them when it connects. Your goggles keep their own settings.

## VTX settings

Set the air unit’s transmit power under **VTX Settings → VTX Power**. To set the ground station’s transmit power, open **Ground Station Settings → Wifi and UART Settings** and select **TX Power** for the adapter you use.

The ground station continuously sends feedback to the air unit, which uses it to adjust transmission settings and video quality.

## Recording

| Record on | Key or button | Oculus Go |
| --- | --- | --- |
| Ground station | G or GS REC | Hold Volume − for 5 seconds |
| VTX | R or AIR REC | Hold Volume + for 5 seconds |

Use the same control to stop recording. **AIR REC** in the status line confirms the VTX is recording.

The ground station saves the video as an MP4 file without the on-screen display (OSD).

## Choose a USB adapter

With two USB adapters connected, choose which one communicates with your Avatar VTX under **Ground Station Settings → Wifi and UART Settings → TX Adapter**. Select a model or leave **auto** selected. 

## Radxa ZERO 3

The Radxa ZERO 3 runs at **16 Mbit/s** with any adapter. Its processor can’t keep up with 24 Mbit/s, so the ground station tells the VTX to use a lower bitrate.

## Statistics

Open **Ground Station Settings → Debugging → Toggle Statistics**.

| Reading | How to interpret it |
| --- | --- |
| Signal A/B | If one antenna consistently reads much lower, check its connection. |
| Quality | Low quality with a strong signal suggests interference or reflections. |
| Video Mbit/s | Bitrate drops automatically when the signal weakens or the processor gets too busy. Expect up to 24 Mbit/s on RTL8812BU and RTL8822BU, or 16 Mbit/s on RTL8812EU. |
| Lost blocks | Check **Air/USB/GS** to see where data was lost in the last minute. |
| Air/USB/GS | Air points to the radio link. For USB losses, check the cable and avoid sharing the hub with high-bandwidth devices. For GS losses, check processor load and cooling. |
| VTX | Shows how well the VTX hears the ground station. Below about 5 dB, the connection may drop even if the video signal is strong. |
| Rx/Dec/Shown | Compares received, decoded and displayed frames per second. A slow decoder or a lower display refresh rate can limit what you see. On Radxa ZERO 3 and Raspberry Pi 4, set **Refresh rate** to one of the **Auto** settings to keep the display in step with the VTX. |

---

This mode builds on [AVATAR-OPENRF](https://github.com/Fire18Parrot/AVATAR-OPENRF) by Fire18Parrot and additional reverse engineering of the Walksnail Avatar protocol.
