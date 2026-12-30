#include "test_framework.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

#include "realtek_iq_format.h"
#include "realtek_iq_repair.h"

namespace
{

constexpr uint32_t kCount = 8192;

//===================================================================================
//===================================================================================
// Samples of an FM video signal with noise: lines with a sync pulse, whose frequency is far from the picture's.
// Antenna B is weaker and has another phase.
std::vector<uint64_t> fmSamples(uint32_t seed)
{
    std::mt19937 random(seed);
    std::normal_distribution<float> noise(0.0f, 4.0f);
    std::vector<uint64_t> samples(kCount);
    float phase = static_cast<float>(seed);
    for (uint32_t n = 0; n < kCount; n++)
    {
        const uint32_t place = n % 320;
        phase += place < 24 ? -1.7f : 0.3f + 0.6f * std::sin(static_cast<float>(place) * 0.05f);
        const gs::iq::Iq a = {180.0f * std::cos(phase) + noise(random), 180.0f * std::sin(phase) + noise(random)};
        const gs::iq::Iq b = {130.0f * std::cos(phase + 1.0f) + noise(random), 130.0f * std::sin(phase + 1.0f) + noise(random)};
        samples[n] = a.bits(0) | b.bits(24);
    }
    return samples;
}

//===================================================================================
//===================================================================================
// Mean distance of the samples from the right ones, as a part of the amplitude of antenna A.
float meanError(const std::vector<uint64_t>& samples, const std::vector<uint64_t>& right, const std::vector<uint32_t>& places)
{
    float sum = 0.0f;
    for (const uint32_t n : places)
    {
        const gs::iq::Iq got = gs::iq::Iq::of(samples[n], 0);
        const gs::iq::Iq want = gs::iq::Iq::of(right[n], 0);
        sum += std::hypot(got.i - want.i, got.q - want.q) / 180.0f;
    }
    return sum / static_cast<float>(places.size());
}

}

TEST(IqRepair, SamplesKeepTheirBits)
{
    const std::vector<uint64_t> samples = fmSamples(1);
    for (const uint64_t sample : samples)
    {
        CHECK(sample == (gs::iq::Iq::of(sample, 0).bits(0) | gs::iq::Iq::of(sample, 24).bits(24)));
    }
}

TEST(IqRepair, LostSamplesComeBack)
{
    const std::vector<uint64_t> older = fmSamples(1);
    const std::vector<uint64_t> right = fmSamples(2);
    std::vector<uint64_t> samples = right;
    std::vector<uint32_t> places;
    // As measured on a Raspberry Pi 4: every fourth to sixth sample, stale ones at the start and copies at the end.
    for (uint32_t n = 3; n < 1300; n += 4)
    {
        samples[n] = older[n];
        places.push_back(n);
    }
    for (uint32_t n = 6500; n < kCount; n += 6)
    {
        samples[n] = samples[n - 1];
        places.push_back(n);
    }
    const float damaged = meanError(samples, right, places);
    CHECK_EQ(gs::iq::repairSamples(samples.data(), kCount, older.data(), kCount / 2, kCount / 2), static_cast<uint32_t>(places.size()));
    const float repaired = meanError(samples, right, places);
    CHECK(damaged > 0.7f);
    CHECK(repaired < 0.12f);
    // Nothing else was changed.
    for (const uint32_t n : places)
    {
        samples[n] = right[n];
    }
    CHECK(samples == right);
}

