#include "openipc_tunnel_tcp.h"

#include <algorithm>
#include <cstring>
#include <random>

namespace gs::openipc
{

namespace
{

constexpr auto kInitialRto = std::chrono::milliseconds(1000);
constexpr auto kMaxRto = std::chrono::milliseconds(4000);
// How often exchange() looks at the cancel flag while nothing else happens.
constexpr auto kPollInterval = std::chrono::milliseconds(50);
// Ephemeral ports of our connections: a new one per exchange, so a late segment of
// the previous connection is never taken for the current one.
constexpr uint16_t kFirstPort = 40000;
constexpr uint16_t kPortRange = 20000;
constexpr uint8_t kProtocolTcp = 6;

//===================================================================================
//===================================================================================
// Reads a big-endian 16-bit value.
uint16_t get16(const uint8_t* p)
{
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

//===================================================================================
//===================================================================================
// Reads a big-endian 32-bit value.
uint32_t get32(const uint8_t* p)
{
    return (static_cast<uint32_t>(get16(p)) << 16) | get16(p + 2);
}

//===================================================================================
//===================================================================================
// Writes a big-endian 16-bit value.
void put16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

//===================================================================================
//===================================================================================
// Writes a big-endian 32-bit value.
void put32(uint8_t* p, uint32_t v)
{
    put16(p, static_cast<uint16_t>(v >> 16));
    put16(p + 2, static_cast<uint16_t>(v));
}

//===================================================================================
//===================================================================================
// Adds bytes to a one's complement sum (RFC 1071), unfolded.
uint32_t addToSum(uint32_t sum, const uint8_t* data, size_t size)
{
    for (size_t i = 0; i + 1 < size; i += 2)
    {
        sum += get16(data + i);
    }
    if ((size & 1U) != 0)
    {
        sum += static_cast<uint32_t>(data[size - 1]) << 8;
    }
    return sum;
}

//===================================================================================
//===================================================================================
// Folds a one's complement sum to 16 bits.
uint16_t foldSum(uint32_t sum)
{
    while ((sum >> 16) != 0)
    {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return static_cast<uint16_t>(sum);
}

//===================================================================================
//===================================================================================
// One's complement sum of the TCP pseudo header and the segment.
uint16_t tcpSum(uint32_t source_ip, uint32_t destination_ip, const uint8_t* tcp, size_t size)
{
    uint8_t pseudo[12];
    put32(pseudo, source_ip);
    put32(pseudo + 4, destination_ip);
    pseudo[8] = 0;
    pseudo[9] = kProtocolTcp;
    put16(pseudo + 10, static_cast<uint16_t>(size));
    return foldSum(addToSum(addToSum(0, pseudo, sizeof(pseudo)), tcp, size));
}

//===================================================================================
//===================================================================================
// a comes after b in sequence space.
bool seqAfter(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) > 0;
}

}

//===================================================================================
//===================================================================================
// Creates an idle client between local_ip (the GS) and remote_ip (the camera).
TunnelTcpClient::TunnelTcpClient(uint32_t local_ip, uint32_t remote_ip, SendIp send_ip)
    : m_local_ip(local_ip),
      m_remote_ip(remote_ip),
      m_send_ip(std::move(send_ip))
{
}

//===================================================================================
//===================================================================================
// Builds one IPv4/TCP segment with valid IP and TCP checksums (DF set, TTL 64).
std::vector<uint8_t> TunnelTcpClient::buildSegment(uint32_t source_ip,
                                                   uint16_t source_port,
                                                   uint32_t destination_ip,
                                                   uint16_t destination_port,
                                                   uint32_t seq,
                                                   uint32_t ack,
                                                   uint8_t flags,
                                                   uint16_t window,
                                                   uint16_t mss_option,
                                                   const uint8_t* data,
                                                   size_t size,
                                                   uint16_t ip_id)
{
    const size_t tcp_header = mss_option != 0 ? 24 : 20;
    const size_t total = 20 + tcp_header + size;
    std::vector<uint8_t> packet(total, 0);
    uint8_t* ip = packet.data();
    uint8_t* tcp = ip + 20;
    ip[0] = 0x45;
    put16(ip + 2, static_cast<uint16_t>(total));
    put16(ip + 4, ip_id);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = kProtocolTcp;
    put32(ip + 12, source_ip);
    put32(ip + 16, destination_ip);
    put16(ip + 10, static_cast<uint16_t>(~foldSum(addToSum(0, ip, 20))));
    put16(tcp, source_port);
    put16(tcp + 2, destination_port);
    put32(tcp + 4, seq);
    put32(tcp + 8, ack);
    tcp[12] = static_cast<uint8_t>((tcp_header / 4) << 4);
    tcp[13] = flags;
    put16(tcp + 14, window);
    if (mss_option != 0)
    {
        tcp[20] = 2;
        tcp[21] = 4;
        put16(tcp + 22, mss_option);
    }
    if (size > 0)
    {
        std::memcpy(tcp + tcp_header, data, size);
    }
    put16(tcp + 16, static_cast<uint16_t>(~tcpSum(source_ip, destination_ip, tcp, tcp_header + size)));
    return packet;
}

//===================================================================================
//===================================================================================
// Segments sent, ACKs and retransmissions included.
uint64_t TunnelTcpClient::segmentsSent() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_segments_sent;
}

//===================================================================================
//===================================================================================
// Segments sent again after a timeout.
uint64_t TunnelTcpClient::retransmissions() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_retransmissions;
}

