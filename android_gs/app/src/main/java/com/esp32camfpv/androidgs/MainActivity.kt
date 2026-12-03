package com.esp32camfpv.androidgs

import android.os.Bundle
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.core.splashscreen.SplashScreen.Companion.installSplashScreen
import com.esp32camfpv.gscommon.AndroidGsDeviceId
import com.esp32camfpv.gscommon.GsActivityBase
import com.esp32camfpv.gscommon.GsNativeStateSync
import com.esp32camfpv.gscommon.NativeCore
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking

private val VideoBackgroundColor = Color(0xFF0A0D14)
//===================================================================================
//===================================================================================
// Phone/tablet GS activity: renders into a SurfaceView. Controllers, monitoring, window
// setup and key handling are shared through GsActivityBase.
class MainActivity : GsActivityBase()
{
    //===================================================================================
    //===================================================================================
    // Leaves the app from the runtime menu.
    override fun exitFromRuntimeMenu()
    {
        finishAndRemoveTask()
    }

    //===================================================================================
    //===================================================================================
    // Sets up native core, controllers and the Compose SurfaceView host.
    override fun onCreate(savedInstanceState: Bundle?)
    {
        installSplashScreen()
        super.onCreate(savedInstanceState)
        startDeviceStatusMonitoring()
        configureNativeCore()
        // The phone build leaves the controllers' platform hooks (VR focus recovery,
        // focus probe) at their no-op defaults.
        createGsControllers()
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
                        onUserInteraction = { applyImmersiveFullscreen() },
                        onExitApp = { exitFromRuntimeMenu() },
                        onScreenFlipVChanged = { flipV -> applyScreenFlipV(flipV) }
                    )
                }
            }
        }

        startGsControllers()
    }

    //===================================================================================
    //===================================================================================
    // Restores immersive mode and (re)starts the controllers.
    override fun onResume()
    {
        super.onResume()
        applyImmersiveFullscreen()
        startGsControllers()
        handleUsbAttachIntent(intent)
    }

    //===================================================================================
    //===================================================================================
    // Releases activity-owned GS resources.
    override fun onDestroy()
    {
        teardownGsActivity()
        super.onDestroy()
    }
}

//===================================================================================
//===================================================================================
// Owns the native handle for the composition lifetime and hosts the video surface.
@Composable
private fun AndroidGsApp(
    gsDeviceId: Int,
    onHandleChanged: (Long) -> Unit,
    thermalStatusProvider: () -> Int,
    batteryPercentProvider: () -> Int,
    onUserInteraction: () -> Unit,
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
        stateSync.start(onExitApp)
        onDispose {
            onHandleChanged(0L)
            // The sync's native calls must have returned before the handle is destroyed
            // (see GsNativeStateSync).
            stateSync.stopAndWait()
            NativeCore.stopUdpClient(nativeHandle)
            NativeCore.destroyHandle(nativeHandle)
        }
    }

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(VideoBackgroundColor)
    ) {
        NativeVideoSurface(
            nativeHandle = nativeHandle,
            onUserInteraction = onUserInteraction,
            modifier = Modifier.fillMaxSize()
        )
    }
}

//===================================================================================
//===================================================================================
// SurfaceView that feeds its Surface to the native renderer and forwards touches.
@Composable
private fun NativeVideoSurface(
    nativeHandle: Long,
    onUserInteraction: () -> Unit,
    modifier: Modifier = Modifier
) {
    val scope = rememberCoroutineScope()
    val lifecycleOwner = LocalLifecycleOwner.current
    val surfaceViewRef = remember { AtomicReference<SurfaceView?>(null) }
    val touchRepeatJobRef = remember { AtomicReference<Job?>(null) }

    DisposableEffect(nativeHandle, lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) {
                val surfaceView = surfaceViewRef.get()
                val surface = surfaceView?.holder?.surface
                if (surface != null && surface.isValid) {
                    NativeCore.setRenderSurface(nativeHandle, surface)
                }
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose {
            // The repeat job calls into the native handle on Dispatchers.Default; wait for
            // an in-flight call to return before the parent destroys the handle (same race
            // as GsNativeStateSync). The job never needs the main thread to finish.
            touchRepeatJobRef.getAndSet(null)?.let { job -> runBlocking { job.cancelAndJoin() } }
            lifecycleOwner.lifecycle.removeObserver(observer)
        }
    }

    AndroidView(
        modifier = modifier,
        factory = { context ->
            SurfaceView(context).apply {
                surfaceViewRef.set(this)
                isClickable = true
                isFocusable = true
                setOnTouchListener { _, event ->
                    when (event.actionMasked) {
                        MotionEvent.ACTION_DOWN -> {
                            onUserInteraction()
                            touchRepeatJobRef.getAndSet(null)?.cancel()
                            val downX = event.x
                            val downY = event.y
                            val viewWidth = width.toFloat()
                            val viewHeight = height.toFloat()
                            val repeatJob = scope.launch(Dispatchers.Default) {
                                val repeatable = NativeCore.handleTouchDown(
                                    nativeHandle,
                                    downX,
                                    downY,
                                    viewWidth,
                                    viewHeight
                                )
                                if (repeatable) {
                                    delay(1000)
                                    while (isActive) {
                                        NativeCore.handleTap(
                                            nativeHandle,
                                            downX,
                                            downY,
                                            viewWidth,
                                            viewHeight
                                        )
                                        delay(100)
                                    }
                                }
                            }
                            touchRepeatJobRef.set(repeatJob)
                            true
                        }
                        MotionEvent.ACTION_UP,
                        MotionEvent.ACTION_CANCEL -> {
                            touchRepeatJobRef.getAndSet(null)?.cancel()
                            onUserInteraction()
                            true
                        }
                        else -> true
                    }
                }
                holder.addCallback(object : SurfaceHolder.Callback {
                    override fun surfaceCreated(holder: SurfaceHolder) {
                        NativeCore.setRenderSurface(nativeHandle, holder.surface)
                    }

                    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                        NativeCore.setRenderSurface(nativeHandle, holder.surface)
                    }

                    override fun surfaceDestroyed(holder: SurfaceHolder) {
                        NativeCore.clearRenderSurface(nativeHandle)
                    }
                })
            }
        },
        update = { view ->
            surfaceViewRef.set(view)
            val surface = view.holder.surface
            if (surface != null && surface.isValid) {
                NativeCore.setRenderSurface(nativeHandle, surface)
            }
        }
    )
}
