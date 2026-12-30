#pragma once

// The loops of the Analog mode that take most of its processor time, for ARM. Next to each call in gs_analog_decoder.cpp,
// gs_analog_radio.cpp and gs_analog_enlarger.cpp is the same loop in plain C++, which the other processors use and which says
// what is computed. They are written for 64 bit ARM; gs_neon_arm32.h adds what 32 bit ARM lacks.

#if defined(__aarch64__) || (defined(__arm__) && defined(__ARM_NEON))
#define GS_ANALOG_NEON 1
#else
#define GS_ANALOG_NEON 0
#endif

#if GS_ANALOG_NEON

#include <arm_neon.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include "gs_neon_arm32.h"

namespace gs::analog::neon
{
#if defined(__arm__)
using namespace gs::neon32;
#endif

//===================================================================================
//===================================================================================
// Directions of eight vectors, 65536 for a full turn, and nearly their lengths, see kPowerOfStrength. A direction is off by
// a unit or two: much less than the noise of the best signal.
[[gnu::always_inline]] inline int16x8_t direction(int16x8_t x, int16x8_t y, int16x8_t& length)
{
    const int16x8_t ax = vqabsq_s16(x);
    const int16x8_t ay = vqabsq_s16(y);
    const int16x8_t longer = vmaxq_s16(ax, ay);
    const int16x8_t shorter = vminq_s16(ax, ay);
    length = vsraq_n_s16(vsraq_n_s16(longer, shorter, 2), shorter, 3);
    // Both shifted up as far as the longer one goes. Its inverse from the estimate has 8 good bits and 14 in all.
    const int16x8_t room = vreinterpretq_s16_u16(vclzq_u16(vreinterpretq_u16_s16(longer)));
    const uint16x8_t high = vshlq_u16(vreinterpretq_u16_s16(longer), room);
    const int16x8_t low = vreinterpretq_s16_u16(vshrq_n_u16(vshlq_u16(vreinterpretq_u16_s16(shorter), room), 1));
    const uint32x4_t estimate_0 = vrecpeq_u32(vshll_n_u16(vget_low_u16(high), 16));
    const uint32x4_t estimate_1 = vrecpeq_u32(vshll_high_n_u16(high, 16));
    const int16x8_t inverse = vreinterpretq_s16_u16(vshrq_n_u16(vuzp2q_u16(vreinterpretq_u16_u32(estimate_0), vreinterpretq_u16_u32(estimate_1)), 1));
    // The ratio, and once more for what the first one leaves over.
    const int16x8_t first = vqshlq_n_s16(vqrdmulhq_s16(low, inverse), 1);
    const int16x8_t rest = vsubq_s16(low, vqrdmulhq_s16(first, vreinterpretq_s16_u16(vshrq_n_u16(high, 1))));
    const int16x8_t t = vqaddq_s16(first, vqrdmulhq_s16(vshlq_n_s16(rest, 1), inverse));
    const int16x8_t s = vqrdmulhq_s16(t, t);
    const int16x8_t start = vaddq_s16(vdupq_n_s16(10422), vqrdmulhq_n_s16(s, -3350));
    const int16x8_t end = vaddq_s16(vdupq_n_s16(1526), vqrdmulhq_n_s16(s, -407));
    int16x8_t r = vaddq_s16(start, vqrdmulhq_s16(vqrdmulhq_s16(s, s), end));
    r = vqrdmulhq_s16(t, r);
    r = vbslq_s16(vcgtq_s16(ay, ax), vsubq_s16(vdupq_n_s16(16384), r), r);
    // It turns the other way in two of the quarters, and starts at half a turn where x is negative.
    const int16x8_t back = vshrq_n_s16(veorq_s16(x, y), 15);
    const int16x8_t half = vandq_s16(x, vdupq_n_s16(INT16_MIN));
    return vaddq_s16(vsubq_s16(veorq_s16(r, back), back), half);
}

//===================================================================================
//===================================================================================
// The balance of an antenna, with the members of AnalogDecoder::Balance, for samples in 1/16.
struct Factors
{
    template <typename Balance>
    explicit Factors(const Balance& balance)
        : offset_i(vdupq_n_s16(whole(16.0f * balance.offset_i))), offset_q(vdupq_n_s16(whole(16.0f * balance.offset_q))),
          more(whole(32768.0f * (balance.gain - 1.0f))), skew(whole(32768.0f * balance.skew))
    {
    }
    static int16_t whole(float value) { return static_cast<int16_t>(value < 0.0f ? value - 0.5f : value + 0.5f); }

    int16x8_t offset_i;
    int16x8_t offset_q;
    int16_t more;
    int16_t skew;
};

//===================================================================================
//===================================================================================
// Phases of eight samples of an antenna, and their strengths in 1/8. The samples come in 1/16, which fills 16 bits, and are
// halved with the offset taken off, so that there is room for the gain. Otherwise strong samples end at the limit and turn to a
// wrong direction.
[[gnu::always_inline]] inline int16x8_t balanced(uint16x8_t i_top, uint16x8_t q_top, const Factors& set, int16x8_t& length)
{
    const int16x8_t i = vhsubq_s16(vreinterpretq_s16_u16(i_top), set.offset_i);
    const int16x8_t q = vhsubq_s16(vreinterpretq_s16_u16(q_top), set.offset_q);
    const int16x8_t y = vaddq_s16(q, vaddq_s16(vqrdmulhq_n_s16(q, set.more), vqrdmulhq_n_s16(i, set.skew)));
    return direction(i, y, length);
}

//===================================================================================
//===================================================================================
// Phases and strengths of the samples of both antennas. "count" is a multiple of eight. Without kStrengths the strengths are
// left out.
template <bool kStrengths, typename Balance>
void phases(const uint64_t* samples, size_t count, const Balance& a, const Balance& b, int16_t* phase_a, int16_t* phase_b, int16_t* strength_a, int16_t* strength_b)
{
    const Factors of_a(a);
    const Factors of_b(b);
    const auto antenna = [](uint16x8_t i_top, uint16x8_t q_top, const Factors& set, int16_t* phase, [[maybe_unused]] int16_t* strength)
    {
        int16x8_t length;
        vst1q_s16(phase, balanced(i_top, q_top, set, length));
        if constexpr (kStrengths)
        {
            vst1q_s16(strength, length);
        }
    };
    const uint16x8_t top = vdupq_n_u16(0xfff0);
    for (size_t n = 0; n < count; n += 8)
    {
        // The four words of eight samples; the last one is empty.
        __builtin_prefetch(samples + n + 128);
        const uint16x8x4_t words = vld4q_u16(reinterpret_cast<const uint16_t*>(samples + n));
        const uint16x8_t a_i = vshlq_n_u16(words.val[0], 4);
        const uint16x8_t a_q = vandq_u16(vsliq_n_u16(vshrq_n_u16(words.val[0], 8), words.val[1], 8), top);
        const uint16x8_t b_i = vandq_u16(vsliq_n_u16(vshrq_n_u16(words.val[1], 4), words.val[2], 12), top);
        const uint16x8_t b_q = vandq_u16(words.val[2], top);
        antenna(a_i, a_q, of_a, phase_a + n, kStrengths ? strength_a + n : nullptr);
        antenna(b_i, b_q, of_b, phase_b + n, kStrengths ? strength_b + n : nullptr);
    }
}

//===================================================================================
//===================================================================================
// The phases in the middle of pairs, the turns within them less "middle", and the strengths of both antennas, see PairPhases.
// "count" is a multiple of eight. An Antenna has these three as pointers.
template <typename Balance, typename Antenna>
void pairs(const uint64_t* words, size_t count, const std::array<Balance, 2>& balance, int16_t middle, const std::array<Antenna, 2>& out)
{
    const Factors of_a(balance[0]);
    const Factors of_b(balance[1]);
    const auto antenna = [middle](uint16x8_t late, uint16x8_t early, const Factors& set, const Antenna& to, size_t n)
    {
        const uint16x8_t top = vdupq_n_u16(0xff00);
        int16x8_t length;
        const int16x8_t after = balanced(vshlq_n_u16(late, 8), vandq_u16(late, top), set, length);
        const int16x8_t before = balanced(vshlq_n_u16(early, 8), vandq_u16(early, top), set, length);
        const int16x8_t turn = vsubq_s16(after, before);
        vst1q_s16(to.phase + n, vsraq_n_s16(before, turn, 1));
        vst1q_s16(to.turn + n, vsubq_s16(turn, vdupq_n_s16(middle)));
        vst1q_s16(to.strength + n, length);
    };
    for (size_t n = 0; n < count; n += 8)
    {
        __builtin_prefetch(words + n + 128);
        const uint16x8x4_t parts = vld4q_u16(reinterpret_cast<const uint16_t*>(words + n));
        antenna(parts.val[0], parts.val[1], of_a, out[0], n);
        antenna(parts.val[2], parts.val[3], of_b, out[1], n);
    }
}

//===================================================================================
//===================================================================================
// The same of antenna A only.
template <typename Balance, typename Antenna>
void onePairs(const uint64_t* words, size_t count, const Balance& balance, int16_t middle, const Antenna& out)
{
    const Factors set(balance);
    const uint16x8_t top = vdupq_n_u16(0xff00);
    for (size_t n = 0; n < count; n += 8)
    {
        __builtin_prefetch(words + n + 128);
        const uint32x4x2_t low = vld2q_u32(reinterpret_cast<const uint32_t*>(words + n));
        const uint32x4x2_t next = vld2q_u32(reinterpret_cast<const uint32_t*>(words + n + 4));
        const uint16x8x2_t parts = vuzpq_u16(vreinterpretq_u16_u32(low.val[0]), vreinterpretq_u16_u32(next.val[0]));
        int16x8_t length;
        const int16x8_t after = balanced(vshlq_n_u16(parts.val[0], 8), vandq_u16(parts.val[0], top), set, length);
        const int16x8_t before = balanced(vshlq_n_u16(parts.val[1], 8), vandq_u16(parts.val[1], top), set, length);
        const int16x8_t turn = vsubq_s16(after, before);
        vst1q_s16(out.phase + n, vsraq_n_s16(before, turn, 1));
        vst1q_s16(out.turn + n, vsubq_s16(turn, vdupq_n_s16(middle)));
        vst1q_s16(out.strength + n, length);
    }
}

//===================================================================================
//===================================================================================
// The mean frequency of both antennas, and the phases of antenna B an eighth of a sample before its next ones, see PairPhases.
// "count" is a multiple of eight.
inline void mixPairs(const int16_t* turn_a, const int16_t* turn_b, const int16_t* phase_b, int16_t share, int16_t most, int16_t middle, int16_t* frequency,
                     int16_t* earlier_b, size_t count)
{
    const auto mean = [&](size_t at)
    {
        const int16x8_t a = vld1q_s16(turn_a + at);
        const int16x8_t both = vqaddq_s16(a, vqdmulhq_n_s16(vqsubq_s16(vld1q_s16(turn_b + at), a), share));
        return vmaxq_s16(vminq_s16(both, vdupq_n_s16(most)), vdupq_n_s16(static_cast<int16_t>(-most)));
    };
    for (size_t n = 0; n < count; n += 8)
    {
        vst1q_s16(frequency + n, vshlq_n_s16(mean(n), 3));
        vst1q_s16(earlier_b + n, vsubq_s16(vld1q_s16(phase_b + n + 1), vshlq_n_s16(vaddq_s16(mean(n + 1), vdupq_n_s16(middle)), 2)));
    }
}

//===================================================================================
//===================================================================================
// Adds the directions of the steps between the phases as unit vectors, 32768 long, see AnalogDecoder::findLines(). One phase
// before the first is read. "count" is a multiple of eight.
inline void addDirections(const int16_t* phases, int32_t* sum_x, int32_t* sum_y, size_t count)
{
    // The same two parabolas and correction as in sine().
    const auto add = [](int16x8_t phase, int32_t* sum)
    {
        const int16x8_t rest = vsubq_s16(vdupq_n_s16(INT16_MAX), vqabsq_s16(phase));
        const int16x8_t y = vqshlq_n_s16(vqrdmulhq_s16(phase, rest), 2);
        const int16x8_t sine = vaddq_s16(y, vqrdmulhq_n_s16(vsubq_s16(vqrdmulhq_s16(y, vqabsq_s16(y)), y), 7373));
        vst1q_s32(sum, vaddw_s16(vld1q_s32(sum), vget_low_s16(sine)));
        vst1q_s32(sum + 4, vaddw_high_s16(vld1q_s32(sum + 4), sine));
    };
    for (size_t n = 0; n < count; n += 8)
    {
        const int16x8_t step = vsubq_s16(vld1q_s16(phases + n), vld1q_s16(phases + n - 1));
        add(vaddq_s16(step, vdupq_n_s16(16384)), sum_x + n);
        add(step, sum_y + n);
    }
}

// What the evidence of a line is made of, see AnalogDecoder::processLine(). The tables have 32 places.
struct Evidence
{
    int16_t middle;
    // In the unit of the values, like "lowest".
    int16_t value_of_middle;
    int16_t split;
    int16_t offset;
    int16_t higher;
    int16_t lowest;
    const int8_t* curve;
    const int8_t* curve_higher;
    const int8_t* curve_lower;
    const int8_t* share;
};

//===================================================================================
//===================================================================================
// Computes the frequencies and what speaks for and against 5 MHz more. "count" is a multiple of eight. The
// phases wrap round like the numbers of 16 bits do.
template <int PlaceShift>
void evidence(const Evidence& set, const int16_t* steps, const int16_t* a, const int16_t* b, int16_t* value, int16_t* turns, int16_t* evidence,
              int16_t* lower, int count)
{
    const int8x16x2_t curve = vld1q_s8_x2(set.curve);
    const int8x16x2_t curve_higher = vld1q_s8_x2(set.curve_higher);
    const int8x16x2_t curve_lower = vld1q_s8_x2(set.curve_lower);
    const int8x16x2_t share = vld1q_s8_x2(set.share);
    const int16x8_t higher = vdupq_n_s16(set.higher);
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t around = vsubq_s16(vld1q_s16(steps + n), vdupq_n_s16(set.middle));
        const int16x8_t now = vaddq_s16(vshrq_n_s16(around, 2), vdupq_n_s16(set.value_of_middle));
        vst1q_s16(value + n, now);
        const int16x8_t expected = vaddq_s16(vqdmulhq_n_s16(around, set.split), vdupq_n_s16(set.offset));
        const int16x8_t phases = vsubq_s16(vaddq_s16(vld1q_s16(a + n), vld1q_s16(a + n + 1)), vaddq_s16(vld1q_s16(b + n - 1), vld1q_s16(b + n)));
        const int16x8_t turn = vsubq_s16(phases, expected);
        vst1q_s16(turns + n, turn);
        // Always inside of the tables.
        const uint8x8_t place = vreinterpret_u8_s8(vmovn_s16(vshrq_n_s16(vsubq_s16(now, vdupq_n_s16(set.lowest)), PlaceShift)));
        const auto look_up = [place](const int8x16x2_t& table) { return vshll_n_s8(vqtbl2_s8(table, place), 7); };
        const auto off = [&](int16x8_t from, const int8x16x2_t& table)
        {
            const int16x8_t half = look_up(table);
            return vabsq_s16(vsubq_s16(vsubq_s16(from, half), half));
        };
        // The distance of half a turn has no positive number: as an unsigned one it is right.
        const int16x8_t as_it_is = off(turn, curve);
        const int16x8_t difference = vreinterpretq_s16_u16(vhsubq_u16(vreinterpretq_u16_s16(off(vsubq_s16(turn, higher), curve_higher)), vreinterpretq_u16_s16(as_it_is)));
        vst1q_s16(evidence + n, vqdmulhq_s16(difference, vshlq_n_s16(vshrq_n_s16(look_up(share), 7), 8)));
        vst1q_s16(lower + n, vreinterpretq_s16_u16(vhsubq_u16(vreinterpretq_u16_s16(as_it_is), vreinterpretq_u16_s16(off(vaddq_s16(turn, higher), curve_lower)))));
    }
}

