package com.esp32camfpv.gogs

import android.content.Context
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
// The press duration is taken from the release event (eventTime - downTime) and
// reported to onVolumePress once, on release, so a long hold does not also fire the
// shorter actions first.
//
// A release is only reported when this view also received the matching press: when the
// GS is brought to front while a volume button is held (the Vol- 5 s launch shortcut,
// GsLaunchShortcutService), the press went to the previous app and only the release
// arrives here, still carrying the original downTime. Without the check that release
// was taken as a 5.6 s hold and toggled air recording (R).
class GoVolumeKeySurfaceView(
    context: Context,
    private val onVolumePress: (keyCode: Int, heldMs: Long) -> Unit
) : SurfaceView(context)
{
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
                pressedKeyCode = 0
            }
        }
        return true
    }
}
