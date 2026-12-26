# Oculus Go GS

Ground Station port of esp32-cam-fpv for the Oculus Go.
Renders the FPV stream and full GS UI onto a head-locked VrApi panel.

User guide (unlocking, install, headset setup): [doc/ground_station_oculus_go.md](../doc/ground_station_oculus_go.md).

## Scope

- Standalone Android (Oculus Go) app project
- Kotlin app shell without Compose; the content view is a bare `SurfaceView` that VrApi
  presents to, nothing is drawn into it by Android
- NDK/CMake native library shared with `android_gs/` and `oculus_quest_gs/`
- Reusable GS core (`components_gs/`) linked in
- Minimum Android version: 7.0 (API 24); the Go runs Android 7.1.1 (API 25)
- Compile/target SDK: 34
- ABI: arm64-v8a (the Go's system VrApi services are 64-bit)

## Architecture

Two GL contexts in the same EGL share group, each on its own thread:

1. **VrApi thread** ([vrapi_go_runtime.cpp](app/src/main/cpp/vrapi_go_runtime.cpp))
   - Owns the master ES3 EGL context (on a 16×16 pbuffer) and publishes it to the
     bridge on init.
   - Initializes VrApi requesting API **1.1.34** and enters VR mode on the activity's
     Android `Surface` while the activity is resumed and the surface exists
     (VrApi.h lifecycle rules).
   - Each display frame sleeps until the late-latch moment (`AdaptiveLatchLead`: one
     refresh + VrApi's scanout latency + the recent copy time before the predicted
     display time; logged as `LATCH` every 2 s), then samples the renderer's offscreen
     1280×720 color texture into a VrApi swapchain and submits it as a head-locked
     layer, chosen by VR Settings:
     - **Flat**: a projection layer showing a `kHeadsetScreenWidthM` ×
       `kHeadsetScreenHeightM` virtual screen at the configured distance and tilt
       through the layer's `TexCoordsFromTanAngles` homography.
     - **Curved**: a `VRAPI_LAYER_TYPE_CYLINDER2` layer centred on the head (radius =
       distance, arc = curvature, 16:9 image), the same geometry as the Quest's
       `XrCompositionLayerCylinderKHR`. The matrix layout follows the Go runtime's
       hemicylinder shader; see `cylinderTexCoordsFromTanAngles()`.
   - Reads the Go controller through the VrApi input API and pushes ImGui keys into
     the bridge's key queue.
   - Publishes the per-eye display density (`s_headsetDisplayInfo`) for the
     VR Settings "Resolution" estimate, and the supported refresh rates (60/72 Hz, from
     `VRAPI_SYS_PROP_SUPPORTED_DISPLAY_REFRESH_RATES`) for the Screen menu "Refresh rate" item,
     which it applies with `vrapi_SetDisplayRefreshRate`.

2. **Renderer thread** (shared `GsVideoRenderer` from `components_gs/shared/`)
   - Same as the Quest build: a tiny pbuffer EGL surface in the VrApi thread's share
     group ([android_surface_backend_offscreen.cpp](../components_gs/android_shared/cpp/android_surface_backend_offscreen.cpp)),
     rendering FPV video + ImGui overlays into a 1280×720 offscreen FBO whose color
     texture is shared with the VrApi thread.

3. **Bridge** ([headset_compositor_bridge.cpp](../components_gs/android_shared/cpp/headset_compositor_bridge.cpp))
   - The headset-generic glue also used by the Quest build (namespace `gs::headset`):
     shared `EGLContext`, renderer's color texture, cross-context GL fence,
     controller-key queue. It contains no VrApi or OpenXR calls.
   - `GS_HEADSET` (defined by this app's CMakeLists) enables the headset paths in shared
     code. `GS_HEADSET_CURVED_SCREEN` is defined (screen shape and curvature items);
     `GS_HEADSET_PASSTHROUGH` is not: the Go has no cameras, so that item is hidden.

## Why VrApi 1.1.34

The Go has no OpenXR runtime. Its last system driver (VrDriver 18.0, runtime 1.1.35)
rejects VrApi requests newer than that, and the VrApi loader bundled in an APK aborts
unless the requested version equals its own. So the app bundles the Go's own
`/system/lib64/libvrapi.so` (1.1.34) with the Mobile SDK 1.50 headers and requests
minor version 34. Details: [third_party/vrapi/README.md](app/src/main/cpp/third_party/vrapi/README.md).

## Controller mapping

| Oculus Go controller | Key | Notes |
|---|---|---|
| Trigger | `Enter` | open menu / select |
| Touchpad click, 4 sectors | arrow keys | pad split along its diagonals; key latched at press; auto-repeat while held |
| Back (short press) | `Escape` | menu back |
| Home | — | system button, never reaches the app |
| Headset Vol+ / Vol− | Down / Up (< 0.3 s), Right / Left (0.3–5 s), `R` / `G` (5 s) | by hold time, sent on release, `R` / `G` after 5 s while the button is still down; taken in `GoVolumeKeySurfaceView` before VrApi's InputHooks; no system volume change |

The mapping lives in `syncControllerInputs()` in
[vrapi_go_runtime.cpp](app/src/main/cpp/vrapi_go_runtime.cpp). Swipe gestures were
tried and dropped: they did not trigger reliably on the Go touchpad.

## Deployment helpers

- `build.bat` — builds the debug APK.
- `clean.bat` — Gradle clean.
- `install.bat` — installs the current debug APK to the primary user (keeps app data).
- `deploy.bat` — force-stops, rebuilds, installs, launches, and verifies the app is
  resumed; a thin wrapper over the shared
  [`scripts/android_app_deploy.bat`](../scripts/android_app_deploy.bat).

## Shared build configuration

- Native: [`gs_android_native.cmake`](../components_gs/android_shared/cmake/gs_android_native.cmake)
  holds the common source list, include dirs, defines and libraries (including the
  devourer USB Wi-Fi driver and libusb);
  [`app/src/main/cpp/CMakeLists.txt`](app/src/main/cpp/CMakeLists.txt) adds only the
  offscreen backend, the VrApi runtime + compositor bridge, the VrApi headers and loader,
  `GS_HEADSET=1` and GLESv3.
- Gradle: [`gs_android_app.gradle`](../components_gs/android_shared/gradle/gs_android_app.gradle)
  holds the common Android/Kotlin settings and dependencies;
  [`app/build.gradle.kts`](app/build.gradle.kts) keeps namespace, applicationId and minSdk.
- Kotlin: `MainActivity` extends the shared
  [`GsActivityBase`](../components_gs/android_shared/java/com/esp32camfpv/gscommon/GsActivityBase.kt).

## Third-party

See [`app/src/main/cpp/third_party/vrapi/`](app/src/main/cpp/third_party/vrapi/):

- `include/` — Oculus Mobile SDK 1.50.0 VrApi headers.
- `lib/arm64-v8a/libvrapi.so` — VrApi loader 1.1.34, pulled from an Oculus Go.
