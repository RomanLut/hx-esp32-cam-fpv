package com.esp32camfpv.gscommon

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.SystemClock
import android.util.Log
import androidx.activity.ComponentActivity
import androidx.core.app.ActivityCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.lifecycleScope
import com.hoho.android.usbserial.driver.UsbSerialPort
import com.hoho.android.usbserial.driver.UsbSerialProber
import com.hoho.android.usbserial.util.SerialInputOutputManager
import java.util.concurrent.Executors
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

//===================================================================================
//===================================================================================
// Bridges one USB-UART device to native telemetry with single-flight permission handling.
//
// Permission dialogs are requested only from the periodic pass, never from attach events:
// a hub reports each child as a separate attach, and when the GS is the default handler of
// another child (the RTL adapters on the Oculus Go) the system restarts the GS activity for
// that later attach, which raises the GS task above a dialog opened for the UART a few
// hundred milliseconds earlier. The buried dialog is never answered, so a request that is
// still pending while the GS is back in front is treated as covered and issued again.
//
// requestVrFocusRecovery is a no-op on the phone build; the Quest build uses it to
// reclaim VR input after the system permission dialog has taken focus away.
//
// The same telemetry UART slot can instead be served by BleTelemetryLink (an hx_espnow_rc
// transmitter in BLEMAVLINK mode) when the user selects BleTelemetryLink.UART_IDENTIFIER.
// "Auto" never uses BLE: a continuous BLE scan shares the 2.4 GHz radio with built-in
// Wi-Fi (APFPV) and would start on every GS that has no USB UART plugged in.
// Only one of USB and BLE is open at a time, so native sees a single serial port.
//
// The controller also drives BleTelemetryShare (GS setting "BLE Telemetry Share": Off,
// Read-only, On): the GS advertises as "HXGS" so a phone app can read the air telemetry
// and, when On, send MAVLink to the air unit; native merges the phone's packets with this
// UART's stream.
class SerialTelemetryUsbController(
    private val activity: ComponentActivity,
    private val requestVrFocusRecovery: (String) -> Unit = {}
)
{
    private val usbManager =
        activity.applicationContext.getSystemService(Context.USB_SERVICE) as UsbManager

    // Scoped to the installed package so two GS apps on one device cannot observe each
    // other's permission broadcasts.
    private val actionUsbPermission =
        "${activity.applicationContext.packageName}.USB_PERMISSION"

    private var syncJob: Job? = null
    private var receiverRegistered = false
    private var permissionRequestPendingDeviceName: String? = null
    // Lifecycle evidence for a covered dialog: the dialog pauses the GS when it opens; if
    // the GS is resumed again without a result, something was started above the dialog.
    private var permissionRequestObservedPause = false
    private var lastResumedAtMs = 0L
    private val permissionDeniedDeviceNames = mutableSetOf<String>()
    private var lastPermissionSelection: String? = null
    private var usbDetachGeneration = 0L
    private var reconciledUsbDetachGeneration = 0L
    private val syncMutex = Mutex()

    private var activeDeviceName: String? = null
    private var activeConnection: UsbDeviceConnection? = null
    private var activeSerialPort: UsbSerialPort? = null
    private var activeIoManager: SerialInputOutputManager? = null
    private val ioExecutor = Executors.newSingleThreadExecutor()

    private val bleLink = BleTelemetryLink(activity, object : BleTelemetryLink.Listener
    {
        override fun onBleLinkOpened()
        {
            NativeCore.serialTelemetryOnOpen()
        }

        override fun onBleLinkBytes(data: ByteArray)
        {
            NativeCore.serialTelemetryOnBytes(data, data.size)
        }

        override fun onBleLinkClosed()
        {
            NativeCore.serialTelemetryOnClose()
        }
    })
    private var blePermissionRequested = false

    private val bleShare = BleTelemetryShare(activity)
    private var lastBleShareMode: Int? = null
    private var bleSharePermissionRequested = false

    private val lifecycleObserver = LifecycleEventObserver { _, event ->
        when (event)
        {
            Lifecycle.Event.ON_PAUSE ->
            {
                if (permissionRequestPendingDeviceName != null)
                {
                    permissionRequestObservedPause = true
                }
            }
            Lifecycle.Event.ON_RESUME -> lastResumedAtMs = SystemClock.uptimeMillis()
            else -> {}
        }
    }
    private var lifecycleObserverRegistered = false

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            when (intent?.action) {
                actionUsbPermission -> {
                    val permissionDevice = intent.getUsbDevice() ?: findSupportedDevice("auto")
                    UsbPermissionRequestCoordinator.release(PERMISSION_OWNER)
                    permissionRequestPendingDeviceName = null
                    permissionRequestObservedPause = false
                    Log.i(LOG_TAG, "USB permission result for ${permissionDevice?.deviceName}: " +
                        "granted=${intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)}")
                    if (intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                        permissionDevice?.deviceName?.let { permissionDeniedDeviceNames.remove(it) }
                    } else {
                        permissionDevice?.deviceName?.let { permissionDeniedDeviceNames.add(it) }
                    }
                    requestVrFocusRecovery("serialUsbPermissionResult")
                    activity.lifecycleScope.launch(Dispatchers.Main) { syncNowSafely() }
                }

                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    activity.lifecycleScope.launch(Dispatchers.Main) {
                        syncMutex.withLock {
                            // Only the device the dialog is actually about may cancel the
                            // in-flight request. Another child detaching on the same hub must
                            // not erase a permission request the user has not answered yet.
                            val detachedDeviceName = intent.getUsbDevice()?.deviceName
                            if (permissionRequestPendingDeviceName == detachedDeviceName) {
                                UsbPermissionRequestCoordinator.release(PERMISSION_OWNER)
                                permissionRequestPendingDeviceName = null
                                permissionRequestObservedPause = false
                            }
                            detachedDeviceName?.let { permissionDeniedDeviceNames.remove(it) }
                            usbDetachGeneration++
                        }
                        syncNowSafely(allowPermissionRequest = false)
                    }
                }

                UsbManager.ACTION_USB_DEVICE_ATTACHED -> {
                    activity.lifecycleScope.launch(Dispatchers.Main) {
                        syncMutex.withLock {
                            // Do not let another child on the same hub erase an in-flight UART
                            // permission request before the system delivers its result.
                            intent.getUsbDevice()?.deviceName?.let {
                                permissionDeniedDeviceNames.remove(it)
                            }
                        }
                        // Open a UART that already has permission right away (a default
                        // handler is granted on attach), but leave a permission dialog to
                        // the periodic pass, after the hub's attach burst has finished.
                        syncNowSafely(allowPermissionRequest = false)
                    }
                }
            }
        }
    }

    fun start() {
        if (!receiverRegistered) {
            val filter = IntentFilter().apply {
                addAction(actionUsbPermission)
                addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
                addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                activity.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED)
            } else {
                @Suppress("DEPRECATION")
                activity.registerReceiver(receiver, filter)
            }
            receiverRegistered = true
        }
        if (!lifecycleObserverRegistered) {
            activity.lifecycle.addObserver(lifecycleObserver)
            lifecycleObserverRegistered = true
        }

        NativeCore.setSerialTelemetryWriter(::writeBytesFromNative)
        NativeCore.setBleTelemetryShareWriter(bleShare::write)

        if (syncJob != null) return
        syncJob = activity.lifecycleScope.launch(Dispatchers.Main) {
            while (true) {
                syncNowSafely(allowPermissionRequest = true)
                delay(SYNC_PERIOD_MS)
            }
        }
    }

    fun stop() {
        UsbPermissionRequestCoordinator.release(PERMISSION_OWNER)
        permissionRequestPendingDeviceName = null
        permissionRequestObservedPause = false
        if (lifecycleObserverRegistered) {
            activity.lifecycle.removeObserver(lifecycleObserver)
            lifecycleObserverRegistered = false
        }
        syncJob?.cancel()
        syncJob = null
        activity.lifecycleScope.launch(Dispatchers.Main) {
            syncMutex.withLock { teardownActive() }
        }
        bleLink.setEnabled(false)
        // Restores the Bluetooth adapter name the share changed to "HXGS".
        bleShare.setMode(BleTelemetryShare.MODE_OFF)
        NativeCore.setBleTelemetryShareWriter(null)
        if (receiverRegistered) {
            activity.unregisterReceiver(receiver)
            receiverRegistered = false
        }
        NativeCore.setSerialTelemetryWriter(null)
    }

    // Undoes what the controller changed outside the process: the Bluetooth adapter name
    // the BLE telemetry share set to "HXGS". For exits that kill the process without
    // onDestroy (and so without stop()); the next sync, if any, re-applies the setting.
    fun releaseSystemWideState() {
        bleShare.setMode(BleTelemetryShare.MODE_OFF)
    }

    private suspend fun syncNowSafely(allowPermissionRequest: Boolean = true)
    {
        try
        {
            syncNow(allowPermissionRequest)
        }
        catch (cancelled: CancellationException)
        {
            throw cancelled
        }
        catch (error: Throwable)
        {
            // A detach can invalidate UsbDevice/UsbSerialPort between discovery and open.
            // Keep periodic reconciliation alive so reappearing hardware recovers automatically.
            Log.e(LOG_TAG, "Serial USB reconciliation failed; polling will continue", error)
        }
    }

    private suspend fun syncNow(allowPermissionRequest: Boolean) {
        syncMutex.withLock {
            // Publish the current set of attached UART devices first so the OSD
            // menu list reflects the latest state even when "None" is selected.
            publishUartList()

            val linkConfig = try { NativeCore.getTelemetryLinkConfig() } catch (_: Throwable) { null }
            val selection = linkConfig?.getOrNull(0) ?: "auto"
            val bleKey = linkConfig?.getOrNull(1)?.toIntOrNull() ?: 0
            val bleShareMode = linkConfig?.getOrNull(2)?.toIntOrNull() ?: BleTelemetryShare.MODE_OFF
            if (selection != lastPermissionSelection) {
                clearPermissionRequest()
                permissionDeniedDeviceNames.clear()
                lastPermissionSelection = selection
                blePermissionRequested = false
            }
            if (bleShareMode != lastBleShareMode) {
                // Asked again after the user changes the setting, also between the two
                // enabled modes.
                lastBleShareMode = bleShareMode
                bleSharePermissionRequested = false
            }
            requestBluetoothPermissionsOnce(
                linkWanted = selection == BleTelemetryLink.UART_IDENTIFIER,
                shareWanted = bleShareMode != BleTelemetryShare.MODE_OFF
            )
            bleShare.setMode(bleShareMode)
            if (selection == "none") {
                clearPermissionRequest()
                permissionDeniedDeviceNames.clear()
                bleLink.setEnabled(false)
                if (activeDeviceName != null) {
                    Log.i(LOG_TAG, "Adapter closed (telemetry UART set to None)")
                    teardownActive()
                }
                return
            }
            if (selection == BleTelemetryLink.UART_IDENTIFIER) {
                clearPermissionRequest()
                if (activeDeviceName != null) {
                    Log.i(LOG_TAG, "Adapter closed (telemetry UART set to Bluetooth)")
                    teardownActive()
                }
                bleLink.setEnabled(true, bleKey)
                return
            }
            // A USB selection: close BLE first so native never sees two open ports.
            bleLink.setEnabled(false)

            val target = findSupportedDevice(selection)
            if (target == null) {
                clearPermissionRequest()
                permissionDeniedDeviceNames.clear()
                if (activeDeviceName != null) {
                    Log.i(LOG_TAG, "Adapter detached or no longer matches selection")
                    teardownActive()
                }
                reconciledUsbDetachGeneration = usbDetachGeneration
                return
            }

            if (activeDeviceName == target.deviceName &&
                reconciledUsbDetachGeneration == usbDetachGeneration
            ) {
                return
            }

            if (activeDeviceName != null &&
                reconciledUsbDetachGeneration != usbDetachGeneration
            ) {
                // Android can reuse the same /dev/bus/usb path after a fast hub replug.
                // A detach generation proves the old file descriptor is stale even when
                // the replacement has the same name, so rebuild it without restarting GS.
                teardownActive()
            }

            if (!usbManager.hasPermission(target)) {
                if (allowPermissionRequest &&
                    permissionRequestPendingDeviceName != null &&
                    isPermissionDialogCovered()
                ) {
                    // The dialog paused the GS when it opened, and the GS is in front again
                    // without a result: a later activity start (on the Oculus Go, the system
                    // restarting the GS for the next hub child it is default handler of) sits
                    // above the dialog. Nobody can answer it there, so ask again on top.
                    Log.i(LOG_TAG, "Permission dialog for $permissionRequestPendingDeviceName was covered; requesting again")
                    clearPermissionRequest()
                }
                // The platform does not coalesce repeated UsbManager requests. Keep one dialog
                // in flight and remember denial until the topology or selection changes.
                if (allowPermissionRequest &&
                    permissionRequestPendingDeviceName == null &&
                    target.deviceName !in permissionDeniedDeviceNames &&
                    UsbPermissionRequestCoordinator.canRequestPermission(activity) &&
                    UsbPermissionRequestCoordinator.tryAcquire(PERMISSION_OWNER, target.deviceName)
                ) {
                    permissionRequestPendingDeviceName = target.deviceName
                    permissionRequestObservedPause = false
                    Log.i(LOG_TAG, "Requesting USB permission for UART ${target.deviceName}")
                    requestPermission(target)
                }
                return
            }
            clearPermissionRequest()
            permissionDeniedDeviceNames.remove(target.deviceName)

            // Different device than the one we had open — tear down first.
            teardownActive()

            val driver = UsbSerialProber.getDefaultProber().probeDevice(target)
            if (driver == null || driver.ports.isEmpty()) {
                Log.w(LOG_TAG, "No serial driver for ${target.deviceName}")
                return
            }
            val port = driver.ports[0]

            val connection = usbManager.openDevice(target)
            if (connection == null) {
                Log.w(LOG_TAG, "Failed to open USB device ${target.deviceName}")
                return
            }
            try {
                port.open(connection)
                port.setParameters(
                    115200,
                    8,
                    UsbSerialPort.STOPBITS_1,
                    UsbSerialPort.PARITY_NONE
                )
                // Arduino USBCDC suppresses TX while TinyUSB sees DTR deasserted. A failed
                // control-line request therefore means the port is not usable and must not
                // be published as open; the surrounding failure path closes it and retries.
                port.dtr = true
                port.rts = true
            } catch (t: Throwable) {
                Log.w(LOG_TAG, "Open/setParameters failed for ${target.deviceName}", t)
                try { port.close() } catch (_: Throwable) {}
                connection.close()
                return
            }

            // onRunError can fire after a replug has already opened a new port, so
            // it must scope its teardown to its own SerialInputOutputManager. Without
            // this self-check, a stale error from the prior session would close the
            // freshly reopened port.
            var managerSelf: SerialInputOutputManager? = null
            val ioManager = SerialInputOutputManager(port, object : SerialInputOutputManager.Listener {
                override fun onNewData(data: ByteArray?) {
                    if (data != null && data.isNotEmpty()) {
                        NativeCore.serialTelemetryOnBytes(data, data.size)
                    }
                }
                override fun onRunError(e: Exception?) {
                    val self = managerSelf ?: return
                    activity.lifecycleScope.launch(Dispatchers.Main) {
                        syncMutex.withLock {
                            if (activeIoManager === self) {
                                Log.w(LOG_TAG, "Serial IO error", e)
                                teardownActive()
                            }
                        }
                    }
                }
            })
            managerSelf = ioManager
            ioExecutor.submit(ioManager)

            activeConnection = connection
            activeDeviceName = target.deviceName
            activeSerialPort = port
            activeIoManager = ioManager
            reconciledUsbDetachGeneration = usbDetachGeneration
            NativeCore.serialTelemetryOnOpen()
            Log.i(LOG_TAG, "Opened UART ${target.deviceName} VID=0x${target.vendorId.toString(16)} @ 115200")
        }
    }

    // Forgets the in-flight permission request so a later pass may issue a new one.
    private fun clearPermissionRequest()
    {
        UsbPermissionRequestCoordinator.release(PERMISSION_OWNER)
        permissionRequestPendingDeviceName = null
        permissionRequestObservedPause = false
    }

    // True when the pending dialog can no longer be in front of the user: it paused the GS
    // when it opened, and the GS has been resumed for a full sync period since, which leaves
    // time for the result broadcast of a dialog the user really answered to arrive first.
    // Platforms whose dialogs do not pause the GS never report a covered dialog here.
    private fun isPermissionDialogCovered(): Boolean
    {
        return permissionRequestObservedPause &&
            activity.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED) &&
            SystemClock.uptimeMillis() - lastResumedAtMs >= SYNC_PERIOD_MS
    }

    private fun teardownActive() {
        if (activeDeviceName == null) return
        NativeCore.serialTelemetryOnClose()
        try { activeIoManager?.stop() } catch (_: Throwable) {}
        try { activeSerialPort?.close() } catch (_: Throwable) {}
        try { activeConnection?.close() } catch (_: Throwable) {}
        activeIoManager = null
        activeSerialPort = null
        activeConnection = null
        activeDeviceName = null
    }

    // Stable identifier shown in the menu and persisted as telemetryUart:
    // "<productName> (vid:pid)" or just "(vid:pid)" if no product name is reported.
    private fun deviceIdentifier(d: UsbDevice): String {
        val vidpid = "%04x:%04x".format(d.vendorId, d.productId)
        val name = d.productName?.takeIf { it.isNotBlank() }
        return if (name != null) "$name ($vidpid)" else "($vidpid)"
    }

    // Returns the set of UsbDevices that usb-serial-for-android can actually
    // drive as serial ports. Rejects same-VID non-UART peripherals (e.g. the
    // WCH USB-Ethernet adapter that shares VID 0x1A86 with CH340).
    private fun listSerialDevices(): List<UsbDevice> {
        return UsbSerialProber.getDefaultProber()
            .findAllDrivers(usbManager)
            .map { it.device }
            // Exclude RTL adapters owned by the WiFi raw-broadcast transport.
            .filterNot { RtlUsbDeviceAllowlist.isSupported(it) }
    }

    private fun findSupportedDevice(selection: String): UsbDevice? {
        val candidates = listSerialDevices()
        return when (selection) {
            "auto" -> candidates.firstOrNull()
            else -> candidates.firstOrNull { deviceIdentifier(it) == selection }
        }
    }

    private fun publishUartList() {
        val usbList = listSerialDevices().map { deviceIdentifier(it) }
        val list = (if (bleLink.isSupported()) usbList + BleTelemetryLink.UART_IDENTIFIER else usbList)
            .toTypedArray()
        try {
            NativeCore.publishTelemetryUarts(list)
        } catch (_: Throwable) {
            // Native side may not be ready yet on very early calls.
        }
    }

    private fun requestPermission(device: UsbDevice) {
        val pendingIntent = PendingIntent.getBroadcast(
            activity, 0,
            Intent(actionUsbPermission),
            PendingIntent.FLAG_IMMUTABLE
        )
        usbManager.requestPermission(device, pendingIntent)
    }

    private fun Intent.getUsbDevice(): UsbDevice? {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
        } else {
            @Suppress("DEPRECATION")
            getParcelableExtra(UsbManager.EXTRA_DEVICE)
        }
    }

    //===================================================================================
    //===================================================================================
    // Asks once per setting change for the runtime permissions of the BLE features in use,
    // in one request: a second requestPermissions() while the first dialog is open is
    // dropped by the system. The HXRC link needs scan/connect (location before Android 12,
    // already granted for APFPV on most installs), the share advertise/connect. Each stays
    // idle until its permissions are granted.
    private fun requestBluetoothPermissionsOnce(linkWanted: Boolean, shareWanted: Boolean)
    {
        val missing = LinkedHashSet<String>()
        if (linkWanted && !blePermissionRequested)
        {
            missing.addAll(bleLink.requiredPermissions())
        }
        if (shareWanted && !bleSharePermissionRequested)
        {
            missing.addAll(bleShare.requiredPermissions())
        }
        missing.removeAll { activity.checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED }
        if (missing.isEmpty())
        {
            return
        }
        if (linkWanted)
        {
            blePermissionRequested = true
        }
        if (shareWanted)
        {
            bleSharePermissionRequested = true
        }
        Log.i(LOG_TAG, "Requesting Bluetooth permissions: $missing")
        ActivityCompat.requestPermissions(activity, missing.toTypedArray(), BLE_PERMISSION_REQUEST_CODE)
    }

    // Called from NativeCore (JNI thread) to push outbound telemetry bytes.
    private fun writeBytesFromNative(data: ByteArray) {
        val port = activeSerialPort
        if (port == null) {
            bleLink.write(data)
            return
        }
        try {
            port.write(data, WRITE_TIMEOUT_MS)
        } catch (t: Throwable) {
            Log.w(LOG_TAG, "serial write failed", t)
        }
    }

    private companion object {
        const val LOG_TAG = "SerialTelemetryUsb"
        const val PERMISSION_OWNER = "serial-telemetry"
        const val WRITE_TIMEOUT_MS = 100
        const val SYNC_PERIOD_MS = 3_000L
        const val BLE_PERMISSION_REQUEST_CODE = 0x4252
    }
}
