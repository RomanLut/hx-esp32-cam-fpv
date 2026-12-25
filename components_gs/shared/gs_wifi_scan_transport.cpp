#include "gs_wifi_scan_transport.h"

#include <chrono>
#include <utility>

#include "gs_asset_loader.h"
#include "Log.h"
#include "packets.h"
#include "gs_shared_state.h"
#include "gs_runtime_core.h"
#include "wifi_channels.h"

namespace
{

constexpr auto kDwell = std::chrono::milliseconds(300);
// How often to look whether the adapter has reached the requested channel.
constexpr auto kTuningPoll = std::chrono::milliseconds(10);

} // namespace

//===================================================================================
//===================================================================================
// Computes airtime_us from frame size and rate, clamps to 5 ms, and accumulates.
// rate_500kbps == 0 falls back to 6 Mbps (= 12 × 500 kb/s).
void GSWifiScanTransport::accumulateAirtime(uint32_t frame_bytes, uint32_t rate_500kbps)
{
    if (rate_500kbps == 0) { rate_500kbps = 12; }
    uint32_t airtime_us = (frame_bytes * 16 + rate_500kbps / 2) / rate_500kbps;
    if (airtime_us > 5000) { airtime_us = 5000; }
    m_airtimeUs.fetch_add(airtime_us, std::memory_order_relaxed);
}

//===================================================================================
//===================================================================================
int GSWifiScanTransport::consumeReceivedPacketCount()
{
    return static_cast<int>(m_airtimeUs.exchange(0, std::memory_order_relaxed));
}

//===================================================================================
//===================================================================================
// Returns the ordered list of WiFi channels to scan for the configured band.
std::vector<int> GSWifiScanTransport::buildChannelList() const
{
    const uint8_t band = s_groundstation_config.wifiBand;
    std::vector<int> channels;
    channels.reserve(WIFI_CHANNELS_COUNT);
    for (int i = 0; i < WIFI_CHANNELS_COUNT; ++i)
    {
        const int ch = WIFI_CHANNELS_BY_INDEX[i];
        if (isWifiChannelAllowedByBand(ch, band))
        {
            channels.push_back(ch);
        }
    }
    return channels;
}

//===================================================================================
//===================================================================================
// Initialises the scan transport: builds the channel list and starts on channel 0.
bool GSWifiScanTransport::init(const gs::core::RXDescriptor& rx_descriptor,
                               const gs::core::TXDescriptor& tx_descriptor)
{
    // Scan uses its own single background and radio settings, independent of the test pattern.
    m_frames.resize(1);
    if (!loadAssetJpeg("wifi_scan_bg.jpg", m_frames.front()) ||
        !initStream(rx_descriptor, tx_descriptor, kDwell))
    {
        return false;
    }

    startSweep();
    publishState();
    return true;
}

//===================================================================================
//===================================================================================
// Starts measuring from the first channel of the configured band.
void GSWifiScanTransport::startSweep()
{
    m_lastBand = s_groundstation_config.wifiBand;
    m_model.reset(buildChannelList());
    if (m_model.empty())
    {
        LOGW("WifiScanTransport: no channels in configured band");
        return;
    }
    requestCurrentChannel();
    LOGI("WifiScanTransport: band {}, starting on ch {}", static_cast<int>(m_lastBand), m_model.currentChannel());
}

//===================================================================================
//===================================================================================
// Asks the adapter for the channel to be measured next.
void GSWifiScanTransport::requestCurrentChannel()
{
    m_tunedChannel = 0;
    setMonitorChannel(m_model.currentChannel());
}

//===================================================================================
//===================================================================================
// Starts the measurement of a channel, dropping what was heard on the way to it.
void GSWifiScanTransport::channelTuned(int channel)
{
    consumeReceivedPacketCount();
    m_tunedTime = Clock::now();
    m_tunedChannel = channel;
}

//===================================================================================
//===================================================================================
// Hands the measurements to the scan screen.
void GSWifiScanTransport::publishState()
{
    gs::scan::WifiScanSnapshot snapshot = m_model.snapshot();
    snapshot.listening = isListening();
    snapshot.message = getTransportMessage();
    gs::scan::publishWifiScan(std::move(snapshot));
}

//===================================================================================
//===================================================================================
// Stores what was heard on the current channel, tunes to the next one and updates the scan
// screen.
bool GSWifiScanTransport::measure(Clock::time_point now)
{
    if (s_groundstation_config.wifiBand != m_lastBand)
    {
        startSweep();
    }
    else if (isListening() && !m_model.empty())
    {
        // Changing the band makes an RTL8812AU calibrate for 0.7 s, more than two dwells. A
        // channel "measured" meanwhile would look free, so the dwell starts at its end.
        if (m_tunedChannel != m_model.currentChannel())
        {
            m_next_stats_tp = now + kTuningPoll;
            return false;
        }
        const Clock::duration listened = Clock::now() - m_tunedTime.load();
        if (listened < kDwell)
        {
            m_next_stats_tp = now + (kDwell - listened);
            return false;
        }
        // This may be called late: the load is the airtime's share of the time really
        // listened, not of the planned dwell.
        m_model.addSample(static_cast<float>(consumeReceivedPacketCount()),
                          std::chrono::duration<float, std::micro>(listened).count());
        requestCurrentChannel();
    }
    // Without a radio nothing is stored: silence would make every channel look free.
    publishState();
    return true;
}

//===================================================================================
//===================================================================================
// Called by the base scheduler at the end of every dwell. Takes the measurement and sends a
// blank OSD.
void GSWifiScanTransport::sendStatsOsdPacket(Clock::time_point now)
{
    m_next_stats_tp = now + kDwell;
    if (!measure(now))
    {
        return;
    }

    sendBlankOsd({}, now);
}