//===================================================================================
//===================================================================================
// Sends a segment of the current connection; ACK segments carry rcv_nxt.
void TunnelTcpClient::sendLocked(uint32_t seq, uint8_t flags, const uint8_t* data, size_t size)
{
    const uint16_t mss = (flags & kSyn) != 0 ? kMss : 0;
    const std::vector<uint8_t> packet = buildSegment(m_local_ip,
                                                     m_local_port,
                                                     m_remote_ip,
                                                     m_remote_port,
                                                     seq,
                                                     (flags & kAck) != 0 ? m_rcv_nxt : 0,
                                                     flags,
                                                     kWindow,
                                                     mss,
                                                     data,
                                                     size,
                                                     m_ip_id++);
    m_segments_sent++;
    if (m_send_ip)
    {
        m_send_ip(packet.data(), packet.size());
    }
}

//===================================================================================
//===================================================================================
// Sends request bytes from snd_nxt as far as the camera's window allows.
void TunnelTcpClient::sendDataLocked(const std::string& request)
{
    const uint16_t mss = std::min<uint16_t>(m_peer_mss, kMss);
    for (;;)
    {
        const size_t sent = m_snd_nxt - (m_iss + 1);
        if (sent >= request.size())
        {
            return;
        }
        const uint32_t in_flight = m_snd_nxt - m_snd_una;
        if (in_flight >= m_peer_window)
        {
            return;
        }
        const size_t size = std::min<size_t>({request.size() - sent, mss, m_peer_window - in_flight});
        sendLocked(m_snd_nxt, kAck | kPsh, reinterpret_cast<const uint8_t*>(request.data()) + sent, size);
        m_snd_nxt += static_cast<uint32_t>(size);
        if (seqAfter(m_snd_nxt, m_snd_max))
        {
            m_snd_max = m_snd_nxt;
        }
    }
}

//===================================================================================
//===================================================================================
// Session worker: takes the TCP segments from the camera out of one tunnel payload.
void TunnelTcpClient::onTunnelPayload(const uint8_t* data, size_t size)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t pos = 0;
    while (pos + 2 <= size)
    {
        const size_t length = get16(data + pos);
        pos += 2;
        if (length > size - pos)
        {
            return;
        }
        const uint8_t* ip = data + pos;
        pos += length;
        if (length < 20 || (ip[0] >> 4) != 4)
        {
            continue;
        }
        const size_t header = static_cast<size_t>(ip[0] & 0x0f) * 4;
        const size_t total = get16(ip + 2);
        if (header < 20 || total < header + 20 || total > length || ip[9] != kProtocolTcp ||
            (get16(ip + 6) & 0x3fff) != 0 || get32(ip + 12) != m_remote_ip || get32(ip + 16) != m_local_ip)
        {
            continue;
        }
        const uint8_t* tcp = ip + header;
        const size_t tcp_size = total - header;
        if (tcpSum(m_remote_ip, m_local_ip, tcp, tcp_size) != 0xffff)
        {
            continue;
        }
        onSegmentLocked(tcp, tcp_size);
    }
}

