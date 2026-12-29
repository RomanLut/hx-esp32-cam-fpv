package com.esp32camfpv.gscommon

import android.Manifest
import android.app.Activity
import android.content.ContentResolver
import android.content.ContentValues
import android.content.pm.PackageManager
import android.content.res.AssetManager
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import android.util.Log
import android.view.Surface
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import java.io.File
import java.lang.ref.WeakReference

//===================================================================================
//===================================================================================
// JNI facade shared by every Android-family ground station app (phone/tablet and Quest).
//
// This object deliberately lives in the neutral `gscommon` package rather than in each
// app's own package. JNI export symbols encode the Java package name, so a per-app
// package would force a per-app copy of the whole native bridge. Keeping one package
// here lets android_gs and oculus_quest_gs share one native_bridge implementation.
// Do not move this class into an app-specific package.
object NativeCore {

    const val LOG_TAG = "esp32-cam-fpv"

    @Volatile private var activityRef: WeakReference<Activity>? = null

    fun setActivity(activity: Activity?) {
        activityRef = if (activity != null) WeakReference(activity) else null
    }

    @Volatile private var pendingRecordingUri: Uri? = null
    // Application resolver of the pending recording: the native recorder can finish the
    // file while the activity is being torn down (activityRef already cleared).
    @Volatile private var pendingRecordingResolver: ContentResolver? = null

    //===================================================================================
    //===================================================================================
    // Forces the native library to load without performing any other work. Platform
    // bootstrap code calls this to control library load ordering (the Quest build must
    // load the OpenXR loader before the core library pulls it in via DT_NEEDED).
    fun ensureLoaded() {
    }

