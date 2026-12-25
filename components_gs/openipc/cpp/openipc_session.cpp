#include "openipc_session.h"

#include <algorithm>

#include "Log.h"
#include "openipc_mp4_recorder.h"
#include "openipc_telemetry.h"
#ifdef __ANDROID__
#include "BufferedPacketQueue.h"
#include "openipc_video_decoder.h"
#else
#include "LinuxBufferedPacketQueue.h"
#include "linux_openipc_video_decoder.h"
#endif
#include "parser/H26XParser.h"

namespace gs::openipc
{

namespace
{

// Received radio frames waiting for the worker. At the highest OpenIPC bitrates (~30
// Mbit/s, ~2700 frames/s) this is ~0.4 s; more only adds latency after a stall.
constexpr size_t kMaxQueuedFrames = 1024;
constexpr size_t kRtpHeaderSize = 12;
constexpr auto kStatsInterval = std::chrono::seconds(1);
constexpr auto kAlinkInterval = std::chrono::milliseconds(100);
constexpr auto kSessionKeyInterval = std::chrono::seconds(1);
// The camera's wfb_rx needs no tunnel traffic while nothing is received from the camera;
// alink reports stop after this long without a frame (camera off or out of range).
constexpr auto kAlinkRxTimeout = std::chrono::seconds(2);

//===================================================================================
//===================================================================================
// Milliseconds of the steady clock (for "last video" timestamps).
int64_t steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}

//===================================================================================
//===================================================================================
// Creates an idle session.
OpenIpcSession::OpenIpcSession()
    : m_telemetry(std::make_unique<OpenIpcTelemetry>()),
      m_recorder(std::make_unique<OpenIpcMp4Recorder>())
{
}

//===================================================================================
//===================================================================================
// Stops the worker and releases the decoder.
OpenIpcSession::~OpenIpcSession()
{
    stop();
}

//===================================================================================
//===================================================================================
// Builds the wfb-ng link (WFB-ng source) and the video pipeline and starts the worker.
void OpenIpcSession::start(const Config& config, InjectFrame inject)
{
    stop();
    m_config = config;
    m_inject = std::move(inject);
    m_pending_tx_params = config.tx;
    m_adaptive_link.store(config.adaptive_link);
    m_fec_adaptation.store(config.fec_adaptation);
    m_fec_adaptation_dirty.store(false);

    m_rtp_queue = std::make_unique<BufferedPacketQueue>();
    m_parser = std::make_unique<H26XParser>([this](const NALU& nalu)
    {
        m_assembler.pushNalu(nalu.getData(), nalu.getSize(), nalu.IS_H265_PACKET);
    });
    m_parser->onAccessUnitEnd = [this]()
    {
        m_assembler.endAccessUnit();
    };
    m_assembler.reset();
    m_assembler.on_access_unit = [this](AccessUnit&& unit)
    {
        onAccessUnit(std::move(unit));
    };
    m_decoder = std::make_unique<OpenIpcVideoDecoder>();
    if (!m_live_video_suspended.load())
    {
        m_decoder->attach();
    }
    m_telemetry->reset();

    OpenIpcWfbLink::Callbacks callbacks;
    callbacks.video_rtp = [this](const uint8_t* data, size_t size)
    {
        onVideoRtp(data, size);
    };
    callbacks.telemetry = [this](const uint8_t* data, size_t size)
    {
        onTelemetry(data, size);
    };
    callbacks.tunnel = [this](const uint8_t* data, size_t size)
    {
        if (m_config.tunnel_in)
        {
            m_config.tunnel_in(data, size);
        }
    };
    callbacks.inject_frame = [this](const uint8_t* frame, size_t size)
    {
        return m_inject ? m_inject(frame, size) : false;
    };
    std::string error;
    // The UDP source needs no key: the camera's Wi-Fi carries the stream as it is.
    bool link_ready = true;
    if (config.source == Config::Source::Wfb)
    {
        m_link = std::make_unique<OpenIpcWfbLink>();
        link_ready = m_link->init(config.key_path, config.link_id, std::move(callbacks), error);
        if (link_ready)
        {
            m_link->setTxParams(config.tx);
            m_link->setFecAdaptationEnabled(config.fec_adaptation);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_status_mutex);
        m_status = {};
        m_status.running = true;
        m_status.link_ready = link_ready;
        m_status.link_error = error;
    }
    m_rtp_packets = 0;
    m_rtp_lost = 0;
    m_last_rtp_sequence = -1;
    m_access_units = 0;
    m_video_bytes_window = 0;
    m_frames_window = 0;
    m_adapter_rssi = {};
    m_alink_reports = 0;
    m_telemetry_down_bytes = 0;
    m_telemetry_up_bytes = 0;
    m_telemetry_up_dropped = 0;
    m_last_video_ms = 0;
    m_dropped_frames.store(0);
    m_queued_frames.store(0);
    const auto now = std::chrono::steady_clock::now();
    m_last_stats_tp = now;
    m_last_alink_tp = now;
    m_last_session_key_tp = now;
    m_last_rx_tp = now - kAlinkRxTimeout;
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        m_stop = false;
        m_queue.clear();
    }
    m_running.store(true);
    m_thread = std::thread(&OpenIpcSession::run, this);
    if (config.source == Config::Source::Wfb)
    {
        LOGI("OpenIPC session started (link id {}, key {})", config.link_id, config.key_path);
    }
    else
    {
        LOGI("OpenIPC session started (UDP source)");
    }
}

