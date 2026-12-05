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
    set(DV ${ANDROID_SHARED_DEVOURER_DIR})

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
        ${AS}/android_transport_manager.cpp
        ${AS}/android_wifi_scan_transport.cpp
        ${AS}/android_gs_native_bridge.cpp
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
        ${CG}/shared/gs_asset_loader.cpp
        ${CG}/shared/gs_stub_transport.cpp
        ${CG}/shared/gs_test_transport.cpp
        ${CG}/shared/gs_wifi_scan_transport.cpp
        ${CG}/shared/settings_storage.cpp
        ${CG}/shared/fontwalksnail.cpp
        ${CG}/shared/flight_osd.cpp
        ${CG}/shared/gs_link_quality_sampler.cpp
        ${CG}/shared/gs_top_overlay_shared.cpp
        ${CG}/shared/gs_camera_calibration_shared.cpp
        ${CG}/shared/gs_video_stabilization_shared.cpp
        ${CG}/shared/gs_lens_correction_shared.cpp
        ${CG}/shared/gs_video_layout_shared.cpp
        ${CG}/shared/gs_video_shader_renderer.cpp
        ${CG}/shared/gs_jpeg_dct_postprocessing.cpp
        ${CG}/shared/gs_video_renderer.cpp
        ${CG}/shared/gs_latency_trace.cpp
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
        # --- devourer core (generation-agnostic) ---
        ${DV}/src/Event.h
        ${DV}/src/ParsedRadioPacket.cpp
        ${DV}/src/Radiotap.c
        ${DV}/src/RadiotapBuilder.cpp
        ${DV}/src/RtlAdapter.cpp
        ${DV}/src/UsbTransport.cpp
        ${DV}/src/UsbDeviceLock.cpp
        ${DV}/src/UsbOpen.cpp
        ${DV}/src/TxMode.cpp
        ${DV}/src/TxPower.cpp
        ${DV}/src/LinkHealth.cpp
        ${DV}/src/SignalStop.cpp
        ${DV}/src/WiFiDriver.cpp
        ${DV}/src/PhyTableLoader.cpp

        # --- Jaguar1: RTL8812AU / 8811AU / 8821AU / 8814AU ---
        ${DV}/hal/Hal8812PwrSeq.c
        ${DV}/hal/Hal8821APwrSeq.c
        ${DV}/hal/Hal8812a_TxPwrTrack.cpp
        ${DV}/hal/hal8812a_fw.c
        ${DV}/hal/hal8821a_fw.c
        ${DV}/src/jaguar1/RtlJaguarDevice.cpp
        ${DV}/src/jaguar1/HalModule.cpp
        ${DV}/src/jaguar1/RadioManagementModule.cpp
        ${DV}/src/jaguar1/EepromManager.cpp
        ${DV}/src/jaguar1/FirmwareManager.cpp
        ${DV}/src/jaguar1/Iqk8812a.cpp
        ${DV}/src/jaguar1/PhydmWatchdog.cpp
        ${DV}/src/jaguar1/PowerTracking8812a.cpp
        ${DV}/src/jaguar1/FrameParser.cpp
        ${DV}/src/jaguar1/BbDbgportReader.cpp

        # RTL8814AU (4T4R)
        ${DV}/hal/Hal8814PwrSeq.c
        ${DV}/hal/hal8814a_fw.c
        ${DV}/hal/phydm/rtl8814a/Hal8814_PhyTables.c
        ${DV}/src/jaguar1/Iqk8814a.cpp

        # --- Jaguar2: RTL8822BU / RTL8811CU / RTL8821CU ---
        ${DV}/src/jaguar2/RtlJaguar2Device.cpp
        ${DV}/src/jaguar2/HalJaguar2.cpp
        ${DV}/src/jaguar2/HalmacJaguar2Fw.cpp
        ${DV}/src/jaguar2/HalmacJaguar2MacInit.cpp
        ${DV}/src/jaguar2/Phy8822bTables.cpp
        ${DV}/src/jaguar2/Halrf8822b.cpp
        ${DV}/hal/hal8822b_fw.c
        ${DV}/hal/phydm/rtl8822b/Hal8822b_PhyTables.c
        ${DV}/src/jaguar2/Phy8821cTables.cpp
        ${DV}/src/jaguar2/Halrf8821c.cpp
        ${DV}/hal/hal8821c_fw.c
        ${DV}/hal/phydm/rtl8821c/Hal8821c_PhyTables.c

        # --- Jaguar3: RTL8812CU / RTL8822CU / RTL8812EU / RTL8822EU ---
        ${DV}/src/jaguar3/RtlJaguar3Device.cpp
        ${DV}/src/jaguar3/HalJaguar3.cpp
        ${DV}/src/jaguar3/HalmacJaguar3Fw.cpp
        ${DV}/src/jaguar3/HalmacJaguar3MacInit.cpp
        ${DV}/src/jaguar3/RadioManagementJaguar3.cpp
        ${DV}/src/jaguar3/PhyTableLoaderJaguar3.cpp
        ${DV}/src/jaguar3/Phy8822cTables.cpp
        ${DV}/src/jaguar3/Halrf8822c.cpp
        ${DV}/hal/hal8822c_fw.c
        ${DV}/hal/phydm/rtl8822c/Hal8822c_PhyTables.c
        ${DV}/hal/phydm/rtl8822c/Hal8822c_IqkNctl.c
        ${DV}/src/jaguar3/Phy8822eTables.cpp
        ${DV}/src/jaguar3/Halrf8822e.cpp
        ${DV}/hal/hal8822e_fw.c
        ${DV}/hal/phydm/rtl8822e/Hal8822e_PhyTables.c
    )

    target_compile_definitions(android_gs_core PRIVATE
        DEVOURER_HAVE_JAGUAR1=1
        DEVOURER_HAVE_8814=1
        DEVOURER_HAVE_JAGUAR2=1
        DEVOURER_HAVE_JAGUAR2_8822B=1
        DEVOURER_HAVE_JAGUAR2_8821C=1
        DEVOURER_HAVE_JAGUAR3=1
        DEVOURER_HAVE_JAGUAR3_8822C=1
        DEVOURER_HAVE_JAGUAR3_8822E=1
    )

    set_source_files_properties(
        ${AS}/android_bitmap_jpeg_decoder.cpp
        PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math;-funroll-loops"
    )

    target_include_directories(android_gs_core PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${GS_APP_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/include
        ${GS_ANDROID_SHARED_DIR}/third_party/include
        ${CG}
        ${CG}/shared
        ${GS_ANDROID_SHARED_DIR}
        ${AS}
        ${DV}/src
        ${DV}/hal
        ${DV}/hal/phydm/rtl8814a
        ${DV}/hal/phydm/rtl8821c
        ${DV}/hal/phydm/rtl8822b
        ${DV}/hal/phydm/rtl8822c
        ${DV}/hal/phydm/rtl8822e
        ${CG}/utils
        ${CG}/imgui
        ${CG}/imgui/backends
        ${CC}
    )

    add_library(libusb_prebuilt SHARED IMPORTED)
    set_target_properties(libusb_prebuilt PROPERTIES
        IMPORTED_LOCATION ${GS_ANDROID_SHARED_DIR}/third_party/prebuilt/${ANDROID_ABI}/libusb1.0.so
    )

    add_library(opencv_wrapper_prebuilt SHARED IMPORTED)
    set_target_properties(opencv_wrapper_prebuilt PROPERTIES
        IMPORTED_LOCATION ${GS_REPO_ROOT}/OpenCV/OpenCVWrapper/Prebuilt/android/${ANDROID_ABI}/libOpenCVWrapper.so
    )

    target_compile_definitions(android_gs_core PRIVATE
        IMGUI_IMPL_OPENGL_ES2
        ${GS_APP_DEFINITIONS}
    )

    find_library(log-lib log)
    find_library(android-lib android)
    find_library(egl-lib EGL)
    find_library(gles-lib GLESv2)

    target_link_libraries(android_gs_core
        ${android-lib}
        ${egl-lib}
        ${gles-lib}
        ${GS_APP_LIBS}
        libusb_prebuilt
        opencv_wrapper_prebuilt
        gs_libjpeg_turbo
        ${log-lib}
    )
endfunction()
