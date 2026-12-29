# Radxa Zero 3W/3E Ground Station

Preparing SD Card for **Radxa Zero 3W** GS: [/doc/software_for_radxa.md](/doc/software_for_radxa.md)

Note: Joystick and keys wiring is compatible with **RubyFPV**. GS built for **RubyFPV** can be used with **hx-esp32cam-fpv** at the same time with dualboot SD Card.

Hold **Air Rec** button on powerup to boot **hx-esp32-cam-fpv** software. Hold **GS Rec** or **Center** button on powerup to boot **RubyFPV** software. If no buttons are pressed, last software is loaded on reboot.

STL files for 3D printing **Radxa Zero 3W** GS enclosure on Thingiverse: https://www.thingiverse.com/thing:6847533

![alt text](/doc/images/radxa3w_gs1.jpg "radxa3w_gs1.jpg")
![alt text](/doc/images/radxa3w_gs2.jpg "radxa3w_gs2.jpg")
![alt text](/doc/images/radxa3w_gs3.jpg "radxa3w_gs3.jpg")
![alt text](/doc/images/radxa3w_gs4.jpg "radxa3w_gs4.jpg")
![alt text](/doc/images/radxa3w_gs5.jpg "radxa3w_gs5.jpg")
![alt text](/doc/images/gs_pinout_radxa.png "gs_pinout_radxa")

It is highly recommended to install cooling fan [/doc/connecting_fan.md](/doc/connecting_fan.md)

Radxa Zero 3W pinout for reference: [https://docs.radxa.com/en/zero/zero3/hardware-design/hardware-interface](https://docs.radxa.com/en/zero/zero3/hardware-design/hardware-interface)

**Bill of materials:**

| Position | Name                             | Quantity |
|----------|----------------------------------|----------|
| 1        | Radxa Zero 3W                    | 1        |
| 3        | DC-DC 5V 2A                      | 1        |
| 3        | DC Female Connector              | 1        |
| 4        | USB Type C OTG Male Connector    | 1        |
| 5        | USB 2.0 HUB                      | 1        |
| 6        | RTL 8812AU                       | 2        |
| 7        | U.fl to SMA Coax Cable           | 4        |
| 8        | 2.4Ghz+5.8Ghz Dipole Antena      | 4        |
| 9        | 4-Position Joystick              | 1        |
| 10       | Button                           | 2        |
| 11       | Resistor 1kOhm                   | 1        |
| 12       | 25x25x8mm Fan                    | 1        |
| 13       | Heatsink                         | 1        |
| 14       | 8+GB MicroSD Class A1 Card       | 1        |
| 15       | Fan PWM Control board (optional) | 1        |
| 16       | USB Female Connector (optional)  | 2        |
| 17       | USB-LAN adapter*                 | 1        |

*USB-LAN adapter is required for software installation.*

# Video mode and refresh rate

**Ground Station Settings... → Display Settings... → Screen...** has two settings for the HDMI output:

- **Video Mode**: 1280x720 or 1920x1080.
- **Refresh rate**: one of the rates that the goggles or monitor offer in this size, for example 50 or 60 Hz, or one of the two **Auto** settings below. The item is hidden if there is only one.
  - **Auto / Min latency** (default): shows the newest picture as soon as possible. A picture that is a little late is replaced by the next one.
  - **Auto / Even motion**: every picture gets its own refresh, so that hardly any is lost. This adds up to one refresh of latency, about 16 ms at 60 Hz.

A new mode is used at once, without a restart. Goggles can stay dark for a few seconds, so do not change it in flight. Then choose **Keep**; without an answer, the old mode returns after 15 seconds. The *Auto* settings do not ask.

With both **Auto** settings the display follows the camera in every mode (ESP32, OpenIPC, Analog, Walksnail Avatar). It uses the highest rate that shows every picture for the same time, so that movement is smooth:

Camera | Display with 50 and 60 Hz
------ | -------------------------
30 or 60 pictures per second | 60 Hz
25 or 50 pictures per second, PAL | 50 Hz
120 pictures per second | 60 Hz, every second picture is shown
NTSC | 59.94 Hz
Any other, for example 40 pictures per second | The rate does not change

- The display changes a few seconds after the first pictures of a camera and is dark for a moment. Switch the camera on, and change its frame rate, before you fly.
- Lost pictures or lost reception do not change the rate, and neither does playback.
- With a fixed rate the display never changes by itself. Choose one if your goggles stay dark at another rate.

The **Display** line on the same page shows the mode in use. **fast path** after it means that the video goes to the screen without the GPU, which gives the lowest latency. Lens correction, image stabilization and VR mode need the GPU and switch the fast path off, and so does *Image Flip* with OpenIPC cameras.
