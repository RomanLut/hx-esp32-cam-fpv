package com.esp32camfpv.gogs

import android.accessibilityservice.AccessibilityService
import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.KeyEvent
import android.view.accessibility.AccessibilityEvent

//===================================================================================
//===================================================================================
// System-wide shortcut: holding the headset Vol- button for 5 s launches the GS from
// any app, Oculus Home or the system UI.
//
// An accessibility service with key event filtering sees hardware keys in the input
// filter, before any app window (and before VrApi's InputHooks inside other VR apps).
// It only observes: onKeyEvent always returns false, so volume keeps working
// everywhere and the GS's own volume mapping (GoVolumeKeySurfaceView) still gets
// every press. The launch fires while the button is still held, after 5 s.
//
// It runs in its own process (":shortcut" in the manifest): exiting the GS kills the
// GS process on purpose (process-global VrApi bridge state), and the shortcut must
// keep running after that.
//
// It is not launched when the GS is already in front: MainActivity is singleTask, and
// re-starting it while resumed would pause/resume it (onNewIntent), which makes VrApi
// leave and re-enter VR mode.
//
// The service has to be enabled over adb (the Go has no reachable accessibility
// settings UI), and again after EVERY install: on Android 7 an "adb install -r" update
// removes it from enabled_accessibility_services and sets accessibility_enabled to 0
// (verified on the Go). oculus_go_gs/enable_shortcut.bat does it; install.bat and
// deploy.bat call it.
class GsLaunchShortcutService : AccessibilityService()
{
    companion object
    {
        private const val TAG = "GoGsShortcut"
        private const val HOLD_MS = 5000L
    }

    private val handler = Handler(Looper.getMainLooper())
    private val launchRunnable = Runnable { launchGs() }
    private var holdPending = false

    //===================================================================================
    //===================================================================================
    // Starts or cancels the 5 s Vol- hold timer; never consumes the key.
    override fun onKeyEvent(event: KeyEvent): Boolean
    {
        if (event.keyCode != KeyEvent.KEYCODE_VOLUME_DOWN)
        {
            return false
        }
        if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0)
        {
            handler.removeCallbacks(launchRunnable)
            handler.postDelayed(launchRunnable, HOLD_MS)
            holdPending = true
        }
        else if (event.action == KeyEvent.ACTION_UP && holdPending)
        {
            handler.removeCallbacks(launchRunnable)
            holdPending = false
        }
        return false
    }

    //===================================================================================
    //===================================================================================
    // Brings up the GS unless it is already the foreground app.
    private fun launchGs()
    {
        holdPending = false
        if (isGsInForeground())
        {
            Log.i(TAG, "Vol- held 5 s: GS already in front")
            return
        }
        Log.i(TAG, "Vol- held 5 s: launching GS")
        val intent = Intent(this, MainActivity::class.java)
            .setAction(Intent.ACTION_MAIN)
            .addCategory(Intent.CATEGORY_LAUNCHER)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        startActivity(intent)
    }

    //===================================================================================
    //===================================================================================
    // True when the GS process (the package's main process) hosts the foreground activity.
    private fun isGsInForeground(): Boolean
    {
        val am = getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
        return am.runningAppProcesses?.any {
            it.processName == packageName &&
                it.importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
        } ?: false
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?)
    {
    }

    override fun onInterrupt()
    {
    }

    //===================================================================================
    //===================================================================================
    // Drops a pending launch when the system unbinds the service.
    override fun onDestroy()
    {
        handler.removeCallbacks(launchRunnable)
        super.onDestroy()
    }
}