//===================================================================================
//===================================================================================
// Stops the worker, finishes a recording and releases the decoder.
void OpenIpcSession::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        m_stop = true;
    }
    m_queue_cv.notify_all();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    if (!m_running.exchange(false))
    {
        return;
    }
    m_recorder->stop();
    if (m_decoder)
    {
        m_decoder->detach();
    }
    m_decoder.reset();
    m_parser.reset();
    m_rtp_queue.reset();
    m_link.reset();
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        m_queue.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_status_mutex);
        m_status.running = false;
    }
    LOGI("OpenIPC session stopped");
}

//===================================================================================
//===================================================================================
// Reports whether the worker runs.
bool OpenIpcSession::isRunning() const
{
    return m_running.load();
}

//===================================================================================
//===================================================================================
// Takes a recycled queue entry (or a new one), dropping the oldest entry when full.
OpenIpcSession::QueuedFrame OpenIpcSession::takeQueueSlotLocked()
{
    if (m_queue.size() >= kMaxQueuedFrames)
    {
        m_free_frames.push_back(std::move(m_queue.front()));
        m_queue.pop_front();
        m_dropped_frames.fetch_add(1);
    }
    QueuedFrame item;
    if (!m_free_frames.empty())
    {
        item = std::move(m_free_frames.back());
        m_free_frames.pop_back();
    }
    return item;
}

//===================================================================================
//===================================================================================
// libusb RX thread: copies one frame into the bounded queue (oldest dropped when full).
void OpenIpcSession::enqueueFrame(const uint8_t* frame,
                                  size_t size,
                                  bool fcs_present,
                                  const uint8_t rssi_raw[2],
                                  const int8_t snr[2],
                                  int input_dbm,
                                  int channel,
                                  size_t adapter_index)
{
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        if (m_stop || !m_running.load())
        {
            return;
        }
        QueuedFrame item = takeQueueSlotLocked();
        item.kind = QueuedFrame::Kind::RadioFrame;
        item.data.assign(frame, frame + size);
        item.fcs_present = fcs_present;
        item.rssi_raw[0] = rssi_raw[0];
        item.rssi_raw[1] = rssi_raw[1];
        item.snr[0] = snr[0];
        item.snr[1] = snr[1];
        item.input_dbm = input_dbm;
        item.channel = channel;
        item.adapter_index = adapter_index;
        m_queue.push_back(std::move(item));
    }
    m_queued_frames.fetch_add(1);
    m_last_input_dbm.store(input_dbm);
    m_queue_cv.notify_one();
}

