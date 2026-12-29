package com.esp32camfpv.gscommon

import android.hardware.usb.UsbDevice
import java.util.Locale

// USB Wi-Fi adapters the GS drives through the bundled devourer driver. The Jaguar1
// VID/PID table is copied from svpcom/rtl8812au branch
// v5.2.20-rssi-fix-but-sometimes-crash, os_dep/linux/usb_intf.c; the newer families
// come from devourer's own *UsbIds.h headers. The object keeps its historical "Rtl"
// name, but it also lists the MediaTek MT7612U.
// Keep this limited to chip families compiled into the bundled devourer.
//
// This list must stay a superset-consistent match with the RTL entries of the shared
// components_gs/android_shared/res/xml/usb_device_filter.xml manifest filter: the
// manifest decides which devices can launch/notify the app, this table decides which
// devices the controllers will actually claim. When the two disagree, a device is
// advertised by the manifest and then silently rejected at runtime. The filter's
// USB-UART entries belong to SerialTelemetryUsbController and are not listed here.
object RtlUsbDeviceAllowlist {
    val RTL8812A_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0x8812,
        0x0BDA to 0x881A,
        0x0BDA to 0x881B,
        0x0BDA to 0x881C,
        0x050D to 0x1106,
        0x7392 to 0xA822,
        0x0DF6 to 0x0074,
        0x04BB to 0x0952,
        0x0789 to 0x016E,
        0x0409 to 0x0408,
        0x0B05 to 0x17D2,
        0x0E66 to 0x0022,
        0x0586 to 0x3426,
        0x2001 to 0x3313,
        0x1058 to 0x0632,
        0x1740 to 0x0100,
        0x2019 to 0xAB30,
        0x07B8 to 0x8812,
        0x0846 to 0x9051,
        0x2001 to 0x330E,
        0x2001 to 0x3315,
        0x2001 to 0x3316,
        0x13B1 to 0x003F,
        0x2357 to 0x0101,
        0x2357 to 0x0103,
        0x2357 to 0x010D,
        0x2357 to 0x0115,
        0x2357 to 0x010E,
        0x2357 to 0x010F,
        0x2357 to 0x0122,
        0x20F4 to 0x805B,
        0x0411 to 0x025D,
        0x050D to 0x1109,
        0x148F to 0x9097,
        0x2604 to 0x0012
    )

    val RTL8811A_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0x0811,
        0x0BDA to 0xA811,
        0x0BDA to 0xB811
    )

    val RTL8821A_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0x0821,
        0x0BDA to 0x8822,
        0x0BDA to 0x0820,
        0x0BDA to 0x0823,
        0x7392 to 0xA811,
        0x7392 to 0xA812,
        0x7392 to 0xA813,
        0x04BB to 0x0953,
        0x2001 to 0x3314,
        0x2001 to 0x3318,
        0x0E66 to 0x0023,
        0x056E to 0x400E,
        0x056E to 0x400F,
        0x0411 to 0x0242,
        0x2019 to 0xAB32,
        0x0846 to 0x9052,
        0x0411 to 0x029B,
        0x056E to 0x4007,
        0x3823 to 0x6249,
        0x2357 to 0x011E,
        0x2357 to 0x0122,
        0x2357 to 0x0120,
        0x20F4 to 0x804B,
        0x7392 to 0xB611
    )

    // Jaguar2: RTL8822BU (2T2R) / RTL8811CU / RTL8821CU (1T1R). RTL8822BU ids
    // beyond the first three come from the Linux rtw88 driver table
    // (drivers/net/wireless/realtek/rtw88/rtw8822bu.c). Actual chip
    // family is auto-detected from hardware (SYS_CFG2) by devourer's
    // WiFiDriver::CreateRadio — this list only gates which USB devices
    // Android grants the app permission/launch for.
    val RTL8822B_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xB812,
        0x0BDA to 0xB82C,
        0x2357 to 0x012D, // TP-Link Archer T3U
        0x0BDA to 0x2102, // CCNC
        0x7392 to 0xB822, // Edimax EW-7822ULC
        0x7392 to 0xC822, // Edimax EW-7822UTC
        0x7392 to 0xD822, // Edimax
        0x7392 to 0xE822, // Edimax
        0x7392 to 0xF822, // Edimax EW-7822UAD
        0x0BDA to 0xB81A, // Default ID
        0x0B05 to 0x1841, // ASUS AC1300 USB-AC55 B1
        0x0B05 to 0x184C, // ASUS U2
        0x0B05 to 0x19AA, // ASUS - USB-AC58 rev A1
        0x0B05 to 0x1870, // ASUS
        0x0B05 to 0x1874, // ASUS
        0x2001 to 0x331E, // Dlink - DWA-181
        0x2001 to 0x331C, // Dlink - DWA-182 - D1
        0x2001 to 0x331F, // Dlink - DWA-183 D Ver
        0x13B1 to 0x0043, // Linksys WUSB6400M
        0x13B1 to 0x0045, // Linksys WUSB3600 v2
        0x2357 to 0x0138, // TP-Link Archer T3U Plus v1
        0x2357 to 0x012E, // TP-LINK
        0x2357 to 0x0116, // TP-LINK
        0x2357 to 0x0117, // TP-LINK
        0x0846 to 0x9055, // Netgear A6150
        0x0E66 to 0x0025, // Hawking HW12ACU
        0x04CA to 0x8602, // LiteOn
        0x20F4 to 0x808A, // TRENDnet TEW-808UBM
        0x20F4 to 0x805A, // TRENDnet TEW-805UBH
        0x056E to 0x4011, // ELECOM WDB-867DU3S
        0x2C4E to 0x0107, // Mercusys MA30H
        0x2C4E to 0x010A, // Mercusys MA30N
        0x2001 to 0x3322, // D-Link DWA-T185 rev. A1
        0x0411 to 0x03D1, // BUFFALO WI-U2-866DM
        0x0411 to 0x03D0 // BUFFALO WI-U3-866DHP
    )

    val RTL8811C_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xC811 // COMFAST CF-811AC (RTL8811CU / RTL8821CU)
    )

    // Jaguar3: RTL8812CU / RTL8822CU (2T2R) / RTL8812EU / RTL8822EU.
    val RTL8812C_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xC812, // LB-LINK WDN1300H (RTL8812CU)
        0x0BDA to 0xC82C,
        0x0BDA to 0xC82E
    )

    val RTL8812E_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xA81A, // LB-LINK BL-M8812EU2 (RTL8812EU)
        0x0BDA to 0xE822,
        0x0BDA to 0xA82A
    )

    // RTL8731BU / RTL8733BU (802.11n, HALMAC 87xx). From devourer
    // src/rtl8733b/Rtl8733bUsbIds.h.
    val RTL8733B_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xF72B,
        0x0BDA to 0xB733
    )

    // Kestrel (Wi-Fi 6): RTL8852BU / RTL8832BU and RTL8852CU / RTL8832CU. Devourer
    // dispatches this family by VID:PID, so the list must match devourer
    // src/kestrel/KestrelUsbIds.h exactly.
    val RTL8852B_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xB832,
        0x0BDA to 0xB83A,
        0x0BDA to 0xB852,
        0x0BDA to 0xB85A,
        0x0BDA to 0xA85B,
        0x0586 to 0x3428, // ZyXEL NWD7605
        0x0B05 to 0x1A62, // ASUS USB-AX55 Nano
        0x0DB0 to 0x6931, // MSI AX1800
        0x0DB0 to 0xF0C8, // MSI AX1800 Nano
        0x2001 to 0x3327, // D-Link AX18U
        0x3574 to 0x6121, // COMFAST CF-943AX
        0x3574 to 0x6221, // COMFAST 8832BU
        0x3574 to 0x6241, // COMFAST 8852BU
        0x35BC to 0x0100, // TP-Link Archer TX20U
        0x35BC to 0x0108, // TP-Link Archer TX20U Nano
        0x7392 to 0x6822  // EDIMAX EW-7822UMX
    )

    val RTL8852C_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xC85A,
        0x0BDA to 0xC832,
        0x0BDA to 0xC85D,
        0x0DB0 to 0x991D, // MSI AXE5400
        0x2C4E to 0x0127, // Mercusys MA86XH
        0x3574 to 0x6251, // Sihai Lianzong
        0x35B2 to 0x0502, // TP-Link Archer TXE70UH
        0x35BC to 0x0101, // TP-Link Archer TX50UH V1
        0x35BC to 0x0102  // TP-Link Archer TXE70UH(EU) V1
    )

    // MediaTek MT7612U / MT7662U (2T2R 802.11ac). From devourer
    // src/mt7612u/Mt7612uUsbIds.h, minus the two Xbox One wireless adapter ids
    // (0x045E:0x02E6 / 0x02FE): the GS must not claim, or launch on, a game
    // controller dongle. Needs the firmware GsActivityBase installs from the assets.
    val MT7612U_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0B05 to 0x1833, // ASUS USB-AC54
        0x0B05 to 0x17EB, // ASUS USB-AC55
        0x0B05 to 0x180B, // ASUS USB-N53 B1
        0x0E8D to 0x7612, // Aukey USBAC1200 / Alfa AWUS036ACM
        0x057C to 0x8503, // AVM FRITZ!WLAN AC860
        0x7392 to 0xB711, // Edimax EW-7722UAC
        0x056E to 0x400A, // ELECOM WDC-867SU3S
        0x0E8D to 0x7632, // HC-M7662BU1
        0x0471 to 0x2126, // LiteOn WN4516R module
        0x0471 to 0x7600, // LiteOn WN4519R module
        0x2C4E to 0x0103, // Mercury UD13
        0x0846 to 0x9014, // Netgear WNDA3100v3
        0x0846 to 0x9053, // Netgear A6210
        0x2357 to 0x0137  // TP-Link TL-WDN6200
    )

    val RTL_WIFI_DEVICE_IDS: Set<Pair<Int, Int>> =
        RTL8812A_DEVICE_IDS + RTL8811A_DEVICE_IDS + RTL8821A_DEVICE_IDS +
        RTL8822B_DEVICE_IDS + RTL8811C_DEVICE_IDS + RTL8812C_DEVICE_IDS + RTL8812E_DEVICE_IDS +
        RTL8733B_DEVICE_IDS + RTL8852B_DEVICE_IDS + RTL8852C_DEVICE_IDS + MT7612U_DEVICE_IDS

    // The names of the chips in the menu, as Devourer gives them for an open adapter (AdapterCaps::marketing_names). The
    // Linux ground station reads this list too, see gs/radio/CMakeLists.txt: one entry per line.
    private val CHIP_NAMES: List<Pair<String, Set<Pair<Int, Int>>>> = listOf(
        "RTL8812AU" to RTL8812A_DEVICE_IDS,
        "RTL8811AU" to RTL8811A_DEVICE_IDS,
        "RTL8821AU" to RTL8821A_DEVICE_IDS,
        "RTL8822BU" to RTL8822B_DEVICE_IDS,
        "RTL8811CU" to RTL8811C_DEVICE_IDS,
        "RTL8812CU" to RTL8812C_DEVICE_IDS,
        "RTL8812EU" to RTL8812E_DEVICE_IDS,
        "RTL8731BU" to RTL8733B_DEVICE_IDS,
        "RTL8852BU" to RTL8852B_DEVICE_IDS,
        "RTL8852CU" to RTL8852C_DEVICE_IDS,
        "MT7612U" to MT7612U_DEVICE_IDS
    )

    // "RTL8812AU 0bda:8812", also for an adapter that is not open: the menu lists those beside the open one.
    fun modelOf(device: UsbDevice): String {
        val id = device.vendorId to device.productId
        val chip = CHIP_NAMES.firstOrNull { id in it.second }?.first ?: "unknown model"
        return String.format(Locale.ROOT, "%s %04x:%04x", chip, device.vendorId, device.productId)
    }

    fun isSupported(device: UsbDevice): Boolean =
        (device.vendorId to device.productId) in RTL_WIFI_DEVICE_IDS

    // Chips whose receiver samples the GS can read: recorded for the spectrum mode (realtek_iq_capture.h)
    // and without a pause for the analog mode (realtek_iq_stream.h).
    fun givesSamples(device: UsbDevice): Boolean =
        (device.vendorId to device.productId) in RTL8822B_DEVICE_IDS + RTL8812E_DEVICE_IDS

    // The one that the Walksnail Avatar mode takes first when none is chosen. All that give samples work there.
    fun keepsSchedule(device: UsbDevice): Boolean =
        (device.vendorId to device.productId) in RTL8812E_DEVICE_IDS
}