//===================================================================================
//===================================================================================
// Computes the votes and the prices of a line, see AnalogDecoder::decideLine(). "count" is a multiple of eight; "value"
// is read from the sample before the first on. "Set" is AnalogDecoder::Votes, whose members are explained there.
template <typename Set>
void weigh(const Set& set, const int16_t* value, const int16_t* value_above, const int16_t* value_below, const int16_t* evidence,
           const int16_t* evidence_above, const int16_t* evidence_below, const int16_t* last_brightness, const uint8_t* last_pixels,
           int16_t* from_low, int16_t* from_high, int16_t* base, int count)
{
    const int16x8_t turn = vdupq_n_s16(Set::kTurn);
    const int16x8_t far = vdupq_n_s16(Set::kFar);
    const int16x8_t same = vdupq_n_s16(Set::kSame);
    const int16x8_t jump = vdupq_n_s16(Set::kLargestJump);
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t v = vld1q_s16(value + n);
        const int16x8_t higher = vaddq_s16(v, turn);
        const auto neighbour = [&](const int16_t* its_value, const int16_t* its_evidence)
        {
            const uint16x8_t mask = vcltq_s16(vabdq_s16(vld1q_s16(its_value + n), v), same);
            return vandq_s16(vld1q_s16(its_evidence + n), vreinterpretq_s16_u16(mask));
        };
        const auto hint = [&](int16x8_t known)
        {
            return vsubq_s16(vminq_s16(vabdq_s16(higher, known), far), vminq_s16(vabdq_s16(v, known), far));
        };
        const int16x8_t before = vqrdmulhq_n_s16(vreinterpretq_s16_u16(vshll_n_u8(vld1_u8(last_pixels + n), 7)), set.from_pixel);
        int16x8_t sum = vqrdmulhq_n_s16(vld1q_s16(evidence + n), set.weight);
        sum = vqaddq_s16(sum, vqrdmulhq_n_s16(neighbour(value_above, evidence_above), set.weight_above));
        sum = vqaddq_s16(sum, vqrdmulhq_n_s16(neighbour(value_below, evidence_below), set.weight_below));
        sum = vqaddq_s16(sum, vqrdmulhq_n_s16(hint(vld1q_s16(last_brightness + n)), set.hint_above));
        sum = vqshlq_n_s16(vqaddq_s16(sum, vqrdmulhq_n_s16(hint(before), Set::kHintBefore)), 3);
        const auto price = [](int16x8_t beyond)
        {
            const int16x8_t limited = vminq_s16(vmaxq_s16(beyond, vdupq_n_s16(0)), vdupq_n_s16(Set::kUnlikely));
            return vaddq_s16(limited, vshlq_n_s16(limited, 2));
        };
        sum = vqaddq_s16(sum, price(vsubq_s16(v, vdupq_n_s16(set.brightest))));
        sum = vqsubq_s16(sum, price(vsubq_s16(vdupq_n_s16(Set::kDarkest), v)));
        sum = vbslq_s16(vcgtq_s16(v, vdupq_n_s16(Set::kHighest)), vdupq_n_s16(INT16_MAX), sum);

        const int16x8_t last = vld1q_s16(value + n - 1);
        const int16x8_t stay = vminq_s16(vabdq_s16(v, last), jump);
        const int16x8_t up = vminq_s16(vabdq_s16(higher, last), jump);
        const int16x8_t down = vminq_s16(vabdq_s16(v, vaddq_s16(last, turn)), jump);
        const int16x8_t high = vhsubq_s16(stay, down);
        vst1q_s16(from_low + n, vhsubq_s16(up, stay));
        vst1q_s16(from_high + n, high);
        vst1q_s16(base + n, vqaddq_s16(sum, high));
    }
}

//===================================================================================
//===================================================================================
// What the even samples of a line teach the curve of the echoes, see AnalogDecoder::learnFromPicture(): for each its
// place in the tables, and how far it is off with a one 23 bits above, or 0 where there is an edge. "count" is the
// number of even samples, a multiple of eight; one sample more is read at both ends. Returns the sum of the squares.
inline int64_t offFromCurve(const int16_t* brightness, const int16_t* value, const int16_t* turns, const int8_t* curve, int16_t even, int16_t lowest,
                            int16_t higher, uint8_t* places, int32_t* packed, int count)
{
    const int8x16x2_t table = vld1q_s8_x2(curve);
    int64x2_t squares = vdupq_n_s64(0);
    for (int n = 0; n < count; n += 8)
    {
        const int16x8x2_t here = vld2q_s16(brightness + 2 * n);
        const int16x8_t now = here.val[0];
        const int16x8_t before = vld2q_s16(brightness + 2 * n - 2).val[1];
        const uint16x8_t calm = vandq_u16(vcleq_s16(vabdq_s16(here.val[1], now), vdupq_n_s16(even)), vcleq_s16(vabdq_s16(now, before), vdupq_n_s16(even)));
        const uint8x8_t place = vmovn_u16(vminq_u16(vshrq_n_u16(vreinterpretq_u16_s16(vsubq_s16(now, vdupq_n_s16(lowest))), 10), vdupq_n_u16(31)));
        vst1_u8(places + n, place);
        const uint16x8_t raised = vcgtq_s16(now, vld2q_s16(value + 2 * n).val[0]);
        const int16x8_t expected = vaddq_s16(vshlq_n_s16(vmovl_s8(vqtbl2_s8(table, place)), 8), vandq_s16(vreinterpretq_s16_u16(raised), vdupq_n_s16(higher)));
        const int16x8_t off = vandq_s16(vsubq_s16(vld2q_s16(turns + 2 * n).val[0], expected), vreinterpretq_s16_u16(calm));
        squares = vpadalq_s32(squares, vmull_s16(vget_low_s16(off), vget_low_s16(off)));
        squares = vpadalq_s32(squares, vmull_high_s16(off, off));
        const int16x8_t one = vreinterpretq_s16_u16(vandq_u16(calm, vdupq_n_u16(128)));
        const int16x8_t zero = vdupq_n_s16(0);
        vst1q_s32(packed + n, vaddw_s16(vreinterpretq_s32_s16(vzip1q_s16(zero, one)), vget_low_s16(off)));
        vst1q_s32(packed + n + 4, vaddw_high_s16(vreinterpretq_s32_s16(vzip2q_s16(zero, one)), off));
    }
    return vgetq_lane_s64(squares, 0) + vgetq_lane_s64(squares, 1);
}

//===================================================================================
//===================================================================================
// Places in a row at even distances, eight at a time: which of the eight values from the first one on, as numbers of
// bytes for vqtbl1q_u8(), and how far to the next one in 1/32768. The distance is less than one value.
struct Places
{
    uint8x16_t bytes;
    int16x8_t share;
};

//===================================================================================
//===================================================================================
// The next eight places, of which "place" are the numbers in 1/65536 of a value and "base" the first.
inline Places placesOf(uint32x4_t low, uint32x4_t high, uint32_t base)
{
    const uint16x8_t whole = vuzp2q_u16(vreinterpretq_u16_u32(low), vreinterpretq_u16_u32(high));
    const uint16x8_t part = vuzp1q_u16(vreinterpretq_u16_u32(low), vreinterpretq_u16_u32(high));
    const uint16x8_t twice = vshlq_n_u16(vsubq_u16(whole, vdupq_n_u16(static_cast<uint16_t>(base))), 1);
    return {vreinterpretq_u8_u16(vaddq_u16(vsliq_n_u16(twice, twice, 8), vdupq_n_u16(0x0100))), vreinterpretq_s16_u16(vshrq_n_u16(part, 1))};
}

//===================================================================================
//===================================================================================
// Picks values of 16 bits.
inline int16x8_t pickAt(const int16_t* from, uint8x16_t bytes)
{
    return vreinterpretq_s16_u8(vqtbl1q_u8(vreinterpretq_u8_s16(vld1q_s16(from)), bytes));
}

