#pragma once

#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace gs::iq
{

// Antenna A of a sample in the format of the RTL8822B; B is the rest.
constexpr uint64_t kAntennaA = 0xffffff;

//===================================================================================
//===================================================================================
// Antenna B of a sample of the RTL8822E in the format of the RTL8822B. It comes with Q in bits 32-43 and I in 44-55.
constexpr uint64_t antennaB8822e(uint64_t sample)
{
    return (sample >> 20 & 0xfff000000u) | (sample << 4 & 0xfff000000000u);
}

//===================================================================================
//===================================================================================
// The other way: antenna B of a sample of the RTL8822B, with I in bits 24-35 and Q in 36-47, in the format of the
// RTL8822E.
constexpr uint64_t antennaB8822b(uint64_t sample)
{
    return (sample << 20 & 0xfff00000000000u) | (sample >> 4 & 0xfff00000000u);
}

//===================================================================================
//===================================================================================
// Changes samples of the RTL8822B to the format of the RTL8822E. Unlike below, each sample stays by itself.
inline void convert8822b(const uint64_t* __restrict from, uint64_t* __restrict to, size_t count)
{
    size_t n = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint64x2_t antenna_a = vdupq_n_u64(kAntennaA);
    const uint64x2_t high = vdupq_n_u64(0xfff00000000000u);
    const uint64x2_t low = vdupq_n_u64(0xfff00000000u);
    for (; n + 2 <= count; n += 2)
    {
        const uint64x2_t in = vld1q_u64(from + n);
        const uint64x2_t b = vorrq_u64(vandq_u64(vshlq_n_u64(in, 20), high), vandq_u64(vshrq_n_u64(in, 4), low));
        vst1q_u64(to + n, vbslq_u64(antenna_a, in, b));
    }
#endif
    for (; n < count; n++)
    {
        to[n] = (from[n] & kAntennaA) | antennaB8822b(from[n]);
    }
}

//===================================================================================
//===================================================================================
// Changes a part of a bank of the RTL8822E to the format of the RTL8822B. Antenna B is a sample ahead beyond the
// 175 ns, so it goes one sample further: `to` has room for one more than `count`. That one gets only its antenna B
// here and the first one only its A, the other half of both is left alone. So the parts of a bank can come in any order.
inline void convert8822e(const uint64_t* __restrict from, uint64_t* __restrict to, size_t count)
{
    if (count == 0)
    {
        return;
    }
    to[0] = (to[0] & ~kAntennaA) | (from[0] & kAntennaA);
    size_t n = 1;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint64x2_t antenna_a = vdupq_n_u64(kAntennaA);
    const uint64x2_t low = vdupq_n_u64(0xfff000000u);
    const uint64x2_t high = vdupq_n_u64(0xfff000000000u);
    for (; n + 4 <= count; n += 4)
    {
        const uint64x2_t before0 = vld1q_u64(from + n - 1);
        const uint64x2_t before1 = vld1q_u64(from + n + 1);
        const uint64x2_t b0 = vorrq_u64(vandq_u64(vshrq_n_u64(before0, 20), low), vandq_u64(vshlq_n_u64(before0, 4), high));
        const uint64x2_t b1 = vorrq_u64(vandq_u64(vshrq_n_u64(before1, 20), low), vandq_u64(vshlq_n_u64(before1, 4), high));
        vst1q_u64(to + n, vbslq_u64(antenna_a, vld1q_u64(from + n), b0));
        vst1q_u64(to + n + 2, vbslq_u64(antenna_a, vld1q_u64(from + n + 2), b1));
    }
#endif
    for (; n < count; n++)
    {
        to[n] = (from[n] & kAntennaA) | antennaB8822e(from[n - 1]);
    }
    to[count] = (to[count] & kAntennaA) | antennaB8822e(from[count - 1]);
}

// Bits that are always 0 in a pair of the converters of the RTL8822E. In its normal samples they are the upper ones of Q.
constexpr uint64_t kNeverInPair8822e = 0xf00000;

//===================================================================================
//===================================================================================
// Pairs of the converters of the RTL8822E in the format of those of the RTL8822B: two samples of one antenna, 6.25 ns apart. It
// gives the earlier one in the lower half of a word and the later one in the upper half, each with I in 10 bits and Q in the next
// 10. The other chip has 8 bits, the later sample first, and antenna B in the upper half. That gets antenna A once more here.
//
// The values are halved: the converters have a noise of 0.8, so little is lost, and the signal may be stronger.
inline void convertPairs8822e(const uint64_t* __restrict from, uint64_t* __restrict to, size_t count)
{
    size_t n = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    for (; n + 4 <= count; n += 4)
    {
        const int32x4_t in0 = vreinterpretq_s32_u64(vld1q_u64(from + n));
        const int32x4_t in1 = vreinterpretq_s32_u64(vld1q_u64(from + n + 2));
        // 64 times the values, then half of them. Both end at the limits of 8 bits.
        const int8x8_t i = vqrshrn_n_s16(vcombine_s16(vshrn_n_s32(vshlq_n_s32(in0, 22), 16), vshrn_n_s32(vshlq_n_s32(in1, 22), 16)), 7);
        const int8x8_t q = vqrshrn_n_s16(vcombine_s16(vshrn_n_s32(vshlq_n_s32(in0, 12), 16), vshrn_n_s32(vshlq_n_s32(in1, 12), 16)), 7);
        const int8x8x2_t samples = vzip_s8(i, q);
        const uint32x4_t words = vreinterpretq_u32_u16(vrev32q_u16(vreinterpretq_u16_s8(vcombine_s8(samples.val[0], samples.val[1]))));
        const uint32x4x2_t twice = vzipq_u32(words, words);
        vst1q_u64(to + n, vreinterpretq_u64_u32(twice.val[0]));
        vst1q_u64(to + n + 2, vreinterpretq_u64_u32(twice.val[1]));
    }
#endif
    for (; n < count; n++)
    {
        const auto part = [word = from[n]](int at)
        {
            const int32_t value = static_cast<int32_t>(static_cast<uint32_t>(word >> at) << 22) >> 22;
            const int32_t half = (value + 1) >> 1;
            return static_cast<uint64_t>(static_cast<uint8_t>(half > 127 ? 127 : half < -128 ? -128 : half));
        };
        const uint64_t half = part(32) | part(42) << 8 | part(0) << 16 | part(10) << 24;
        to[n] = half | half << 32;
    }
}

//===================================================================================
//===================================================================================
// Whether a word of the RTL8822E may be a pair: both samples are nearly the same then. About every second normal sample has one of
// the bits that a pair never has, and few of the others look like this.
inline bool maybePair8822e(uint64_t word)
{
    if ((word & kNeverInPair8822e) != 0)
    {
        return false;
    }
    const auto part = [word](int at) { return static_cast<int32_t>(static_cast<uint32_t>(word >> at) << 22) >> 22; };
    const int32_t i = part(32) - part(0);
    const int32_t q = part(42) - part(10);
    return 4 * (i * i + q * q) <= part(0) * part(0) + part(10) * part(10) + 1000;
}

//===================================================================================
//===================================================================================
// The words of a bank of the RTL8822E that are pairs. The input changes from one word to the next, and at most once in a bank.
struct PairStretch
{
    size_t from;
    size_t to;
};

//===================================================================================
//===================================================================================
// Finds them. For a few words beside the change, which may look like both kinds, it can be wrong.
//
// Only the bits that a pair never has are certain, and a normal sample may miss them for a whole line: a level of the picture at
// a multiple of 5 MHz does not turn the phase. But not for a whole bank.
inline PairStretch pairStretch8822e(const uint64_t* words, size_t count)
{
    constexpr size_t kBlock = 64;
    const auto normal_in = [words, count](size_t from)
    {
        uint64_t bits = 0;
        for (size_t n = from; n < from + kBlock && n < count; n++)
        {
            bits |= words[n];
        }
        return (bits & kNeverInPair8822e) != 0;
    };
    size_t first = 0;
    while (first < count && !normal_in(first))
    {
        first += kBlock;
    }
    if (first >= count)
    {
        return {0, count};
    }
    size_t last = (count - 1) / kBlock * kBlock;
    while (!normal_in(last))
    {
        last -= kBlock;
    }
    while ((words[first] & kNeverInPair8822e) == 0)
    {
        first++;
    }
    last = last + kBlock < count ? last + kBlock : count;
    while ((words[last - 1] & kNeverInPair8822e) == 0)
    {
        last--;
    }
    // One word may look like a pair by chance, but not eight.
    const auto pairs_in = [words](size_t from, size_t to)
    {
        while (from < to && maybePair8822e(words[from]))
        {
            from++;
        }
        return from == to;
    };
    constexpr size_t kSure = 8;
    // The normal samples go from `first` to before `last` for sure. The longer rest beside them are the pairs.
    if (first > count - last)
    {
        while (first > 0 && !pairs_in(first > kSure ? first - kSure : 0, first))
        {
            first--;
        }
        return {0, first};
    }
    while (last < count && !pairs_in(last, last + kSure < count ? last + kSure : count))
    {
        last++;
    }
    return {last, count};
}

}
