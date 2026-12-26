cmake_minimum_required(VERSION 3.22.1)
project(android_gs_core)

# Common GS native sources, include dirs, defines and libraries live in the shared
# module; this file only adds what is specific to the Oculus Go headset build.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../../../../components_gs/android_shared/cmake/gs_android_native.cmake)

# GLESv3 provides the ES 3.0 entry points (glFenceSync/glWaitSync/glDeleteSync) used to
# synchronise the renderer thread's texture writes with the VrApi thread's sampling.
find_library(gles3-lib GLESv3)

# VrApi loader: the Go's own /system/lib64/libvrapi.so (1.1.34), committed with the SDK
# 1.50 headers. See third_party/vrapi/README.md for why the SDK's loader cannot be used.
add_library(vrapi_loader SHARED IMPORTED)
set_target_properties(vrapi_loader PROPERTIES
    IMPORTED_LOCATION ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vrapi/lib/${ANDROID_ABI}/libvrapi.so)

# Oculus Go headset: the renderer draws offscreen into a texture shared (EGL share group)
# with the VrApi compositor thread via headset_compositor_bridge. GS_HEADSET enables the
# headset-generic paths in shared code (no touch nav, no phone VR split / flip, offscreen
# render-surface sentinel). GS_HEADSET_CURVED_SCREEN shows the VR Settings screen shape
# and curvature items (the Go runtime supports VrApi cylinder layers). GS_HEADSET_PASSTHROUGH
# is not defined: the Go has no cameras. GS_MENU_KEYBOARD enables the menu's on-screen
# keyboard (the Go has no system keyboard for VrApi apps; it asks for the OpenIPC
# camera's password). GS_VOLUME_BUTTONS makes key hints name the volume buttons
# (MainActivity.onVolumePress) instead of the arrow keys. GS_RECORD_ANALOG_SAMPLES lets R record
# the raw samples of the analog mode (SampleRecorder).
gs_add_android_native_library(
    BACKEND_SOURCE ${GS_ANDROID_SHARED_CPP_DIR}/android_surface_backend_offscreen.cpp
    SOURCES
        vrapi_go_runtime.cpp
        ${GS_ANDROID_SHARED_CPP_DIR}/headset_compositor_bridge.cpp
    INCLUDE_DIRS
        third_party/vrapi/include
    DEFINITIONS
        GS_HEADSET=1
        GS_HEADSET_CURVED_SCREEN=1
        GS_MENU_KEYBOARD=1
        GS_VOLUME_BUTTONS=1
        GS_RECORD_ANALOG_SAMPLES=1
    LIBS
        ${gles3-lib}
        vrapi_loader
)
