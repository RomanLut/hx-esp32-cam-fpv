deployment rule (Oculus Go):
- always use this exact sequence when deploying to a connected Go:
  1. force-stop the app
  2. rebuild
  3. install with `adb install -r ...`
  4. launch
  5. verify the app is actually running:
     - check `pidof com.esp32camfpv.gogs`
     - check `dumpsys activity activities` shows `com.esp32camfpv.gogs/.MainActivity` as resumed
     - do not report "started" unless both checks pass
- deployment steps 1–5 must be executed sequentially, never in parallel
- `am start` is refused ("Activity not started because the current activity is being kept for the user") while the system wake-up screen (`com.oculus.os.clearactivity`) is in front; the headset must be awake with nothing covering Home

package / activity:
- package: `com.esp32camfpv.gogs`
- activity: `com.esp32camfpv.gogs/.MainActivity`

windows adb path:
- `D:\Android\android-sdk\platform-tools\adb.exe` (fallback `%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe`)

deployment scripts:
- `oculus_go_gs\install.bat` installs `app-debug.apk` without clearing app data (GS recordings are user data)
- `oculus_go_gs\deploy.bat` runs the full force-stop, rebuild, install, launch, verify sequence through the shared `scripts\android_app_deploy.bat`; change the sequence there, not in the wrapper

device facts (Oculus Go, codename pacific):
- Android 7.1.1 (API 25), arm64 + armeabi-v7a, 60 Hz, 2560×1440 panel split between the eyes
- the shipped headsets need Meta's official unlock build plus OpenPacific (offline Home) to be usable today; see `doc/ground_station_oculus_go.md`
- built-in Wi-Fi is a Qualcomm QCA6174 (qcacld-2.0, PCIe); it cannot be used for Raw Broadcast:
  monitor mode only via `insmod wlan.ko con_mode=4`, nl80211 channel set returns EOPNOTSUPP, and the
  driver's `setMonChan` private ioctl panics the kernel — never call it; the CAF packet-injection patch
  exists only for SDIO/USB (HL) builds of the driver
- Raw Broadcast therefore always uses a USB Wi-Fi adapter (Realtek or MediaTek MT7612U) through devourer
- the adapter must be connected through a powered USB OTG hub: the Go's built-in USB power chip cannot supply enough current, overheats, and the headset then refuses to turn on for a while; when testing, never power an adapter directly from the Go

VrApi rules:
- the Go has no OpenXR runtime; use VrApi only
- request API 1.1.34 (`initParms.MinorVersion = 34` after `vrapi_DefaultInitParms()`) and link the bundled 1.1.34 loader in `app/src/main/cpp/third_party/vrapi/lib/`; the SDK 1.50 loader aborts on the Go
- do not call any VrApi function or use any type added after 1.1.34
- VR mode lives between onResume / surface created and onPause / surface destroyed, whichever comes first; `setSurface()` must block until the VrApi thread has left VR mode on a surface before releasing it
- `screencap` / `screenrecord` capture black frames while VR mode is active; use logcat and the GS MCP server (`adb forward tcp:17654 tcp:17654`) to verify state

