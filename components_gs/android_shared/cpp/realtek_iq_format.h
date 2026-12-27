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

}
