# Mode switch tests (gs_mode_switch_tests): the menu's switchActiveTransport() with the
# Android transport manager and every transport it owns, on fake USB radios. Only libusb,
# Devourer's radio factory and the OpenIPC video decoder are replaced (fake_usb_radio.cpp,
# mode_switch_platform.cpp), so no camera, USB adapter or headset is needed.
#
# Needs the development packages of libsodium and libusb (Devourer's build asks for it) and
# the submodules external/PixelPilot and OpenCV/OpenCV (libjpeg-turbo); without them the target
# is left out and run_host_tests.sh says so.
find_path(SODIUM_INCLUDE_DIR sodium.h)
find_library(SODIUM_LIBRARY sodium)
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(HOST_LIBUSB QUIET libusb-1.0)
endif()
if(NOT SODIUM_INCLUDE_DIR OR NOT SODIUM_LIBRARY OR NOT HOST_LIBUSB_FOUND OR
   NOT EXISTS ${REPO_ROOT}/external/PixelPilot/app/wfbngrtl8812/src/main/cpp/wfb-ng/src/rx.cpp OR
   NOT EXISTS ${REPO_ROOT}/OpenCV/OpenCV/3rdparty/libjpeg-turbo/src/jpeglib.h)
    message(WARNING "gs_mode_switch_tests is not built: it needs pkg-config, libsodium-dev, libusb-1.0-0-dev and the submodules external/PixelPilot and OpenCV/OpenCV")
    return()
endif()

set(GS_COMPONENTS_COMMON_DIR ${CC})
set(ANDROID_SHARED ${REPO_ROOT}/components_gs/android_shared)
set(DEVOURER_LIBRARY_ONLY ON)
set(BUILD_SHARED_LIBS OFF)
add_subdirectory(${ANDROID_SHARED}/devourer devourer EXCLUDE_FROM_ALL)
include(${REPO_ROOT}/components_gs/openipc/cmake/openipc.cmake)
target_include_directories(openipc_pixelpilot PRIVATE ${GS_ROOT} ${GS_SHARED})
set_target_properties(openipc_pixelpilot PROPERTIES EXCLUDE_FROM_ALL ON)
include(${REPO_ROOT}/components_gs/libjpeg_turbo/gs_libjpeg_turbo.cmake)

add_executable(gs_mode_switch_tests
    test_main.cpp
    test_mode_switch.cpp
    test_mjpeg_loopback.cpp
    test_recordings.cpp
    test_openipc_wfb_link.cpp
    fake_usb_radio.cpp
    analog_signal.cpp
    avatar_test_signal.cpp
    mode_switch_platform.cpp
    ${ANDROID_SHARED}/cpp/android_transport_manager.cpp
    ${ANDROID_SHARED}/cpp/android_apfpv_transport.cpp
    ${ANDROID_SHARED}/cpp/android_raw_broadcast_transport.cpp
    ${ANDROID_SHARED}/cpp/android_wifi_scan_transport.cpp
    ${ANDROID_SHARED}/cpp/android_spectrum_transport.cpp
    ${ANDROID_SHARED}/cpp/realtek_iq_capture.cpp
    ${ANDROID_SHARED}/cpp/android_analog_transport.cpp
    ${ANDROID_SHARED}/cpp/realtek_iq_stream.cpp
    ${ANDROID_SHARED}/cpp/realtek_usb_speed.cpp
    ${ANDROID_SHARED}/cpp/android_avatar_transport.cpp
    ${GS_ROOT}/avatar/avatar_beacon.cpp
    ${GS_ROOT}/avatar/avatar_beacon_reader.cpp
    ${GS_ROOT}/avatar/avatar_decoder.cpp
    ${GS_ROOT}/avatar/avatar_fft.cpp
    ${GS_ROOT}/avatar/avatar_half.cpp
    ${GS_ROOT}/avatar/avatar_finder.cpp
    ${GS_ROOT}/avatar/avatar_ldpc.cpp
    ${GS_ROOT}/avatar/avatar_link.cpp
    ${GS_ROOT}/avatar/avatar_receiver.cpp
    ${GS_ROOT}/avatar/avatar_signal.cpp
    ${GS_ROOT}/avatar/avatar_stream.cpp
    ${GS_ROOT}/avatar/avatar_unfolder.cpp
    ${GS_OPENIPC_GLUE_SOURCES}
    ${GS_SHARED}/core/gs_protocol.cpp
    ${GS_SHARED}/core/gs_session_core.cpp
    ${GS_SHARED}/core/transport_globals.cpp
    ${GS_SHARED}/core/transport_kind.cpp
    ${GS_SHARED}/core/transport_manager_base.cpp
    ${GS_SHARED}/core/tx_fec_block_encoder.cpp
    ${GS_SHARED}/core/video_frame_assembler.cpp
    ${GS_SHARED}/flight_osd.cpp
    ${GS_SHARED}/frame_packets_debug.cpp
    ${GS_SHARED}/gs_asset_loader.cpp
    ${GS_SHARED}/gs_latency_trace.cpp
    ${GS_SHARED}/gs_lens_correction_shared.cpp
    ${GS_SHARED}/gs_openipc_config.cpp
    ${GS_SHARED}/gs_playback_manager.cpp
    ${GS_SHARED}/gs_recordings_storage.cpp
    ${GS_SHARED}/gs_runtime_config.cpp
    ${GS_SHARED}/gs_runtime_core.cpp
    ${GS_SHARED}/gs_runtime_globals.cpp
    ${GS_SHARED}/gs_runtime_state.cpp
    ${GS_SHARED}/gs_test_transport.cpp
    ${GS_SHARED}/gs_video_layout_shared.cpp
    ${GS_SHARED}/gs_wifi_scan_transport.cpp
    ${GS_SHARED}/gs_wifi_scan_model.cpp
    ${GS_SHARED}/gs_analog_decoder.cpp
    ${GS_SHARED}/gs_analog_radio.cpp
    ${GS_SHARED}/gs_analog_recorder.cpp
    ${GS_SHARED}/gs_nv12_picture.cpp
    ${GS_SHARED}/gs_yuv_picture.cpp
    ${GS_SHARED}/gs_analog_sample_recorder.cpp
    ${GS_SHARED}/gs_analog_search.cpp
    ${GS_SHARED}/gs_analog_statistics.cpp
    ${GS_SHARED}/gs_avatar_settings.cpp
    ${GS_SHARED}/gs_avatar_statistics.cpp
    ${GS_SHARED}/gs_spectrum_dsp.cpp
    ${GS_SHARED}/gs_spectrum_model.cpp
    ${GS_SHARED}/gs_spectrum_still.cpp
    ${GS_SHARED}/gs_spectrum_sweep.cpp
    ${GS_SHARED}/settings_storage.cpp
    ${GS_ROOT}/fmt/format.cc
    ${GS_ROOT}/utils/lodepng.cpp
    ${CC}/avi.cpp
    ${CC}/crc.cpp
    ${CC}/fec.cpp
    ${CC}/fec_block_decoder.cpp
    ${CC}/hx_mavlink_parser.cpp
    ${CC}/jpeg_parser.cpp
    ${CC}/packet_filter.cpp
    ${CC}/packets.cpp
    ${CC}/util.cpp
    ${CC}/wifi_channels.cpp
)
target_include_directories(gs_mode_switch_tests PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CC}
    ${GS_SHARED}
    ${GS_ROOT}/avatar
    ${ANDROID_SHARED}/cpp
    ${ANDROID_SHARED}
    ${GS_OPENIPC_INCLUDE_DIRS}
    # android_apfpv_transport.cpp includes Clock.h relative to an app's cpp directory.
    ${REPO_ROOT}/android_gs/app/src/main/cpp
    ${REPO_ROOT}/gs/src)
