#include "gs_runtime_sync.h"

#include <algorithm>
#include <cmath>

#include "core/transport_kind.h"
#include "frame_packets_debug.h"
#include "gs_analog_sample_recorder.h"
#include "gs_analog_statistics.h"
#include "gs_avatar_statistics.h"
#include "gs_camera_rate.h"
#include "gs_openipc_config.h"
#include "gs_recordings_storage.h"
#include "gs_runtime_input.h"
#include "gs_runtime_platform_services.h"
#include "gs_runtime_state.h"
#include "gs_video_stabilization_shared.h"

//===================================================================================
//===================================================================================
// Shows measured loopback payload and complete received frames on both GS platforms.
// Linux normally counts decoder outputs, which can fall behind the receiver.
void populateTestOverlayState(const GSStats& stats, gs::imgui::TopOverlayData& input)
{
    input.video_fps = stats.receivedCompletedFrames + stats.restoredCompletedFrames;
    input.throughput_mbps = stats.loopbackJpegBytes * 8.0f / 1'000'000.0f;
    input.video_received_packet_count = stats.inUniquePacketCounter;
    input.video_last_packet_index = stats.lastPacketIndex;
    input.video_fec_k = input.config.dataChannel.fec_codec_k;
    input.video_fec_n = input.config.dataChannel.fec_codec_n;
}

//===================================================================================
//===================================================================================
// Populates session-owned overlay warnings identically for every GS renderer.
void populateSessionOverlayState(gs::core::GsSessionCore& session,
                                 Clock::time_point now,
                                 gs::imgui::TopOverlayData& overlay_input)
{
    overlay_input.rc_period_warning = session.shouldShowRCWarning(now);
    overlay_input.spectator = session.shouldShowSpectator(now);
}

