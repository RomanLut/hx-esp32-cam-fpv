#include "openipc_access_unit.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Returns the length of the Annex-B start code at data, or 0 when there is none.
size_t AccessUnitAssembler::startCodeSize(const uint8_t* data, size_t size)
{
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1)
    {
        return 4;
    }
    if (size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1)
    {
        return 3;
    }
    return 0;
}

//===================================================================================
//===================================================================================
// Returns the NAL unit type of a start-code-prefixed NAL unit, or -1 when malformed.
int AccessUnitAssembler::nalType(const uint8_t* data, size_t size, bool h265)
{
    const size_t prefix = startCodeSize(data, size);
    if (prefix == 0 || size < prefix + (h265 ? 2 : 1))
    {
        return -1;
    }
    const uint8_t header = data[prefix];
    return h265 ? ((header & 0x7e) >> 1) : (header & 0x1f);
}

//===================================================================================
//===================================================================================
// Adds the NAL units of a buffer. Each start code of three bytes begins one; a zero before it belongs to it.
void splitAnnexB(const uint8_t* data, size_t size, const std::function<void(const uint8_t* nalu, size_t size)>& take)
{
    size_t begin = size;
    for (size_t at = 0; at + 3 <= size; at++)
    {
        if (data[at] != 0 || data[at + 1] != 0 || data[at + 2] != 1)
        {
            continue;
        }
        const size_t start = at > 0 && data[at - 1] == 0 ? at - 1 : at;
        if (begin < start)
        {
            take(data + begin, start - begin);
        }
        begin = start;
        at += 2;
    }
    if (begin < size)
    {
        take(data + begin, size - begin);
    }
}

//===================================================================================
//===================================================================================
// Adds the output of an encoder or a sample of a file.
void AccessUnitAssembler::pushAnnexB(const uint8_t* data, size_t size, bool h265)
{
    splitAnnexB(data, size, [this, h265](const uint8_t* nalu, size_t nalu_size) { pushNalu(nalu, nalu_size, h265); });
}

//===================================================================================
//===================================================================================
// Adds one NAL unit, closing the previous access unit when this one starts a new picture.
void AccessUnitAssembler::pushNalu(const uint8_t* data, size_t size, bool h265)
{
    const int type = nalType(data, size, h265);
    if (type < 0)
    {
        return;
    }
    if (h265 != m_h265)
    {
        // Codec switch: parameter sets of the other codec are useless now.
        m_h265 = h265;
        m_vps.clear();
        m_sps.clear();
        m_pps.clear();
        m_current = {};
        m_discarding = false;
    }
    const size_t prefix = startCodeSize(data, size);
    const size_t header_len = h265 ? 2 : 1;

    const bool is_vcl = h265 ? (type < 32) : (type >= 1 && type <= 5);
    // H.264 data partitions B and C (types 3, 4) carry no slice header.
    const bool has_slice_header = h265 ? is_vcl : (type == 1 || type == 2 || type == 5);
    bool first_slice = false;
    if (has_slice_header && size > prefix + header_len)
    {
        // first_slice_segment_in_pic_flag (H.265) / first_mb_in_slice == 0 (H.264,
        // ue(v) with a leading 1 bit): the MSB of the first slice-header byte.
        first_slice = (data[prefix + header_len] & 0x80) != 0;
    }
    // Parameter sets, AUD and prefix SEI after a slice start a new access unit
    // (H.264 7.4.1.2.3, H.265 7.4.2.4.4).
    const bool starts_au = h265 ? (type >= 32 && type <= 39)
                                : ((type >= 6 && type <= 9) || (type >= 14 && type <= 18));
    if (m_current.has_vcl && (first_slice || starts_au))
    {
        flush();
    }
    if (m_discarding)
    {
        if (!first_slice && !starts_au)
        {
            return;
        }
        m_discarding = false;
    }
    if (m_current.data.size() + size > kMaxAccessUnitBytes)
    {
        // No end of picture in sight, or one NAL unit larger than any picture: drop the
        // picture and the rest of it. A damaged tail would decode as garbage, and an
        // oversized NAL must not replace the cached parameter sets either.
        m_dropped_oversized++;
        m_current = {};
        m_discarding = true;
        return;
    }

    if (h265)
    {
        if (type == 32)
        {
            m_vps.assign(data, data + size);
        }
        else if (type == 33)
        {
            m_sps.assign(data, data + size);
        }
        else if (type == 34)
        {
            m_pps.assign(data, data + size);
        }
    }
    else
    {
        if (type == 7)
        {
            m_sps.assign(data, data + size);
        }
        else if (type == 8)
        {
            m_pps.assign(data, data + size);
        }
    }

    if (m_current.data.empty())
    {
        // A picture's time is the RTP timestamp of the packet that started it.
        m_current.rtp_timestamp = m_rtp_timestamp;
        m_current.has_rtp_timestamp = m_has_rtp_timestamp;
    }
    m_current.h265 = h265;
    m_current.data.insert(m_current.data.end(), data, data + size);
    if (is_vcl)
    {
        m_current.has_vcl = true;
        if (h265 ? (type >= 16 && type <= 21) : (type == 5))
        {
            m_current.keyframe = true;
        }
    }
}

//===================================================================================
//===================================================================================
// Closes the current access unit (RTP marker); the next NAL unit starts a new picture.
void AccessUnitAssembler::endAccessUnit()
{
    flush();
    m_discarding = false;
}

//===================================================================================
//===================================================================================
// Sets the RTP timestamp for the NAL units pushed next.
void AccessUnitAssembler::setRtpTimestamp(uint32_t timestamp)
{
    m_rtp_timestamp = timestamp;
    m_has_rtp_timestamp = true;
}

//===================================================================================
//===================================================================================
// Forgets the partial access unit, the parameter sets and the RTP timestamp.
void AccessUnitAssembler::reset()
{
    m_current = {};
    m_discarding = false;
    m_has_rtp_timestamp = false;
    m_vps.clear();
    m_sps.clear();
    m_pps.clear();
}

//===================================================================================
//===================================================================================
// Reports whether every parameter set the codec needs has been seen.
bool AccessUnitAssembler::hasParameterSets() const
{
    return !m_sps.empty() && !m_pps.empty() && (!m_h265 || !m_vps.empty());
}

//===================================================================================
//===================================================================================
// Returns the parameter sets concatenated in decoding order.
std::vector<uint8_t> AccessUnitAssembler::parameterSets() const
{
    std::vector<uint8_t> out;
    if (m_h265)
    {
        out.insert(out.end(), m_vps.begin(), m_vps.end());
    }
    out.insert(out.end(), m_sps.begin(), m_sps.end());
    out.insert(out.end(), m_pps.begin(), m_pps.end());
    return out;
}

//===================================================================================
//===================================================================================
// Hands the current access unit to the consumer.
void AccessUnitAssembler::flush()
{
    if (m_current.data.empty())
    {
        return;
    }
    AccessUnit unit = std::move(m_current);
    m_current = {};
    if (on_access_unit)
    {
        on_access_unit(std::move(unit));
    }
}

}
