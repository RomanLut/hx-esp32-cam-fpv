#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "openipc_wfb_frame.h"

class Transmitter;
class FecChangeController;

namespace gs::openipc
{

class CallbackAggregator;
class RadioTransmitter;

//===================================================================================
//===================================================================================
// wfb-ng link on the ground side: decrypts and FEC-decodes received frames per radio
// port with PixelPilot's wfb-ng Aggregator, and encrypts/FEC-encodes tunnel and
// telemetry packets towards the camera with PixelPilot's Transmitter. Not thread-safe: one worker thread
// (OpenIpcSession) calls every method.
class OpenIpcWfbLink
{
public:
    //===================================================================================
    //===================================================================================
    // Consumers of decoded payloads and the radio used for transmission.
    struct Callbacks
    {
        std::function<void(const uint8_t*, size_t)> video_rtp;
        std::function<void(const uint8_t*, size_t)> telemetry;
        std::function<void(const uint8_t*, size_t)> tunnel;
        // Sends one complete radio frame (radiotap + 802.11 header + payload).
        std::function<bool(const uint8_t*, size_t)> inject_frame;
    };

    //===================================================================================
    //===================================================================================
    // Radio parameters of transmitted frames.
    struct TxParams
    {
        uint8_t mcs_index = 1;
        int bandwidth_mhz = 20;
        bool stbc = false;
        bool ldpc = false;
    };

    //===================================================================================
    //===================================================================================
    // Cumulative link counters since init, and the FEC of the video stream.
    struct Counters
    {
        uint64_t frames_matched = 0;
        uint64_t video_packets = 0;
        uint64_t video_decrypt_errors = 0;
        uint64_t video_fec_recovered = 0;
        uint64_t video_lost = 0;
        // Data packets and all packets of a FEC block in the camera's current video
        // session, 0 before its first session key.
        uint32_t video_fec_k = 0;
        uint32_t video_fec_n = 0;
        uint64_t video_outgoing = 0;
        uint64_t video_bytes = 0;
        uint64_t telemetry_packets = 0;
        uint64_t tunnel_rx_packets = 0;
        uint64_t tunnel_tx_packets = 0;
        uint64_t telemetry_tx_packets = 0;
        uint64_t tx_frames_failed = 0;
    };

    OpenIpcWfbLink();
    ~OpenIpcWfbLink();

    bool init(const std::string& key_path, uint32_t link_id, Callbacks callbacks, std::string& error);
    void shutdown();
    bool isReady() const;

    // What a received frame turned out to be.
    enum class FrameResult
    {
        // Not wfb-ng, another link id or a radio port the GS does not receive.
        NotOurs,
        // Our link id, but the packet did not decrypt or authenticate with gs.key
        // (another camera with the same link id, or data before its session key).
        Unauthenticated,
        // A session key or data packet that authenticated with gs.key.
        Authenticated,
    };

    FrameResult processFrame(const uint8_t* frame,
                             size_t size,
                             bool fcs_present,
                             const uint8_t rssi_raw[2],
                             const int8_t snr[2]);
    // Moves aggregator counters into Counters and SignalQualityCalculator (once per second).
    void collectStatistics();
    const Counters& counters() const;

    void setTxParams(const TxParams& params);
    bool sendTunnelIpPacket(const uint8_t* ip_packet, size_t size);
    // Sends one telemetry datagram (MAVLink or MSP bytes from the GS UART, HXRC or the
    // BLE share) to the camera's telemetry receiver; at most kMaxTelemetryPayload bytes.
    bool sendTelemetry(const uint8_t* data, size_t size);
    static constexpr size_t kMaxTelemetryPayload = 1024;
    // Tunnel addresses of OpenIPC's wfb_tun: the camera is 10.5.0.10, the ground 10.5.0.3.
    static constexpr uint32_t kGroundTunnelIp = 0x0A050003;
    static constexpr uint32_t kCameraTunnelIp = 0x0A05000A;
    // Announces the session keys of the tunnel and telemetry transmitters; wfb-ng
    // receivers need them about once per second.
    void announceSessionKeys();

    // Adaptive link (OpenIPC alink): one report towards 10.5.0.10:9999 via the tunnel.
    bool sendAdaptiveLinkReport();
    void setFecAdaptationEnabled(bool enabled);
    // Asks the camera for one keyframe with the next report (new IDR request code).
    void requestKeyframe();
    // The text PixelPilot sends; exposed for tests and the link status menu.
    std::string buildAdaptiveLinkReportText();
    static std::vector<uint8_t> wrapUdpInIpv4(const uint8_t* payload,
                                              size_t size,
                                              uint32_t source_ip,
                                              uint16_t source_port,
                                              uint32_t destination_ip,
                                              uint16_t destination_port,
                                              uint16_t ip_id);

private:
    friend class RadioTransmitter;
    bool injectRadioPayload(const uint8_t* payload, size_t size, uint32_t channel_id);

    Callbacks m_callbacks;
    uint32_t m_link_id = kDefaultLinkId;
    std::unique_ptr<CallbackAggregator> m_video;
    std::unique_ptr<CallbackAggregator> m_telemetry;
    std::unique_ptr<CallbackAggregator> m_tunnel;
    std::unique_ptr<RadioTransmitter> m_tunnel_tx;
    std::unique_ptr<RadioTransmitter> m_telemetry_tx;
    std::unique_ptr<FecChangeController> m_fec_change;
    TxParams m_tx_params;
    std::vector<uint8_t> m_radiotap;
    uint16_t m_tx_sequence = 0;
    uint16_t m_ip_id = 1;
    // IDR request code sent in the reports. alink sends one keyframe per new code;
    // it changes when PixelPilot's code changes (packet loss) or on requestKeyframe().
    std::string m_idr_code;
    std::string m_last_quality_idr_code;
    uint32_t m_idr_counter = 0;
    bool m_keyframe_requested = false;
    Counters m_counters;
};

}
