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
- Raw Broadcast therefore always uses a USB RTL adapter through devourer
- the adapter must be connected through a powered USB OTG hub: the Go's built-in USB power chip cannot supply enough current, overheats, and the headset then refuses to turn on for a while; when testing, never power an adapter directly from the Go

VrApi rules:
- the Go has no OpenXR runtime; use VrApi only
- request API 1.1.34 (`initParms.MinorVersion = 34` after `vrapi_DefaultInitParms()`) and link the bundled 1.1.34 loader in `app/src/main/cpp/third_party/vrapi/lib/`; the SDK 1.50 loader aborts on the Go
- do not call any VrApi function or use any type added after 1.1.34
- VR mode lives between onResume / surface created and onPause / surface destroyed, whichever comes first; `setSurface()` must block until the VrApi thread has left VR mode on a surface before releasing it
- `screencap` / `screenrecord` capture black frames while VR mode is active; use logcat and the GS MCP server (`adb forward tcp:17654 tcp:17654`) to verify state

architecture notes:
- same renderer/bridge split as the Quest build: the renderer draws into a 1280×720 offscreen FBO in the VrApi thread's EGL share group, the VrApi thread samples it into its swapchain each frame; the glue is `components_gs/android_shared/cpp/headset_compositor_bridge.{h,cpp}` (namespace `gs::headset`), only `vrapi_go_runtime.cpp` uses the VrApi API
- the content view is a bare `SurfaceView` because VrApi needs an Android window surface to present to; nothing is drawn into it by Android
- `MainActivity` lifecycle order matters: `configureNativeCore()` (first `NativeCore` use) → `GoVrApi.start()` (publishes the EGL share context) → native handle render surface
- exiting from the runtime menu kills the process: the bridge keeps process-global state that does not survive Activity recreation (same rule as the Quest build)
- `GS_HEADSET=1` is defined; `GS_HEADSET_CURVED_SCREEN` and `GS_HEADSET_PASSTHROUGH` are not (flat panel only, no cameras)

controller input:
- controller input lives in `syncControllerInputs()` in `vrapi_go_runtime.cpp` (VrApi input API), not in Kotlin key handling
- trigger → Enter, touchpad click by sector (split along diagonals, latched at press) → arrows with auto-repeat, Back → Escape; Home and volume never reach the app
- swipe gestures were tried and dropped as unreliable on the Go touchpad

USB:
- the manifest registers `USB_DEVICE_ATTACHED` with the shared `@xml/usb_device_filter`: on Android 7 the "use by default" choice only grants USB permission automatically if the default app declares a matching attach filter; without it the permission dialog returns on every plug

headset system behavior (wake-up screen):
- the "press Home" screen after wake is `com.oculus.vralertservice`'s WakeupDialog, which force-pauses the foreground app by launching `com.oculus.os.clearactivity`
- it is suppressed when the Oculus setting Auto Wake (`autowake`) is off; the user guide tells users to disable Auto Wake and wake the headset with the power button
- never send `com.oculus.os.clearactivity.FINISH` by hand: ClearActivity is a reference-counted gate (asserts its count stays ≥ 0), a manual FINISH desyncs it from vralertservice and causes a crash loop that only a reboot clears
- Oculus settings are served by binder `SettingsService` (`oculus.internal.ISettingsService`); as root: read `service call SettingsService 6 s16 <name> i32 0`, write `service call SettingsService 5 s16 <name> s16 <value> i32 0`; `dumpsys SettingsService` lists all values

debugging:
- `VrApi: eye display 1280x1440 px over fov 90.0x90.0 deg` — display info published (640 px per tan unit)
- `VrApi: controller N connected, trackpad WxH` — controller seen by the input API
- `vrapi_EnterVrMode [end]` and periodic `FPS=60` lines from VrApi — panel is being presented
