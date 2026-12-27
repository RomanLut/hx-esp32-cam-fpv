#include "gs_runtime_core.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "Log.h"
#include "frame_packets_debug.h"
#include "gs_lens_correction_shared.h"
#include "gs_openipc_config.h"
#include "gs_runtime_config.h"
#include "gs_shared_runtime.h"
#include "gs_runtime_state.h"

GsRuntimeCore::GsRuntimeCore(uint16_t gs_device_id_value,
                             TGroundstationConfig& groundstation_config_ref,
                             Ground2Air_Config_Packet& config_packet_ref)
    : gs_device_id(gs_device_id_value),
      config_packet(config_packet_ref),
      groundstation_config(groundstation_config_ref)
{
    init_crc8_table();
    init_fec();
    tx_fec = fec_new(2, 3);

    FecBlockDecoder::Descriptor decoder_descriptor = {};
    decoder_descriptor.coding_k = FEC_K;
    decoder_descriptor.coding_n = 8;
    decoder_descriptor.mtu = AIR2GROUND_MAX_MTU;
    decoder_descriptor.reset_duration = std::chrono::milliseconds(0);
    decoder_descriptor.restart_backjump_blocks = 64;
    decoder_descriptor.max_block_queue_size = 3;
    decoder_descriptor.duplicate_window = 100;
    decoder_descriptor.interface_count = 1;
    rx_decoder_k = decoder_descriptor.coding_k;
    rx_decoder_n = decoder_descriptor.coding_n;
    rx_decoder_mtu = decoder_descriptor.mtu;
    rx_decoder.init(decoder_descriptor);

    FecBlockDecoder::Callbacks callbacks = {};
    callbacks.on_packet_received = [this](uint32_t block_index, uint32_t packet_index, const uint8_t* packet_data, bool old)
    {
        g_framePacketsDebug.onPacketReceived(block_index, packet_index, packet_data, old);
    };
    callbacks.on_packet_restored = [this](uint32_t block_index, uint32_t packet_index, const uint8_t* packet_data)
    {
        g_framePacketsDebug.onPacketRestored(block_index, packet_index, packet_data);
    };
    rx_decoder.setCallbacks(std::move(callbacks));
    resetState(gs_device_id_value);
}

GsRuntimeCore::~GsRuntimeCore()
{
    if (tx_fec)
    {
        fec_free(tx_fec);
        tx_fec = nullptr;
    }
}

//===================================================================================
//===================================================================================
// Keeps a copy of a complete picture.
void LastPicture::set(const std::vector<uint8_t>& jpeg, uint32_t frame_id)
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_jpeg = jpeg;
    m_frame_id = frame_id;
}

//===================================================================================
//===================================================================================
// Forgets the picture: another mode begins.
void LastPicture::clear()
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_jpeg.clear();
}

//===================================================================================
//===================================================================================
// The picture in a buffer as the JPEG decoders take it.
gs::core::VideoFrameAssembler::FrameBufferPtr LastPicture::get(uint32_t& frame_id) const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (m_jpeg.empty())
    {
        return nullptr;
    }
    auto buffer = std::make_shared<gs::core::VideoFrameAssembler::FrameBuffer>();
    buffer->data = m_jpeg;
    frame_id = m_frame_id;
    return buffer;
}

void GsRuntimeCore::resetState(uint16_t gs_device_id_value, bool clear_apfpv_state)
{
    gs_device_id = gs_device_id_value;
    assembler = gs::core::VideoFrameAssembler();
    rx_decoder.reset(Clock::now());
    rx_decoder_k = FEC_K;
    rx_decoder_n = 8;
    rx_decoder_mtu = AIR2GROUND_MAX_MTU;
    last_event_kind = gs::core::SessionEventKind::Ignore;
    last_completed_frame.clear();
    next_tx_block_index = 1;
    tx_block_has_first_packet = false;
    tx_first_packet_payload.fill(0);
    raw_capture_packets_seen.store(0, std::memory_order_relaxed);
    transport_packets_seen = 0;
    transport_packets_passed_filter = 0;
    transport_packets_filtered = 0;
    decoded_packets_seen = 0;
    last_decoded_type = 0;
    last_decoded_size = 0;
    last_decoded_air = 0;
    last_decoded_gs = 0;
    last_transport_block = 0;
    last_transport_packet_index = 0;
    last_transport_payload_size = 0;
    last_transport_from = 0;
    last_transport_to = 0;
    last_video_frame_index = 0;
    last_video_part_index = 0;
    last_video_last_part = 0;
    last_video_payload_size = 0;
    last_packet_tp = Clock::now();
    g_framePacketsDebug.off();
    last_ground_stats = {};
    gs_stats = {};
    last_gs_stats = {};
    restored_transport_packets = 0;
    restored_video_parts = 0;
    data_size_stats = {};
    last_periodic_stats_tp = Clock::now();
    last_data_rate_sample_tp = Clock::now();
    last_udp_packets_sample = 0;
    exit_requested = false;
    osd_font_reload_pending = false;
    if (clear_apfpv_state)
    {
        clearApfpvCameraRuntimeState();
    }
    setLinkState(LinkState::None);
}

