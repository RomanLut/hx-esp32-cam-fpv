package com.esp32camfpv.gscommon

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.ParcelUuid
import android.os.SystemClock
import android.util.Log
import java.util.ArrayDeque
import java.util.UUID

//===================================================================================
//===================================================================================
// BLE byte pipe to an hx_espnow_rc transmitter in BLEMAVLINK mode, used as a telemetry
// UART: the transmitter notifies MAVLink RC frames, the GS writes air-unit telemetry back.
//
// No bonding is involved: the transmitter's GATT service requires no encryption, so
// connectGatt() works without the system pairing dialog. The service and characteristic
// UUIDs must match hx_espnow_rc lib/hx_rc_transmitter_common/modeBLEMavlink.h.
//
// The link scans for the service UUID while enabled and not connected, connects to the
// first transmitter found, raises the MTU so one RC frame fits one notification, and asks
// for high connection priority (11.25-15 ms interval) so 50 Hz RC frames are not delayed
// by the 30-50 ms default interval.
//
// Key and lock: the transmitter advertises its key and the id of the GS it is locked to.
// The link connects only to a transmitter with the selected key that is not locked to
// another GS, writes the key and this GS's device id to the auth characteristic before it
// subscribes, and the transmitter disconnects it if either does not match. After the first
// link opens, this GS connects only to that transmitter until the app restarts or the key
// changes, and the transmitter accepts only this GS until it is powered off.
//
// Android allows one outstanding GATT operation per connection, so outbound bytes are
// queued and sent by writeNextChunkLocked() one write at a time, each completion
// (onCharacteristicWrite) starting the next one.
@SuppressLint("MissingPermission")
class BleTelemetryLink(
    context: Context,
    private val listener: Listener
)
{
    interface Listener
    {
        fun onBleLinkOpened()
        fun onBleLinkBytes(data: ByteArray)
        fun onBleLinkClosed()
    }

    private val appContext = context.applicationContext
    private val bluetoothManager =
        appContext.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager?
    private val lock = Object()

    private var enabled = false
    private var key = 0
    // Address of the transmitter this GS is locked to; null until the first link opens.
    // ESP32 advertises with its public address, which does not change.
    private var lockedTxAddress: String? = null
    private val gsDeviceId: Int by lazy { AndroidGsDeviceId.fromContext(appContext) }
    private var txCharacteristic: BluetoothGattCharacteristic? = null
    private var scanning = false
    private var scanStartedAtMs = 0L
    private var lastScanStartMs = 0L
    private var gatt: BluetoothGatt? = null
    private var rxCharacteristic: BluetoothGattCharacteristic? = null
    private var open = false
    private var mtu = DEFAULT_MTU
    private var writeInFlight = false
    private val txQueue = ArrayDeque<ByteArray>()
    private var txQueuedBytes = 0
    private var txDroppedBytes = 0L

    //===================================================================================
    //===================================================================================
    // True when the device has BLE; the menu offers the BLE entry only then.
    fun isSupported(): Boolean
    {
        return appContext.packageManager.hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE) &&
            bluetoothManager?.adapter != null
    }

    //===================================================================================
    //===================================================================================
    // Runtime permissions BLE scanning and connecting need on this Android version.
    fun requiredPermissions(): Array<String>
    {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
        {
            arrayOf(
                android.Manifest.permission.BLUETOOTH_SCAN,
                android.Manifest.permission.BLUETOOTH_CONNECT
            )
        }
        else
        {
            // Before Android 12 scan results are delivered only to apps holding location.
            arrayOf(android.Manifest.permission.ACCESS_FINE_LOCATION)
        }
    }

    //===================================================================================
    //===================================================================================
    // True when every permission from requiredPermissions() is granted.
    fun hasPermissions(): Boolean
    {
        return requiredPermissions().all {
            appContext.checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED
        }
    }

    //===================================================================================
    //===================================================================================
    // Enables or disables the link; called on every periodic sync, so enabling also
    // re-checks Bluetooth state and restarts a long-running scan. newKey is the key of the
    // transmitter to connect to; a negative value keeps the current key. Changing the key
    // drops the current link and the lock, so another transmitter can be used.
    fun setEnabled(value: Boolean, newKey: Int = -1)
    {
        synchronized(lock)
        {
            if (newKey >= 0 && newKey != key)
            {
                Log.i(LOG_TAG, "HXRC key changed $key -> $newKey, transmitter lock released")
                key = newKey
                lockedTxAddress = null
                stopScanLocked()
                closeGattLocked()
            }
            if (!value)
            {
                if (enabled)
                {
                    Log.i(LOG_TAG, "BLE link disabled")
                }
                enabled = false
                stopScanLocked()
                closeGattLocked()
                return
            }

            enabled = true
            val adapter = bluetoothManager?.adapter
            if (adapter == null || !adapter.isEnabled || !hasPermissions())
            {
                stopScanLocked()
                closeGattLocked()
                return
            }
            if (gatt != null)
            {
                return
            }
            if (scanning && SystemClock.elapsedRealtime() - scanStartedAtMs > SCAN_RESTART_MS)
            {
                // Android 7+ silently downgrades a scan running longer than 30 minutes to
                // opportunistic mode, which delivers no results on its own.
                stopScanLocked()
            }
            if (!scanning)
            {
                startScanLocked(adapter)
            }
        }
    }

    //===================================================================================
    //===================================================================================
    // Queues bytes for the transmitter; drops them while the link is not open or the
    // queue is full, like a serial port without flow control.
    fun write(data: ByteArray)
    {
        synchronized(lock)
        {
            if (!open)
            {
                return
            }
            if (txQueuedBytes + data.size > TX_QUEUE_LIMIT_BYTES)
            {
                txDroppedBytes += data.size
                return
            }
            txQueue.addLast(data.copyOf())
            txQueuedBytes += data.size
            writeNextChunkLocked()
        }
    }

    //===================================================================================
    //===================================================================================
    // Starts a low-latency scan filtered by the transmitter service UUID.
    private fun startScanLocked(adapter: BluetoothAdapter)
    {
        val now = SystemClock.elapsedRealtime()
        if (lastScanStartMs != 0L && now - lastScanStartMs < MIN_SCAN_START_INTERVAL_MS)
        {
            // Android 7+ blocks an app's scans for 30 s after 5 scan starts within 30 s
            // (reported only as a log line, the scan delivers nothing). A transmitter that
            // drops the connection right after connecting would otherwise trigger that.
            return
        }
        val scanner = adapter.bluetoothLeScanner ?: return
        lastScanStartMs = now
        val filters = listOf(
            ScanFilter.Builder().setServiceUuid(ParcelUuid(SERVICE_UUID)).build()
        )
        val settings = ScanSettings.Builder()
            .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
            .build()
        try
        {
            scanner.startScan(filters, settings, scanCallback)
            scanning = true
            scanStartedAtMs = SystemClock.elapsedRealtime()
            Log.i(LOG_TAG, "Scanning for HXRC transmitter")
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "BLE scan start failed", t)
        }
    }

    //===================================================================================
    //===================================================================================
    // Stops the running scan, if any.
    private fun stopScanLocked()
    {
        if (!scanning)
        {
            return
        }
        scanning = false
        try
        {
            bluetoothManager?.adapter?.bluetoothLeScanner?.stopScan(scanCallback)
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "BLE scan stop failed", t)
        }
    }

    //===================================================================================
    //===================================================================================
    // Disconnects and releases the GATT client, reporting close if the link was open.
    private fun closeGattLocked()
    {
        val g = gatt ?: return
        gatt = null
        rxCharacteristic = null
        txCharacteristic = null
        try
        {
            g.disconnect()
            g.close()
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "GATT close failed", t)
        }
        txQueue.clear()
        txQueuedBytes = 0
        writeInFlight = false
        mtu = DEFAULT_MTU
        if (open)
        {
            open = false
            listener.onBleLinkClosed()
        }
    }

    //===================================================================================
    //===================================================================================
    // Connects to a transmitter found by the scan.
    private fun connectLocked(device: BluetoothDevice)
    {
        stopScanLocked()
        Log.i(LOG_TAG, "Connecting to HXRC transmitter ${device.address}")
        gatt = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M)
        {
            device.connectGatt(appContext, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
        }
        else
        {
            device.connectGatt(appContext, false, gattCallback)
        }
    }

    //===================================================================================
    //===================================================================================
    // Sends the next queued bytes, coalesced up to MTU-3, when no write is in flight.
    private fun writeNextChunkLocked()
    {
        val g = gatt ?: return
        val characteristic = rxCharacteristic ?: return
        if (writeInFlight || txQueue.isEmpty())
        {
            return
        }

        val chunkSize = (mtu - ATT_HEADER_SIZE).coerceAtLeast(DEFAULT_MTU - ATT_HEADER_SIZE)
        val chunk = ByteArray(minOf(chunkSize, txQueuedBytes))
        var filled = 0
        while (filled < chunk.size)
        {
            val head = txQueue.pollFirst() ?: break
            val n = minOf(head.size, chunk.size - filled)
            System.arraycopy(head, 0, chunk, filled, n)
            filled += n
            if (n < head.size)
            {
                txQueue.addFirst(head.copyOfRange(n, head.size))
            }
        }
        txQueuedBytes -= filled

        characteristic.writeType = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE
        @Suppress("DEPRECATION")
        characteristic.value = chunk
        @Suppress("DEPRECATION")
        if (g.writeCharacteristic(characteristic))
        {
            writeInFlight = true
        }
        else
        {
            // The stack is busy with another GATT operation; the chunk is lost like a
            // byte dropped by a full UART buffer.
            txDroppedBytes += chunk.size
        }
    }

    //===================================================================================
    //===================================================================================
    // True when the advertised transmitter uses the selected key and is not locked to
    // another GS, and this GS is not locked to another transmitter.
    private fun acceptsAdvertisementLocked(result: ScanResult): Boolean
    {
        val address = result.device?.address ?: return false
        val locked = lockedTxAddress
        if (locked != null && locked != address)
        {
            return false
        }
        // Manufacturer data without the company id: version, key LE, locked GS id LE.
        val data = result.scanRecord?.getManufacturerSpecificData(MANUFACTURER_ID) ?: return false
        if (data.size < ADV_DATA_SIZE || (data[0].toInt() and 0xff) != PROTOCOL_VERSION)
        {
            return false
        }
        val txKey = (data[1].toInt() and 0xff) or ((data[2].toInt() and 0xff) shl 8)
        val txLockedGsId = (data[3].toInt() and 0xff) or ((data[4].toInt() and 0xff) shl 8)
        return txKey == key && (txLockedGsId == 0 || txLockedGsId == gsDeviceId)
    }

    //===================================================================================
    //===================================================================================
    // Starts service discovery. A refused request gets no onServicesDiscovered callback,
    // and setEnabled() does not rescan while `gatt` is set, so the connection is closed
    // here; the next periodic sync scans again.
    private fun discoverServicesLocked(g: BluetoothGatt)
    {
        if (!g.discoverServices())
        {
            Log.w(LOG_TAG, "discoverServices failed")
            closeGattLocked()
        }
    }

    //===================================================================================
    //===================================================================================
    // Writes the key and this GS's device id; notifications are enabled when it succeeds.
    private fun writeAuthLocked(g: BluetoothGatt, auth: BluetoothGattCharacteristic): Boolean
    {
        val id = gsDeviceId
        auth.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
        @Suppress("DEPRECATION")
        auth.value = byteArrayOf(
            PROTOCOL_VERSION.toByte(),
            (key and 0xff).toByte(), ((key shr 8) and 0xff).toByte(),
            (id and 0xff).toByte(), ((id shr 8) and 0xff).toByte()
        )
        @Suppress("DEPRECATION")
        return g.writeCharacteristic(auth)
    }

    //===================================================================================
    //===================================================================================
    // Subscribes to RC notifications after the transmitter has accepted the GS.
    private fun enableNotificationsLocked(g: BluetoothGatt)
    {
        val tx = txCharacteristic
        val cccd = tx?.getDescriptor(CCCD_UUID)
        if (tx == null || cccd == null)
        {
            closeGattLocked()
            return
        }
        if (!g.setCharacteristicNotification(tx, true))
        {
            // Without the local registration the CCCD write would still succeed and the
            // link would open without ever delivering RC frames.
            Log.w(LOG_TAG, "setCharacteristicNotification failed")
            closeGattLocked()
            return
        }
        @Suppress("DEPRECATION")
        cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
        @Suppress("DEPRECATION")
        if (!g.writeDescriptor(cccd))
        {
            Log.w(LOG_TAG, "CCCD write failed")
            closeGattLocked()
        }
    }

    private val scanCallback = object : ScanCallback()
    {
        override fun onScanResult(callbackType: Int, result: ScanResult?)
        {
            val scanResult = result ?: return
            val device = scanResult.device ?: return
            synchronized(lock)
            {
                if (!enabled || gatt != null || !acceptsAdvertisementLocked(scanResult))
                {
                    return
                }
                connectLocked(device)
            }
        }

        override fun onScanFailed(errorCode: Int)
        {
            Log.w(LOG_TAG, "BLE scan failed: $errorCode")
            synchronized(lock)
            {
                scanning = false
            }
        }
    }

    private val gattCallback = object : BluetoothGattCallback()
    {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int)
        {
            synchronized(lock)
            {
                if (g !== gatt)
                {
                    g.close()
                    return
                }
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS)
                {
                    Log.i(LOG_TAG, "Connected to ${g.device.address}")
                    // HIGH gives 11.25-15 ms. The transmitter asks for 7.5-10 ms after the
                    // notification subscription; that later request wins where Android
                    // accepts it (Oculus Go grants 10 ms: RC frame gap max ~35 ms instead of
                    // 45-59 ms at 15 ms), and this one stays as the fallback otherwise.
                    g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH)
                    if (!g.requestMtu(REQUESTED_MTU))
                    {
                        discoverServicesLocked(g)
                    }
                }
                else
                {
                    Log.i(LOG_TAG, "Disconnected from ${g.device.address} status=$status")
                    closeGattLocked()
                    // Rescan now when the scan-start limit allows it, otherwise on the
                    // next periodic setEnabled(true).
                    val adapter = bluetoothManager?.adapter
                    if (enabled && adapter != null && adapter.isEnabled)
                    {
                        startScanLocked(adapter)
                    }
                }
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, newMtu: Int, status: Int)
        {
            synchronized(lock)
            {
                if (g !== gatt)
                {
                    return
                }
                if (status == BluetoothGatt.GATT_SUCCESS)
                {
                    mtu = newMtu
                }
                Log.i(LOG_TAG, "MTU $newMtu status=$status")
                discoverServicesLocked(g)
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int)
        {
            synchronized(lock)
            {
                if (g !== gatt)
                {
                    return
                }
                val service = g.getService(SERVICE_UUID)
                val tx = service?.getCharacteristic(TX_UUID)
                val rx = service?.getCharacteristic(RX_UUID)
                val auth = service?.getCharacteristic(AUTH_UUID)
                val cccd = tx?.getDescriptor(CCCD_UUID)
                if (status != BluetoothGatt.GATT_SUCCESS || tx == null || rx == null || auth == null || cccd == null)
                {
                    Log.w(LOG_TAG, "HXRC service not found (status=$status)")
                    closeGattLocked()
                    return
                }
                rxCharacteristic = rx
                txCharacteristic = tx
                if (!writeAuthLocked(g, auth))
                {
                    Log.w(LOG_TAG, "Auth write failed")
                    closeGattLocked()
                }
            }
        }

        override fun onDescriptorWrite(g: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int)
        {
            synchronized(lock)
            {
                if (g !== gatt)
                {
                    return
                }
                if (status != BluetoothGatt.GATT_SUCCESS)
                {
                    Log.w(LOG_TAG, "Enabling notifications failed: $status")
                    closeGattLocked()
                    return
                }
                open = true
                if (lockedTxAddress == null)
                {
                    lockedTxAddress = g.device.address
                    Log.i(LOG_TAG, "Locked to HXRC transmitter ${g.device.address}")
                }
                Log.i(LOG_TAG, "HXRC link open, MTU $mtu, key $key, GS id $gsDeviceId")
                listener.onBleLinkOpened()
            }
        }

        @Deprecated("Used on Android < 13")
        override fun onCharacteristicChanged(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic)
        {
            // Android 13+ calls both overloads for every notification; the value overload
            // below handles those versions.
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU)
            {
                return
            }
            @Suppress("DEPRECATION")
            val value = characteristic.value ?: return
            deliverBytes(g, value)
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray
        )
        {
            deliverBytes(g, value)
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, status: Int)
        {
            synchronized(lock)
            {
                if (g !== gatt)
                {
                    return
                }
                if (characteristic.uuid == AUTH_UUID)
                {
                    // A transmitter with another key, or locked to another GS, disconnects
                    // instead of answering.
                    if (status != BluetoothGatt.GATT_SUCCESS)
                    {
                        Log.w(LOG_TAG, "HXRC transmitter rejected the GS: $status")
                        closeGattLocked()
                        return
                    }
                    enableNotificationsLocked(g)
                    return
                }
                writeInFlight = false
                writeNextChunkLocked()
            }
        }
    }

    //===================================================================================
    //===================================================================================
    // Forwards notified bytes from the current connection to the listener.
    private fun deliverBytes(g: BluetoothGatt, value: ByteArray)
    {
        synchronized(lock)
        {
            if (g !== gatt || !open)
            {
                return
            }
        }
        if (value.isNotEmpty())
        {
            listener.onBleLinkBytes(value.copyOf())
        }
    }

    companion object
    {
        // Persisted telemetryUart value and menu label of the BLE link.
        const val UART_IDENTIFIER = "Bluetooth HXRC"

        private const val LOG_TAG = "BleTelemetryLink"

        // Must match HXRC_BLE_*_UUID in hx_espnow_rc modeBLEMavlink.h.
        private val SERVICE_UUID: UUID = UUID.fromString("48585243-0001-4b5a-9a3e-6d1f2a7b0e51")
        private val TX_UUID: UUID = UUID.fromString("48585243-0002-4b5a-9a3e-6d1f2a7b0e51")
        private val RX_UUID: UUID = UUID.fromString("48585243-0003-4b5a-9a3e-6d1f2a7b0e51")
        private val AUTH_UUID: UUID = UUID.fromString("48585243-0004-4b5a-9a3e-6d1f2a7b0e51")

        // Must match HXRC_BLE_PROTOCOL_VERSION and the advertising data in modeBLEMavlink.h.
        private const val PROTOCOL_VERSION = 1
        private const val MANUFACTURER_ID = 0xFFFF
        private const val ADV_DATA_SIZE = 5
        private val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        private const val DEFAULT_MTU = 23
        private const val REQUESTED_MTU = 247
        private const val ATT_HEADER_SIZE = 3
        private const val TX_QUEUE_LIMIT_BYTES = 8 * 1024
        private const val SCAN_RESTART_MS = 10 * 60 * 1000L
        private const val MIN_SCAN_START_INTERVAL_MS = 6_500L
    }
}
