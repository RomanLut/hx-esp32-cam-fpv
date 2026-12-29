# OSD Menu

## OSD Elements

The status line is at the top of the screen. Warnings and active recordings have a red background. An element without data yet shows ```?```.

Without reception the last received picture stays on the screen, in all modes. A red frame around it shows that it is an old one. It goes away only when the mode is changed or the ground station is restarted, and the flight OSD with it. The status line shows whether video is being received.

The status line, the link quality gauges and the margin from the screen edge are set in ```Menu -> Ground Station Settings -> GS OSD```.

### ESP32 air unit

![alt text](/doc/images/osd_elements.png "osd_elements")

From left to right:

* ```SPECTATOR``` (yellow) The camera is controlled by another GS, this GS only receives. See [Spectator mode](/doc/spectator_mode.md)
* ```AIR:-62``` Air unit RSSI in dBm
* ```GS:-58``` GS RSSI in dBm. With two wifi cards: ```GS:-58/-61```
* ```19%``` Wifi queue usage. Should be below 50%. Look for a free wifi channel if it turns red frequently
* ```8.5Mb``` Actual MJPEG stream bandwidth in Mbps (without FEC encoding). Wifi stream bandwidth = MJPEG stream bandwidth * FEC_n / FEC_k (2x for FEC 6/12)
* ```800x456 50fps``` Selected resolution and frame rate
* ```50``` FPS at GS. Red when frames were lost during the last second

The following elements appear only when needed:

* ```RC!``` Fewer than 10 RC packets per second are received
* ```STAB``` [Image stabilization](/doc/image_stabilization.md) is enabled
* ```BAT:75%``` Battery level of the GS device, red below 30% (Android and headsets only)
* ```NO PING!``` Air unit does not receive GS packets (configuration packets, uplink Mavlink) (Linux GS only)
* ```CHANNEL CONGESTED!``` More than 30% of the received wifi packets belong to other devices. Look for a free wifi channel
* ```SD SLOW!``` SD card on the air unit is too slow to record video, frames are skipped (Linux GS only)
* ```AIR REC``` Air unit is recording video to SD card
* ```GS REC``` GS is recording video
* ```GS NOT RECORDING!``` The GS recording ended by itself or could not start
* ```GS STORAGE FULL, NOT RECORDING!``` A GS recording needs 50 MB of free space to start, and ends when less than 20 MB are left
* ```GS STORAGE TOO SLOW, PICTURES MISSING!``` The GS recording goes on, but the storage could not take all pictures
* ```HQ DVR``` HQ DVR mode enabled
* ```GS:90C``` GS CPU temperature is 80°C or higher. Throttling and degraded performance may occur (Linux GS only, in all GS modes)
* ```GS HOT```, ```GS OVERHEAT!``` The GS device is hot and runs slower, or is close to switching off (Android 10 or newer and headsets, in all GS modes). On Oculus Go: the front panel reaches 48°C or 51°C; at 53°C the headset switches off
* ```Air:112C``` Air unit temperature is 110°C or higher (overheat)
* ```Incompatible Air Unit firmware. Please update!``` Air unit and GS versions do not match (Linux GS only)
* ```Displayport OSD Font Unexpected Format!``` The selected OSD font file can not be used
* ```OFF``` Camera is stopped by RC channel

### OpenIPC camera

In the OpenIPC modes (WFB-ng and APFPV) the status line shows, from left to right:

* ```CH161``` Wifi channel. During a camera search, the channel being checked. In APFPV mode it is red until the GS is connected to the camera
* ```-42dBm``` GS RSSI. Red below -80 dBm
* ```GS:-42/-48``` WFB-ng mode with two wifi cards: RSSI in dBm of each card, instead of the single value. ```?``` means the card does not receive the camera. Red when no card receives better than -80 dBm
* ```12.3Mb``` Video stream bandwidth in Mbps
* ```H265 1280x720``` Video codec and resolution
* ```60``` FPS at GS. Red below 20

The following elements appear only when needed:

* ```FEC 120/3``` WFB-ng mode: packets restored by FEC / packets lost, counted from the start of the session
* ```Lost 3``` APFPV mode: packets lost, counted from the start of the session
* ```Air:87C``` Camera temperature is 85°C or higher
* ```OVERHEAT!``` Camera temperature is 100°C or higher
* ```BAT:75%```, ```GS REC```, ```GS:90C```, ```GS HOT```, ```GS OVERHEAT!``` and the OSD font warning are the same as for the ESP32 air unit

