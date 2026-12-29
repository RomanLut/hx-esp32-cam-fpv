#include "test_framework.h"

#include <cstdint>
#include <string>
#include <vector>

#include "msp_displayport.h"
#include "msp_stream_parser.h"

namespace
{

//===================================================================================
//===================================================================================
// Collects every message the parser dispatches (payload copied).
struct CollectingSink : IMspMessageSink
{
    //===================================================================================
    //===================================================================================
    // One dispatched message.
    struct Item
    {
        uint16_t code;
        char direction;
        bool v2;
        uint8_t flag;
        std::vector<uint8_t> payload;
    };
    std::vector<Item> items;

    void onMspMessage(const MspMessage& message) override
    {
        items.push_back(Item{message.code, message.direction, message.v2, message.flag,
                             std::vector<uint8_t>(message.payload, message.payload + message.size)});
    }
};

//===================================================================================
//===================================================================================
// Encodes an MSP v1 frame (jumbo when the payload is 255 bytes or longer).
std::vector<uint8_t> encodeV1(uint8_t code, const std::vector<uint8_t>& payload, char direction = '>')
{
    std::vector<uint8_t> frame = {'$', 'M', static_cast<uint8_t>(direction)};
    uint8_t checksum = 0;
    if (payload.size() >= 255)
    {
        frame.push_back(255);
        frame.push_back(code);
        frame.push_back(static_cast<uint8_t>(payload.size() & 0xFF));
        frame.push_back(static_cast<uint8_t>(payload.size() >> 8));
        checksum = 255 ^ code ^ static_cast<uint8_t>(payload.size() & 0xFF) ^ static_cast<uint8_t>(payload.size() >> 8);
    }
    else
    {
        frame.push_back(static_cast<uint8_t>(payload.size()));
        frame.push_back(code);
        checksum = static_cast<uint8_t>(payload.size()) ^ code;
    }
    for (uint8_t b : payload)
    {
        frame.push_back(b);
        checksum ^= b;
    }
    frame.push_back(checksum);
    return frame;
}

//===================================================================================
//===================================================================================
// Encodes an MSP v2 frame with the given flag byte.
std::vector<uint8_t> encodeV2(uint16_t code, const std::vector<uint8_t>& payload, uint8_t flag = 0, char direction = '>')
{
    std::vector<uint8_t> frame = {'$', 'X', static_cast<uint8_t>(direction), flag,
                                  static_cast<uint8_t>(code & 0xFF), static_cast<uint8_t>(code >> 8),
                                  static_cast<uint8_t>(payload.size() & 0xFF), static_cast<uint8_t>(payload.size() >> 8)};
    uint8_t crc = 0;
    for (size_t i = 3; i < frame.size(); i++)
    {
        crc = MspStreamParser::crc8DvbS2(crc, frame[i]);
    }
    for (uint8_t b : payload)
    {
        frame.push_back(b);
        crc = MspStreamParser::crc8DvbS2(crc, b);
    }
    frame.push_back(crc);
    return frame;
}

//===================================================================================
//===================================================================================
// Records DisplayPort sink calls as text lines.
struct DisplayPortRecorder : IMspDisplayPortSink
{
    std::vector<std::string> calls;
    void clearScreen() override
    {
        calls.push_back("clear");
    }
    void writeString(uint8_t row, uint8_t col, uint8_t attribute, const uint8_t* text, size_t length) override
    {
        calls.push_back("write " + std::to_string(row) + "," + std::to_string(col) + "," + std::to_string(attribute) + ":" +
                        std::string(reinterpret_cast<const char*>(text), length));
    }
    void drawScreen() override
    {
        calls.push_back("draw");
    }
    void setOptions(uint8_t font, uint8_t resolution) override
    {
        calls.push_back("options " + std::to_string(font) + "," + std::to_string(resolution));
    }
};

}

