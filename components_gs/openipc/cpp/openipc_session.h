#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "openipc_access_unit.h"
#include "openipc_wfb_link.h"

class BufferedPacketQueue;
class H26XParser;

namespace gs::openipc
{

class OpenIpcVideoDecoder;
class OpenIpcTelemetry;
class OpenIpcMp4Recorder;

//===================================================================================
//===================================================================================
// Ground-side OpenIPC session: owns the received-frame queue and the worker thread that
// runs wfb-ng decryption/FEC (WFB-ng source), RTP depacketizing, access-unit assembly,
// decoding, recording, telemetry parsing and the adaptive-link reports. The receiving
// thread only copies frames (enqueueFrame) or datagrams (enqueueDatagram, UDP source) in;
// nothing here runs on it.
class OpenIpcSession
{
public:
    //===================================================================================
    //===================================================================================
    // Settings applied at start().
    struct Config
    {
        //===================================================================================
        //===================================================================================
        // Where the camera's stream comes from: wfb-ng radio frames, or plain UDP
        // datagrams (OpenIPC APFPV: RTP video and telemetry over the camera's Wi-Fi).
        enum class Source
        {
            Wfb,
            Udp,
        };
        Source source = Source::Wfb;
        // UDP source: asks the camera for a key frame (a recording starts at the next
        // one). Called on the worker thread; must not block.
        std::function<void()> request_keyframe;
        // Receives every camera-to-GS telemetry datagram (for the GS UART and the BLE
        // telemetry share). Called on the worker thread.
        std::function<void(const uint8_t*, size_t)> telemetry_out;
        // WFB-ng source: receives every decrypted payload of the camera's IP tunnel
        // (wfb_tun records, see TunnelTcpClient). Called on the worker thread.
        std::function<void(const uint8_t*, size_t)> tunnel_in;
        std::string key_path;
        uint32_t link_id = kDefaultLinkId;
        bool adaptive_link = true;
        bool fec_adaptation = true;
        OpenIpcWfbLink::TxParams tx = {};
    };

    //===================================================================================
    //===================================================================================
    // Snapshot for the overlay, the menu and tests.
    struct Status
    {
        bool running = false;
        bool link_ready = false;
        std::string link_error;
        OpenIpcWfbLink::Counters link = {};
        uint64_t queued_frames = 0;
        uint64_t dropped_frames = 0;
        uint64_t rtp_packets = 0;
        uint64_t access_units = 0;
        uint64_t decoded_frames = 0;
        int video_width = 0;
        int video_height = 0;
        bool video_h265 = false;
        bool decoder_configured = false;
        // Decoder in use ("Rockchip MPP", "FFmpeg hevc", "MediaCodec"), empty before one.
        std::string video_decoder;
        uint32_t video_kbps = 0;
        uint32_t frames_per_second = 0;
        int rssi_dbm = 0;
        WfbAdapterRssi adapter_rssi;
        uint64_t alink_reports = 0;
        // Telemetry bytes: camera to GS (forwarded to UART / BLE), GS to camera (sent),
        // GS to camera that could not go out (no wfb-ng link, e.g. the UDP source).
        uint64_t telemetry_down_bytes = 0;
        uint64_t telemetry_up_bytes = 0;
        uint64_t telemetry_up_dropped = 0;
        // Time of the last decoded-video access unit (steady clock), 0 before the first.
        int64_t last_video_ms = 0;
    };

    // Inject one radio frame (radiotap + 802.11 header + payload) through the adapter.
    using InjectFrame = std::function<bool(const uint8_t*, size_t)>;

    //===================================================================================
    //===================================================================================
    // What a UDP-source datagram carries.
    enum class DatagramKind
    {
        VideoRtp,
        Telemetry,
    };

    OpenIpcSession();
    ~OpenIpcSession();

    void start(const Config& config, InjectFrame inject);
    void stop();
    bool isRunning() const;

    // libusb RX thread: copies the frame into the bounded queue.
    void enqueueFrame(const uint8_t* frame,
                      size_t size,
                      bool fcs_present,
                      const uint8_t rssi_raw[2],
                      const int8_t snr[2],
                      int input_dbm,
                      int channel,
                      size_t adapter_index);
    // UDP source: copies one datagram from the camera into the bounded queue.
    // input_dbm is the signal of the radio that received it (0: unknown).
    void enqueueDatagram(DatagramKind kind, const uint8_t* data, size_t size, int input_dbm);
    // Any thread: queues GS-to-camera telemetry bytes (at most
    // OpenIpcWfbLink::kMaxTelemetryPayload per call); the worker sends them.
    void sendTelemetryUplink(const uint8_t* data, size_t size);
    // Any thread: queues one IPv4 packet for the camera's tunnel (WFB-ng source); the
    // worker sends it. False when the session does not run.
    bool sendTunnelIp(const uint8_t* packet, size_t size);

