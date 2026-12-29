# Shared native build for every Android-family ground station app
# (android_gs, oculus_quest_gs, and future headset shells).
#
# Usage from an app's app/src/main/cpp/CMakeLists.txt:
#
#   cmake_minimum_required(VERSION 3.22.1)
#   project(android_gs_core)
#   include(${CMAKE_CURRENT_SOURCE_DIR}/../../../../../components_gs/android_shared/cmake/gs_android_native.cmake)
#   gs_add_android_native_library(
#       BACKEND_SOURCE ${GS_ANDROID_SHARED_CPP_DIR}/android_surface_backend_window.cpp
#       SOURCES        <app-only sources>
#       INCLUDE_DIRS   <app-only include dirs>
#       DEFINITIONS    <app-only compile definitions, e.g. GS_HEADSET=1>
#       LIBS           <app-only link libraries>)
#
# Repository paths are resolved from this file's own location, so the including
# CMakeLists can live anywhere. libusb (header and prebuilt .so) is shared by every
# app and lives in components_gs/android_shared/third_party. App-local inputs are
# resolved from the calling CMakeLists directory (CMAKE_CURRENT_SOURCE_DIR):
#   ./                           app-local headers
#   third_party/include          optional app-only vendored headers (android_gs: pcap, sodium)
#
# The library target is always named android_gs_core: the Kotlin side loads it by
# that name (NativeCore) and the JNI export names are shared by all apps.

