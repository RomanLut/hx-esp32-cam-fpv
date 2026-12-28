package com.esp32camfpv.gscommon

import android.os.SystemClock
import kotlinx.coroutines.delay

//===================================================================================
//===================================================================================
// Waits between two checks of a USB controller, but ends as soon as the reception is paused or goes on: the picture shall
// come back quickly when the user leaves the playback menu.
internal suspend fun delayWhileReceptionPauseIs(paused: Boolean, durationMs: Long)
{
    val end = SystemClock.elapsedRealtime() + durationMs
    while (SystemClock.elapsedRealtime() < end && NativeCore.isReceptionPaused() == paused)
    {
        delay(100L)
    }
}