architecture notes:
- same renderer/bridge split as the Quest build: the renderer draws into a 1280×720 offscreen FBO in the VrApi thread's EGL share group, the VrApi thread samples it into its swapchain each frame; the glue is `components_gs/android_shared/cpp/headset_compositor_bridge.{h,cpp}` (namespace `gs::headset`), only `vrapi_go_runtime.cpp` uses the VrApi API
- direct video: live video skips the renderer's picture; the OpenIPC decoder renders into a `vrapi_CreateAndroidSurfaceSwapChain` surface shown on its own layer below the renderer's texture, which then holds only the OSD on a transparent background. The registry in `components_gs/android_shared/cpp/android_external_video.{h,cpp}` picks the path (normal path for lens correction, stabilization, calibration, MP4 playback); every switch restarts the decoder at the next keyframe. ESP32 JPEG frames have no such decoder: `GsVideoRenderer::drawDirectFrameLocked()` draws each uploaded frame into the same surface through an EGL window surface with swap interval 0. The surface accepts one producer at a time, so the renderer returns it before a decoder attaches. The compositor ignores the buffer's crop and SurfaceTexture transform, so `buildScreenTextureMap()` cuts the codec's padding rows. The surface is offered only in VR mode: outside it nothing consumes the pictures and the decoder would block
- `adb shell setprop debug.gs.no_direct_video 1` shows all video through the renderer (A/B latency measurements); 0 restores direct video. The `LATENCY` log line needs the normal path: frames on the direct layer have no known display time
- the content view is a bare `SurfaceView` because VrApi needs an Android window surface to present to; nothing is drawn into it by Android
- `MainActivity` lifecycle order matters: `configureNativeCore()` (first `NativeCore` use) → `GoVrApi.start()` (publishes the EGL share context) → native handle render surface
- exiting from the runtime menu kills the process: the bridge keeps process-global state that does not survive Activity recreation (same rule as the Quest build)
- `GS_HEADSET=1` and `GS_HEADSET_CURVED_SCREEN=1` are defined; `GS_HEADSET_PASSTHROUGH` is not (no cameras)
- flat screen = projection layer with a homography `TexCoordsFromTanAngles`; curved screen = `VRAPI_LAYER_TYPE_CYLINDER2` layer centred on the head; the cylinder matrix layout (mat3 = ray rotation, M[0..2][3] = eye position in cylinder space, M[3][3] = radius, s over 180° of arc, t over one radius of height, then `TextureMatrix`) was read from the Go runtime's own hemicylinder shader in `libvrapiimpl.so`, not from the SDK header comment (which claims a 60° vertical FOV that the shader does not use)
- the composited VR image cannot be captured from adb: `screencap` is black and the `com.oculus.systemactivities.SCREENSHOT` broadcast is rejected without a trusted sender's PendingIntent; layer geometry changes need visual confirmation in the headset

