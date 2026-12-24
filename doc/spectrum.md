# Spectrum

See everything that is on the air, find out who is sending, and pick a free channel.

![Spectrum on the Oculus Go](/doc/images/spectrum_screen.gif "Spectrum on the Oculus Go: an analog camera on A3 and a Walksnail Avatar")

Select it in *Search & Connect -> Mode -> Spectrum*.

You need an **RTL8812BU, RTL8822BU or RTL8812EU** adapter. RTL8812EU cards show 5.8 and 5.2 GHz only. The mode is in all ground stations: Linux, Android, Oculus Go and Oculus Quest.

## What it can recognize

| Name | Meaning |
| --- | --- |
| Analog | PAL or NTSC video. |
| ESP32-CAM, OpenIPC | Video from these cameras. |
| Avatar | Walksnail Avatar. Only seen when the goggles are on and linked. |
| Digital | Probably another digital video system, such as HDZero or DJI. It cannot tell which. |
| Wi-Fi | Any other Wi-Fi device. |
| Signal | Something else, or not looked at yet. |

## Analog picture

It can also show the picture of an analog camera. Select the signal and wait 5–10 seconds. The picture is black and white and refreshes slowly: enough to see whose camera it is, not to fly. The [Analog](/doc/analog.md) mode shows it live. It does not work in WSL, where the adapter answers too slowly.

![Picture of an analog camera on channel A3](/doc/images/spectrum_analog.gif "Picture of an analog camera on channel A3")

## Reading the screen

- **Curve:** how strong the signals are now. The thin line shows recent peaks.
- **Waterfall:** the last minute, newest at the top.
- **Channels:** teal is free, orange is next to a signal, red is taken.
- **Names:** the signals found. The yellow one is the target, described in the bottom line.

## Keys

| Action | Arrow keys or buttons, Go touchpad | Oculus Go volume buttons |
| --- | --- | --- |
| Open the menu | Up or Enter | Volume −, short press |
| Next band | Down | Volume +, short press |
| Next signal | Right | Volume +, hold 0.3–3 s |
| Previous signal | Left | Volume −, hold 0.3–3 s |

The bands are 5.8, 5.2 and 2.4 GHz. *GS Settings -> Wifi and UART Settings -> Band* sets which of them you can choose.

## Good to know

- A device that sends rarely is easily missed. Watch the waterfall for a while.
- Keep transmitters a few meters away. A strong one close by can cause false signals beside it.
- Levels are measured above the noise of your adapter. Two adapters can show different values.

To count Wi-Fi packets on each channel instead, use [Wi-Fi Channel Scan](/doc/wifi_channels_scanning.md).
