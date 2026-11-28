# Android GS

Current scope:

- standalone Android app project
- Kotlin + Compose app shell
- NDK/CMake native library
- reusable GS core linked into Android native code
- minimum Android version: 6.0 (API 23)
- compile/target SDK: 34 for compatibility with the current Android Gradle plugin

Deployment helpers:

- `build.bat` builds the debug APK.
- `install.bat` installs the current debug APK for Android primary user `0`.
- `deploy.bat` force-stops, rebuilds, installs for primary user `0`, launches, and verifies the app is resumed. It is a thin wrapper over the shared [`scripts/android_app_deploy.bat`](../scripts/android_app_deploy.bat).

Shared build configuration (also used by `oculus_quest_gs/`):

- native sources/includes/defines/libs: [`components_gs/android_shared/cmake/gs_android_native.cmake`](../components_gs/android_shared/cmake/gs_android_native.cmake); `app/src/main/cpp/CMakeLists.txt` only selects the window surface backend
- Gradle app settings and dependencies: [`components_gs/android_shared/gradle/gs_android_app.gradle`](../components_gs/android_shared/gradle/gs_android_app.gradle); `app/build.gradle.kts` keeps only namespace, applicationId and minSdk
- `MainActivity` extends the shared [`GsActivityBase`](../components_gs/android_shared/java/com/esp32camfpv/gscommon/GsActivityBase.kt)

