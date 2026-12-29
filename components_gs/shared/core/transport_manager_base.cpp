#include "core/transport_manager_base.h"

#include "gs_camera_rate.h"
#include "gs_recordings_storage.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_state.h"
#include "gs_shared_runtime.h"
#include "wifi_channels.h"

namespace
{

constexpr int kSearchInitialDwellMs = 300;
constexpr int kSearchEspPacketExtensionMs = 1500;
constexpr int kSearchResultDisplayOffsetMs = 1000;

//===================================================================================
//===================================================================================
// Advances the configured Wi-Fi channel to the next allowed value and applies it immediately.
void advanceSearchWifiChannel(Ground2Air_Config_Packet& config,
                              gs::core::ITransport& transport,
                              Clock::time_point& search_tp)
{
    auto& gs_config = s_groundstation_config;

    gs_config.wifi_channel = getBandAwareWifiChannel(gs_config.wifi_channel, gs_config.wifiBand);
    int channel_index = getWifiChannelIndex(gs_config.wifi_channel);

    for (int i = 0; i < WIFI_CHANNELS_COUNT; i++)
    {
        channel_index++;
        if (channel_index >= WIFI_CHANNELS_COUNT)
        {
            channel_index = 0;
        }

        const int next_channel = WIFI_CHANNELS_BY_INDEX[channel_index];
        if (isWifiChannelAllowedByBand(next_channel, gs_config.wifiBand))
        {
            gs_config.wifi_channel = next_channel;
            break;
        }
    }

    applyWifiChannelInstantToSession(config, transport);
    // Start the dwell only after synchronous radio reconfiguration completes. Starting
    // before the channel switch shortens the actual receive window on slower adapters.
    search_tp = Clock::now();
}

}

