#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// One complete coded picture (all its NAL units, Annex-B start codes included).
struct AccessUnit
{
    std::vector<uint8_t> data;
    bool h265 = false;
    // Contains a slice (otherwise only parameter sets / SEI: decoder config data).
    bool has_vcl = false;
    // IDR (H.264) or IRAP (H.265) picture: decoding can start here.
    bool keyframe = false;
    // RTP timestamp (90 kHz video clock) of the packet that carried its first NAL unit;
    // has_rtp_timestamp is false when the NAL units came without one.
    uint32_t rtp_timestamp = 0;
    bool has_rtp_timestamp = false;
};

// Calls "take" for each of several NAL units, with its start code.
void splitAnnexB(const uint8_t* data, size_t size, const std::function<void(const uint8_t* nalu, size_t size)>& take);

//===================================================================================
//===================================================================================
// Groups the NAL units of an RTP H.264/H.265 stream into access units, the unit
// MediaCodec and the MP4 muxer want, and keeps the latest parameter sets.
// Same boundary rules as PixelPilot's VideoDecoder (one input buffer per access unit):
// the RTP marker ends an access unit without added latency; a first slice, parameter
// set, AUD or prefix SEI after a slice also starts a new one (streams without markers).
class AccessUnitAssembler
{
public:
    static constexpr size_t kMaxAccessUnitBytes = 2 * 1024 * 1024;

    std::function<void(AccessUnit&&)> on_access_unit;

    // data starts with a 3- or 4-byte start code.
    void pushNalu(const uint8_t* data, size_t size, bool h265);
    // Several NAL units, each with its start code.
    void pushAnnexB(const uint8_t* data, size_t size, bool h265);
    // RTP marker bit seen: the current access unit is complete.
    void endAccessUnit();
    // RTP timestamp of the packet whose NAL units are pushed next.
    void setRtpTimestamp(uint32_t timestamp);
    void reset();

    bool hasParameterSets() const;
    bool isH265() const
    {
        return m_h265;
    }
    // H.265: VPS + SPS + PPS, H.264: SPS + PPS, each with start code (csd-0 for H.265).
    std::vector<uint8_t> parameterSets() const;
    const std::vector<uint8_t>& vps() const
    {
        return m_vps;
    }
    const std::vector<uint8_t>& sps() const
    {
        return m_sps;
    }
    const std::vector<uint8_t>& pps() const
    {
        return m_pps;
    }
    uint64_t droppedOversized() const
    {
        return m_dropped_oversized;
    }

    static int nalType(const uint8_t* data, size_t size, bool h265);
    static size_t startCodeSize(const uint8_t* data, size_t size);

private:
    void flush();

    AccessUnit m_current;
    bool m_h265 = false;
    std::vector<uint8_t> m_vps;
    std::vector<uint8_t> m_sps;
    std::vector<uint8_t> m_pps;
    uint64_t m_dropped_oversized = 0;
    // A picture overflowed kMaxAccessUnitBytes: its remaining NAL units are dropped
    // until the next picture starts.
    bool m_discarding = false;
    uint32_t m_rtp_timestamp = 0;
    bool m_has_rtp_timestamp = false;
};

}
