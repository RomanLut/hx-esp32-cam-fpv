#include "mavlink_stream_merger.h"

#include "hx_mavlink_parser.h"
#include "Log.h"

namespace
{

constexpr uint8_t kStxV1 = 0xFE;
constexpr uint8_t kStxV2 = 0xFD;
// Bytes after STX that the checksum covers before the payload.
constexpr int kHeaderLenV1 = 5;
constexpr int kHeaderLenV2 = 9;

//===================================================================================
//===================================================================================
// Full length of a MAVLink packet from its first three bytes (STX, length, v2 flags).
int packetTotalLength(uint8_t stx, uint8_t payload_len, uint8_t incompat_flags)
{
    if (stx == kStxV1)
    {
        return 1 + kHeaderLenV1 + payload_len + HX_MAVLINK_NUM_CHECKSUM_BYTES;
    }
    const int signature = (incompat_flags & 0x01) != 0 ? HX_MAVLINK_SIGNATURE_BLOCK_LEN : 0;
    return 1 + kHeaderLenV2 + payload_len + HX_MAVLINK_NUM_CHECKSUM_BYTES + signature;
}

//===================================================================================
//===================================================================================
// Adds one byte to a MAVLink X.25 checksum.
void crcAccumulate(uint8_t data, uint16_t& crc)
{
    uint8_t tmp = data ^ static_cast<uint8_t>(crc & 0xff);
    tmp ^= static_cast<uint8_t>(tmp << 4);
    crc = static_cast<uint16_t>((crc >> 8) ^ (tmp << 8) ^ (tmp << 3) ^ (tmp >> 4));
}

//===================================================================================
//===================================================================================
// Checks a packet against its checksum. A message id missing from the CRC_EXTRA table
// cannot be checked and is reported as Unchecked.
enum class ChecksumResult
{
    Valid,
    Invalid,
    Unchecked,
};

ChecksumResult checkChecksum(const uint8_t* packet)
{
    const bool v2 = packet[0] == kStxV2;
    const int header_len = v2 ? kHeaderLenV2 : kHeaderLenV1;
    const int payload_len = packet[1];
    const int msg_id = v2 ? (packet[7] | (packet[8] << 8) | (packet[9] << 16)) : packet[5];
    const int crc_extra = HXMavlinkParser::getCrcExtra(msg_id);
    if (crc_extra < 0)
    {
        return ChecksumResult::Unchecked;
    }
    uint16_t crc = 0xffff;
    for (int i = 1; i < 1 + header_len + payload_len; i++)
    {
        crcAccumulate(packet[i], crc);
    }
    crcAccumulate(static_cast<uint8_t>(crc_extra), crc);
    const int crc_offset = 1 + header_len + payload_len;
    const uint16_t received = static_cast<uint16_t>(packet[crc_offset] | (packet[crc_offset + 1] << 8));
    return received == crc ? ChecksumResult::Valid : ChecksumResult::Invalid;
}

}  // namespace

//===================================================================================
//===================================================================================
// Passes primary bytes through and inserts the queued secondary packets at the first
// point where a primary packet has ended.
void MavlinkStreamMerger::pushPrimary(const uint8_t* data, size_t size, std::vector<uint8_t>& out, Clock::time_point now)
{
    m_primary_last_byte_tp = now;
    for (size_t i = 0; i < size; i++)
    {
        out.push_back(data[i]);
        feedPrimaryByte(data[i]);
        if (m_primary_pos == 0 && !m_secondary_packets.empty())
        {
            appendQueued(out);
        }
    }
}

//===================================================================================
//===================================================================================
// Reassembles secondary bytes into packets and inserts them if the primary stream allows.
void MavlinkStreamMerger::pushSecondary(const uint8_t* data, size_t size, std::vector<uint8_t>& out, Clock::time_point now)
{
    m_secondary_rx.insert(m_secondary_rx.end(), data, data + size);
    m_secondary_last_byte_tp = now;
    extractSecondaryPackets(false);
    flush(out, now);
}

//===================================================================================
//===================================================================================
// Inserts the queued secondary packets when the primary stream is between packets, or
// has stopped inside one for longer than kPrimaryStallTimeout.
void MavlinkStreamMerger::flush(std::vector<uint8_t>& out, Clock::time_point now)
{
    if (!m_secondary_rx.empty() && now - m_secondary_last_byte_tp >= kSecondaryUncheckedHold)
    {
        extractSecondaryPackets(true);
    }
    if (m_secondary_packets.empty() || !primaryAtBoundary(now))
    {
        return;
    }
    // A stalled primary packet is treated as lost: its tail, if it still comes, is
    // decoded as garbage by the flight controller either way.
    m_primary_pos = 0;
    appendQueued(out);
}

