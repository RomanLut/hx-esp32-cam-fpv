#pragma once

#include <cmath>
#include <cstdint>

namespace gs::iq
{

//===================================================================================
//===================================================================================
// One antenna of a sample in the format of the RTL8822B.
struct Iq
{
    float i = 0.0f;
    float q = 0.0f;

    static Iq of(uint64_t sample, int shift)
    {
        const auto part = [sample](int at) { return static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(sample >> at) << 20) >> 20); };
        return {part(shift), part(shift + 12)};
    }

    uint64_t bits(int shift) const
    {
        const auto part = [](float value) { return static_cast<uint64_t>(std::lround(std::fmin(std::fmax(value, -2048.0f), 2047.0f))) & 0xfffu; };
        return (part(i) | part(q) << 12) << shift;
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
// Two good samples are never the same in all 48 bits, except by a rare chance that does no harm.
// Returns how many there were.
inline uint32_t repairSamples(uint64_t* samples, uint32_t count, const uint64_t* older, uint32_t head, uint32_t tail)
{
    uint32_t repaired = 0;
    const auto replace = [&](uint32_t n, bool after_is_good)
    {
        uint64_t sample = 0;
        for (const int shift : {0, 24})
        {
            const Iq after = after_is_good ? Iq::of(samples[n + 1], shift) : Iq{};
            sample |= between(Iq::of(samples[n - 2], shift), Iq::of(samples[n - 1], shift), after_is_good ? &after : nullptr).bits(shift);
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
