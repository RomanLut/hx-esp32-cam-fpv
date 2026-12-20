package com.esp32camfpv.gscommon

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothGattServer
import android.bluetooth.BluetoothGattServerCallback
import android.bluetooth.BluetoothGattService
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothStatusCodes
import android.bluetooth.le.AdvertiseCallback
import android.bluetooth.le.AdvertiseData
import android.bluetooth.le.AdvertiseSettings
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.os.Build
import android.os.ParcelUuid
import android.os.SystemClock
import android.util.Log
import java.io.ByteArrayOutputStream
import java.util.ArrayDeque
import java.util.UUID

//===================================================================================
//===================================================================================
// BLE peripheral that shares the GS telemetry link with a phone app (for example the
// android-taranis-smartport-telemetry app in its BLE mode) without pairing.
//
// The GS advertises as "HXGS" with the Nordic UART Service, the de-facto standard BLE
// serial service: notifications on the TX characteristic carry the air-to-GS telemetry
// (the flight controller's MAVLink stream). In MODE_ON, MAVLink packets the phone writes
// to the RX characteristic go to the air unit, merged with the RC frames at packet borders
// by MavlinkStreamMerger (native); MODE_READ_ONLY refuses RX writes, so a phone that
// connects (there is no pairing) cannot send commands to the aircraft. No characteristic
// requires encryption, so no bonding.
//
// Android advertises the Bluetooth adapter name; there is no separate advertised name.
// While the share is enabled the adapter is renamed to "HXGS", system-wide. The original
// name is kept in SharedPreferences and restored when the share is disabled, the GS
// activity is destroyed or the GS exits (the headset exit kills the process without
// onDestroy, so it restores first), and on the next sync after a crash. The saved name is
// dropped only once the adapter no longer reports "HXGS": setName() completes
// asynchronously, and a restore issued before a pending rename to "HXGS" completes would
// otherwise be lost.
//
// Native learns about the client (uplink open, notifications on) through
// syncNativeLocked(), always called under `lock` with the state change it reports, so a
// callback on a binder thread can never report a client that the main thread already
// closed.
//
// BluetoothGattServer receives connection events for every LE connection of the device,
// including the GS's own client link to the HXRC transmitter (BleTelemetryLink). A
// connection is therefore not taken as the share client; the client is the first device
// that subscribes to TX or writes to RX. Only one client is served, so its uplink bytes
// form one stream for the merger; advertising stops while it is connected.
//
// Android allows one outstanding notification per connection: outbound bytes are queued
// and sent by sendNextLocked() one notification at a time, each onNotificationSent
// starting the next one.
@SuppressLint("MissingPermission")
class BleTelemetryShare(context: Context)
{
    private val appContext = context.applicationContext
    private val bluetoothManager =
        appContext.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager?
    private val prefs = appContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
    private val lock = Object()

    private var mode = MODE_OFF
    private val enabled: Boolean
        get() = mode != MODE_OFF
    private var status = STATUS_OFF
    private var receiverRegistered = false
    private var lastSetNameMs = 0L
    // setName("HXGS") was issued and the adapter does not report the name yet.
    private var renamePending = false
    // What native was last told; see syncNativeLocked().
    private var nativeUplinkOpen = false
    private var nativeNotifying = false
    private var server: BluetoothGattServer? = null
    private var serviceAdded = false
    private var txCharacteristic: BluetoothGattCharacteristic? = null
    private var advertising = false
    private var advertisingActive = false
    private var client: BluetoothDevice? = null
    private var subscribed = false
    private val mtuByAddress = HashMap<String, Int>()
    private var notifyInFlight = false
    private val txQueue = ArrayDeque<ByteArray>()
    private var txQueuedBytes = 0
    private var txDroppedBytes = 0L
    private var preparedWrite: ByteArrayOutputStream? = null

