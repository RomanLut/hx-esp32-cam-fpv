#include "gs_wifi_scan_transport.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "gs_asset_loader.h"
#include "Log.h"
#include "crc.h"
#include "packets.h"
#include "gs_shared_state.h"
#include "gs_runtime_core.h"
#include "wifi_channels.h"

namespace
{

// Must match kTestAirDeviceId in gs_test_transport.cpp so session accepts our OSD packets.
constexpr uint16_t kScanAirDeviceId = 0x7777;

constexpr auto kDwell = std::chrono::milliseconds(300);
// How often to look whether the adapter has reached the requested channel.
constexpr auto kTuningPoll = std::chrono::milliseconds(10);

//===================================================================================
//===================================================================================
// Writes an OSD screen of spaces in the run-length code of FlightOSD::update() and returns
// its size. A run has at most 127 characters; count 0 ends the stream.
uint16_t encodeBlankOsd(uint8_t* out)
{
    uint16_t size = 0;
    for (int left = OSD_ROWS * OSD_COLS; left > 0;)
    {
        const int run = std::min(left, 127);
        out[size++] = 0x00;
        out[size++] = static_cast<uint8_t>(run);
        out[size++] = ' ';
        left -= run;
    }
    out[size++] = 0x00;
    out[size++] = 0x00;
    return size;
}

} // namespace

//===================================================================================
//===================================================================================
// Loads the blue JPEG that the scan mode streams as its video (wifi_scan_bg.jpg). On screen
// drawNoVideoBackground() covers it.
bool GSWifiScanTransport::loadStaticJpeg()
{
    return loadAssetJpeg("wifi_scan_bg.jpg", m_static_jpeg);
}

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
    m_target_frame_period = kDwell;

    if (!GSTestTransport::init(rx_descriptor, tx_descriptor))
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
// Called by the base scheduler at the end of every dwell. Takes the measurement and queues a
// blank OSD.
void GSWifiScanTransport::queueStatsOsdPacket(Clock::time_point now)
{
    m_next_stats_tp = now + kDwell;
    if (!measure(now))
    {
        return;
    }

    // The blank screen clears the flight OSD of the previous mode, and the packet keeps the
    // session alive.
    constexpr size_t kMaxOsdPayload = MAX_OSD_PAYLOAD_SIZE;

    // We need a flat buffer large enough for the packet header + encoded OSD
    const size_t packet_buf_size = sizeof(Air2Ground_OSD_Packet) + kMaxOsdPayload;
    std::vector<uint8_t> raw_packet(packet_buf_size, 0);

    auto* osd_packet = reinterpret_cast<Air2Ground_OSD_Packet*>(raw_packet.data());
    osd_packet->type       = Air2Ground_Header::Type::OSD;
    osd_packet->pong       = 0;
    osd_packet->version    = PACKET_VERSION;
    osd_packet->airDeviceId = kScanAirDeviceId;
    osd_packet->gsDeviceId = s_groundstation_config.deviceId;

    // Build encoded OSD into the bytes immediately following osd_enc_start
    uint8_t* enc_ptr = &osd_packet->osd_enc_start;
    const uint16_t enc_size = encodeBlankOsd(enc_ptr);

    // Total packet size = fixed header up to (and including) osd_enc_start + encoded bytes
    // sizeof(Air2Ground_OSD_Packet) - 1 == byte offset of osd_enc_start (it is the last 1-byte field).
    // Avoids offsetof on a non-standard-layout type.
    const uint32_t total_size = static_cast<uint32_t>(
        sizeof(Air2Ground_OSD_Packet) - 1 + enc_size);
    osd_packet->size = total_size;

    // Seal CRC over the fixed header only (same as GSTestTransport)
    osd_packet->crc = 0;
    osd_packet->crc = crc8(0, osd_packet, sizeof(Air2Ground_OSD_Packet));

    raw_packet.resize(total_size);
    m_pending_packets.push_back(std::move(raw_packet));

    // Pad with copies of the OSD packet to complete the current FEC block so it
    // encodes immediately rather than waiting for k packets to accumulate.
    if (m_effective_coding_k > 1)
    {
        const size_t remainder = m_pending_packets.size() % m_effective_coding_k;
        if (remainder != 0)
        {
            const size_t needed = m_effective_coding_k - remainder;
            for (size_t i = 0; i < needed; ++i)
            {
                m_pending_packets.push_back(m_pending_packets.back());
            }
        }
    }
}
