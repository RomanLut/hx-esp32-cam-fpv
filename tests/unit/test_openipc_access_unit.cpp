#include "test_framework.h"

#include <cstdint>
#include <vector>

#include "openipc_access_unit.h"

using namespace gs::openipc;

namespace
{

//===================================================================================
//===================================================================================
// A 4-byte start code followed by the NAL header and body bytes.
std::vector<uint8_t> nal(std::initializer_list<uint8_t> bytes)
{
    std::vector<uint8_t> out = {0, 0, 0, 1};
    out.insert(out.end(), bytes.begin(), bytes.end());
    return out;
}

//===================================================================================
//===================================================================================
// Collects the access units the assembler hands out.
struct Collector
{
    std::vector<AccessUnit> units;

    void attach(AccessUnitAssembler& assembler)
    {
        assembler.on_access_unit = [this](AccessUnit&& unit)
        {
            units.push_back(std::move(unit));
        };
    }
};

//===================================================================================
//===================================================================================
// Feeds one NAL unit (start code included) to the assembler.
void push(AccessUnitAssembler& assembler, const std::vector<uint8_t>& data, bool h265)
{
    assembler.pushNalu(data.data(), data.size(), h265);
}

}

TEST(OpenIpcAccessUnit, StartCodeSizes)
{
    const uint8_t four[] = {0, 0, 0, 1, 0x65};
    const uint8_t three[] = {0, 0, 1, 0x65};
    const uint8_t none[] = {0, 1, 0x65};
    CHECK_EQ(AccessUnitAssembler::startCodeSize(four, sizeof(four)), 4u);
    CHECK_EQ(AccessUnitAssembler::startCodeSize(three, sizeof(three)), 3u);
    CHECK_EQ(AccessUnitAssembler::startCodeSize(none, sizeof(none)), 0u);
}

TEST(OpenIpcAccessUnit, NalTypes)
{
    const std::vector<uint8_t> h264_idr = nal({0x65, 0x88});
    const std::vector<uint8_t> h265_idr = nal({0x26, 0x01, 0xaf});  // IDR_W_RADL (19)
    const std::vector<uint8_t> h265_vps = nal({0x40, 0x01});
    CHECK_EQ(AccessUnitAssembler::nalType(h264_idr.data(), h264_idr.size(), false), 5);
    CHECK_EQ(AccessUnitAssembler::nalType(h265_idr.data(), h265_idr.size(), true), 19);
    CHECK_EQ(AccessUnitAssembler::nalType(h265_vps.data(), h265_vps.size(), true), 32);
    const uint8_t truncated[] = {0, 0, 0, 1};
    CHECK_EQ(AccessUnitAssembler::nalType(truncated, sizeof(truncated), false), -1);
}

TEST(OpenIpcAccessUnit, H264KeyframeWithParameterSets)
{
    AccessUnitAssembler assembler;
    Collector collector;
    collector.attach(assembler);
    push(assembler, nal({0x67, 0x42, 0x00, 0x28}), false);  // SPS
    push(assembler, nal({0x68, 0xce, 0x3c}), false);        // PPS
    push(assembler, nal({0x65, 0x88, 0x84}), false);        // IDR, first slice
    CHECK(collector.units.empty());
    assembler.endAccessUnit();
    REQUIRE(collector.units.size() == 1);
    const AccessUnit& unit = collector.units[0];
    CHECK(unit.keyframe);
    CHECK(unit.has_vcl);
    CHECK(!unit.h265);
    CHECK(assembler.hasParameterSets());
    CHECK_EQ(assembler.parameterSets().size(), 8u + 7u);
}

TEST(OpenIpcAccessUnit, FirstSliceOfNextPictureClosesTheUnit)
{
    AccessUnitAssembler assembler;
    Collector collector;
    collector.attach(assembler);
    push(assembler, nal({0x41, 0x9a, 0x01}), false);  // P slice, first_mb 0
    push(assembler, nal({0x41, 0x40, 0x02}), false);  // second slice of the same picture
    CHECK(collector.units.empty());
    push(assembler, nal({0x41, 0x9a, 0x03}), false);  // first slice of the next picture
    REQUIRE(collector.units.size() == 1);
    CHECK(!collector.units[0].keyframe);
    CHECK_EQ(collector.units[0].data.size(), 14u);
}

