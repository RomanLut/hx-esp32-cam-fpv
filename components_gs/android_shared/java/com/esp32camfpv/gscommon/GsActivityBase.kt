package com.esp32camfpv.gscommon

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.hardware.usb.UsbManager
import android.os.BatteryManager
import android.os.Build
import android.os.Environment
import android.os.PowerManager
import android.view.KeyEvent
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import java.util.concurrent.atomic.AtomicInteger

//===================================================================================
//===================================================================================
// Activity core shared by every Android-family GS app (phone/tablet and headsets).
//
// Owns the pieces that are identical across apps: the native handle used for input,
// thermal / battery monitoring, the USB and APFPV Wi-Fi controllers, window setup,
// USB-attach intents and key dispatch. It deliberately does NOT override onCreate,
// onResume or onDestroy: each app calls the helpers below from its own lifecycle
// methods so app-specific steps can be interleaved in a visible, fixed order (the
// Quest build must load the OpenXR loader before the first NativeCore use and start
// its runtime before the controllers are created; see its MainActivity).
//
// Nothing in this class touches NativeCore before configureNativeCore(): the first
// NativeCore access loads android_gs_core, and headset builds must control that order.
abstract class GsActivityBase : ComponentActivity()
{
    // Native GS handle owned by the app's UI composition; 0 while none exists.
    protected var inputNativeHandle: Long = 0L
    private val currentThermalStatus = AtomicInteger(0)
    private val currentBatteryPercent = AtomicInteger(-1)
    private var batteryReceiver: BroadcastReceiver? = null
    private var powerManager: PowerManager? = null
    private var thermalStatusListener: PowerManager.OnThermalStatusChangedListener? = null
    protected lateinit var apfpvWifiController: ApfpvWifiController
    protected lateinit var rawBroadcastUsbController: RawBroadcastUsbController
    protected lateinit var wifiScanUsbController: WifiScanUsbController
    protected lateinit var serialTelemetryUsbController: SerialTelemetryUsbController

    // Leaves the app; called for the runtime menu Exit item and exit keys.
    protected abstract fun exitFromRuntimeMenu()

