#include "openipc_wfb_transport.h"

#include <algorithm>
#include <cstdio>
#include <mutex>

#include "Log.h"
#include "gs_openipc_config.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_shared_runtime.h"
#include "openipc_telemetry.h"
#include "settings_storage.h"
#include "wifi_channels.h"

namespace gs::openipc
{

namespace
{

// Listening time per channel. OpenIPC cameras send video continuously (hundreds of
// frames per second), so a short dwell is enough. It starts once an adapter has applied
// the channel, and frames are tagged with the channel the adapter was on, so the retune
// time does not count against it.
constexpr auto kSearchDwell = std::chrono::milliseconds(450);
// A retune that has not completed by then (adapter gone or stuck) gives up the channel.
constexpr auto kSearchRetuneTimeout = std::chrono::seconds(3);
// A channel with frames of our link id is held this long for packets that authenticate
// with gs.key: before the camera's next session key announcement (about once per
// second) a GS that has not seen it yet cannot decrypt the data packets.
constexpr auto kSearchConfirm = std::chrono::milliseconds(1600);
constexpr uint64_t kSearchMinFrames = 5;

// One request to majestic, connection to last byte (a pipeline change takes a moment).
constexpr auto kCameraRequestTimeout = std::chrono::seconds(8);

std::mutex s_key_path_mutex;
WfbKeyFiles s_key_paths;

}

//===================================================================================
//===================================================================================
// Binds the transport to the shared raw-broadcast adapters.
OpenIpcWfbTransport::OpenIpcWfbTransport(AndroidRawBroadcastTransport& raw)
    : OpenIpcTransportBase(raw)
{
    m_tunnel_tcp = std::make_shared<TunnelTcpClient>(OpenIpcWfbLink::kGroundTunnelIp,
                                                     OpenIpcWfbLink::kCameraTunnelIp,
                                                     [this](const uint8_t* packet, size_t size)
                                                     {
                                                         return m_session.sendTunnelIp(packet, size);
                                                     });
    std::shared_ptr<TunnelTcpClient> tcp = m_tunnel_tcp;
    m_camera_control = std::make_unique<OpenIpcCameraControl>(
        OpenIpcCameraApi::Majestic,
        [tcp](uint16_t port,
              const std::string& request,
              std::string& reply,
              const std::atomic<bool>* cancel,
              std::string& error)
        {
            // An HTTP reply can end at its Content-Length; anything else at the close.
            return tcp->exchange(port,
                                 request,
                                 reply,
                                 kCameraRequestTimeout,
                                 cancel,
                                 port == OpenIpcCameraControl::kWebPort
                                     ? std::function<bool(const std::string&)>(&OpenIpcCameraControl::responseComplete)
                                     : std::function<bool(const std::string&)>(),
                                 error);
        });
}

//===================================================================================
//===================================================================================
// Detaches the session from the adapters (the base finalizes a recording and stops it).
OpenIpcWfbTransport::~OpenIpcWfbTransport()
{
    m_raw.setWfbFrameSink({});
}

//===================================================================================
//===================================================================================
// Set the platform's writable override and packaged key before activation.
void OpenIpcWfbTransport::setKeyPaths(WfbKeyFiles paths)
{
    std::lock_guard<std::mutex> lock(s_key_path_mutex);
    s_key_paths = std::move(paths);
}

//===================================================================================
//===================================================================================
// Report the active key without reading storage on every menu frame.
bool OpenIpcWfbTransport::usesCustomWfbKey() const
{
    return m_custom_key;
}

//===================================================================================
//===================================================================================
// Show the progress or result of the last key operation.
std::string OpenIpcWfbTransport::wfbKeyMessage() const
{
    return m_key_message;
}

//===================================================================================
//===================================================================================
// Start one USB scan or Android document request at a time.
void OpenIpcWfbTransport::importWfbKey()
{
    if (m_active && !m_key_input.valid())
    {
        m_key_message = "Looking for gs.key...";
        m_key_input = pickWfbKey();
    }
}

//===================================================================================
//===================================================================================
// Revert to the packaged key without interrupting an active recording.
void OpenIpcWfbTransport::restoreWfbKey()
{
    if (m_active && !m_key_input.valid())
    {
        applyKeyChange(isExternalRecording() ? "Stop recording first" : m_keys.restore());
    }
}

//===================================================================================
//===================================================================================
// Only the transport thread changes the key, even when the file picker runs elsewhere.
void OpenIpcWfbTransport::process()
{
    if (m_active && m_key_input.valid() &&
        m_key_input.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        auto input = m_key_input.get();
        if (input.error.empty())
        {
            input.error = isExternalRecording() ? "Stop recording first" : m_keys.install(input.bytes);
        }
        applyKeyChange(std::move(input.error));
    }
    OpenIpcTransportBase::process();
}

//===================================================================================
//===================================================================================
// Both WFB directions read their keys at construction. Rebuild the session on the
// current channel without closing the adapters or disturbing their USB permissions.
void OpenIpcWfbTransport::applyKeyChange(std::string error)
{
    if (!error.empty())
    {
        m_key_message = std::move(error);
        return;
    }
    if (m_searching)
    {
        cancelMenuSearchOrConnect();
    }
    m_camera_control->reset();
    startWfbSession();
    m_key_message = m_custom_key ? "Custom key saved" : "Default key active";
}

//===================================================================================
//===================================================================================
// Switches the adapters to wfb-ng frames on the OpenIPC channel and starts the session.
void OpenIpcWfbTransport::activate()
{
    {
        std::lock_guard<std::mutex> lock(s_key_path_mutex);
        m_keys = s_key_paths;
    }
    m_key_message.clear();
    sanitizeOpenIpcConfig(s_openipcConfig);
    m_raw.setInitialChannelOverride(s_openipcConfig.wifi_channel);
    m_raw.setChannelWidthMhz(s_openipcConfig.bandwidth_mhz);
    m_raw.setFrameMode(AndroidRawBroadcastTransport::FrameMode::OpenIpcWfb);
    m_raw.setWfbFrameSink([this](const AndroidRawBroadcastTransport::WfbFrame& frame)
    {
        m_session.enqueueFrame(frame.data,
                               frame.size,
                               frame.fcs_present,
                               frame.rssi_raw,
                               frame.snr,
                               frame.input_dbm,
                               frame.channel,
                               frame.adapter_index);
    });
    m_raw.activate();
    // Adapters still open from a previous OpenIPC activation keep running; retune them.
    m_raw.setChannel(s_openipcConfig.wifi_channel);
    startWfbSession();
    LOGI("OpenIPC WFB-ng mode active: channel {} width {} MHz link id {}",
         s_openipcConfig.wifi_channel,
         s_openipcConfig.bandwidth_mhz,
         s_openipcConfig.link_id);
}

//===================================================================================
//===================================================================================
// Open the selected key for both receive and transmit.
void OpenIpcWfbTransport::startWfbSession()
{
    m_custom_key = m_keys.usesCustomKey();
    // Frames are sent through the raw transport's TX adapter.
    activateSession(sessionConfig(), [this](const uint8_t* frame, size_t size)
    {
        return m_raw.sendRawFrame(frame, size);
    });
}

//===================================================================================
//===================================================================================
// Stops the session and hands the adapters back to the esp32 raw mode.
void OpenIpcWfbTransport::deactivate()
{
    m_key_input = {};
    beginDeactivate();
    // Stops the adapters (sticky, see the class comment) before the frame mode changes,
    // so no wfb-ng frame reaches the esp32 decoder and no esp32 packet the session.
    m_raw.deactivate();
    m_raw.setWfbFrameSink({});
    m_camera_control->reset();
    endDeactivate();
    m_raw.setFrameMode(AndroidRawBroadcastTransport::FrameMode::Esp32Raw);
    // The esp32 RAW mode's radio settings: its channel comes from the GS config again.
    m_raw.setInitialChannelOverride(0);
    m_raw.setChannelWidthMhz(20);
}

//===================================================================================
//===================================================================================
// Reapplies the OpenIPC channel.
bool OpenIpcWfbTransport::requestImmediateReconnect()
{
    m_raw.setChannel(s_openipcConfig.wifi_channel);
    return true;
}

//===================================================================================
//===================================================================================
// Starts a channel sweep that stops on the first channel carrying our link id.
void OpenIpcWfbTransport::beginMenuSearchOrConnect()
{
    if (!m_active)
    {
        return;
    }
    m_searching = true;
    m_search_steps = 0;
    m_search_foreign_channel = 0;
    m_search_result.clear();
    m_search_index = std::max(0, getWifiChannelIndex(s_openipcConfig.wifi_channel));
    // The current channel is tried first without retuning.
    m_search_tp = Clock::now();
    m_search_applied_tp = {};
    m_session.watchChannel(s_openipcConfig.wifi_channel);
    LOGI("OpenIPC channel search started at channel {}", s_openipcConfig.wifi_channel);
}

//===================================================================================
//===================================================================================
// Advances the sweep; returns true once it finished (found or every channel tried).
bool OpenIpcWfbTransport::advanceMenuSearchOrConnect()
{
    if (!m_searching)
    {
        return true;
    }
    const Clock::time_point now = Clock::now();
    const int channel = WIFI_CHANNELS_BY_INDEX[m_search_index];
    if (m_search_applied_tp == Clock::time_point{})
    {
        if (m_raw.isOnChannel(channel))
        {
            m_search_applied_tp = now;
        }
        else if (now - m_search_tp < kSearchRetuneTimeout)
        {
            return false;
        }
        else
        {
            LOGW("OpenIPC channel search: no adapter on channel {} after {} ms",
                 channel,
                 std::chrono::duration_cast<std::chrono::milliseconds>(now - m_search_tp).count());
            m_search_applied_tp = now - kSearchDwell;
        }
    }
    if (now - m_search_applied_tp < kSearchDwell)
    {
        return false;
    }
    const OpenIpcSession::ChannelStats stats = m_session.channelStats();
    if (stats.authenticated >= kSearchMinFrames)
    {
        m_searching = false;
        m_session.watchChannel(0);
        s_openipcConfig.wifi_channel = channel;
        s_settingsStorage.saveOpenIpcConfig();
        // Adapters that (re)start later open on the found channel, like a menu choice.
        m_raw.setInitialChannelOverride(channel);
        char text[64];
        std::snprintf(text, sizeof(text), "Found on channel %d", channel);
        m_search_result = text;
        LOGI("OpenIPC channel search: link found on channel {} ({} authenticated packets)",
             channel,
             stats.authenticated);
        return true;
    }
    if (stats.link_frames > 0 && now - m_search_applied_tp < kSearchConfirm)
    {
        // Our link id: wait for the session key before deciding.
        return false;
    }
    if (stats.wfb_frames >= kSearchMinFrames && m_search_foreign_channel == 0)
    {
        // wfb-ng traffic with another link id, or ours with another key: remember it
        // for the result.
        m_search_foreign_channel = channel;
    }
    m_search_steps++;
    if (m_search_steps >= WIFI_CHANNELS_COUNT)
    {
        m_searching = false;
        m_session.watchChannel(0);
        char text[96];
        if (m_search_foreign_channel != 0)
        {
            std::snprintf(text,
                          sizeof(text),
                          "Other wfb-ng link on channel %d (check link id/key)",
                          m_search_foreign_channel);
        }
        else
        {
            std::snprintf(text, sizeof(text), "No OpenIPC camera found");
        }
        m_search_result = text;
        m_raw.setChannel(s_openipcConfig.wifi_channel);
        LOGI("OpenIPC channel search finished: {}", m_search_result);
        return true;
    }
    m_search_index = (m_search_index + 1) % WIFI_CHANNELS_COUNT;
    tuneSearchChannel(now);
    return false;
}

//===================================================================================
//===================================================================================
// Aborts the sweep and returns to the configured channel.
void OpenIpcWfbTransport::cancelMenuSearchOrConnect()
{
    if (!m_searching)
    {
        return;
    }
    m_searching = false;
    m_session.watchChannel(0);
    m_search_result.clear();
    m_raw.setChannel(s_openipcConfig.wifi_channel);
}

//===================================================================================
//===================================================================================
// Channel currently listened to by the sweep.
int OpenIpcWfbTransport::searchChannel() const
{
    return WIFI_CHANNELS_BY_INDEX[m_search_index];
}

//===================================================================================
//===================================================================================
// Retunes to the sweep's current channel and restarts the dwell.
void OpenIpcWfbTransport::tuneSearchChannel(Clock::time_point now)
{
    m_raw.setChannel(WIFI_CHANNELS_BY_INDEX[m_search_index]);
    m_search_tp = now;
    m_search_applied_tp = {};
    // Frames are tagged with the channel the adapter was on: those still queued from
    // the previous channel, or received during the retune, do not count for this one.
    m_session.watchChannel(WIFI_CHANNELS_BY_INDEX[m_search_index]);
}

//===================================================================================
//===================================================================================
// Retunes the adapters (OpenIPC channel menu).
void OpenIpcWfbTransport::setChannel(int ch)
{
    m_raw.setChannel(ch);
}

//===================================================================================
//===================================================================================
// Sets the adapters' TX power (used for tunnel/adaptive-link frames).
void OpenIpcWfbTransport::setTxPower(const gs::core::TxPowers& powers)
{
    m_raw.setTxPower(powers);
}

//===================================================================================
//===================================================================================
// Best adapter RSSI of recent frames.
int OpenIpcWfbTransport::get_input_dBm() const
{
    return m_raw.get_input_dBm();
}

//===================================================================================
//===================================================================================
// Show key problems, search progress and missing adapters under the status chips.
std::string OpenIpcWfbTransport::getTransportMessage() const
{
    if (!m_active)
    {
        return {};
    }
    if (m_status.running && !m_status.link_ready)
    {
        return "OpenIPC: " + (m_status.link_error.empty() ? std::string("gs.key not loaded") : m_status.link_error);
    }
    char text[96];
    if (m_searching)
    {
        std::snprintf(text, sizeof(text), "Searching OpenIPC camera: channel %d", searchChannel());
        return text;
    }
    if (m_raw.activeUsbAdapterCount() == 0)
    {
        return "Connect a WiFi adapter";
    }
    return {};
}

//===================================================================================
//===================================================================================
// Pushes s_openipcConfig into the radio and the running session.
void OpenIpcWfbTransport::applyConfig()
{
    sanitizeOpenIpcConfig(s_openipcConfig);
    if (!m_active)
    {
        return;
    }
    m_raw.setInitialChannelOverride(s_openipcConfig.wifi_channel);
    m_raw.setChannelWidthMhz(s_openipcConfig.bandwidth_mhz);
    if (!m_searching)
    {
        m_raw.setChannel(s_openipcConfig.wifi_channel);
    }
    m_session.telemetry().setConfig(s_openipcConfig);
    // Another link id is another camera, with its own OSD font and camera settings.
    pendingOsdFontReload();
    if (s_openipcConfig.link_id != m_camera_link_id)
    {
        m_camera_link_id = s_openipcConfig.link_id;
        m_camera_control->reset();
    }
    const OpenIpcSession::Config config = sessionConfig();
    m_session.setFecAdaptationEnabled(config.fec_adaptation);
    m_session.setTxParams(config.tx);
}

//===================================================================================
//===================================================================================
// Builds the session settings from s_openipcConfig.
OpenIpcSession::Config OpenIpcWfbTransport::sessionConfig() const
{
    OpenIpcSession::Config config;
    config.key_path = m_keys.activePath();
    config.link_id = s_openipcConfig.link_id;
    config.fec_adaptation = s_openipcConfig.fec_adaptation;
    config.tx.mcs_index = static_cast<uint8_t>(s_openipcConfig.tx_mcs);
    config.tx.bandwidth_mhz = s_openipcConfig.bandwidth_mhz;
    config.tx.stbc = s_openipcConfig.tx_stbc;
    config.tx.ldpc = s_openipcConfig.tx_ldpc;
    std::shared_ptr<TunnelTcpClient> tcp = m_tunnel_tcp;
    config.tunnel_in = [tcp](const uint8_t* data, size_t size)
    {
        tcp->onTunnelPayload(data, size);
    };
    return config;
}

//===================================================================================
//===================================================================================
// Search progress line for the Search screen.
std::string OpenIpcWfbTransport::openIpcSearchProgress() const
{
    char text[64];
    std::snprintf(text, sizeof(text), "Searching: Channel %d...", searchChannel());
    return text;
}

//===================================================================================
//===================================================================================
// wfb-ng frames carry no MAC: the link id is the only camera identity on the air.
std::string OpenIpcWfbTransport::openIpcCameraKey() const
{
    return "link_" + std::to_string(s_openipcConfig.link_id);
}

//===================================================================================
//===================================================================================
// The wfb-ng camera's channel is set on the camera; the menu retunes the adapters.
bool OpenIpcWfbTransport::requestOpenIpcCameraChannel(int /* channel */)
{
    return false;
}

//===================================================================================
//===================================================================================
// Reads the camera's video settings, trying the passwords in order.
void OpenIpcWfbTransport::loadOpenIpcCameraSettings(const std::vector<std::string>& passwords)
{
    m_camera_link_id = s_openipcConfig.link_id;
    m_camera_control->load(passwords);
}

//===================================================================================
//===================================================================================
// Reads the camera's video settings with a password the user entered.
void OpenIpcWfbTransport::tryOpenIpcCameraPassword(const std::string& password)
{
    m_camera_control->tryPassword(password);
}

//===================================================================================
//===================================================================================
// Changes one of the camera's video settings.
void OpenIpcWfbTransport::applyOpenIpcCameraSetting(OpenIpcCameraSetting setting, const std::string& value)
{
    m_camera_control->apply(setting, value);
}

//===================================================================================
//===================================================================================
// Reads the camera's radio settings.
void OpenIpcWfbTransport::loadOpenIpcCameraRadio()
{
    m_camera_control->loadRadio();
}

//===================================================================================
//===================================================================================
// Restarts the camera.
void OpenIpcWfbTransport::restartOpenIpcCamera()
{
    m_camera_control->restart();
}

//===================================================================================
//===================================================================================
// State and values of the camera settings.
OpenIpcCameraSettings OpenIpcWfbTransport::openIpcCameraSettings() const
{
    return m_camera_control->settings();
}

//===================================================================================
//===================================================================================
// Short link status lines for the main menu and the Link page.
std::vector<std::string> OpenIpcWfbTransport::openIpcStatusLines() const
{
    std::vector<std::string> lines;
    if (!m_status.link_ready)
    {
        lines.push_back("Key: " + (m_status.link_error.empty() ? std::string("not loaded") : m_status.link_error));
    }
    lines.push_back(adapterStatusLine());
    return lines;
}

//===================================================================================
//===================================================================================
// Rows of the Statistics overlay: channel, link, adapters, video, the wfb-ng counters,
// the uplink and telemetry.
std::vector<OpenIpcStatsRow> OpenIpcWfbTransport::openIpcStatsRows() const
{
    std::vector<OpenIpcStatsRow> rows;
    const auto count = [](uint64_t value)
    {
        return std::to_string(value);
    };
    char text[64];
    if (m_searching)
    {
        std::snprintf(text, sizeof(text), "searching %d", searchChannel());
    }
    else
    {
        std::snprintf(text, sizeof(text), "%d, %d MHz", s_openipcConfig.wifi_channel, s_openipcConfig.bandwidth_mhz);
    }
    rows.push_back({"Channel", text});
    rows.push_back({"Link ID", count(s_openipcConfig.link_id)});
    rows.push_back({"Key",
                    m_status.link_ready ? std::string("loaded")
                                        : (m_status.link_error.empty() ? std::string("not loaded") : m_status.link_error)});
    rows.push_back({"Adapters", count(m_raw.activeUsbAdapterCount())});
    rows.push_back({"TX adapter", adapterDisplayName(s_groundstation_config.txInterface)});
    std::snprintf(text, sizeof(text), "%d dBm", m_raw.get_input_dBm());
    rows.push_back({"RSSI", text});
    appendVideoStatsRows(rows);
    rows.push_back({"Packets", count(m_status.link.video_packets)});
    // Data packets / all packets of a block, as the camera announced them (alink changes
    // them with the signal), and the packets it repaired. One row for both: the list
    // already fills the height of the screen.
    const OpenIpcWfbLink::Counters& link = m_status.link;
    const std::string block = link.video_fec_k > 0 ? count(link.video_fec_k) + "/" + count(link.video_fec_n) : "-";
    rows.push_back({"FEC", block + ", " + count(link.video_fec_recovered) + " fixed"});
    rows.push_back({"Lost", count(m_status.link.video_lost)});
    // Our link id, but not decryptable with gs.key (another camera, or before its key).
    rows.push_back({"Decrypt errors", count(m_status.link.video_decrypt_errors)});
    rows.push_back({"Uplink sent", count(m_status.link.tunnel_tx_packets)});
    // IP packets from the camera's wfb_tun (radio port 0x20).
    rows.push_back({"Tunnel RX", count(m_status.link.tunnel_rx_packets)});
    rows.push_back({"Uplink failed", count(m_status.link.tx_frames_failed)});
    rows.push_back({"Alink reports", count(m_status.alink_reports)});
    appendCameraTemperatureRow(rows);
    appendTelemetryStatsRows(rows);
    return rows;
}

//===================================================================================
//===================================================================================
// Shows each receiving USB adapter in slot order when both are connected.
std::vector<gs::imgui::ExternalLinkChip> OpenIpcWfbTransport::overlayChips() const
{
    std::vector<gs::imgui::ExternalLinkChip> chips;
    char text[64];
    const int channel = m_searching ? searchChannel() : s_openipcConfig.wifi_channel;
    std::snprintf(text, sizeof(text), "CH%d", channel);
    chips.push_back({text, false});
    if (m_raw.activeUsbAdapterCount() == 2)
    {
        const WfbAdapterRssi& signal = m_status.adapter_rssi;
        chips.push_back({signal.dualLabel(channel), signal.weak(channel)});
    }
    else if (const int rssi = m_raw.get_input_dBm(); rssi != 0)
    {
        std::snprintf(text, sizeof(text), "%ddBm", rssi);
        chips.push_back({text, rssi < -80});
    }
    appendVideoChips(chips);
    if (m_status.link.video_lost > 0 || m_status.link.video_fec_recovered > 0)
    {
        std::snprintf(text,
                      sizeof(text),
                      "FEC %llu/%llu",
                      static_cast<unsigned long long>(m_status.link.video_fec_recovered),
                      static_cast<unsigned long long>(m_status.link.video_lost));
        chips.push_back({text, false});
    }
    appendCameraTemperatureChips(chips);
    return chips;
}

}
