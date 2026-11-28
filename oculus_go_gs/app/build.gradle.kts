// Oculus Go ground station. Shared configuration (SDK levels, Java/Kotlin 17, ABI,
// CMake, shared source sets, version name, common dependencies) lives in
// components_gs/android_shared/gradle/gs_android_app.gradle. This shell does not use
// Compose: nothing is drawn by Android views, the GS is shown through the VrApi layer.
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

apply(from = "../../components_gs/android_shared/gradle/gs_android_app.gradle")

android {
    namespace = "com.esp32camfpv.gogs"

    defaultConfig {
        applicationId = "com.esp32camfpv.gogs"
        // Oculus Go runs Android 7.1.1 (API 25).
        minSdk = 24
    }
}