TEST(MspStreamParser, ParsesV1Frame)
{
    MspStreamParser parser;
    CollectingSink sink;
    const std::vector<uint8_t> frame = encodeV1(182, {2});
    parser.feed(frame.data(), frame.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK_EQ(sink.items[0].code, 182);
    CHECK_EQ(sink.items[0].direction, '>');
    CHECK(!sink.items[0].v2);
    CHECK_EQ(sink.items[0].payload.size(), 1u);
    CHECK_EQ(parser.stats().messages, 1u);
}

TEST(MspStreamParser, ParsesEmptyV1Frame)
{
    MspStreamParser parser;
    CollectingSink sink;
    const std::vector<uint8_t> frame = encodeV1(2, {}, '<');
    parser.feed(frame.data(), frame.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK_EQ(sink.items[0].code, 2);
    CHECK_EQ(sink.items[0].direction, '<');
    CHECK(sink.items[0].payload.empty());
}

TEST(MspStreamParser, ParsesV2FrameWithZeroFlag)
{
    MspStreamParser parser;
    CollectingSink sink;
    const std::vector<uint8_t> frame = encodeV2(0x100D, {1, 2, 3, 4});
    parser.feed(frame.data(), frame.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK_EQ(sink.items[0].code, 0x100D);
    CHECK(sink.items[0].v2);
    CHECK_EQ(sink.items[0].payload.size(), 4u);
}

// Regression: the CRC of an MSP v2 frame covers the received flag byte; the old air
// parser used 0 and rejected every frame with a non-zero flag.
TEST(MspStreamParser, V2ChecksumUsesReceivedFlag)
{
    MspStreamParser parser;
    CollectingSink sink;
    const std::vector<uint8_t> frame = encodeV2(182, {4}, 0x01);
    parser.feed(frame.data(), frame.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK_EQ(sink.items[0].flag, 1);
    CHECK_EQ(parser.stats().checksum_errors, 0u);
}

TEST(MspStreamParser, RejectsBadChecksum)
{
    MspStreamParser parser;
    CollectingSink sink;
    std::vector<uint8_t> frame = encodeV1(182, {3, 1, 2, 0, 'A'});
    frame.back() ^= 0x55;
    parser.feed(frame.data(), frame.size(), sink);
    CHECK(sink.items.empty());
    CHECK_EQ(parser.stats().checksum_errors, 1u);
    // The parser resynchronizes on the next frame.
    const std::vector<uint8_t> good = encodeV1(182, {4});
    parser.feed(good.data(), good.size(), sink);
    CHECK_EQ(sink.items.size(), 1u);
}

TEST(MspStreamParser, ParsesJumboFrameWithinLimit)
{
    MspStreamParser parser;
    CollectingSink sink;
    std::vector<uint8_t> payload(600);
    for (size_t i = 0; i < payload.size(); i++)
    {
        payload[i] = static_cast<uint8_t>(i * 7);
    }
    const std::vector<uint8_t> frame = encodeV1(100, payload);
    parser.feed(frame.data(), frame.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK(sink.items[0].payload == payload);
}

// A packed screen of the flight OSD with all 53 x 20 characters, as a Walksnail Avatar VTX sends it in one frame.
TEST(MspStreamParser, ParsesAFullPackedScreen)
{
    constexpr uint8_t kRows = 20;
    constexpr uint8_t kColumns = 53;
    std::vector<uint8_t> payload = {MSP_DP_PACKED_SCREEN, 7, 0};
    for (uint8_t row = 0; row < kRows; row++)
    {
        payload.insert(payload.end(), {static_cast<uint8_t>(4 + kColumns), row, 0, 0});
        payload.insert(payload.end(), kColumns, static_cast<uint8_t>('A' + row));
    }
    CHECK(payload.size() > 1024);
    MspStreamParser parser;
    CollectingSink sink;
    const std::vector<uint8_t> frame = encodeV2(182, payload);
    parser.feed(frame.data(), frame.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK(sink.items[0].payload == payload);
    DisplayPortRecorder recorder;
    CHECK(decodePackedMspScreen(sink.items[0].payload.data(), sink.items[0].payload.size(), recorder));
    CHECK_EQ(recorder.calls.size(), size_t{kRows + 2});
}

// Regression: an MSP v1 jumbo frame announcing more than 1024 bytes overflowed the old
// air parser's message buffer. It must be skipped as a whole and parsing must continue.
TEST(MspStreamParser, SkipsOversizedJumboFrameAndResyncs)
{
    MspStreamParser parser;
    CollectingSink sink;
    std::vector<uint8_t> big(5000, 0xAB);
    std::vector<uint8_t> stream = encodeV1(100, big);
    const std::vector<uint8_t> good = encodeV1(182, {2});
    stream.insert(stream.end(), good.begin(), good.end());
    parser.feed(stream.data(), stream.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK_EQ(sink.items[0].code, 182);
    CHECK_EQ(parser.stats().oversized_frames, 1u);
}

TEST(MspStreamParser, SkipsOversizedV2FrameAndResyncs)
{
    MspStreamParser parser;
    CollectingSink sink;
    std::vector<uint8_t> big(MspStreamParser::kMaxPayload + 1, 0x11);
    std::vector<uint8_t> stream = encodeV2(182, big);
    const std::vector<uint8_t> good = encodeV2(182, {4});
    stream.insert(stream.end(), good.begin(), good.end());
    parser.feed(stream.data(), stream.size(), sink);
    REQUIRE(sink.items.size() == 1);
    CHECK_EQ(sink.items[0].payload.size(), 1u);
    CHECK_EQ(parser.stats().oversized_frames, 1u);
}

TEST(MspStreamParser, HandlesByteByByteAndConcatenatedInput)
{
    MspStreamParser parser;
    CollectingSink sink;
    std::vector<uint8_t> stream;
    for (int i = 0; i < 10; i++)
    {
        const std::vector<uint8_t> frame = i % 2 ? encodeV2(182, {3, 1, 1, 0, 'X'}) : encodeV1(182, {3, 2, 2, 0, 'Y', 'Z'});
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    for (uint8_t b : stream)
    {
        parser.feed(&b, 1, sink);
    }
    CHECK_EQ(sink.items.size(), 10u);
    CHECK_EQ(parser.stats().checksum_errors, 0u);
}

TEST(MspStreamParser, IgnoresGarbageBetweenFrames)
{
    MspStreamParser parser;
    CollectingSink sink;
    std::vector<uint8_t> stream = {0x00, 0xFF, '$', 'Q', 'M', 0x13};
    const std::vector<uint8_t> frame = encodeV1(182, {4});
    stream.insert(stream.end(), frame.begin(), frame.end());
    parser.feed(stream.data(), stream.size(), sink);
    CHECK_EQ(sink.items.size(), 1u);
    CHECK(parser.stats().garbage_bytes >= 4u);
}

TEST(MspStreamParser, RandomNoiseNeverCrashes)
{
    MspStreamParser parser;
    CollectingSink sink;
    uint32_t state = 12345;
    std::vector<uint8_t> noise(200000);
    for (uint8_t& b : noise)
    {
        state = state * 1103515245u + 12345u;
        // Bias toward frame markers so headers with random lengths are frequent.
        const uint8_t r = static_cast<uint8_t>(state >> 16);
        b = (r % 5 == 0) ? '$' : (r % 7 == 0) ? 'M' : (r % 11 == 0) ? 'X' : (r % 13 == 0) ? 255 : r;
    }
    parser.feed(noise.data(), noise.size(), sink);
    const std::vector<uint8_t> good = encodeV1(182, {4});
    parser.reset();
    sink.items.clear();
    parser.feed(good.data(), good.size(), sink);
    CHECK_EQ(sink.items.size(), 1u);
}

TEST(MspDisplayPort, DecodesSubCommands)
{
    DisplayPortRecorder recorder;
    const uint8_t clear[] = {MSP_DP_CLEAR_SCREEN};
    const uint8_t write[] = {MSP_DP_WRITE_STRING, 5, 10, 1, 'A', 'B', 'C'};
    const uint8_t draw[] = {MSP_DP_DRAW_SCREEN};
    const uint8_t options[] = {MSP_DP_SET_OPTIONS, 0, 3};
    CHECK(decodeMspDisplayPort(clear, sizeof(clear), recorder));
    CHECK(decodeMspDisplayPort(write, sizeof(write), recorder));
    CHECK(decodeMspDisplayPort(draw, sizeof(draw), recorder));
    CHECK(decodeMspDisplayPort(options, sizeof(options), recorder));
    REQUIRE(recorder.calls.size() == 4);
    CHECK_EQ(recorder.calls[0], std::string("clear"));
    CHECK_EQ(recorder.calls[1], std::string("write 5,10,1:ABC"));
    CHECK_EQ(recorder.calls[2], std::string("draw"));
    CHECK_EQ(recorder.calls[3], std::string("options 0,3"));
}

TEST(MspDisplayPort, DecodesPackedScreen)
{
    DisplayPortRecorder recorder;
    const uint8_t screen[] = {MSP_DP_PACKED_SCREEN, 7, 0, 7, 5, 10, 1, 'A', 'B', 'C', 5, 19, 52, 0, 'D'};
    CHECK(decodePackedMspScreen(screen, sizeof(screen), recorder));
    REQUIRE(recorder.calls.size() == 4);
    CHECK_EQ(recorder.calls[0], std::string("clear"));
    CHECK_EQ(recorder.calls[1], std::string("write 5,10,1:ABC"));
    CHECK_EQ(recorder.calls[2], std::string("write 19,52,0:D"));
    CHECK_EQ(recorder.calls[3], std::string("draw"));

    // Another sub-command, a record that reaches over the end, and one of no length.
    recorder.calls.clear();
    const uint8_t draw[] = {MSP_DP_DRAW_SCREEN, 0, 0};
    const uint8_t endless[] = {MSP_DP_PACKED_SCREEN, 7, 0, 0, 5, 10, 1};
    CHECK(!decodePackedMspScreen(draw, sizeof(draw), recorder));
    CHECK(!decodePackedMspScreen(screen, sizeof(screen) - 1, recorder));
    CHECK(!decodePackedMspScreen(endless, sizeof(endless), recorder));
    CHECK(!decodePackedMspScreen(nullptr, 0, recorder));
    CHECK(recorder.calls.empty());
}

TEST(MspDisplayPort, RejectsTruncatedWriteString)
{
    DisplayPortRecorder recorder;
    const uint8_t write[] = {MSP_DP_WRITE_STRING, 5, 10};
    CHECK(!decodeMspDisplayPort(write, sizeof(write), recorder));
    CHECK(!decodeMspDisplayPort(nullptr, 0, recorder));
    CHECK(recorder.calls.empty());
}