TEST(OpenIpcAccessUnit, H265ParameterSetsAndIdr)
{
    AccessUnitAssembler assembler;
    Collector collector;
    collector.attach(assembler);
    push(assembler, nal({0x40, 0x01, 0x0c}), true);  // VPS
    push(assembler, nal({0x42, 0x01, 0x01}), true);  // SPS
    CHECK(!assembler.hasParameterSets());
    push(assembler, nal({0x44, 0x01, 0xe0}), true);  // PPS
    CHECK(assembler.hasParameterSets());
    push(assembler, nal({0x26, 0x01, 0xaf}), true);  // IDR_W_RADL, first slice
    assembler.endAccessUnit();
    REQUIRE(collector.units.size() == 1);
    CHECK(collector.units[0].keyframe);
    CHECK(collector.units[0].h265);
    // VPS first in decoding order.
    const std::vector<uint8_t> parameter_sets = assembler.parameterSets();
    REQUIRE(parameter_sets.size() > 4);
    CHECK_EQ(parameter_sets[4], 0x40);
}

TEST(OpenIpcAccessUnit, CodecSwitchForgetsParameterSets)
{
    AccessUnitAssembler assembler;
    push(assembler, nal({0x67, 0x42}), false);
    push(assembler, nal({0x68, 0xce}), false);
    CHECK(assembler.hasParameterSets());
    push(assembler, nal({0x40, 0x01}), true);
    CHECK(!assembler.hasParameterSets());
    CHECK(assembler.isH265());
}

TEST(OpenIpcAccessUnit, OversizedUnitIsDropped)
{
    AccessUnitAssembler assembler;
    Collector collector;
    collector.attach(assembler);
    std::vector<uint8_t> big = {0, 0, 0, 1, 0x41, 0x9a};
    big.resize(AccessUnitAssembler::kMaxAccessUnitBytes / 2 + 16, 0x55);
    // Middle slices of one picture (first_mb != 0) never close the unit.
    big[5] = 0x40;
    push(assembler, big, false);
    CHECK_EQ(assembler.droppedOversized(), 0u);
    push(assembler, big, false);
    CHECK_EQ(assembler.droppedOversized(), 1u);
    // Further slices of the damaged picture are dropped as well.
    push(assembler, nal({0x41, 0x40, 0x03}), false);
    assembler.endAccessUnit();
    CHECK(collector.units.empty());
    // The next picture (after the RTP marker) is assembled normally.
    push(assembler, nal({0x41, 0x9a, 0x04}), false);
    assembler.endAccessUnit();
    REQUIRE(collector.units.size() == 1);
    CHECK_EQ(collector.units[0].data.size(), 7u);
}

TEST(OpenIpcAccessUnit, OversizedNalDoesNotReplaceParameterSets)
{
    AccessUnitAssembler assembler;
    Collector collector;
    collector.attach(assembler);
    push(assembler, nal({0x67, 0x42, 0x00, 0x1f}), false);
    push(assembler, nal({0x68, 0xce, 0x38}), false);
    const std::vector<uint8_t> parameter_sets = assembler.parameterSets();
    std::vector<uint8_t> big = {0, 0, 0, 1, 0x67};
    big.resize(AccessUnitAssembler::kMaxAccessUnitBytes + 1, 0x11);
    push(assembler, big, false);
    CHECK_EQ(assembler.droppedOversized(), 1u);
    CHECK(assembler.parameterSets() == parameter_sets);
}

TEST(OpenIpcAccessUnit, UnitTakesTheRtpTimestampOfItsFirstNal)
{
    AccessUnitAssembler assembler;
    Collector collector;
    collector.attach(assembler);
    push(assembler, nal({0x41, 0x9a, 0x01}), false);
    assembler.endAccessUnit();
    REQUIRE(collector.units.size() == 1);
    CHECK(!collector.units[0].has_rtp_timestamp);

    assembler.setRtpTimestamp(1000);
    push(assembler, nal({0x41, 0x9a, 0x02}), false);
    // A later packet of the same picture does not change the picture's time.
    assembler.setRtpTimestamp(1001);
    push(assembler, nal({0x41, 0x40, 0x03}), false);
    assembler.endAccessUnit();
    REQUIRE(collector.units.size() == 2);
    CHECK(collector.units[1].has_rtp_timestamp);
    CHECK_EQ(collector.units[1].rtp_timestamp, 1000u);

    assembler.reset();
    push(assembler, nal({0x41, 0x9a, 0x04}), false);
    assembler.endAccessUnit();
    REQUIRE(collector.units.size() == 3);
    CHECK(!collector.units[2].has_rtp_timestamp);
}
