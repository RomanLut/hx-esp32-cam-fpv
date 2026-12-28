package com.esp32camfpv.gscommon

import android.hardware.usb.UsbDevice

// The number of each USB Wi-Fi adapter in the menu ("Wifi Adapter 1"). The TX power and the choice of the TX adapter belong
// to the number, so the same adapter has the same one in every mode and after every start.
object UsbAdapterNumbers {
    const val COUNT = 2

    // Of the last two different models that were connected together.
    private var numberOfModel: Map<Pair<Int, Int>, Int> = emptyMap()

    private fun modelOf(device: UsbDevice) = device.vendorId to device.productId

    // The supported ones, by their model. The names of the devices change when they are plugged in or reset, so they only
    // decide between two of the same model.
    fun inOrder(devices: Collection<UsbDevice>): List<UsbDevice> =
        devices.filter { RtlUsbDeviceAllowlist.isSupported(it) }
            .sortedWith(compareBy({ it.vendorId }, { it.productId }, { it.deviceName }))

    // Numbers by device name; a third adapter has none. One that is left alone keeps its number and so its TX power, but not
    // in OpenIPC APFPV: that mode takes adapter 1 when none is chosen.
    @Synchronized
    fun of(devices: Collection<UsbDevice>, keepWhenAlone: Boolean): Map<String, Int> {
        val used = inOrder(devices).take(COUNT)
        if (used.size == 1) {
            val kept = if (keepWhenAlone) numberOfModel[modelOf(used[0])] else null
            return mapOf(used[0].deviceName to (kept ?: 1))
        }
        numberOfModel = if (areDifferent(used)) used.withIndex().associate { modelOf(it.value) to it.index + 1 } else emptyMap()
        return used.withIndex().associate { it.value.deviceName to it.index + 1 }
    }

    fun areDifferent(devices: Collection<UsbDevice>): Boolean = devices.map { modelOf(it) }.toSet().size > 1
}
