# OpenIPC suites: transport kinds, wfb-ng framing, access unit assembly, settings,
# telemetry (MSP DisplayPort and MAVLink virtual OSD), MP4 recording/reading, playback
# pacing, playback speed bounds, the camera settings (tunnel TCP, majestic API), the FEC and the
# menu's on-screen keyboard.
set(GS_ROOT ${REPO_ROOT}/components_gs)
set(PIXELPILOT_NATIVE ${REPO_ROOT}/external/PixelPilot/app/videonative/src/main/cpp)

target_sources(gs_unit_tests PRIVATE
    test_transport_kind.cpp
    test_openipc_wfb_frame.cpp
    test_openipc_access_unit.cpp
    test_openipc_config.cpp
    test_openipc_telemetry.cpp
    test_openipc_mp4.cpp
    test_openipc_playback_pacing.cpp
    test_openipc_camera_control.cpp
    test_menu_keyboard.cpp
    test_playback_speed.cpp
    test_compositor_pacer.cpp
    test_picture_spacer.cpp
    test_display_mode.cpp
    test_display_sync.cpp
    test_video_rate.cpp
    test_screen_texture_map.cpp
    test_vr_canvas.cpp
    test_turned_rows.cpp
    test_lens_correction_cpu.cpp
    test_nv12_picture.cpp
    test_plane_turns.cpp
    test_air_recording.cpp
    test_scanout_halves.cpp
    test_wifi_scan_model.cpp
    test_fec.cpp
    test_linux_radio_slots.cpp
    test_linux_log_limit.cpp
    test_spectrum.cpp
    test_analog.cpp
    test_analog_search.cpp
    test_analog_statistics.cpp
    test_avatar_statistics.cpp
    test_iq_repair.cpp
    test_avatar.cpp
    test_avatar_finder.cpp
    analog_signal.cpp
    avatar_test_signal.cpp
    ${CC}/avi.cpp
    ${CC}/avi_segment_writer.cpp
    ${CC}/circular_buffer.cpp
    ${CC}/sd_frame_queue.cpp
    ${CC}/fec.cpp
    ${CC}/hx_mavlink_parser.cpp
    ${GS_SHARED}/core/transport_kind.cpp
    ${GS_SHARED}/gs_openipc_config.cpp
    ${GS_SHARED}/gs_playback_manager.cpp
    ${GS_SHARED}/gs_mp4_playback.cpp
    ${GS_SHARED}/gs_compositor_pacer.cpp
    ${GS_SHARED}/gs_video_layout_shared.cpp
    ${GS_SHARED}/gs_vr_canvas.cpp
    ${GS_SHARED}/gs_lens_correction_cpu.cpp
    ${GS_SHARED}/gs_lens_correction_shared.cpp
    ${GS_SHARED}/gs_nv12_picture.cpp
    ${GS_SHARED}/gs_yuv_picture.cpp
    ${GS_SHARED}/gs_wifi_scan_model.cpp
    ${GS_SHARED}/gs_analog_decoder.cpp
    ${GS_SHARED}/gs_analog_enlarger.cpp
    ${GS_SHARED}/gs_analog_painter.cpp
    ${GS_SHARED}/gs_analog_radio.cpp
    ${GS_SHARED}/gs_analog_search.cpp
    ${GS_SHARED}/gs_analog_statistics.cpp
    ${GS_SHARED}/gs_latency_trace.cpp
    ${GS_SHARED}/gs_picture_spacer.cpp
    ${GS_SHARED}/gs_avatar_settings.cpp
    ${GS_SHARED}/gs_avatar_statistics.cpp
    ${GS_SHARED}/gs_spectrum_dsp.cpp
    ${GS_SHARED}/gs_spectrum_model.cpp
    ${GS_SHARED}/gs_spectrum_still.cpp
    ${GS_SHARED}/gs_spectrum_sweep.cpp
    ${CC}/wifi_channels.cpp
    ${GS_OPENIPC}/cpp/openipc_wfb_frame.cpp
    ${GS_OPENIPC}/cpp/openipc_access_unit.cpp
    ${GS_OPENIPC}/cpp/openipc_h265_repair.cpp
    ${GS_OPENIPC}/cpp/openipc_sps.cpp
    ${GS_OPENIPC}/cpp/openipc_telemetry.cpp
    ${GS_OPENIPC}/cpp/openipc_mp4_recorder.cpp
    ${GS_OPENIPC}/cpp/openipc_fmp4_reader.cpp
    ${GS_OPENIPC}/cpp/openipc_tunnel_tcp.cpp
    ${GS_OPENIPC}/cpp/openipc_camera_control.cpp
    ${GS_SHARED}/core/menu_keyboard.cpp
    ${REPO_ROOT}/gs/src/gs_linux_radio_slots.cpp
    ${REPO_ROOT}/gs/src/gs_linux_log_limit.cpp
    ${REPO_ROOT}/gs/src/gs_linux_log_writer.cpp
    ${GS_ROOT}/avatar/avatar_beacon.cpp
    ${GS_ROOT}/avatar/avatar_beacon_reader.cpp
    ${GS_ROOT}/avatar/avatar_decoder.cpp
    ${GS_ROOT}/avatar/avatar_fft.cpp
    ${GS_ROOT}/avatar/avatar_finder.cpp
    ${GS_ROOT}/avatar/avatar_half.cpp
    ${GS_ROOT}/avatar/avatar_ldpc.cpp
    ${GS_ROOT}/avatar/avatar_link.cpp
    ${GS_ROOT}/avatar/avatar_receiver.cpp
    ${GS_ROOT}/avatar/avatar_signal.cpp
    ${GS_ROOT}/avatar/avatar_stream.cpp
    ${GS_ROOT}/avatar/avatar_unfolder.cpp
    ${GS_ROOT}/fmt/format.cc
)

# Third-party headers: fmt (Log.h includes "fmt/format.h" relative to components_gs) and
# minimp4 from the PixelPilot submodule, as in the app build. imgui.h is only for its types. SYSTEM keeps their warnings
# out of the test output.
target_include_directories(gs_unit_tests SYSTEM PRIVATE ${GS_ROOT} ${GS_ROOT}/imgui ${PIXELPILOT_NATIVE})
target_include_directories(gs_unit_tests PRIVATE ${REPO_ROOT}/gs/src ${GS_ROOT}/avatar)
set_source_files_properties(${GS_ROOT}/fmt/format.cc PROPERTIES COMPILE_OPTIONS "-w")
# The signal generator and the decoder work on millions of samples a second.
set_source_files_properties(analog_signal.cpp ${GS_SHARED}/gs_analog_decoder.cpp PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(
    test_avatar.cpp
    avatar_test_signal.cpp
    ${GS_ROOT}/avatar/avatar_beacon.cpp
    ${GS_ROOT}/avatar/avatar_beacon_reader.cpp
    ${GS_ROOT}/avatar/avatar_decoder.cpp
    ${GS_ROOT}/avatar/avatar_fft.cpp
    ${GS_ROOT}/avatar/avatar_ldpc.cpp
    ${GS_ROOT}/avatar/avatar_unfolder.cpp
    PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(test_iq_repair.cpp PROPERTIES INCLUDE_DIRECTORIES "${GS_ROOT}/android_shared/cpp")
# The OpenIPC, spectrum and analog transport kinds exist only in builds with them, as in the app.
set_source_files_properties(${GS_SHARED}/core/transport_kind.cpp PROPERTIES COMPILE_DEFINITIONS "GS_ENABLE_OPENIPC;GS_ENABLE_SPECTRUM;GS_ENABLE_ANALOG;GS_ENABLE_AVATAR")