//===================================================================================
//===================================================================================
// Draws the pixels between the samples with a cubic curve, see AnalogDecoder::drawLine(). "count" is a multiple of eight.
// The place is in 1/65536 of a sample, "step" is less than one, a level is in 1/16 of a pixel value.
inline void pixels(const int16_t* levels, uint32_t place, uint32_t step, uint8_t* out, int count)
{
    const uint32x4_t four = vdupq_n_u32(4 * step);
    uint32x4_t low = vaddq_u32(vdupq_n_u32(place), vmulq_n_u32(uint32x4_t{0, 1, 2, 3}, step));
    for (int x = 0; x < count; x += 8)
    {
        const uint32x4_t high = vaddq_u32(low, four);
        const uint32_t base = place >> 16;
        const Places at = placesOf(low, high, base);
        const int16_t* from = levels + base;
        const int16x8_t here = pickAt(from, at.bytes);
        const int16x8_t t = at.share;
        const int16x8_t t2 = vqrdmulhq_s16(t, t);
        const int16x8_t t3 = vqrdmulhq_s16(t2, t);
        const int16x8_t d = vsubq_s16(t2, t3);
        const int16x8_t e = vsubq_s16(t, t2);
        // Weights of the sample before, the next one and the one after that. Of this one it is what they leave.
        const int16x8_t before = vhsubq_s16(d, e);
        // At the very end of the way that of the next one would round up to 1, for which there is no number.
        const int16x8_t next = vqaddq_s16(vaddq_s16(t2, d), vhaddq_s16(d, e));
        const int16x8_t after = vshrq_n_s16(d, 1);
        int16x8_t sum = vqrdmulhq_s16(vsubq_s16(pickAt(from + 1, at.bytes), here), next);
        sum = vaddq_s16(sum, vqrdmulhq_s16(vsubq_s16(pickAt(from - 1, at.bytes), here), before));
        sum = vsubq_s16(sum, vqrdmulhq_s16(vsubq_s16(pickAt(from + 2, at.bytes), here), after));
        vst1_u8(out + x, vqshrun_n_s16(vqaddq_s16(sum, here), 4));
        low = vaddq_u32(high, four);
        place += 8 * step;
    }
}

//===================================================================================
//===================================================================================
// Sum of the squares of numbers. "count" is a multiple of eight.
inline int64_t sumOfSquares(const int16_t* numbers, int count)
{
    int64x2_t sum = vdupq_n_s64(0);
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t x = vld1q_s16(numbers + n);
        sum = vpadalq_s32(sum, vmlal_high_s16(vmull_s16(vget_low_s16(x), vget_low_s16(x)), x, x));
    }
    return vgetq_lane_s64(sum, 0) + vgetq_lane_s64(sum, 1);
}

//===================================================================================
//===================================================================================
// The phase steps of both antennas mixed, and what antenna B added to them. "count" is a multiple of eight.
inline void mix(const int16_t* a, const int16_t* b, int16_t share, int16_t* steps, int16_t* added, int count)
{
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t step = vsubq_s16(vld1q_s16(a + n + 1), vld1q_s16(a + n));
        const int16x8_t beside = vsubq_s16(vsubq_s16(vld1q_s16(b + n), vld1q_s16(b + n - 1)), step);
        const int16x8_t more = vqdmulhq_n_s16(beside, share);
        vst1q_s16(steps + n, vaddq_s16(step, more));
        vst1q_s16(added + n, more);
    }
}

//===================================================================================
//===================================================================================
// The pixels of a row at places in steps, in 1/65536 of a pixel; beyond the ends that at the end. "count" is a
// multiple of eight, and eight steps are less than sixteen pixels.
inline void pick(const uint8_t* row, int width, int32_t place, int32_t step, uint8_t* out, int count)
{
    const int32x4_t from_first = vmulq_n_s32(int32x4_t{0, 1, 2, 3}, step);
    const int16x8_t last = vdupq_n_s16(static_cast<int16_t>(width - 1));
    for (int n = 0; n < count; n += 8)
    {
        const int32x4_t first = vaddq_s32(vdupq_n_s32(place + n * step), from_first);
        const int32x4_t second = vaddq_s32(first, vdupq_n_s32(4 * step));
        const int16x8_t places = vminq_s16(vmaxq_s16(vshrn_high_n_s32(vshrn_n_s32(first, 16), second, 16), vdupq_n_s16(0)), last);
        const int16_t lowest = vgetq_lane_s16(places, 0);
        const int16_t base = lowest < width - 16 ? lowest : static_cast<int16_t>(width - 16);
        const uint8x8_t index = vmovn_u16(vreinterpretq_u16_s16(vsubq_s16(places, vdupq_n_s16(base))));
        vst1_u8(out + n, vqtbl1_u8(vld1q_u8(row + base), index));
    }
}

//===================================================================================
//===================================================================================
// The inputs of the colour filter: the steps without what antenna B added, and the short steps, even and odd samples
// apart. "count" is the number of pairs, a multiple of eight.
inline void colourSteps(const int16_t* brightness, const int16_t* added, const int16_t* short_step, const std::array<int16_t*, 2>& steps,
                        const std::array<int16_t*, 2>& short_steps, size_t count)
{
    for (size_t n = 0; n < count; n += 8)
    {
        const int16x8x2_t level = vld2q_s16(brightness + 2 * n);
        const int16x8x2_t more = vld2q_s16(added + 2 * n);
        const int16x8x2_t part = vld2q_s16(short_step + 2 * n);
        for (size_t odd = 0; odd < 2; odd++)
        {
            vst1q_s16(steps[odd] + n, vqsubq_s16(level.val[odd], vshrq_n_s16(more.val[odd], 2)));
            vst1q_s16(short_steps[odd] + n, part.val[odd]);
        }
    }
}

//===================================================================================
//===================================================================================
// The colour filter for "Places" places, a multiple of eight. A weight is the one of the step and of the short step, each
// with its real and imaginary part, in 1/32768. Even and odd samples are apart. The sums may leave the range of 16 bits on
// their way, but they come back: see AnalogDecoder::drawColour() for what they can be.
template <size_t Places, size_t Taps>
void filter(const std::array<std::array<int16_t, 4>, Taps>& weights, const std::array<const int16_t*, 2>& steps, const std::array<const int16_t*, 2>& short_steps,
            int16_t* re, int16_t* im)
{
    static_assert(Places % 8 == 0);
    for (size_t n = 0; n < Places; n += 8)
    {
        int16x8_t sum_re = vdupq_n_s16(0);
        int16x8_t sum_im = sum_re;
        for (size_t k = 0; k < Taps; k++)
        {
            const int16x8_t step = vld1q_s16(steps[k & 1] + n + k / 2);
            const int16x8_t short_step = vld1q_s16(short_steps[k & 1] + n + k / 2);
            const int16x4_t w = vld1_s16(weights[k].data());
            sum_re = vaddq_s16(sum_re, vaddq_s16(vqrdmulhq_lane_s16(step, w, 0), vqrdmulhq_lane_s16(short_step, w, 2)));
            sum_im = vaddq_s16(sum_im, vaddq_s16(vqrdmulhq_lane_s16(step, w, 1), vqrdmulhq_lane_s16(short_step, w, 3)));
        }
        vst1q_s16(re + n, sum_re);
        vst1q_s16(im + n, sum_im);
    }
}

//===================================================================================
//===================================================================================
// Takes the colour carrier out of the brightness, see AnalogDecoder::drawColour(). The factors are complex numbers in
// 1/32768. "count" is the number of places, a multiple of eight; "re" and "im" have one more.
inline void takeCarrier(const int16_t* re, const int16_t* im, const std::array<int16_t, 2>& even, const std::array<int16_t, 2>& last,
                        const std::array<int16_t, 2>& next, int16_t* brightness, size_t count)
{
    for (size_t n = 0; n < count; n += 8)
    {
        const int16x8_t x = vld1q_s16(re + n);
        const int16x8_t y = vld1q_s16(im + n);
        int16x8x2_t level = vld2q_s16(brightness + 2 * n);
        level.val[0] = vqsubq_s16(level.val[0], vqsubq_s16(vqrdmulhq_n_s16(x, even[0]), vqrdmulhq_n_s16(y, even[1])));
        const int16x8_t of_last = vqsubq_s16(vqrdmulhq_n_s16(x, last[0]), vqrdmulhq_n_s16(y, last[1]));
        const int16x8_t of_next = vqsubq_s16(vqrdmulhq_n_s16(vld1q_s16(re + n + 1), next[0]), vqrdmulhq_n_s16(vld1q_s16(im + n + 1), next[1]));
        level.val[1] = vqsubq_s16(level.val[1], vqaddq_s16(of_last, of_next));
        vst2q_s16(brightness + 2 * n, level);
    }
}

//===================================================================================
//===================================================================================
// Turns the numbers by a unit that itself turns from place to place, and multiplies them by 2^shift. "units" are the first
// eight units and "step" is the turn over eight places, all in 1/32768; "sign" is that of the imaginary part of the results.
// They end at 16384. "count" is a multiple of eight.
inline void turn(const int16_t* re, const int16_t* im, size_t count, const std::array<std::array<int16_t, 8>, 2>& units, const std::array<int16_t, 2>& step,
                 int shift, int16_t sign, int16_t* out_u, int16_t* out_v)
{
    int16x8_t unit_re = vld1q_s16(units[0].data());
    int16x8_t unit_im = vld1q_s16(units[1].data());
    // Twice as much, and back, to make them end there.
    const int16x8_t twice = vdupq_n_s16(static_cast<int16_t>(shift + 1));
    for (size_t n = 0; n < count; n += 8)
    {
        const int16x8_t x = vld1q_s16(re + n);
        const int16x8_t y = vld1q_s16(im + n);
        const int16x8_t u = vqsubq_s16(vqrdmulhq_s16(x, unit_re), vqrdmulhq_s16(y, unit_im));
        const int16x8_t v = vqaddq_s16(vqrdmulhq_s16(x, unit_im), vqrdmulhq_s16(y, unit_re));
        vst1q_s16(out_u + n, vshrq_n_s16(vqshlq_s16(u, twice), 1));
        vst1q_s16(out_v + n, vmulq_n_s16(vshrq_n_s16(vqshlq_s16(v, twice), 1), sign));
        const int16x8_t next = vsubq_s16(vqrdmulhq_n_s16(unit_re, step[0]), vqrdmulhq_n_s16(unit_im, step[1]));
        unit_im = vaddq_s16(vqrdmulhq_n_s16(unit_im, step[0]), vqrdmulhq_n_s16(unit_re, step[1]));
        unit_re = next;
    }
}

//===================================================================================
//===================================================================================
// Draws both parts of the colour between the places with straight lines. "count" is a multiple of eight. The place is
// in 1/65536, and "step" is less than one.
inline void colours(const std::array<const int16_t*, 2>& parts, uint32_t place, uint32_t step, const std::array<int16_t*, 2>& out, int count)
{
    const uint32x4_t four = vdupq_n_u32(4 * step);
    uint32x4_t low = vaddq_u32(vdupq_n_u32(place), vmulq_n_u32(uint32x4_t{0, 1, 2, 3}, step));
    for (int x = 0; x < count; x += 8)
    {
        const uint32x4_t high = vaddq_u32(low, four);
        const uint32_t base = place >> 16;
        const Places at = placesOf(low, high, base);
        for (size_t part = 0; part < 2; part++)
        {
            const int16x8_t here = pickAt(parts[part] + base, at.bytes);
            const int16x8_t next = pickAt(parts[part] + base + 1, at.bytes);
            vst1q_s16(out[part] + x, vaddq_s16(here, vqrdmulhq_s16(vqsubq_s16(next, here), at.share)));
        }
        low = vaddq_u32(high, four);
        place += 8 * step;
    }
}

//===================================================================================
//===================================================================================
// Sorts samples that came at the fine rate: every second one to "first", those after them to "second". "count" is the number of
// pairs, a multiple of two.
inline void splitPairs(const uint64_t* samples, uint64_t* first, uint64_t* second, size_t count)
{
    for (size_t n = 0; n < count; n += 2)
    {
        const uint64x2_t one = vld1q_u64(samples + 2 * n);
        const uint64x2_t other = vld1q_u64(samples + 2 * n + 2);
        vst1q_u64(first + n, vcombine_u64(vget_low_u64(one), vget_low_u64(other)));
        vst1q_u64(second + n, vcombine_u64(vget_high_u64(one), vget_high_u64(other)));
    }
}

//===================================================================================
//===================================================================================
// The frequencies of phase steps around "middle", in a quarter of a step, see AnalogDecoder::processLine(). "count" is a
// multiple of eight.
inline void valuesOf(const int16_t* steps, int16_t middle, int16_t value_of_middle, int16_t* value, int count)
{
    for (int n = 0; n < count; n += 8)
    {
        vst1q_s16(value + n, vsraq_n_s16(vdupq_n_s16(value_of_middle), vsubq_s16(vld1q_s16(steps + n), vdupq_n_s16(middle)), 2));
    }
}

