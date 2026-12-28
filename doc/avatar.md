# Walksnail Avatar

Watch the picture of a Walksnail Avatar video transmitter (VTX) on the ground station, without the Avatar goggles.

Select it in *Search & Connect -> Mode -> Walksnail Avatar*, then [pair](#pairing) the ground station with your VTX once.

You need an **RTL8812BU, RTL8822BU or RTL8812EU** adapter. The mode is in the Android, Oculus Go and Oculus Quest ground stations, not in the Linux ones (Radxa, Raspberry Pi). So far it has been tested on the Oculus Go only, with an RTL8812EU and an RTL8812BU adapter and one VTX at 1080p, 60 frames per second, on 5735 MHz.

The mode exists thanks to **[AVATAR-OPENRF](https://github.com/Fire18Parrot/AVATAR-OPENRF)** by Fire18Parrot. That project worked out how the Avatar radio link works and showed that an RTL8812EU can receive it. It also has its own Android app and Linux program, which can do more, for example change the settings of the VTX, and send video to the goggles.

> **The ground station transmits in this mode.** The VTX only sends video while it hears its goggles, so the adapter takes their place. Check that you may transmit on these frequencies where you are, and use the mode only with your own VTX.

## What to expect

- 1080p video at 60 frames per second, in H.265, as the VTX sends it.
- About 2 Mbit/s of video. Goggles receive much more, so the picture is coarser than in the goggles, mostly in movement.
- With [Video Quality: High](#settings), an RTL8812BU or RTL8822BU receives everything that the VTX sends: 24 Mbit/s with a good signal, and 16 or 8 Mbit/s when the signal is weaker or the processor is too busy. The ground station chooses that by itself. An RTL8812EU receives 3 to 5 Mbit/s.
- The OSD of the flight controller is shown. The VTX loses about a quarter of its data in this mode, which the ground station repairs. A text that changes can be incomplete for a second.
- When the signal is lost, the last picture stays on the screen, and the ground station connects again by itself. When you switch the VTX off and on, the picture comes back 10 to 20 seconds later.
- There is no sound. Of the settings of the VTX, only the [rotation](#settings) of the camera can be changed.

## Pairing

The VTX only answers the goggles it is bound to. The ground station listens to them once to learn the IDs of both. The binding between VTX and goggles stays as it is.

1. Switch on the VTX and the goggles, and wait until the goggles show the picture.
2. Choose *Search & Connect -> Pair...*. The ground station goes through all channels until it hears the goggles.
3. When it asks you to, switch the goggles off. The picture appears a few seconds later.

The IDs are saved and shown below *Pair...*. To use another VTX, pair again.

**Leave the goggles off while you use this mode.** Two senders with the same ID would disturb each other. The ground station listens before it sends, and shows ```Switch off your Avatar goggles``` while it hears them.

## Settings

* *Search & Connect -> Channel*: 5735, 5770, 5805 or 5839 MHz. Choose the channel that the goggles and the VTX are set to.
* *Uplink Power: Low / Medium / High*: how strongly the ground station transmits. It does not change the power of the VTX. When the VTX is far away, too little power ends the video although its own signal would still be good.
* *Video Quality: Standard / High*. *High* is experimental. Use *Standard* when you fly.
  * With an RTL8812BU or RTL8822BU, *High* receives the whole video. The VTX then sends each part of it only once, while with *Standard* it repeats them, so a weak signal disturbs the picture earlier. The ground station then asks the VTX for less video, but it does not change to *Standard* by itself.
  * With an RTL8812EU, *High* asks the VTX for about three times as much video. Now and then the VTX stops for about 10 seconds.
* *Camera Rotation: Unchanged / 180 / 0*: choose 180 when the camera is mounted upside down. The VTX turns the picture itself, so recordings are right as well. The ground station sends the setting each time it connects, and the picture turns a few seconds later. *Unchanged* sends nothing, and the VTX keeps what it was set to.

Lens correction, image stabilization and the other display settings are in *Ground Station Settings*, as in every mode.

## Recording

The ground station records the video as it was received to an MP4 file, 10 to 35 MB per minute, or up to 190 MB with *Video Quality: High* and an RTL8812BU or RTL8822BU. The OSD is not in it. Start and stop it with GS REC or G, on the Oculus Go by holding Volume − for 5 seconds.

Watch the recordings in *Ground Station Settings -> Playback*, see [Playback](/doc/playback.md).

## Status line

* ```5735 MHz``` Channel
* ```-52/-55dBm``` Strength of the signal at antennas A and B, within about 3 dB. Red when both are below -80 dBm. Not shown with an RTL8812EU
* ```1080p 60 FPS``` Height of the picture and pictures received per second. A red ```No video``` means that the VTX is not received
* ```2.0 Mbit/s``` Video received
* ```VTX 49 C``` Temperature of the VTX

A message below the status line shows what the ground station is waiting for, for example ```Pairing: switch on the goggles and the VTX``` or ```Walksnail Avatar needs an RTL8812BU, RTL8822BU or RTL8812EU adapter```.

The bar in the bottom left corner shows the quality of the link. It is full when the signal is clear enough for the best video. It gets shorter when the signal gets weaker or is disturbed, and when parts of the video are lost; it is empty when a quarter of them is.

## Good to know

- The VTX gets hot without a propeller's wind. Point a fan at it on the bench, and watch its temperature in the status line.
- The mode needs almost all of what USB 2 can carry. Do not connect other devices that send much data to the same hub.
- An RTL8822BU also has Bluetooth. When a computer uses it, the video is disturbed. An RTL8812BU has none.
- The range is not known, neither that of the video nor that of the uplink. Check it on the ground, and do not fly farther than you can without video.
- On the Oculus Go, a transmitting VTX and the adapter close to the headset slow down its own Wi-Fi.
- The mode replaces the program inside the adapter while it runs. It is held in memory only: choosing another mode or unplugging the adapter restores the normal one.
