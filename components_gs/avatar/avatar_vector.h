#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

// Four or more numbers at once, for the loops that a headset has to run in a few milliseconds. The compiler makes NEON or SSE
// of these types; the functions are for what it does not find by itself.
namespace gs::avatar
{

using Four = float __attribute__((vector_size(16)));
using FourInts = int32_t __attribute__((vector_size(16)));
using Shorts = int16_t __attribute__((vector_size(16)));
using Bytes = int8_t __attribute__((vector_size(16)));
// The same without a sign.
using SmallNumbers = uint8_t __attribute__((vector_size(16)));
using Longs = uint64_t __attribute__((vector_size(16)));

// The next 16 bytes from any address. On 32-bit ARM, GCC makes a memcpy() of a vector with four registers of 4 bytes and
// the stack, and the processor waits there each time: on a Raspberry Pi 4 a piece of the video took twice as long.
template <typename Vector>
inline Vector loaded(const void* from)
{
#if defined(__ARM_NEON) && !defined(__aarch64__)
    return reinterpret_cast<Vector>(vld1q_u8(static_cast<const uint8_t*>(from)));
#else
    Vector values;
    std::memcpy(&values, from, sizeof(values));
    return values;
#endif
}

template <typename Vector>
inline void stored(void* to, Vector values)
{
#if defined(__ARM_NEON) && !defined(__aarch64__)
    vst1q_u8(static_cast<uint8_t*>(to), reinterpret_cast<uint8x16_t>(values));
#else
    std::memcpy(to, &values, sizeof(values));
#endif
}

inline Four load(const float* from)
{
    return loaded<Four>(from);
}

inline void store(float* to, Four values)
{
    stored(to, values);
}

// Four samples, multiplied with `scale`, or as they are when they are floats already.
inline Four loadScaled(const float* from, Four)
{
    return load(from);
}

inline Four loadScaled(const int16_t* from, Four scale)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    return vcvtq_f32_s32(vmovl_s16(vld1_s16(from))) * scale;
#else
    return Four{static_cast<float>(from[0]), static_cast<float>(from[1]), static_cast<float>(from[2]), static_cast<float>(from[3])} * scale;
#endif
}

inline Four all(float value)
{
    return Four{value, value, value, value};
}

// Picks numbers from a and b: of four each, a has the places 0 to 3 and b 4 to 7.
template <int... kPlaces, typename Vector>
inline Vector picked(Vector a, Vector b)
{
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ < 12
    // The compilers of the Raspberry Pi and the Radxa do not know the function below.
#if defined(__ARM_NEON) && !defined(__aarch64__)
    // And they make a table of these, which takes several times as long.
    if constexpr (sizeof...(kPlaces) == 4)
    {
        constexpr std::array<int, 4> kAll = {kPlaces...};
        const auto x = reinterpret_cast<uint32x4_t>(a);
        const auto y = reinterpret_cast<uint32x4_t>(b);
        if constexpr (kAll == std::array{0, 1, 4, 5})
        {
            return reinterpret_cast<Vector>(vcombine_u32(vget_low_u32(x), vget_low_u32(y)));
        }
        else if constexpr (kAll == std::array{2, 3, 6, 7})
        {
            return reinterpret_cast<Vector>(vcombine_u32(vget_high_u32(x), vget_high_u32(y)));
        }
        else if constexpr (kAll == std::array{kAll[0], kAll[0], kAll[0], kAll[0]} && kAll[0] < 4)
        {
            return reinterpret_cast<Vector>(vdupq_lane_u32(kAll[0] < 2 ? vget_low_u32(x) : vget_high_u32(x), kAll[0] % 2));
        }
    }
#endif
    using Places = std::conditional_t<sizeof...(kPlaces) == 4, FourInts, std::conditional_t<sizeof...(kPlaces) == 8, Shorts, Bytes>>;
    return __builtin_shuffle(a, b, Places{kPlaces...});
#else
    return __builtin_shufflevector(a, b, kPlaces...);
#endif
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
#elif defined(__ARM_NEON)
    const auto pairs = [](Four x, Four y) { return vcombine_f32(vpadd_f32(vget_low_f32(x), vget_high_f32(x)), vpadd_f32(vget_low_f32(y), vget_high_f32(y))); };
    return pairs(pairs(a, b), pairs(c, d));
#else
    const Four ab = picked<0, 4, 2, 6>(a, b) + picked<1, 5, 3, 7>(a, b);
    const Four cd = picked<0, 4, 2, 6>(c, d) + picked<1, 5, 3, 7>(c, d);
    return picked<0, 1, 4, 5>(ab, cd) + picked<2, 3, 6, 7>(ab, cd);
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

// Without their signs.
inline Bytes sizeOf(Bytes a)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    return vabsq_s8(a);
#else
    const Bytes negative = a < 0;
    return (a ^ negative) - negative;
#endif
}

