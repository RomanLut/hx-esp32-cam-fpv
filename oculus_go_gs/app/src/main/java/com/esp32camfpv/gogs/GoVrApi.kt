package com.esp32camfpv.gogs

import android.app.Activity
import android.view.Surface
import com.esp32camfpv.gscommon.NativeCore

//===================================================================================
//===================================================================================
// Oculus Go VrApi entry points (implemented in vrapi_go_runtime.cpp).
//
// These live outside the shared NativeCore because their JNI implementations exist only
// in the Go build. libandroid_gs_core.so carries a DT_NEEDED on the bundled libvrapi.so,
// which the loader resolves from the app's native library directory.
object GoVrApi
{
    init
    {
        NativeCore.ensureLoaded()
    }

    // Starts the VrApi thread; it publishes the shared EGL context the renderer needs.
    external fun start(activity: Activity): Boolean

    // Leaves VR mode, releases VrApi/EGL resources and joins the VrApi thread.
    external fun stop()

    // onResume(true) / onPause(false): VR mode is entered only while resumed.
    external fun setResumed(resumed: Boolean)

    // Surface for VrApi to present to, or null from surfaceDestroyed (blocks until VrApi
    // stopped using the old surface).
    external fun setSurface(surface: Surface?)

    // True while the GS is shown in VR mode.
    external fun isInVrMode(): Boolean
}
