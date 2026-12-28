# Raspberry Pi 4 Ground Station

> [!NOTE]
> Support for Raspberry Pi 2 and 3 was dropped in version 0.7.5: they are not powerful enough to handle the new features.

Preparing SD Card for **Raspberry PI GS**: [/doc/software_for_rpi.md](/doc/software_for_rpi.md)

For a desktop-style Raspberry Pi setup, the Ground Station software can also be built and run on Ubuntu: [/doc/running_gs_on_ubuntu.md](/doc/running_gs_on_ubuntu.md)

> [!IMPORTANT]
> The display has to be connected to the HDMI connector next to the USB-C power connector (*HDMI0* on the board).

On a Raspberry Pi 4 the resolution and the refresh rate of the display can be changed in the menu, see [Video mode and refresh rate](/doc/ground_station_radxa_zero_3.md#video-mode-and-refresh-rate).

## Joystick and buttons

Joystick and keys wiring is compatible with **RubyFPV**. GS built for **RubyFPV** can be used with **hx-esp32-cam-fpv** by swapping SD card, or with a dualboot SD card.

With a dualboot SD card, hold **Air Rec** button on powerup to boot **hx-esp32-cam-fpv** software. Hold **GS Rec** or **Center** button on powerup to boot **RubyFPV** software. If no buttons are pressed, last software is loaded on reboot.

The numbers next to the joystick and the buttons are GPIO numbers, not header pin numbers. Use a DC-DC converter that can supply 5V 3A.

![alt text](/doc/images/gs_pinout.png "gs_pinout")

It is highly recommended to install cooling fan [/doc/connecting_fan.md](/doc/connecting_fan.md)