//===================================================================================
//===================================================================================
// The short steps from antenna B to antenna A, see AnalogDecoder::processLine(). "count" is a multiple of eight.
inline void shortSteps(const int16_t* a, const int16_t* b, int16_t black, int16_t* out, int count)
{
    for (int n = 0; n < count; n += 8)
    {
        vst1q_s16(out + n, vsubq_s16(vsubq_s16(vld1q_s16(a + n + 1), vld1q_s16(b + n)), vdupq_n_s16(black)));
    }
}

// The phases that AnalogDecoder::readFine() compares: of the samples of the normal rate and of those between them.
struct FinePhases
{
    const int16_t* a;
    const int16_t* between_a;
    const int16_t* b;
    const int16_t* between_b;
};

//===================================================================================
//===================================================================================
// The two fine steps of each sample as frequencies, and what they say about "value", see AnalogDecoder::readFine(). "sure" is
// four times the largest evidence, "most" the difference that gives it with the other sign. "count" is a multiple of eight.
inline void fineSteps(const FinePhases& phases, int16_t middle, int16_t share, int16_t half_middle, int16_t most, int16_t sure, const int16_t* value,
                      int16_t* fine, int16_t* evidence, int16_t* lower, int count)
{
    const int16x8_t zero = vdupq_n_s16(0);
    const int16x8_t largest = vdupq_n_s16(static_cast<int16_t>(sure / 4));
    const auto mean = [&](int16x8_t step_a, int16x8_t step_b)
    {
        const int16x8_t of_a = vshrq_n_s16(vsubq_s16(step_a, vdupq_n_s16(middle)), 1);
        const int16x8_t of_b = vshrq_n_s16(vsubq_s16(step_b, vdupq_n_s16(middle)), 1);
        return vaddq_s16(vaddq_s16(of_a, vqdmulhq_n_s16(vsubq_s16(of_b, of_a), share)), vdupq_n_s16(half_middle));
    };
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t between_a = vld1q_s16(phases.between_a + n);
        const int16x8_t between_b = vld1q_s16(phases.between_b + n);
        int16x8x2_t both;
        both.val[0] = mean(vsubq_s16(between_a, vld1q_s16(phases.a + n)), vsubq_s16(between_b, vld1q_s16(phases.b + n)));
        both.val[1] = mean(vsubq_s16(vld1q_s16(phases.a + n + 1), between_a), vsubq_s16(vld1q_s16(phases.b + n + 1), between_b));
        vst2q_s16(fine + 2 * n, both);
        const int16x8_t more = vsubq_s16(vhaddq_s16(both.val[0], both.val[1]), vld1q_s16(value + n));
        const auto weighed = [&](int16x8_t difference) { return vqdmulhq_n_s16(vminq_s16(vmaxq_s16(difference, zero), vdupq_n_s16(most)), sure); };
        vst1q_s16(evidence + n, vsubq_s16(largest, weighed(more)));
        vst1q_s16(lower + n, vsubq_s16(weighed(vqnegq_s16(more)), largest));
    }
}

//===================================================================================
//===================================================================================
// The evidence of the momentary frequencies at both ends of each step, see AnalogDecoder::readPairs(). "count" is a multiple of
// eight.
inline void pairEvidence(const int16_t* frequency, int16_t level, int16_t most, int16_t sure, const int16_t* value, int16_t* evidence, int16_t* lower, int count)
{
    const int16x8_t zero = vdupq_n_s16(0);
    const int16x8_t largest = vdupq_n_s16(static_cast<int16_t>(sure / 4));
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t about = vhaddq_s16(vld1q_s16(frequency + n), vld1q_s16(frequency + n + 1));
        const int16x8_t more = vqsubq_s16(vsubq_s16(about, vdupq_n_s16(level)), vld1q_s16(value + n));
        const auto weighed = [&](int16x8_t difference) { return vqdmulhq_n_s16(vminq_s16(vmaxq_s16(difference, zero), vdupq_n_s16(most)), sure); };
        vst1q_s16(evidence + n, vsubq_s16(largest, weighed(more)));
        vst1q_s16(lower + n, vsubq_s16(weighed(vqnegq_s16(more)), largest));
    }
}

//===================================================================================
//===================================================================================
// Parts steps into halves, see AnalogDecoder::finePairs(). "count" is a multiple of eight.
inline void halves(const int16_t* frequency, const int16_t* steps, const std::array<int16_t, 3>& of_frequencies, const std::array<int16_t, 2>& of_steps, int16_t* out,
                   int count)
{
    const auto across = [](const int16_t* after, const int16_t* before, int16_t weight)
    { return vqrdmulhq_n_s16(vqsubq_s16(vld1q_s16(after), vld1q_s16(before)), weight); };
    for (int n = 0; n < count; n += 8)
    {
        const int16_t* f = frequency + n;
        const int16_t* s = steps + n;
        int16x8_t detail = vqaddq_s16(across(f + 1, f, of_frequencies[0]), across(f + 2, f - 1, of_frequencies[1]));
        detail = vqaddq_s16(detail, across(f + 3, f - 2, of_frequencies[2]));
        detail = vqaddq_s16(detail, across(s + 1, s - 1, of_steps[0]));
        detail = vqaddq_s16(detail, across(s + 2, s - 2, of_steps[1]));
        const int16x8_t step = vld1q_s16(s);
        vst2q_s16(out + 2 * n, (int16x8x2_t{{vqsubq_s16(step, detail), vqaddq_s16(step, detail)}}));
    }
}

//===================================================================================
//===================================================================================
// Raises the values that are marked with the highest bit of a byte by 5 MHz. "count" is a multiple of eight.
inline void raise(const int16_t* value, const uint8_t* marks, int16_t* out, int count)
{
    for (int n = 0; n < count; n += 8)
    {
        const uint16x8_t more = vandq_u16(vshll_n_u8(vld1_u8(marks + n), 7), vdupq_n_u16(16384));
        vst1q_s16(out + n, vaddq_s16(vld1q_s16(value + n), vreinterpretq_s16_u16(more)));
    }
}

//===================================================================================
//===================================================================================
// Takes the fine steps where their mean is less than "off" away from the decided value, and that value elsewhere. "count" is
// the number of pairs, a multiple of eight.
inline void takeFitting(const int16_t* fine, const int16_t* decided, int16_t off, int16_t* out, int count)
{
    for (int n = 0; n < count; n += 8)
    {
        int16x8x2_t both = vld2q_s16(fine + 2 * n);
        const int16x8_t value = vld1q_s16(decided + n);
        const uint16x8_t fits = vcltq_s16(vqabsq_s16(vqsubq_s16(vhaddq_s16(both.val[0], both.val[1]), value)), vdupq_n_s16(off));
        both.val[0] = vbslq_s16(fits, both.val[0], value);
        both.val[1] = vbslq_s16(fits, both.val[1], value);
        vst2q_s16(out + 2 * n, both);
    }
}

//===================================================================================
//===================================================================================
// Numbers times a share in 1/32768. "count" is a multiple of eight.
inline void scaled(const int16_t* from, int16_t share, int16_t* out, int count)
{
    for (int n = 0; n < count; n += 8)
    {
        vst1q_s16(out + n, vqrdmulhq_n_s16(vld1q_s16(from + n), share));
    }
}

//===================================================================================
//===================================================================================
// Two filters, one that is the same to both sides and one that is opposite, see AnalogDecoder::keepFine(). The weights are in
// 1/32768, that of the middle first; the others are for the mean of the two samples so far away and for half of their difference.
// "count" is a multiple of eight.
template <size_t Weights>
void filterBoth(const int16_t* from, const std::array<int16_t, Weights>& even, const std::array<int16_t, Weights>& odd, int16_t* re, int16_t* im, size_t count)
{
    for (size_t n = 0; n < count; n += 8)
    {
        const int16_t* here = from + n;
        int16x8_t of_even = vqrdmulhq_n_s16(vld1q_s16(here), even[0]);
        int16x8_t of_odd = vdupq_n_s16(0);
        for (size_t k = 1; k < Weights; k++)
        {
            const int16x8_t before = vld1q_s16(here - k);
            const int16x8_t after = vld1q_s16(here + k);
            of_even = vqaddq_s16(of_even, vqrdmulhq_n_s16(vhaddq_s16(before, after), even[k]));
            of_odd = vqaddq_s16(of_odd, vqrdmulhq_n_s16(vhsubq_s16(before, after), odd[k]));
        }
        vst1q_s16(re + n, of_even);
        vst1q_s16(im + n, of_odd);
    }
}

//===================================================================================
//===================================================================================
// Takes a share in 1/32768 of some numbers from others, which end at the limits of 16 bits. "count" is a multiple of eight.
inline void takeShare(const int16_t* what, int16_t share, int16_t* from, size_t count)
{
    for (size_t n = 0; n < count; n += 8)
    {
        vst1q_s16(from + n, vqsubq_s16(vld1q_s16(from + n), vqrdmulhq_n_s16(vld1q_s16(what + n), share)));
    }
}

//===================================================================================
//===================================================================================
// Takes the colour out of the brightness by comparing a line with two others, see AnalogDecoder::separateFine(). "count" is a
// multiple of 16. The inverse is good for 16 bits, so a value can differ by one from the plain one.
template <typename Other>
void takeColour(const int16_t* re, const int16_t* im, const std::array<Other, 2>& others, float noise, int16_t share, int16_t* fine, size_t count)
{
    const auto real = [](int16x8_t x, int16x8_t y, const std::array<int16_t, 2>& by) { return vqsubq_s16(vqrdmulhq_n_s16(x, by[0]), vqrdmulhq_n_s16(y, by[1])); };
    const auto imaginary = [](int16x8_t x, int16x8_t y, const std::array<int16_t, 2>& by) { return vqaddq_s16(vqrdmulhq_n_s16(x, by[1]), vqrdmulhq_n_s16(y, by[0])); };
    const auto square = [](int16x4_t x, int16x4_t y)
    {
        return vcvtq_f32_u32(vaddq_u32(vreinterpretq_u32_s32(vmull_s16(x, x)), vreinterpretq_u32_s32(vmull_s16(y, y))));
    };
    // How much of the mean is brightness.
    const auto trusted = [noise](float32x4_t differ, float32x4_t mean)
    {
        const float32x4_t whole = vaddq_f32(mean, vdupq_n_f32(1.0f));
        float32x4_t inverse = vrecpeq_f32(whole);
        inverse = vmulq_f32(inverse, vrecpsq_f32(whole, inverse));
        const float32x4_t doubt = vminq_f32(vmulq_f32(vaddq_f32(differ, vdupq_n_f32(noise)), inverse), vdupq_n_f32(1.0f));
        return vqrshrn_n_s32(vcvtq_n_s32_f32(vsubq_f32(vdupq_n_f32(1.0f), doubt), 16), 1);
    };
    for (size_t n = 0; n < count; n += 16)
    {
        // The even samples and the odd ones.
        const int16x8x2_t x = vld2q_s16(re + n);
        const int16x8x2_t y = vld2q_s16(im + n);
        std::array<int16x8x2_t, 2> bright_x;
        std::array<int16x8_t, 2> bright_y;
        for (size_t k = 0; k < 2; k++)
        {
            const Other& other = others[k];
            const int16x8x2_t there_x = vld2q_s16(other.re + n);
            const int16x8x2_t there_y = vld2q_s16(other.im + n);
            bright_x[k].val[0] = vqaddq_s16(real(x.val[0], y.val[0], other.own), real(there_x.val[0], there_y.val[0], other.there));
            bright_x[k].val[1] = vqaddq_s16(real(x.val[1], y.val[1], other.own), real(there_x.val[1], there_y.val[1], other.there));
            bright_y[k] = vqaddq_s16(imaginary(x.val[0], y.val[0], other.own), imaginary(there_x.val[0], there_y.val[0], other.there));
        }
        const int16x8_t mean_x = vhaddq_s16(bright_x[0].val[0], bright_x[1].val[0]);
        const int16x8_t mean_odd = vhaddq_s16(bright_x[0].val[1], bright_x[1].val[1]);
        const int16x8_t mean_y = vhaddq_s16(bright_y[0], bright_y[1]);
        const int16x8_t differ_x = vhsubq_s16(bright_x[0].val[0], bright_x[1].val[0]);
        const int16x8_t differ_y = vhsubq_s16(bright_y[0], bright_y[1]);
        const int16x8_t sure = vcombine_s16(trusted(square(vget_low_s16(differ_x), vget_low_s16(differ_y)), square(vget_low_s16(mean_x), vget_low_s16(mean_y))),
                                            trusted(square(vget_high_s16(differ_x), vget_high_s16(differ_y)), square(vget_high_s16(mean_x), vget_high_s16(mean_y))));
        int16x8x2_t level = vld2q_s16(fine + n);
        level.val[0] = vqsubq_s16(level.val[0], vqrdmulhq_n_s16(vqsubq_s16(x.val[0], vqrdmulhq_s16(mean_x, sure)), share));
        level.val[1] = vqsubq_s16(level.val[1], vqrdmulhq_n_s16(vqsubq_s16(x.val[1], vqrdmulhq_s16(mean_odd, sure)), share));
        vst2q_s16(fine + n, level);
    }
}