//===================================================================================
//===================================================================================
// Starts the primary stream between packets; used when its port opens or closes.
void MavlinkStreamMerger::resetPrimary()
{
    m_primary_pos = 0;
    m_primary_total = 0;
}

//===================================================================================
//===================================================================================
// Drops everything received from the secondary source so far.
void MavlinkStreamMerger::resetSecondary()
{
    if (m_secondary_dropped_bytes != 0)
    {
        LOGI("MavlinkStreamMerger: dropped {} non-MAVLink or overflow bytes from the BLE share client",
             m_secondary_dropped_bytes);
    }
    m_secondary_rx.clear();
    m_secondary_packets.clear();
    m_secondary_queued_bytes = 0;
    m_secondary_dropped_bytes = 0;
}

//===================================================================================
//===================================================================================
// Advances the primary packet tracker by one byte. Only the MAVLink header is decoded:
// STX, payload length and, for v2, the signed flag give the packet length. Bytes outside
// a packet that are not an STX are passed through as non-MAVLink data.
void MavlinkStreamMerger::feedPrimaryByte(uint8_t b)
{
    if (m_primary_pos == 0)
    {
        if (b == kStxV1 || b == kStxV2)
        {
            m_primary_stx = b;
            m_primary_pos = 1;
            m_primary_total = 0;
        }
        return;
    }

    m_primary_pos++;
    if (m_primary_pos == 2)
    {
        m_primary_len = b;
        if (m_primary_stx == kStxV1)
        {
            m_primary_total = packetTotalLength(kStxV1, m_primary_len, 0);
        }
    }
    else if (m_primary_pos == 3 && m_primary_stx == kStxV2)
    {
        m_primary_total = packetTotalLength(kStxV2, m_primary_len, b);
    }

    if (m_primary_total != 0 && m_primary_pos >= m_primary_total)
    {
        m_primary_pos = 0;
    }
}

//===================================================================================
//===================================================================================
// True when a secondary packet may be inserted into the primary stream now.
bool MavlinkStreamMerger::primaryAtBoundary(Clock::time_point now) const
{
    return m_primary_pos == 0 || now - m_primary_last_byte_tp >= kPrimaryStallTimeout;
}

//===================================================================================
//===================================================================================
// Moves every complete packet from the secondary receive buffer to the queue. On a
// checksum mismatch only the STX byte is dropped, so a real packet that starts inside
// the rejected bytes is still found. A packet whose checksum cannot be checked (message
// id unknown to the CRC_EXTRA table) is accepted only when the next byte starts another
// packet, or when it ends the buffer and the client has been silent for
// kSecondaryUncheckedHold (accept_unchecked_at_end): otherwise a stray 0xFD/0xFE followed
// by an unknown id would swallow the real packets after it (seen in the host test with
// garbage before a packet, also when a BLE write ended exactly at the bogus packet end).
void MavlinkStreamMerger::extractSecondaryPackets(bool accept_unchecked_at_end)
{
    size_t start = 0;
    const size_t size = m_secondary_rx.size();
    while (true)
    {
        while (start < size && m_secondary_rx[start] != kStxV1 && m_secondary_rx[start] != kStxV2)
        {
            start++;
            m_secondary_dropped_bytes++;
        }
        if (size - start < 3)
        {
            break;
        }
        const uint8_t* p = &m_secondary_rx[start];
        const size_t total = static_cast<size_t>(packetTotalLength(p[0], p[1], p[2]));
        if (size - start < total)
        {
            break;
        }
        const ChecksumResult checksum = checkChecksum(p);
        if (checksum == ChecksumResult::Unchecked && start + total == size && !accept_unchecked_at_end)
        {
            break;
        }
        const bool next_is_packet_start = start + total == size ||
            m_secondary_rx[start + total] == kStxV1 || m_secondary_rx[start + total] == kStxV2;
        if (checksum == ChecksumResult::Invalid ||
            (checksum == ChecksumResult::Unchecked && !next_is_packet_start))
        {
            start++;
            m_secondary_dropped_bytes++;
            continue;
        }
        if (m_secondary_queued_bytes + total > kSecondaryQueueLimitBytes)
        {
            m_secondary_dropped_bytes += total;
        }
        else
        {
            m_secondary_packets.emplace_back(p, p + total);
            m_secondary_queued_bytes += total;
        }
        start += total;
    }
    m_secondary_rx.erase(m_secondary_rx.begin(), m_secondary_rx.begin() + static_cast<std::ptrdiff_t>(start));
}

//===================================================================================
//===================================================================================
// Appends all queued secondary packets to out.
void MavlinkStreamMerger::appendQueued(std::vector<uint8_t>& out)
{
    for (const auto& packet : m_secondary_packets)
    {
        out.insert(out.end(), packet.begin(), packet.end());
    }
    m_secondary_packets.clear();
    m_secondary_queued_bytes = 0;
}
