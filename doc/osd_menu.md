# OSD Menu

## OSD Elements

![alt text](/doc/images/osd_elements.png "osd_elements")

From left to right:

* ```AIR:-10``` Air Unit RSSI in Dbm
* ```GS:-14:-13``` GS RSSI in Dbm on each wifi card
* Average wifi queue usage. Should be below 50%. Look for free wifi channel if it turns red frequently
* actual MJPEG stream bandwidth in Mbps (without FEC encoding). Wifi stream bandwwith = MJPEG stream bandwidth * FEC_n / FEC_k (2x for FEC 6/12)
* resolution
* FPS at GS
* ```!NO PING!``` Indicates that air unit does not receive GS packets (configuration packets, uplink Mavlink)
* ```AIR``` Air unit is recording video to SD card
* ```GS``` GS is recording video to SD card
* ```HQ DVR``` HQ DVR mode enabled
* ```!SD SLOW!``` SD card on AIR unit is too slow to record video, frames are skipped
* ```OFF``` Camera is stopped by RC channel
* ```Air: 112°``` Air unit temperature exceeded 110° (overheat)
* ```GS: 90°``` GS CPU temperature exceeded 80° (overheat). Throttling and degraded performance may occur.

## OSD Menu navigation

![alt text](/doc/images/osd_menu.jpg "osd_menu")

OSD Menu can be navigated with **GPIO Joystick**, keyboard or mouse.

| Key                                                    | Function |
|--------------------------------------------------------|----------|
| Joystick Center, Up, Down, Enter, Arrow Up, Arrow Down, Right Click | Open OSD menu |
| Joystick Right, Air REC, GS REC, Esc, Right Click, R, G | Close OSD Menu |
| Joystick Center, Joystick Right, Enter, Left Click     | Select menu item |
| Joystick Up, Arrow Up                                  | Select previous menu item |
| Joystick Down, Arrow Down                              | Select next menu item |
| Joystick Left, Arrow Left, Esc                         | Exit to previous menu |

On **Oculus Go** the menu is operated with the headset volume buttons or with the controller.

### Oculus Go volume buttons

The whole menu can be used without the controller. The action depends on how long the button is held, and happens when the button is released:

| Function                                          | Button   | Hold for |
|---------------------------------------------------|----------|----------|
| Open OSD menu                                     | Volume + or Volume − | 0.3–3 s |
| Select next menu item                             | Volume + | short press, under 0.3 s |
| Select previous menu item                         | Volume − | short press, under 0.3 s |
| Select menu item, increase the value (Right)      | Volume + | 0.3–3 s |
| Exit to previous menu, decrease the value (Left)  | Volume − | 0.3–3 s |
| Start / stop air unit recording                   | Volume + | 3 s or longer |
| Start / stop GS recording                         | Volume − | 3 s or longer |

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

## Image Flip and OSD Flip

Two items in ```Menu -> Ground Station Settings -> Display Settings -> Screen``` turn the picture by 180 degrees. They work on every GS, including the headsets:

* ```Image Flip``` turns only the video. Use it when the camera is mounted upside down.
* ```OSD Flip``` turns only the OSD and the menu. Touch input follows the turned menu.

Enable both when the display itself is mounted upside down.

The flips affect only the GS screen. DVR recordings keep the original orientation.

On Radxa, Image Flip draws the video with the GPU instead of the display layer, which adds some latency. OSD Flip does not.

These items replace ```Vertical Flip```. If it was enabled, both new items are enabled after the update.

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
