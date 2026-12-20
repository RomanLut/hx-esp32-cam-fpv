# Bidirectional serial connection

There is bidirectional stream sent with FEC encoding (Ground2Air: ```k=2 n=3```, Air2Ground: Same as video stream, ```k=6 n=12``` by default).

It can be used for downlink telemetry (Mavlink 1, Mavlnk2, LTE) and RC.

Setup baudrate 115200 for the UARTs.

## Mavlink 2 RC

The **hx-esp32-cam-fpv** system supports remote control via the **Mavlink 2** protocol. It accepts **Mavlink 2 RC command messages** (```MAXLINK_RC_CHANNELS_OVERRIDE```) over the VRX UART interface.

Although **Mavlink 1** and other telemetry protocols can be used, the system is specifically optimized for **Mavlink 2**. It accurately detects the boundaries of RC packets and transmits them without aggregation to minimize latency.

Example setup with https://github.com/RomanLut/hx_espnow_rc TX/RX modules:

![alt text](/doc/images/mavlink2_rc.png "mavlink2_rc")

By default, on **Radxa** or **Runcam VRX**, stream is sent using **USB serial** if present, otherwise **UART3**. Port can be selected in **GS Settings->Wifi Settings** menu.

### Bluetooth RC on Android / Oculus GS

On **Android**, **Oculus Go** and **Oculus Quest** GS, the https://github.com/RomanLut/hx_espnow_rc DIY controller or external module can connect directly to the built-in Bluetooth of the GS, without the ESP32-S3 USB receiver and without pairing. Use the `BLEMAVLINK` transmitter mode (https://github.com/RomanLut/hx_espnow_rc/blob/main/doc/mode_ble_mavlink.md) and select **Telemetry UART -> Bluetooth HXRC** in the GS menu. The link carries Mavlink 2 RC to the GS (50 packets/sec) and the telemetry stream back to the transmitter. **Auto** never selects Bluetooth. Set **HXRC BLE Key** in the same menu to the `ble_key` of the transmitter profile (default `0`). The GS and the transmitter lock to each other on the first connection: until the GS app is restarted and the transmitter is powered off, another transmitter or GS nearby cannot take over the link.

*Note: in APFPV mode the built-in Wi-Fi and Bluetooth share one radio on most devices.*

### Telemetry on a phone over Bluetooth (HXGS)

On **Android**, **Oculus Go** and **Oculus Quest** GS, the GS can share the telemetry link with a phone over Bluetooth LE, without pairing. Set **GS Settings -> Wifi Settings -> BLE Telemetry Share** to **Read-only** or **On**. The GS then advertises as **HXGS**.

- **Read-only**: the phone only receives telemetry. The GS refuses what the phone writes, so a phone that connects cannot send commands to the aircraft.
- **On**: the phone also sends MAVLink to the air unit, see below.

There is no pairing, so any phone in range can connect while nobody else is connected. Use **On** only when the phone has to send commands. On Android 12 and later, the GS asks for the **Nearby devices** permission the first time.

On the phone, open a telemetry app in Bluetooth LE mode and select **HXGS**, for example https://github.com/CrazyDude1994/android-taranis-smartport-telemetry. The phone receives the telemetry stream from the air unit (the flight controller's MAVLink). Generic BLE serial apps also work, because the GS uses the standard Nordic UART Service:

| | UUID |
|---|---|
| Service | `6e400001-b5a3-f393-e0a9-e50e24dcca9e` |
| TX, notify: air unit -> phone | `6e400003-b5a3-f393-e0a9-e50e24dcca9e` |
| RX, write: phone -> air unit | `6e400002-b5a3-f393-e0a9-e50e24dcca9e` |

With **On**, the link works in both directions. MAVLink packets (v1 or v2) that the phone writes are sent to the air unit together with the RC packets from the Telemetry UART (**Bluetooth HXRC** or a USB UART). The GS decodes both streams and inserts each phone packet between two whole RC packets, so neither stream is corrupted and RC latency does not change. Phone packets are reassembled across BLE writes and checked against the MAVLink checksum. Bytes that are not MAVLink are dropped, because they cannot be merged into the RC stream. The share also works without any Telemetry UART.

