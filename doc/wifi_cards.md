# Known Wifi cards

**RTL8812AU**, **RTL8812BU** or **RTL8812EU** cards are recommended for the project. [Analog](analog.md) and [Walksnail Avatar](avatar.md) modes require an **RTL8812BU** or **RTL8812EU** card.

*High power output on the ground station (GS) is not critical for the esp32cam-fpv project, as the range is primarily limited by the ESP32's maximum output of 20 dBm. Additionally, to the best of my knowledge, there are very few RTL8812AU-based cards on the market with a power amplifier (PA) on the 2.4 GHz band. Most RTL8812AU cards advertised as "high output power" include a PA only on the 5 GHz band. On 2.4 GHz, the output is limited to the bare RTL8812AU chip, which typically delivers around 16–17 dBm at lower data rates.*

> [!NOTE]
> All ground stations support the same cards: see [supported network cards](/README.md#supported-network-cards).

### Noname RTL8812AU

Card can be powered from 5V and comes with good 5dBi dualband antenas.

Equipped with two SKY85601 amplifiers. 5GHz: 12dB LNA, no PA. 2.4GHz: No LNA and PA. Theoretical output power: 5Ghz: 11-13 dBm, 2.4Ghz: 16-17 dBm.

![alt text](/doc/images/rtl8812au.jpg "rtl8812au")


### Comfast CF-912AC (RTL8812AU)

Equipped with two SKY85703 amplifiers. 5GHz: 12dB LNA, 19dBm output PA. 2.4Ghz: No LNA and PA. Theoretical output power: 5Ghz: 19 dBm, 2.4Ghz: 16-17 dBm.

Recommended. You will have to solder IPX antena connectors. Adding metal cover is also recommended.

![alt text](/doc/images/comfast.jpg "comfast rtl8812au")

### TPLink Archer T2U Plus (RTL8821AU)

Chip has marking **RTL8811AU** but there is **RTL8821AU** silicon inside. 

5GHZ LNA/PA chip has markings **38he 1522**, possibly **RichWave RTC5633C**. 5GHz: 12dB LNA, 18dBm output PA. 2.4Ghz: No LNA and PA. Theoretical output power: 5Ghz: 18 dBm, 2.4Ghz: 16-17 dBm.

Not recommended for single adapter configuration. Might be acceptable for dual adapter configurations.

Note that thay are many adaper revisions which are based on diferrent chipsets. The correct one is named **TPLink Archer T2U Plus AC600**.

![alt text](/doc/images/tplink_t2u_plus.jpg "plink t2u plus")

### TP-Link Archer T3U Plus (RTL8812BU)

[Analog video](analog.md) and [Walksnail Avatar](avatar.md) require an **RTL8812BU**, **RTL8822BU** or **RTL8812EU** adapter. The **TP-Link Archer T3U Plus AC1300** is a tested RTL8812BU model (USB ID `2357:0138`).

<img src="images/tplink_t3u_plus.png" alt="TP-Link Archer T3U Plus AC1300 USB Wi-Fi adapter and packaging" width="400">

### Generic Wi-Fi and Bluetooth 5.0 USB adapter (RTL8822BU)

The pictured RTL8822BU adapter works, but we **do not recommend it** because it has only one antenna.

<img src="images/rtl8822bu_single_antenna.png" alt="Black RTL8822BU USB adapter labeled Dual Band Wireless Bluetooth 5.0, with its cap removed" width="400">

### LB-LINK BL-M8812EU2 (RTL8812EU)

This [USB 2.0 module](https://www.lb-link.com/M8812EU2-2T2R-802-11a-n-ac-WiFi-Module-pd548696668.html) (USB ID `0BDA:A81A`) works on **5 GHz only**. It has two IPEX antenna connectors and draws up to 1.8 A at 5 V. For ESP32 RAW Broadcast, use an ESP32-C5 air unit on 5 GHz.

[OpenIPC contributors](https://github.com/OpenIPC/firmware/issues/1344) identify the RF front end as the **KCT8528HE**. At 5 V, the [chip datasheet](https://datasheet5.oss-cn-shanghai.aliyuncs.com/datasheets/kxcomtech/KCT8528HE.pdf) lists **31 dB PA gain** on transmit and **15.5 dB LNA gain** on receive, with a 1.7 dB noise figure.

The [LB-LINK module datasheet](https://offer-product.oss-cn-beijing.aliyuncs.com/product/offer/attachment/979860605/file/subPdf_749150_332993_20240122-210755151.pdf#page=8) gives these transmit powers per antenna connector, before antenna gain (±2 dB).

| Mode | Recommended output at low rate | Calibrated output at high rate |
|------|--------------------------------|--------------------------------|
| 802.11a | 29 dBm at 6 Mbps | 23 dBm at 54 Mbps |
| 802.11n, 20 MHz | 28 dBm at MCS0 | 23 dBm at MCS7 |
| 802.11n, 40 MHz | 28 dBm at MCS0 | 22.5 dBm at MCS7 |
| 802.11ac, 80 MHz | 27 dBm at MCS0 | 21.5 dBm at MCS9 |

<img src="images/bl_m8812eu2.jpg" alt="LB-LINK BL-M8812EU2 module with two antenna connectors" width="400">
