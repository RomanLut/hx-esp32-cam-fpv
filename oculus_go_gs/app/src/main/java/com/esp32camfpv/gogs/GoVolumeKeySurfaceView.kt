package com.esp32camfpv.gogs

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.SurfaceView

//===================================================================================
//===================================================================================
// Content SurfaceView of the Go GS that also takes the headset volume buttons.
//
// VrApi installs its own Window.Callback (com.oculus.vrapi.InputHooks, in VrDriver.apk)
// in front of the activity. It swallows real volume presses and, on release, only
// re-injects a synthetic down+up pair with zero timestamps, so the activity can never
// see how long a button was held. The pre-IME stage of ViewRootImpl delivers keys to
// the focused view before the window callback is called, so this view is made focusable
// and consumes the real volume events there; VrApi's hook never sees them.
//
// Each press is reported to onVolumePress once. After LONG_HOLD_MS this happens while the
// button is still down, so that the user sees that it was long enough and can let go; the
// release then does nothing. A shorter press is reported on release, with its duration
// from the release event (eventTime - downTime), so a hold does not also fire the shorter
// actions first.
//
// A release is only reported when this view also received the matching press: when the
// GS is brought to front while a volume button is held (the Vol- 5 s launch shortcut,
// GsLaunchShortcutService), the press went to the previous app and only the release
// arrives here, still carrying the original downTime. Without the check that release
// was taken as a 5.6 s hold and toggled a recording.
class GoVolumeKeySurfaceView(
    context: Context,
    private val onVolumePress: (keyCode: Int, heldMs: Long) -> Unit
) : SurfaceView(context)
{
    companion object
    {
        // Same time as the launch shortcut (GsLaunchShortcutService).
        const val LONG_HOLD_MS = 5000L
    }

    private val handler = Handler(Looper.getMainLooper())
    private val longHold = Runnable { onLongHold() }
    private var pressedKeyCode = 0
    private var pressedDownTime = 0L

    init
    {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    //===================================================================================
    //===================================================================================
    // Consumes KEYCODE_VOLUME_UP / DOWN (press, auto-repeat and release) before VrApi's
    // window callback and reports each press whose down and up both arrived here.
    override fun dispatchKeyEventPreIme(event: KeyEvent): Boolean
    {
        val keyCode = event.keyCode
        if (keyCode != KeyEvent.KEYCODE_VOLUME_UP && keyCode != KeyEvent.KEYCODE_VOLUME_DOWN)
        {
            return super.dispatchKeyEventPreIme(event)
        }
        if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0)
        {
            pressedKeyCode = keyCode
            pressedDownTime = event.downTime
            // downTime is on the clock of the handler (uptimeMillis).
            handler.removeCallbacks(longHold)
            handler.postAtTime(longHold, event.downTime + LONG_HOLD_MS)
        }
        else if (event.action == KeyEvent.ACTION_UP)
        {
            val ownPress = keyCode == pressedKeyCode && event.downTime == pressedDownTime
            if (ownPress && !event.isCanceled)
            {
                onVolumePress(keyCode, event.eventTime - event.downTime)
            }
            if (keyCode == pressedKeyCode)
            {
                forgetPress()
            }
        }
        return true
    }

    //===================================================================================
    //===================================================================================
    // The button is still down after LONG_HOLD_MS. Its release is no press of its own any more.
    private fun onLongHold()
    {
        val keyCode = pressedKeyCode
        if (keyCode != 0)
        {
            forgetPress()
            onVolumePress(keyCode, LONG_HOLD_MS)
        }
    }

    //===================================================================================
    //===================================================================================
    // Ends the present press without an action.
    private fun forgetPress()
    {
        handler.removeCallbacks(longHold)
        pressedKeyCode = 0
    }

    //===================================================================================
    //===================================================================================
    // Without the focus the release goes elsewhere, and the button would seem to stay down.
    override fun onWindowFocusChanged(hasWindowFocus: Boolean)
    {
        super.onWindowFocusChanged(hasWindowFocus)
        if (!hasWindowFocus)
        {
            forgetPress()
        }
    }

    //===================================================================================
    //===================================================================================
    // The activity goes away: no action after that.
    override fun onDetachedFromWindow()
    {
        forgetPress()
        super.onDetachedFromWindow()
    }
}
