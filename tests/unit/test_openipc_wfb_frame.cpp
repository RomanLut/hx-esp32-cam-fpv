#include "test_framework.h"

#include <cstdint>
#include <vector>

#include "openipc_wfb_frame.h"

using namespace gs::openipc;

namespace
{

//===================================================================================
//===================================================================================
// Builds a wfb-ng radio frame: 802.11 header, payload and an optional 4-byte FCS.
std::vector<uint8_t> buildFrame(uint32_t channel_id, const std::vector<uint8_t>& payload, bool fcs)
{
    std::vector<uint8_t> frame(kIeee80211HeaderSize);
    writeWfbIeeeHeader(frame.data(), 0x08, channel_id, 7);
    frame.insert(frame.end(), payload.begin(), payload.end());
    if (fcs)
    {
        frame.insert(frame.end(), {0xde, 0xad, 0xbe, 0xef});
    }
    return frame;
}

}

TEST(OpenIpcWfbFrame, DualRssiKeepsUsbOrderAndWarnsOnBestSignal)
{
    WfbAdapterRssi signal;
    CHECK(signal.dualLabel(161) == "GS:?/?");
    CHECK(!signal.weak(161));
    signal.record(1, 161, -83);
    CHECK(signal.dualLabel(161) == "GS:?/-83");
    CHECK(signal.weak(161));
    signal.record(0, 161, -80);
    CHECK(!signal.weak(161));
    signal.record(0, 161, -42);
    signal.record(1, 161, -48);
    CHECK(signal.dualLabel(161) == "GS:-42/-48");
    CHECK(!signal.weak(161));
}

TEST(OpenIpcWfbFrame, DualRssiRejectsInvalidAndPreviousChannelReadings)
{
    WfbAdapterRssi signal;
    signal.record(0, 161, -54);
    signal.record(1, 165, -70);
    signal.record(0, 0, -30);
    signal.record(1, 161, 0);
    signal.record(2, 161, -30);
    CHECK(signal.dualLabel(161) == "GS:-54/?");
    CHECK(signal.dualLabel(165) == "GS:?/-70");
    CHECK(signal.dualLabel(157) == "GS:?/?");
}

TEST(OpenIpcWfbFrame, ChannelIdPacksLinkIdAndPort)
{
    CHECK_EQ(makeChannelId(kDefaultLinkId, kVideoRadioPort), kDefaultLinkId << 8);
    CHECK_EQ(makeChannelId(0x123456, 0x10), 0x12345610u);
}

TEST(OpenIpcWfbFrame, RoundTripWithoutFcs)
{
    const uint32_t channel = makeChannelId(kDefaultLinkId, kTelemetryRxRadioPort);
    const std::vector<uint8_t> payload = {1, 2, 3, 4, 5};
    const std::vector<uint8_t> frame = buildFrame(channel, payload, false);
    WfbFrameView view;
    REQUIRE(parseWfbFrame(frame.data(), frame.size(), false, view));
    CHECK_EQ(view.channel_id, channel);
    CHECK_EQ(view.payload_size, payload.size());
    CHECK(std::vector<uint8_t>(view.payload, view.payload + view.payload_size) == payload);
}

TEST(OpenIpcWfbFrame, FcsIsExcludedFromPayload)
{
    const std::vector<uint8_t> payload = {9, 8, 7};
    const std::vector<uint8_t> frame = buildFrame(makeChannelId(1, 0), payload, true);
    WfbFrameView view;
    REQUIRE(parseWfbFrame(frame.data(), frame.size(), true, view));
    CHECK_EQ(view.payload_size, payload.size());
    CHECK_EQ(view.payload[0], 9);
}

TEST(OpenIpcWfbFrame, RejectsFramesWithoutPayload)
{
    const std::vector<uint8_t> frame = buildFrame(makeChannelId(1, 0), {}, true);
    WfbFrameView view;
    // Header plus FCS only: no payload byte, and a wrapped size must never be returned.
    CHECK(!parseWfbFrame(frame.data(), frame.size(), true, view));
    CHECK(!parseWfbFrame(frame.data(), kIeee80211HeaderSize, false, view));
    CHECK(!parseWfbFrame(nullptr, 100, false, view));
}

TEST(OpenIpcWfbFrame, RejectsForeignFrames)
{
    std::vector<uint8_t> frame = buildFrame(makeChannelId(1, 0), {1, 2}, false);
    WfbFrameView view;
    std::vector<uint8_t> no_signature = frame;
    no_signature[10] = 'X';
    CHECK(!parseWfbFrame(no_signature.data(), no_signature.size(), false, view));

    // addr2 and addr3 must carry the same channel id.
    std::vector<uint8_t> mismatch = frame;
    mismatch[21] ^= 0x01;
    CHECK(!parseWfbFrame(mismatch.data(), mismatch.size(), false, view));
}
