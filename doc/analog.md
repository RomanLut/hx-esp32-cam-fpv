# Analog video

Watch the picture of an analog 5.8 GHz FPV camera, without an analog receiver.

Select it in *Search & Connect -> Mode -> Analog*, then choose the channel or let the ground station [search](#search) for the camera.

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

## Search

If you don't know the channel of the camera, choose *Search & Connect -> Search...*. The menu closes, a scale with all channels appears at the bottom, and the search goes up from the present channel. After the highest channel it goes on with the lowest one. It ends at the first camera with a strong signal, and you see its picture. Going through all channels takes about 2 seconds.

- To look for the next camera, press Enter twice: the menu opens with *Search...* selected.
- Any key stops the search. You are back on the channel you were on, also when no other camera is found.
- Bars show the strength of the signals. Cameras below the dashed line are too weak and are passed over. Wi-Fi networks and digital cameras do not stop the search.
- The search ends on the camera's own channel. When you see a camera from a channel beside its own, the search brings you to the right one.
- A strong camera can also be heard a few channels away from its own. The search does not stop at such a reflection: it passes over a camera when another one within 30 MHz is more than 20 dB stronger.

The [Spectrum](/doc/spectrum.md) mode shows all analog and digital signals of the band at once, with the channel names of the analog cameras.

## Color

*Color: On / Off* in the main menu, on by default. Fine details are black and white, and colors are smoother than the picture, as on every analog screen.

## Recording

The ground station records what you see to an AVI file, 35 to 100 MB per minute: PAL and color take more. A new file starts every 50 MB, and when the camera changes between NTSC and PAL. Changing the channel does not end the recording, choosing another mode does. While no video is received, nothing is recorded.

Watch the recordings in *Ground Station Settings -> Playback*, see [Playback](/doc/playback.md).

## Status line

* ```A3 5825 MHz``` Channel
* ```Searching``` The [search](#search) is running. The channel is the one it is at
* ```NTSC 60 FPS``` Type of the video and pictures per second. A red ```No video``` means that there is no analog camera on this channel
* ```GS``` The ground station is recording

The bar in the bottom left corner shows the strength of the signal at the better antenna. It is full with the camera in the same room and gets shorter with the distance. When it is nearly empty, the picture is about to break up. It is empty without video.

## Good to know

- Tested with one NTSC and one PAL camera close to the receiver. A weaker signal was tested with a camera some rooms away, a very weak one only with noise added to recordings. The range compared to an analog receiver is not known, so check it on the ground before you fly with it.
- The picture comes from both antennas of the adapter. When one of them loses the signal, the other one goes on, so point them in different directions.
- The mode replaces the program inside the adapter while it runs. It is held in memory only: choosing another mode or unplugging the adapter restores the normal one.