    //===================================================================================
    //===================================================================================
    // Frames received on the watched channel since watchChannel() (channel search).
    struct ChannelStats
    {
        // wfb-ng frames of any link.
        uint64_t wfb_frames = 0;
        // Frames with our link id on a radio port the GS receives.
        uint64_t link_frames = 0;
        // Of those, packets that authenticated with gs.key.
        uint64_t authenticated = 0;
    };
    // Starts counting frames received on channel (frames tagged with any other channel,
    // or received during a retune, are not counted).
    void watchChannel(int channel);
    ChannelStats channelStats() const;

    void setAdaptiveLinkEnabled(bool enabled);
    // Applied on the worker thread, which owns the link.
    void setFecAdaptationEnabled(bool enabled);
    void setTxParams(const OpenIpcWfbLink::TxParams& params);
    // While a recording plays back, live video must not take the decoder output.
    void setLiveVideoSuspended(bool suspended);

    // Recording of the received stream (MP4, no re-encoding).
    bool startRecording(int fd, const std::string& path);
    // The camera changed the stream (a new resolution): the recording goes on once
    // continueRecording() brings its next file.
    bool recordingNeedsNextFile() const;
    bool continueRecording(int fd, const std::string& path);
    // False when the end of the file could not be written.
    bool stopRecording();
    bool isRecording() const;

    Status status() const;
    OpenIpcTelemetry& telemetry();
    const OpenIpcTelemetry& telemetry() const;

private:
    //===================================================================================
    //===================================================================================
    // One frame (or UDP-source datagram) copied off the receiving thread.
    struct QueuedFrame
    {
        //===================================================================================
        //===================================================================================
        // What data holds.
        enum class Kind
        {
            RadioFrame,
            VideoRtp,
            Telemetry,
            // GS-to-camera telemetry to send.
            TelemetryUplink,
            // IPv4 packet to send through the tunnel.
            TunnelIp,
        };
        Kind kind = Kind::RadioFrame;
        std::vector<uint8_t> data;
        bool fcs_present = true;
        uint8_t rssi_raw[2] = {0, 0};
        int8_t snr[2] = {0, 0};
        int input_dbm = 0;
        size_t adapter_index = 0;
        int channel = 0;
    };

    // Takes a recycled queue entry (or a new one), dropping the oldest when full.
    QueuedFrame takeQueueSlotLocked();
    void run();
    void onVideoRtp(const uint8_t* data, size_t size);
    void onRtpInOrder(const uint8_t* data, size_t size);
    void onAccessUnit(AccessUnit&& unit);
    void onTelemetry(const uint8_t* data, size_t size);
    void sendTelemetryNow(const uint8_t* data, size_t size);
    void periodicWork(std::chrono::steady_clock::time_point now);

    Config m_config;
    InjectFrame m_inject;
    std::unique_ptr<OpenIpcWfbLink> m_link;
    std::unique_ptr<BufferedPacketQueue> m_rtp_queue;
    std::unique_ptr<H26XParser> m_parser;
    AccessUnitAssembler m_assembler;
    std::unique_ptr<OpenIpcVideoDecoder> m_decoder;
    std::unique_ptr<OpenIpcTelemetry> m_telemetry;
    std::unique_ptr<OpenIpcMp4Recorder> m_recorder;

    mutable std::mutex m_queue_mutex;
    std::condition_variable m_queue_cv;
    std::deque<QueuedFrame> m_queue;
    std::vector<QueuedFrame> m_free_frames;
    bool m_stop = false;
    std::thread m_thread;
    std::atomic<bool> m_running = {false};
    std::atomic<bool> m_adaptive_link = {true};
    std::atomic<bool> m_fec_adaptation = {true};
    std::atomic<bool> m_fec_adaptation_dirty = {false};
    std::atomic<bool> m_live_video_suspended = {false};
    std::atomic<bool> m_tx_params_dirty = {false};
    // Set by startRecording (UI thread); the worker passes it to the link.
    std::atomic<bool> m_keyframe_requested = {false};
    OpenIpcWfbLink::TxParams m_pending_tx_params;

    mutable std::mutex m_status_mutex;
    Status m_status;
    std::atomic<uint64_t> m_dropped_frames = {0};
    std::atomic<uint64_t> m_queued_frames = {0};
    std::atomic<int> m_last_input_dbm = {0};
    mutable std::mutex m_watch_mutex;
    int m_watched_channel = 0;
    ChannelStats m_channel_stats;
    uint64_t m_rtp_packets = 0;
    // UDP source: RTP packets missing from the sequence (no FEC there to count losses).
    uint64_t m_rtp_lost = 0;
    int32_t m_last_rtp_sequence = -1;
    uint64_t m_access_units = 0;
    uint64_t m_video_bytes_window = 0;
    uint32_t m_frames_window = 0;
    WfbAdapterRssi m_adapter_rssi;
    uint64_t m_alink_reports = 0;
    uint64_t m_telemetry_down_bytes = 0;
    uint64_t m_telemetry_up_bytes = 0;
    uint64_t m_telemetry_up_dropped = 0;
    int64_t m_last_video_ms = 0;
    std::chrono::steady_clock::time_point m_last_stats_tp;
    std::chrono::steady_clock::time_point m_last_alink_tp;
    std::chrono::steady_clock::time_point m_last_session_key_tp;
    std::chrono::steady_clock::time_point m_last_rx_tp;
};

}
