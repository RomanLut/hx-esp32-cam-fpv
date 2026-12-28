#include "openipc_wfb_link.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>

#include "FecChangeController.h"
#include "Log.h"
#include "SignalQualityCalculator.h"
#include "TxFrame.h"
#include "src/ieee80211_radiotap.h"
#include "src/rx.hpp"
#include "src/wifibroadcast.hpp"

namespace gs::openipc
{

namespace
{

constexpr uint16_t kAlinkPort = 9999;
constexpr uint16_t kAlinkSourcePort = 9998;

// FEC bump thresholds (packets per second): PixelPilot's defaults.
constexpr int kLostToFec5 = 2;
constexpr int kRecoveredToFec4 = 30;
constexpr int kRecoveredToFec3 = 24;
constexpr int kRecoveredToFec2 = 14;
constexpr int kRecoveredToFec1 = 8;

// Tunnel FEC as PixelPilot's TxFrame: one data packet, four parity packets.
constexpr int kTunnelFecK = 1;
constexpr int kTunnelFecN = 5;

// Telemetry FEC as wfb-ng's ground station mavlink stream: one data, one parity packet.
constexpr int kTelemetryFecK = 1;
constexpr int kTelemetryFecN = 2;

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
// RFC 791 header checksum.
uint16_t ipChecksum(const uint8_t* data, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
    {
        sum += (static_cast<uint32_t>(data[i]) << 8) | data[i + 1];
    }
    if ((len & 1U) != 0)
    {
        sum += static_cast<uint32_t>(data[len - 1]) << 8;
    }
    while ((sum >> 16) != 0)
    {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

}

//===================================================================================
//===================================================================================
// Reads the FEC block size of a wfb-ng Aggregator. It is private there, and the wfb-ng
// sources are used unmodified; an explicit instantiation may name private members, and
// the friend functions it defines pass them on.
int aggregatorFecK(const Aggregator& aggregator);
int aggregatorFecN(const Aggregator& aggregator);

template <int Aggregator::*K, int Aggregator::*N>
struct AggregatorFecAccess
{
    friend int aggregatorFecK(const Aggregator& aggregator)
    {
        return aggregator.*K;
    }

    friend int aggregatorFecN(const Aggregator& aggregator)
    {
        return aggregator.*N;
    }
};

template struct AggregatorFecAccess<&Aggregator::fec_k, &Aggregator::fec_n>;

//===================================================================================
//===================================================================================
// wfb-ng Aggregator whose decoded packets go to a callback instead of a UDP socket.
class CallbackAggregator final : public Aggregator
{
public:
    CallbackAggregator(const std::string& key_path,
                       uint32_t channel_id,
                       std::function<void(const uint8_t*, size_t)> sink)
        : Aggregator(key_path, 0, channel_id),
          m_sink(std::move(sink))
    {
    }

    void dump_stats() override
    {
    }

protected:
    void send_to_socket(const uint8_t* payload, uint16_t packet_size) override
    {
        if (m_sink)
        {
            m_sink(payload, packet_size);
        }
    }

private:
    std::function<void(const uint8_t*, size_t)> m_sink;
};

//===================================================================================
//===================================================================================
// wfb-ng Transmitter of one radio port whose encrypted fragments go out through the
// GS's USB adapter.
class RadioTransmitter final : public Transmitter
{
public:
    RadioTransmitter(OpenIpcWfbLink& link, int fec_k, int fec_n, const std::string& key_path, uint32_t channel_id)
        : Transmitter(fec_k, fec_n, key_path, 0, channel_id),
          m_link(link),
          m_channel_id(channel_id)
    {
    }

    void selectOutput(int /* idx */) override
    {
    }

    void dumpStats(FILE* /* fp */,
                   uint64_t /* ts */,
                   uint32_t& /* injected_packets */,
                   uint32_t& /* dropped_packets */,
                   uint32_t& /* injected_bytes */) override
    {
    }

protected:
    void injectPacket(const uint8_t* buf, size_t size) override
    {
        m_link.injectRadioPayload(buf, size, m_channel_id);
    }

private:
    OpenIpcWfbLink& m_link;
    const uint32_t m_channel_id;
};

//===================================================================================
//===================================================================================
// Creates an idle link; init() opens the key and builds the aggregators.
OpenIpcWfbLink::OpenIpcWfbLink()
    : m_fec_change(std::make_unique<FecChangeController>())
{
    setTxParams(m_tx_params);
}

//===================================================================================
//===================================================================================
// Releases aggregators and the transmitter.
OpenIpcWfbLink::~OpenIpcWfbLink()
{
    shutdown();
}

//===================================================================================
//===================================================================================
// Builds the aggregators for video, telemetry and tunnel plus the tunnel and telemetry
// transmitters.
// wfb-ng's constructors read the key file and throw on a missing or short key; the error
// text is returned so the GS can show it instead of failing silently.
bool OpenIpcWfbLink::init(const std::string& key_path, uint32_t link_id, Callbacks callbacks, std::string& error)
{
    shutdown();
    m_callbacks = std::move(callbacks);
    m_link_id = link_id;
    m_counters = {};
    if (sodium_init() < 0)
    {
        error = "libsodium init failed";
        return false;
    }
    try
    {
        m_video = std::make_unique<CallbackAggregator>(
            key_path, makeChannelId(link_id, kVideoRadioPort), m_callbacks.video_rtp);
        m_telemetry = std::make_unique<CallbackAggregator>(
            key_path, makeChannelId(link_id, kTelemetryRxRadioPort), m_callbacks.telemetry);
        m_tunnel = std::make_unique<CallbackAggregator>(
            key_path, makeChannelId(link_id, kTunnelRxRadioPort), m_callbacks.tunnel);
        m_tunnel_tx = std::make_unique<RadioTransmitter>(
            *this, kTunnelFecK, kTunnelFecN, key_path, makeChannelId(link_id, kTunnelTxRadioPort));
        m_telemetry_tx = std::make_unique<RadioTransmitter>(
            *this, kTelemetryFecK, kTelemetryFecN, key_path, makeChannelId(link_id, kTelemetryTxRadioPort));
    }
    catch (const std::exception& e)
    {
        error = e.what();
        LOGE("OpenIPC wfb-ng link init failed: {}", error);
        shutdown();
        return false;
    }
    LOGI("OpenIPC wfb-ng link ready, link id {}", link_id);
    return true;
}

//===================================================================================
//===================================================================================
// Drops every wfb-ng object; isReady() is false afterwards.
void OpenIpcWfbLink::shutdown()
{
    m_tunnel_tx.reset();
    m_telemetry_tx.reset();
    m_video.reset();
    m_telemetry.reset();
    m_tunnel.reset();
}

//===================================================================================
//===================================================================================
// Reports whether init() succeeded.
bool OpenIpcWfbLink::isReady() const
{
    return m_video != nullptr;
}

//===================================================================================
//===================================================================================
// Routes one raw 802.11 frame to the aggregator of its radio port and reports whether
// it authenticated with gs.key.
OpenIpcWfbLink::FrameResult OpenIpcWfbLink::processFrame(const uint8_t* frame,
                                                         size_t size,
                                                         bool fcs_present,
                                                         const uint8_t rssi_raw[2],
                                                         const int8_t snr[2])
{
    if (!isReady())
    {
        return FrameResult::NotOurs;
    }
    WfbFrameView view;
    if (!parseWfbFrame(frame, size, fcs_present, view))
    {
        return FrameResult::NotOurs;
    }
    if ((view.channel_id >> 8) != m_link_id)
    {
        return FrameResult::NotOurs;
    }

    uint8_t antenna[RX_ANT_MAX] = {0, 1, 0, 0};
    int8_t rssi[RX_ANT_MAX] = {static_cast<int8_t>(rssi_raw[0]), static_cast<int8_t>(rssi_raw[1]), 0, 0};
    int8_t noise[RX_ANT_MAX] = {0, 0, 0, 0};
    CallbackAggregator* aggregator = nullptr;
    switch (static_cast<uint8_t>(view.channel_id & 0xff))
    {
    case kVideoRadioPort:
        aggregator = m_video.get();
        SignalQualityCalculator::get_instance().add_rssi(rssi_raw[0], rssi_raw[1]);
        SignalQualityCalculator::get_instance().add_snr(snr[0], snr[1]);
        m_counters.video_bytes += view.payload_size;
        break;

    case kTelemetryRxRadioPort:
        aggregator = m_telemetry.get();
        break;

    case kTunnelRxRadioPort:
        aggregator = m_tunnel.get();
        break;

    default:
        return FrameResult::NotOurs;
    }
    m_counters.frames_matched++;
    // The aggregator counts accepted session keys (also a repeat of the current one) and
    // decrypted data packets; nothing else proves the packet was made with our key.
    const uint64_t authenticated_before = static_cast<uint64_t>(aggregator->count_p_session) + aggregator->count_p_data;
    try
    {
        aggregator->process_packet(view.payload, view.payload_size, 0, antenna, rssi, noise, 0, 0, 0, nullptr);
    }
    catch (const std::exception& e)
    {
        LOGW("wfb-ng aggregator rejected a frame: {}", e.what());
        return FrameResult::Unauthenticated;
    }
    const uint64_t authenticated_after = static_cast<uint64_t>(aggregator->count_p_session) + aggregator->count_p_data;
    return authenticated_after > authenticated_before ? FrameResult::Authenticated : FrameResult::Unauthenticated;
}

//===================================================================================
//===================================================================================
// Moves aggregator counters into Counters and the adaptive-link quality calculator.
// PixelPilot does this from its 1 s Java stats timer; without it the calculator reports
// its {300, 300} "no data" FEC figures and alink would raise FEC constantly.
void OpenIpcWfbLink::collectStatistics()
{
    if (!isReady())
    {
        return;
    }
    SignalQualityCalculator::get_instance().add_fec_data(
        m_video->count_p_all, m_video->count_p_fec_recovered, m_video->count_p_lost);
    m_counters.video_packets += m_video->count_p_all;
    m_counters.video_decrypt_errors += m_video->count_p_dec_err;
    m_counters.video_fec_recovered += m_video->count_p_fec_recovered;
    m_counters.video_lost += m_video->count_p_lost;
    m_counters.video_outgoing += m_video->count_p_outgoing;
    // -1 before the first session key. A FEC change on the camera starts a new session.
    m_counters.video_fec_k = static_cast<uint32_t>(std::max(0, aggregatorFecK(*m_video)));
    m_counters.video_fec_n = static_cast<uint32_t>(std::max(0, aggregatorFecN(*m_video)));
    m_counters.telemetry_packets += m_telemetry->count_p_outgoing;
    m_counters.tunnel_rx_packets += m_tunnel->count_p_outgoing;
    m_video->clear_stats();
    m_telemetry->clear_stats();
    m_tunnel->clear_stats();
}

//===================================================================================
//===================================================================================
// Returns the cumulative counters.
const OpenIpcWfbLink::Counters& OpenIpcWfbLink::counters() const
{
    return m_counters;
}

//===================================================================================
//===================================================================================
// Rebuilds the HT radiotap header used for every transmitted frame.
void OpenIpcWfbLink::setTxParams(const TxParams& params)
{
    m_tx_params = params;
    m_radiotap.assign(radiotap_header_ht, radiotap_header_ht + sizeof(radiotap_header_ht));
    uint8_t flags = params.bandwidth_mhz >= 40 ? IEEE80211_RADIOTAP_MCS_BW_40 : IEEE80211_RADIOTAP_MCS_BW_20;
    if (params.stbc)
    {
        flags |= IEEE80211_RADIOTAP_MCS_STBC_1 << IEEE80211_RADIOTAP_MCS_STBC_SHIFT;
    }
    if (params.ldpc)
    {
        flags |= IEEE80211_RADIOTAP_MCS_FEC_LDPC;
    }
    m_radiotap[MCS_FLAGS_OFF] = flags;
    m_radiotap[MCS_IDX_OFF] = params.mcs_index;
}

//===================================================================================
//===================================================================================
// Encrypts and FEC-encodes one IP packet for the camera's wfb_tun. wfb_tun expects the
// tunnel framing of OpenIPC's tunnel: a 2-byte big-endian length before the packet.
bool OpenIpcWfbLink::sendTunnelIpPacket(const uint8_t* ip_packet, size_t size)
{
    if (!m_tunnel_tx || ip_packet == nullptr || size == 0 || size > 0xffff)
    {
        return false;
    }
    std::vector<uint8_t> framed(size + 2);
    put16(framed.data(), static_cast<uint16_t>(size));
    std::memcpy(framed.data() + 2, ip_packet, size);
    try
    {
        m_tunnel_tx->sendPacket(framed.data(), framed.size(), 0);
    }
    catch (const std::exception& e)
    {
        LOGW("wfb-ng tunnel TX failed: {}", e.what());
        return false;
    }
    m_counters.tunnel_tx_packets++;
    return true;
}

//===================================================================================
//===================================================================================
// Encrypts and FEC-encodes one telemetry datagram for the camera's wfb_rx (radio port
// 0x90). wfb_rx forwards each packet as one UDP datagram, so no framing is added.
bool OpenIpcWfbLink::sendTelemetry(const uint8_t* data, size_t size)
{
    if (!m_telemetry_tx || data == nullptr || size == 0 || size > kMaxTelemetryPayload)
    {
        return false;
    }
    try
    {
        m_telemetry_tx->sendPacket(data, size, 0);
    }
    catch (const std::exception& e)
    {
        LOGW("wfb-ng telemetry TX failed: {}", e.what());
        return false;
    }
    m_counters.telemetry_tx_packets++;
    return true;
}

//===================================================================================
//===================================================================================
// Sends the session key packets of the tunnel and telemetry transmitters.
void OpenIpcWfbLink::announceSessionKeys()
{
    if (!m_tunnel_tx || !m_telemetry_tx)
    {
        return;
    }
    try
    {
        m_tunnel_tx->sendSessionKey();
        m_telemetry_tx->sendSessionKey();
    }
    catch (const std::exception& e)
    {
        LOGW("wfb-ng session key TX failed: {}", e.what());
    }
}

//===================================================================================
//===================================================================================
// Sends one encrypted wfb-ng fragment of the given channel (link id + radio port) as a
// radio frame.
bool OpenIpcWfbLink::injectRadioPayload(const uint8_t* payload, size_t size, uint32_t channel_id)
{
    if (!m_callbacks.inject_frame)
    {
        return false;
    }
    std::vector<uint8_t> frame(m_radiotap.size() + kIeee80211HeaderSize + size);
    std::memcpy(frame.data(), m_radiotap.data(), m_radiotap.size());
    // PixelPilot's TxFrame sends RTS-typed frames (FRAME_TYPE_RTS); OpenIPC's wfb_rx
    // matches the address fields only.
    writeWfbIeeeHeader(frame.data() + m_radiotap.size(),
                       FRAME_TYPE_RTS,
                       channel_id,
                       m_tx_sequence);
    m_tx_sequence = static_cast<uint16_t>(m_tx_sequence + 16);
    std::memcpy(frame.data() + m_radiotap.size() + kIeee80211HeaderSize, payload, size);
    const bool sent = m_callbacks.inject_frame(frame.data(), frame.size());
    if (!sent)
    {
        m_counters.tx_frames_failed++;
    }
    return sent;
}

//===================================================================================
//===================================================================================
// Enables or disables the decaying fec_change hint in the reports.
void OpenIpcWfbLink::setFecAdaptationEnabled(bool enabled)
{
    m_fec_change->setEnabled(enabled);
}

//===================================================================================
//===================================================================================
// Requests one keyframe: the next report carries a new IDR request code.
void OpenIpcWfbLink::requestKeyframe()
{
    m_keyframe_requested = true;
}

//===================================================================================
//===================================================================================
// Same text as PixelPilot's start_link_quality_thread:
// <gs_time>:<score>:<score>:<fec_rec>:<lost>:<score>:<snr>:0:-1:<fec_change>:<idr_code>\n
std::string OpenIpcWfbLink::buildAdaptiveLinkReportText()
{
    const auto quality = SignalQualityCalculator::get_instance().calculate_signal_quality();
    const int score = static_cast<int>(1000.0 + (quality.quality + 1024.0) * 1000.0 / 2048.0);
    if (quality.lost_last_second > kLostToFec5)
    {
        m_fec_change->bump(5);
    }
    else if (quality.recovered_last_second > kRecoveredToFec4)
    {
        m_fec_change->bump(4);
    }
    else if (quality.recovered_last_second > kRecoveredToFec3)
    {
        m_fec_change->bump(3);
    }
    else if (quality.recovered_last_second > kRecoveredToFec2)
    {
        m_fec_change->bump(2);
    }
    else if (quality.recovered_last_second > kRecoveredToFec1)
    {
        m_fec_change->bump(1);
    }
    if (m_idr_code.empty() || quality.idr_code != m_last_quality_idr_code || m_keyframe_requested)
    {
        // One code sequence for both sources: switching between PixelPilot's code and
        // ours would itself look like a new request every time.
        m_last_quality_idr_code = quality.idr_code;
        m_keyframe_requested = false;
        uint32_t value = ++m_idr_counter;
        char code[5] = {};
        for (int i = 0; i < 4; i++)
        {
            code[i] = static_cast<char>('a' + value % 26);
            value /= 26;
        }
        m_idr_code = code;
    }
    char text[160];
    const int n = std::snprintf(text,
                                sizeof(text),
                                "%ld:%d:%d:%d:%d:%d:%f:0:-1:%d:%s\n",
                                static_cast<long>(std::time(nullptr)),
                                score,
                                score,
                                quality.recovered_last_second,
                                quality.lost_last_second,
                                score,
                                quality.snr,
                                m_fec_change->value(),
                                m_idr_code.c_str());
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(text))
    {
        return {};
    }
    return std::string(text, static_cast<size_t>(n));
}

//===================================================================================
//===================================================================================
// Sends one alink report: [4-byte BE length][text] in UDP 9998 -> 10.5.0.10:9999.
bool OpenIpcWfbLink::sendAdaptiveLinkReport()
{
    const std::string text = buildAdaptiveLinkReportText();
    if (text.empty())
    {
        return false;
    }
    std::vector<uint8_t> report(4 + text.size());
    put32(report.data(), static_cast<uint32_t>(text.size()));
    std::memcpy(report.data() + 4, text.data(), text.size());
    const std::vector<uint8_t> ip = wrapUdpInIpv4(report.data(),
                                                  report.size(),
                                                  kGroundTunnelIp,
                                                  kAlinkSourcePort,
                                                  kCameraTunnelIp,
                                                  kAlinkPort,
                                                  m_ip_id++);
    return sendTunnelIpPacket(ip.data(), ip.size());
}

//===================================================================================
//===================================================================================
// Builds an IPv4/UDP packet (no UDP checksum, which IPv4 allows).
std::vector<uint8_t> OpenIpcWfbLink::wrapUdpInIpv4(const uint8_t* payload,
                                                   size_t size,
                                                   uint32_t source_ip,
                                                   uint16_t source_port,
                                                   uint32_t destination_ip,
                                                   uint16_t destination_port,
                                                   uint16_t ip_id)
{
    const size_t ip_len = 20 + 8 + size;
    std::vector<uint8_t> packet(ip_len);
    uint8_t* ip = packet.data();
    uint8_t* udp = ip + 20;
    ip[0] = 0x45;
    ip[1] = 0;
    put16(ip + 2, static_cast<uint16_t>(ip_len));
    put16(ip + 4, ip_id);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = 17;
    put16(ip + 10, 0);
    put32(ip + 12, source_ip);
    put32(ip + 16, destination_ip);
    put16(ip + 10, ipChecksum(ip, 20));
    put16(udp, source_port);
    put16(udp + 2, destination_port);
    put16(udp + 4, static_cast<uint16_t>(8 + size));
    put16(udp + 6, 0);
    if (size > 0)
    {
        std::memcpy(udp + 8, payload, size);
    }
    return packet;
}

}
