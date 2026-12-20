package com.esp32camfpv.questgs

import android.content.Intent
import android.os.Bundle
import android.os.SystemClock
import android.util.Log
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.core.splashscreen.SplashScreen.Companion.installSplashScreen
import androidx.lifecycle.lifecycleScope
import com.esp32camfpv.gscommon.AndroidGsDeviceId
import com.esp32camfpv.gscommon.GsActivityBase
import com.esp32camfpv.gscommon.GsNativeStateSync
import com.esp32camfpv.gscommon.KeepAliveService
import com.esp32camfpv.gscommon.NativeCore
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

private val VideoBackgroundColor = Color(0xFF0A0D14)
//===================================================================================
//===================================================================================
// Hosts the Quest OpenXR runtime, GS renderer, hardware controllers, and APFPV Wi-Fi flow.
// Controllers, monitoring, window setup and key handling are shared through
// GsActivityBase; this class adds the OpenXR runtime, KeepAliveService, VR focus
// recovery and the process-exit rules. Keep the lifecycle call order below: the OpenXR
// loader must load before the first NativeCore use, and OpenXR must start (publishing
// its EGL share context) before the renderer creates its context.
class MainActivity : GsActivityBase()
{
    companion object
    {
        private const val TAG = "QuestGs"
        private const val OCULUS_VR_CATEGORY = "com.oculus.intent.category.VR"
        private const val VR_FOCUS_RECOVERY_DELAY_MS = 750L
        private const val VR_FOCUS_RECOVERY_MIN_INTERVAL_MS = 2_000L
    }
    private val autoStartUsbControllers = true
    private var openXrStarted = false
    private var vrFocusRecoveryJob: Job? = null
    private var lastVrFocusRecoveryElapsedMs = 0L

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
        // Kill the process so the next launch starts fresh. Quest's OpenXR runtime
        // and the renderer's EGL share-group bridge keep process-global state that
        // does not survive Activity recreation cleanly — relaunching in the same
        // process hangs (stale EGLContext in headset_compositor_bridge, second
        // xrCreateInstance refused by the Quest runtime).
        android.os.Process.killProcess(android.os.Process.myPid())
    }

    //===================================================================================
    //===================================================================================
    // Loads OpenXR, sets up native core, starts the runtime and the controllers.
    override fun onCreate(savedInstanceState: Bundle?)
    {
        installSplashScreen()
        super.onCreate(savedInstanceState)
        startDeviceStatusMonitoring()
        // Must precede every NativeCore use: this loads libopenxr_loader.so before
        // android_gs_core, which carries a DT_NEEDED on it.
        QuestOpenXr.ensureLoaded()
        configureNativeCore()
        startService(Intent(this, KeepAliveService::class.java))
        if (!openXrStarted)
        {
            openXrStarted = QuestOpenXr.startOpenXr(this)
            Log.i(TAG, "startOpenXr(onCreate) result=$openXrStarted")
        }
        createGsControllers(
            requestVrFocusRecovery = { reason -> scheduleVrFocusRecovery(reason) },
            // Enables the OpenXR focus-transition fallback for permission dialogs that
            // Horizon closes without delivering the PendingIntent broadcast.
            isSystemUiFocused = { QuestOpenXr.isOpenXrFocused() }
        )
        configureGsWindow()
        val gsDeviceId = AndroidGsDeviceId.fromContext(this)

        setContent {
            MaterialTheme {
                Surface(modifier = Modifier.fillMaxSize()) {
                    AndroidGsApp(
                        gsDeviceId = gsDeviceId,
                        onHandleChanged = { inputNativeHandle = it },
                        thermalStatusProvider = { currentThermalStatusValue() },
                        batteryPercentProvider = { currentBatteryPercentValue() },
                        onExitApp = { exitFromRuntimeMenu() },
                        onScreenFlipVChanged = { flipV -> applyScreenFlipV(flipV) }
                    )
                }
            }
        }

        startGsControllers(startUsbControllers = autoStartUsbControllers)
        handleUsbAttachIntent(intent)
    }

    //===================================================================================
    //===================================================================================
    // Starts OpenXR if needed, then restores immersive mode and the controllers.
    override fun onResume()
    {
        super.onResume()
        if (!openXrStarted)
        {
            openXrStarted = QuestOpenXr.startOpenXr(this)
            Log.i(TAG, "startOpenXr(onResume) result=$openXrStarted")
        }
        applyImmersiveFullscreen()
        startGsControllers(startUsbControllers = autoStartUsbControllers)
        handleUsbAttachIntent(intent)
    }

    //===================================================================================
    //===================================================================================
    // Re-launches this activity into VR focus after a Horizon overlay failed to return it.
    private fun scheduleVrFocusRecovery(reason: String)
    {
        vrFocusRecoveryJob?.cancel()
        vrFocusRecoveryJob = lifecycleScope.launch(Dispatchers.Main) {
            // Wi-Fi and permission callbacks run when their Horizon overlay has completed. Give
            // Horizon time to restore focus naturally before reactivating this singleTask.
            delay(VR_FOCUS_RECOVERY_DELAY_MS)
            if (isFinishing || isDestroyed || !openXrStarted || QuestOpenXr.isOpenXrFocused())
            {
                return@launch
            }

            val now = SystemClock.elapsedRealtime()
            if (now - lastVrFocusRecoveryElapsedMs < VR_FOCUS_RECOVERY_MIN_INTERVAL_MS)
            {
                return@launch
            }
            lastVrFocusRecoveryElapsedMs = now
            Log.i(TAG, "Recovering Quest VR focus after $reason")
            val focusIntent = Intent(this@MainActivity, MainActivity::class.java).apply {
                action = Intent.ACTION_MAIN
                addCategory(OCULUS_VR_CATEGORY)
                addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
            }
            startActivity(focusIntent)
        }
    }

    //===================================================================================
    //===================================================================================
    // Tears down activity-owned resources and resets process-global XR state when finished.
    override fun onDestroy()
    {
        val terminateProcessAfterDestroy = isFinishing
        vrFocusRecoveryJob?.cancel()
        vrFocusRecoveryJob = null
        if (openXrStarted)
        {
            QuestOpenXr.stopOpenXr()
            openXrStarted = false
        }
        teardownGsActivity()
        if (terminateProcessAfterDestroy)
        {
            // Horizon can finish the immersive activity without using the in-app Exit menu.
            // KeepAliveService otherwise preserves stale process-global OpenXR/EGL state, and
            // the next Library launch is rejected by the runtime and returns to Home.
            stopService(Intent(this, KeepAliveService::class.java))
        }
        super.onDestroy()
        if (terminateProcessAfterDestroy)
        {
            Log.i(TAG, "Terminating finished Quest GS process after OpenXR teardown")
            android.os.Process.killProcess(android.os.Process.myPid())
        }
    }
}

