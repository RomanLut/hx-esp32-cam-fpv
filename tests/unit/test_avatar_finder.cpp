// How the Spectrum mode finds Walksnail Avatar, and tells its channel.

#include "test_framework.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include "avatar_finder.h"
#include "avatar_link.h"
#include "avatar_test_signal.h"
#include "gs_spectrum_model.h"

using namespace gs::avatar;

namespace
{

constexpr size_t kSamples = 16384;

//===================================================================================
//===================================================================================
// A recording of a VTX that is so far above the tuned frequency, with noise.
std::vector<uint64_t> record(double offset_mhz, double noise_db, std::mt19937& random)
{
    avatar_test::Content content;
    content.video.resize(800, 0x5a);
    avatar_test::Conditions conditions;
    conditions.offset_mhz = offset_mhz;
    conditions.carrier_error = 27000.0;
    conditions.noise_db = noise_db;
    std::vector<uint64_t> samples = avatar_test::makeRecording(content, 2, 4, conditions, random);
    samples.resize(kSamples);
    return samples;
}

} // namespace

//===================================================================================
//===================================================================================
// The Avatar mode has its own list, with more in it.
TEST(AvatarFinder, KnowsTheChannelsOfTheAvatarMode)
{
    for (const Channel& channel : channels())
    {
        const float mhz = static_cast<float>(channel.mhz);
        CHECK(channelNear(mhz) == channel.mhz);
        CHECK(channelNear(mhz - 6.0f) == channel.mhz);
        CHECK(channelNear(mhz + 6.0f) == channel.mhz);
        // What a VTX spreads beside its channel.
        CHECK(!channelNear(mhz + 13.0f));
    }
    CHECK(!channelNear(5695.0f));
    CHECK(!channelNear(2437.0f));
}

//===================================================================================
//===================================================================================
// The adapter is tuned to the channel, or 1 MHz beside it for 5839 MHz. For the first look it is anywhere near.
TEST(AvatarFinder, FindsStrongAndWeakSignals)
{
    std::mt19937 random(3);
    SignalFinder finder;
    for (const int offset : {0, -1, -10, -4, 5, 9})
    {
        for (int n = 0; n < 5; n++)
        {
            const Sighting strong = finder.look(record(offset, 25.0, random), offset);
            CHECK(strong.symbols && strong.found() && strong.clear());
            const Sighting weak = finder.look(record(offset, 7.0, random), offset);
            CHECK(weak.symbols && weak.found() && !weak.clear());
            CHECK(!finder.look(record(offset, 2.0, random), offset).found());
        }
    }
}

//===================================================================================
//===================================================================================
// Another frequency than the one looked at: the pilots do not match.
TEST(AvatarFinder, OnlyFindsTheRightChannel)
{
    std::mt19937 random(4);
    SignalFinder finder;
    for (const double away : {-7.0, -3.0, -1.0, 1.0, 2.0, 5.0})
    {
        CHECK(!finder.look(record(away, 25.0, random), 0).found());
    }
}

//===================================================================================
//===================================================================================
TEST(AvatarFinder, FindsNothingInNoiseAndSilence)
{
    std::mt19937 random(5);
    std::normal_distribution<float> normal(0.0f, 300.0f);
    SignalFinder finder;
    for (int n = 0; n < 10; n++)
    {
        std::vector<uint64_t> noise(kSamples);
        const auto part = [&] { return static_cast<int>(normal(random)); };
        std::generate(noise.begin(), noise.end(), [&]
        {
            const int i = part();
            const int q = part();
            return packSample(i, q, part(), part());
        });
        const Sighting sighting = finder.look(noise, 0);
        CHECK(!sighting.symbols && !sighting.found());
    }
    CHECK(!finder.look(std::vector<uint64_t>(kSamples), 0).found());
    CHECK(!finder.look(std::vector<uint64_t>(100), 0).found());
    CHECK(!finder.look({}, 0).found());
}

//===================================================================================
//===================================================================================
// The channel replaces the measured middle, and parts of the signal seen before are gone.
TEST(AvatarFinder, SpectrumShowsTheChannel)
{
    using namespace gs::spectrum;
    SpectrumModel model(Band::Ghz58);
    const BandInfo& band = bandInfo(Band::Ghz58);
    std::vector<float> levels(kColumns, 1.0f);
    for (int n = 0; n < kColumns; n++)
    {
        const float mhz = band.from_mhz + (band.to_mhz - band.from_mhz) * (static_cast<float>(n) + 0.5f) / kColumns;
        levels[static_cast<size_t>(n)] = std::abs(mhz - 5731.5f) < 6.0f ? 40.0f : std::abs(mhz - 5743.0f) < 3.0f ? 25.0f : 1.0f;
    }
    model.addSweep(levels, 0.0);
    model.identify(5731.5f, SignalKind::Avatar, false, 5735.0f, 0.0, gs::spectrum::Reception::Good);
    for (int n = 1; n < 10; n++)
    {
        model.addSweep(levels, 0.4 * n);
    }
    std::vector<Signal> signals = model.signals();
    REQUIRE(signals.size() == 1);
    CHECK(signals[0].kind == SignalKind::Avatar);
    CHECK_EQ(signals[0].mhz, 5735.0f);
    CHECK(signals[0].reception == gs::spectrum::Reception::Good);

    // Looks that only saw the symbols. The third one in a row counts.
    for (const bool kept : {true, true, false})
    {
        model.identify(5735.0f, SignalKind::Avatar, false, std::nullopt, 4.0);
        signals = model.signals();
        REQUIRE(signals.size() == 1);
        CHECK((signals[0].mhz == 5735.0f) == kept);
        CHECK((signals[0].reception == gs::spectrum::Reception::Good) == kept);
    }
}