get_filename_component(GS_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(GS_COMPONENTS_GS_DIR ${GS_REPO_ROOT}/components_gs)
set(GS_COMPONENTS_COMMON_DIR ${GS_REPO_ROOT}/components/common)
set(GS_ANDROID_SHARED_DIR ${GS_COMPONENTS_GS_DIR}/android_shared)
set(GS_ANDROID_SHARED_CPP_DIR ${GS_ANDROID_SHARED_DIR}/cpp)
set(ANDROID_SHARED_DEVOURER_DIR ${GS_ANDROID_SHARED_DIR}/devourer)

# Debug APKs build native code optimized. AGP builds debuggable variants as CMake Debug
# (-O0), and every device test here uses a debug APK; at -O0 the RX path (FEC, session
# parsing, frame assembly) cost ~470 us per packet instead of ~22 us on the Oculus Go,
# which kept the runtime thread busy ~17 ms per pass and added ~18 ms of video latency,
# so -O0 measurements did not represent the shipped GS. -g keeps symbols for stack traces.
set(CMAKE_C_FLAGS_DEBUG "-O2 -g")
set(CMAKE_CXX_FLAGS_DEBUG "-O2 -g")

# libjpeg-turbo (static, Neon) for the native JPEG decoder; shared with the Linux GS.
include(${CMAKE_CURRENT_LIST_DIR}/../../libjpeg_turbo/gs_libjpeg_turbo.cmake)

# libusb: the prebuilt shared library shared by every Android GS app. Devourer's own
# CMakeLists locates libusb through pkg-config, which the NDK does not have; it links
# PkgConfig::libusb, so that name is defined here first (devourer/VENDORED.md).
add_library(libusb_prebuilt SHARED IMPORTED)
set_target_properties(libusb_prebuilt PROPERTIES
    IMPORTED_LOCATION ${GS_ANDROID_SHARED_DIR}/third_party/prebuilt/${ANDROID_ABI}/libusb1.0.so
    INTERFACE_INCLUDE_DIRECTORIES ${GS_ANDROID_SHARED_DIR}/third_party/include
)
add_library(PkgConfig::libusb INTERFACE IMPORTED)
set_target_properties(PkgConfig::libusb PROPERTIES INTERFACE_LINK_LIBRARIES libusb_prebuilt)

# Devourer (OpenIPC userspace Realtek/MediaTek Wi-Fi driver), built by its own vendored
# CMakeLists as a static library, so the source list and DEVOURER_HAVE_* defines follow
# upstream on every resync. DEVOURER_LIBRARY_ONLY stops it before the examples/tests,
# which are not vendored. Chip families: every USB family upstream supports except the
# receive-only MT76x0U; PCIe is Linux/vfio only.
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(DEVOURER_LIBRARY_ONLY ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR1 ON CACHE BOOL "" FORCE)
set(DEVOURER_8814 ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR2_8822B ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR2_8821C ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR3_8822C ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR3_8822E ON CACHE BOOL "" FORCE)
set(DEVOURER_8733B ON CACHE BOOL "" FORCE)
set(DEVOURER_KESTREL_8852B ON CACHE BOOL "" FORCE)
set(DEVOURER_KESTREL_8852C ON CACHE BOOL "" FORCE)
set(DEVOURER_MT7612U ON CACHE BOOL "" FORCE)
set(DEVOURER_MT76X0U OFF CACHE BOOL "" FORCE)
set(DEVOURER_PCIE OFF CACHE BOOL "" FORCE)
add_subdirectory(${ANDROID_SHARED_DEVOURER_DIR} ${CMAKE_BINARY_DIR}/devourer EXCLUDE_FROM_ALL)
# Devourer uses std::jthread / std::stop_token. The NDK 28 libc++ (19) still keeps
# stop_token, and with it jthread, behind its experimental-library switch; without the
# flag the headers compile them out and the build fails with "no type named jthread".
target_compile_options(devourer PRIVATE -fexperimental-library)
target_link_options(devourer INTERFACE -fexperimental-library)

# OpenIPC (wfb-ng cameras) support, optional: components_gs/openipc, built from the
# external/PixelPilot submodule. OFF builds an esp32-only GS (the OpenIPC modes are then
# not offered in the Search Mode menu).
option(GS_ENABLE_OPENIPC "Build the OpenIPC WFB-ng ground station modes" ON)
if(GS_ENABLE_OPENIPC)
    include(${GS_COMPONENTS_GS_DIR}/openipc/cmake/openipc.cmake)
endif()

# Creates the android_gs_core shared library from the common GS sources plus the
# app-specific backend, sources, include dirs, definitions and libraries.
function(gs_add_android_native_library)
    cmake_parse_arguments(GS_APP "" "BACKEND_SOURCE" "SOURCES;INCLUDE_DIRS;DEFINITIONS;LIBS" ${ARGN})
    if(NOT GS_APP_BACKEND_SOURCE)
        message(FATAL_ERROR "gs_add_android_native_library: BACKEND_SOURCE is required "
                            "(android_surface_backend_window.cpp or android_surface_backend_offscreen.cpp)")
    endif()

    set(CG ${GS_COMPONENTS_GS_DIR})
    set(CC ${GS_COMPONENTS_COMMON_DIR})
    set(AS ${GS_ANDROID_SHARED_CPP_DIR})

    add_library(android_gs_core SHARED
        ${GS_APP_SOURCES}
        ${AS}/android_apfpv_transport.cpp
        ${AS}/android_raw_broadcast_transport.cpp
        ${GS_APP_BACKEND_SOURCE}
        ${AS}/android_bitmap_jpeg_decoder.cpp
        ${AS}/android_osd_font_storage.cpp
        ${AS}/android_playback_manager.cpp
        ${AS}/android_recordings_storage.cpp
        ${AS}/android_runtime_platform_services.cpp
        ${AS}/android_serial_telemetry.cpp
        ${AS}/mavlink_stream_merger.cpp
        ${AS}/android_transport_manager.cpp
        ${AS}/android_wifi_scan_transport.cpp
        ${AS}/android_spectrum_transport.cpp
        ${AS}/realtek_iq_capture.cpp
        ${AS}/android_analog_transport.cpp
        ${AS}/realtek_iq_stream.cpp
        ${AS}/realtek_usb_speed.cpp
        ${AS}/android_gs_native_bridge.cpp
        ${AS}/android_external_video.cpp
        ${CG}/shared/gs_oes_blit.cpp
        ${CG}/mcp/gs_mcp_server.cpp
        ${CG}/shared/frame_packets_debug.cpp
        ${CG}/shared/gs_jpeg_stream_decoder.cpp
        ${CG}/shared/gs_jpeg_cpu_deblock.cpp
        ${CG}/shared/gs_runtime_config.cpp
        ${CG}/shared/gs_runtime_core.cpp
        ${CG}/shared/gs_runtime_event_pipeline.cpp
        ${CG}/shared/gs_runtime_event_flow.cpp
        ${CG}/shared/gs_runtime_globals.cpp
        ${CG}/shared/gs_runtime_menu_ui.cpp
        ${CG}/shared/gs_runtime_protocol.cpp
        ${CG}/shared/gs_runtime_state.cpp
        ${CG}/shared/gs_runtime_sync.cpp
        ${CG}/shared/gs_runtime_video_flow.cpp
        ${CG}/shared/gs_recordings_storage.cpp
        ${CG}/shared/gs_playback_manager.cpp
        ${CG}/shared/gs_mp4_playback.cpp
        ${CG}/shared/gs_asset_loader.cpp
        ${CG}/shared/gs_stub_transport.cpp
        ${CG}/shared/gs_test_transport.cpp
        ${CG}/shared/gs_wifi_scan_transport.cpp
        ${CG}/shared/gs_wifi_scan_model.cpp
        ${CG}/shared/gs_wifi_scan_screen.cpp
        ${CG}/shared/gs_analog_decoder.cpp
        ${CG}/shared/gs_analog_radio.cpp
        ${CG}/shared/gs_analog_recorder.cpp
        ${CG}/shared/gs_nv12_picture.cpp
        ${CG}/shared/gs_yuv_picture.cpp
        ${CG}/shared/gs_analog_sample_recorder.cpp
        ${CG}/shared/gs_analog_search.cpp
        ${CG}/shared/gs_analog_search_screen.cpp
        ${CG}/shared/gs_analog_statistics.cpp
        ${CG}/shared/gs_stalled_picture.cpp
        ${CG}/shared/gs_avatar_settings.cpp
        ${CG}/shared/gs_avatar_statistics.cpp
        ${CG}/shared/gs_spectrum_dsp.cpp
        ${CG}/shared/gs_spectrum_model.cpp
        ${CG}/shared/gs_spectrum_screen.cpp
        ${CG}/shared/gs_spectrum_still.cpp
        ${CG}/shared/gs_spectrum_sweep.cpp
        ${CG}/shared/settings_storage.cpp
        ${CG}/shared/gs_openipc_config.cpp
        ${CG}/shared/fontwalksnail.cpp
        ${CG}/shared/flight_osd.cpp
        ${CG}/shared/gs_link_quality_sampler.cpp
        ${CG}/shared/gs_top_overlay_shared.cpp
        ${CG}/shared/gs_no_video_background.cpp
        ${CG}/shared/gs_camera_calibration_shared.cpp
        ${CG}/shared/gs_video_stabilization_shared.cpp
        ${CG}/shared/gs_lens_correction_shared.cpp
        ${CG}/shared/gs_video_layout_shared.cpp
        ${CG}/shared/gs_video_shader_renderer.cpp
        ${CG}/shared/gs_jpeg_dct_postprocessing.cpp
        ${CG}/shared/gs_video_renderer.cpp
        ${CG}/shared/gs_compositor_pacer.cpp
        ${CG}/shared/gs_latency_trace.cpp
        ${CG}/shared/gs_picture_spacer.cpp
        ${CG}/imgui/imgui.cpp
        ${CG}/imgui/imgui_draw.cpp
        ${CG}/imgui/imgui_tables.cpp
        ${CG}/imgui/imgui_widgets.cpp
        ${CG}/imgui/backends/imgui_impl_opengl3.cpp
        ${CG}/fmt/format.cc
        ${CG}/fmt/os.cc
        ${CG}/utils/lodepng.cpp
        ${CG}/utils/utils.cpp
        ${CG}/shared/core/gs_protocol.cpp
        ${CG}/shared/core/gs_session_core.cpp
        ${CG}/shared/core/transport_manager_base.cpp
        ${CG}/shared/core/transport_globals.cpp
        ${CG}/shared/core/transport_kind.cpp
        ${CG}/shared/core/osd_menu_common.cpp
        ${CG}/shared/core/osd_menu_controller.cpp
        ${CG}/shared/core/osd_menu_imgui_shared.cpp
        ${CG}/shared/core/menu_keyboard.cpp
        ${CG}/shared/core/stats_panel_shared.cpp
        ${CG}/shared/core/video_frame_assembler.cpp
        ${CG}/shared/core/tx_fec_block_encoder.cpp
        ${CC}/crc.cpp
        ${CC}/avi.cpp
        ${CC}/fec.cpp
        ${CC}/fec_block_decoder.cpp
        ${CC}/jpeg_parser.cpp
        ${CC}/packet_filter.cpp
        ${CC}/packets.cpp
        ${CC}/util.cpp
        ${CC}/wifi_channels.cpp
        ${CC}/hx_mavlink_parser.cpp
    )

    set_source_files_properties(
        ${AS}/android_bitmap_jpeg_decoder.cpp
        PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math;-funroll-loops"
    )
    # Runs for every sample of 5 MS/s. -O3 vectorizes its loops.
    set_source_files_properties(${CG}/shared/gs_analog_decoder.cpp PROPERTIES COMPILE_OPTIONS "-O3")

    target_include_directories(android_gs_core PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${GS_APP_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/include
        ${GS_ANDROID_SHARED_DIR}/third_party/include
        ${CG}
        ${CG}/shared
        ${GS_ANDROID_SHARED_DIR}
        ${AS}
        ${CG}/utils
        ${CG}/imgui
        ${CG}/imgui/backends
        ${CC}
    )

    add_library(opencv_wrapper_prebuilt SHARED IMPORTED)
    set_target_properties(opencv_wrapper_prebuilt PROPERTIES
        IMPORTED_LOCATION ${GS_REPO_ROOT}/OpenCV/OpenCVWrapper/Prebuilt/android/${ANDROID_ABI}/libOpenCVWrapper.so
    )

    target_compile_definitions(android_gs_core PRIVATE
        IMGUI_IMPL_OPENGL_ES2
        # Offers the Spectrum mode (android_spectrum_transport.cpp).
        GS_ENABLE_SPECTRUM=1
        # Offers the Analog mode (android_analog_transport.cpp).
        GS_ENABLE_ANALOG=1
        ${GS_APP_DEFINITIONS}
    )

    # The Spectrum mode finds Walksnail Avatar with the decoder of the Avatar mode.
    set(avatar_decoder
        ${CG}/avatar/avatar_decoder.cpp
        ${CG}/avatar/avatar_fft.cpp
        ${CG}/avatar/avatar_finder.cpp
        ${CG}/avatar/avatar_half.cpp
        ${CG}/avatar/avatar_ldpc.cpp
        ${CG}/avatar/avatar_signal.cpp
        ${CG}/avatar/avatar_unfolder.cpp
    )
    target_sources(android_gs_core PRIVATE ${avatar_decoder})
    target_include_directories(android_gs_core PRIVATE ${CG}/avatar)
    set_source_files_properties(${avatar_decoder} PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math")

    if(GS_ENABLE_OPENIPC)
        find_library(mediandk-lib mediandk)
        target_sources(android_gs_core PRIVATE ${GS_OPENIPC_GLUE_SOURCES} ${AS}/android_h265_encoder.cpp)
        target_include_directories(android_gs_core PRIVATE ${GS_OPENIPC_INCLUDE_DIRS})
        target_compile_definitions(android_gs_core PRIVATE GS_ENABLE_OPENIPC=1)
        target_link_libraries(android_gs_core openipc_pixelpilot ${mediandk-lib})

        # The Walksnail Avatar mode. Its H.265 video goes the way of that of an OpenIPC camera.
        target_sources(android_gs_core PRIVATE
            ${AS}/android_avatar_transport.cpp
            ${CG}/avatar/avatar_beacon.cpp
            ${CG}/avatar/avatar_beacon_reader.cpp
            ${CG}/avatar/avatar_link.cpp
            ${CG}/avatar/avatar_receiver.cpp
            ${CG}/avatar/avatar_stream.cpp
        )
        target_compile_definitions(android_gs_core PRIVATE GS_ENABLE_AVATAR=1)
        # Decodes 20 MS/s in real time.
        set_source_files_properties(
            ${CG}/avatar/avatar_beacon.cpp
            ${CG}/avatar/avatar_beacon_reader.cpp
            PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math"
        )
    endif()

    find_library(log-lib log)
    find_library(android-lib android)
    find_library(egl-lib EGL)
    find_library(gles-lib GLESv2)

    target_link_libraries(android_gs_core
        ${android-lib}
        ${egl-lib}
        ${gles-lib}
        ${GS_APP_LIBS}
        devourer
        libusb_prebuilt
        opencv_wrapper_prebuilt
        gs_libjpeg_turbo
        ${log-lib}
    )
endfunction()