//===================================================================================
//===================================================================================
// Owns the native handle for the composition lifetime and drives offscreen rendering.
@Composable
private fun AndroidGsApp(
    gsDeviceId: Int,
    onHandleChanged: (Long) -> Unit,
    thermalStatusProvider: () -> Int,
    batteryPercentProvider: () -> Int,
    onExitApp: () -> Unit,
    onScreenFlipVChanged: (Boolean) -> Unit = {}
)
{
    val nativeHandle = remember(gsDeviceId) { NativeCore.createHandle(gsDeviceId) }
    val buildInfo = remember { NativeCore.getBuildInfo() }
    val stateSync = remember(nativeHandle) {
        GsNativeStateSync(
            nativeHandle = nativeHandle,
            buildInfo = buildInfo,
            thermalStatusProvider = thermalStatusProvider,
            batteryPercentProvider = batteryPercentProvider,
            onScreenFlipVChanged = onScreenFlipVChanged
        )
    }

    DisposableEffect(nativeHandle) {
        onHandleChanged(nativeHandle)
        // Trigger renderer EGL init in offscreen pbuffer mode. The Quest build
        // doesn't display an Android Surface — drawing goes into a 1280x720 FBO
        // shared with the OpenXR thread. A null Surface here signals "init in
        // offscreen mode" to the JNI bridge.
        NativeCore.setRenderSurface(nativeHandle, null)
        stateSync.start(onExitApp)
        onDispose {
            onHandleChanged(0L)
            // The sync's native calls must have returned before the handle is destroyed
            // (see GsNativeStateSync).
            stateSync.stopAndWait()
            NativeCore.clearRenderSurface(nativeHandle)
            NativeCore.stopUdpClient(nativeHandle)
            NativeCore.destroyHandle(nativeHandle)
        }
    }

    // No on-screen Compose content — the user only sees the OpenXR head-locked
    // composition layer. The empty background just satisfies the Surface slot.
    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(VideoBackgroundColor)
    )
}