//===================================================================================
//===================================================================================
// Twice the finest detail of a line, and the squares of the detail, see AnalogDecoder::drawFine(). One value more is read at
// both ends. "count" is a multiple of eight.
inline void detailOf(const int16_t* fine, int16_t* twice, int32_t* squares, size_t count)
{
    for (size_t n = 0; n < count; n += 8)
    {
        const int16x8_t detail = vqsubq_s16(vld1q_s16(fine + n), vhaddq_s16(vld1q_s16(fine + n - 1), vld1q_s16(fine + n + 1)));
        vst1q_s16(twice + n, detail);
        vst1q_s32(squares + n, vshrq_n_s32(vmull_s16(vget_low_s16(detail), vget_low_s16(detail)), 2));
        vst1q_s32(squares + n + 4, vshrq_n_s32(vmull_high_s16(detail, detail), 2));
    }
}

//===================================================================================
//===================================================================================
// The levels of a line with as much of the detail as "set" says, see AnalogDecoder::drawFine(). Two squares more are read at
// both ends. "count" is a multiple of eight. The inverse is good for 16 bits, so a level can differ by one from the plain one.
template <typename Set>
void levelsOf(const Set& set, const int16_t* fine, const int16_t* twice, const int32_t* squares, int16_t* levels, size_t count)
{
    const auto less = [&set](const int32_t* square)
    {
        const int32x4_t near = vaddq_s32(vaddq_s32(vld1q_s32(square - 1), vld1q_s32(square)), vld1q_s32(square + 1));
        const float32x4_t strength = vcvtq_f32_s32(vaddq_s32(near, vaddq_s32(vld1q_s32(square - 2), vld1q_s32(square + 2))));
        const float32x4_t whole = vaddq_f32(strength, vdupq_n_f32(5.0f));
        float32x4_t inverse = vrecpeq_f32(whole);
        inverse = vmulq_f32(inverse, vrecpsq_f32(whole, inverse));
        const float32x4_t share = vminq_f32(vaddq_f32(vdupq_n_f32(set.least), vmulq_n_f32(inverse, set.noise)), vdupq_n_f32(set.most));
        return vrshrn_n_s32(vcvtq_n_s32_f32(share, 16), 1);
    };
    for (size_t n = 0; n < count; n += 8)
    {
        const int16x8_t share = vcombine_s16(less(squares + n), less(squares + n + 4));
        const int16x8_t value = vqsubq_s16(vld1q_s16(fine + n), vqrdmulhq_s16(vld1q_s16(twice + n), share));
        const int16x8_t level = vqrdmulhq_n_s16(value, set.to_level);
        vst1q_s16(levels + n, vminq_s16(vmaxq_s16(level, vdupq_n_s16(static_cast<int16_t>(-set.largest))), vdupq_n_s16(set.largest)));
    }
}

//===================================================================================
//===================================================================================
// Mixes the pixels of four lines, the nearest one first, see drawField(). "count" is a multiple of eight.
inline void mixLines(const std::array<const uint8_t*, 4>& from, uint8_t* out, int count)
{
    for (int x = 0; x < count; x += 8)
    {
        uint16x8_t sum = vmlal_u8(vdupq_n_u16(64), vld1_u8(from[0] + x), vdup_n_u8(111));
        sum = vmlal_u8(sum, vld1_u8(from[1] + x), vdup_n_u8(29));
        const uint16x8_t less = vmlal_u8(vmull_u8(vld1_u8(from[2] + x), vdup_n_u8(9)), vld1_u8(from[3] + x), vdup_n_u8(3));
        vst1_u8(out + x, vqshrn_n_u16(vqsubq_u16(sum, less), 7));
    }
}

//===================================================================================
//===================================================================================
// The same for a colour difference. "count" is a multiple of eight.
inline void mixLines(const std::array<const int16_t*, 4>& from, int16_t* out, int count)
{
    for (int x = 0; x < count; x += 8)
    {
        const std::array<int16x8_t, 4> of = {vld1q_s16(from[0] + x), vld1q_s16(from[1] + x), vld1q_s16(from[2] + x), vld1q_s16(from[3] + x)};
        const auto mixed = [](int16x4_t near, int16x4_t beside, int16x4_t behind, int16x4_t beyond)
        {
            const int32x4_t sum = vmlal_n_s16(vmull_n_s16(near, 111), beside, 29);
            return vrshrn_n_s32(vmlsl_n_s16(vmlsl_n_s16(sum, behind, 9), beyond, 3), 7);
        };
        const int16x4_t low = mixed(vget_low_s16(of[0]), vget_low_s16(of[1]), vget_low_s16(of[2]), vget_low_s16(of[3]));
        const int16x4_t high = mixed(vget_high_s16(of[0]), vget_high_s16(of[1]), vget_high_s16(of[2]), vget_high_s16(of[3]));
        vst1q_s16(out + x, vcombine_s16(low, high));
    }
}

//===================================================================================
//===================================================================================
// Twice as many places of a colour difference, with one place more at both ends. The numbers are below 8192. "count" is that
// of the places before, a multiple of eight.
inline void twiceAsWide(const int16_t* place, int16_t* wide, int count)
{
    for (int x = 0; x < count; x += 8)
    {
        const int16x8_t here = vld1q_s16(place + x);
        const int16x8_t most = vaddq_s16(here, vshlq_n_s16(here, 1));
        const int16x8x2_t both = {{vrshrq_n_s16(vaddq_s16(most, vld1q_s16(place + x - 1)), 2), vrshrq_n_s16(vaddq_s16(most, vld1q_s16(place + x + 1)), 2)}};
        vst2q_s16(wide + 2 * x, both);
    }
}

//===================================================================================
//===================================================================================
// Makes bytes of the colours, see drawPlanes(). "count" is that of the pairs, a multiple of eight.
inline void colourPairs(const int16_t* u, const int16_t* v, int16_t share_u, int16_t share_v, uint8_t* pairs, int count)
{
    for (int x = 0; x < count; x += 8)
    {
        const auto value = [x](const int16_t* colour, int16_t share)
        {
            const int8x8_t signed_value = vqrshrn_n_s16(vqrdmulhq_n_s16(vqshlq_n_s16(vld1q_s16(colour + x), 3), share), 4);
            return veor_u8(vreinterpret_u8_s8(signed_value), vdup_n_u8(128));
        };
        vst2_u8(pairs + 2 * x, (uint8x8x2_t{{value(u, share_u), value(v, share_v)}}));
    }
}

//===================================================================================
//===================================================================================
// A row of AnalogDecoder::steadyPicture(). "change" has two places before the first and after the last pixel that
// stay 0. The width is a multiple of 16.
inline void steadyRow(const uint8_t* here, const uint8_t* beside, const uint8_t* before, uint8_t* old, uint8_t* change, uint8_t* out, int width)
{
    for (int x = 0; x < width; x += 16)
    {
        const uint8x16_t now = vld1q_u8(here + x);
        vst1q_u8(change + x, vabdq_u8(now, vld1q_u8(old + x)));
        vst1q_u8(old + x, now);
    }
    for (int x = 0; x < width; x += 8)
    {
        const uint8x8_t now = vld1_u8(here + x);
        const uint16x8_t sum = vaddw_u8(vaddq_u16(vaddl_u8(vld1_u8(change + x - 2), vld1_u8(change + x - 1)),
                                                  vaddl_u8(vld1_u8(change + x + 1), vld1_u8(change + x + 2))), vld1_u8(change + x));
        const uint16x8_t moving = vminq_u16(vmulq_n_u16(vminq_u16(vqsubq_u16(sum, vdupq_n_u16(50)), vdupq_n_u16(80)), 410), vdupq_n_u16(32767));
        // In 1/64 of a step.
        const int16x8_t steady = vreinterpretq_s16_u16(vshlq_n_u16(vaddl_u8(now, vld1_u8(before + x)), 5));
        const int16x8_t alone = vreinterpretq_s16_u16(vshlq_n_u16(vaddw_u8(vmull_u8(now, vdup_n_u8(3)), vld1_u8(beside + x)), 4));
        vst1_u8(out + x, vqrshrun_n_s16(vaddq_s16(steady, vqrdmulhq_s16(vsubq_s16(alone, steady), vreinterpretq_s16_u16(moving))), 6));
    }
}

//===================================================================================
//===================================================================================
// The first part of a row of AnalogDecoder::finishColour(): how much of the new field goes into the mean, and that
// times the share of the colour that is shown until there is a mean. "pixels" has twice the width, which is a multiple
// of 16; "change" has two places before the first and after the last that stay 0. "Set" is AnalogDecoder::RowMean.
template <typename Set>
void freshness(const uint8_t* pixels, uint8_t* old, int16_t* change, const Set& set, int16_t* fresh, int16_t* strength, int width)
{
    for (int x = 0; x < width; x += 16)
    {
        const uint8x16x2_t pair = vld2q_u8(pixels + 2 * x);
        const uint8x16_t now = vrhaddq_u8(pair.val[0], pair.val[1]);
        const uint8x16_t last = vld1q_u8(old + x);
        vst1q_s16(change + x, vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(now), vget_low_u8(last))));
        vst1q_s16(change + x + 8, vreinterpretq_s16_u16(vsubl_high_u8(now, last)));
        vst1q_u8(old + x, now);
    }
    const int16x8_t least = vdupq_n_s16(set.still);
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t beside = vaddq_s16(vaddq_s16(vld1q_s16(change + x - 2), vld1q_s16(change + x - 1)),
                                           vaddq_s16(vld1q_s16(change + x + 1), vld1q_s16(change + x + 2)));
        const uint16x8_t sum = vreinterpretq_u16_s16(vabsq_s16(vaddq_s16(beside, vld1q_s16(change + x))));
        const int16x8_t beyond = vreinterpretq_s16_u16(vminq_u16(vqsubq_u16(sum, vdupq_n_u16(Set::kNoise)), vdupq_n_u16(Set::kMoving)));
        const int16x8_t more = vmulq_n_s16(beyond, Set::kPerStep);
        const int16x8_t share = vqaddq_s16(more, least);
        const int16x8_t paler = vqshlq_s16(vqrdmulhq_n_s16(vsubq_s16(share, least), set.fading), vdupq_n_s16(set.fading_shift));
        vst1q_s16(fresh + x, share);
        vst1q_s16(strength + x, vsubq_s16(share, vqrdmulhq_s16(share, paler)));
    }
}

//===================================================================================
//===================================================================================
// The mean over the rows of a colour difference, NTSC 1 2 1, PAL 1 2 2 2 1, and how far every second of them is off it.
// The width is a multiple of eight.
inline void overRows(const std::array<const int16_t*, 5>& rows, bool pal, int16_t strength, int16_t* mean, int16_t* off, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t here = vld1q_s16(rows[2] + x);
        const int16x8_t beside = vhaddq_s16(vld1q_s16(rows[1] + x), vld1q_s16(rows[3] + x));
        const int16x8_t rest = pal ? vrhaddq_s16(vhaddq_s16(vld1q_s16(rows[0] + x), vld1q_s16(rows[4] + x)), here) : here;
        vst1q_s16(mean + x, vqrdmulhq_n_s16(vrhaddq_s16(beside, rest), strength));
        vst1q_s16(off + x, vqrdmulhq_n_s16(vhsubq_s16(beside, rest), strength));
    }
}

