package com.esp32camfpv.gscommon

import androidx.activity.ComponentActivity
import androidx.lifecycle.Lifecycle

//===================================================================================
//===================================================================================
// Serializes USB permission dialogs across all in-process USB controllers.
//
// A new UsbManager.requestPermission() is issued only while the GS activity is resumed.
// When a device matching the GS USB_DEVICE_ATTACHED filter is plugged in, the system shows
// its own attach dialog (UsbConfirmActivity, with "Use by default"), which pauses the GS.
// Answering it grants the permission (and with "Use by default" grants it on every later
// attach). A periodic pass that requested permission while that dialog was up stacked a
// second UsbPermissionActivity above it, so the user saw two dialogs for one device. If the
// attach dialog is cancelled, the GS resumes and the next pass asks once.
object UsbPermissionRequestCoordinator
{
    //===================================================================================
    //===================================================================================
    // True when a controller may open a new permission dialog: the GS activity is in front
    // and no system dialog (USB attach confirm, another permission request) is covering it.
    fun canRequestPermission(activity: ComponentActivity): Boolean
    {
        return activity.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)
    }

    private var owner: String? = null
    private var deviceName: String? = null

    //===================================================================================
    //===================================================================================
    // Takes the single in-flight permission dialog slot for requestOwner / requestDeviceName.
    @Synchronized
    fun tryAcquire(requestOwner: String, requestDeviceName: String): Boolean
    {
        if (owner != null)
        {
            return owner == requestOwner && deviceName == requestDeviceName
        }

        owner = requestOwner
        deviceName = requestDeviceName
        return true
    }

    //===================================================================================
    //===================================================================================
    // Frees the permission dialog slot if requestOwner holds it.
    @Synchronized
    fun release(requestOwner: String)
    {
        if (owner == requestOwner)
        {
            owner = null
            deviceName = null
        }
    }
}
