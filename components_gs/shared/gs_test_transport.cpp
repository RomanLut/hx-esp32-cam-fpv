#include "gs_test_transport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "gs_jpeg_writer.h"
#include "Log.h"
#include "crc.h"
#include "packets.h"
#include "frame_packets_debug.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_shared_state.h"
#include "gs_stats.h"

namespace
{

constexpr uint16_t kTestAirDeviceId = 0x7777;

//===================================================================================
//===================================================================================
// Builds decoder callbacks that feed the shared frame-packet debug overlay.
FecBlockDecoder::Callbacks makeTestDecoderCallbacks()
{
    FecBlockDecoder::Callbacks callbacks = {};
    callbacks.on_packet_received = [](uint32_t block_index, uint32_t packet_index, const uint8_t* packet_data, bool old)
    {
        g_framePacketsDebug.onPacketReceived(block_index, packet_index, packet_data, old);
    };
    callbacks.on_packet_restored = [](uint32_t block_index, uint32_t packet_index, const uint8_t* packet_data)
    {
        g_framePacketsDebug.onPacketRestored(block_index, packet_index, packet_data);
    };
    return callbacks;
}

//===================================================================================
//===================================================================================
// Computes the CRC for a fixed-size air packet header before transport delivery.
template <typename T>
void sealFixedHeaderPacket(T& packet)
{
    packet.crc = 0;
    packet.crc = crc8(0, &packet, sizeof(T));
}

//===================================================================================
//===================================================================================
// Writes an OSD screen of spaces in the run-length code of FlightOSD::update() and returns
// its size. A run has at most 127 characters; count 0 ends the stream.
uint16_t encodeBlankOsd(uint8_t* out)
{
    uint16_t size = 0;
    for (int left = OSD_ROWS * OSD_COLS; left > 0;)
    {
        const int run = std::min(left, 127);
        out[size++] = 0x00;
        out[size++] = static_cast<uint8_t>(run);
        out[size++] = ' ';
        left -= run;
    }
    out[size++] = 0x00;
    out[size++] = 0x00;
    return size;
}

constexpr int kFps = 30;
constexpr size_t kFrameBytes = 9'000'000 / 8 / kFps;
constexpr int kFrameCount = 2 * kFps;
constexpr int kWidth = 1280;
constexpr int kHeight = 720;
using Pixel = std::array<uint8_t, 4>;

//===================================================================================
//===================================================================================
// Draws the same seven bars, lower color strip and grayscale steps as the HTML preview.
void drawBars(std::vector<Pixel>& pixels)
{
    constexpr Pixel colors[] =
    {
        {255,255,255,255}, {236,232,62,255}, {87,196,220,255}, {99,185,68,255},
        {157,84,158,255}, {237,48,52,255}, {34,83,164,255}, {0,0,0,255}
    };
    constexpr int lower[] = {6, 4, 1, 5, 2, 7, 0};
    for (int y = 0; y < kHeight; ++y)
    {
        for (int x = 0; x < kWidth; ++x)
        {
            const int bar = (2 * x + 1) * 7 / (2 * kWidth);
            Pixel& pixel = pixels[y * kWidth + x];
            if (y < 655)
            {
                pixel = colors[y < 539 ? bar : lower[bar]];
            }
            else
            {
                const uint8_t gray = x >= 844 ? 0 : (std::min(x / 60, 11) * 255 + 5) / 11;
                pixel = {gray, gray, gray, 255};
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Encodes the sweep once. Each successive picture paints just the next six-degree sector.
bool makeTestFrames(std::vector<std::vector<uint8_t>>& frames)
{
    std::vector<Pixel> pixels(kWidth * kHeight);
    drawBars(pixels);
    std::array<std::vector<int>, kFrameCount> sectors;
    constexpr double radius = 238.5;
    constexpr double turn = 6.283185307179586;
    for (int y = 0; y < kHeight; ++y)
    {
        const double dy = y + 0.5 - kHeight / 2;
        for (int x = 0; x < kWidth; ++x)
        {
            const double dx = x + 0.5 - kWidth / 2;
            if (dx * dx + dy * dy > radius * radius)
            {
                continue;
            }
            const double angle = std::atan2(dx, -dy);
            const int sector = static_cast<int>((angle < 0 ? angle + turn : angle) * kFrameCount / turn);
            const int offset = y * kWidth + x;
            pixels[offset] = {128, 128, 128, 255};
            sectors[sector].push_back(offset);
        }
    }

    gs::JpegWriter writer;
    std::vector<std::vector<uint8_t>> sequence;
    sequence.reserve(kFrameCount);
    for (const auto& sector : sectors)
    {
        for (int offset : sector)
        {
            pixels[offset] = {255, 255, 255, 255};
        }

        // Most of the budget is image data. A legal JPEG comment before EOI absorbs
        // small size differences without hiding the SOF from the recorder's 2 KiB probe.
        int quality = 85;
        do
        {
            if (!writer.compress(pixels.front().data(), kWidth, kHeight, quality--))
            {
                return false;
            }
        } while (writer.size() + 4 > kFrameBytes && quality > 0);
        if (writer.size() + 4 > kFrameBytes)
        {
            return false;
        }
        auto& jpeg = sequence.emplace_back(kFrameBytes, 0);
        const size_t end = writer.size() - 2;
        std::memcpy(jpeg.data(), writer.data(), end);
        const size_t length = kFrameBytes - writer.size() - 2;
        jpeg[end] = 0xff;
        jpeg[end + 1] = JPEG_COM;
        jpeg[end + 2] = static_cast<uint8_t>(length >> 8);
        jpeg[end + 3] = static_cast<uint8_t>(length);
        jpeg[kFrameBytes - 2] = 0xff;
        jpeg[kFrameBytes - 1] = JPEG_EOI;
    }
    frames = std::move(sequence);
    return true;
}

} // namespace

//===================================================================================
//===================================================================================
// Prepares the 9 Mbps MJPEG test source independently of the user's radio profile.
bool GSTestTransport::init(const gs::core::RXDescriptor& rx_descriptor,
                           const gs::core::TXDescriptor& tx_descriptor)
{
    if (m_frames.empty() && !makeTestFrames(m_frames))
    {
        LOGE("Cannot encode the GS test pattern");
        return false;
    }
    auto rx = rx_descriptor;
    rx.coding_k = 6;
    rx.coding_n = 8;
    rx.mtu = AIR2GROUND_MAX_MTU;
    return initStream(rx, tx_descriptor, std::chrono::nanoseconds(1'000'000'000 / kFps));
}

//===================================================================================
//===================================================================================
// Configures the loopback for a fixed-size JPEG sequence or the single Wi-Fi scan image.
bool GSTestTransport::initStream(const gs::core::RXDescriptor& rx_descriptor,
                                 const gs::core::TXDescriptor& tx_descriptor,
                                 Clock::duration frame_period)
{
    storeDescriptors(rx_descriptor, tx_descriptor);
    if (m_frames.empty() || m_frames.front().empty() || rx_descriptor.mtu <= sizeof(Air2Ground_Video_Packet) ||
        rx_descriptor.mtu > AIR2GROUND_MAX_MTU || rx_descriptor.coding_n > 32 ||
        !m_encoder.init(rx_descriptor.coding_k, rx_descriptor.coding_n))
    {
        LOGE("Invalid loopback stream or FEC settings");
        return false;
    }

    FecBlockDecoder::Descriptor decoder_descriptor = {};
    decoder_descriptor.coding_k = m_encoder.codingK();
    decoder_descriptor.coding_n = m_encoder.codingN();
    decoder_descriptor.mtu = rx_descriptor.mtu;
    decoder_descriptor.reset_duration = std::chrono::milliseconds(0);
    decoder_descriptor.restart_backjump_blocks = 64;
    decoder_descriptor.max_block_queue_size = 3;
    decoder_descriptor.duplicate_window = 100;
    decoder_descriptor.interface_count = 1;
    if (!m_rx_decoder.init(decoder_descriptor))
    {
        LOGE("Cannot initialize the loopback FEC decoder");
        return false;
    }
    m_rx_decoder.setCallbacks(makeTestDecoderCallbacks());
    m_block.resize(m_encoder.codingN());
    m_frame_period = frame_period;
    const size_t payload = rx_descriptor.mtu - sizeof(Air2Ground_Video_Packet);
    m_parts_per_frame = (m_frames.front().size() + payload - 1) / payload;
    m_data_rate = static_cast<size_t>(m_frames.front().size() / std::chrono::duration<double>(frame_period).count());
    reset_rx_state();
    LOGI("Loopback ready with {} JPEGs, {} bytes/s, FEC {}/{}",
         m_frames.size(), m_data_rate, m_encoder.codingK(), m_encoder.codingN());
    return true;
}

//===================================================================================
//===================================================================================
// Starts the next session at sector one without recompressing the pictures.
void GSTestTransport::reset_rx_state()
{
    m_start = Clock::time_point::min();
    m_next_stats_tp = Clock::time_point::min();
    m_next_part = 0;
    m_block_index = 1;
    m_primary_count = 0;
    m_packets_sent = 0;
    m_rx_decoder.reset(Clock::now());
}

//===================================================================================
//===================================================================================
// Passes a complete wire packet to the decoder and packet debug callbacks.
void GSTestTransport::pushPacket(uint32_t index, Clock::time_point now)
{
    auto& packet = m_block[index];
    auto& header = *reinterpret_cast<Packet_Header*>(packet.data());
    header.packet_version = PACKET_VERSION;
    header.packet_signature = PACKET_SIGNATURE;
    header.fromDeviceId = kTestAirDeviceId;
    header.toDeviceId = currentGsDeviceId();
    header.size = m_rx_descriptor.mtu;
    header.block_index = m_block_index;
    header.packet_index = index;
    m_rx_decoder.pushPacket(packet.data(), sizeof(header) + header.size, 0, now);
    ++m_packets_sent;
}

//===================================================================================
//===================================================================================
// Sends in-order primaries immediately. The decoder can deliver a partial block, so
// the last part of a frame never needs to borrow packets from the next picture.
void GSTestTransport::sendPrimary(const void* data, size_t size, Clock::time_point now)
{
    const size_t mtu = m_rx_descriptor.mtu;
    if (size > mtu)
    {
        LOGE("Loopback packet exceeds MTU ({} > {})", size, mtu);
        return;
    }
    auto* payload = m_block[m_primary_count].data() + sizeof(Packet_Header);
    std::memcpy(payload, data, size);
    std::memset(payload + size, 0, mtu - size);
    pushPacket(m_primary_count++, now);
    if (m_primary_count != m_encoder.codingK())
    {
        return;
    }

    // Frame numbers, device IDs and header CRCs change even when a JPEG repeats.
    // Generate parity over those actual headers using the same buffers each block.
    std::array<const uint8_t*, 32> sources;
    std::array<uint8_t*, 32> parity;
    for (uint32_t i = 0; i < m_primary_count; ++i)
    {
        sources[i] = m_block[i].data() + sizeof(Packet_Header);
    }
    for (uint32_t i = 0; i < m_encoder.parityCount(); ++i)
    {
        parity[i] = m_block[m_primary_count + i].data() + sizeof(Packet_Header);
    }
    m_encoder.encodeBlock(sources.data(), parity.data(), mtu);
    for (uint32_t i = m_primary_count; i < m_encoder.codingN(); ++i)
    {
        pushPacket(i, now);
    }
    m_primary_count = 0;
    ++m_block_index;
}

//===================================================================================
//===================================================================================
// Builds only the video part whose transmission slot has arrived.
void GSTestTransport::sendVideoPart(uint64_t slot, Clock::time_point now)
{
    const uint64_t frame = slot / m_parts_per_frame;
    const size_t part = slot % m_parts_per_frame;
    const auto& jpeg = m_frames[frame % m_frames.size()];
    const size_t payload = m_rx_descriptor.mtu - sizeof(Air2Ground_Video_Packet);
    const size_t offset = part * payload;
    const size_t size = std::min(payload, jpeg.size() - offset);
    std::array<uint8_t, AIR2GROUND_MAX_MTU> packet;
    auto& video = *reinterpret_cast<Air2Ground_Video_Packet*>(packet.data());
    video = {};
    video.type = Air2Ground_Header::Type::Video;
    video.size = sizeof(video) + size;
    video.version = PACKET_VERSION;
    video.airDeviceId = kTestAirDeviceId;
    video.gsDeviceId = currentGsDeviceId();
    video.resolution = Resolution::HD;
    video.part_index = part;
    video.last_part = part + 1 == m_parts_per_frame;
    video.frame_index = frame + 1;
    sealFixedHeaderPacket(video);
    std::memcpy(packet.data() + sizeof(video), jpeg.data() + offset, size);
    sendPrimary(packet.data(), video.size, now);
}

//===================================================================================
//===================================================================================
// Advances the source on the same monotonic clock as the live receiver. It rests with the reception, and then goes on
// with the picture of that time.
void GSTestTransport::process()
{
    if (isReceptionPaused())
    {
        return;
    }
    processAt(Clock::now());
}

//===================================================================================
//===================================================================================
// Derives the frame and part from elapsed time so a slow GS cannot slow down the source.
void GSTestTransport::processAt(Clock::time_point now)
{
    if (!m_encoder.isReady())
    {
        return;
    }
    const uint32_t before = m_packets_sent;
    if (m_start == Clock::time_point::min())
    {
        m_start = now;
        sendConnectConfigPacket(now);
    }
    if (now >= m_next_stats_tp)
    {
        sendStatsOsdPacket(now);
    }

    const auto elapsed = now - m_start;
    const uint64_t frame = elapsed / m_frame_period;
    const uint64_t first = frame * m_parts_per_frame;
    const uint64_t due = first + (elapsed % m_frame_period) * m_parts_per_frame / m_frame_period;
    // Keep the tail of the previous picture across a normal poll boundary. After a
    // stall, jump over missed pictures with their original frame numbers left missing.
    if (first > m_next_part + m_parts_per_frame)
    {
        m_next_part = first;
    }
    while (m_next_part <= due)
    {
        sendVideoPart(m_next_part++, now);
    }
    if (m_packets_sent != before)
    {
        m_rx_decoder.process(now);
        const auto stats = m_rx_decoder.getStats();
        std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
        s_gs_stats.inPacketCounterAll[0] += m_packets_sent - before;
        s_gs_stats.inPacketCounter[0] += m_packets_sent - before;
        s_gs_stats.lastPacketIndex = stats.last_packet_index;
        s_gs_stats.inUniquePacketCounter = static_cast<uint16_t>(stats.unique_packet_count);
        s_gs_stats.inDublicatedPacketCounter = static_cast<uint16_t>(stats.duplicate_packet_count);
        s_gs_stats.FECBlocksCounter = stats.fec_blocks_count;
        s_gs_stats.FECSuccPacketIndexCounter = stats.fec_success_packet_index_sum;
        s_gs_stats.rssiDbm[0] = -50;
    }
}

//===================================================================================
//===================================================================================
// The local source does not send anything over the radio.
void GSTestTransport::send(const void*, size_t, bool)
{
}

//===================================================================================
//===================================================================================
// Drains only packets that process() has delivered, even when decoding falls behind.
bool GSTestTransport::receive(void* data, size_t& size, bool& restoredByFEC)
{
    if (data == nullptr || !m_rx_decoder.receive(data, size, restoredByFEC))
    {
        return false;
    }
    // The session byte counter also includes OSD, headers and fixed-size FEC padding.
    // Count only received JPEG payload here for the decimal Mbps benchmark readout.
    const auto& packet = *static_cast<const Air2Ground_Header*>(data);
    if (packet.type == Air2Ground_Header::Type::Video && packet.size >= sizeof(Air2Ground_Video_Packet) &&
        packet.size <= size)
    {
        std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
        s_gs_stats.loopbackJpegBytes += packet.size - sizeof(Air2Ground_Video_Packet);
    }
    return true;
}

//===================================================================================
//===================================================================================
// Returns the configured JPEG payload rate in bytes per second.
size_t GSTestTransport::get_data_rate() const
{
    return m_data_rate;
}

//===================================================================================
//===================================================================================
// Sends the first connect-config packet for immediate session establishment.
void GSTestTransport::sendConnectConfigPacket(Clock::time_point now)
{
    Air2Ground_Config_Packet config_packet = {};
    config_packet.type = Air2Ground_Header::Type::Config;
    config_packet.size = sizeof(config_packet);
    config_packet.pong = 0;
    config_packet.version = PACKET_VERSION;
    config_packet.airDeviceId = kTestAirDeviceId;
    config_packet.gsDeviceId = currentGsDeviceId();
    config_packet.camera.resolution = Resolution::HD;
    config_packet.dataChannel.fec_codec_k = m_encoder.codingK();
    config_packet.dataChannel.fec_codec_n = m_encoder.codingN();
    config_packet.camera.fps_limit = static_cast<uint8_t>(std::chrono::seconds(1) / m_frame_period);
    config_packet.misc.apfpv = 0;
    sealFixedHeaderPacket(config_packet);

    sendPrimary(&config_packet, sizeof(config_packet), now);
}

//===================================================================================
//===================================================================================
// Sends a simulated OSD/stats packet once per second to exercise the stats overlay.
void GSTestTransport::sendStatsOsdPacket(Clock::time_point now)
{
    m_next_stats_tp = now + std::chrono::milliseconds(1000);

    AirStats stats = {};
    stats.rssiDbm = 50;             // -50 dBm
    stats.noiseFloorDbm = 85;       // -85 dBm
    stats.temperature = 45;         // degrees C
    // The resolution label uses the sensor table. The default OV2640 profile
    // would advertise 13 FPS even while the GS receives the 30 FPS test stream.
    stats.isOV5640 = 1;
    stats.captureFPS = kFps;
    stats.fec_codec_k = m_encoder.codingK();
    const uint16_t jpeg_size = kFrameBytes;
    stats.cam_frame_size_min = jpeg_size;
    stats.cam_frame_size_max = jpeg_size;
    stats.curr_quality = 40;
    stats.wifi_queue_max = 20;
    stats.wifi_queue_min = 5;
    stats.curr_wifi_rate = static_cast<uint8_t>(WIFI_Rate::RATE_N_26M_MCS3);
    {
        std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
        stats.outPacketRate = s_runtimeCore.last_ground_stats.inPacketCounter[0];
        s_gs_stats.outPacketCounter += 3;
    }
    stats.inPacketRate = 3;
    stats.in_session = 1;
    s_runtimeCore.session.addSentPackets(1);
    sendBlankOsd(stats, now);
}

//===================================================================================
//===================================================================================
// Both loopback modes need a complete RLE screen. A lone zero is too short for the
// session parser, so the air statistics would otherwise be rejected every second.
void GSTestTransport::sendBlankOsd(const AirStats& stats, Clock::time_point now)
{
    std::array<uint8_t, AIR2GROUND_MIN_MTU> buffer = {};
    auto& packet = *reinterpret_cast<Air2Ground_OSD_Packet*>(buffer.data());
    packet.type = Air2Ground_Header::Type::OSD;
    packet.version = PACKET_VERSION;
    packet.airDeviceId = kTestAirDeviceId;
    packet.gsDeviceId = currentGsDeviceId();
    packet.stats = stats;
    const size_t offset = sizeof(packet) - 1;
    packet.size = offset + encodeBlankOsd(buffer.data() + offset);
    sealFixedHeaderPacket(packet);
    sendPrimary(buffer.data(), packet.size, now);
}

//===================================================================================
//===================================================================================
// Returns the currently active GS device id from the transport packet filter state.
uint16_t GSTestTransport::currentGsDeviceId() const
{
    const uint16_t filtered_gs_device_id = m_packet_filter.get_filter_to_device_id();
    if (filtered_gs_device_id != 0)
    {
        return filtered_gs_device_id;
    }

    const uint16_t packet_header_gs_device_id = m_packet_filter.get_packet_header_from_device_id();
    if (packet_header_gs_device_id != 0)
    {
        return packet_header_gs_device_id;
    }

    return s_groundstation_config.deviceId;
}