    //===================================================================================
    //===================================================================================
    // True when the device has BLE; the menu offers the share only then.
    fun isSupported(): Boolean
    {
        return appContext.packageManager.hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE) &&
            bluetoothManager?.adapter != null
    }

    //===================================================================================
    //===================================================================================
    // Runtime permissions advertising, serving and renaming the adapter need. Before
    // Android 12 BLUETOOTH and BLUETOOTH_ADMIN are install-time permissions.
    fun requiredPermissions(): Array<String>
    {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
        {
            arrayOf(
                android.Manifest.permission.BLUETOOTH_ADVERTISE,
                android.Manifest.permission.BLUETOOTH_CONNECT
            )
        }
        else
        {
            emptyArray()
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
    // Sets the share mode (MODE_*); called on every periodic sync and on Bluetooth state
    // and name broadcasts, so each call moves one step towards the wanted state: adapter
    // named "HXGS", GATT server with its service added, advertising (or a client
    // connected). MODE_OFF closes everything and restores the adapter name. Switching
    // between MODE_ON and MODE_READ_ONLY keeps a connected client and only opens or
    // closes its uplink.
    fun setMode(newMode: Int)
    {
        synchronized(lock)
        {
            val wanted = if (newMode == MODE_ON || newMode == MODE_READ_ONLY) newMode else MODE_OFF
            if (wanted != mode)
            {
                Log.i(LOG_TAG, "BLE telemetry share mode $mode -> $wanted")
                mode = wanted
                if (mode != MODE_ON)
                {
                    preparedWrite = null
                }
            }
            if (mode == MODE_OFF)
            {
                stopLocked()
                restoreAdapterNameLocked()
                unregisterReceiverLocked()
                publishLocked(STATUS_OFF)
            }
            else
            {
                registerReceiverLocked()
                startStepLocked()
            }
            syncNativeLocked()
        }
    }

    //===================================================================================
    //===================================================================================
    // Queues air-to-GS telemetry for the subscribed client; drops it while nobody is
    // subscribed or the queue is full, like a serial port without flow control.
    fun write(data: ByteArray)
    {
        synchronized(lock)
        {
            if (!subscribed || client == null)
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
            sendNextLocked()
        }
    }

    //===================================================================================
    //===================================================================================
    // One step of bringing the share up. The caller reports a released client to native
    // with syncNativeLocked().
    private fun startStepLocked()
    {
        val adapter = bluetoothManager?.adapter
        if (adapter == null)
        {
            publishLocked(STATUS_UNSUPPORTED)
            return
        }
        if (!hasPermissions())
        {
            stopLocked()
            publishLocked(STATUS_NO_PERMISSION)
            return
        }
        if (!adapter.isEnabled)
        {
            // The GATT server does not survive Bluetooth being turned off.
            stopLocked()
            publishLocked(STATUS_BLUETOOTH_OFF)
            return
        }
        if (!ensureAdapterNameLocked(adapter))
        {
            return
        }
        if (server == null && !openServerLocked())
        {
            publishLocked(STATUS_FAILED)
            return
        }
        if (!serviceAdded)
        {
            publishLocked(STATUS_STARTING)
            return
        }
        if (client == null && !advertising)
        {
            startAdvertisingLocked(adapter)
        }
        publishCurrentLocked()
    }

    //===================================================================================
    //===================================================================================
    // Renames the adapter to "HXGS", remembering the original name. setName() completes
    // asynchronously: the share advertises only once getName() reports the new name
    // (ACTION_LOCAL_NAME_CHANGED re-runs setMode), because advertising earlier would
    // carry the old name.
    private fun ensureAdapterNameLocked(adapter: BluetoothAdapter): Boolean
    {
        val name = adapter.name
        if (name == DEVICE_NAME)
        {
            renamePending = false
            return true
        }
        if (!prefs.contains(KEY_ORIGINAL_NAME) && name != null)
        {
            prefs.edit().putString(KEY_ORIGINAL_NAME, name).apply()
        }
        val now = SystemClock.elapsedRealtime()
        if (lastSetNameMs == 0L || now - lastSetNameMs >= SET_NAME_RETRY_MS)
        {
            lastSetNameMs = now
            Log.i(LOG_TAG, "Renaming Bluetooth adapter '$name' -> '$DEVICE_NAME'")
            if (!adapter.setName(DEVICE_NAME))
            {
                Log.w(LOG_TAG, "BluetoothAdapter.setName failed")
                publishLocked(STATUS_FAILED)
                return false
            }
            renamePending = true
        }
        publishLocked(STATUS_STARTING)
        return false
    }

    //===================================================================================
    //===================================================================================
    // Restores the adapter name saved by ensureAdapterNameLocked(). Called on every sync
    // while the share is off: the restore is issued while the adapter reports "HXGS" or our
    // rename to it is still pending (Bluetooth applies setName() calls in order, so the
    // restore wins), and the saved name is dropped only on a later call that finds the
    // adapter renamed. Bluetooth off or no permission keeps it for a later sync too.
    private fun restoreAdapterNameLocked()
    {
        lastSetNameMs = 0L
        val original = prefs.getString(KEY_ORIGINAL_NAME, null)
        if (original == null)
        {
            renamePending = false
            return
        }
        val adapter = bluetoothManager?.adapter ?: return
        if (!hasPermissions() || !adapter.isEnabled)
        {
            return
        }
        if (adapter.name == DEVICE_NAME || renamePending)
        {
            Log.i(LOG_TAG, "Restoring Bluetooth adapter name '$original'")
            if (!adapter.setName(original))
            {
                Log.w(LOG_TAG, "Restoring the Bluetooth adapter name failed")
                return
            }
            renamePending = false
            return
        }
        prefs.edit().remove(KEY_ORIGINAL_NAME).apply()
    }

    //===================================================================================
    //===================================================================================
    // Opens the GATT server and adds the UART service; advertising starts after
    // onServiceAdded.
    private fun openServerLocked(): Boolean
    {
        val s = bluetoothManager?.openGattServer(appContext, serverCallback)
        if (s == null)
        {
            Log.w(LOG_TAG, "openGattServer failed")
            return false
        }
        val service = BluetoothGattService(SERVICE_UUID, BluetoothGattService.SERVICE_TYPE_PRIMARY)
        val tx = BluetoothGattCharacteristic(
            TX_UUID,
            BluetoothGattCharacteristic.PROPERTY_NOTIFY,
            0
        )
        tx.addDescriptor(
            BluetoothGattDescriptor(
                CCCD_UUID,
                BluetoothGattDescriptor.PERMISSION_READ or BluetoothGattDescriptor.PERMISSION_WRITE
            )
        )
        val rx = BluetoothGattCharacteristic(
            RX_UUID,
            BluetoothGattCharacteristic.PROPERTY_WRITE or BluetoothGattCharacteristic.PROPERTY_WRITE_NO_RESPONSE,
            BluetoothGattCharacteristic.PERMISSION_WRITE
        )
        service.addCharacteristic(tx)
        service.addCharacteristic(rx)
        server = s
        txCharacteristic = tx
        serviceAdded = false
        if (!s.addService(service))
        {
            Log.w(LOG_TAG, "addService failed")
            closeServerLocked()
            return false
        }
        return true
    }

    //===================================================================================
    //===================================================================================
    // Closes the GATT server; the client, if any, has been released already.
    private fun closeServerLocked()
    {
        val s = server ?: return
        server = null
        txCharacteristic = null
        serviceAdded = false
        try
        {
            s.close()
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "GATT server close failed", t)
        }
    }

    //===================================================================================
    //===================================================================================
    // Starts connectable advertising: the name ("HXGS") in the advertisement, so scanners
    // list it without an active scan, and the 128-bit service UUID in the scan response,
    // because both together exceed the 31-byte legacy advertisement.
    private fun startAdvertisingLocked(adapter: BluetoothAdapter)
    {
        val advertiser = adapter.bluetoothLeAdvertiser
        if (advertiser == null)
        {
            Log.w(LOG_TAG, "BLE advertising not supported " +
                "(multipleAdvertisementSupported=${adapter.isMultipleAdvertisementSupported})")
            publishLocked(STATUS_UNSUPPORTED)
            return
        }
        val settings = AdvertiseSettings.Builder()
            .setAdvertiseMode(AdvertiseSettings.ADVERTISE_MODE_BALANCED)
            .setTxPowerLevel(AdvertiseSettings.ADVERTISE_TX_POWER_MEDIUM)
            .setConnectable(true)
            .setTimeout(0)
            .build()
        val data = AdvertiseData.Builder()
            .setIncludeDeviceName(true)
            .build()
        val scanResponse = AdvertiseData.Builder()
            .addServiceUuid(ParcelUuid(SERVICE_UUID))
            .build()
        try
        {
            advertiser.startAdvertising(settings, data, scanResponse, advertiseCallback)
            advertising = true
            Log.i(LOG_TAG, "Advertising as '${adapter.name}'")
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "startAdvertising failed", t)
            publishLocked(STATUS_FAILED)
        }
    }

    //===================================================================================
    //===================================================================================
    // Stops advertising, if started.
    private fun stopAdvertisingLocked()
    {
        if (!advertising)
        {
            return
        }
        advertising = false
        advertisingActive = false
        try
        {
            bluetoothManager?.adapter?.bluetoothLeAdvertiser?.stopAdvertising(advertiseCallback)
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "stopAdvertising failed", t)
        }
    }

    //===================================================================================
    //===================================================================================
    // Stops advertising, disconnects the client and closes the server. Returns true when a
    // client was released.
    private fun stopLocked(): Boolean
    {
        stopAdvertisingLocked()
        val c = client
        val closed = releaseClientLocked()
        if (c != null)
        {
            try
            {
                server?.cancelConnection(c)
            }
            catch (t: Throwable)
            {
                Log.w(LOG_TAG, "cancelConnection failed", t)
            }
        }
        closeServerLocked()
        mtuByAddress.clear()
        return closed
    }

    //===================================================================================
    //===================================================================================
    // Forgets the client and its queued bytes. Returns true when there was one.
    private fun releaseClientLocked(): Boolean
    {
        val c = client ?: return false
        client = null
        subscribed = false
        notifyInFlight = false
        txQueue.clear()
        txQueuedBytes = 0
        preparedWrite = null
        Log.i(LOG_TAG, "Share client ${c.address} released, dropped $txDroppedBytes bytes")
        txDroppedBytes = 0
        return true
    }

    //===================================================================================
    //===================================================================================
    // Makes the device the client on its first request to the service. Returns false when
    // another client is already being served.
    private fun acceptClientLocked(device: BluetoothDevice): Boolean
    {
        val c = client
        if (c != null)
        {
            return c.address == device.address
        }
        client = device
        stopAdvertisingLocked()
        Log.i(LOG_TAG, "Share client ${device.address} connected, MTU ${mtuOf(device)}")
        return true
    }

    //===================================================================================
    //===================================================================================
    // Negotiated MTU of a device, DEFAULT_MTU until it requested a larger one.
    private fun mtuOf(device: BluetoothDevice): Int
    {
        return mtuByAddress[device.address] ?: DEFAULT_MTU
    }

    //===================================================================================
    //===================================================================================
    // Sends the next queued bytes, coalesced up to MTU-3 but at most 512 bytes, when no
    // notification is in flight. A refused or throwing notification is put back whole
    // (txQueuedBytes counts it until it is sent) and retried on the next write.
    //
    // 512 is the maximum attribute value length: BluetoothGattServer throws
    // IllegalArgumentException for a longer value, and Android 14+ centrals negotiate
    // MTU 517 whatever the app requested, so MTU-3 alone would give 514-byte chunks.
    private fun sendNextLocked()
    {
        val s = server ?: return
        val c = client ?: return
        val tx = txCharacteristic ?: return
        if (notifyInFlight || txQueue.isEmpty())
        {
            return
        }

        val chunk = ByteArray(minOf(mtuOf(c) - ATT_HEADER_SIZE, MAX_ATTRIBUTE_VALUE_SIZE, txQueuedBytes))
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

        val sent = try
        {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU)
            {
                s.notifyCharacteristicChanged(c, tx, false, chunk) == BluetoothStatusCodes.SUCCESS
            }
            else
            {
                @Suppress("DEPRECATION")
                tx.value = chunk
                @Suppress("DEPRECATION")
                s.notifyCharacteristicChanged(c, tx, false)
            }
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "notifyCharacteristicChanged(${chunk.size} bytes) failed", t)
            false
        }
        if (sent)
        {
            txQueuedBytes -= chunk.size
            notifyInFlight = true
        }
        else
        {
            txQueue.addFirst(chunk)
        }
    }

    //===================================================================================
    //===================================================================================
    // Publishes the state that follows from the current client and advertising flags.
    private fun publishCurrentLocked()
    {
        publishLocked(
            when
            {
                client != null -> STATUS_CONNECTED
                advertisingActive -> STATUS_ADVERTISING
                else -> STATUS_STARTING
            }
        )
    }

    //===================================================================================
    //===================================================================================
    // Logs state changes and reports BLE support to native, which offers the menu item
    // only on devices with BLE.
    private fun publishLocked(newStatus: Int)
    {
        if (newStatus != status)
        {
            status = newStatus
            Log.i(LOG_TAG, "Status $newStatus")
        }
        try
        {
            NativeCore.bleTelemetryShareOnSupported(isSupported())
        }
        catch (_: Throwable)
        {
            // Native side may not be ready yet on very early calls.
        }
    }

    //===================================================================================
    //===================================================================================
    // Brings native in line with the client state: the uplink is open while a client is
    // served in MODE_ON (closing it drops the client's partial packet), and outbound
    // telemetry is handed over while the client is subscribed. Called under `lock` after
    // every change, so native sees the transitions in the order they happened.
    private fun syncNativeLocked()
    {
        val uplinkWanted = mode == MODE_ON && client != null
        val notifyingWanted = enabled && client != null && subscribed
        try
        {
            if (notifyingWanted != nativeNotifying)
            {
                nativeNotifying = notifyingWanted
                NativeCore.bleTelemetryShareOnNotifying(notifyingWanted)
            }
            if (uplinkWanted != nativeUplinkOpen)
            {
                nativeUplinkOpen = uplinkWanted
                if (uplinkWanted)
                {
                    NativeCore.bleTelemetryShareOnClientOpen()
                }
                else
                {
                    NativeCore.bleTelemetryShareOnClientClose()
                }
            }
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "Native share state update failed", t)
        }
    }

    //===================================================================================
    //===================================================================================
    // Hands bytes the client wrote to the native merger. Under `lock`, so they cannot
    // arrive after syncNativeLocked() reported the uplink closed.
    private fun deliverLocked(data: ByteArray)
    {
        if (!nativeUplinkOpen)
        {
            return
        }
        try
        {
            NativeCore.bleTelemetryShareOnBytes(data, data.size)
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "Native share bytes delivery failed", t)
        }
    }

    //===================================================================================
    //===================================================================================
    // Bluetooth on/off and adapter-name changes move the share on without waiting for the
    // next periodic sync.
    private fun registerReceiverLocked()
    {
        if (receiverRegistered)
        {
            return
        }
        val filter = IntentFilter().apply {
            addAction(BluetoothAdapter.ACTION_STATE_CHANGED)
            addAction(BluetoothAdapter.ACTION_LOCAL_NAME_CHANGED)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU)
        {
            appContext.registerReceiver(adapterReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        }
        else
        {
            @Suppress("DEPRECATION")
            appContext.registerReceiver(adapterReceiver, filter)
        }
        receiverRegistered = true
    }

    //===================================================================================
    //===================================================================================
    // Unregisters the adapter broadcast receiver.
    private fun unregisterReceiverLocked()
    {
        if (!receiverRegistered)
        {
            return
        }
        receiverRegistered = false
        try
        {
            appContext.unregisterReceiver(adapterReceiver)
        }
        catch (_: Throwable)
        {
        }
    }

    private val adapterReceiver = object : BroadcastReceiver()
    {
        override fun onReceive(context: Context?, intent: Intent?)
        {
            // Under one lock with the mode check, so a broadcast racing setMode(MODE_OFF)
            // cannot bring the share back up.
            synchronized(lock)
            {
                if (mode != MODE_OFF)
                {
                    startStepLocked()
                    syncNativeLocked()
                }
            }
        }
    }

    private val advertiseCallback = object : AdvertiseCallback()
    {
        override fun onStartSuccess(settingsInEffect: AdvertiseSettings?)
        {
            synchronized(lock)
            {
                if (!advertising)
                {
                    return
                }
                advertisingActive = true
                Log.i(LOG_TAG, "Advertising started")
                publishCurrentLocked()
            }
        }

        override fun onStartFailure(errorCode: Int)
        {
            synchronized(lock)
            {
                if (errorCode == ADVERTISE_FAILED_ALREADY_STARTED)
                {
                    advertisingActive = true
                    publishCurrentLocked()
                    return
                }
                Log.w(LOG_TAG, "Advertising failed: $errorCode")
                // The next periodic sync starts it again.
                advertising = false
                advertisingActive = false
                publishLocked(
                    if (errorCode == ADVERTISE_FAILED_FEATURE_UNSUPPORTED) STATUS_UNSUPPORTED else STATUS_FAILED
                )
            }
        }
    }

    private val serverCallback = object : BluetoothGattServerCallback()
    {
        override fun onServiceAdded(status: Int, service: BluetoothGattService?)
        {
            synchronized(lock)
            {
                if (service?.uuid != SERVICE_UUID)
                {
                    return
                }
                serviceAdded = status == BluetoothGatt.GATT_SUCCESS
                Log.i(LOG_TAG, "Service added: status=$status")
                if (!serviceAdded)
                {
                    closeServerLocked()
                    publishLocked(STATUS_FAILED)
                    return
                }
                if (enabled)
                {
                    startStepLocked()
                    syncNativeLocked()
                }
            }
        }

        override fun onConnectionStateChange(device: BluetoothDevice, status: Int, newState: Int)
        {
            if (newState != BluetoothProfile.STATE_DISCONNECTED)
            {
                return
            }
            synchronized(lock)
            {
                mtuByAddress.remove(device.address)
                if (client?.address == device.address)
                {
                    Log.i(LOG_TAG, "Share client ${device.address} disconnected, status=$status")
                    releaseClientLocked()
                    syncNativeLocked()
                }
                if (!enabled || client != null)
                {
                    return@synchronized
                }
                // The controller stops connectable advertising when a central connects,
                // whether or not it became the client (or was the HXRC transmitter link);
                // restart it so the next phone can find the GS.
                stopAdvertisingLocked()
                val adapter = bluetoothManager?.adapter
                if (adapter != null && adapter.isEnabled && serviceAdded)
                {
                    startAdvertisingLocked(adapter)
                }
                publishCurrentLocked()
            }
        }

        override fun onMtuChanged(device: BluetoothDevice, mtu: Int)
        {
            synchronized(lock)
            {
                mtuByAddress[device.address] = mtu
            }
            Log.i(LOG_TAG, "MTU $mtu for ${device.address}")
        }

        override fun onDescriptorReadRequest(
            device: BluetoothDevice,
            requestId: Int,
            offset: Int,
            descriptor: BluetoothGattDescriptor
        )
        {
            val value = synchronized(lock) {
                if (subscribed && client?.address == device.address)
                    BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                else
                    BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE
            }
            server?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, 0, value)
        }

        override fun onDescriptorWriteRequest(
            device: BluetoothDevice,
            requestId: Int,
            descriptor: BluetoothGattDescriptor,
            preparedWrite: Boolean,
            responseNeeded: Boolean,
            offset: Int,
            value: ByteArray?
        )
        {
            var result = BluetoothGatt.GATT_SUCCESS
            synchronized(lock)
            {
                if (descriptor.uuid != CCCD_UUID || descriptor.characteristic?.uuid != TX_UUID)
                {
                    result = BluetoothGatt.GATT_REQUEST_NOT_SUPPORTED
                }
                else if (!enabled)
                {
                    result = BluetoothGatt.GATT_FAILURE
                }
                else
                {
                    val enable = value != null && value.isNotEmpty() && (value[0].toInt() and 0x03) != 0
                    if (!acceptClientLocked(device))
                    {
                        // Only one phone is served; its uplink must stay one stream.
                        result = BluetoothGatt.GATT_FAILURE
                    }
                    else
                    {
                        if (subscribed != enable)
                        {
                            subscribed = enable
                            Log.i(LOG_TAG, "Share client ${device.address} notifications ${if (enable) "on" else "off"}")
                        }
                        if (!enable)
                        {
                            txQueue.clear()
                            txQueuedBytes = 0
                        }
                        publishCurrentLocked()
                        syncNativeLocked()
                    }
                }
            }
            if (responseNeeded)
            {
                server?.sendResponse(device, requestId, result, offset, value)
            }
        }

        override fun onCharacteristicReadRequest(
            device: BluetoothDevice,
            requestId: Int,
            offset: Int,
            characteristic: BluetoothGattCharacteristic
        )
        {
            server?.sendResponse(device, requestId, BluetoothGatt.GATT_READ_NOT_PERMITTED, 0, null)
        }

        override fun onCharacteristicWriteRequest(
            device: BluetoothDevice,
            requestId: Int,
            characteristic: BluetoothGattCharacteristic,
            preparedWrite: Boolean,
            responseNeeded: Boolean,
            offset: Int,
            value: ByteArray?
        )
        {
            var result = BluetoothGatt.GATT_SUCCESS
            synchronized(lock)
            {
                if (characteristic.uuid != RX_UUID || mode != MODE_ON)
                {
                    // MODE_READ_ONLY: the phone's packets never reach the air unit. A write
                    // without response gets no reply; its bytes are dropped all the same.
                    result = BluetoothGatt.GATT_WRITE_NOT_PERMITTED
                }
                else if (!acceptClientLocked(device))
                {
                    result = BluetoothGatt.GATT_FAILURE
                }
                else
                {
                    publishCurrentLocked()
                    syncNativeLocked()
                    if (preparedWrite)
                    {
                        // Long write: parts arrive with their offsets, onExecuteWrite
                        // delivers them.
                        val buffer = this@BleTelemetryShare.preparedWrite ?: ByteArrayOutputStream().also {
                            this@BleTelemetryShare.preparedWrite = it
                        }
                        if (value != null && offset == buffer.size())
                        {
                            buffer.write(value)
                        }
                        else
                        {
                            result = BluetoothGatt.GATT_INVALID_OFFSET
                        }
                    }
                    else if (value != null && value.isNotEmpty())
                    {
                        deliverLocked(value)
                    }
                }
            }
            if (responseNeeded)
            {
                server?.sendResponse(device, requestId, result, offset, value)
            }
        }

        override fun onExecuteWrite(device: BluetoothDevice, requestId: Int, execute: Boolean)
        {
            synchronized(lock)
            {
                if (client?.address == device.address)
                {
                    val bytes = preparedWrite?.toByteArray()
                    preparedWrite = null
                    if (execute && bytes != null && bytes.isNotEmpty())
                    {
                        deliverLocked(bytes)
                    }
                }
            }
            server?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, 0, null)
        }

        override fun onNotificationSent(device: BluetoothDevice, status: Int)
        {
            synchronized(lock)
            {
                if (client?.address != device.address)
                {
                    return
                }
                notifyInFlight = false
                sendNextLocked()
            }
        }
    }

    companion object
    {
        private const val LOG_TAG = "BleTelemetryShare"

        // Advertised Bluetooth name while the share is enabled.
        const val DEVICE_NAME = "HXGS"

        // Share modes, the values of the GS setting "ble_telemetry_share"
        // (BleTelemetryShareMode in gs_shared_state.h).
        const val MODE_OFF = 0
        const val MODE_ON = 1
        const val MODE_READ_ONLY = 2

        // Share states, logged as "Status <n>".
        const val STATUS_OFF = 0
        const val STATUS_BLUETOOTH_OFF = 1
        const val STATUS_NO_PERMISSION = 2
        const val STATUS_UNSUPPORTED = 3
        const val STATUS_STARTING = 4
        const val STATUS_ADVERTISING = 5
        const val STATUS_CONNECTED = 6
        const val STATUS_FAILED = 7

        // Nordic UART Service: RX is written by the phone, TX notifies the phone.
        private val SERVICE_UUID: UUID = UUID.fromString("6e400001-b5a3-f393-e0a9-e50e24dcca9e")
        private val RX_UUID: UUID = UUID.fromString("6e400002-b5a3-f393-e0a9-e50e24dcca9e")
        private val TX_UUID: UUID = UUID.fromString("6e400003-b5a3-f393-e0a9-e50e24dcca9e")
        private val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        private const val PREFS_NAME = "ble_telemetry_share"
        private const val KEY_ORIGINAL_NAME = "original_adapter_name"

        private const val DEFAULT_MTU = 23
        private const val ATT_HEADER_SIZE = 3
        private const val MAX_ATTRIBUTE_VALUE_SIZE = 512
        private const val TX_QUEUE_LIMIT_BYTES = 8 * 1024
        private const val SET_NAME_RETRY_MS = 10_000L
    }
}
