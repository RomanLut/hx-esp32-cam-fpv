package com.esp32camfpv.gscommon

import android.app.Activity
import android.content.Context
import android.os.Bundle
import android.os.UserManager

//===================================================================================
//===================================================================================
// Invisible USB_DEVICE_ATTACHED handler of the Android GS apps (phone, Oculus Go and
// Quest): forwards the attach to the app's main activity once the user is unlocked, and
// only finishes before that. Owning the attach filter makes "Use by default" available, so
// Android grants USB permission automatically on every later attach of that device.
//
// It is a separate activity because of direct boot (headsets). The headsets use file-based encryption, and devices
// that are already plugged in at power-on are enumerated by system_server a few seconds
// before the user's storage is unlocked. While the user is locked, Android resolves the
// attach intent only against direct-boot-aware components, so a non-aware main activity
// is not found: the "Use by default" handler gets no automatic USB permission, and Android
// never re-resolves the attach after unlock, so the GS had to show a permission dialog for
// every adapter after each reboot. This activity is direct-boot aware, so the boot-time
// attach finds it and the system grants the GS uid permission for the device before
// starting it. It must not start the main activity while locked: the GS needs
// credential-encrypted storage (settings, recordings, lock files).
//
// The manifest gives it Theme.NoDisplay and an empty taskAffinity, so it never draws and
// never stacks on top of the GS task; Theme.NoDisplay requires finish() before onResume.
class UsbAttachActivity : Activity()
{
    //===================================================================================
    //===================================================================================
    // Forwards the attach intent to the main activity when unlocked, then finishes.
    override fun onCreate(savedInstanceState: Bundle?)
    {
        super.onCreate(savedInstanceState)
        val userManager = getSystemService(Context.USER_SERVICE) as UserManager
        if (userManager.isUserUnlocked)
        {
            // Keeps the attach action and EXTRA_DEVICE, so the singleTask main activity sees
            // the same intent in onCreate / onNewIntent as when it owned the filter itself.
            GsLaunch.mainActivityIntent(this, intent)?.let { startActivity(it) }
        }
        finish()
    }
}