//===================================================================================
//===================================================================================
// Resets pairing state and optionally excludes one Air ID from the next connection.
void GsRuntimeCore::resetPairing(gs::core::ITransport& transport,
                                 Clock::time_point now,
                                 uint16_t ignored_air_device_id)
{
    session.resetPairing(gs_device_id, transport, now, ignored_air_device_id);
    transport.getPacketFilter().set_packet_filtering(0, 0);
}

//===================================================================================
//===================================================================================
// Resets runtime transport/session state after a transport switch or explicit session reset.
void GsRuntimeCore::resetTransportRuntime(gs::core::ITransport& transport, Clock::time_point now)
{
    resetState(gs_device_id);
    resetPairing(transport, now);
}

//===================================================================================
//===================================================================================
// Resets transport/session runtime while preserving the current APFPV camera runtime snapshot.
void GsRuntimeCore::resetTransportRuntimePreserveApfpvState(gs::core::ITransport& transport, Clock::time_point now)
{
    resetState(gs_device_id, false);
    resetPairing(transport, now);
}

//===================================================================================
//===================================================================================
// Marks the current OSD font selection for lazy reload on the render thread.
void pendingOsdFontReload()
{
    s_runtimeCore.osd_font_reload_pending = true;
}

//===================================================================================
//===================================================================================
// Resolves the selected OSD font name; the caller applies it (no GL texture creation and
// no flight OSD change on this thread).
// esp32 air units carry the font choice in their own config (CRC of the name), so each
// air unit keeps its font. An OpenIPC camera has no air config: its OSD settings, font
// and lens profile are stored in the GS settings per camera ([openipc_camera_link_<id>]
// in WFB-ng mode, [openipc_camera_ap_<bssid>] in APFPV mode), the font falling back to
// the GS font ([gs] osd_font). The camera's OSD settings and lens profile are loaded
// here too, so they follow the same camera changes as its font.
std::optional<std::string> processPendingOsdFontReload(const Ground2Air_Config_Packet& config)
{
    // The mode is checked here, after a switch completed: a transport's activate() runs
    // before the manager reports the new kind.
    const gs::core::TransportKind kind = currentTransportKind();
    const bool openipc = gs::core::isOpenIpcTransportKind(kind);
    if (!s_runtimeCore.osd_font_reload_pending && kind == s_runtimeCore.osd_font_kind)
    {
        return std::nullopt;
    }
    s_runtimeCore.osd_font_reload_pending = false;
    s_runtimeCore.osd_font_kind = kind;
    const std::vector<std::string>& font_names = s_OSDFontStorage->osdFontsList();
    if (kind == gs::core::TransportKind::Avatar)
    {
        // An Avatar VTX has no settings here either: the font of the GS.
        const std::string selected = s_flightOSD.selectedFontName();
        const bool known = std::find(font_names.begin(), font_names.end(), selected) != font_names.end();
        return known ? selected : s_flightOSD.defaultFontName();
    }
    if (openipc)
    {
        const std::string camera_key = s_openipcControl != nullptr ? s_openipcControl->openIpcCameraKey() : std::string();
        if (s_openipcControl != nullptr)
        {
            s_settingsStorage.loadOpenIpcCameraSettings(camera_key);
            s_openipcControl->applyOpenIpcOsdConfig();
            gs::lens::applyConfigToState(s_openipcConfig.lens_correction, s_lensCorrectionState);
        }
        std::string selected = s_settingsStorage.openIpcOsdFont(camera_key);
        if (selected.empty())
        {
            selected = s_flightOSD.selectedFontName();
        }
        const bool known = std::find(font_names.begin(), font_names.end(), selected) != font_names.end();
        return known ? selected : s_flightOSD.defaultFontName();
    }
    const std::optional<std::string> font_name =
        s_flightOSD.findFontNameByCrc(font_names, config.misc.osdFontCRC32);
    return font_name.has_value() ? *font_name : s_flightOSD.defaultFontName();
}