//===================================================================================
//===================================================================================
// Collects the shared Android/runtime UI snapshot and platform-independent overlay data.
RuntimeSyncState collectRuntimeSyncState(GsRuntimeCore& core,
                                         const RuntimeSyncParams& params,
                                         gs::imgui::TopOverlayData& overlay_input)
{
    RuntimeSyncState state;
    const Clock::time_point now = Clock::now();
    const bool air_stats_valid = isAirStatsFresh(now);
    AirStats display_air_stats = core.session.copyLastAirStats();
    if (!air_stats_valid)
    {
        display_air_stats.rssiDbm = 0;
        display_air_stats.noiseFloorDbm = 0;
    }
    if (now - core.last_data_rate_sample_tp >= std::chrono::milliseconds(100))
    {
        core.data_size_stats.add(core.session.consumeDataRateSample());
        core.last_data_rate_sample_tp = now;
    }

    // Accumulate decode and upload stats every call so the 1-second snapshot
    // reflects the full window instead of only the last frame's slice.
    if (params.decode_stats.decoded_count > 0)
    {
        core.acc_decode_count += params.decode_stats.decoded_count;
        core.acc_decode_total_ms += params.decode_stats.decoded_total_ms;
        core.acc_decode_min_ms = std::min(core.acc_decode_min_ms, params.decode_stats.decoded_min_ms);
        core.acc_decode_max_ms = std::max(core.acc_decode_max_ms, params.decode_stats.decoded_max_ms);
    }
    if (params.renderer_stats.upload_count > 0)
    {
        core.acc_upload_count += params.renderer_stats.upload_count;
        core.acc_upload_total_ms += params.renderer_stats.upload_total_ms;
        core.acc_upload_min_ms = std::min(core.acc_upload_min_ms, params.renderer_stats.upload_min_ms);
        core.acc_upload_max_ms = std::max(core.acc_upload_max_ms, params.renderer_stats.upload_max_ms);
    }
    if (params.renderer_stats.swap_count > 0)
    {
        core.acc_gpu_wait_last_ms = params.renderer_stats.gpu_wait_last_ms;
        core.acc_gpu_wait_max_ms = std::max(core.acc_gpu_wait_max_ms, params.renderer_stats.gpu_wait_max_ms);
    }

    if (now - core.last_periodic_stats_tp >= std::chrono::milliseconds(1000))
    {
        const gs::core::LinkStatusSnapshot link_status = core.session.consumeLinkStatus(now);
        const gs::core::PeriodicStatsSnapshot periodic_stats = core.session.consumePeriodicStats();
        core.last_throughput_mbps = static_cast<float>(periodic_stats.total_data) * 8.0f / (1024.0f * 1024.0f);
        core.gs_stats.outPacketCounter = static_cast<uint16_t>(periodic_stats.sent_count);
        core.gs_stats.pingMinMS = link_status.ping_min_ms;
        core.gs_stats.pingMaxMS = link_status.ping_max_ms;
        const int8_t gs_rssi0 = air_stats_valid ? core.gs_stats.rssiDbm[0] : 0;
        const int8_t gs_rssi1 = air_stats_valid ? core.gs_stats.rssiDbm[1] : 0;
        const int8_t gs_noise_floor = air_stats_valid ? core.gs_stats.noiseFloorDbm : 0;
        core.gs_stats.rssiDbm[0] = gs_rssi0;
        core.gs_stats.rssiDbm[1] = gs_rssi1;
        core.gs_stats.noiseFloorDbm = gs_noise_floor;

        const gs::core::VideoFrameAssembler::Stats assembler_stats = core.assembler.consumeStats();
        const gs::stabilization::StabilizationStats stabilization_stats =
            gs::stabilization::consumeStats();
        core.gs_stats.brokenFrames = static_cast<uint8_t>(std::min<uint32_t>(params.decode_stats.broken_frames, 255));
        core.gs_stats.receivedCompletedFrames = periodic_stats.received_completed_frames;
        core.gs_stats.restoredCompletedFrames = periodic_stats.restored_completed_frames;
        core.gs_stats.decodedJpegCount = static_cast<int>(core.acc_decode_count);
        core.gs_stats.decodedJpegTimeTotalMS = static_cast<int>(core.acc_decode_total_ms);
        core.gs_stats.decodedJpegTimeMinMS =
            static_cast<int>(core.acc_decode_count > 0 ? core.acc_decode_min_ms : 0);
        core.gs_stats.decodedJpegTimeMaxMS = static_cast<int>(core.acc_decode_max_ms);
        core.gs_stats.textureUploadCount = static_cast<int>(core.acc_upload_count);
        core.gs_stats.textureUploadTimeTotalMS = static_cast<int>(core.acc_upload_total_ms);
        core.gs_stats.textureUploadTimeMinMS =
            static_cast<int>(core.acc_upload_count > 0 ? core.acc_upload_min_ms : 0);
        core.gs_stats.textureUploadTimeMaxMS = static_cast<int>(core.acc_upload_max_ms);
        core.gs_stats.gpuWaitLastFrameMS = static_cast<int>(core.acc_gpu_wait_last_ms);
        core.gs_stats.gpuWaitMaxMS = static_cast<int>(core.acc_gpu_wait_max_ms);
        core.gs_stats.stabilizationCount = static_cast<int>(stabilization_stats.count);
        core.gs_stats.stabilizationFeaturesLastMS = static_cast<int>(stabilization_stats.feature_last_ms);
        core.gs_stats.stabilizationFeaturesMaxMS = static_cast<int>(stabilization_stats.feature_max_ms);
        core.gs_stats.stabilizationMotionLastMS = static_cast<int>(stabilization_stats.motion_last_ms);
        core.gs_stats.stabilizationMotionMaxMS = static_cast<int>(stabilization_stats.motion_max_ms);
        core.gs_stats.discardedFramesAssemblerPoolOverflow =
            static_cast<int>(assembler_stats.discarded_frames);
        core.gs_stats.discardedFramesDecoderInput =
            static_cast<int>(params.decode_stats.overwritten_pending_count);
        core.gs_stats.discardedFramesDecodedOutput =
            static_cast<int>(params.renderer_stats.discarded_pending_count);
        core.gs_stats.restoredTransportPackets = core.restored_transport_packets;
        core.gs_stats.restoredVideoParts = core.restored_video_parts;

        core.last_ground_stats = core.gs_stats;

        core.acc_decode_count = 0;
        core.acc_decode_total_ms = 0;
        core.acc_decode_min_ms = 9999;
        core.acc_decode_max_ms = 0;
        core.acc_upload_count = 0;
        core.acc_upload_total_ms = 0;
        core.acc_upload_min_ms = 9999;
        core.acc_upload_max_ms = 0;
        core.acc_gpu_wait_last_ms = 0;
        core.acc_gpu_wait_max_ms = 0;
        core.last_had_frame_loss = core.session.consumeLostFrameCount() != 0;
        GSStats next_stats = {};
        next_stats.statsPacketIndex = core.last_ground_stats.lastPacketIndex;
        next_stats.statsUniquePacketCounter = core.last_ground_stats.inUniquePacketCounter;
        next_stats.rssiDbm[0] = gs_rssi0;
        next_stats.rssiDbm[1] = gs_rssi1;
        next_stats.noiseFloorDbm = gs_noise_floor;
        core.gs_stats = next_stats;
        core.restored_transport_packets = 0;
        core.restored_video_parts = 0;
        core.last_periodic_stats_tp = now;
    }

    s_isOV5640 = air_stats_valid && display_air_stats.isOV5640 != 0;
    s_isOV3660 = air_stats_valid && display_air_stats.isOV3660 != 0;
    s_isEsp32 = air_stats_valid && display_air_stats.isEsp32 != 0;
    // captureFPS is 0 until the camera has told its sensor, and while it makes no pictures. The air unit does not fill
    // AirStats::resolution.
    if (air_stats_valid && core.session.gotConfigPacket() && display_air_stats.captureFPS != 0)
    {
        const int resolution = std::min(static_cast<int>(core.config_packet.camera.resolution), static_cast<int>(Resolution::COUNT) - 1);
        gs::display::setCameraRate(cameraModeFps(core.config_packet, getVModeTable(s_isEsp32)[resolution]));
    }
    s_isDual = params.is_dual;
    overlay_input.config = core.config_packet;
    overlay_input.air_stats_valid = air_stats_valid;
    overlay_input.air_rssi_dbm = air_stats_valid ? display_air_stats.rssiDbm : 0;
    overlay_input.air_temperature = air_stats_valid ? display_air_stats.temperature : -1;
    overlay_input.air_overheat = air_stats_valid && display_air_stats.overheatTrottling != 0;
    overlay_input.air_suspended = air_stats_valid && display_air_stats.suspended == 1;
    overlay_input.has_gs_stats = true;
    overlay_input.gs_rssi_dbm0 = air_stats_valid ? core.last_ground_stats.rssiDbm[0] : 0;
    overlay_input.gs_rssi_dbm1 = air_stats_valid ? core.last_ground_stats.rssiDbm[1] : 0;
    overlay_input.is_ov5640 = air_stats_valid && display_air_stats.isOV5640 != 0;
    overlay_input.is_ov3660 = air_stats_valid && display_air_stats.isOV3660 != 0;
    overlay_input.is_esp32 = air_stats_valid && display_air_stats.isEsp32 != 0;
    overlay_input.is_dual = params.is_dual;
    overlay_input.wifi_queue_percent = air_stats_valid ? display_air_stats.wifi_queue_max : -1;
    overlay_input.wifi_queue_alert = air_stats_valid && display_air_stats.wifi_ovf != 0;
    overlay_input.throughput_mbps = core.last_throughput_mbps;
    overlay_input.video_fps = core.last_ground_stats.receivedCompletedFrames +
        core.last_ground_stats.restoredCompletedFrames;
    overlay_input.video_fps_alert = core.last_had_frame_loss;
    populateSessionOverlayState(core.session, now, overlay_input);
    // Link-quality sampling needs one coherent cumulative source. GSStats is a
    // one-second display accumulator that is cleared at rollover, while the FEC
    // decoder owns the cumulative packet count and order index used by the gauge.
    const FecBlockDecoder::Stats decoder_stats = core.rx_decoder.getStats();
    overlay_input.video_received_packet_count = decoder_stats.unique_packet_count;
    overlay_input.video_last_packet_index = decoder_stats.last_packet_index;
    overlay_input.video_fec_k = core.rx_decoder_k;
    overlay_input.video_fec_n = core.rx_decoder_n;
    if (core.groundstation_config.transportKind == gs::core::TransportKind::TestTransport)
    {
        populateTestOverlayState(core.last_ground_stats, overlay_input);
    }
    overlay_input.gs_out_packet_rate = core.last_ground_stats.outPacketCounter;
    overlay_input.air_in_packet_rate = display_air_stats.inPacketRate;
    overlay_input.image_stabilization_enabled = s_imageStabilizationState.enabled;
    overlay_input.air_record = gs::runtime::airUnitControlsApply() && air_stats_valid && display_air_stats.air_record_state != 0;
    overlay_input.gs_record = s_recordingsStorage->isRecording();
    overlay_input.gs_record_alert = s_recordingsStorage->recordingAlert();
    overlay_input.test_record = gs::analog::sampleRecorder().isRecording();
    overlay_input.test_record_alert = gs::analog::sampleRecorder().alert();
    overlay_input.hq_dvr = air_stats_valid && display_air_stats.hq_dvr_mode != 0;
    overlay_input.gs_temp_celsius = s_RuntimePlatformServices != nullptr
        ? s_RuntimePlatformServices->getCpuTemperatureCelsius()
        : 0.0f;
    overlay_input.interference = shouldShowInterferenceChip(core.last_ground_stats);
    overlay_input.osd_font_error = params.osd_font_error;
    overlay_input.incompatible_firmware_time = Clock::time_point{};
    overlay_input.now = now;

    if (core.groundstation_config.stats)
    {
        state.frame_ui_state.overlay_stats_visible = true;
        const auto& frame_stats = core.session.frameStats();
        gs::stats::FullscreenStatsSnapshot stats_snapshot = {};
        stats_snapshot.fec_codec_n = core.config_packet.dataChannel.fec_codec_n;
        stats_snapshot.current_quality = air_stats_valid ? display_air_stats.curr_quality : -1;
        stats_snapshot.wifi_queue_max = air_stats_valid ? display_air_stats.wifi_queue_max : -1;
        stats_snapshot.cpu_temp_c = static_cast<int>(overlay_input.gs_temp_celsius + 0.5f);
        stats_snapshot.air_stats_valid = air_stats_valid;
        stats_snapshot.air_stats = display_air_stats;
        stats_snapshot.ground_stats = core.last_ground_stats;
        stats_snapshot.frame_stats = frame_stats.frame_stats;
        stats_snapshot.frame_parts_stats = frame_stats.frame_parts_stats;
        stats_snapshot.frame_time_stats = frame_stats.frame_time_stats;
        stats_snapshot.frame_quality_stats = frame_stats.frame_quality_stats;
        stats_snapshot.data_size_stats = core.data_size_stats;
        stats_snapshot.queue_usage_stats = frame_stats.queue_usage_stats;
        // The OpenIPC, Analog and Avatar modes have their own statistics; the esp32 ones stay unset there.
        if (gs::core::isOpenIpcTransportKind(core.groundstation_config.transportKind) && s_openipcControl != nullptr)
        {
            stats_snapshot.has_mode_stats = true;
            stats_snapshot.mode_stats = s_openipcControl->openIpcStats();
        }
        else if (core.groundstation_config.transportKind == gs::core::TransportKind::Analog)
        {
            stats_snapshot.has_mode_stats = true;
            stats_snapshot.mode_stats = gs::analog::statistics();
        }
        else if (core.groundstation_config.transportKind == gs::core::TransportKind::Avatar)
        {
            stats_snapshot.has_mode_stats = true;
            stats_snapshot.mode_stats = gs::avatar::statistics();
        }
        state.overlay_stats_snapshot = stats_snapshot;
    }
    state.frame_ui_state.menu_footer = params.build_info;
    state.frame_ui_state.screen_mode = core.groundstation_config.screenAspectRatio;
    state.frame_ui_state.vsync = core.groundstation_config.vsync;
    state.frame_ui_state.vr_mode = core.groundstation_config.vrMode;
    state.frame_ui_state.image_flip = core.groundstation_config.imageFlip;
    state.frame_ui_state.osd_flip = core.groundstation_config.osdFlip;
    state.frame_ui_state.screen_zoom = core.groundstation_config.screenZoom;
    state.frame_ui_state.vr_separation = core.groundstation_config.screenVrSeparation;
    state.build_info = params.build_info;
    state.osd_font_name = params.osd_font_name;
    return state;
}