//===================================================================================
//===================================================================================
// One checksummed segment from the camera.
void TunnelTcpClient::onSegmentLocked(const uint8_t* tcp, size_t tcp_size)
{
    const size_t offset = static_cast<size_t>(tcp[12] >> 4) * 4;
    if (offset < 20 || offset > tcp_size || get16(tcp) != m_remote_port || get16(tcp + 2) != m_local_port)
    {
        return;
    }
    const uint32_t seq = get32(tcp + 4);
    const uint32_t ack = get32(tcp + 8);
    const uint8_t flags = tcp[13];
    const uint16_t window = get16(tcp + 14);
    const uint8_t* payload = tcp + offset;
    const size_t payload_size = tcp_size - offset;

    if (m_state == State::Closed || m_state == State::Reset)
    {
        // The camera's FIN after our close (lost ACK, or it closed after us): ACK it so
        // it does not keep retransmitting. Our FIN took sequence number snd_nxt - 1.
        if (m_state == State::Closed && (flags & kFin) != 0 && (flags & kRst) == 0)
        {
            m_rcv_nxt = seq + static_cast<uint32_t>(payload_size) + 1;
            sendLocked(m_snd_nxt, kAck, nullptr, 0);
        }
        return;
    }
    if ((flags & kRst) != 0)
    {
        const bool acceptable = m_state == State::SynSent ? ((flags & kAck) != 0 && ack == m_iss + 1)
                                                          : seq == m_rcv_nxt;
        if (acceptable)
        {
            m_state = State::Reset;
            m_cv.notify_all();
        }
        return;
    }
    if (m_state == State::SynSent)
    {
        if ((flags & (kSyn | kAck)) != (kSyn | kAck) || ack != m_iss + 1)
        {
            return;
        }
        m_rcv_nxt = seq + 1;
        m_snd_una = ack;
        m_peer_window = window;
        // MSS option of the SYN-ACK.
        size_t i = 20;
        while (i < offset)
        {
            const uint8_t kind = tcp[i];
            if (kind == 0)
            {
                break;
            }
            if (kind == 1)
            {
                i++;
                continue;
            }
            if (i + 1 >= offset || tcp[i + 1] < 2 || i + tcp[i + 1] > offset)
            {
                break;
            }
            if (kind == 2 && tcp[i + 1] == 4)
            {
                m_peer_mss = std::max<uint16_t>(get16(tcp + i + 2), 64);
            }
            i += tcp[i + 1];
        }
        m_state = State::Established;
        sendLocked(m_snd_nxt, kAck, nullptr, 0);
        m_cv.notify_all();
        return;
    }

    // Established.
    if ((flags & kSyn) != 0)
    {
        // A retransmitted SYN-ACK: our ACK was lost.
        sendLocked(m_snd_nxt, kAck, nullptr, 0);
        return;
    }
    if ((flags & kAck) != 0 && !seqAfter(ack, m_snd_max))
    {
        if (seqAfter(ack, m_snd_una))
        {
            m_snd_una = ack;
            // After a go-back-N restart the camera may already have the bytes we resend.
            if (seqAfter(ack, m_snd_nxt))
            {
                m_snd_nxt = ack;
            }
            m_cv.notify_all();
        }
        if (ack == m_snd_una)
        {
            m_peer_window = window;
        }
    }
    if (payload_size == 0 && (flags & kFin) == 0)
    {
        return;
    }
    const int32_t skip = static_cast<int32_t>(m_rcv_nxt - seq);
    if (skip >= 0 && static_cast<size_t>(skip) <= payload_size)
    {
        // In order (possibly starting with bytes we already have).
        const size_t fresh = payload_size - static_cast<size_t>(skip);
        if (m_reply.size() + fresh > kMaxReply)
        {
            m_overflow = true;
        }
        else
        {
            m_reply.append(reinterpret_cast<const char*>(payload) + skip, fresh);
            m_rcv_nxt += static_cast<uint32_t>(fresh);
            if ((flags & kFin) != 0 && !m_fin_received)
            {
                m_rcv_nxt++;
                m_fin_received = true;
            }
        }
        m_cv.notify_all();
    }
    // Every data segment is ACKed: in order it acknowledges the new bytes, out of order
    // the duplicate ACK makes the camera retransmit the gap.
    sendLocked(m_snd_nxt, kAck, nullptr, 0);
}