// Pairs of the converters lose samples in the same way.
TEST(IqRepair, LostPairsComeBack)
{
    const auto pairs = [](uint32_t seed)
    {
        std::vector<uint64_t> samples = fmSamples(seed);
        for (uint64_t& sample : samples)
        {
            const gs::iq::Iq a = gs::iq::Iq::of(sample, 0);
            const gs::iq::Iq b = gs::iq::Iq::of(sample, 24);
            const auto smaller = [](gs::iq::Iq from, float by) { return gs::iq::Iq{by * from.i, by * from.q}; };
            sample = smaller(a, 0.4f).bits(0, 8) | smaller(a, 0.38f).bits(16, 8) | smaller(b, 0.4f).bits(32, 8) | smaller(b, 0.38f).bits(48, 8);
        }
        return samples;
    };
    const std::vector<uint64_t> older = pairs(1);
    const std::vector<uint64_t> right = pairs(2);
    std::vector<uint64_t> samples = right;
    std::vector<uint32_t> places;
    for (uint32_t n = 3; n < 1300; n += 4)
    {
        samples[n] = older[n];
        places.push_back(n);
    }
    for (uint32_t n = 6500; n < kCount; n += 6)
    {
        samples[n] = samples[n - 1];
        places.push_back(n);
    }
    CHECK_EQ(gs::iq::repairSamples(samples.data(), kCount, older.data(), kCount / 2, kCount / 2), static_cast<uint32_t>(places.size()));
    for (const int shift : {0, 16, 32, 48})
    {
        float sum = 0.0f;
        for (const uint32_t n : places)
        {
            const gs::iq::Iq got = gs::iq::Iq::of(samples[n], shift, 8);
            const gs::iq::Iq want = gs::iq::Iq::of(right[n], shift, 8);
            sum += std::hypot(got.i - want.i, got.q - want.q) / std::sqrt(want.power());
        }
        CHECK(sum / static_cast<float>(places.size()) < 0.15f);
    }
    for (const uint32_t n : places)
    {
        samples[n] = right[n];
    }
    CHECK(samples == right);
}

TEST(IqRepair, GoodSamplesStay)
{
    const std::vector<uint64_t> older = fmSamples(1);
    const std::vector<uint64_t> right = fmSamples(2);
    std::vector<uint64_t> samples = right;
    CHECK_EQ(gs::iq::repairSamples(samples.data(), kCount, older.data(), kCount / 2, kCount / 2), 0u);
    CHECK_EQ(gs::iq::repairSamples(samples.data(), kCount, nullptr, kCount / 2, 0), 0u);
    CHECK(samples == right);
}

// The packets of a bank come in another order than the samples, and are changed one by one.
TEST(IqFormat, PartsOfABankInAnyOrder)
{
    std::mt19937_64 random(7);
    std::vector<uint64_t> from(kCount);
    for (uint64_t& sample : from)
    {
        sample = random();
    }
    const std::vector<uint32_t> ends = {0, 1, 4, 5, 2047, 5110, 8000, 8003, kCount - 1};
    for (int turn = 0; turn < 20; turn++)
    {
        std::vector<size_t> order(ends.size() - 1);
        for (size_t n = 0; n < order.size(); n++)
        {
            order[n] = n;
        }
        std::shuffle(order.begin(), order.end(), random);
        // What was there before must not shine through.
        std::vector<uint64_t> to(kCount);
        for (uint64_t& sample : to)
        {
            sample = random();
        }
        const uint64_t first = to[0];
        for (const size_t n : order)
        {
            gs::iq::convert8822e(&from[ends[n]], &to[ends[n]], ends[n + 1] - ends[n]);
        }
        CHECK(to[0] == ((first & ~uint64_t{0xffffff}) | (from[0] & 0xffffff)));
        for (uint32_t n = 1; n < kCount - 1; n++)
        {
            const uint64_t b = from[n - 1];
            CHECK(to[n] == ((from[n] & 0xffffff) | (b >> 44 & 0xfff) << 24 | (b >> 32 & 0xfff) << 36));
        }
    }
}

// The Avatar decoder gets the same samples from both chips. Any count, as a packet can end anywhere.
TEST(IqFormat, Rtl8822bAsRtl8822e)
{
    std::mt19937_64 random(9);
    for (const size_t count : {size_t{0}, size_t{1}, size_t{2}, size_t{7}, size_t{2047}})
    {
        std::vector<uint64_t> from(count);
        for (uint64_t& sample : from)
        {
            sample = random();
        }
        std::vector<uint64_t> to(count + 1, 0x1234);
        gs::iq::convert8822b(from.data(), to.data(), count);
        for (size_t n = 0; n < count; n++)
        {
            const uint64_t i = from[n] >> 24 & 0xfff;
            const uint64_t q = from[n] >> 36 & 0xfff;
            CHECK(to[n] == ((from[n] & 0xffffff) | q << 32 | i << 44));
        }
        CHECK(to[count] == 0x1234);
    }
}