//===================================================================================
//===================================================================================
// UDP source: copies one datagram from the camera into the bounded queue.
void OpenIpcSession::enqueueDatagram(DatagramKind kind, const uint8_t* data, size_t size, int input_dbm)
{
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        if (m_stop || !m_running.load())
        {
            return;
        }
        QueuedFrame item = takeQueueSlotLocked();
        item.kind = kind == DatagramKind::VideoRtp ? QueuedFrame::Kind::VideoRtp : QueuedFrame::Kind::Telemetry;
        item.data.assign(data, data + size);
        item.input_dbm = input_dbm;
        item.channel = 0;
        m_queue.push_back(std::move(item));
    }
    m_queued_frames.fetch_add(1);
    if (input_dbm != 0)
    {
        m_last_input_dbm.store(input_dbm);
    }
    m_queue_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Any thread: queues GS-to-camera telemetry bytes for the worker, which owns the link.
void OpenIpcSession::sendTelemetryUplink(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0 || size > OpenIpcWfbLink::kMaxTelemetryPayload)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        if (m_stop || !m_running.load())
        {
            return;
        }
        QueuedFrame item = takeQueueSlotLocked();
        item.kind = QueuedFrame::Kind::TelemetryUplink;
        item.data.assign(data, data + size);
        item.input_dbm = 0;
        item.channel = 0;
        m_queue.push_back(std::move(item));
    }
    m_queue_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Any thread: queues one IPv4 packet for the camera's tunnel.
bool OpenIpcSession::sendTunnelIp(const uint8_t* packet, size_t size)
{
    if (packet == nullptr || size == 0 || size > 0xffff)
    {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        if (m_stop || !m_running.load())
        {
            return false;
        }
        QueuedFrame item = takeQueueSlotLocked();
        item.kind = QueuedFrame::Kind::TunnelIp;
        item.data.assign(packet, packet + size);
        item.input_dbm = 0;
        item.channel = 0;
        m_queue.push_back(std::move(item));
    }
    m_queue_cv.notify_one();
    return true;
}

//===================================================================================
//===================================================================================
// Enables or disables the adaptive-link reports.
void OpenIpcSession::setAdaptiveLinkEnabled(bool enabled)
{
    m_adaptive_link.store(enabled);
}

//===================================================================================
//===================================================================================
// Enables or disables the FEC hint in the adaptive-link reports of the running link.
void OpenIpcSession::setFecAdaptationEnabled(bool enabled)
{
    m_fec_adaptation.store(enabled);
    m_fec_adaptation_dirty.store(true);
}

//===================================================================================
//===================================================================================
// Changes TX radio parameters (applied on the worker thread).
void OpenIpcSession::setTxParams(const OpenIpcWfbLink::TxParams& params)
{
    {
        std::lock_guard<std::mutex> lock(m_queue_mutex);
        m_pending_tx_params = params;
    }
    m_tx_params_dirty.store(true);
}

//===================================================================================
//===================================================================================
// Gives the decoder output to a playback (or takes it back). Live video keeps being
// received and recorded meanwhile.
void OpenIpcSession::setLiveVideoSuspended(bool suspended)
{
    if (m_live_video_suspended.exchange(suspended) == suspended)
    {
        return;
    }
    // Called from the UI thread while the worker may be submitting: the decoder's own
    // mutex serializes attach/detach with submissions.
    if (m_decoder && m_running.load())
    {
        if (suspended)
        {
            m_decoder->detach();
        }
        else
        {
            m_decoder->attach();
        }
    }
}

//===================================================================================
//===================================================================================
// Starts recording into fd (MP4, from the next keyframe, which is requested from the
// camera, through the adaptive link or the UDP source's request_keyframe, so the
// recording does not wait for a whole GOP).
bool OpenIpcSession::startRecording(int fd, const std::string& path)
{
    if (!m_recorder->start(fd, path))
    {
        return false;
    }
    m_keyframe_requested.store(true);
    return true;
}

//===================================================================================
//===================================================================================
// Reports whether the recording waits for its next file.
bool OpenIpcSession::recordingNeedsNextFile() const
{
    return m_recorder->needsNextFile();
}

//===================================================================================
//===================================================================================
// Goes on recording in a new file; owns fd from here on, also when it fails.
bool OpenIpcSession::continueRecording(int fd, const std::string& path)
{
    return m_recorder->continueInto(fd, path);
}

//===================================================================================
//===================================================================================
// Finishes the recording.
bool OpenIpcSession::stopRecording()
{
    return m_recorder->stop();
}

