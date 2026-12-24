# Analog video

Watch the picture of an analog 5.8 GHz FPV camera, without an analog receiver.

Select it in *Search & Connect -> Mode -> Analog*, then choose the channel.

You need an **RTL8812BU or RTL8822BU** adapter. USB 2 is enough. The mode is in the Android, Oculus Go and Oculus Quest ground stations. So far it has been tested on the Oculus Go only.

## What to expect

- 60 (NTSC) or 50 (PAL) pictures per second. The ground station finds out by itself whether the camera sends NTSC or PAL.
- The picture is in color. With a weak signal the colors get coarser and paler and follow movements later. When the signal is too weak for color, the picture goes on in black and white.
- The resolution is 320x240 for NTSC and 384x288 for PAL.
- All 48 channels of the bands A, B, E, F, R and L are available.
- There is no sound.

## Keys

With the menu closed:

| Action | Arrow keys or buttons, Go touchpad | Oculus Go volume buttons |
| --- | --- | --- |
| Next channel | Right | Volume +, hold 0.3–3 s |
| Previous channel | Left | Volume −, hold 0.3–3 s |
| Open the menu | Up, Down or Enter | Short press |
| Start / stop recording | GS REC or G | Volume −, hold 3 s or longer |

If you don't know the channel of the camera, look for it in the [Spectrum](/doc/spectrum.md) mode: it shows the channel name of every analog camera it finds.

## Color

*Color: On / Off* in the main menu, on by default. Fine details are black and white, and colors are smoother than the picture, as on every analog screen.

## Recording

The ground station records what you see to an AVI file, 35 to 100 MB per minute: PAL and color take more. A new file starts every 50 MB, and when the camera changes between NTSC and PAL. Changing the channel does not end the recording, choosing another mode does. While no video is received, nothing is recorded.

Watch the recordings in *Ground Station Settings -> Playback*, see [Playback](/doc/playback.md).

## Status line

* ```A3 5825 MHz``` Channel
* ```NTSC 60 FPS``` Type of the video and pictures per second. A red ```No video``` means that there is no analog camera on this channel
* ```GS``` The ground station is recording

The bar in the bottom left corner shows the strength of the signal at the better antenna. It is full with the camera in the same room and gets shorter with the distance. When it is nearly empty, the picture is about to break up. It is empty without video.

## Good to know

- Tested with one NTSC and one PAL camera close to the receiver. A weaker signal was tested with a camera some rooms away, a very weak one only with noise added to recordings. The range compared to an analog receiver is not known, so check it on the ground before you fly with it.
- The picture comes from both antennas of the adapter. When one of them loses the signal, the other one goes on, so point them in different directions.
- The mode replaces the program inside the adapter while it runs. It is held in memory only: choosing another mode or unplugging the adapter restores the normal one.