namespace gs::core
{

//===================================================================================
//===================================================================================
// Returns the user-facing label for the selected transport mode.
const char* TransportManagerBase::transportModeLabel(TransportKind kind)
{
    switch (kind)
    {
    case TransportKind::RawBroadcast:
        return "ESP32 RAW Broadcast";

    case TransportKind::APFPV:
        return "ESP32 APFPV";

    case TransportKind::TestTransport:
        return "Test";

    case TransportKind::WifiChannelScan:
        return "Wifi Channel Scan";

    case TransportKind::OpenIpcWfb:
        return "OpenIPC WFB-ng";

    case TransportKind::OpenIpcApfpv:
        return "OpenIPC APFPV";

    case TransportKind::Spectrum:
        return "Spectrum";

    case TransportKind::Analog:
        return "Analog";

    case TransportKind::Avatar:
        return "Walksnail Avatar";

    case TransportKind::Count:
        break;
    }

    return "ESP32 RAW Broadcast";
}

//===================================================================================
//===================================================================================
// Reports whether the selected transport kind uses Wi-Fi channel search.
bool TransportManagerBase::transportKindUsesChannelSearch(TransportKind kind)
{
    return kind == TransportKind::RawBroadcast;
}

//===================================================================================
//===================================================================================
// Initializes the requested transport and caches descriptors for future switches.
bool TransportManagerBase::init(TransportKind initial_kind,
                                const RXDescriptor& rx_descriptor,
                                const TXDescriptor& tx_descriptor)
{
    m_rx_descriptor = rx_descriptor;
    m_tx_descriptor = tx_descriptor;
    m_descriptors_ready = true;
    return switchTransport(initial_kind);
}

//===================================================================================
//===================================================================================
// Switches the active transport implementation and initializes it once with cached descriptors.
bool TransportManagerBase::switchTransport(TransportKind kind)
{
    ITransport& transport = resolveTransport(kind);
    if (m_active_transport == &transport)
    {
        // Selecting the already-active mode is a logical no-op. Re-activating RAW
        // tears down pcap and reapplies the same Realtek monitor channel, which can
        // wedge reception when the Search menu only intends to reset pairing state.
        return true;
    }

    const bool switching_transport = m_active_transport != nullptr && m_active_transport != &transport;
    if (m_active_transport != nullptr && m_active_transport != &transport)
    {
        m_active_transport->deactivate();
    }
    if (switching_transport)
    {
        // The old mode has stopped and the new one has not started: neither can set it at the same time.
        gs::display::setCameraRate(0.0);
        // A recording ends with its mode. The recorders of some modes have done that already.
        if (s_recordingsStorage != nullptr)
        {
            s_recordingsStorage->stopRecording("mode_ends");
        }
        if (!prepareTransportSwitch(m_active_kind, kind))
        {
            // A platform may defer destination initialization to a scheduled process
            // restart. Keep the deactivated source object valid until that restart runs.
            m_active_kind = kind;
            return true;
        }

        // Linux transport switches can leave backend-specific device state behind, especially
        // when the same Wi-Fi adapter changes mode between managed APFPV and monitor raw-broadcast.
        // Reinitializing the destination transport on every real switch matches a fresh process
        // startup more closely than reusing partially stale backend state.
        setTransportInitialized(kind, false);
    }
    if (!isTransportInitialized(kind) && m_descriptors_ready && !transport.init(m_rx_descriptor, m_tx_descriptor))
    {
        return false;
    }

    setTransportInitialized(kind, true);
    transport.activate();
    m_active_transport = &transport;
    m_active_kind = kind;
    s_transport = m_active_transport;
    return true;
}

//===================================================================================
//===================================================================================
// Allows platform managers to recover device state and optionally defer destination initialization.
bool TransportManagerBase::prepareTransportSwitch(TransportKind /* from */, TransportKind /* to */)
{
    return true;
}

//===================================================================================
//===================================================================================
// Returns the currently active transport kind.
TransportKind TransportManagerBase::activeKind() const
{
    return m_active_kind;
}

//===================================================================================
//===================================================================================
// Starts the active transport's search-or-connect lifecycle.
void TransportManagerBase::beginSearchOrConnect(Ground2Air_Config_Packet& config,
                                                Clock::time_point& search_tp,
                                                bool& search_done)
{
    search_done = false;

    if (m_active_transport != nullptr && m_active_transport->supportsMenuSearchOrConnect())
    {
        m_active_transport->beginMenuSearchOrConnect();
        search_tp = Clock::now();
        return;
    }

    if (m_active_transport != nullptr && m_active_transport->usesChannelSearch())
    {
        const uint16_t active_air_device_id = s_runtimeCore.session.connectedAirDeviceId();
        // Search must dwell on the configured channel first without rewriting the
        // already-active radio channel. Some Realtek monitor drivers wedge reception
        // when the same channel is redundantly applied through iwconfig. The active Air
        // is excluded so its config packets cannot immediately terminate this search.
        s_groundstation_config.wifi_channel = getBandAwareWifiChannel(
            s_groundstation_config.wifi_channel,
            s_groundstation_config.wifiBand);
        applyWifiChannelToSession(config);
        search_tp = Clock::now();
        m_search_channel_dwell_extended = false;
        performAirUnpair(s_groundstation_config.deviceId, *m_active_transport, active_air_device_id);
        m_search_channel_candidate_packet_baseline =
            s_runtimeCore.session.searchCandidatePacketCount();
        return;
    }

    search_tp = Clock::now();
    search_done = isConnected();
}

//===================================================================================
//===================================================================================
// Advances the active transport's search-or-connect lifecycle.
void TransportManagerBase::advanceSearchOrConnect(Ground2Air_Config_Packet& config,
                                                  Clock::time_point& search_tp,
                                                  bool& search_done)
{
    if (m_active_transport != nullptr && m_active_transport->supportsMenuSearchOrConnect())
    {
        search_done = m_active_transport->advanceMenuSearchOrConnect();
        return;
    }

    if (m_active_transport == nullptr || !m_active_transport->usesChannelSearch())
    {
        search_done = isConnected();
        return;
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - search_tp).count();
    if (!m_search_channel_dwell_extended &&
        elapsed_ms <= kSearchInitialDwellMs &&
        s_runtimeCore.session.searchCandidatePacketCount() !=
            m_search_channel_candidate_packet_baseline)
    {
        // A decoded packet from a non-excluded camera was observed during the fast
        // scan window. Keep this channel long enough for pairing/config traffic.
        m_search_channel_dwell_extended = true;
    }

    const int dwell_ms = kSearchInitialDwellMs +
                         (m_search_channel_dwell_extended ? kSearchEspPacketExtensionMs : 0);
    if (elapsed_ms <= dwell_ms)
    {
        return;
    }

    if (search_done)
    {
        return;
    }

    // Only an accepted pairing proves that the current channel contains a search result.
    if (isConnected())
    {
        search_done = true;
        search_tp = Clock::now() + std::chrono::milliseconds(kSearchResultDisplayOffsetMs);
        s_settingsStorage.saveGroundStationConfig();
        return;
    }

    advanceSearchWifiChannel(config, *m_active_transport, search_tp);
    m_search_channel_candidate_packet_baseline =
        s_runtimeCore.session.searchCandidatePacketCount();
    m_search_channel_dwell_extended = false;
}

//===================================================================================
//===================================================================================
// Cancels any active search-or-connect lifecycle.
void TransportManagerBase::cancelSearchOrConnect()
{
    if (m_active_transport != nullptr && m_active_transport->supportsMenuSearchOrConnect())
    {
        m_active_transport->cancelMenuSearchOrConnect();
    }
    else if (m_active_transport != nullptr && m_active_transport->usesChannelSearch())
    {
        s_runtimeCore.session.clearPairingAirDeviceExclusion();
    }
}

//===================================================================================
//===================================================================================
// Reports whether the runtime session is connected to an air device.
bool TransportManagerBase::isConnected() const
{
    return s_runtimeCore.session.connectedAirDeviceId() != 0;
}

//===================================================================================
//===================================================================================
// Returns the currently active transport implementation.
ITransport& TransportManagerBase::activeTransport()
{
    return *m_active_transport;
}

//===================================================================================
//===================================================================================
// Returns the currently active transport implementation.
const ITransport& TransportManagerBase::activeTransport() const
{
    return *m_active_transport;
}

}
