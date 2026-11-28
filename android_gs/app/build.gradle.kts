// Phone/tablet ground station. Shared configuration (SDK levels, Java/Kotlin 17, ABI,
// CMake, shared source sets, version name, common and Compose dependencies) lives in
// components_gs/android_shared/gradle/gs_android_app.gradle.
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

apply(from = "../../components_gs/android_shared/gradle/gs_android_app.gradle")

android {
    namespace = "com.esp32camfpv.androidgs"

    defaultConfig {
        applicationId = "com.esp32camfpv.androidgs"
        minSdk = 23
    }
}