    //===================================================================================
    //===================================================================================
    // Creates a MediaStore video entry for a new recording and returns its raw FD, or -1
    // when storage is not available (permission missing, directory or file not creatable).
    //
    // Pre-Q (API < 29) needs BOTH READ_ and WRITE_EXTERNAL_STORAGE: Android 7's
    // getExternalStorageMountMode() checks READ first and mounts the app's /storage from
    // /mnt/runtime/default (not writable by the app) when READ is missing, even if WRITE is
    // granted. Seen on the Oculus Go with only WRITE granted: mkdirs() silently failed and
    // MediaProvider's openFileDescriptor threw FileNotFoundException.
    //
    // Called from a native recording thread through JNI: it must never throw, because a
    // pending Java exception on a detaching native thread kills the whole GS process.
    @JvmStatic
    fun createRecordingFd(filename: String): Int
    {
        val activity = activityRef?.get() ?: return -1
        try
        {
            return if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q)
            {
                createLegacyRecordingFd(activity, filename)
            }
            else
            {
                createScopedRecordingFd(activity, filename)
            }
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "createRecordingFd($filename) failed", t)
            return -1
        }
    }

    //===================================================================================
    //===================================================================================
    // Pre-Q recording file: requests storage permissions when missing, creates
    // Movies/esp32-cam-fpv and registers the file in MediaStore by absolute path.
    private fun createLegacyRecordingFd(activity: Activity, filename: String): Int
    {
        val storagePermissions = arrayOf(
            Manifest.permission.READ_EXTERNAL_STORAGE,
            Manifest.permission.WRITE_EXTERNAL_STORAGE
        )
        val missing = storagePermissions.filter {
            ContextCompat.checkSelfPermission(activity, it) != PackageManager.PERMISSION_GRANTED
        }
        if (missing.isNotEmpty())
        {
            Log.w(LOG_TAG, "createRecordingFd: requesting storage permissions $missing")
            activity.runOnUiThread {
                ActivityCompat.requestPermissions(activity, missing.toTypedArray(), 0)
            }
            return -1
        }

        val dir = File(
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES),
            "esp32-cam-fpv"
        )
        if (!dir.isDirectory && !dir.mkdirs())
        {
            Log.w(LOG_TAG, "createRecordingFd: cannot create ${dir.absolutePath}")
            return -1
        }
        @Suppress("DEPRECATION")
        val values = ContentValues().apply {
            put(MediaStore.Video.Media.DISPLAY_NAME, filename)
            put(MediaStore.Video.Media.MIME_TYPE, recordingMimeType(filename))
            put(MediaStore.Video.Media.DATA, File(dir, filename).absolutePath)
        }
        return openMediaStoreRecordingFd(activity, values)
    }

    //===================================================================================
    //===================================================================================
    // Q+ recording file: a pending MediaStore entry under Movies/esp32-cam-fpv.
    @Suppress("InlinedApi")
    private fun createScopedRecordingFd(activity: Activity, filename: String): Int
    {
        val values = ContentValues().apply {
            put(MediaStore.Video.Media.DISPLAY_NAME, filename)
            put(MediaStore.Video.Media.MIME_TYPE, recordingMimeType(filename))
            put(MediaStore.Video.Media.RELATIVE_PATH, "Movies/esp32-cam-fpv")
            put(MediaStore.Video.Media.IS_PENDING, 1)
        }
        return openMediaStoreRecordingFd(activity, values)
    }

    //===================================================================================
    //===================================================================================
    // Inserts the MediaStore row and opens it for writing; removes the row again when the
    // file cannot be opened so no empty gallery entry is left behind.
    private fun openMediaStoreRecordingFd(activity: Activity, values: ContentValues): Int
    {
        val resolver = activity.contentResolver
        val uri = resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values) ?: return -1
        val fd = try
        {
            resolver.openFileDescriptor(uri, "rwt")?.detachFd()
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "createRecordingFd: cannot open $uri", t)
            null
        }
        if (fd == null)
        {
            resolver.delete(uri, null, null)
            return -1
        }
        pendingRecordingResolver = activity.applicationContext.contentResolver
        pendingRecordingUri = uri
        return fd
    }

    //===================================================================================
    //===================================================================================
    // MediaStore MIME type of a recording file: AVI (esp32 MJPEG) or MP4 (OpenIPC).
    private fun recordingMimeType(filename: String): String
    {
        return if (filename.endsWith(".mp4", ignoreCase = true)) "video/mp4" else "video/x-msvideo"
    }

    //===================================================================================
    //===================================================================================
    // Called by the native recorder when it has closed the file: shows it to other apps, or with "publish" false (there is
    // no picture in it) deletes it. False when that failed: other apps do not see the file then.
    @JvmStatic
    fun finalizeRecordingFd(publish: Boolean): Boolean
    {
        val uri = pendingRecordingUri ?: return false
        val resolver = pendingRecordingResolver ?: return false
        pendingRecordingUri = null
        pendingRecordingResolver = null
        try
        {
            if (!publish)
            {
                return resolver.delete(uri, null, null) > 0
            }
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q)
            {
                enterLegacyRecordingSize(resolver, uri)
                return true
            }
            @Suppress("InlinedApi")
            val values = ContentValues().apply {
                put(MediaStore.Video.Media.IS_PENDING, 0)
            }
            return resolver.update(uri, values, null, null) > 0
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "finalizeRecordingFd failed", t)
            return false
        }
    }

    //===================================================================================
    //===================================================================================
    // Enters the size of a closed recording into its MediaStore row. Before Android 10 the system does that only when it
    // scans the storage, normally at the next start; until then the file has no size for other apps. A scan of this one
    // file would run in the background and be lost when the app exits right after a recording. The file is visible without
    // the size too, so a failure is only logged.
    private fun enterLegacyRecordingSize(resolver: ContentResolver, uri: Uri)
    {
        try
        {
            val size = resolver.openFileDescriptor(uri, "r")?.use { it.statSize } ?: -1L
            val values = ContentValues().apply {
                put(MediaStore.Video.Media.SIZE, size)
            }
            if (size < 0 || resolver.update(uri, values, null, null) <= 0)
            {
                Log.w(LOG_TAG, "finalizeRecordingFd: no size entered for $uri")
            }
        }
        catch (t: Throwable)
        {
            Log.w(LOG_TAG, "finalizeRecordingFd: no size entered for $uri", t)
        }
    }

    const val EVENT_IGNORE = 0
    const val EVENT_CONNECT_ACCEPTED = 1
    const val EVENT_CONFIG_RECEIVED = 2
    const val EVENT_VIDEO_PACKET = 3
    const val EVENT_TELEMETRY_PAYLOAD = 4
    const val EVENT_OSD_UPDATE = 5
    const val EVENT_INVALID_VIDEO_PACKET = 6
    const val EVENT_INVALID_TELEMETRY_PACKET = 7
    const val EVENT_INVALID_OSD_PACKET = 8
    const val EVENT_UNSUPPORTED_PACKET = 9

    const val TRANSPORT_RAW_BROADCAST = 0
    const val TRANSPORT_APFPV = 1
    const val TRANSPORT_TEST = 2
    const val TRANSPORT_WIFI_SCAN = 3
    const val TRANSPORT_OPENIPC_WFB = 4
    const val TRANSPORT_OPENIPC_APFPV = 5
    const val TRANSPORT_SPECTRUM = 6
    const val TRANSPORT_ANALOG = 7
    const val TRANSPORT_AVATAR = 8

    /**
     * Transport kinds whose radio is the USB Wi-Fi adapter driven by devourer (monitor mode,
     * or the OpenIPC APFPV station).
     */
    fun usesUsbMonitorRadio(kind: Int): Boolean =
        kind == TRANSPORT_RAW_BROADCAST || kind == TRANSPORT_OPENIPC_WFB || kind == TRANSPORT_OPENIPC_APFPV

    /** Transport kinds with a driver of their own for one USB Wi-Fi adapter: Wi-Fi scan, spectrum, analog, Avatar. */
    fun usesUsbMeasurementRadio(kind: Int): Boolean =
        kind == TRANSPORT_WIFI_SCAN || kind == TRANSPORT_SPECTRUM || kind == TRANSPORT_ANALOG ||
            kind == TRANSPORT_AVATAR

    init {
        System.loadLibrary("android_gs_core")
    }

    external fun getBuildInfo(): String
    external fun setAssetManager(assetManager: AssetManager)
    external fun setSettingsPath(path: String)
    external fun setRecordingsPath(path: String)
    //===================================================================================
    //===================================================================================
    // Use a hardware encoder with a known byte-buffer layout. A software HEVC encoder
    // would compete with analog reception on the headset. Keep the AVI recorder if absent.
    fun createHandle(gsDeviceId: Int): Long
    {
        val mime = "video/hevc"
        val nv12 = MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar
        val i420 = MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Planar
        val codecs = runCatching { MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos }.getOrNull()
        for (codec in codecs.orEmpty())
        {
            if (!codec.isEncoder || mime !in codec.supportedTypes) continue
            if (Build.VERSION.SDK_INT >= 29)
            {
                if (!codec.isHardwareAccelerated) continue
            }
            else if (codec.name.startsWith("OMX.google.") || codec.name.startsWith("c2.android."))
            {
                continue
            }
            val colors = runCatching { codec.getCapabilitiesForType(mime).colorFormats }.getOrNull() ?: continue
            if (nv12 in colors || i420 in colors)
            {
                return createNativeHandle(gsDeviceId, codec.name, nv12 !in colors)
            }
        }
        return createNativeHandle(gsDeviceId, "", false)
    }

    private external fun createNativeHandle(gsDeviceId: Int, encoder: String, planar: Boolean): Long
    external fun describeHandle(handle: Long): String
    external fun getActiveTransportKind(handle: Long): Int
    // True while the user looks at recordings: the USB controllers keep the adapters closed, so the processor is free.
    external fun isReceptionPaused(): Boolean
    external fun isPlaybackActive(handle: Long): Boolean
    external fun isPlaybackStopped(handle: Long): Boolean
    external fun onExternalVideoFrameAvailable(generation: Long)
    external fun getAirApfpvModeState(handle: Long): Int
    external fun getPreferredApfpvCameraId(handle: Long): Int
    external fun setPreferredApfpvCameraId(handle: Long, deviceId: Int)
    external fun isApfpvMenuSearchActive(handle: Long): Boolean
    // True while Left and Right have no use (menu closed, no playback, calibration, spectrum or analog).
    external fun canOpenMenu(handle: Long): Boolean
    external fun consumeApfpvReconnectRequest(handle: Long): Boolean
    external fun consumeApfpvWifiScanPermissionPromptRequest(handle: Long): Boolean
    external fun setApfpvWifiScanPermissionError(handle: Long, enabled: Boolean)
    external fun hasSeenApfpvUdpPackets(handle: Long): Boolean
    external fun syncApfpvCameraState(handle: Long, discoveredSsids: Array<String>, activeSsid: String?, gsRssiDbm: Int, connectingSsid: String?)
    external fun startUdpClient(
        handle: Long,
        peerHost: String = "192.168.4.1",
        peerPort: Int = 5600,
        localPort: Int = 5600
    ): Boolean
    external fun stopUdpClient(handle: Long)
    external fun isUdpClientRunning(handle: Long): Boolean
    // Mirrors AndroidRawBroadcastTransport::UsbAdapterStartResult.
    const val RAW_USB_START_FAILED = 0
    const val RAW_USB_START_STARTED = 1
    // The pre-init reset re-enumerated the adapter: the fd is dead and the adapter comes
    // back under a new device name, which must be started with resetBeforeInit = false.
    const val RAW_USB_START_REENUMERATING = 2

    external fun startRawBroadcastUsb(handle: Long, fd: Int, resetBeforeInit: Boolean, stationSlot: Int): Int
    external fun setUsbLockDirectory(path: String)
    external fun setMt7612uFirmwareDirectory(path: String)
    // OpenIPC WFB-ng provisioning (no effect in builds without OpenIPC).
    external fun setOpenIpcKeyPaths(custom: String, bundled: String)
    external fun consumeWfbKeyRequest(): Boolean
    external fun finishWfbKeyRequest(bytes: ByteArray?, error: String)

    //===================================================================================
    //===================================================================================
    // Resolve the current activity on the main thread in case Android recreated it.
    fun pickWfbKey()
    {
        val activity = activityRef?.get() as? GsActivityBase
        if (activity == null || activity.isFinishing || activity.isDestroyed)
        {
            finishWfbKeyRequest(null, "Import cancelled")
            return
        }
        activity.pickWfbKey()
    }

    external fun stopRawBroadcastUsb(handle: Long)
    external fun isRawBroadcastUsbRunning(handle: Long): Boolean
    external fun getRawBroadcastUsbAdapterCount(handle: Long): Int
    // Number of the adapter chosen for the active mode that opens only one, 0 = the most suitable one.
    external fun getChosenAdapter(handle: Long): Int
    // Models of adapter 1 and 2 for the menu of the modes that open only one, empty = not connected.
    external fun setConnectedAdapters(handle: Long, model1: String, model2: String)
    // slot: number of the adapter in the menu, 0 for a third one.
    external fun startWifiScanUsb(handle: Long, fd: Int, slot: Int): Boolean
    external fun stopWifiScanUsb(handle: Long)
    external fun isWifiScanUsbRunning(handle: Long): Boolean
    external fun setVideoUdpOutput(handle: Long, addr: String, port: Int): Boolean
    external fun getLastEventKind(handle: Long): Int
    external fun getScreenAspectRatio(handle: Long): Int
    external fun isVrModeEnabled(handle: Long): Boolean
    external fun setRendererScreenMode(handle: Long, screenMode: Int)
    external fun setRendererVrMode(handle: Long, enabled: Boolean)
    external fun setThermalStatus(handle: Long, thermalStatus: Int)
    external fun setBatteryPercent(handle: Long, batteryPercent: Int)
    external fun syncRendererOverlay(handle: Long, buildInfo: String)
    external fun handleTap(handle: Long, x: Float, y: Float, viewWidth: Float, viewHeight: Float)
    external fun handleTouchDown(handle: Long, x: Float, y: Float, viewWidth: Float, viewHeight: Float): Boolean
    external fun handleKey(handle: Long, keyCode: Int): Boolean
    // Nullable because headset (GS_HEADSET) builds pass null to request offscreen EGL
    // init in the pbuffer backend; the phone build always passes a real Surface.
    external fun setRenderSurface(handle: Long, surface: Surface?)
    external fun clearRenderSurface(handle: Long)
    external fun consumeExitRequested(handle: Long): Boolean
    external fun resetSession(handle: Long)
    external fun destroyHandle(handle: Long)

    @JvmStatic external fun serialTelemetryOnOpen()
    @JvmStatic external fun serialTelemetryOnClose()
    @JvmStatic external fun serialTelemetryOnBytes(data: ByteArray, length: Int)
    @JvmStatic external fun publishTelemetryUarts(uarts: Array<String>)
    // { telemetry UART selection, HXRC BLE key, BLE telemetry share mode
    // (BleTelemetryShare.MODE_*) } as decimal strings after the selection; one snapshot,
    // published by native whenever the menu changes one of them.
    @JvmStatic external fun getTelemetryLinkConfig(): Array<String>?

    // BLE telemetry share (BleTelemetryShare): BLE support for the menu, and the phone
    // client's uplink bytes, which native merges with the telemetry UART stream.
    @JvmStatic external fun bleTelemetryShareOnSupported(supported: Boolean)
    @JvmStatic external fun bleTelemetryShareOnNotifying(notifying: Boolean)
    @JvmStatic external fun bleTelemetryShareOnClientOpen()
    @JvmStatic external fun bleTelemetryShareOnClientClose()
    @JvmStatic external fun bleTelemetryShareOnBytes(data: ByteArray, length: Int)

    @Volatile private var bleTelemetryShareWriter: ((ByteArray) -> Unit)? = null

    fun setBleTelemetryShareWriter(writer: ((ByteArray) -> Unit)?) {
        bleTelemetryShareWriter = writer
    }

    // Called from C++ via JNI on the session thread with air-to-GS telemetry while the
    // share client is subscribed.
    @JvmStatic
    fun bleTelemetryShareWrite(data: ByteArray) {
        try {
            bleTelemetryShareWriter?.invoke(data)
        } catch (t: Throwable) {
            Log.w(LOG_TAG, "bleTelemetryShareWrite failed", t)
        }
    }

    @Volatile private var serialTelemetryWriter: ((ByteArray) -> Unit)? = null

    fun setSerialTelemetryWriter(writer: ((ByteArray) -> Unit)?) {
        serialTelemetryWriter = writer
    }

    // Called from C++ via JNI on the session thread to deliver outbound bytes
    // to the active UsbSerialPort owned by SerialTelemetryUsbController.
    @JvmStatic
    fun serialTelemetryWrite(data: ByteArray) {
        try {
            serialTelemetryWriter?.invoke(data)
        } catch (t: Throwable) {
            Log.w(LOG_TAG, "serialTelemetryWrite failed", t)
        }
    }
}
