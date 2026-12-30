#pragma once

#include <cmath>
#include <cstdint>

namespace gs::iq
{

//===================================================================================
//===================================================================================
// One antenna of a sample in the format of the RTL8822B, I and Q with 12 bits each. With 8 bits it is one of the two samples
// of an antenna in a pair of its converters.
struct Iq
{
    float i = 0.0f;
    float q = 0.0f;

    static Iq of(uint64_t sample, int shift, int width = 12)
    {
        const auto part = [sample, width](int at) { return static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(sample >> at) << (32 - width)) >> (32 - width)); };
        return {part(shift), part(shift + width)};
    }

    uint64_t bits(int shift, int width = 12) const
    {
        const float most = static_cast<float>(1 << (width - 1));
        const auto part = [most, width](float value)
        { return static_cast<uint64_t>(std::lround(std::fmin(std::fmax(value, -most), most - 1.0f))) & ((1u << width) - 1); };
        return (part(i) | part(q) << width) << shift;
    }

    float power() const { return i * i + q * q; }
};

//===================================================================================
//===================================================================================
// The sample between two others of an FM signal. The one before them tells how far the phase turns from sample
// to sample: that decides between the two directions in the middle of the neighbours.
inline Iq between(Iq earlier, Iq before, const Iq* after)
{
    const float power = before.power();
    const float scale = 1.0f / std::sqrt(std::fmax(power * earlier.power(), 1.0f));
    const Iq turn = {(before.i * earlier.i + before.q * earlier.q) * scale, (before.q * earlier.i - before.i * earlier.q) * scale};
    const Iq expected = {before.i * turn.i - before.q * turn.q, before.i * turn.q + before.q * turn.i};
    if (after == nullptr)
    {
        return expected;
    }
    const Iq sum = {before.i + after->i, before.q + after->q};
    if (sum.power() < 0.1f * (power + after->power()))
    {
        // Half a turn apart: the middle is only noise.
        return expected;
    }
    const float sign = sum.i * expected.i + sum.q * expected.q < 0.0f ? -1.0f : 1.0f;
    const float size = sign * std::sqrt(0.5f * (power + after->power()) / sum.power());
    return {sum.i * size, sum.q * size};
}

//===================================================================================
//===================================================================================
// Replaces the samples that got lost because a bank was sent and filled at the same time, see realtek_stream.S.
// They stand alone between good ones and are easy to tell: in the first `head` samples a lost one still has the
// value of the round before (`older`, or nullptr), in the last `tail` samples it is a copy of the one before it.
// Two good samples are never the same in all 48 bits, except by a rare chance that does no harm. In pairs of the converters each
// of the four is a signal of its own with this rate.
// Returns how many there were.
inline uint32_t repairSamples(uint64_t* samples, uint32_t count, const uint64_t* older, uint32_t head, uint32_t tail)
{
    uint32_t repaired = 0;
    const auto replace = [&](uint32_t n, bool after_is_good)
    {
        uint64_t sample = 0;
        // The upper 16 bits of a normal sample are empty.
        const bool pairs = (samples[n - 1] | samples[n - 2]) >> 48 != 0;
        const int width = pairs ? 8 : 12;
        for (int shift = 0; shift < (pairs ? 64 : 48); shift += 2 * width)
        {
            const Iq after = after_is_good ? Iq::of(samples[n + 1], shift, width) : Iq{};
            sample |= between(Iq::of(samples[n - 2], shift, width), Iq::of(samples[n - 1], shift, width), after_is_good ? &after : nullptr).bits(shift, width);
        }
        samples[n] = sample;
        repaired++;
    };
    if (older != nullptr)
    {
        for (uint32_t n = 2; n < head; n++)
        {
            if (samples[n] == older[n])
            {
                replace(n, n + 1 < count && samples[n + 1] != older[n + 1]);
            }
        }
    }
    uint64_t before = tail < count ? samples[count - tail - 1] : 0;
    for (uint32_t n = count - tail; n < count; n++)
    {
        // Compared as they came, not with a sample that was just replaced.
        const uint64_t now = samples[n];
        if (now == before && n >= 2)
        {
            replace(n, n + 1 < count && samples[n + 1] != now);
        }
        before = now;
    }
    return repaired;
}

}