    //===================================================================================
    //===================================================================================
    // Hides the system bars; they reappear transiently on swipe.
    protected fun applyImmersiveFullscreen()
    {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowInsetsControllerCompat(window, window.decorView).let { controller ->
            controller.hide(WindowInsetsCompat.Type.systemBars())
            controller.systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    //===================================================================================
    //===================================================================================
    // Starts thermal-status and battery-level monitoring (in that order).
    protected fun startDeviceStatusMonitoring()
    {
        setupThermalStatusMonitoring()
        setupBatteryMonitoring()
    }

    //===================================================================================
    //===================================================================================
    // Hands the activity, assets and storage paths to the native core. This is the first
    // NativeCore access and therefore loads android_gs_core.
    protected fun configureNativeCore()
    {
        NativeCore.setActivity(this)
        NativeCore.setAssetManager(assets)
        NativeCore.setSettingsPath(filesDir.resolve("gs.ini").absolutePath)
        NativeCore.setUsbLockDirectory(filesDir.absolutePath)
        installMt7612uFirmware()?.let { NativeCore.setMt7612uFirmwareDirectory(it.absolutePath) }
        val defaultKey = installOpenIpcKey()
        NativeCore.setOpenIpcKeyPaths(filesDir.resolve("gs.key").absolutePath, defaultKey?.absolutePath.orEmpty())
        NativeCore.setRecordingsPath(Environment.getExternalStorageDirectory().absolutePath)
    }

    //===================================================================================
    //===================================================================================
    // Keep an independent default for Restore Default Key. Leave filesDir/gs.key
    // untouched because it may already hold a custom key from an earlier version.
    private fun installOpenIpcKey(): java.io.File?
    {
        val target = filesDir.resolve("gs.default.key")
        if (target.exists())
        {
            return target
        }
        return try
        {
            val temp = filesDir.resolve("gs.default.key.tmp")
            assets.open("gs.key").use { input ->
                temp.outputStream().use { output -> input.copyTo(output) }
            }
            if (!temp.renameTo(target))
            {
                throw java.io.IOException("rename failed for $target")
            }
            target
        }
        catch (e: java.io.FileNotFoundException)
        {
            null
        }
        catch (e: Exception)
        {
            null
        }
    }

    private val keyPicker = registerForActivityResult(ActivityResultContracts.OpenDocument())
    { uri ->
        if (uri == null)
        {
            NativeCore.finishWfbKeyRequest(null, "Import cancelled")
        }
        else
        {
            readWfbKey { contentResolver.openInputStream(uri) }
        }
    }

    private val keyPermission = registerForActivityResult(ActivityResultContracts.RequestPermission())
    { granted ->
        if (granted)
        {
            readDownloadsKey()
        }
        else
        {
            NativeCore.finishWfbKeyRequest(null, "Cannot access Downloads")
        }
    }

    //===================================================================================
    //===================================================================================
    // The Oculus Go has no document picker. Its Android 7 storage permission gives
    // access to Download/gs.key, while newer Android versions use scoped storage.
    internal fun pickWfbKey()
    {
        try
        {
            keyPicker.launch(arrayOf("*/*"))
        }
        catch (e: android.content.ActivityNotFoundException)
        {
            if (Build.VERSION.SDK_INT <= 28)
            {
                keyPermission.launch(android.Manifest.permission.READ_EXTERNAL_STORAGE)
            }
            else
            {
                val dir = getExternalFilesDir(null)
                if (dir == null || !dir.resolve("gs.key").isFile)
                {
                    NativeCore.finishWfbKeyRequest(null, "Put gs.key in Android/data/$packageName/files")
                    return
                }
                readWfbKey { dir.resolve("gs.key").inputStream() }
            }
        }
        catch (e: SecurityException)
        {
            NativeCore.finishWfbKeyRequest(null, "File picker unavailable")
        }
    }

    //===================================================================================
    //===================================================================================
    // Import from the public Downloads folder only on legacy headsets.
    @Suppress("DEPRECATION")
    private fun readDownloadsKey()
    {
        val dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
        if (!dir.resolve("gs.key").isFile)
        {
            NativeCore.finishWfbKeyRequest(null, "Put gs.key in Downloads and select Import Key")
            return
        }
        readWfbKey { dir.resolve("gs.key").inputStream() }
    }

    //===================================================================================
    //===================================================================================
    // Providers can be remote or report an unknown length. Read at most one byte
    // past a WFB key so native validation can reject an oversized file.
    private fun readWfbKey(open: () -> java.io.InputStream?)
    {
        lifecycleScope.launch(Dispatchers.IO)
        {
            try
            {
                val bytes = ByteArray(65)
                var size = 0
                val stream = open() ?: throw java.io.IOException()
                stream.use { input ->
                    while (size < bytes.size)
                    {
                        val count = input.read(bytes, size, bytes.size - size)
                        if (count <= 0)
                        {
                            break
                        }
                        size += count
                    }
                }
                NativeCore.finishWfbKeyRequest(bytes.copyOf(size), "")
            }
            catch (e: Exception)
            {
                NativeCore.finishWfbKeyRequest(null, "Cannot read gs.key")
            }
        }.invokeOnCompletion { cause ->
            if (cause is kotlinx.coroutines.CancellationException)
            {
                NativeCore.finishWfbKeyRequest(null, "Import cancelled")
            }
        }
    }

    //===================================================================================
    //===================================================================================
    // Copies the MT7612U firmware (mt7662.bin, mt7662_rom_patch.bin) from the APK assets
    // into filesDir and returns that directory, or null when the copy failed. Devourer
    // compiles the Realtek firmware in, but loads the MediaTek firmware from files at
    // bring-up, and native code cannot read APK assets by path. Each file is written to a
    // temporary name and renamed, so an interrupted copy never leaves a truncated image
    // that the chip would reject at the next adapter start.
    private fun installMt7612uFirmware(): java.io.File?
    {
        val assetDir = "mt7612u_firmware"
        val targetDir = filesDir.resolve(assetDir)
        return try
        {
            targetDir.mkdirs()
            for (name in listOf("mt7662.bin", "mt7662_rom_patch.bin"))
            {
                val target = targetDir.resolve(name)
                val temp = targetDir.resolve("$name.tmp")
                assets.open("$assetDir/$name").use { input ->
                    temp.outputStream().use { output -> input.copyTo(output) }
                }
                if (!temp.renameTo(target))
                {
                    throw java.io.IOException("rename failed for $target")
                }
            }
            targetDir
        }
        catch (e: Exception)
        {
            android.util.Log.e("GsActivityBase", "MT7612U firmware install failed", e)
            null
        }
    }

    //===================================================================================
    //===================================================================================
    // Creates the APFPV Wi-Fi and USB controllers. The phone build leaves both hooks at
    // their defaults (no-op focus recovery, no focus probe); headset builds pass a VR focus
    // recovery callback and a system-UI focus probe for permission dialogs.
    protected fun createGsControllers(
        requestVrFocusRecovery: (String) -> Unit = {},
        isSystemUiFocused: (() -> Boolean)? = null
    )
    {
        apfpvWifiController = ApfpvWifiController(
            activity = this,
            currentNativeHandle = { inputNativeHandle },
            requestVrFocusRecovery = requestVrFocusRecovery
        )
        rawBroadcastUsbController = RawBroadcastUsbController(
            activity = this,
            currentNativeHandle = { inputNativeHandle },
            requestVrFocusRecovery = requestVrFocusRecovery,
            isSystemUiFocused = isSystemUiFocused
        )
        wifiScanUsbController = WifiScanUsbController(
            activity = this,
            currentNativeHandle = { inputNativeHandle },
            requestVrFocusRecovery = requestVrFocusRecovery
        )
        serialTelemetryUsbController = SerialTelemetryUsbController(
            activity = this,
            requestVrFocusRecovery = requestVrFocusRecovery
        )
    }

    //===================================================================================
    //===================================================================================
    // Landscape orientation, keep-screen-on, edge-to-edge and immersive fullscreen.
    protected fun configureGsWindow()
    {
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        enableEdgeToEdge()
        applyImmersiveFullscreen()
    }

    //===================================================================================
    //===================================================================================
    // Starts the APFPV Wi-Fi controller and, unless disabled, the USB controllers.
    // Safe to call repeatedly (onCreate and every onResume).
    protected fun startGsControllers(startUsbControllers: Boolean = true)
    {
        apfpvWifiController.start()
        if (startUsbControllers)
        {
            rawBroadcastUsbController.start()
            wifiScanUsbController.start()
            serialTelemetryUsbController.start()
        }
    }

    //===================================================================================
    //===================================================================================
    // Re-scans USB adapters when the activity was (re)started by a USB attach intent.
    protected fun handleUsbAttachIntent(intent: Intent?)
    {
        if (intent?.action == UsbManager.ACTION_USB_DEVICE_ATTACHED)
        {
            rawBroadcastUsbController.handleUsbTopologyChanged()
            wifiScanUsbController.handleUsbTopologyChanged()
        }
    }

    //===================================================================================
    //===================================================================================
    // Undoes GS changes that outlive the process (the Bluetooth adapter name the BLE
    // telemetry share sets). Call before Process.killProcess() on exits that skip onDestroy.
    protected fun releaseSystemWideState()
    {
        if (::serialTelemetryUsbController.isInitialized)
        {
            serialTelemetryUsbController.releaseSystemWideState()
        }
    }

    //===================================================================================
    //===================================================================================
    // Releases activity-owned GS resources; call from onDestroy before super.onDestroy().
    protected fun teardownGsActivity()
    {
        NativeCore.setActivity(null)
        teardownThermalStatusMonitoring()
        teardownBatteryMonitoring()
        serialTelemetryUsbController.stop()
        wifiScanUsbController.stop()
        rawBroadcastUsbController.stop()
        apfpvWifiController.stop()
    }

    //===================================================================================
    //===================================================================================
    // Keeps the latest launch intent so onResume sees USB attach intents.
    override fun onNewIntent(intent: Intent)
    {
        super.onNewIntent(intent)
        setIntent(intent)
        applyImmersiveFullscreen()
        handleUsbAttachIntent(intent)
    }

    //===================================================================================
    //===================================================================================
    // Re-applies immersive mode whenever the window regains focus.
    override fun onWindowFocusChanged(hasFocus: Boolean)
    {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus)
        {
            applyImmersiveFullscreen()
        }
    }

    //===================================================================================
    //===================================================================================
    // Routes key presses to the native GS menu. In headset builds the headset controllers
    // do not arrive here (no Android window has input focus while the headset session is
    // focused; they go through the headset runtime and headset_compositor_bridge), so this
    // only serves attached keyboards and other Android input devices there.
    override fun dispatchKeyEvent(event: KeyEvent): Boolean
    {
        if (event.action == KeyEvent.ACTION_DOWN)
        {
            applyImmersiveFullscreen()
            if (sendGsKey(event.keyCode))
            {
                return true
            }
        }
        return super.dispatchKeyEvent(event)
    }

    //===================================================================================
    //===================================================================================
    // True while Left and Right have no use (menu closed, no playback, calibration, spectrum or analog).
    protected fun canOpenGsMenu(): Boolean
    {
        val nativeHandle = inputNativeHandle
        return nativeHandle != 0L && NativeCore.canOpenMenu(nativeHandle)
    }

    //===================================================================================
    //===================================================================================
    // Sends one key press (Android key code) to the native GS menu and handles an exit
    // requested by it. Returns false when there is no native handle or the key is unmapped.
    protected fun sendGsKey(keyCode: Int): Boolean
    {
        val nativeHandle = inputNativeHandle
        if (nativeHandle == 0L || !NativeCore.handleKey(nativeHandle, keyCode))
        {
            return false
        }
        if (NativeCore.consumeExitRequested(nativeHandle))
        {
            exitFromRuntimeMenu()
        }
        return true
    }

    //===================================================================================
    //===================================================================================
    // Latest PowerManager thermal status (0 = none / unsupported).
    protected fun currentThermalStatusValue(): Int
    {
        return currentThermalStatus.get()
    }

    //===================================================================================
    //===================================================================================
    // Latest battery level in percent, or -1 when unknown.
    protected fun currentBatteryPercentValue(): Int
    {
        return currentBatteryPercent.get()
    }

    //===================================================================================
    //===================================================================================
    // Registers for battery level updates and seeds the value from the sticky broadcast.
    private fun setupBatteryMonitoring()
    {
        val filter = IntentFilter(Intent.ACTION_BATTERY_CHANGED)
        val receiver = object : BroadcastReceiver()
        {
            override fun onReceive(context: Context, intent: Intent)
            {
                val level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
                val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, -1)
                currentBatteryPercent.set(if (level >= 0 && scale > 0) level * 100 / scale else -1)
            }
        }
        batteryReceiver = receiver
        // ACTION_BATTERY_CHANGED is a sticky broadcast — registerReceiver returns the last intent
        val sticky = registerReceiver(receiver, filter)
        if (sticky != null)
        {
            val level = sticky.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
            val scale = sticky.getIntExtra(BatteryManager.EXTRA_SCALE, -1)
            currentBatteryPercent.set(if (level >= 0 && scale > 0) level * 100 / scale else -1)
        }
    }

    //===================================================================================
    //===================================================================================
    // Unregisters the battery receiver.
    private fun teardownBatteryMonitoring()
    {
        batteryReceiver?.let { unregisterReceiver(it) }
        batteryReceiver = null
    }

    //===================================================================================
    //===================================================================================
    // Subscribes to PowerManager thermal status changes (API 29+).
    private fun setupThermalStatusMonitoring()
    {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q)
        {
            currentThermalStatus.set(0)
            return
        }

        val manager = getSystemService(PowerManager::class.java) ?: return
        powerManager = manager
        currentThermalStatus.set(manager.currentThermalStatus)
        val listener = PowerManager.OnThermalStatusChangedListener { status ->
            currentThermalStatus.set(status)
        }
        thermalStatusListener = listener
        manager.addThermalStatusListener(mainExecutor, listener)
    }

    //===================================================================================
    //===================================================================================
    // Removes the thermal status listener.
    private fun teardownThermalStatusMonitoring()
    {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q)
        {
            return
        }

        val manager = powerManager ?: return
        val listener = thermalStatusListener ?: return
        manager.removeThermalStatusListener(listener)
        thermalStatusListener = null
        powerManager = null
    }
}