inline void store(uint64_t* to, Longs values)
{
    stored(to, values);
}

// 16 rows of 16 bytes become columns.
inline void transpose(std::array<Bytes, 16>& rows)
{
    for (int round = 0; round < 4; round++)
    {
        std::array<Bytes, 16> next;
        for (size_t n = 0; n < 8; n++)
        {
            next[2 * n] = picked<0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23>(rows[n], rows[n + 8]);
            next[2 * n + 1] = picked<8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31>(rows[n], rows[n + 8]);
        }
        rows = next;
    }
}

// A bit for each byte of the masks, which are 0 or -1: a number for each mask, the first byte lowest.
template <size_t kCount>
inline void storeBits(std::array<uint16_t, 8>& to, const std::array<Bytes, kCount>& masks)
{
    static_assert(kCount == 2 || kCount == 4 || kCount == 6);
#if defined(__aarch64__) || defined(__ARM_NEON)
    constexpr SmallNumbers kBits = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const auto bitsOf = [&](size_t n) { return reinterpret_cast<uint8x16_t>(reinterpret_cast<SmallNumbers>(masks[n]) & kBits); };
#endif
#if defined(__aarch64__)
    const uint8x16_t first = vpaddq_u8(bitsOf(0), bitsOf(1));
    uint8x16_t second = first;
    uint8x16_t third = first;
    if constexpr (kCount > 2)
    {
        second = vpaddq_u8(bitsOf(2), bitsOf(3));
    }
    if constexpr (kCount > 4)
    {
        third = vpaddq_u8(bitsOf(4), bitsOf(5));
    }
    vst1q_u16(to.data(), vreinterpretq_u16_u8(vpaddq_u8(vpaddq_u8(first, second), vpaddq_u8(third, third))));
#else
    for (size_t n = 0; n < kCount; n++)
    {
#if defined(__ARM_NEON)
        const uint8x16_t bits = bitsOf(n);
        const uint8x8_t pairs = vpadd_u8(vget_low_u8(bits), vget_high_u8(bits));
        const uint8x8_t fours = vpadd_u8(pairs, pairs);
        to[n] = vget_lane_u16(vreinterpret_u16_u8(vpadd_u8(fours, fours)), 0);
#elif defined(__SSE2__)
        to[n] = static_cast<uint16_t>(_mm_movemask_epi8(reinterpret_cast<__m128i>(masks[n])));
#else
        to[n] = 0;
        for (int bit = 0; bit < 16; bit++)
        {
            to[n] = static_cast<uint16_t>(to[n] | (masks[n][bit] & 1) << bit);
        }
#endif
    }
#endif
}

// 16 of the 16, 32 or 48 bytes from `from` on.
template <size_t kVectors>
inline Bytes bytesAt(const int8_t* from, Bytes places)
{
#if defined(__aarch64__)
    const auto which = reinterpret_cast<uint8x16_t>(places);
    if constexpr (kVectors == 3)
    {
        return vqtbl3q_s8(int8x16x3_t{{vld1q_s8(from), vld1q_s8(from + 16), vld1q_s8(from + 32)}}, which);
    }
    else if constexpr (kVectors == 2)
    {
        return vqtbl2q_s8(int8x16x2_t{{vld1q_s8(from), vld1q_s8(from + 16)}}, which);
    }
    else
    {
        return vqtbl1q_s8(vld1q_s8(from), which);
    }
#else
    Bytes bytes;
    for (int n = 0; n < 16; n++)
    {
        bytes[n] = from[places[n]];
    }
    return bytes;
#endif
}

// Rows become columns.
inline void transpose(Four& a, Four& b, Four& c, Four& d)
{
    const Four ab_even = picked<0, 4, 2, 6>(a, b);
    const Four ab_odd = picked<1, 5, 3, 7>(a, b);
    const Four cd_even = picked<0, 4, 2, 6>(c, d);
    const Four cd_odd = picked<1, 5, 3, 7>(c, d);
    a = picked<0, 1, 4, 5>(ab_even, cd_even);
    b = picked<0, 1, 4, 5>(ab_odd, cd_odd);
    c = picked<2, 3, 6, 7>(ab_even, cd_even);
    d = picked<2, 3, 6, 7>(ab_odd, cd_odd);
}

// Four samples as the RTL8822E sends them, 12 bits each: real and imaginary parts of antenna A, then those of B. The
// bits go to the upper end of 32 and come back with their sign.
inline std::array<FourInts, 4> samplesAt(const uint64_t* from)
{
    const auto first = loaded<FourInts>(from);
    const auto second = loaded<FourInts>(from + 2);
    const FourInts low = picked<0, 2, 4, 6>(first, second);
    const FourInts high = picked<1, 3, 5, 7>(first, second);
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