//===================================================================================
//===================================================================================
// Mixes a row with the next places and with those after them, which it has at both ends too. The width is a multiple of
// eight.
template <typename Set>
void coarser(const int16_t* from, const Set& set, int16_t* to, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t near = vhaddq_s16(vld1q_s16(from + x - 1), vld1q_s16(from + x + 1));
        const int16x8_t far = vrhaddq_s16(vld1q_s16(from + x - 2), vld1q_s16(from + x + 2));
        vst1q_s16(to + x, vaddq_s16(vqrdmulhq_n_s16(vld1q_s16(from + x), set.own), vaddq_s16(vqrdmulhq_n_s16(near, set.near), vqrdmulhq_n_s16(far, set.far))));
    }
}

//===================================================================================
//===================================================================================
// Puts a row of a colour difference into its mean over the fields. The width is a multiple of eight.
inline void intoMean(const int16_t* row, const int16_t* fresh, const int16_t* strength, int16_t* mean, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t last = vld1q_s16(mean + x);
        const int16x8_t more = vqrdmulhq_s16(vld1q_s16(row + x), vld1q_s16(strength + x));
        const int16x8_t less = vqrdmulhq_s16(last, vld1q_s16(fresh + x));
        const int16x8_t next = vaddq_s16(vsubq_s16(last, less), more);
        vst1q_s16(mean + x, vminq_s16(vmaxq_s16(next, vdupq_n_s16(-4096)), vdupq_n_s16(4096)));
    }
}

//===================================================================================
//===================================================================================
// Squares of the strength of the colour, the sum of five rows. The width is a multiple of eight.
inline void squares(const std::array<const int16_t*, 5>& u, const std::array<const int16_t*, 5>& v, int32_t* square, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        int32x4_t low = vdupq_n_s32(0);
        int32x4_t high = vdupq_n_s32(0);
        for (size_t n = 0; n < u.size(); n++)
        {
            const int16x8_t of_u = vld1q_s16(u[n] + x);
            const int16x8_t of_v = vld1q_s16(v[n] + x);
            low = vmlal_s16(vmlal_s16(low, vget_low_s16(of_u), vget_low_s16(of_u)), vget_low_s16(of_v), vget_low_s16(of_v));
            high = vmlal_high_s16(vmlal_high_s16(high, of_u, of_u), of_v, of_v);
        }
        vst1q_s32(square + x, low);
        vst1q_s32(square + x + 4, high);
    }
}

//===================================================================================
//===================================================================================
// The sum of a row of such squares. The width is a multiple of eight.
inline int64_t total(const int32_t* square, int width)
{
    int64x2_t sum = vdupq_n_s64(0);
    for (int x = 0; x < width; x += 4)
    {
        sum = vpadalq_s32(sum, vld1q_s32(square + x));
    }
    return vgetq_lane_s64(sum, 0) + vgetq_lane_s64(sum, 1);
}

//===================================================================================
//===================================================================================
// Holds the colour back where it is not stronger than "least" and than "times" what leaked into it. "square" and
// "leaked" have two places more at both ends. The width is a multiple of eight.
inline void holdBack(const int32_t* square, const int32_t* leaked, float times, float least, const int16_t* u, const int16_t* v, int16_t* shown_u, int16_t* shown_v, int width)
{
    // Four sums of five places, the first of which starts at "from".
    const auto five = [](const int32_t* from)
    {
        const int32x4_t a = vld1q_s32(from);
        const int32x4_t b = vld1q_s32(from + 4);
        const int32x4_t sum = vaddq_s32(vaddq_s32(vaddq_s32(a, vextq_s32(a, b, 1)), vaddq_s32(vextq_s32(a, b, 2), vextq_s32(a, b, 3))), b);
        return vcvtq_f32_s32(sum);
    };
    for (int x = 0; x < width; x += 8)
    {
        const auto less = [&](int from)
        {
            const float32x4_t doubtful = vmaxq_f32(vmulq_n_f32(five(leaked + from), times), vdupq_n_f32(least));
            // The 8 good bits of the estimate are enough: what they are off by is seen only where the colour is noise.
            const float32x4_t strength = vaddq_f32(five(square + from), vdupq_n_f32(1.0f));
            const float32x4_t noise = vmulq_f32(doubtful, doubtful);
            const float32x4_t whole = vaddq_f32(vmulq_f32(strength, strength), noise);
            return vcvtq_n_s32_f32(vmulq_f32(vrecpeq_f32(whole), noise), 15);
        };
        const int32x4_t low = less(x - 2);
        const int32x4_t high = less(x + 2);
        const int16x8_t taken = vcombine_s16(vqmovn_s32(low), vqmovn_s32(high));
        const int16x8_t mean_u = vld1q_s16(u + x);
        const int16x8_t mean_v = vld1q_s16(v + x);
        vst1q_s16(shown_u + x, vsubq_s16(mean_u, vqrdmulhq_s16(mean_u, taken)));
        vst1q_s16(shown_v + x, vsubq_s16(mean_v, vqrdmulhq_s16(mean_v, taken)));
    }
}

//===================================================================================
//===================================================================================
// Draws a row of an RGBA picture, sixteen pixels at a time, see drawField(). "u" and "v" have one more
// place before the first and after the last.
inline void colourRow(const uint8_t* pixels, const int16_t* u, const int16_t* v, uint8_t* rgba, int width)
{
    for (int x = 0; x < width; x += 16)
    {
        const uint8x16_t row = vld1q_u8(pixels + x);
        // In 1/32 of a step.
        const int16x8_t y_0 = vreinterpretq_s16_u16(vshll_n_u8(vget_low_u8(row), 5));
        const int16x8_t y_1 = vreinterpretq_s16_u16(vshll_n_u8(vget_high_u8(row), 5));
        const auto between = [x](const int16_t* colour)
        {
            const int16x8_t here = vmulq_n_s16(vld1q_s16(colour + x / 2), 3);
            const int16x8_t left = vshrq_n_s16(vaddq_s16(here, vld1q_s16(colour + x / 2 - 1)), 2);
            const int16x8_t right = vshrq_n_s16(vaddq_s16(here, vld1q_s16(colour + x / 2 + 1)), 2);
            return int16x8x2_t{{vqshlq_n_s16(vzip1q_s16(left, right), 3), vqshlq_n_s16(vzip2q_s16(left, right), 3)}};
        };
        const int16x8x2_t blue = between(u);
        const int16x8x2_t red = between(v);
        const auto channel = [&](int16_t of_blue, int16_t of_red)
        {
            const int16x8_t c_0 = vqaddq_s16(y_0, vaddq_s16(vqrdmulhq_n_s16(blue.val[0], of_blue), vqrdmulhq_n_s16(red.val[0], of_red)));
            const int16x8_t c_1 = vqaddq_s16(y_1, vaddq_s16(vqrdmulhq_n_s16(blue.val[1], of_blue), vqrdmulhq_n_s16(red.val[1], of_red)));
            return vcombine_u8(vqrshrun_n_s16(c_0, 5), vqrshrun_n_s16(c_1, 5));
        };
        vst4q_u8(rgba + 4 * x, (uint8x16x4_t{{channel(0, 73 * 128), channel(-25 * 128, -37 * 128), channel(130 * 128, 0), vdupq_n_u8(255)}}));
    }
}

//===================================================================================
//===================================================================================
// Draws a grey row of an RGBA picture. The width is a multiple of 16.
inline void greyRow(const uint8_t* pixels, uint8_t* rgba, int width)
{
    for (int x = 0; x < width; x += 16)
    {
        const uint8x16_t row = vld1q_u8(pixels + x);
        vst4q_u8(rgba + 4 * x, (uint8x16x4_t{{row, row, row, vdupq_n_u8(255)}}));
    }
}

//===================================================================================
//===================================================================================
// Mixes neighbouring RGBA pixels, see widenPicture(). For each four new pixels there is the first of the eight pixels
// that they are made of, the bytes to take from those for the left ones and for the right ones, and the shares of the
// right ones in 1/128. "Four" is such a set, "count" the number of them.
template <typename Four>
void widenRow(const uint8_t* rgba, const Four* fours, size_t count, uint8_t* wide)
{
    for (size_t n = 0; n < count; n++)
    {
        const Four& four = fours[n];
        const uint8x16x2_t from = {{vld1q_u8(rgba + 4 * four.first), vld1q_u8(rgba + 4 * four.first + 16)}};
        const uint8x16_t left = vqtbl2q_u8(from, vld1q_u8(four.left.data()));
        const uint8x16_t right = vqtbl2q_u8(from, vld1q_u8(four.right.data()));
        const uint8x16_t share = vld1q_u8(four.share.data());
        const uint8x16_t rest = vsubq_u8(vdupq_n_u8(128), share);
        const uint16x8_t low = vmlal_u8(vmull_u8(vget_low_u8(left), vget_low_u8(rest)), vget_low_u8(right), vget_low_u8(share));
        const uint16x8_t high = vmlal_high_u8(vmull_high_u8(left, rest), right, share);
        vst1q_u8(wide + 4 * four.to, vrshrn_high_n_u16(vrshrn_n_u16(low, 7), high, 7));
    }
}

//===================================================================================
//===================================================================================
// Compute rounded luma from the final clipped RGB values while they are still in SIMD registers.
inline uint8x16_t outputLuma(uint8x16_t r, uint8x16_t g, uint8x16_t b)
{
    const auto half = [](uint8x8_t r, uint8x8_t g, uint8x8_t b)
    {
        const uint16x8_t rg = vmlal_u8(vmull_u8(r, vdup_n_u8(77)), g, vdup_n_u8(150));
        return vrshrn_n_u16(vmlal_u8(rg, b, vdup_n_u8(29)), 8);
    };
    return vcombine_u8(half(vget_low_u8(r), vget_low_u8(g), vget_low_u8(b)),
                       half(vget_high_u8(r), vget_high_u8(g), vget_high_u8(b)));
}

#if defined(__aarch64__)
//===================================================================================
//===================================================================================
// Read a block of luma, RGB or RGBA. The alpha channel passes through unchanged.
template <int Channels>
inline uint8x16x4_t readBlock(const uint8_t* p)
{
    if constexpr (Channels == 1)
    {
        return {{vld1q_u8(p)}};
    }
    else if constexpr (Channels == 3)
    {
        const uint8x16x3_t rgb = vld3q_u8(p);
        return {{rgb.val[0], rgb.val[1], rgb.val[2]}};
    }
    else
    {
        return vld4q_u8(p);
    }
}

//===================================================================================
//===================================================================================
// Extract the brightness once for all four neighbours that use it.
template <int Channels>
int lumaRow(const uint8_t* row, uint8_t* out, int width)
{
    int x = 0;
    for (; x + 16 <= width; x += 16)
    {
        const auto pixels = readBlock<Channels>(row + Channels * x);
        vst1q_u8(out + x, outputLuma(pixels.val[0], pixels.val[1], pixels.val[2]));
    }
    return x;
}

//===================================================================================
//===================================================================================
// Scalar sharpness at PAL size costs nearly a frame per core on Cortex-A55. Look up 16 magnitudes
// at once in four NEON tables and apply the sign separately. Return the number of pixels processed.
template <int Channels>
int filterRow(const uint8_t* above, const uint8_t* middle, const uint8_t* below, const uint8_t* row, uint8_t* out,
              int width, const std::array<uint8_t, 256>& change, bool soften)
{
    const uint8x16_t flip = vdupq_n_u8(soften ? 255 : 0);
    int x = 0;
    for (; x + 16 <= width; x += 16)
    {
        const int offset = x * Channels;
        auto pixels = readBlock<Channels>(row + offset);
        const uint8x16_t centre = vld1q_u8(middle + x);
        const uint8x16_t left = vld1q_u8(middle + x - 1);
        const uint8x16_t right = vld1q_u8(middle + x + 1);
        const uint8x16_t up = vld1q_u8(above + x);
        const uint8x16_t down = vld1q_u8(below + x);
        const uint16x8_t lo = vaddq_u16(vaddl_u8(vget_low_u8(left), vget_low_u8(right)), vaddl_u8(vget_low_u8(up), vget_low_u8(down)));
        const uint16x8_t hi = vaddq_u16(vaddl_high_u8(left, right), vaddl_high_u8(up, down));
        const uint8x16_t mean = vrshrn_high_n_u16(vrshrn_n_u16(lo, 2), hi, 2);
        const uint8x16_t diff = vabdq_u8(centre, mean);
        uint8x16_t amount = vqtbl4q_u8(vld1q_u8_x4(change.data()), diff);
        // Most 2x blocks fit in the first table. Loading all four on every block spills registers on Cortex-A55.
        const int largest = vmaxvq_u8(diff);
        for (int i = 64; i <= largest; i += 64)
        {
            amount = vqtbx4q_u8(amount, vld1q_u8_x4(change.data() + i), vsubq_u8(diff, vdupq_n_u8(static_cast<uint8_t>(i))));
        }
        const uint8x16_t subtract = veorq_u8(vcltq_u8(centre, mean), flip);
        for (int c = 0; c < std::min(Channels, 3); c++)
        {
            pixels.val[c] = vbslq_u8(subtract, vqsubq_u8(pixels.val[c], amount), vqaddq_u8(pixels.val[c], amount));
        }
        if constexpr (Channels == 1)
        {
            vst1q_u8(out + offset, pixels.val[0]);
        }
        else if constexpr (Channels == 3)
        {
            // The brackets are for clang: vst3q_u8 is a macro there and takes the commas for its own.
            vst3q_u8(out + offset, (uint8x16x3_t{{pixels.val[0], pixels.val[1], pixels.val[2]}}));
        }
        else
        {
            vst4q_u8(out + offset, pixels);
        }
    }
    return x;
}
#endif

