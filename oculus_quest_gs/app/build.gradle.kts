// Oculus Quest ground station. Shared configuration (SDK levels, Java/Kotlin 17, ABI,
// CMake, shared source sets, version name, common and Compose dependencies) lives in
// components_gs/android_shared/gradle/gs_android_app.gradle.
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

apply(from = "../../components_gs/android_shared/gradle/gs_android_app.gradle")

android {
    namespace = "com.esp32camfpv.questgs"

    defaultConfig {
        applicationId = "com.esp32camfpv.questgs"
        minSdk = 24
    }
}

dependencies {
    // Official Khronos OpenXR loader for Android. Version matches the API version of the
    // headers vendored in app/src/main/cpp/third_party/openxr (XR_CURRENT_API_VERSION 1.1.59).
    // Replaces the previously hand-dropped jniLibs/libopenxr_loader*.so, which were built
    // against the platform libc++.so (not libc++_shared) and therefore required shipping a
    // foreign libc++.so alongside them. The AAR also contributes the <queries> entries the
    // loader needs to reach the runtime broker.
    implementation("org.khronos.openxr:openxr_loader_for_android:1.1.59")
}