//===================================================================================
//===================================================================================
// Reports whether a recording is running.
bool OpenIpcSession::isRecording() const
{
    return m_recorder->isRecording();
}

//===================================================================================
//===================================================================================
// Returns a snapshot of the session status.
OpenIpcSession::Status OpenIpcSession::status() const
{
    std::lock_guard<std::mutex> lock(m_status_mutex);
    Status status = m_status;
    status.queued_frames = m_queued_frames.load();
    status.dropped_frames = m_dropped_frames.load();
    return status;
}

//===================================================================================
//===================================================================================
// Telemetry receiver (OSD and MAVLink values).
OpenIpcTelemetry& OpenIpcSession::telemetry()
{
    return *m_telemetry;
}

//===================================================================================
//===================================================================================
// Telemetry receiver, read-only.
const OpenIpcTelemetry& OpenIpcSession::telemetry() const
{
    return *m_telemetry;
}

//===================================================================================
//===================================================================================
// Worker thread: drains received frames and runs the periodic link work.
void OpenIpcSession::run()
{
    std::deque<QueuedFrame> batch;
    std::vector<QueuedFrame> done;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(m_queue_mutex);
            for (QueuedFrame& frame : done)
            {
                m_free_frames.push_back(std::move(frame));
            }
            done.clear();
            m_queue_cv.wait_for(lock, std::chrono::milliseconds(20), [this]
            {
                return m_stop || !m_queue.empty();
            });
            if (m_stop)
            {
                break;
            }
            batch.swap(m_queue);
        }
        if (m_tx_params_dirty.exchange(false) && m_link)
        {
            OpenIpcWfbLink::TxParams params;
            {
                std::lock_guard<std::mutex> lock(m_queue_mutex);
                params = m_pending_tx_params;
            }
            m_link->setTxParams(params);
        }
        if (m_fec_adaptation_dirty.exchange(false) && m_link)
        {
            m_link->setFecAdaptationEnabled(m_fec_adaptation.load());
        }
        int watched_channel = 0;
        {
            std::lock_guard<std::mutex> lock(m_watch_mutex);
            watched_channel = m_watched_channel;
        }
        ChannelStats watched;
        bool authenticated = false;
        for (QueuedFrame& frame : batch)
        {
            if (frame.kind == QueuedFrame::Kind::TelemetryUplink)
            {
                sendTelemetryNow(frame.data.data(), frame.data.size());
                done.push_back(std::move(frame));
                continue;
            }
            if (frame.kind == QueuedFrame::Kind::TunnelIp)
            {
                if (m_link && m_link->isReady())
                {
                    m_link->sendTunnelIpPacket(frame.data.data(), frame.data.size());
                }
                done.push_back(std::move(frame));
                continue;
            }
            if (frame.kind != QueuedFrame::Kind::RadioFrame)
            {
                // UDP source: every datagram comes from the joined camera.
                authenticated = true;
                if (frame.kind == QueuedFrame::Kind::VideoRtp)
                {
                    onVideoRtp(frame.data.data(), frame.data.size());
                }
                else
                {
                    onTelemetry(frame.data.data(), frame.data.size());
                }
                done.push_back(std::move(frame));
                continue;
            }
            if (!m_link)
            {
                done.push_back(std::move(frame));
                continue;
            }
            const OpenIpcWfbLink::FrameResult result =
                m_link->processFrame(frame.data.data(), frame.data.size(), frame.fcs_present, frame.rssi_raw, frame.snr);
            // Count both copies of a downlink frame even when FEC needs only one.
            // Zeroed PHY bytes mean the chip supplied no RSSI for this subframe.
            if (result != OpenIpcWfbLink::FrameResult::NotOurs && (frame.rssi_raw[0] || frame.rssi_raw[1]))
            {
                m_adapter_rssi.record(frame.adapter_index, frame.channel, frame.input_dbm);
            }
            authenticated = authenticated || result == OpenIpcWfbLink::FrameResult::Authenticated;
            if (watched_channel != 0 && frame.channel == watched_channel)
            {
                watched.wfb_frames++;
                watched.link_frames += result != OpenIpcWfbLink::FrameResult::NotOurs ? 1 : 0;
                watched.authenticated += result == OpenIpcWfbLink::FrameResult::Authenticated ? 1 : 0;
            }
            done.push_back(std::move(frame));
        }
        batch.clear();
        // Only our camera keeps the uplink (session keys, alink reports) going; any
        // wfb-ng traffic on the channel is not enough.
        if (authenticated)
        {
            m_last_rx_tp = std::chrono::steady_clock::now();
        }
        if (watched.wfb_frames > 0)
        {
            std::lock_guard<std::mutex> lock(m_watch_mutex);
            // Dropped when watchChannel() moved on while this batch was processed.
            if (m_watched_channel == watched_channel)
            {
                m_channel_stats.wfb_frames += watched.wfb_frames;
                m_channel_stats.link_frames += watched.link_frames;
                m_channel_stats.authenticated += watched.authenticated;
            }
        }
        periodicWork(std::chrono::steady_clock::now());
    }
}

