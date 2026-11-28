package com.esp32camfpv.gogs

import android.content.Intent
import android.os.Bundle
import android.util.Log
import android.view.KeyEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.lifecycle.lifecycleScope
import com.esp32camfpv.gscommon.AndroidGsDeviceId
import com.esp32camfpv.gscommon.GsActivityBase
import com.esp32camfpv.gscommon.GsNativeStateSync
import com.esp32camfpv.gscommon.KeepAliveService
import com.esp32camfpv.gscommon.NativeCore
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch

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
    private val nativeJobs = mutableListOf<Job>()

    //===================================================================================
    //===================================================================================
    // Stops the keep-alive service, finishes the task and kills the process.
    override fun exitFromRuntimeMenu()
    {
        stopService(Intent(this, KeepAliveService::class.java))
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

        val surfaceView = SurfaceView(this)
        surfaceView.holder.addCallback(this)
        setContentView(surfaceView)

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
            thermalStatusProvider = { currentThermalStatusValue() },
            batteryPercentProvider = { currentBatteryPercentValue() },
            // GS_HEADSET forces vertical flip off; the headset has no screen orientation.
            onScreenFlipVChanged = {}
        )
        nativeJobs += lifecycleScope.launch { stateSync.runInitialSync() }
        nativeJobs += lifecycleScope.launch { stateSync.runPollLoop { exitFromRuntimeMenu() } }
    }

    //===================================================================================
    //===================================================================================
    // Stops the state sync loops and destroys the GS native handle.
    private fun destroyNativeHandle()
    {
        nativeJobs.forEach { it.cancel() }
        nativeJobs.clear()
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
    // Drops Android's Back key. The Go controller's Back button is read through VrApi
    // (vrapi_go_runtime.cpp maps it to Escape = menu back); the shared phone mapping would
    // turn an Android KEYCODE_BACK into LeftArrow, which adjustable menu rows consume as
    // "decrease" instead of going back, and unconsumed Back would finish the activity.
    override fun dispatchKeyEvent(event: KeyEvent): Boolean
    {
        if (event.keyCode == KeyEvent.KEYCODE_BACK)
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