controller input:
- controller input lives in `syncControllerInputs()` in `vrapi_go_runtime.cpp` (VrApi input API), not in Kotlin key handling
- trigger → Enter, touchpad click by sector (split along diagonals, latched at press) → arrows with auto-repeat, Back → Escape; Home never reaches the app
- headset volume buttons (not the controller): VrApi installs `com.oculus.vrapi.InputHooks` (VrDriver.apk) as the activity's Window.Callback; it swallows real volume presses and on release only re-injects a synthetic down+up pair with zero timestamps, so hold time is lost at `Activity.dispatchKeyEvent`
- the GS therefore takes the real volume events in the pre-IME stage of the focused content view (`GoVolumeKeySurfaceView.dispatchKeyEventPreIme`, which runs before the window callback) and maps them by hold time: Vol+/Vol− → Down/Up (< 0.3 s), Right/Left (0.3–5 s; with the menu closed Enter, which opens it, except in Spectrum mode, where they choose the signal and Vol− short opens the menu), `R`/`G` after 5 s, while the button is still down (the shorter ones on release); the view must stay focused; `MainActivity.dispatchKeyEvent` drops any volume key that still reaches it (VrApi's synthetic click) so a press is never handled twice
- volume presses do not change the media volume or show an overlay while the GS runs; `adb shell input keyevent` is not representative of hardware presses (InputHooks passes injected keys straight through)
- `GoVolumeKeySurfaceView` reports a release only if it also saw the matching press (same downTime): when the GS comes to front while Vol− is held (launch shortcut below), only the release arrives, and it was taken as a 5.6 s hold → `G` (GS recording toggled); it also drops a press when the window loses the focus, because the release then goes elsewhere
- launch shortcut: `GsLaunchShortcutService` (accessibility service with key filtering, own process `:shortcut`) launches the GS when Vol− is held 5 s in any app; it only observes keys (returns false) and skips the launch when the GS is already in front (re-starting the resumed singleTask activity would pause/resume it and VrApi would leave/enter VR mode)
- the service must be enabled over adb (`enable_shortcut.bat`) after EVERY install: an `adb install -r` update removes it from `enabled_accessibility_services` and sets `accessibility_enabled` to 0 (verified); `install.bat` and `deploy.bat` call it
- the power key never reaches apps (Android policy; sleep/wake is owned by `vrpowermanager`)
- swipe gestures were tried and dropped as unreliable on the Go touchpad

USB:
- the manifest registers `USB_DEVICE_ATTACHED` with the shared `@xml/usb_device_filter`: on Android 7 the "use by default" choice only grants USB permission automatically if the default app declares a matching attach filter; without it the permission dialog returns on every plug
- the filter lists the RTL adapters and the USB-UART adapters (RC/telemetry, mirrors the usb-serial-for-android prober); a UART missing from it needed a dialog after every replug
- the filter is on the shared `com.esp32camfpv.gscommon.UsbAttachActivity` (direct-boot aware, no UI, forwards to `MainActivity`), not on `MainActivity`: the Go uses file-based encryption, adapters plugged in at power-on attach ~3 s before the user is unlocked, and Android 7 then resolves only direct-boot-aware components; with the filter on `MainActivity` that boot-time attach granted nothing and every adapter needed a dialog after each reboot. `UsbAttachActivity` must not start `MainActivity` while the user is locked
- on a hub, the system restarts the GS for each child it is default handler of; that restart raises the GS above any permission dialog opened a moment earlier for another child, so `SerialTelemetryUsbController` requests permission only from its periodic pass (never from attach events) and re-requests a dialog that the lifecycle shows was covered
- boot start (always on, no option): the shared `BootStartReceiver` starts `MainActivity` on `BOOT_COMPLETED` when an attached RTL adapter already has USB permission (granted at boot only to its "Use by default" handler); verified with the headset worn and on the desk, the GS comes up ~6–8 s after Oculus Home
- a force-stopped package gets no `BOOT_COMPLETED`; the stopped flag is persisted ~10 s after it changes, so after the deploy sequence (which force-stops) launch the GS and wait >10 s before a reboot test, or the reboot comes up with `stopped=true` and no boot start

headset system behavior (wake-up screen):
- the "press Home" screen after wake is `com.oculus.vralertservice`'s WakeupDialog, which force-pauses the foreground app by launching `com.oculus.os.clearactivity`
- it is suppressed when the Oculus setting Auto Wake (`autowake`) is off; the user guide tells users to disable Auto Wake and wake the headset with the power button
- never send `com.oculus.os.clearactivity.FINISH` by hand: ClearActivity is a reference-counted gate (asserts its count stays ≥ 0), a manual FINISH desyncs it from vralertservice and causes a crash loop that only a reboot clears
- Oculus settings are served by binder `SettingsService` (`oculus.internal.ISettingsService`); as root: read `service call SettingsService 6 s16 <name> i32 0`, write `service call SettingsService 5 s16 <name> s16 <value> i32 0`; `dumpsys SettingsService` lists all values

headset system behavior (sleep when still):
- the Go sleeps after ~15 min without motion even on a desk: `libtracker-pacific`'s IdleMonitor logs "stopped moving" and notifies `com.oculus.vrpowermanager` ("device idling"), which goes HEADSET_MOUNTED → WAITING_FOR_SLEEP_MSG and calls goToSleep 5 s later ("Going to sleep by application request (uid 1000)"); Auto Sleep (`autosleep_time`, default 15 s) only times the unmounted state and a headset on a desk usually reads as mounted
- the only switch is `persist.sys.disableIdleMonitor` (1 = disabled, 0 = stock), read once when `com.oculus.os.trackingservice` (persistent, uid 1000) starts; it logs `idle-monitor disabled` / `idle-monitor enabled`; apply it with a reboot, or kill the tracker as root (a running GS survives the tracker restart)
- it is a provisioning setting set over adb as root (documented in `doc/ground_station_oculus_go.md`), not a GS menu option: the app has no root, and SELinux denies `untrusted_app` the `vrpowermanager` service lookup
- for tests, `service call vrpowermanager 3` (`notifyDeviceIdle`, as shell) simulates the 15-minute idle instantly; code 4 is `notifyDeviceNotIdle`, 5 is `getMountWakeLock(IBinder)`

debugging:
- `VrApi: eye display 1280x1440 px over fov 90.0x90.0 deg` — display info published (640 px per tan unit)
- `VrApi: controller N connected, trackpad WxH` — controller seen by the input API
- `vrapi_EnterVrMode [end]` and periodic `FPS=60` lines from VrApi — panel is being presented