//===================================================================================
//===================================================================================
// Starts counting the frames received on channel.
void OpenIpcSession::watchChannel(int channel)
{
    std::lock_guard<std::mutex> lock(m_watch_mutex);
    m_watched_channel = channel;
    m_channel_stats = {};
}

//===================================================================================
//===================================================================================
// Frames received on the watched channel since watchChannel().
OpenIpcSession::ChannelStats OpenIpcSession::channelStats() const
{
    std::lock_guard<std::mutex> lock(m_watch_mutex);
    return m_channel_stats;
}

//===================================================================================
//===================================================================================
// One decrypted video packet (RTP) from the camera.
void OpenIpcSession::onVideoRtp(const uint8_t* data, size_t size)
{
    // RTPPacket reads its header straight out of the buffer without a length check.
    if (size < kRtpHeaderSize)
    {
        return;
    }
    m_rtp_packets++;
    m_video_bytes_window += size;
    const uint16_t sequence = static_cast<uint16_t>((data[2] << 8) | data[3]);
    if (!m_link)
    {
        // UDP source: count the sequence gaps (a reordered packet counts as a gap; a
        // jump of more than half the sequence space is a camera restart, not a loss).
        if (m_last_rtp_sequence >= 0)
        {
            const uint16_t gap = static_cast<uint16_t>(sequence - static_cast<uint16_t>(m_last_rtp_sequence) - 1);
            if (gap < 0x8000)
            {
                m_rtp_lost += gap;
            }
        }
        m_last_rtp_sequence = sequence;
    }
    auto deliver = [this](const uint8_t* packet, std::size_t length)
    {
        onRtpInOrder(packet, length);
    };
    // Bounded reorder buffer (wfb-ng FEC recovery can deliver packets out of order).
    m_rtp_queue->processPacket(sequence, data, size, deliver);
}

//===================================================================================
//===================================================================================
// RTP packet in sequence order: depacketize into NAL units, which take the packet's
// timestamp (the recorder times its samples by it).
void OpenIpcSession::onRtpInOrder(const uint8_t* data, size_t size)
{
    if (size < kRtpHeaderSize)
    {
        return;
    }
    m_assembler.setRtpTimestamp((static_cast<uint32_t>(data[4]) << 24) | (static_cast<uint32_t>(data[5]) << 16) |
                                (static_cast<uint32_t>(data[6]) << 8) | static_cast<uint32_t>(data[7]));
    m_parser->parse_rtp_stream(data, size);
}

//===================================================================================
//===================================================================================
// One complete access unit: decode, record.
void OpenIpcSession::onAccessUnit(AccessUnit&& unit)
{
    m_access_units++;
    if (unit.has_vcl)
    {
        m_frames_window++;
        m_last_video_ms = steadyMs();
    }
    int width = 0;
    int height = 0;
    if (m_decoder)
    {
        const OpenIpcVideoDecoder::Stats stats = m_decoder->stats();
        width = stats.width;
        height = stats.height;
        if (!m_live_video_suspended.load())
        {
            m_decoder->submitAccessUnit(unit, m_assembler);
        }
    }
    m_recorder->writeAccessUnit(unit, m_assembler, width, height);
}

