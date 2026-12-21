#include "openipc_wfb_frame.h"

#include <cstring>

namespace gs::openipc
{

namespace
{

// Offsets of the address fields wfb-ng writes the channel id into (addr2 and addr3).
constexpr size_t kAddr2Offset = 10;
constexpr size_t kAddr3Offset = 16;

//===================================================================================
//===================================================================================
// Reads a big-endian 32-bit value.
uint32_t readBe32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

//===================================================================================
//===================================================================================
// Writes a big-endian 32-bit value.
void writeBe32(uint8_t* p, uint32_t value)
{
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>(value >> 16);
    p[2] = static_cast<uint8_t>(value >> 8);
    p[3] = static_cast<uint8_t>(value);
}

}

//===================================================================================
//===================================================================================
// Keeps each radio's own reading. A frame received during a retune has channel zero.
void WfbAdapterRssi::record(size_t adapter, int channel, int dbm)
{
    if (adapter < m_dbm.size() && channel > 0 && dbm < 0 && dbm >= -127)
    {
        m_channel[adapter] = channel;
        m_dbm[adapter] = dbm;
    }
}

//===================================================================================
//===================================================================================
// A previous channel's reading must not follow the search to another channel.
int WfbAdapterRssi::reading(size_t adapter, int channel) const
{
    return adapter < m_dbm.size() && m_channel[adapter] == channel ? m_dbm[adapter] : 0;
}

//===================================================================================
//===================================================================================
// Matches the ESP32 dual-adapter OSD order, leaving a silent slot unknown.
std::string WfbAdapterRssi::dualLabel(int channel) const
{
    const int first = reading(0, channel);
    const int second = reading(1, channel);
    return "GS:" + (first ? std::to_string(first) : std::string("?")) + "/" +
           (second ? std::to_string(second) : std::string("?"));
}

//===================================================================================
//===================================================================================
// Warn only if a reading is available and neither radio has a usable signal.
bool WfbAdapterRssi::weak(int channel) const
{
    const int first = reading(0, channel);
    const int second = reading(1, channel);
    return (first || second) && (!first || first < -80) && (!second || second < -80);
}

//===================================================================================
//===================================================================================
// Locates the wfb-ng payload of a raw 802.11 frame.
bool parseWfbFrame(const uint8_t* frame, size_t size, bool fcs_present, WfbFrameView& out)
{
    const size_t trailer = fcs_present ? kFcsSize : 0;
    // PixelPilot's RxFrame subtracts header and FCS without a length check; a short
    // frame would hand the aggregator a wrapped-around size.
    if (frame == nullptr || size <= kIeee80211HeaderSize + trailer)
    {
        return false;
    }
    if (frame[kAddr2Offset] != 'W' || frame[kAddr2Offset + 1] != 'B' ||
        frame[kAddr3Offset] != 'W' || frame[kAddr3Offset + 1] != 'B')
    {
        return false;
    }
    const uint32_t channel_id = readBe32(frame + kAddr2Offset + 2);
    if (channel_id != readBe32(frame + kAddr3Offset + 2))
    {
        return false;
    }
    out.channel_id = channel_id;
    out.payload = frame + kIeee80211HeaderSize;
    out.payload_size = size - kIeee80211HeaderSize - trailer;
    return true;
}

//===================================================================================
//===================================================================================
// Writes the 24-byte 802.11 header wfb-ng transmitters use for a channel id.
void writeWfbIeeeHeader(uint8_t* out, uint8_t frame_type, uint32_t channel_id, uint16_t sequence)
{
    static const uint8_t kTemplate[kIeee80211HeaderSize] = {
        0x08, 0x01, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x57, 0x42, 0x00, 0x00, 0x00, 0x00,
        0x57, 0x42, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00,
    };
    std::memcpy(out, kTemplate, sizeof(kTemplate));
    out[0] = frame_type;
    writeBe32(out + kAddr2Offset + 2, channel_id);
    writeBe32(out + kAddr3Offset + 2, channel_id);
    out[22] = static_cast<uint8_t>(sequence & 0xff);
    out[23] = static_cast<uint8_t>(sequence >> 8);
}

}
