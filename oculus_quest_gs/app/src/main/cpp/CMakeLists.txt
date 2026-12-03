cmake_minimum_required(VERSION 3.22.1)
project(android_gs_core)

# Common GS native sources, include dirs, defines and libraries live in the shared
# module; this file only adds what is specific to the Quest headset build.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../../../../components_gs/android_shared/cmake/gs_android_native.cmake)

# GLESv3 provides the ES 3.0 entry points (glFenceSync/glWaitSync/glDeleteSync) used to
# synchronise the renderer thread's texture writes with the OpenXR thread's sampling.
find_library(gles3-lib GLESv3)
find_library(dl-lib dl)

# Quest headset: the renderer draws offscreen into a texture shared (EGL share group)
# with the OpenXR compositor thread via headset_compositor_bridge. GS_HEADSET enables
# the headset-generic paths in shared code (no touch nav, no phone VR split / flip,
# offscreen render-surface sentinel). GS_HEADSET_PASSTHROUGH and GS_HEADSET_CURVED_SCREEN
# show the VR Settings items this runtime implements (XR_FB_passthrough, cylinder layer).
# GS_HEADSET_DEFAULT_REFRESH_HZ: default VR Settings "Refresh rate". Measured on Quest 2
# at 30 fps video: 120 Hz shows frames ~6 ms (median) / ~8 ms (p95) sooner than the 72 Hz
# runtime default and divides 30 fps evenly (72 Hz alternates 2 and 3 refreshes per frame).
gs_add_android_native_library(
    BACKEND_SOURCE ${GS_ANDROID_SHARED_CPP_DIR}/android_surface_backend_offscreen.cpp
    SOURCES
        openxr_quest_runtime.cpp
        ${GS_ANDROID_SHARED_CPP_DIR}/headset_compositor_bridge.cpp
    INCLUDE_DIRS
        third_party/openxr/include
    DEFINITIONS
        GS_HEADSET=1
        GS_HEADSET_PASSTHROUGH=1
        GS_HEADSET_CURVED_SCREEN=1
        GS_HEADSET_DEFAULT_REFRESH_HZ=120
    LIBS
        ${gles3-lib}
        ${dl-lib}
)