//===================================================================================
//===================================================================================
// One telemetry datagram (msposd MSP or MAVLink): parsed for the OSD and passed on to
// the GS UART / BLE share.
void OpenIpcSession::onTelemetry(const uint8_t* data, size_t size)
{
    m_telemetry->feed(data, size);
    if (m_config.telemetry_out)
    {
        m_config.telemetry_out(data, size);
    }
    m_telemetry_down_bytes += size;
}

//===================================================================================
//===================================================================================
// Sends GS-to-camera telemetry over the wfb-ng link. The UDP source (OpenIPC APFPV)
// has no uplink yet: its bytes are counted as dropped.
void OpenIpcSession::sendTelemetryNow(const uint8_t* data, size_t size)
{
    if (m_link && m_link->isReady() && m_link->sendTelemetry(data, size))
    {
        m_telemetry_up_bytes += size;
        return;
    }
    m_telemetry_up_dropped += size;
}

//===================================================================================
//===================================================================================
// Statistics, adaptive-link reports and session keys (WFB-ng source), key frame
// requests (UDP source).
void OpenIpcSession::periodicWork(std::chrono::steady_clock::time_point now)
{
    const bool camera_heard = now - m_last_rx_tp < kAlinkRxTimeout;
    if (!m_link)
    {
        if (m_keyframe_requested.exchange(false) && m_config.request_keyframe)
        {
            m_config.request_keyframe();
        }
    }
    else if (m_link->isReady() && camera_heard)
    {
        if (now - m_last_session_key_tp >= kSessionKeyInterval)
        {
            m_last_session_key_tp = now;
            m_link->announceSessionKeys();
        }
        const bool keyframe_requested = m_keyframe_requested.exchange(false);
        if (keyframe_requested)
        {
            m_link->requestKeyframe();
        }
        // A keyframe request goes out at once: a recording starts at the next keyframe.
        // The request travels in the adaptive-link report, so with Adaptive Link off a
        // recording starts at the camera's next regular keyframe (one GOP at most).
        if (m_adaptive_link.load() && (keyframe_requested || now - m_last_alink_tp >= kAlinkInterval))
        {
            m_last_alink_tp = now;
            if (m_link->sendAdaptiveLinkReport())
            {
                m_alink_reports++;
            }
        }
    }
    if (now - m_last_stats_tp < kStatsInterval)
    {
        return;
    }
    const float seconds = std::chrono::duration<float>(now - m_last_stats_tp).count();
    m_last_stats_tp = now;
    Status status;
    {
        std::lock_guard<std::mutex> lock(m_status_mutex);
        status = m_status;
    }
    if (m_link)
    {
        m_link->collectStatistics();
        status.link = m_link->counters();
    }
    else
    {
        status.link.video_packets = m_rtp_packets;
        status.link.video_lost = m_rtp_lost;
    }
    status.rtp_packets = m_rtp_packets;
    status.access_units = m_access_units;
    status.video_kbps = seconds > 0.0f ? static_cast<uint32_t>(m_video_bytes_window * 8 / 1000 / seconds) : 0;
    status.frames_per_second = seconds > 0.0f ? static_cast<uint32_t>(m_frames_window / seconds + 0.5f) : 0;
    status.rssi_dbm = camera_heard ? m_last_input_dbm.load() : 0;
    status.adapter_rssi = m_adapter_rssi;
    m_adapter_rssi = {};
    status.alink_reports = m_alink_reports;
    status.telemetry_down_bytes = m_telemetry_down_bytes;
    status.telemetry_up_bytes = m_telemetry_up_bytes;
    status.telemetry_up_dropped = m_telemetry_up_dropped;
    status.last_video_ms = m_last_video_ms;
    if (m_decoder)
    {
        const OpenIpcVideoDecoder::Stats decoder = m_decoder->stats();
        status.decoded_frames = decoder.decoded_frames;
        status.video_width = decoder.width;
        status.video_height = decoder.height;
        status.video_h265 = decoder.h265;
        status.decoder_configured = decoder.configured;
        status.video_decoder = decoder.configured ? decoder.backend : std::string();
    }
    m_video_bytes_window = 0;
    m_frames_window = 0;
    {
        std::lock_guard<std::mutex> lock(m_status_mutex);
        status.running = m_status.running;
        status.link_ready = m_status.link_ready;
        status.link_error = m_status.link_error;
        m_status = status;
    }
}

}