//===================================================================================
//===================================================================================
// Runs one request/reply exchange with the camera's port (see the class comment).
bool TunnelTcpClient::exchange(uint16_t port,
                               const std::string& request,
                               std::string& reply,
                               std::chrono::milliseconds timeout,
                               const std::atomic<bool>* cancel,
                               const std::function<bool(const std::string&)>& is_complete,
                               std::string& error)
{
    std::lock_guard<std::mutex> exchange_lock(m_exchange_mutex);
    std::unique_lock<std::mutex> lock(m_mutex);
    static std::mt19937 random(std::random_device{}() ^
                               static_cast<uint32_t>(Clock::now().time_since_epoch().count()));
    if (m_next_port == 0)
    {
        m_next_port = static_cast<uint16_t>(kFirstPort + random() % kPortRange);
    }
    m_local_port = m_next_port;
    m_next_port = static_cast<uint16_t>(kFirstPort + (m_next_port - kFirstPort + 1) % kPortRange);
    m_remote_port = port;
    m_iss = random();
    m_snd_una = m_iss;
    m_snd_nxt = m_iss + 1;
    m_snd_max = m_snd_nxt;
    m_rcv_nxt = 0;
    m_peer_window = 0;
    m_peer_mss = 536;
    m_fin_received = false;
    m_overflow = false;
    m_reply.clear();
    m_state = State::SynSent;
    sendLocked(m_iss, kSyn, nullptr, 0);

    const Clock::time_point deadline = Clock::now() + timeout;
    auto rto = std::chrono::duration_cast<Clock::duration>(kInitialRto);
    Clock::time_point retransmit_tp = Clock::now() + rto;
    uint32_t last_una = m_snd_una;
    bool done = false;
    error.clear();
    for (;;)
    {
        const Clock::time_point wake = std::min({deadline, retransmit_tp, Clock::now() + kPollInterval});
        m_cv.wait_until(lock, wake);
        const Clock::time_point now = Clock::now();
        if (cancel != nullptr && cancel->load())
        {
            error = "Cancelled";
            break;
        }
        if (m_state == State::Reset)
        {
            error = "Camera refused the connection";
            break;
        }
        if (m_overflow)
        {
            error = "Reply too large";
            break;
        }
        if (m_state == State::Established)
        {
            if (m_fin_received || (is_complete && is_complete(m_reply)))
            {
                sendLocked(m_snd_nxt, kFin | kAck, nullptr, 0);
                m_snd_nxt++;
                done = true;
                break;
            }
            if (m_snd_una != last_una)
            {
                // Progress: restart the retransmission timer.
                last_una = m_snd_una;
                rto = kInitialRto;
                retransmit_tp = now + rto;
            }
            sendDataLocked(request);
        }
        if (now >= deadline)
        {
            error = "No reply from the camera";
            break;
        }
        if (now >= retransmit_tp)
        {
            if (m_state == State::SynSent)
            {
                sendLocked(m_iss, kSyn, nullptr, 0);
                m_retransmissions++;
            }
            else if (m_snd_una != m_snd_nxt)
            {
                // Go-back-N from the first unacknowledged byte.
                m_snd_nxt = m_snd_una;
                sendDataLocked(request);
                m_retransmissions++;
            }
            rto = std::min<Clock::duration>(rto * 2, kMaxRto);
            retransmit_tp = now + rto;
        }
    }
    if (done)
    {
        reply = m_reply;
        m_state = State::Closed;
        return true;
    }
    // Tell the camera to drop the connection (it may still be sending).
    if (m_state == State::Established)
    {
        sendLocked(m_snd_nxt, kRst | kAck, nullptr, 0);
    }
    m_state = State::Reset;
    return false;
}

}
