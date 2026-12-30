# Oculus Go Ground Station

<img src="images/oculus_go.png" width="420" alt="Oculus Go headset and controller">

[Native VrApi Oculus Go GS application](https://romanlut.github.io/hx-esp32-cam-fpv/oculus-go.html) supports **RAW Broadcast mode** with a USB Wi-Fi adapter (tested: **RTL8812AU/RTL8821AU/RTL8822BU/RTL8812BU/RTL8812EU**; see [supported USB adapters](/README.md#supported-network-cards)), and **APFPV mode** using the built-in **Oculus Go** Wi-Fi.

A used **Oculus Go** currently sells for about $30–40, and Meta has published official instructions for unlocking and rooting it. A cheap, self-contained headset with good lenses, a sharp 2560×1440 screen and full control over its software makes the Go ideal for building dedicated FPV goggles.

The headset can be configured to wake straight into the video: put it on, press the power button, fly. Unlike the **Oculus Quest**, it needs no Meta account and no internet connection once it is set up.

The GS menu is controlled with the **Oculus Go controller** (see [Controls](#controls)).

> [!NOTE]
> **Raw Broadcast** mode works only with one of the [supported USB adapters](/README.md#supported-network-cards). The Go's built-in Wi-Fi (Qualcomm QCA6174) cannot receive raw Wi-Fi packets: its monitor mode cannot be tuned to a channel and has no packet injection.

> [!WARNING]
> Connect the Wi-Fi adapter through a **powered USB OTG hub**. The Go's built-in USB power chip cannot supply enough current for an RTL8812AU-class adapter: it overheats, and the Oculus Go then refuses to turn on for a while. To build the adapter into the headset, see [Installing Wi-Fi adapters inside the headset](#installing-wi-fi-adapters-inside-the-headset).

# Oculus Go services situation

Meta discontinued the **Oculus Go** in 2020: sales ended and the store stopped accepting new apps and updates on 4 December 2020. Meta has since said that support for the headset has ended, and the online services the stock software depends on no longer work.

In practice, a stock Oculus Go that is factory-reset, or has to log in again, is stuck: the shell waits for a Meta login and a first-time setup that can never complete, so the headset shows an endless loading spinner (three dots). The Meta Horizon / Oculus phone app can no longer pair it either, so developer mode cannot be turned on the usual way.

The way out is Meta's own official unlock plus the community project [OpenPacific](https://github.com/Poket-Jony/open-pacific), which patches the stock Home so it boots and runs completely offline and lists the apps installed on the headset.

> [!TIP]
> If your Go still boots into Home and you can already install apps with `adb`, you do not need to unlock it. Skip to [Install the GS application](#install-the-gs-application). Do not factory-reset it: after a reset it will be stuck on the login.

# Unlocking the headset

Meta published an official unlocked OS build for the Oculus Go in October 2021. It unlocks the bootloader and gives full root access. Follow [Meta's unlock guide](https://developers.meta.com/horizon/blog/unlocking-oculus-go/); the short version is below.

> [!WARNING]
> Meta states that unlocking is not reversible and the headset will no longer receive OTA updates. `fastboot oem unlock` factory-resets the headset and erases all data on it. Never pair an unlocked Go with the Meta Horizon phone app: it can factory-reset the headset.

You need Android [platform-tools](https://developer.android.com/tools/releases/platform-tools) (`adb` and `fastboot`) and a USB data cable.

1. Download [Oculus Go SW Unlock](https://developers.meta.com/horizon/downloads/package/oculus-go-sw-unlock) from Meta's developer site. It contains `unlocked_build.zip`. It only works on the Oculus Go.
2. Boot into the bootloader menu. With developer mode enabled you can run `adb reboot bootloader`. Without it (the usual case today, since the phone app no longer pairs), power the headset off and hold a volume button while pressing power. Meta's guide says Volume Up; on our test headset it was **Volume Down + Power**. Use the volume buttons to select **Sideload** and confirm with the power button.
3. Connect the Go to the computer and sideload the unlocked build, then wait for the sideload to finish and the headset to reboot:
   ```
   adb sideload unlocked_build.zip
   ```
   Windows: if `adb devices` shows the headset as offline during sideload, run `set ADB_LIBUSB=1` first. If `fastboot devices` does not see the bootloader, install the Oculus ADB driver.
4. Boot into the bootloader again (step 2) and unlock it. This erases all data on the headset:
   ```
   fastboot oem unlock
   ```
   After unlocking, the headset shows a warning at boot that it may be running modified software. This is expected.
5. Install [OpenPacific](https://github.com/Poket-Jony/open-pacific). The unlocked stock software still waits for the dead Meta login after the reset. OpenPacific builds a patched system from Meta's unlock ZIP, so Home boots offline, the library lists your installed apps, and root (Magisk) works. It keeps unmodified stock firmware on slot `_a` as a fallback and installs OpenPacific on slot `_b`. Follow its README; the install is one command:
   ```
   scripts/deploy.sh path/to/unlocked_build.zip
   ```
   OpenPacific redistributes no Meta binaries; everything is built from your copy of the unlock ZIP. Read its notes on weakened signature checks before installing other software.

Sources:
- [Meta for Developers — Unlocking Oculus Go (21 Oct 2021)](https://developers.meta.com/horizon/blog/unlocking-oculus-go/)
- [Meta for Developers — Oculus Go SW Unlock package](https://developers.meta.com/horizon/downloads/package/oculus-go-sw-unlock)
- [OpenPacific — offline stock Home for the unlocked Oculus Go](https://github.com/Poket-Jony/open-pacific)
- [Wikipedia — Oculus Go (discontinuation and store closure)](https://en.wikipedia.org/wiki/Oculus_Go)
- [PhoneArena — Meta confirms Oculus Go support has ended](https://www.phonearena.com/news/oculus-go-apps-stop-working-meta-explains_id158592)

# Install the GS application

1. Download `hx-esp32-cam-fpv-oculus-go-<version>.apk` from the [releases](https://github.com/RomanLut/hx-esp32-cam-fpv/releases).
2. Connect the headset to the computer and install the APK:
   ```
   adb install -r hx-esp32-cam-fpv-oculus-go-<version>.apk
   ```
3. Connect the Wi-Fi adapter to the Go's USB port through a powered USB OTG hub (never directly, see the warning above) and start the app from the headset library. The first time, Android asks which app should handle the adapter: choose the ground station and tick **Use by default**. After that it no longer asks for USB access when the adapter is plugged in.

# Setup

By default, the Go shows a "press the Home button" wake-up screen over the running app every time it wakes up. For dedicated FPV goggles, change two settings in the headset's **Settings**:

1. **Disable Auto Wake.** With Auto Wake on, the headset wakes by itself when you put it on, and the system covers the ground station with the wake-up screen until you press Home. With Auto Wake off, the wake-up screen is not shown: put the headset on and press the **power button**, and the ground station is back immediately, exactly where you left it.
2. **Set Auto Sleep to 5 minutes or more**, so the goggles do not go to sleep while you prepare the aircraft or rest them between flights.

Leave the ground station running: the power button returns to the app that was open when the headset went to sleep. If you exit to Home, start the ground station from the library again.

## Sleep when still

Independently of Auto Sleep, the Go goes to sleep after about 15 minutes without any movement, for example while it lies on the desk between flights. To keep it awake, turn off the headset's motion-idle sleep from a PC with adb (needs the rooted OpenPacific setup from above):

```
adb shell "su -c 'setprop persist.sys.disableIdleMonitor 1'"
adb reboot
```

The setting survives reboots and applies to the whole headset. A headset lying still then stays awake until you press the power button.

To restore the default behaviour:

```
adb shell "su -c 'setprop persist.sys.disableIdleMonitor 0'"
adb reboot
```

## Bluetooth RC and telemetry on a phone

The Go's built-in Bluetooth can replace the USB receiver for RC: set **Telemetry UART -> Bluetooth HXRC**, see [Bluetooth RC on Android / Oculus GS](/doc/bidirectional_serial_connection.md#bluetooth-rc-on-android--oculus-gs). With **BLE Telemetry Share** set to **Read-only** or **On**, the Go also advertises as **HXGS**, so a telemetry app on a phone can show the flight controller's telemetry and, with **On**, send MAVLink back to the aircraft, see [Telemetry on a phone over Bluetooth (HXGS)](/doc/bidirectional_serial_connection.md#telemetry-on-a-phone-over-bluetooth-hxgs). Both work at the same time.

# Controls

| Oculus Go controller | GS action |
|---|---|
| Trigger | Open menu / select (Enter) |
| Touchpad click, top / bottom / left / right part | Up / Down / Left / Right (auto-repeat while held) |
| Back button | Menu back |
| Home | System button, not used by the GS |

The touchpad is split along its diagonals into four click zones. Swipes are not used.

The volume buttons on the headset also control the GS. They do not change the sound volume while the GS is running. The action depends on how long you hold the button. It happens when you release it, but after 5 seconds at once, while you still hold it:

| Headset button | Short press (under 0.3 s) | Hold 0.3–5 s | Hold 5 s |
|---|---|---|---|
| Volume + | Down | Opens the menu when it is closed, otherwise Right | Air unit recording on/off (R), in the [Walksnail Avatar](/doc/avatar.md#recording) mode in the VTX. Analog mode: test recording on/off |
| Volume − | Up | Opens the menu when it is closed, otherwise Left | GS recording on/off (G) |

During playback the volume buttons have their own functions:

| Headset button | Short press (under 0.3 s) | Hold about 1 s |
|---|---|---|
| Volume + | 5 seconds forward | Faster. After a stop: continue |
| Volume − | 5 seconds back | Stop. When already stopped: back to the file list |

Holding Volume + for 5 seconds still opens the delete confirmation for the file.

During lens calibration the 0.3–5 s hold stays Right / Left. In the [Spectrum](/doc/spectrum.md#keys) mode it is next / previous signal, a short Volume − opens the menu and a short Volume + shows the next band. In the [Analog](/doc/analog.md#keys) mode it is next / previous channel, and a short press opens the menu.

Holding **Volume −** for 5 seconds in any app, including Oculus Home, opens the GS. This shortcut has to be switched on over adb, and again after every install or update of the GS, because an update switches it off:
```
adb shell settings put secure enabled_accessibility_services com.esp32camfpv.gogs/com.esp32camfpv.gogs.GsLaunchShortcutService
adb shell settings put secure accessibility_enabled 1
```

# VR Settings

**Ground Station Settings... → Display Settings... → VR Settings...** sets the virtual screen shape (flat or curved), distance (1.0–3.0 m), curvature (30–85°) and tilt, like the Quest app. The passthrough option is not available: the Go has no cameras. The gray **Resolution** line shows how many headset display pixels the virtual screen covers at the current settings. On the Go, a 1.2 m distance shows the 800x456 video mode (displayed as 800x450, see below) almost pixel-for-pixel, and 2.0 m gives 480x270.

The 800x456 video mode is drawn as 800x450 (3 rows trimmed at the top and at the bottom) so that it fills the 16:9 screen exactly; the camera rounds the 16:9 height up to the JPEG 8-row grid.

# Refresh rate

**Ground Station Settings... → Display Settings... → Screen... → Refresh rate** offers:

- **60 Hz** (default) and **72 Hz**: the display always runs at this rate. At 72 Hz video reaches the eye about 5 ms sooner, but 30 and 60 fps video does not divide the refresh rate evenly: some frames are shown one refresh longer than others, which can look like slight judder.
- **Auto / Min latency**: 72 Hz for live video.
- **Auto / Even motion**: the highest rate that is a multiple of the camera's frame rate, 60 Hz for cameras with 30, 60 or 120 fps (of 120 fps every second frame is shown). With Walksnail Avatar and OpenIPC cameras every frame also waits for a refresh of its own, so that hardly any is lost. This adds about 10 ms of latency at 60 fps. For cameras with 50 fps neither rate fits; the display then runs at 72 Hz.

With both Auto settings the display runs at 60 Hz while the *Playback* menu is open, so that recordings with 60 or 30 fps play evenly.

The **Display** line at the bottom of the same page shows the rate in use. **fast path** after it means that the video goes to the display without the extra drawing step of the ground station, which gives the lowest latency. Lens correction and image stabilization need that step and switch the fast path off.

# Installing Wi-Fi adapters inside the headset

The Go's micro-USB port cannot provide enough power for a Wi-Fi adapter, so a powered USB hub is required. When the adapter (or several) is installed inside the headset, the hub can be powered from the Go's own battery:

![alt text](/doc/images/oculus_go_usb_hub_power_sch.png "Powering the USB hub from the Oculus Go battery")

TPS61088 boost converter module, with the **5V** jumper soldered:

![alt text](/doc/images/tps61088_module.jpg "TPS61088 boost converter module set to 5 V")

The USB-C connector is the external 5 V input, for example from a power bank, and charges the Go through the micro-USB plug. For the hub, the 5 V on micro-USB VBUS is only a signal to switch on; it comes from the Go or from the USB-C input. When it appears, Q2 pulls the gate of Q1 low, and Q1 connects the battery to the TPS61088 boost converter, which supplies 5 V to the hub. When it disappears, R1 turns Q1 off and the hub is disconnected from the battery.

- **Tie the ID pin of the micro-USB connector to GND**. This switches the Go's port to host mode.
- **Do not connect micro-USB VBUS to the hub's +5V.** VBUS goes only to R2 and to VBUS of the USB-C connector.
- **Connect external power before turning the Go on**, otherwise it will not charge: the adapters are already communicating, and the Go has decided that the hub is not powered. To start charging while the Go is on, replug the micro-USB connector.
- **The USB-C connector needs a 5.1 kOhm resistor from CC1 to GND and another from CC2 to GND.** Without them a USB-C to USB-C cable gives no power. Many USB-C breakout boards already have them.
- Note that microusb host specs require 124kOhm resistor from ID to GND for powered hub, but on Oculus Go it does not matter.
- **Q1 is required.** The EN pin of the TPS61088 stops only the boost: battery voltage still passes to the output, so EN cannot power the hub down.
- **Q1 must have a low voltage drop at 1 A with only 2.5 V between gate and source.** The gate is driven from the battery voltage, which falls as the battery discharges. Choose a logic-level P-channel MOSFET with on-resistance specified at V<sub>GS</sub> = -2.5 V. The FDS6679 on the schematic is specified only down to -4.5 V, and its gate threshold can be as high as -3 V, so some parts may not turn on fully from a low battery.
- **Q1 and the battery wires carry more current than the hub draws**, because the converter raises the voltage: 1 A at 5 V takes about 1.6 A from a 3.5 V battery. Observer consumption with rtl8812au+rtl8822bu: 140 mA idle, 240 ma analog receiver, 410mA esp32cam raw broadcast
- Antena near volume button is Wifi+BT, oo oposite size - Wifi.

# References

Oculus Go internals 
https://apps.fcc.gov/oetcf/eas/reports/ViewExhibitReport.cfm?mode=Exhibits&RequestTimeout=500&calledFromFrame=N&application_id=vWoQQLG2XetNkeI%2BQjGw4A%3D%3D&fcc_id=2AGOZMH-A
