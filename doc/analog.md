# Analog video

Watch the picture of an analog 5.8 GHz FPV camera, without an analog receiver.

Select it in *Search & Connect -> Mode -> Analog*, then choose the channel or let the ground station [search](#search) for the camera.

You need an **RTL8812BU, RTL8822BU or RTL8812EU** adapter. USB 2 is enough. The mode is in all ground stations. So far it has been tested on the Oculus Go, the Radxa ZERO 3 and the Raspberry Pi 4 (PAL only) only, the RTL8812EU only on the Oculus Go.

## What to expect

- 60 (NTSC) or 50 (PAL) pictures per second. The ground station finds out by itself whether the camera sends NTSC or PAL.
- The picture is in color. With a weak signal the colors get coarser and paler and follow movements later. When the signal is too weak for color, the picture goes on in black and white.
- The resolution is 320x240 for NTSC and 384x288 for PAL. A 16:9 picture has as many pixels and is stretched by the display, see [Aspect](#aspect). With USB 3 there is a mode with finer detail, see [High detail](#high-detail).
- All 48 channels of the bands A, B, E, F, R and L are available.
- There is no sound.

## Keys

With the menu closed:

| Action | Arrow keys or buttons, Go touchpad | Oculus Go volume buttons |
| --- | --- | --- |
| Next channel | Right | Volume +, hold 0.3–5 s |
| Previous channel | Left | Volume −, hold 0.3–5 s |
| Open the menu | Up, Down or Enter | Short press |
| Start / stop recording | GS REC or G | Volume −, hold 5 s |
| Start / stop a [test recording](#test-recording) (Oculus Go only) | – | Volume +, hold 5 s |

The long holds act after 5 seconds, while the button is still held. The others act when it is released.

## Search

If you don't know the channel of the camera, choose *Search & Connect -> Search...*. The menu closes, a scale with all channels appears at the bottom, and the search goes up from the present channel. After the highest channel it goes on with the lowest one. It ends at the first camera with a strong signal, and you see its picture. Going through all channels takes about 2 seconds.

- To look for the next camera, press Enter twice: the menu opens with *Search...* selected.
- Any key stops the search. You are back on the channel you were on, also when no other camera is found.
- Bars show the strength of the signals. Cameras below the dashed line are too weak and are passed over. Wi-Fi networks and digital cameras do not stop the search.
- The search ends on the camera's own channel. When you see a camera from a channel beside its own, the search brings you to the right one.
- A strong camera can also be heard a few channels away from its own. The search does not stop at such a reflection: it passes over a camera when another one within 30 MHz is more than 20 dB stronger.

The [Spectrum](/doc/spectrum.md) mode shows all analog and digital signals of the band at once, with the channel names of the analog cameras.

## Picture

*Picture...* in the main menu. The picture behind the menu follows every change.

* *Aspect: 4:3 / 16:9*: the shape of the picture, see [Aspect](#aspect).
* *Upscaling: Smooth / Sharp*: how the small picture is enlarged to the screen. *Sharp* follows the edges, so letters and outlines are clearer. It is the default on Android, the headsets and the Radxa ZERO 3. On other Linux boards it is *Smooth*, which needs less processor time.
* *Detail: Normal / High*: finer detail with a USB 3 port, see [High detail](#high-detail).
* *Sharpness*, −2 to +2: more or less fine detail. The noisier the signal, the less is sharpened, so that the snow does not get stronger. −2 makes a noisy picture calmer, but blurred.
* *Brightness*, *Contrast*, −2 to +2.
* *Saturation*, −2 to +2: strength of the colors. −2 is black and white.

Change values with Left and Right. No setting adds detail that the camera did not send.

These settings do not apply to recordings, except the aspect. Fine details are always black and white, and colors are smoother than the picture, as on every analog screen.

## High detail

*Picture... -> Detail: High* receives twice as many samples. The picture then has twice as many columns, 640x480 for NTSC and 768x576 for PAL, and shows fine detail that is a flat grey otherwise. The number of lines that the camera sends stays the same, and so do the colors.

It is off by default, and it is new: so far it is tested on a PC with one PAL and one NTSC camera, and on a Raspberry Pi 4 with the NTSC camera.

- It needs an **RTL8812BU or RTL8822BU** in a **USB 3** port, with a USB 3 cable. When that is not possible, or the adapter does not work that way, you get the normal picture, and the status line says *Can not set USB3.0 mode, change Detail to Normal*. The menu then shows *High (needs USB 3)*. To try again, choose *Normal* and then *High*. The RTL8812EU and the Oculus Go have USB 2 only.
- It only helps with a camera and a video transmitter that send such fine detail. With the tested NTSC camera all edges became clearly crisper, with the PAL camera only letters a little.
- It needs about twice the processor time. A Raspberry Pi 4 is fast enough. The Radxa ZERO 3 is not tested.
- On Linux boards *Upscaling: Sharp* and *Sharpness* have no effect with it.
- The adapter always starts with USB 2. It disconnects once and comes back with USB 3, which takes a few seconds, and Android may ask for the USB permission again. It keeps USB 3 until it is unplugged, also in the other modes.
- On the PC a few lines of the picture were lost about every 10 seconds, because USB 3 pauses for a moment now and then.
- USB 3 can disturb 2.4 GHz radios nearby, such as a remote control.

## Aspect

*Picture... -> Aspect: 4:3 / 16:9*, 4:3 by default. Set it to what the camera sends. Many cameras can send a 16:9 picture (on the Caddx Turtle V2 it is *TV Ratio* in the camera's own menu), but they squeeze it into the same 4:3 signal, so the ground station cannot find out by itself. When round things look tall and narrow, choose 16:9.

The aspect also applies to recordings. MP4 files keep the 4:3 picture and tell the player to show it as 16:9.

## Recording

The ground station records what you see to an AVI file, 35 to 100 MB per minute: PAL and color take more. A new file starts every 50 MB, and when the camera changes between NTSC and PAL or you change the [aspect](#aspect) or the [detail](#high-detail). Changing the channel does not end the recording, choosing another mode does. While no video is received, nothing is recorded.

The Raspberry Pi 4 has a hardware encoder and records to MP4 files (H.264) instead, 15 to 110 MB per minute. This also keeps up with the high detail, where the processor is too slow for AVI. If it does not keep up all the same, every second picture is recorded for a while.

Watch the recordings in *Ground Station Settings -> Playback*, see [Playback](/doc/playback.md).

## Test recording

Only on the Oculus Go. It keeps what the adapter received before it becomes a picture, so that the reception can be improved later with a real flight or drive. It is not needed for normal use, and such a file cannot be played.

- Hold **Volume +** for 5 seconds to start it, and again to stop it. The status line shows ```TEST REC```. The normal recording runs along, to see what you saw.
- It takes 1.8 GB per minute. It stops by itself after 2 minutes, and when less than 500 MB are free.
- The files are in ```Movies/esp32-cam-fpv``` next to the videos, with the same time in the name and the ending ```.iq```. The ground station does not list them. Copy and delete them from a PC, for example with ```adb pull``` and ```adb shell rm```. The headset may show the space as free only after a restart.

## Status line

* ```A3 5825 MHz``` Channel
* ```Searching``` The [search](#search) is running. The channel is the one it is at
* ```NTSC 60 FPS``` Type of the video and pictures received per second. It falls when the signal is lost for a moment or the adapter loses samples. A red ```No video``` means that there is no analog camera on this channel. When the signal is lost, the picture goes on for three seconds as snow, like in analog goggles, and is back at once if the signal returns. After that the last good picture stays on the screen, with a red frame that marks it as an old one, also on another channel and during a search, until a camera is received again or the mode is changed
* ```60``` Pictures per second that reached the display. When it is lower than the number before it, pictures were received but not shown: the ground station is too slow, or the display has a lower refresh rate than the camera. It turns red after a second below the rate of the camera, 60 for NTSC and 50 for PAL. 59 and 49 are not red, because the count can be one short
* ```GS REC``` The ground station is recording
* ```TEST REC``` A [test recording](#test-recording) is running. ```TEST NOT RECORDING!```: it could not be written, or there was no adapter

The bar in the bottom left corner shows the strength of the signal at the better antenna (RTL8812EU: at the first antenna while only that one is used). It is full with the camera in the same room and gets shorter with the distance. When it is nearly empty, the picture is about to break up. It is empty without video.

## Statistics

When the picture is bad or late, *Menu -> Debugging -> Toggle Statistics* shows why. The lines follow the way of the signal: adapter, reception, color, ground station. Look for the first bad one from the top. They change once a second. A ```-``` means that there is nothing to measure.

| Line | Example | Meaning | When it is bad |
| --- | --- | --- | --- |
| Samples | ```5.00 of 5 MS/s``` | Samples received and needed. 10 are needed with [High detail](#high-detail) | Less than needed: the USB is too slow. Unplug other USB devices, use another port or cable, or *Detail: Normal* |
| USB busy | ```91 %, max 96 %``` | Part of its time that the adapter needs to send the samples: mean and longest. With USB 2 it is always near the limit | More than 100 %: samples are lost, seen as short dashed lines. Same as above |
| Lost blocks | ```USB 0, GS 0``` | Blocks of samples lost in the last minute. USB: they never arrived. GS: they arrived, but the ground station was too slow to use them | USB: same as above. GS: see *CPU load* |
| Gain A/B | ```38/40 of 66 dB``` | Gain of the receiver for antenna A and B | 66: nothing or only a weak signal. 0: the camera is too close |
| Level A/B | ```34/39 dB``` | Strength of everything on the channel, above the noise of the receiver | Below about 8 the picture breaks up: too far, or a bad antenna. High without a video: something else sends on this channel |
| SNR A/B | ```31/33, both 35 dB``` | Quality of the video from each antenna, and of both together | One much lower than the other: check this antenna. Low with a high *Level*: another transmitter or reflections disturb it |
| Sync | ```99 %, 0 relocks``` | Lines received well, and how often the video had to be found again in the last minute. ```lost, snow```: gone for less than three seconds. ```no video```: no analog camera found | Many relocks with a good *SNR*: the camera or its transmitter breaks off, for example because of its power supply |
| Sync/burst MHz | ```2.12/0.20``` | Size of the sync pulse and of the color burst in the signal. The tested cameras have a sync pulse of 1.8 to 2.1 | Another size of the sync pulse: brightness and noise are not as usual, because of the video transmitter. Almost no burst: the camera sends black and white |
| Color | ```100 %, burst 13 dB``` | How much of the color is shown, and how clear its signal is | Color gets paler below −7 dB and is off below −11 dB. With a burst as usual the signal is too weak |
| Pictures/s | ```PAL 50, shown 49``` | Pictures received and shown per second | Fewer received than 50 (PAL) or 60 (NTSC): see the lines above. Fewer shown than received: see *CPU load* and the refresh rate of the display |
| CPU load % | ```62+30, USB 14``` | Processor time of the decoder and of the USB, in percent of one core. The decoder has up to three threads | One of them near 100: the ground station is too slow. Use *Detail: Normal* and *Upscaling: Smooth* |
| Delay ms | ```3, screen 21``` | Time from the last sample of a picture until it is decoded, and until it is on the display. Camera and transmitter are not included. ```screen -```: this display does not tell the time, as on the Oculus Go when the video goes to the screen directly | The first one high: see *CPU load*. Only the second one high: the display, see [Latency](#latency) |
| GS Temperature | ```58C``` | Temperature of the processor | Above 80 it may get slower |

With an RTL8812EU, the second number of *Gain*, *Level* and *SNR* is ```-``` while only antenna A is used.

The graphs on the left show the last minute, one bar per second, so you can look at them after the flight or after a bad moment:

| Graph | Shows |
| --- | --- |
| SNR A, SNR B | Quality of the video from each antenna, in dB |
| Lines | Lines received well, in percent |
| FPS | Pictures received |
| Shown | Pictures shown |
| Lost | Samples lost, in percent, for all reasons |

A dip in *SNR* and *Lines* without *Lost* is the radio. A bar in *Lost* is the USB or a ground station that is too slow. A dip in *Shown* alone is the display or the ground station.

They start again when you change the channel.

## Latency

On a Radxa ZERO 3 with an NTSC camera, half of the measured pictures were on the screen within 61 ms, see [Latency](/doc/latency.md#radxa-zero-3w-gs-analog-monitor). With 50 Hz it takes about 10 ms longer, and one of six pictures is not shown.

On a Raspberry Pi 4 with a PAL camera it was 72 ms, see [Latency](/doc/latency.md#raspberry-pi-4-gs-analog-monitor-hdmi-1280x720).

For this, leave *Refresh rate* on *Auto* in *Ground Station Settings -> Display Settings -> Screen*. The display then runs at the rate of the camera, 59.94 Hz for NTSC and 50 Hz for PAL, if it offers this rate. The ground station also keeps it in step with the camera, on a Radxa only for NTSC. The screen goes dark for a moment when the first camera is found, so switch the camera on before you fly. With a fixed refresh rate none of this happens, and the latency is higher.

## Good to know

- The mode needs almost all of what USB 2 can carry. On a Radxa, unplug other USB devices such as a network adapter or a card reader from the hub that the Wi-Fi adapter is on. With a USB network adapter in use, a Radxa ZERO 3 lost more than half of the samples: the picture was full of snow, or there was none.
- On a Raspberry Pi 4 all USB ports share this. A wireless keyboard and a USB stick may stay plugged in, tested with an RTL8812BU. Other devices that send much data may not.
- A digital video transmitter close to the channel of the camera disturbs the picture and can lead the search to a wrong channel. An OpenIPC camera on 5805 MHz made the picture of an analog one on A3 (5825 MHz) unusable in the same room.
- Tested with one NTSC and one PAL camera close to the receiver. Weaker signals were tested too, down to the point where the picture has much noise but is still readable, always with a camera that stands still. The range compared to an analog receiver is not known, so check it on the ground before you fly with it.
- The picture comes from both antennas of the adapter. When one of them loses the signal, the other one goes on, so point them in different directions. The RTL8812EU uses the second antenna only while the first one has a weak signal or no video.
- The mode replaces the program inside the adapter while it runs. It is held in memory only: choosing another mode or unplugging the adapter restores the normal one.
