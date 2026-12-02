package com.esp32camfpv.gscommon

import android.content.Context
import android.content.Intent

//===================================================================================
//===================================================================================
// Builds intents that start the app's own main activity from shared components.
object GsLaunch
{
    // Horizon / Oculus shell category of the immersive main activity; starting it with this
    // category keeps the launch identical to the shell's own VR launch.
    private const val OCULUS_VR_CATEGORY = "com.oculus.intent.category.VR"

    //===================================================================================
    //===================================================================================
    // Returns an intent for the package's launch activity (MAIN with INFO or LAUNCHER), or
    // null if there is none. With a source intent its action and extras are kept, so a
    // forwarded USB attach still carries EXTRA_DEVICE.
    fun mainActivityIntent(context: Context, source: Intent?): Intent?
    {
        val component = context.packageManager
            .getLaunchIntentForPackage(context.packageName)
            ?.component
            ?: return null
        val intent = if (source != null) Intent(source) else Intent(Intent.ACTION_MAIN)
        return intent
            .setComponent(component)
            .addCategory(OCULUS_VR_CATEGORY)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }
}
