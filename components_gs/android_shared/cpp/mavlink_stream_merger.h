#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

//===================================================================================
//===================================================================================
// Merges two uplink byte streams into the one stream the GS sends to the air unit,
// without ever splitting a MAVLink packet of either stream.
//
// Primary: the telemetry UART (HXRC transmitter over BLE, or a USB UART). Its bytes are
// passed through at once and unchanged, also when they are not MAVLink, so RC latency
// and non-MAVLink protocols are unaffected. The merger only decodes MAVLink headers
// (v1 0xFE and v2 0xFD, with the v2 signature) to know where each packet ends.
//
// Secondary: the BLE telemetry share client (a phone app). BLE writes split packets at
// arbitrary points, so its bytes are reassembled into whole MAVLink packets, checked
// against the checksum where the message id is known, queued, and inserted only where
// the primary stream is between two packets. Bytes that do not form a MAVLink packet are
// dropped: only MAVLink can be merged into another stream.
class MavlinkStreamMerger
{
public:
    using Clock = std::chrono::steady_clock;

    // Appends primary bytes to out, then the queued secondary packets that fit.
    void pushPrimary(const uint8_t* data, size_t size, std::vector<uint8_t>& out, Clock::time_point now);
    // Reassembles secondary bytes into packets and appends those that fit to out.
    void pushSecondary(const uint8_t* data, size_t size, std::vector<uint8_t>& out, Clock::time_point now);
    // Appends queued secondary packets when the primary stream is between packets or idle.
    void flush(std::vector<uint8_t>& out, Clock::time_point now);
    // Forgets the position inside the primary stream (its port opened or closed).
    void resetPrimary();
    // Drops the partial and queued secondary packets (the share client disconnected).
    void resetSecondary();

private:
    // A primary packet whose tail never arrives (lost bytes, a closed port, or a stray
    // 0xFD/0xFE in non-MAVLink data) must not hold the secondary packets forever. After
    // this pause the primary stream is treated as being between packets again. It is
    // well above the gap between the bytes of one packet on any of the primary links.
    static constexpr std::chrono::milliseconds kPrimaryStallTimeout{200};
    static constexpr size_t kSecondaryQueueLimitBytes = 16 * 1024;
    // A secondary packet with a message id the checksum table does not know waits this
    // long for the next byte, which must start another packet, before it is accepted.
    static constexpr std::chrono::milliseconds kSecondaryUncheckedHold{100};

    void feedPrimaryByte(uint8_t b);
    bool primaryAtBoundary(Clock::time_point now) const;
    void extractSecondaryPackets(bool accept_unchecked_at_end);
    void appendQueued(std::vector<uint8_t>& out);

    // Primary packet tracking: bytes seen of the current packet (0 = between packets)
    // and its full length once the header told it (0 = not yet known).
    int m_primary_pos = 0;
    int m_primary_total = 0;
    uint8_t m_primary_stx = 0;
    uint8_t m_primary_len = 0;
    Clock::time_point m_primary_last_byte_tp{};

    std::vector<uint8_t> m_secondary_rx;
    Clock::time_point m_secondary_last_byte_tp{};
    std::deque<std::vector<uint8_t>> m_secondary_packets;
    size_t m_secondary_queued_bytes = 0;
    uint64_t m_secondary_dropped_bytes = 0;
};
