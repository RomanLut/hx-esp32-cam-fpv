package com.esp32camfpv.gscommon

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbManager
import android.util.Log

//===================================================================================
//===================================================================================
// Starts the headset GS after boot when an RTL adapter it is default handler of is attached.
//
// A boot-time USB permission for an attached RTL adapter means UsbAttachActivity was
// resolved as its "Use by default" handler, so the adapter belongs to this GS. Without
// such an adapter the headset boots to its Home as usual.
class BootStartReceiver : BroadcastReceiver()
{
    //===================================================================================
    //===================================================================================
    // Launches the main activity on BOOT_COMPLETED if a permitted RTL adapter is attached.
    override fun onReceive(context: Context, intent: Intent)
    {
        if (intent.action != Intent.ACTION_BOOT_COMPLETED)
        {
            return
        }
        val usbManager = context.getSystemService(Context.USB_SERVICE) as UsbManager
        val adapters = usbManager.deviceList.values.filter { RtlUsbDeviceAllowlist.isSupported(it) }
        val permitted = adapters.filter { usbManager.hasPermission(it) }
        Log.i(TAG, "Boot completed: rtl=${adapters.map { it.deviceName }} permitted=${permitted.map { it.deviceName }}")
        if (permitted.isEmpty())
        {
            return
        }
        val launch = GsLaunch.mainActivityIntent(context, null) ?: return
        context.startActivity(launch)
        Log.i(TAG, "Boot completed: started ${launch.component?.className}")
    }

    private companion object
    {
        const val TAG = "GsBootStart"
    }
}