target_include_directories(gs_mode_switch_tests SYSTEM PRIVATE
    ${GS_ROOT} ${GS_ROOT}/utils ${GS_ROOT}/imgui ${ANDROID_SHARED}/third_party/include ${SODIUM_INCLUDE_DIR})
target_compile_definitions(gs_mode_switch_tests PRIVATE GS_ENABLE_OPENIPC GS_ENABLE_SPECTRUM GS_ENABLE_ANALOG GS_ENABLE_AVATAR REPO_ROOT="${REPO_ROOT}")
# The app sources have their own warning level; this target reports only sanitizer findings.
target_compile_options(gs_mode_switch_tests PRIVATE -g -w -fsanitize=address,undefined -fno-sanitize-recover=all)
# The fake analog receiver sends about as fast as the real one. Without optimization the decoder cannot
# keep up with that under the sanitizers: there are too few pictures, and the tests fail.
set_source_files_properties(
    ${GS_SHARED}/gs_analog_decoder.cpp
    ${GS_SHARED}/gs_analog_search.cpp
    ${GS_SHARED}/gs_spectrum_dsp.cpp
    ${GS_ROOT}/avatar/avatar_beacon.cpp
    ${GS_ROOT}/avatar/avatar_beacon_reader.cpp
    ${GS_ROOT}/avatar/avatar_decoder.cpp
    ${GS_ROOT}/avatar/avatar_fft.cpp
    ${GS_ROOT}/avatar/avatar_half.cpp
    ${GS_ROOT}/avatar/avatar_ldpc.cpp
    ${GS_ROOT}/avatar/avatar_unfolder.cpp
    PROPERTIES COMPILE_OPTIONS -O1)
# The camera of the tests only calculates, but 80 million steps for a second of video. With the sanitizers it
# is slower than the tests wait for pictures.
set_source_files_properties(analog_signal.cpp avatar_test_signal.cpp PROPERTIES COMPILE_OPTIONS "-O2;-fno-sanitize=address,undefined")
target_link_options(gs_mode_switch_tests PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all)
# The chip's start-up code for the sample stream is part of its firmware file.
target_include_directories(gs_mode_switch_tests SYSTEM PRIVATE ${ANDROID_SHARED}/devourer/hal)
target_link_libraries(gs_mode_switch_tests PRIVATE openipc_pixelpilot gs_libjpeg_turbo)
