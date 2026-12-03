package com.esp32camfpv.gscommon

import android.os.Handler
import android.os.Looper
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext

//===================================================================================
//===================================================================================
// Periodic Kotlin -> native state sync shared by every Android-family GS app.
//
// Pushes screen mode, VR mode, thermal status, battery level and the overlay build
// info into the native handle, reports the vertical-flip setting back to the activity,
// and watches for the native "exit app" request. Native calls run on
// Dispatchers.Default; onScreenFlipVChanged is therefore invoked from that dispatcher.
//
// The sync owns its coroutine (start / stopAndWait) because the native handle must not
// be destroyed while one of its native calls is still running. Cancelling a coroutine
// does not interrupt a call already inside withContext(Dispatchers.Default): when the
// phone app's activity was recreated (USB permission dialogs), the handle was destroyed
// on the main thread while the poll loop was still inside a native call, and the app
// aborted with "pthread_mutex_lock called on a destroyed mutex" in consumeExitRequested.
// Owners call stopAndWait() before NativeCore.destroyHandle().
class GsNativeStateSync(
    private val nativeHandle: Long,
    private val buildInfo: String,
    private val thermalStatusProvider: () -> Int,
    private val batteryPercentProvider: () -> Int,
    private val onScreenFlipVChanged: (Boolean) -> Unit
)
{
    // Runs entirely on Dispatchers.Default, so stopAndWait() can block the main thread
    // without deadlocking: completing the job never needs the main thread.
    private val syncJob = SupervisorJob()
    private val syncScope = CoroutineScope(Dispatchers.Default + syncJob)
    private val mainHandler = Handler(Looper.getMainLooper())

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
    // Starts the initial sync followed by the poll loop. onExitApp is posted to the main
    // thread when the native side requests app exit.
    fun start(onExitApp: () -> Unit)
    {
        syncScope.launch {
            runInitialSync()
            runPollLoop { mainHandler.post { onExitApp() } }
        }
    }

    //===================================================================================
    //===================================================================================
    // Stops the sync and waits until its in-flight native call (if any) has returned.
    // Call before destroying the native handle; the wait is at most one state refresh.
    fun stopAndWait()
    {
        runBlocking { syncJob.cancelAndJoin() }
    }

    //===================================================================================
    //===================================================================================
    // First sync after the handle is created; also enables the local UDP video output.
    private suspend fun runInitialSync()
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
    private suspend fun runPollLoop(onExitApp: () -> Unit)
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
