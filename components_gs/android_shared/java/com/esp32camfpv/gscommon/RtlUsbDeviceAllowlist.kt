package com.esp32camfpv.gscommon

import android.hardware.usb.UsbDevice

// VID/PID table copied from svpcom/rtl8812au branch
// v5.2.20-rssi-fix-but-sometimes-crash, os_dep/linux/usb_intf.c.
// Keep this limited to chip families implemented by the bundled Devourer HAL.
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

    // Jaguar2: RTL8822BU (2T2R) / RTL8811CU / RTL8821CU (1T1R). Actual chip
    // family is auto-detected from hardware (SYS_CFG2) by devourer's
    // WiFiDriver::CreateRtlDevice — this list only gates which USB devices
    // Android grants the app permission/launch for.
    val RTL8822B_DEVICE_IDS: Set<Pair<Int, Int>> = setOf(
        0x0BDA to 0xB812,
        0x0BDA to 0xB82C,
        0x2357 to 0x012D // TP-Link Archer T3U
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

    val RTL_WIFI_DEVICE_IDS: Set<Pair<Int, Int>> =
        RTL8812A_DEVICE_IDS + RTL8811A_DEVICE_IDS + RTL8821A_DEVICE_IDS +
        RTL8822B_DEVICE_IDS + RTL8811C_DEVICE_IDS + RTL8812C_DEVICE_IDS + RTL8812E_DEVICE_IDS

    fun isSupported(device: UsbDevice): Boolean =
        (device.vendorId to device.productId) in RTL_WIFI_DEVICE_IDS
}