//===================================================================================
//===================================================================================
// Copies an RGBA picture to RGB and changes its colours, see copyPicture() in gs_analog_radio.cpp. Returns how many
// pixels are done; up to 15 remain. The shares have the members of PictureShares there.
template <typename Shares>
size_t copyPicture(const uint8_t* rgba, uint8_t* rgb, size_t pixels, const Shares& shares)
{
    const int16x8_t rest = vdupq_n_s16(shares.rest);
    size_t n = 0;
    for (; n + 16 <= pixels; n += 16)
    {
        const uint8x16x4_t in = vld4q_u8(rgba + 4 * n);
        std::array<int16x8_t, 3> low;
        std::array<int16x8_t, 3> high;
        int16x8_t same_low = rest;
        int16x8_t same_high = rest;
        for (size_t c = 0; c < 3; c++)
        {
            low[c] = vreinterpretq_s16_u16(vshll_n_u8(vget_low_u8(in.val[c]), 6));
            high[c] = vreinterpretq_s16_u16(vshll_high_n_u8(in.val[c], 6));
            same_low = vaddq_s16(same_low, vqrdmulhq_n_s16(low[c], shares.grey[c]));
            same_high = vaddq_s16(same_high, vqrdmulhq_n_s16(high[c], shares.grey[c]));
        }
        uint8x16x3_t out;
        for (size_t c = 0; c < 3; c++)
        {
            out.val[c] = vqrshrun_high_n_s16(vqrshrun_n_s16(vaddq_s16(vqrdmulhq_n_s16(low[c], shares.own), same_low), 4),
                                             vaddq_s16(vqrdmulhq_n_s16(high[c], shares.own), same_high), 4);
        }
        vst3q_u8(rgb + 3 * n, out);
    }
    return n;
}

//===================================================================================
//===================================================================================
// Splits a row of RGB pixels into colours, and brightness only for edge interpolation. Returns
// how many pixels are done; up to 15 remain.
inline size_t splitRow(const uint8_t* rgb, const std::array<uint8_t*, 3>& colours, int16_t* brightness, size_t count)
{
    size_t x = 0;
    for (; x + 16 <= count; x += 16)
    {
        const uint8x16x3_t in = vld3q_u8(rgb + 3 * x);
        for (size_t c = 0; c < 3; c++)
        {
            vst1q_u8(colours[c] + x, in.val[c]);
        }
        if (!brightness)
        {
            continue;
        }
        const auto grey = [](uint8x8_t r, uint8x8_t g, uint8x8_t b)
        {
            const uint16x8_t sum = vmlal_u8(vmlal_u8(vmull_u8(r, vdup_n_u8(77)), g, vdup_n_u8(150)), b, vdup_n_u8(29));
            return vreinterpretq_s16_u16(vshrq_n_u16(sum, 2));
        };
        vst1q_s16(brightness + x, grey(vget_low_u8(in.val[0]), vget_low_u8(in.val[1]), vget_low_u8(in.val[2])));
        vst1q_s16(brightness + x + 8, grey(vget_high_u8(in.val[0]), vget_high_u8(in.val[1]), vget_high_u8(in.val[2])));
    }
    return x;
}

//===================================================================================
//===================================================================================
// 2^29 / x for numbers of 2^15 and more, with 11 good bits. It is not above 2^14.
[[gnu::always_inline]] inline int16x8_t inverse(uint16x8_t x)
{
    const uint32x4_t low = vrecpeq_u32(vshll_n_u16(vget_low_u16(x), 16));
    const uint32x4_t high = vrecpeq_u32(vshll_high_n_u16(x, 16));
    const int16x8_t guess = vreinterpretq_s16_u16(vshrq_n_u16(vuzp2q_u16(vreinterpretq_u16_u32(low), vreinterpretq_u16_u32(high)), 2));
    // guess * (2 - x * guess): the product is near 2^13, and 2 is 2^14 then.
    const int16x8_t product = vqrdmulhq_s16(vreinterpretq_s16_u16(vshrq_n_u16(x, 1)), guess);
    return vshlq_n_s16(vqrdmulhq_s16(guess, vsubq_s16(vdupq_n_s16(16384), product)), 2);
}

//===================================================================================
//===================================================================================
// The weight of a source pixel for a new one, (x - 1) * (x - 4)^3, as a parabola over how much its value narrows the
// curve: x is a distance plus 0 to 1. It is off by up to 0.35, the largest weight is 56.
struct WeightCurve
{
    float constant = 0.0f;
    float linear = 0.0f;
    float square = 0.0f;

    static constexpr float exact(float x)
    {
        return (x - 1.0f) * (x - 4.0f) * (x - 4.0f) * (x - 4.0f);
    }

    // Through the three places that keep the largest error small.
    static constexpr WeightCurve at(float squared_distance)
    {
        constexpr float kSide = 0.4330127f;
        const float centre = 0.55f * squared_distance + 0.5f;
        const float middle = exact(centre);
        const float slope = (exact(centre + kSide) - exact(centre - kSide)) / (2.0f * kSide);
        const float bend = (exact(centre + kSide) + exact(centre - kSide) - 2.0f * middle) / (2.0f * kSide * kSide);
        return {middle - 0.5f * slope + 0.25f * bend, slope - bend, bend};
    }
};

//===================================================================================
//===================================================================================
// The factors for changePair(), one vector for each number that is summed up.
struct PairFactors
{
    alignas(16) std::array<int16_t, 8> constant = {};
    alignas(16) std::array<int16_t, 8> linear = {};
    alignas(16) std::array<int16_t, 8> square = {};
    // Sum of all weights where nothing narrows them, with 6 bits behind the point.
    int16_t all = 0;

    static constexpr PairFactors make()
    {
        // Distances from a new pixel and from the one across, and how many source pixels have them.
        constexpr std::array<std::array<float, 2>, 4> kDistances = {{{0.125f, 1.125f}, {1.625f, 3.625f}, {2.125f, 3.125f}, {0.625f, 0.625f}}};
        constexpr std::array<float, 4> kCount = {1.0f, 2.0f, 2.0f, 1.0f};
        PairFactors result;
        float all = 0.0f;
        for (size_t n = 0; n < kDistances.size(); n++)
        {
            const WeightCurve here = WeightCurve::at(kDistances[n][0]);
            const WeightCurve there = WeightCurve::at(kDistances[n][1]);
            result.constant[n] = round(128.0f * (here.constant + there.constant));
            result.linear[n] = round(128.0f * (here.linear + there.linear));
            result.square[n] = round(256.0f * (here.square + there.square));
            if (n < 3)
            {
                result.constant[n + 4] = round(128.0f * (here.constant - there.constant));
                result.linear[n + 4] = round(128.0f * (here.linear - there.linear));
                result.square[n + 4] = round(256.0f * (here.square - there.square));
            }
            all += 64.0f * kCount[n] * (here.constant + there.constant);
        }
        result.all = round(all);
        return result;
    }

    static constexpr int16_t round(float value)
    {
        return static_cast<int16_t>(value < 0.0f ? value - 0.5f : value + 0.5f);
    }
};

//===================================================================================
//===================================================================================
// Which of the twelve source pixels of PictureEnlarger::kPlaces are how far from a new pixel. "near" is the nearest one
// and the one opposite to it, "beside" the other two of the square. The pairs in "around" are at squared distances
// of 1.625, 2.125, 3.125 and 3.625. For the new pixel across the square it is the other way round.
struct Around
{
    std::array<uint8_t, 2> near;
    std::array<uint8_t, 2> beside;
    std::array<std::array<uint8_t, 2>, 4> around;
};
// For the new pixels 0 and 3, and for 1 and 2.
inline constexpr Around kFalling = {{0, 3}, {1, 2}, {{{4, 6}, {5, 7}, {8, 10}, {9, 11}}}};
inline constexpr Around kRising = {{1, 2}, {0, 3}, {{{5, 8}, {4, 9}, {6, 11}, {7, 10}}}};

//===================================================================================
//===================================================================================
// What eight squares of four source pixels have in common for enlargeRow(). Brightness is the difference to the mean
// of the square, with 6 bits behind the point.
struct Square
{
    using Values = std::array<int16x8_t, 12>;
    Values value;
    // How much each narrows the curve of the weights, 13 bits, and the square of it.
    Values narrow;
    Values narrow_square;
    // Products of these with the value: 5 bits and 4 bits.
    Values value_narrow;
    Values value_square;
    int16x8_t lowest;
    int16x8_t highest;
    // How much of the way along the edges is wanted, 14 bits.
    int16x8_t edge;
};

//===================================================================================
//===================================================================================
// Sums of the source pixels with the same factor: what two new pixels across from each other share, in the first four,
// and what differs. The first three belong to the distances of PairFactors, the fourth to those beside. With "half" the
// sums are half as large, as a whole one would not fit.
template <bool kHalf>
[[gnu::always_inline]] inline std::array<int16x8_t, 7> pairSums(const Square::Values& of, const Around& at)
{
    const auto add = [&of](const std::array<uint8_t, 2>& two)
    {
        return kHalf ? vhaddq_s16(of[two[0]], of[two[1]]) : vaddq_s16(of[two[0]], of[two[1]]);
    };
    const std::array<int16x8_t, 4> around = {add(at.around[0]), add(at.around[1]), add(at.around[2]), add(at.around[3])};
    const int16x8_t near = of[at.near[0]];
    const int16x8_t opposite = of[at.near[1]];
    return {add(at.near), vaddq_s16(around[0], around[3]), vaddq_s16(around[1], around[2]), add(at.beside),
            kHalf ? vhsubq_s16(near, opposite) : vsubq_s16(near, opposite), vsubq_s16(around[0], around[3]), vsubq_s16(around[1], around[2])};
}

//===================================================================================
//===================================================================================
// Multiplies the sums with their factors and adds them up: what both new pixels share, and what differs.
[[gnu::always_inline]] inline std::array<int16x8_t, 2> weighSums(const std::array<int16x8_t, 7>& sums, const std::array<int16_t, 8>& factors)
{
    const int16x8_t f = vld1q_s16(factors.data());
    const int16x8_t a = vqrdmulhq_laneq_s16(sums[0], f, 0);
    const int16x8_t b = vqrdmulhq_laneq_s16(sums[1], f, 1);
    const int16x8_t c = vqrdmulhq_laneq_s16(sums[2], f, 2);
    const int16x8_t d = vqrdmulhq_laneq_s16(sums[3], f, 3);
    const int16x8_t e = vqrdmulhq_laneq_s16(sums[4], f, 4);
    const int16x8_t g = vqrdmulhq_laneq_s16(sums[5], f, 5);
    const int16x8_t h = vqrdmulhq_laneq_s16(sums[6], f, 6);
    return {vaddq_s16(vaddq_s16(a, b), vaddq_s16(c, d)), vaddq_s16(vaddq_s16(e, g), h)};
}

