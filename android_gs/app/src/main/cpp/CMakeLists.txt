cmake_minimum_required(VERSION 3.22.1)
project(android_gs_core)

# Common GS native sources, include dirs, defines and libraries live in the shared
# module; this file only adds what is specific to the phone/tablet build.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../../../../components_gs/android_shared/cmake/gs_android_native.cmake)

# Phone/tablet: render straight into the SurfaceView's ANativeWindow and present
# with eglSwapBuffers.
gs_add_android_native_library(
    BACKEND_SOURCE ${GS_ANDROID_SHARED_CPP_DIR}/android_surface_backend_window.cpp
)
