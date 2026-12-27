#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../../components/common/Clock.h"
#include "core/gs_session_core.h"
#include "core/stats_panel_shared.h"
#include "core/transport.h"
#include "core/video_frame_assembler.h"
#include "fec.h"
#include "fec_block_decoder.h"
#include "flight_osd.h"
#include "gs_runtime_osd_font_storage.h"
#include "gs_shared_state.h"
#include "gs_stats.h"
#include "packets.h"
#include "stats.h"

//===================================================================================
//===================================================================================
// The last complete JPEG picture received, to show it again after a playback. It is a copy, because the frame
// assembler has only a few buffers.
class LastPicture
{
public:
    void set(const std::vector<uint8_t>& jpeg, uint32_t frame_id);
    void clear();
    // Null if there is none.
    gs::core::VideoFrameAssembler::FrameBufferPtr get(uint32_t& frame_id) const;

private:
    mutable std::mutex m_mutex;
    std::vector<uint8_t> m_jpeg;
    uint32_t m_frame_id = 0;
};

struct GsRuntimeCore
{
    GsRuntimeCore(uint16_t gs_device_id_value,
                  TGroundstationConfig& groundstation_config_ref,
                  Ground2Air_Config_Packet& config_packet_ref);
    ~GsRuntimeCore();

    void resetState(uint16_t gs_device_id_value, bool clear_apfpv_state = true);
    void resetPairing(gs::core::ITransport& transport,
                      Clock::time_point now,
                      uint16_t ignored_air_device_id = 0);
    void resetTransportRuntime(gs::core::ITransport& transport, Clock::time_point now);
    void resetTransportRuntimePreserveApfpvState(gs::core::ITransport& transport, Clock::time_point now);

    uint16_t gs_device_id = 1;
    gs::core::GsSessionCore session;
    gs::core::VideoFrameAssembler assembler;
    FecBlockDecoder rx_decoder;
    uint8_t rx_decoder_k = FEC_K;
    uint8_t rx_decoder_n = 8;
    uint16_t rx_decoder_mtu = AIR2GROUND_MAX_MTU;
    Ground2Air_Config_Packet& config_packet;
    gs::core::SessionEventKind last_event_kind = gs::core::SessionEventKind::Ignore;
    std::vector<uint8_t> last_completed_frame;
    // Of the active mode. Survives a reconnect, unlike the rest.
    LastPicture last_picture;
    uint32_t next_tx_block_index = 1;
    fec_t* tx_fec = nullptr;
    bool tx_block_has_first_packet = false;
    std::array<uint8_t, GROUND2AIR_MAX_MTU> tx_first_packet_payload = {};
    std::atomic<uint64_t> raw_capture_packets_seen = {0};
    uint32_t transport_packets_seen = 0;
    uint32_t transport_packets_passed_filter = 0;
    uint32_t transport_packets_filtered = 0;
    uint32_t decoded_packets_seen = 0;
    uint32_t last_decoded_type = 0;
    uint32_t last_decoded_size = 0;
    uint32_t last_decoded_air = 0;
    uint32_t last_decoded_gs = 0;
    uint32_t last_transport_block = 0;
    uint32_t last_transport_packet_index = 0;
    uint32_t last_transport_payload_size = 0;
    uint32_t last_transport_from = 0;
    uint32_t last_transport_to = 0;
    uint32_t last_video_frame_index = 0;
    uint32_t last_video_part_index = 0;
    uint32_t last_video_last_part = 0;
    uint32_t last_video_payload_size = 0;
    Clock::time_point last_packet_tp = Clock::now();
    TGroundstationConfig& groundstation_config;
    GSStats last_ground_stats = {};
    GSStats gs_stats = {};
    GSStats last_gs_stats = {};
    int restored_transport_packets = 0;
    int restored_video_parts = 0;
    Stats data_size_stats = {};
    float last_throughput_mbps = 0.0f;

    // Decode and upload stats accumulated across every frame, flushed once per second.
    uint32_t acc_decode_count = 0;
    uint32_t acc_decode_total_ms = 0;
    uint32_t acc_decode_min_ms = 9999;
    uint32_t acc_decode_max_ms = 0;
    uint32_t acc_upload_count = 0;
    uint32_t acc_upload_total_ms = 0;
    uint32_t acc_upload_min_ms = 9999;
    uint32_t acc_upload_max_ms = 0;
    uint32_t acc_gpu_wait_last_ms = 0;
    uint32_t acc_gpu_wait_max_ms = 0;

    Clock::time_point last_periodic_stats_tp = Clock::now();
    Clock::time_point last_data_rate_sample_tp = Clock::now();
    uint64_t last_udp_packets_sample = 0;
    bool exit_requested = false;
    bool osd_font_reload_pending = false;
    // Whether the current OSD font was resolved for OpenIPC mode (GS setting per link
    // id) or for an esp32 mode (air config); a mode change resolves it again.
    gs::core::TransportKind osd_font_kind = gs::core::TransportKind::RawBroadcast;
    bool last_had_frame_loss = false;
};

void pendingOsdFontReload();
// Returns the font to show when a reload was requested or the mode changed, nullopt
// otherwise. The caller applies it on the thread that owns the flight OSD (Android:
// GsVideoRenderer::setFlightOsdFont).
std::optional<std::string> processPendingOsdFontReload(const Ground2Air_Config_Packet& config);

extern GsRuntimeCore s_runtimeCore;