//===================================================================================
//===================================================================================
// By how much two new pixels across from each other differ from the even mixture of the source pixels, "between".
//
// The pixels around are as far from one of the two as those on the other side are from the other. So their sums and
// differences serve both, with half the multiplications. Every step is done for several values before the next one:
// the Cortex-A55 can start an operation in each cycle, but its result comes four cycles later.
template <typename Enlarger>
[[gnu::always_inline]] inline std::array<int16x8_t, 2> changePair(const Square& square, const Around& at, const typename Enlarger::Numbers& numbers,
                                           const std::array<int16x8_t, 2>& between)
{
    static constexpr PairFactors kFactors = PairFactors::make();
    using Two = std::array<int16x8_t, 2>;
    // Of the weighted values, a quarter, and of the weights, with 6 bits.
    const Two constant = weighSums(pairSums<true>(square.value, at), kFactors.constant);
    const Two linear = weighSums(pairSums<false>(square.value_narrow, at), kFactors.linear);
    const Two bend = weighSums(pairSums<false>(square.value_square, at), kFactors.square);
    const Two weight_linear = weighSums(pairSums<false>(square.narrow, at), kFactors.linear);
    const Two weight_bend = weighSums(pairSums<false>(square.narrow_square, at), kFactors.square);
    const Two sum = {vaddq_s16(vaddq_s16(constant[0], linear[0]), bend[0]), vaddq_s16(vaddq_s16(constant[1], linear[1]), bend[1])};
    const Two all = {vaddq_s16(vrsraq_n_s16(weight_linear[0], weight_bend[0], 1), vdupq_n_s16(kFactors.all)), vrsraq_n_s16(weight_linear[1], weight_bend[1], 1)};

    const Two weighted = {vaddq_s16(sum[0], sum[1]), vsubq_s16(sum[0], sum[1])};
    const int16x8_t least_weight = vdupq_n_s16(static_cast<int16_t>(64.0f * Enlarger::kLeastWeight));
    const std::array<uint16x8_t, 2> weights = {vreinterpretq_u16_s16(vmaxq_s16(vaddq_s16(all[0], all[1]), least_weight)),
                                               vreinterpretq_u16_s16(vmaxq_s16(vsubq_s16(all[0], all[1]), least_weight))};
    // Half of the wanted brightness. Where the shifts saturate, the limits hold anyway.
    const Two room = {vreinterpretq_s16_u16(vclzq_u16(weights[0])), vreinterpretq_s16_u16(vclzq_u16(weights[1]))};
    const Two half = {vqrdmulhq_s16(vqshlq_s16(weighted[0], room[0]), inverse(vshlq_u16(weights[0], room[0]))),
                      vqrdmulhq_s16(vqshlq_s16(weighted[1], room[1]), inverse(vshlq_u16(weights[1], room[1])))};

    const int16x8_t most = vdupq_n_s16(static_cast<int16_t>(std::min(numbers.most, 16383.0f)));
    Two change;
    for (size_t n = 0; n < 2; n++)
    {
        const int16x8_t sharp = vminq_s16(vmaxq_s16(vqshlq_n_s16(half[n], 1), square.lowest), square.highest);
        const int16x8_t wanted = vminq_s16(vmaxq_s16(vqsubq_s16(sharp, between[n]), vnegq_s16(most)), most);
        change[n] = vqrdmulhq_s16(vshlq_n_s16(wanted, 1), square.edge);
    }
    return change;
}

//===================================================================================
//===================================================================================
// Computes the new pixels between the source pixels, see enlargeRow() in gs_analog_enlarger.cpp. "count" is rounded up
// to a multiple of eight, with room for that in the rows. All in 16 bit numbers, brightness with 6 bits behind the
// point: float would take twice as long.
template <typename Enlarger, bool Filter, bool Edges>
void enlargeRow(const typename Enlarger::Rows& rows, const typename Enlarger::Numbers& numbers, const std::array<uint8_t*, 2>& out, size_t count,
                const std::array<uint8_t*, 2>& luma)
{
    constexpr size_t kNear = Enlarger::kNear;
    // The edge fades in over a contrast of "limit": as a number of 14 bits, from a contrast shifted by as much as
    // it has room for.
    const int limit = std::clamp(static_cast<int>(numbers.limit + 0.5f), 1, 16383);
    const int room = __builtin_clz(static_cast<unsigned>(limit)) - 17;
    const int16x8_t edge_start = vdupq_n_s16(static_cast<int16_t>(limit / 2));
    const int16x8_t edge_end = vdupq_n_s16(static_cast<int16_t>(limit));
    const int16x8_t edge_room = vdupq_n_s16(static_cast<int16_t>(room));
    const int16_t edge_factor = static_cast<int16_t>(std::min((1 << 29) / (limit << room), 32767));
    const uint16x8_t least_spread = vdupq_n_u16(static_cast<uint16_t>(0.25f * numbers.least_spread + 0.5f));

    for (size_t x = 0; x < count; x += 8)
    {
        const int16x8_t p00 = vld1q_s16(rows.brightness[1] + x);
        const int16x8_t p10 = vld1q_s16(rows.brightness[1] + x + 1);
        const int16x8_t p01 = vld1q_s16(rows.brightness[2] + x);
        const int16x8_t p11 = vld1q_s16(rows.brightness[2] + x + 1);
        const int16x8_t lowest = vminq_s16(vminq_s16(p00, p10), vminq_s16(p01, p11));
        const int16x8_t highest = vmaxq_s16(vmaxq_s16(p00, p10), vmaxq_s16(p01, p11));
        int16x8_t edge = vdupq_n_s16(0);
        if constexpr (Edges)
        {
            const int16x8_t above = vminq_s16(vmaxq_s16(vsubq_s16(vsubq_s16(highest, lowest), edge_start), vdupq_n_s16(0)), edge_end);
            edge = vqrdmulhq_n_s16(vshlq_s16(above, edge_room), edge_factor);
        }

        // Changes of the brightness of the four new pixels, in 1/16 of a step of the picture like the colours below.
        std::array<int16x8_t, 4> change = {vdupq_n_s16(0), vdupq_n_s16(0), vdupq_n_s16(0), vdupq_n_s16(0)};
        if (Edges && vmaxvq_s16(edge) > 0)
        {
            const uint16x8_t sum = vaddq_u16(vaddq_u16(vreinterpretq_u16_s16(p00), vreinterpretq_u16_s16(p10)),
                                             vaddq_u16(vreinterpretq_u16_s16(p01), vreinterpretq_u16_s16(p11)));
            const int16x8_t mean = vreinterpretq_s16_u16(vrshrq_n_u16(sum, 2));
            Square square;
            square.lowest = vsubq_s16(lowest, mean);
            square.highest = vsubq_s16(highest, mean);
            square.edge = edge;
            Square::Values& value = square.value;
            for (size_t n = 0; n < kNear; n++)
            {
                const int16_t* place = rows.brightness[static_cast<size_t>(Enlarger::kPlaces[n][1] + 1)] + x + Enlarger::kPlaces[n][0];
                value[n] = vsubq_s16(vld1q_s16(place), mean);
            }
            // How the brightness changes to the right, down, and across, in an eighth and a sixteenth.
            const int16x8_t right = vrshrq_n_s16(vsubq_s16(vaddq_s16(value[1], value[3]), vaddq_s16(value[0], value[2])), 3);
            const int16x8_t down = vrshrq_n_s16(vsubq_s16(vaddq_s16(value[2], value[3]), vaddq_s16(value[0], value[1])), 3);
            const int16x8_t across = vrshrq_n_s16(vsubq_s16(vaddq_s16(value[0], value[3]), vaddq_s16(value[1], value[2])), 4);
            const int16x8_t falling = vaddq_s16(right, down);
            const int16x8_t rising = vsubq_s16(right, down);
            const std::array<int16x8_t, 2> outer_between = {vsubq_s16(across, falling), vaddq_s16(across, falling)};
            const std::array<int16x8_t, 2> inner_between = {vsubq_s16(rising, across), vnegq_s16(vaddq_s16(rising, across))};
            // 2.181818 times the difference of each to the mean, as a part of the spread, up to 1. The spread is a
            // quarter of the sum, and shifted up as far as it goes. Where a shift saturates, the part is above 1.
            Square::Values size;
            uint16x8_t spread = vdupq_n_u16(0);
            for (size_t n = 0; n < kNear; n++)
            {
                size[n] = vabsq_s16(value[n]);
                spread = vrsraq_n_u16(spread, vreinterpretq_u16_s16(size[n]), 2);
            }
            spread = vmaxq_u16(spread, least_spread);
            const int16x8_t spread_room = vreinterpretq_s16_u16(vclzq_u16(spread));
            const int16x8_t part_room = vsubq_s16(spread_room, vdupq_n_s16(2));
            const int16x8_t inv_spread = inverse(vshlq_u16(spread, spread_room));
            const int16x8_t factor = vaddq_s16(inv_spread, vqrdmulhq_n_s16(inv_spread, 2979));
            for (size_t n = 0; n < kNear; n += 4)
            {
                std::array<int16x8_t, 4> narrow;
                for (size_t k = 0; k < 4; k++)
                {
                    narrow[k] = vqrshlq_s16(size[n + k], part_room);
                }
                for (int16x8_t& one : narrow)
                {
                    one = vqrdmulhq_s16(one, factor);
                }
                for (size_t k = 0; k < 4; k++)
                {
                    narrow[k] = vminq_s16(narrow[k], vdupq_n_s16(8192));
                    square.narrow[n + k] = narrow[k];
                }
                for (int16x8_t& one : narrow)
                {
                    one = vshlq_n_s16(one, 1);
                }
                std::array<int16x8_t, 4> twice;
                for (size_t k = 0; k < 4; k++)
                {
                    twice[k] = vqrdmulhq_s16(narrow[k], narrow[k]);
                    square.narrow_square[n + k] = twice[k];
                    square.value_narrow[n + k] = vqrdmulhq_s16(value[n + k], narrow[k]);
                }
                for (size_t k = 0; k < 4; k++)
                {
                    square.value_square[n + k] = vqrdmulhq_s16(value[n + k], twice[k]);
                }
            }
            const auto outer = changePair<Enlarger>(square, kFalling, numbers, outer_between);
            const auto inner = changePair<Enlarger>(square, kRising, numbers, inner_between);
            change = {vrshrq_n_s16(outer[0], 2), vrshrq_n_s16(inner[0], 2), vrshrq_n_s16(inner[1], 2), vrshrq_n_s16(outer[1], 2)};
        }

        const std::array<int16x8x2_t, 2> changes = {vzipq_s16(change[0], change[1]), vzipq_s16(change[2], change[3])};
        std::array<uint8x16x3_t, 2> pixels;
        for (size_t c = 0; c < 3; c++)
        {
            // Of the row above and below: a quarter and three quarters of the way to the right, times four.
            std::array<int16x8x2_t, 2> mixed;
            for (size_t n = 0; n < 2; n++)
            {
                const uint8x8_t left_one = vld1_u8(rows.colours[n][c] + x);
                const uint8x8_t right_one = vld1_u8(rows.colours[n][c] + x + 1);
                const int16x8_t nearer_left = vreinterpretq_s16_u16(vaddw_u8(vmull_u8(left_one, vdup_n_u8(3)), right_one));
                const int16x8_t nearer_right = vreinterpretq_s16_u16(vaddw_u8(vmull_u8(right_one, vdup_n_u8(3)), left_one));
                mixed[n] = vzipq_s16(nearer_left, nearer_right);
            }
            for (size_t n = 0; n < 2; n++)
            {
                const int16x8_t low = vaddq_s16(vmlaq_n_s16(mixed[1 - n].val[0], mixed[n].val[0], 3), changes[n].val[0]);
                const int16x8_t high = vaddq_s16(vmlaq_n_s16(mixed[1 - n].val[1], mixed[n].val[1], 3), changes[n].val[1]);
                pixels[n].val[c] = vqrshrun_high_n_s16(vqrshrun_n_s16(low, 4), high, 4);
            }
        }
        if constexpr (Filter)
        {
            for (size_t n = 0; n < 2; n++)
            {
                vst1q_u8(luma[n] + 2 * x, outputLuma(pixels[n].val[0], pixels[n].val[1], pixels[n].val[2]));
            }
        }
        vst3q_u8(out[0] + 6 * x, pixels[0]);
        vst3q_u8(out[1] + 6 * x, pixels[1]);
    }
}

} // namespace gs::analog::neon

#endif