Notes:

- Android advertises the device's Bluetooth name, so while the share is on, the GS renames the headset or phone to **HXGS** for all of Bluetooth. The original name is restored when the share is turned off or the GS app is closed or exits from its menu. If the app is killed, it is restored on the next start.
- On the Oculus Go, a system service (the Oculus phone-companion service) comes before HXGS and also has notify characteristics. An app that sends its subscribe requests without waiting for each to complete only gets the Oculus service, so it receives nothing from HXGS. The telemetry app needs the fix that queues these requests (after `hx1.6.3`).
- One phone at a time. The GS stops advertising while a phone is connected and starts again when it disconnects.
- Measured on the Oculus Go: 4 KB/s downlink with no loss, which is more than a typical MAVLink telemetry stream, while the HXRC transmitter link keeps its 50 RC packets/sec.

### MAVLink link-status injection

The link-status settings are available under ```Camera Settings -> RC```.

#### RADIO_STATUS and INAV OSD setup

The camera can inject a Mavlink ```RADIO_STATUS``` message once per second into the stream sent to the flight controller. Injection is controlled by ```Inject Mav2 Radio Status``` and is active only when ```Mavlink2 to Msp RC``` is disabled; when RC commands are translated to MSP, the equivalent link status is sent using MSP instead. While Mavlink data is flowing, the camera inserts ```RADIO_STATUS``` only after a complete Mavlink message boundary.

For INAV 9, use the following CLI settings so ```RADIO_STATUS``` is decoded using separate RSSI dBm and link-quality fields:

```
set receiver_type = SERIAL
set serialrx_provider = MAVLINK
set mavlink_version = 2
set mavlink_radio_type = ELRS
set osd_crsf_lq_format = TYPE1
save
```

```mavlink_radio_type = ELRS``` does not change the serial protocol to CRSF or require an ELRS receiver. The connection remains Mavlink; this option only selects how INAV interprets the fields in ```RADIO_STATUS```.

Enable these INAV OSD elements:

* **RSSI dBm** displays ```rxLinkStatistics.uplinkRSSI```, such as ```-57 dBm```.
* **Uplink Link Quality** displays ```rxLinkStatistics.uplinkLQ``` as a value from 0 to 100. ```TYPE1``` displays the plain numeric value.

Do not use **RSSI Value** indicator. 

#### RSSI in RC channel 16

The ```Inject Mav2 RSSI to CH16``` setting replaces channel 16 in complete unsigned Mavlink 2 ```RC_CHANNELS_OVERRIDE``` messages before they are forwarded by the camera. The injected value uses the air unit's received Wi-Fi signal strength and maps it into the normal RC range:

* ```-40 dBm``` becomes ```1600```.
* ```-60 dBm``` becomes ```1400```.
* ```-80 dBm``` becomes ```1200```.
* ```-100 dBm``` or lower becomes ```1000```.

This option is disabled by default. It requires an ```RC_CHANNELS_OVERRIDE``` payload that already contains channel 16. Signed Mavlink frames are forwarded unchanged because modifying them would invalidate their signature. Configure the flight controller to use RC channel 16 as its RSSI input.

## Baudrate

Baudrate for the Mavlink UART can be configured in **OTA Mode** or with ```Mavlink Port Baudrate``` under ```Camera Settings -> RC```.

## MSP RC translation (Mavlink2MspRC)

Some flight controllers have a limited number of available UART ports.

To address this, enable ```Mavlink2 to Msp RC``` under ```Camera Settings -> RC```. It translates **Mavlink 2 RC commands** (```MAXLINK_RC_CHANNELS_OVERRIDE```) into **MSP RC commands** (```MSP_SET_RAW_RC```). These translated commands are then sent over the **DisplayPort OSD UART**, allowing full aircraft control without requiring a Mavlink UART connection to the flight controller. This is supported by INAV firmware.

*Note: Translating MSP telemetry to Mavlink telemetry is currently not implemented*.

## Disabling camera from RC Controller

If **Mavlink RC** is used, it is possible to disable camera using channel configured in ```Camera Stop Channel``` camera configuration.
