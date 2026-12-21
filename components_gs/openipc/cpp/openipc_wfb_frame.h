#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace gs::openipc
{

// wfb-ng addresses its frames by channel id: (link_id << 8) | radio_port, written big
// endian after a 'W','B' prefix into both the transmitter and the BSSID address fields.
constexpr uint32_t kDefaultLinkId = 7669206;
constexpr uint8_t kVideoRadioPort = 0x00;
constexpr uint8_t kTelemetryRxRadioPort = 0x10;
constexpr uint8_t kTunnelRxRadioPort = 0x20;
// GS-to-camera telemetry: the camera's wfb_rx on this port hands the datagrams to its
// telemetry router on UDP 14550 (mavfwd writes them to the FC UART).
constexpr uint8_t kTelemetryTxRadioPort = 0x90;
constexpr uint8_t kTunnelTxRadioPort = 0xa0;
constexpr size_t kIeee80211HeaderSize = 24;
constexpr size_t kFcsSize = 4;

//===================================================================================
//===================================================================================
// One received wfb-ng frame located inside a raw 802.11 frame from devourer.
struct WfbFrameView
{
    uint32_t channel_id = 0;
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
};

//===================================================================================
//===================================================================================
// Latest valid downlink reading per USB adapter in one WFB-ng statistics interval.
class WfbAdapterRssi
{
public:
    void record(size_t adapter, int channel, int dbm);
    std::string dualLabel(int channel) const;
    bool weak(int channel) const;

private:
    int reading(size_t adapter, int channel) const;
    std::array<int, 2> m_channel = {};
    std::array<int, 2> m_dbm = {};
};

//===================================================================================
//===================================================================================
// Builds the wfb-ng channel id of a link id and radio port.
constexpr uint32_t makeChannelId(uint32_t link_id, uint8_t radio_port)
{
    return (link_id << 8) | radio_port;
}

//===================================================================================
//===================================================================================
// Locates the wfb-ng payload of a raw 802.11 frame (header + payload [+ FCS]).
// Returns false for frames that are too short or do not carry the 'W','B' channel-id
// signature in both address fields. fcs_present comes from devourer per frame: Realtek
// chips append the FCS, MediaTek MT7612U does not.
bool parseWfbFrame(const uint8_t* frame, size_t size, bool fcs_present, WfbFrameView& out);

//===================================================================================
//===================================================================================
// Writes the 24-byte 802.11 header wfb-ng transmitters use for a channel id.
void writeWfbIeeeHeader(uint8_t* out, uint8_t frame_type, uint32_t channel_id, uint16_t sequence);

}
