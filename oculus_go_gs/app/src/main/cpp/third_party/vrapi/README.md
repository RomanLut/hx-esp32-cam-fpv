# VrApi for the Oculus Go GS

These files are committed so the Go GS can be built in GitHub Actions without access to
an Oculus Go or a Meta developer login.

| Path | Origin |
|---|---|
| `include/*.h` | Oculus Mobile SDK 1.50.0, `VrApi/Include/` (`ovr_sdk_mobile_1.50.0.zip`, SHA-1 `a65f1eef7d6bd5d249f4581aa1927fb967df1dcd`) |
| `lib/arm64-v8a/libvrapi.so` | VrApi loader 1.1.34.0 (Apr 10 2020), pulled from an Oculus Go: `/system/lib64/libvrapi.so`, SHA-1 `3c244a12df0ea3d2bde0543d53512f1a9ae13c09` |
| `LICENSE.txt` | Licence notice from the SDK zip (Oculus SDK License Agreement) |

## Why the loader is not the SDK's own

Two version checks constrain this on the Oculus Go:

- the loader bundled in the APK aborts unless `ovrInitParms` requests exactly its own
  version: "The requested API version in ovrInitParms (...) is not compatible with
  this version of VrApi Loader (...)";
- the Go's last system driver (VrDriver 18.0, runtime 1.1.35) rejects newer requests:
  "Requested API version (api=1.1.50.0, driver=0) is incompatible with the currently
  installed version".

So the SDK 1.50 `libvrapi.so` can never run on the Go. The app must bundle this 1.1.34
loader and set `initParms.MinorVersion = 34` after `vrapi_DefaultInitParms()`.

The SDK 1.50 headers declare identical 64-bit sizes (`OVR_VRAPI_ASSERT_TYPE_SIZE_64_BIT`)
for every type that also exists in 1.1.23, so they are binary-compatible with this
loader. Do not call any VrApi function or use any type added after 1.1.34.

Verified on hardware on 2026-11-27: a 64-bit test app ran at 60 Hz (59.9 fps) with a
head-locked projection layer. Trigger, touchpad click, touchpad position and Back all
reached the app. Home is handled by the system.
