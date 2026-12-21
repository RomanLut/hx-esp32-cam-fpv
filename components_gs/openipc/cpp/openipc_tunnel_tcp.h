#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Minimal TCP client over the wfb-ng IP tunnel (GS 10.5.0.3, camera 10.5.0.10), for the
// camera's web API without a VPN or the Android network stack. One connection at a
// time, one request and its whole reply per connection (HTTP with "Connection: close"):
// connect, send the request, receive in order until the camera closes or the reply is
// complete, close. Lost segments are recovered by retransmission (go-back-N on our
// side, duplicate ACKs and the camera's retransmission on its side).
//
// Threads: exchange() blocks the caller (the camera settings worker); onTunnelPayload()
// runs on the session worker; send_ip may be called from both and must only queue.
class TunnelTcpClient
{
public:
    // Sends one IPv4 packet into the tunnel (towards the camera).
    using SendIp = std::function<bool(const uint8_t*, size_t)>;

    TunnelTcpClient(uint32_t local_ip, uint32_t remote_ip, SendIp send_ip);

    // One decrypted tunnel payload from the camera: [2-byte big-endian length][IPv4
    // packet] records; packets other than TCP from the camera to us are ignored.
    void onTunnelPayload(const uint8_t* data, size_t size);

    // Connects to the camera's port, sends request and returns the bytes the camera
    // sent until it closed (or until is_complete(reply) returned true). False with
    // error on timeout, reset, cancel or a reply over kMaxReply.
    bool exchange(uint16_t port,
                  const std::string& request,
                  std::string& reply,
                  std::chrono::milliseconds timeout,
                  const std::atomic<bool>* cancel,
                  const std::function<bool(const std::string&)>& is_complete,
                  std::string& error);

    // Builds one IPv4/TCP segment with valid checksums (also used by the tests' peer).
    static std::vector<uint8_t> buildSegment(uint32_t source_ip,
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
                                             uint16_t ip_id);

    // Segments sent (including retransmissions and ACKs) and retransmitted.
    uint64_t segmentsSent() const;
    uint64_t retransmissions() const;

    static constexpr uint8_t kFin = 0x01;
    static constexpr uint8_t kSyn = 0x02;
    static constexpr uint8_t kRst = 0x04;
    static constexpr uint8_t kPsh = 0x08;
    static constexpr uint8_t kAck = 0x10;
    // Largest reply kept (the camera's config.json is ~7 KB).
    static constexpr size_t kMaxReply = 256 * 1024;
    // Our MSS: the camera's tunnel MTU is 1443, and smaller segments lose less to FEC.
    static constexpr uint16_t kMss = 1200;
    static constexpr uint16_t kWindow = 16384;

private:
    //===================================================================================
    //===================================================================================
    // Connection state of the current exchange.
    enum class State
    {
        Closed,
        SynSent,
        Established,
        // The camera reset the connection.
        Reset,
    };

    using Clock = std::chrono::steady_clock;

    // Sends a segment of the current connection (m_mutex held).
    void sendLocked(uint32_t seq, uint8_t flags, const uint8_t* data, size_t size);
    void onSegmentLocked(const uint8_t* tcp, size_t tcp_size);
    // Sends request bytes from snd_nxt while the window allows (m_mutex held).
    void sendDataLocked(const std::string& request);

    const uint32_t m_local_ip;
    const uint32_t m_remote_ip;
    SendIp m_send_ip;
    // One exchange at a time.
    std::mutex m_exchange_mutex;

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    State m_state = State::Closed;
    uint16_t m_local_port = 0;
    uint16_t m_remote_port = 0;
    uint16_t m_next_port = 0;
    uint16_t m_ip_id = 1;
    uint32_t m_iss = 0;
    uint32_t m_snd_una = 0;
    uint32_t m_snd_nxt = 0;
    // Highest sequence number sent (snd_nxt goes back on a retransmission).
    uint32_t m_snd_max = 0;
    uint32_t m_rcv_nxt = 0;
    uint32_t m_peer_window = 0;
    uint16_t m_peer_mss = 536;
    bool m_fin_received = false;
    bool m_overflow = false;
    std::string m_reply;
    uint64_t m_segments_sent = 0;
    uint64_t m_retransmissions = 0;
};

}
