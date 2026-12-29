package com.esp32camfpv.gogs

import android.content.Intent
import android.os.Bundle
import android.util.Log
import android.view.KeyEvent
import android.view.SurfaceHolder
import com.esp32camfpv.gscommon.AndroidGsDeviceId
import com.esp32camfpv.gscommon.GsActivityBase
import com.esp32camfpv.gscommon.GsNativeStateSync
import com.esp32camfpv.gscommon.KeepAliveService
import com.esp32camfpv.gscommon.NativeCore

//===================================================================================
//===================================================================================
// Hosts the Oculus Go VrApi runtime, GS renderer, hardware controllers, and APFPV Wi-Fi.
//
// The content view is a bare SurfaceView: VrApi needs an Android window surface to
// present to (unlike OpenXR on Quest). Nothing is drawn into it by Android; the user only
// sees the VrApi head-locked panel. Lifecycle order matters:
//   - configureNativeCore() is the first NativeCore use and loads android_gs_core;
//   - GoVrApi.start() must run before the native handle's render surface is set, because
//     the VrApi thread publishes the EGL share context the renderer's context joins;
//   - VR mode follows onResume/onPause and the surface callbacks (VrApi.h lifecycle).
class MainActivity : GsActivityBase(), SurfaceHolder.Callback
{
    companion object
    {
        private const val TAG = "GoGs"
    }
    private val autoStartUsbControllers = true
    private var vrApiStarted = false
    private var nativeHandle = 0L
    private var nativeStateSync: GsNativeStateSync? = null
    private val thermalMonitor = GoThermalMonitor()

    //===================================================================================
    //===================================================================================
    // Stops the keep-alive service, restores system-wide state (Bluetooth name), finishes
    // the task and kills the process.
    override fun exitFromRuntimeMenu()
    {
        stopService(Intent(this, KeepAliveService::class.java))
        // onDestroy, which would restore it, does not run before the kill below.
        releaseSystemWideState()
        finishAndRemoveTask()
        // Kill the process so the next launch starts fresh: the renderer's EGL share-group
        // bridge (headset_compositor_bridge) keeps process-global state that does not
        // survive Activity recreation cleanly (same rule as the Quest build).
        android.os.Process.killProcess(android.os.Process.myPid())
    }

    //===================================================================================
    //===================================================================================
    // Sets up native core, the VrApi runtime, the GS handle and the controllers.
    override fun onCreate(savedInstanceState: Bundle?)
    {
        super.onCreate(savedInstanceState)
        startDeviceStatusMonitoring()
        configureNativeCore()
        startService(Intent(this, KeepAliveService::class.java))

        val surfaceView = GoVolumeKeySurfaceView(this, ::onVolumePress)
        surfaceView.holder.addCallback(this)
        setContentView(surfaceView)
        // Focus is required for the pre-IME volume key path (see GoVolumeKeySurfaceView).
        surfaceView.requestFocus()

        if (!vrApiStarted)
        {
            vrApiStarted = GoVrApi.start(this)
            Log.i(TAG, "GoVrApi.start result=$vrApiStarted")
        }
        createGsControllers()
        configureGsWindow()
        createNativeHandle()
        startGsControllers(startUsbControllers = autoStartUsbControllers)
        handleUsbAttachIntent(intent)
    }

    //===================================================================================
    //===================================================================================
    // Creates the GS native handle, starts offscreen rendering and the state sync loops.
    private fun createNativeHandle()
    {
        nativeHandle = NativeCore.createHandle(AndroidGsDeviceId.fromContext(this))
        inputNativeHandle = nativeHandle
        // A null Surface puts the renderer into offscreen mode: it draws into a 1280x720
        // FBO shared with the VrApi thread instead of presenting to an Android Surface.
        NativeCore.setRenderSurface(nativeHandle, null)

        val stateSync = GsNativeStateSync(
            nativeHandle = nativeHandle,
            buildInfo = NativeCore.getBuildInfo(),
            // Android 7 has no PowerManager thermal status.
            thermalStatusProvider = { thermalMonitor.status() },
            batteryPercentProvider = { currentBatteryPercentValue() }
        )
        stateSync.start { exitFromRuntimeMenu() }
        nativeStateSync = stateSync
    }

    //===================================================================================
    //===================================================================================
    // Stops the state sync and destroys the GS native handle. The sync's native calls
    // must have returned before the handle is destroyed (see GsNativeStateSync).
    private fun destroyNativeHandle()
    {
        nativeStateSync?.stopAndWait()
        nativeStateSync = null
        if (nativeHandle != 0L)
        {
            inputNativeHandle = 0L
            NativeCore.clearRenderSurface(nativeHandle)
            NativeCore.stopUdpClient(nativeHandle)
            NativeCore.destroyHandle(nativeHandle)
            nativeHandle = 0L
        }
    }

    //===================================================================================
    //===================================================================================
    // Lets VrApi enter VR mode, then restores immersive mode and the controllers.
    override fun onResume()
    {
        super.onResume()
        GoVrApi.setResumed(true)
        applyImmersiveFullscreen()
        startGsControllers(startUsbControllers = autoStartUsbControllers)
        handleUsbAttachIntent(intent)
    }

