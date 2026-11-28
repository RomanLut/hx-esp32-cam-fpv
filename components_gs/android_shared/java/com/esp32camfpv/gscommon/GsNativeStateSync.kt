package com.esp32camfpv.gscommon

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

//===================================================================================
//===================================================================================
// Periodic Kotlin -> native state sync shared by every Android-family GS app.
//
// Pushes screen mode, VR mode, thermal status, battery level and the overlay build
// info into the native handle, reports the vertical-flip setting back to the activity,
// and watches for the native "exit app" request. Native calls run on
// Dispatchers.Default; onScreenFlipVChanged is therefore invoked from that dispatcher.
// Free of Compose so a non-Compose shell can drive it from any coroutine scope.
class GsNativeStateSync(
    private val nativeHandle: Long,
    private val buildInfo: String,
    private val thermalStatusProvider: () -> Int,
    private val batteryPercentProvider: () -> Int,
    private val onScreenFlipVChanged: (Boolean) -> Unit
)
{
    //===================================================================================
    //===================================================================================
    // Pushes the current Kotlin-side state into the native handle once.
    fun refreshNativeState()
    {
        NativeCore.setRendererScreenMode(nativeHandle, NativeCore.getScreenAspectRatio(nativeHandle))
        NativeCore.setRendererVrMode(nativeHandle, NativeCore.isVrModeEnabled(nativeHandle))
        NativeCore.setThermalStatus(nativeHandle, thermalStatusProvider())
        NativeCore.setBatteryPercent(nativeHandle, batteryPercentProvider())
        NativeCore.syncRendererOverlay(nativeHandle, buildInfo)
        onScreenFlipVChanged(NativeCore.isScreenFlipVEnabled(nativeHandle))
    }

    //===================================================================================
    //===================================================================================
    // First sync after the handle is created; also enables the local UDP video output.
    suspend fun runInitialSync()
    {
        withContext(Dispatchers.Default) {
            refreshNativeState()
            NativeCore.setVideoUdpOutput(nativeHandle, "127.0.0.1", 5600)
        }
    }

    //===================================================================================
    //===================================================================================
    // Refreshes native state every 16 ms while a link is active (250 ms when idle) until
    // the native side requests app exit; then calls onExitApp and returns.
    suspend fun runPollLoop(onExitApp: () -> Unit)
    {
        while (true)
        {
            val exitRequested = withContext(Dispatchers.Default) {
                refreshNativeState()
                NativeCore.consumeExitRequested(nativeHandle)
            }
            if (exitRequested)
            {
                onExitApp()
                return
            }
            val needsFastPoll = withContext(Dispatchers.Default) {
                NativeCore.isUdpClientRunning(nativeHandle) ||
                    NativeCore.isRawBroadcastUsbRunning(nativeHandle) ||
                    NativeCore.getActiveTransportKind(nativeHandle) == NativeCore.TRANSPORT_TEST
            }
            delay(if (needsFastPoll) 16 else 250)
        }
    }
}
