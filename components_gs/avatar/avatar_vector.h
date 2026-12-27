#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

// Four numbers at once, for the loops that a headset has to run in a few milliseconds. The compiler makes NEON or SSE
// of these types; the functions are for what it does not find by itself.
namespace gs::avatar
{

using Four = float __attribute__((vector_size(16)));
using FourInts = int32_t __attribute__((vector_size(16)));
using Bytes = int8_t __attribute__((vector_size(16)));

inline Four load(const float* from)
{
    Four values;
    std::memcpy(&values, from, sizeof(values));
    return values;
}

inline void store(float* to, Four values)
{
    std::memcpy(to, &values, sizeof(values));
}

inline Four all(float value)
{
    return Four{value, value, value, value};
}

inline float sumOf(Four values)
{
#if defined(__aarch64__)
    return vaddvq_f32(values);
#else
    return values[0] + values[1] + values[2] + values[3];
#endif
}

// The sums of a, b, c and d.
inline Four sumsOf(Four a, Four b, Four c, Four d)
{
#if defined(__aarch64__)
    return vpaddq_f32(vpaddq_f32(a, b), vpaddq_f32(c, d));
#else
    const Four ab = __builtin_shufflevector(a, b, 0, 4, 2, 6) + __builtin_shufflevector(a, b, 1, 5, 3, 7);
    const Four cd = __builtin_shufflevector(c, d, 0, 4, 2, 6) + __builtin_shufflevector(c, d, 1, 5, 3, 7);
    return __builtin_shufflevector(ab, cd, 0, 1, 4, 5) + __builtin_shufflevector(ab, cd, 2, 3, 6, 7);
#endif
}

inline Four smaller(Four a, Four b)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    return vminq_f32(a, b);
#else
    return a < b ? a : b;
#endif
}

inline Four larger(Four a, Four b)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    return vmaxq_f32(a, b);
#else
    return a > b ? a : b;
#endif
}

inline Four sizeOf(Four a)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    return vabsq_f32(a);
#else
    return a < 0.0f ? -a : a;
#endif
}

// One divided by a positive number. A division takes many times as long as a multiplication; this is right to 16 bits.
inline Four inverseOf(Four a)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    const Four inverse = vrecpeq_f32(a);
    return inverse * vrecpsq_f32(a, inverse);
#else
    return all(1.0f) / a;
#endif
}

// Without what is behind the point.
inline FourInts wholeOf(Four a)
{
    return __builtin_convertvector(a, FourInts);
}

inline Four floatsOf(FourInts a)
{
    return __builtin_convertvector(a, Four);
}

// The nearest whole numbers, for numbers far below 2^31.
inline FourInts roundedOf(Four a)
{
#if defined(__aarch64__)
    return vcvtaq_s32_f32(a);
#else
    return wholeOf(a < 0.0f ? a - 0.5f : a + 0.5f);
#endif
}

// 16 numbers as bytes, those that are too large as the largest ones.
inline Bytes bytesOf(FourInts a, FourInts b, FourInts c, FourInts d)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int16x8_t ab = vcombine_s16(vqmovn_s32(a), vqmovn_s32(b));
    const int16x8_t cd = vcombine_s16(vqmovn_s32(c), vqmovn_s32(d));
    return vcombine_s8(vqmovn_s16(ab), vqmovn_s16(cd));
#elif defined(__SSE2__)
    const auto ab = _mm_packs_epi32(reinterpret_cast<__m128i>(a), reinterpret_cast<__m128i>(b));
    const auto cd = _mm_packs_epi32(reinterpret_cast<__m128i>(c), reinterpret_cast<__m128i>(d));
    return reinterpret_cast<Bytes>(_mm_packs_epi16(ab, cd));
#else
    Bytes bytes;
    for (int n = 0; n < 4; n++)
    {
        bytes[n] = static_cast<int8_t>(std::clamp(a[n], -128, 127));
        bytes[n + 4] = static_cast<int8_t>(std::clamp(b[n], -128, 127));
        bytes[n + 8] = static_cast<int8_t>(std::clamp(c[n], -128, 127));
        bytes[n + 12] = static_cast<int8_t>(std::clamp(d[n], -128, 127));
    }
    return bytes;
#endif
}

// Rows become columns.
inline void transpose(Four& a, Four& b, Four& c, Four& d)
{
    const Four ab_even = __builtin_shufflevector(a, b, 0, 4, 2, 6);
    const Four ab_odd = __builtin_shufflevector(a, b, 1, 5, 3, 7);
    const Four cd_even = __builtin_shufflevector(c, d, 0, 4, 2, 6);
    const Four cd_odd = __builtin_shufflevector(c, d, 1, 5, 3, 7);
    a = __builtin_shufflevector(ab_even, cd_even, 0, 1, 4, 5);
    b = __builtin_shufflevector(ab_odd, cd_odd, 0, 1, 4, 5);
    c = __builtin_shufflevector(ab_even, cd_even, 2, 3, 6, 7);
    d = __builtin_shufflevector(ab_odd, cd_odd, 2, 3, 6, 7);
}

// Four samples as the RTL8822E sends them, 12 bits each: real and imaginary parts of antenna A, then those of B. The
// bits go to the upper end of 32 and come back with their sign.
inline std::array<FourInts, 4> samplesAt(const uint64_t* from)
{
    FourInts first;
    FourInts second;
    std::memcpy(&first, from, sizeof(first));
    std::memcpy(&second, from + 2, sizeof(second));
    const FourInts low = __builtin_shufflevector(first, second, 0, 2, 4, 6);
    const FourInts high = __builtin_shufflevector(first, second, 1, 3, 5, 7);
    return {(low << 20) >> 20, (low << 8) >> 20, (high << 8) >> 20, (high << 20) >> 20};
}

// Sums of `kCount` values, each multiplied with its tap, for the real and the imaginary parts.
template <size_t kCount>
inline std::array<float, 2> filtered(const float* taps, const float* re, const float* im)
{
    static_assert(kCount % 4 == 0);
    Four sum_re = {};
    Four sum_im = {};
    for (size_t n = 0; n < kCount; n += 4)
    {
        const Four tap = load(taps + n);
        sum_re += tap * load(re + n);
        sum_im += tap * load(im + n);
    }
    return {sumOf(sum_re), sumOf(sum_im)};
}

} // namespace gs::avatar