### Walksnail Avatar

The status line shows the channel, the video and the temperature of the VTX, see [Walksnail Avatar](/doc/avatar.md#status-line).

### Analog camera

In [Analog mode](/doc/analog.md), the status line shows the channel and video standard (NTSC or PAL).

### Messages

A red message below the status line shows adapter requirements or search progress, such as `Connect a WiFi adapter` or `Searching OpenIPC camera: channel 161`.

### Link quality gauges

![alt text](/doc/images/osd_link_quality_gauges.jpg "osd_link_quality_gauges")

Two bars in the bottom corners of the screen:

* **Bottom left** Video link quality: the share of video packets received by the GS. For analog cameras: the strength of the signal, for Walksnail Avatar: how clear it is, and less when parts of the video are lost
* **Bottom right** RC link quality: the share of GS packets received by the air unit. Not shown for OpenIPC, Walksnail Avatar and analog cameras

A full green bar means that no packets are lost.

## OSD Menu navigation

![alt text](/doc/images/osd_menu.jpg "osd_menu")

OSD Menu can be navigated with **GPIO Joystick**, keyboard or mouse.

| Key                                                    | Function |
|--------------------------------------------------------|----------|
| Joystick Center, Up, Down, Enter, Arrow Up, Arrow Down, Right Click | Open OSD menu |
| Joystick Left, Esc, Right Click | Close OSD Menu |
| Joystick Center, Joystick Right, Enter, Left Click     | Select menu item |
| Joystick Up, Arrow Up                                  | Select previous menu item |
| Joystick Down, Arrow Down                              | Select next menu item |
| Joystick Left, Arrow Left, Esc                         | Exit to previous menu |

**AIR REC** / R and **GS REC** / G only start and stop a recording, also while the menu is open. In *Playback* AIR REC deletes a file.

On **Oculus Go** the menu is operated with the headset volume buttons or with the controller.

### Oculus Go volume buttons

The whole menu can be used without the controller. The action depends on how long the button is held. It happens when the button is released, but after 5 seconds at once, while the button is still held:

| Function                                          | Button   | Hold for |
|---------------------------------------------------|----------|----------|
| Open OSD menu                                     | Volume + or Volume − | 0.3–5 s |
| Select next menu item                             | Volume + | short press, under 0.3 s |
| Select previous menu item                         | Volume − | short press, under 0.3 s |
| Select menu item, increase the value (Right)      | Volume + | 0.3–5 s |
| Exit to previous menu, decrease the value (Left)  | Volume − | 0.3–5 s |
| Start / stop air unit recording, in the Walksnail Avatar mode the one in the VTX. Analog mode: test recording | Volume + | 5 s |
| Start / stop GS recording                         | Volume − | 5 s |

On rows with an adjustable value, Left and Right change the value. To leave such a page, move to another row first, then hold Volume −. In the main menu, holding Volume − closes the menu.

The volume buttons do not change the sound volume while the GS is running.

### Oculus Go controller

| Function                                          | Control |
|---------------------------------------------------|---------|
| Open OSD menu, select menu item                   | Trigger |
| Select previous / next menu item                  | Click the top / bottom of the touchpad |
| Exit to previous menu, decrease the value (Left)  | Click the left side of the touchpad |
| Select menu item, increase the value (Right)      | Click the right side of the touchpad |
| Exit to previous menu, close OSD menu             | Back button |

Press the touchpad until it clicks; swipes are not used. Holding it repeats the action. The Home button belongs to the headset system.

See also [Oculus Go controls](/doc/ground_station_oculus_go.md#controls).

## GPIO Joystick button mapping

GPIO Joystick and buttons are mapped to keys.

| Key             | Function |
|-----------------|----------|
| Joystick Center | Enter |
| Joystick Left   | Arrow Left |
| Joystick Right  | Arrow Right |
| Joystick Up     | Arrow Up |
| Joystick Down   | Arrow Down |
| AIR REC         | r |
| GROUND REC      | g |

## Other keys

| Key   | Function |
|-------|----------|
| Space | Exit application |
| Esc   | Close OSD menu or exit application |
| d     | Open Development UI |