    //===================================================================================
    //===================================================================================
    // VrApi must leave VR mode when the activity pauses.
    override fun onPause()
    {
        GoVrApi.setResumed(false)
        super.onPause()
    }

    //===================================================================================
    //===================================================================================
    // Maps a headset volume press to a GS menu key by how long it was held:
    //   short (< 0.3 s): Vol+ -> Down,  Vol- -> Up
    //   0.3 s .. 5 s:    menu closed: either button -> Enter (opens the menu);
    //                    otherwise Vol+ -> Right, Vol- -> Left
    //   5 s:             Vol+ -> R,     Vol- -> G, while the button is still down
    // During playback, see playbackKey(), only the 5 s are the same.
    // "Menu closed" excludes playback, lens calibration and the Spectrum and Analog modes, which use
    // Left/Right. In these modes the short Vol- (Up) opens the menu.
    private fun onVolumePress(keyCode: Int, heldMs: Long)
    {
        val up = keyCode == KeyEvent.KEYCODE_VOLUME_UP
        val gsKey = when
        {
            heldMs >= GoVolumeKeySurfaceView.LONG_HOLD_MS -> if (up) KeyEvent.KEYCODE_R else KeyEvent.KEYCODE_G
            NativeCore.isPlaybackActive(nativeHandle) -> playbackKey(up, heldMs >= 300)
            heldMs >= 300 && canOpenGsMenu() -> KeyEvent.KEYCODE_ENTER
            heldMs >= 300 -> if (up) KeyEvent.KEYCODE_DPAD_RIGHT else KeyEvent.KEYCODE_DPAD_LEFT
            else -> if (up) KeyEvent.KEYCODE_DPAD_DOWN else KeyEvent.KEYCODE_DPAD_UP
        }
        Log.i(TAG, "volume key $keyCode held ${heldMs} ms -> GS key $gsKey")
        sendGsKey(gsKey)
    }

    //===================================================================================
    //===================================================================================
    // The volume buttons while a recording plays:
    //   short: Vol+ -> 5 s forward,  Vol- -> 5 s back
    //   long:  Vol+ -> faster, or go on after a stop
    //          Vol- -> stop, and when it is stopped already -> back to the list of files
    private fun playbackKey(up: Boolean, long: Boolean): Int
    {
        return when
        {
            !long -> if (up) KeyEvent.KEYCODE_DPAD_UP else KeyEvent.KEYCODE_DPAD_DOWN
            up -> KeyEvent.KEYCODE_DPAD_RIGHT
            NativeCore.isPlaybackStopped(nativeHandle) -> KeyEvent.KEYCODE_ENTER
            else -> KeyEvent.KEYCODE_SPACE
        }
    }

    //===================================================================================
    //===================================================================================
    // Drops Android's Back key. The Go controller's Back button is read through VrApi
    // (vrapi_go_runtime.cpp maps it to Escape = menu back); the shared phone mapping would
    // turn an Android KEYCODE_BACK into LeftArrow, which adjustable menu rows consume as
    // "decrease" instead of going back, and unconsumed Back would finish the activity.
    // Also drops volume keys: real presses are taken by GoVolumeKeySurfaceView before
    // they get here; a volume key reaching this point is VrApi's synthetic click
    // (InputHooks re-injects one on release when it saw the real press, e.g. while the
    // view had no focus) and must not be handled a second time.
    override fun dispatchKeyEvent(event: KeyEvent): Boolean
    {
        val keyCode = event.keyCode
        if (keyCode == KeyEvent.KEYCODE_BACK
            || keyCode == KeyEvent.KEYCODE_VOLUME_UP
            || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN)
        {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun surfaceCreated(holder: SurfaceHolder)
    {
    }

    //===================================================================================
    //===================================================================================
    // Hands the (possibly new) surface to VrApi.
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int)
    {
        GoVrApi.setSurface(holder.surface)
    }

    //===================================================================================
    //===================================================================================
    // Blocks until VrApi stopped presenting to the surface that is going away.
    override fun surfaceDestroyed(holder: SurfaceHolder)
    {
        GoVrApi.setSurface(null)
    }

    //===================================================================================
    //===================================================================================
    // Stops VrApi, releases activity resources and the native handle; kills the process
    // when finishing (see exitFromRuntimeMenu).
    override fun onDestroy()
    {
        val terminateProcessAfterDestroy = isFinishing
        if (vrApiStarted)
        {
            GoVrApi.stop()
            vrApiStarted = false
        }
        teardownGsActivity()
        destroyNativeHandle()
        if (terminateProcessAfterDestroy)
        {
            stopService(Intent(this, KeepAliveService::class.java))
        }
        super.onDestroy()
        if (terminateProcessAfterDestroy)
        {
            Log.i(TAG, "Terminating finished Go GS process after VrApi teardown")
            android.os.Process.killProcess(android.os.Process.myPid())
        }
    }
}
