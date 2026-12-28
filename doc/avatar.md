# Walksnail Avatar

Watch the picture of a Walksnail Avatar video transmitter (VTX) on the ground station, without the Avatar goggles.

Select it in *Search & Connect -> Mode -> Walksnail Avatar*, then [pair](#pairing) the ground station with your VTX once.

You need an **RTL8812BU, RTL8822BU or RTL8812EU** adapter. All ground stations have the mode: Android, Oculus Go, Oculus Quest, Raspberry Pi and Radxa. So far it has been tested on the Oculus Go, with an RTL8812EU and an RTL8812BU adapter, and on the [Raspberry Pi 4](#raspberry-pi-4), with an RTL8822BU, each time with one VTX at 1080p, 60 frames per second, on 5735 MHz.

The mode exists thanks to **[AVATAR-OPENRF](https://github.com/Fire18Parrot/AVATAR-OPENRF)** by Fire18Parrot. That project worked out how the Avatar radio link works and showed that an RTL8812EU can receive it. It also has its own Android app and Linux program, which can do more, for example send video to the goggles.

> **The ground station transmits in this mode.** The VTX only sends video while it hears its goggles, so the adapter takes their place. Check that you may transmit on these frequencies where you are, and use the mode only with your own VTX.

## What to expect

- 1080p video at 60 frames per second, in H.265, as the VTX sends it.
- The video comes as good as the link allows, without a setting. An RTL8812BU or RTL8822BU receives everything that the VTX sends: up to 24 Mbit/s with a good signal. When the signal gets weaker or the processor is too busy, the ground station asks the VTX for less at once, so that the picture gets coarser instead of breaking up, and for more again when the signal is good for some seconds.
- An RTL8812EU receives everything too, but only up to 16 Mbit/s. It uses one antenna at a time, the one with the stronger signal, so an RTL8812BU has the better reception with a weak signal.
- The OSD of the flight controller is shown. The VTX loses about a quarter of its data in this mode, which the ground station repairs. A text that changes can be incomplete for a second.
- When a part of a picture is lost on the way, this part shows the picture before for a moment. The recording has the same complete pictures.
- When the signal is lost, the last picture stays on the screen with a red frame, and the ground station connects again by itself. When you switch the VTX off and on, the picture comes back 10 to 20 seconds later.
- There is no sound. The VTX is bound and its channel is set with its goggles. The settings of its camera can be changed [here](#picture) as well.

## Pairing

The VTX only answers the goggles it is bound to. The ground station listens to them once to learn the IDs of both. The binding between VTX and goggles stays as it is.

1. Switch on the VTX and the goggles, and wait until the goggles show the picture.
2. Choose *Search & Connect -> Pair...*. The ground station goes through all channels until it hears the goggles.
3. When it asks you to, switch the goggles off. The picture appears a few seconds later.

The IDs are saved and shown below *Pair...*. To use another VTX, pair again.

**Leave the goggles off while you use this mode.** Two senders with the same ID would disturb each other. The ground station listens before it sends, and shows ```Switch off your Avatar goggles``` while it hears them.

## Settings

* *Search & Connect -> Channel*: 5735, 5770, 5805 or 5839 MHz. Choose the channel that the goggles and the VTX are set to.
* *Picture...*: the settings of the camera, see [Picture](#picture).
* *VTX Settings...*: power, standby and how the VTX itself records, see [VTX Settings](#vtx-settings).
* *Ground Station Settings -> Wifi and UART Settings -> TX Adapter: auto / Wifi Adapter 1 / Wifi Adapter 2*: which adapter this mode uses when two are connected, to receive and to transmit. The line at the bottom of the page shows the one in use. *auto* takes a suitable one. When the chosen one is missing or does not work with this mode, a suitable one is used as well. ESP32 RAW and OpenIPC WFB-ng use the same setting for the adapter that transmits.
* *Ground Station Settings -> Wifi and UART Settings -> Adapter 1 TX Power / Adapter 2 TX Power: 5 to 63*: how strongly each USB adapter of the ground station transmits, 45 until you change it. All modes use the same two values. The number is a step of the chip and no unit, so the same number can be more power with another adapter. It does not change the power of the VTX. When the VTX is far away, too little power ends the video although its own signal would still be good. Very high values can distort the signal of some adapters, and then the VTX hears it worse: compare the line *VTX* in the [Statistics](#statistics).

Lens correction, image stabilization and the other display settings are in *Ground Station Settings*, as in every mode.

### Picture

These are the settings of the camera in the VTX, as in the menu of the goggles. The ground station has its own values for them, as every pair of goggles does, and sends all of them each time the VTX connects. So what you set on the goggles does not count here, and what you set here does not count there: when you use the goggles again, they send their own values. The values here are first those that new goggles have. Each VTX has its own values: when you pair another one, it starts with those of new goggles, and the first one gets its values back when you pair it again.

A change shows in the picture after about a second. *Waiting for the VTX* below the list means that it has not confirmed everything yet, for example because it is off.

* *Resolution*: 720p or 1080p with 60 or 100 pictures per second. The line shows what the VTX sends now. The video stops for 5 to 15 seconds while the VTX changes it. With 100 pictures per second there is less data for each one.
* *Flip Vertically: On / Off*: choose *On* when the camera is mounted upside down. The VTX turns the picture itself, so recordings are right as well.
* *Scene: Day / Race / Night*
* *Exposure: -1 to +1 EV*
* *Saturation* and *Sharpness: 1 to 10*, 5 is usual
* *White Balance: Auto, 3000 to 7500 K*
* *3DNR: Off / Low / Medium / High / Auto*: noise reduction. *Off* leaves much grain in dark parts. The other choices differ only a little.
* *Aspect: 4:3 / 16:9 / 4:3 Full*
* *Anti-Flicker: On / Off*: against stripes under electric light
* *Shutter: Auto, 1/60 to 1/8000 s*, *ISO: Auto, 100 to 51200*, *ISO Mode: Highest / Fixed* and *2DNR: Off / Low / Medium / High*: for the Moonlight camera. An Avatar V2 1S takes them, but its picture does not change.
* *Reset to Defaults*: gives all lines above their first values again, but for *Resolution* and *Flip Vertically*.

### VTX Settings

*Waiting for the VTX* and saving work as on the page *Picture*, also for each VTX on its own.

* *VTX Power: 25 / 200 / 350 / 500 / 700 mW*. It is 25 mW until you change it, enough for a test on the bench but not for a flight. Small VTXs do not have the highest ones. More power needs more cooling, and the local rules may allow less.
* *Standby Until Armed: On / Off*: *Off* until you change it. With *On*, the VTX sends with little power until the flight controller is armed, and stays cooler. With *Off* it sends with full power at once.
* *Overwrite Old Files: On / Off*: what the VTX does when its memory is full.
* *File Length: 5 / 10 / 30 min / One File*
* *Recorded Stabilization: On / Off*, *Recorded Saturation* and *Recorded Sharpness: 1 to 10*: for the recording in the VTX, with the Moonlight camera.
* *Reset to Defaults*: gives all settings of this page their first values again, also *VTX Power: 25 mW*.

Formatting the memory and resetting the VTX are left out on purpose. Use the goggles for that.

## Recording

The ground station records the video as it was received to an MP4 file, 10 to 35 MB per minute, or up to 190 MB with an RTL8812BU or RTL8822BU. When you change the resolution, it goes on in a new file. The OSD is not in it. Start and stop it with GS REC or G, on the Oculus Go by holding Volume − for 5 seconds.

Watch the recordings in *Ground Station Settings -> Playback*, see [Playback](/doc/playback.md).

The VTX can also record in its own memory. Start and stop that with AIR REC or R, on the Oculus Go by holding Volume + for 5 seconds. ```AIR REC``` in the status line shows that the VTX records, about a second after the key. Without a connection the key does nothing.

## Status line

* ```5735 MHz``` Channel
* ```-52/-55dBm``` Strength of the signal at antennas A and B, within about 3 dB. Red when both are below -80 dBm. Not shown with an RTL8812EU
* ```1080p 60 FPS``` Height of the picture and pictures received per second. A red ```No video``` means that the VTX is not received
* ```60``` Pictures per second that reached the display. It turns red when this is lower than the number before it for more than a second: the ground station is too slow, or its display has a lower refresh rate than the video, for example 72 Hz with 100 pictures per second
* ```2.0 Mbit/s``` Video received
* ```VTX 49 C``` Temperature of the VTX
* ```AIR REC``` The VTX records in its own memory. It tells that itself, so a recording that began before the connection is shown as well

A message below the status line shows what the ground station is waiting for, for example ```Pairing: switch on the goggles and the VTX``` or ```Walksnail Avatar needs an RTL8812BU, RTL8822BU or RTL8812EU adapter```.

The bar in the bottom left corner shows the quality of the link. It is full when the signal is clear enough for the best video. It gets shorter when the signal gets weaker or is disturbed, and when parts of the video are lost; it is empty when a quarter of them is.

## Statistics

When the picture is bad, *Ground Station Settings -> Debugging -> Toggle Statistics* shows why. The lines follow the way of the video. Look for the first bad one from the top. They change once a second. A ```-``` means that there is nothing to measure.

| Line | Example | Meaning | When it is bad |
| --- | --- | --- | --- |
| Link | ```video, call 1``` | Whether video arrives, and how often the VTX was called since the start. ```no video```: there is a signal, but nothing that can be read. ```no VTX```: no signal | The number of calls goes up: the connection broke |
| Signal A/B | ```-52/-55 dBm``` | Strength at antennas A and B. Not with an RTL8812EU | One much lower than the other: check this antenna |
| Gain A/B | ```21/24 dB``` | Gain of the receiver. The most is 56 | 0: the VTX is too close |
| Quality | ```22 dB, worst 21``` | Distance of the signal from its noise, now and the worst in this second. 20 dB are needed for the best video, 13 for the next one, 8 for the slowest | Low with a strong *Signal*: something else sends on this channel, or reflections |
| Modulation | ```64-QAM, sent once``` | How the VTX sends. From the best picture to the safest: 64-QAM, 16-QAM, QPSK, QPSK sent 3 times. The ground station chooses it | |
| Video Mbit/s | ```21.4 of 23.5``` | Video received, and what there is room for with this modulation | Much less than there is room for: the VTX does not hear the ground station well, see *VTX* |
| Rate changes | ```1 down, 1 up``` | How often the ground station changed the modulation in the last minute | Many: the signal changes a lot |
| Lost blocks | ```12 of 33480``` | Blocks of video missing in the picture, in the last minute. 100 are about 0.2 seconds | See the next line for the reason |
| Air/USB/GS | ```12/0/0``` | Blocks that could not be read in the last minute, by the reason: the signal, the USB, and a processor that is too slow. When the VTX sends each block several times, they may not be missing in the picture | USB: use another port or cable, and nothing else on the same hub. GS: close other apps, let the device cool down |
| Beacons | ```140/s, 0 missed``` | What the ground station sends to the VTX per second, and how many were too late in the last minute. 93 when the ground station has asked for the least video | Many missed: the USB or the processor is too busy |
| VTX | ```hears 23 dB, 62 C``` | How clearly the VTX hears the ground station, and its temperature | Below about 5 dB the connection may break: raise the *TX Power* of the adapter |
| Rx/Dec/Shown | ```60/59/58 FPS``` | Pictures per second that were received, that the video decoder gave out, and that reached the display | Fewer received: see the lines above. Fewer decoded: the decoder of the device is too slow. Fewer shown: the display has a lower refresh rate, or the device is too busy |
| GS load | ```62 %, 7 ms``` | How busy the threads for the radio signal are, and how late the oldest part of the signal came to them | Near 100 %: the ground station chooses less video by itself |
| GS Temperature | ```58C``` | Temperature of the ground station | |

The graphs on the left show the last minute, one bar per second: strength of the signal, its quality (the worst of each second), video, lost blocks in percent, pictures received and load. A dip in *SNR* together with *Signal* is the distance or an antenna; a dip in *SNR* alone is a disturbance; a bar in *Lost* without a dip is the USB or the processor.

## Raspberry Pi 4

The mode needs a processor clock of 1500 MHz, the usual one of a Raspberry Pi 4. The SD card image of RubyFPV lowers it to 1000 MHz: set `arm_freq=1500` in `/boot/config.txt` and restart, and make sure that the board has a heatsink or a fan. In the test it reached 63 °C.

- The video comes with up to 16 Mbit/s, all 60 pictures per second. The ground station also tries 24 Mbit/s from time to time, but the processor does not keep up with that, and it goes back by itself.
- The display shows 48 to 56 of the 60 pictures: they arrive unevenly, and with a 60 Hz display two of them sometimes fall between two refreshes. The recording has all of them.
- Lens correction, VR mode and image stabilization were not tested in this mode.

A Radxa has not been tested.

## Good to know

- The VTX gets hot without a propeller's wind. Point a fan at it on the bench, and watch its temperature in the status line.
- The mode needs almost all of what USB 2 can carry. Do not connect other devices that send much data to the same hub.
- An RTL8822BU also has Bluetooth. When a computer uses it, the video is disturbed. An RTL8812BU has none.
- The range is not known, neither that of the video nor that of the uplink. Check it on the ground, and do not fly farther than you can without video.
