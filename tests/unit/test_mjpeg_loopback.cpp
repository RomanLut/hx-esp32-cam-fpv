#include "test_framework.h"

#include <array>
#include <chrono>
#include <jpeglib.h>

#include "core/gs_session_core.h"
#include "core/video_frame_assembler.h"
#include "crc.h"
#include "gs_stats.h"
#include "gs_test_transport.h"

namespace
{

//===================================================================================
//===================================================================================
// Drives the production scheduler with deterministic receiver poll times.
class TestSource : public GSTestTransport
{
public:
    using GSTestTransport::processAt;
};

//===================================================================================
//===================================================================================
// Checks the decoded circle at a point in each quadrant, away from sector boundaries.
void checkPicture(const std::vector<uint8_t>& jpeg, int frame)
{
    jpeg_decompress_struct decoder = {};
    jpeg_error_mgr error = {};
    decoder.err = jpeg_std_error(&error);
    jpeg_create_decompress(&decoder);
    jpeg_mem_src(&decoder, jpeg.data(), jpeg.size());
    REQUIRE(jpeg_read_header(&decoder, TRUE) == JPEG_HEADER_OK);
    REQUIRE(decoder.image_width == 1280 && decoder.image_height == 720);
    decoder.out_color_space = JCS_GRAYSCALE;
    jpeg_start_decompress(&decoder);
    std::array<uint8_t, 1280> row;
    while (decoder.output_scanline < decoder.output_height)
    {
        const int y = decoder.output_scanline;
        JSAMPROW line = row.data();
        REQUIRE(jpeg_read_scanlines(&decoder, &line, 1) == 1);
        if (y == 260 || y == 460)
        {
            CHECK_NEAR(row[740], frame >= (y == 260 ? 8 : 23) ? 255 : 128, 3);
            CHECK_NEAR(row[540], frame >= (y == 260 ? 53 : 38) ? 255 : 128, 3);
            CHECK_NEAR(row[40], 255, 3);
        }
    }
    jpeg_finish_decompress(&decoder);
    CHECK_EQ(error.num_warnings, 0);
    jpeg_destroy_decompress(&decoder);
}

} // namespace

//===================================================================================
//===================================================================================
// Exercises pairing, OSD, FEC, assembly, JPEG decoding and the wrap to the next sweep.
TEST(MjpegLoopback, TwoSecondSweep)
{
    init_crc8_table();
    TestSource source;
    REQUIRE(source.init({}, {}));
    CHECK_EQ(source.getRXDescriptor().coding_k, 6u);
    CHECK_EQ(source.getRXDescriptor().coding_n, 8u);
    CHECK_EQ(source.get_data_rate(), 1125000u);

    const auto start = Clock::now();
    gs::core::GsSessionCore session;
    gs::core::VideoFrameAssembler assembler;
    session.resetPairing(42, source, start);
    s_gs_stats = {};
    int pictures = 0;
    int osds = 0;
    int parts = 0;
    std::vector<uint8_t> first;
    std::array<uint8_t, AIR2GROUND_MAX_MTU> packet;
    size_t size = packet.size();
    bool restored = false;
    for (int ms = 0; ms <= 2033; ++ms)
    {
        const auto now = start + std::chrono::milliseconds(ms);
        source.processAt(now);
        while (source.receive(packet.data(), size, restored))
        {
            REQUIRE(!restored);
            auto event = session.processReceivedPacket(packet.data(), size, 42, now, source);
            if (event.kind == gs::core::SessionEventKind::ConnectAccepted)
            {
                Ground2Air_Config_Packet config = {};
                REQUIRE(session.syncConfigPacket(config));
                CHECK_EQ(config.dataChannel.fec_codec_k, 6);
                CHECK_EQ(config.dataChannel.fec_codec_n, 8);
                CHECK_EQ(config.camera.fps_limit, 30);
                continue;
            }
            if (event.osd.packet)
            {
                REQUIRE(event.kind != gs::core::SessionEventKind::InvalidOsdPacket);
                CHECK(event.osd.packet->stats.isOV5640);
                CHECK_EQ(event.osd.packet->stats.captureFPS, 30);
                ++osds;
                continue;
            }
            REQUIRE(event.kind == gs::core::SessionEventKind::VideoPacket);
            ++parts;
            const auto& video = event.video;
            auto result = assembler.pushPacket(*video.packet, video.payload, video.payload_size, restored);
            REQUIRE(result.appendedPart);
            if (result.completedFrame)
            {
                ++pictures;
                CHECK_EQ(result.completedFrameIndex, static_cast<uint32_t>(pictures));
                const auto& jpeg = result.frameData->data;
                REQUIRE(jpeg.size() == 37500);
                if (pictures == 1)
                {
                    first = jpeg;
                }
                if (pictures == 61)
                {
                    CHECK(jpeg == first);
                }
                checkPicture(jpeg, (pictures - 1) % 60 + 1);
            }
        }
        if (ms == 0)
        {
            CHECK_EQ(parts, 1);
        }
        if (ms == 999 || ms == 1999)
        {
            const int seconds = (ms + 1) / 1000;
            CHECK_EQ(pictures, seconds * 30);
            CHECK_EQ(osds, seconds);
            CHECK_EQ(s_gs_stats.loopbackJpegBytes, 1125000u * seconds);
            const int primary = parts + osds + 1;
            CHECK_EQ(s_gs_stats.inUniquePacketCounter, primary + 2 * (primary / 6));
        }
    }
    CHECK_EQ(pictures, 61);
    source.processAt(start + std::chrono::seconds(3));
    int resumed = 0;
    while (source.receive(packet.data(), size, restored))
    {
        const auto& header = *reinterpret_cast<const Air2Ground_Header*>(packet.data());
        if (header.type == Air2Ground_Header::Type::Video)
        {
            ++resumed;
            // The wire header is packed. Compare by value to avoid an unaligned reference.
            CHECK(reinterpret_cast<const Air2Ground_Video_Packet*>(packet.data())->frame_index == 91u);
        }
    }
    CHECK_EQ(resumed, 1);
}
