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
// Directions of four vectors, 65536 for a full turn, like direction().
inline int16x4_t direction(float32x4_t x, float32x4_t y)
{
    const float32x4_t ax = vabsq_f32(x);
    const float32x4_t ay = vabsq_f32(y);
    const float32x4_t high = vaddq_f32(vmaxq_f32(ax, ay), vdupq_n_f32(1e-9f));
    // One step of refinement leaves 16 good bits, and is faster than a division.
    float32x4_t inverse = vrecpeq_f32(high);
    inverse = vmulq_f32(inverse, vrecpsq_f32(high, inverse));
    const float32x4_t t = vmulq_f32(vminq_f32(ax, ay), inverse);
    const float32x4_t s = vmulq_f32(t, t);
    float32x4_t r = vfmaq_f32(vdupq_n_f32(-895.0f), s, vdupq_n_f32(199.0f));
    r = vfmaq_f32(vdupq_n_f32(1919.0f), s, r);
    r = vfmaq_f32(vdupq_n_f32(-3459.0f), s, r);
    r = vfmaq_f32(vdupq_n_f32(10429.0f), s, r);
    r = vmulq_f32(t, r);
    r = vbslq_f32(vcgtq_f32(ay, ax), vsubq_f32(vdupq_n_f32(16384.0f), r), r);
    r = vbslq_f32(vcltzq_f32(x), vsubq_f32(vdupq_n_f32(32768.0f), r), r);
    r = vbslq_f32(vcltzq_f32(y), vnegq_f32(r), r);
    return vmovn_s32(vcvtq_s32_f32(r));
}

//===================================================================================
//===================================================================================
// Phases and powers of the samples of both antennas. "count" is a multiple of four. The balance has the
// members of AnalogDecoder::Balance.
template <typename Balance>
void phases(const uint64_t* samples, size_t count, const Balance& a, const Balance& b, int16_t* phase_a, int16_t* phase_b, float* power_a, float* power_b)
{
    const auto antenna = [](int32x4_t i_top, int32x4_t q_top, const Balance& balance, int16_t* phase, float* power)
    {
        const float32x4_t i = vsubq_f32(vcvtq_f32_s32(vshrq_n_s32(i_top, 20)), vdupq_n_f32(balance.offset_i));
        const float32x4_t q = vsubq_f32(vcvtq_f32_s32(vshrq_n_s32(q_top, 20)), vdupq_n_f32(balance.offset_q));
        const float32x4_t y = vfmaq_n_f32(vmulq_n_f32(q, balance.gain), i, balance.skew);
        vst1_s16(phase, direction(i, y));
        vst1q_f32(power, vfmaq_f32(vmulq_f32(i, i), y, y));
    };
    for (size_t n = 0; n < count; n += 4)
    {
        const uint32x4_t first = vreinterpretq_u32_u64(vld1q_u64(samples + n));
        const uint32x4_t second = vreinterpretq_u32_u64(vld1q_u64(samples + n + 2));
        const uint32x4_t low = vuzp1q_u32(first, second);
        const uint32x4_t high = vuzp2q_u32(first, second);
        antenna(vreinterpretq_s32_u32(vshlq_n_u32(low, 20)), vreinterpretq_s32_u32(vshlq_n_u32(low, 8)), a, phase_a + n, power_a + n);
        antenna(vreinterpretq_s32_u32(vsliq_n_u32(vshlq_n_u32(vshrq_n_u32(low, 24), 20), high, 28)), vreinterpretq_s32_u32(vshlq_n_u32(high, 16)), b,
                phase_b + n, power_b + n);
    }
}

// What the evidence of a line is made of, see AnalogDecoder::processLine(). The tables have 32 places.
struct Evidence
{
    int16_t middle;
    int32_t value_of_middle;
    int16_t split;
    int16_t offset;
    int16_t higher;
    int32_t lowest;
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
void evidence(const Evidence& set, const int16_t* steps, const int16_t* a, const int16_t* b, int32_t* value, int16_t* turns, int16_t* evidence,
              int16_t* lower, int count)
{
    const int8x16x2_t curve = vld1q_s8_x2(set.curve);
    const int8x16x2_t curve_higher = vld1q_s8_x2(set.curve_higher);
    const int8x16x2_t curve_lower = vld1q_s8_x2(set.curve_lower);
    const int8x16x2_t share = vld1q_s8_x2(set.share);
    const int32x4_t value_of_middle = vdupq_n_s32(set.value_of_middle);
    const int16x8_t higher = vdupq_n_s16(set.higher);
    // From the middle to the place in the tables, always inside of them.
    const int32x4_t to_place = vdupq_n_s32(set.value_of_middle - set.lowest);
    for (int n = 0; n < count; n += 8)
    {
        const int16x8_t around = vsubq_s16(vld1q_s16(steps + n), vdupq_n_s16(set.middle));
        vst1q_s32(value + n, vaddw_s16(value_of_middle, vget_low_s16(around)));
        vst1q_s32(value + n + 4, vaddw_high_s16(value_of_middle, around));
        const int16x8_t expected = vaddq_s16(vqdmulhq_n_s16(around, set.split), vdupq_n_s16(set.offset));
        const int16x8_t phases = vsubq_s16(vaddq_s16(vld1q_s16(a + n), vld1q_s16(a + n + 1)), vaddq_s16(vld1q_s16(b + n - 1), vld1q_s16(b + n)));
        const int16x8_t turn = vsubq_s16(phases, expected);
        vst1q_s16(turns + n, turn);
        const int16x8_t places = vcombine_s16(vshrn_n_s32(vaddw_s16(to_place, vget_low_s16(around)), PlaceShift),
                                              vshrn_n_s32(vaddw_high_s16(to_place, around), PlaceShift));
        const uint8x8_t place = vreinterpret_u8_s8(vmovn_s16(places));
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

// What the votes of a line are made of, see AnalogDecoder::drawLine().
struct Votes
{
    int32_t weight;
    int32_t weight_above;
    int32_t weight_below;
    int32_t hint_above;
    int32_t hint_before;
    // Frequencies closer than this are the same, and a difference larger than "far" tells no more.
    int32_t same;
    int32_t far;
    // Above this a frequency cannot be 5 MHz higher still, and the price if it is.
    int32_t highest;
    int32_t too_high;
    // Darker than the one as it is, or brighter than the other one 5 MHz higher, is unlikely, and the
    // largest price of it.
    int32_t darkest;
    int32_t brightest;
    int32_t unlikely;
    int32_t largest_jump;
    float from_pixel;
};

//===================================================================================
//===================================================================================
// Computes the votes and the prices of the changes for four samples. The pointers are those of the first
// of them; "value" is read from the sample before it on.
inline void weigh(const Votes& set, const int32_t* value, const int32_t* value_above, const int32_t* value_below, const int16_t* evidence,
                  const int16_t* evidence_above, const int16_t* evidence_below, const int32_t* last_brightness, const uint8_t* last_pixels,
                  int32_t* votes, int32_t* stay, int32_t* up, int32_t* down)
{
    const int32x4_t turn = vdupq_n_s32(65536);
    const int32x4_t far = vdupq_n_s32(set.far);
    const int32x4_t same = vdupq_n_s32(set.same);
    const int32x4_t jump = vdupq_n_s32(set.largest_jump);
    const int32x4_t v = vld1q_s32(value);
    const int32x4_t higher = vaddq_s32(v, turn);
    const auto neighbour = [&](const int32_t* its_value, const int16_t* its_evidence)
    {
        const uint32x4_t mask = vcltq_s32(vabdq_s32(vld1q_s32(its_value), v), same);
        return vandq_s32(vmovl_s16(vld1_s16(its_evidence)), vreinterpretq_s32_u32(mask));
    };
    const auto hint = [&](int32x4_t known)
    {
        return vsubq_s32(vminq_s32(vabdq_s32(higher, known), far), vminq_s32(vabdq_s32(v, known), far));
    };
    uint32_t four_pixels;
    std::memcpy(&four_pixels, last_pixels, sizeof(four_pixels));
    const uint8x8_t pixels = vreinterpret_u8_u32(vdup_n_u32(four_pixels));
    const float32x4_t before = vmulq_n_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(pixels)))), set.from_pixel);
    int32x4_t sum = vmulq_n_s32(vmovl_s16(vld1_s16(evidence)), set.weight);
    sum = vmlaq_n_s32(sum, neighbour(value_above, evidence_above), set.weight_above);
    sum = vmlaq_n_s32(sum, neighbour(value_below, evidence_below), set.weight_below);
    sum = vmlaq_n_s32(sum, hint(vld1q_s32(last_brightness)), set.hint_above);
    sum = vmlaq_n_s32(sum, hint(vcvtq_s32_f32(before)), set.hint_before);
    const uint32x4_t too_high = vcgtq_s32(v, vdupq_n_s32(set.highest));
    const auto price = [&](int32x4_t beyond)
    {
        return vminq_s32(vmaxq_s32(vsraq_n_s32(beyond, beyond, 2), vdupq_n_s32(0)), vdupq_n_s32(set.unlikely));
    };
    sum = vaddq_s32(vshrq_n_s32(sum, 8), vandq_s32(vreinterpretq_s32_u32(too_high), vdupq_n_s32(set.too_high)));
    sum = vaddq_s32(sum, price(vsubq_s32(v, vdupq_n_s32(set.brightest))));
    vst1q_s32(votes, vsubq_s32(sum, price(vsubq_s32(vdupq_n_s32(set.darkest), v))));

    const int32x4_t last = vld1q_s32(value - 1);
    vst1q_s32(stay, vshrq_n_s32(vminq_s32(vabdq_s32(v, last), jump), 3));
    vst1q_s32(up, vshrq_n_s32(vminq_s32(vabdq_s32(higher, last), jump), 3));
    vst1q_s32(down, vshrq_n_s32(vminq_s32(vabdq_s32(v, vaddq_s32(last, turn)), jump), 3));
}

//===================================================================================
//===================================================================================
// Draws the pixels between the samples. "count" is a multiple of eight. The place is in 1/65536 of a
// sample, a level in 1/32 of a pixel value and a weight in 1/16384.
inline void pixels(const int16_t* levels, const std::array<int16_t, 4>* weights, uint32_t place, uint32_t step, uint8_t* out, int count)
{
    for (int x = 0; x < count; x += 8)
    {
        const auto one = [&]
        {
            const int32x4_t products = vmull_s16(vld1_s16(levels + (place >> 16) - 1), vld1_s16(weights[(place >> 8) & 255].data()));
            place += step;
            return products;
        };
        const auto two = [&]
        {
            const int32x4_t first = one();
            return vpaddq_s32(first, one());
        };
        const auto four = [&]
        {
            const int32x4_t first = two();
            return vshrn_n_s32(vpaddq_s32(first, two()), 16);
        };
        const int16x4_t first = four();
        vst1_u8(out + x, vqshrun_n_s16(vcombine_s16(first, four()), 3));
    }
}

//===================================================================================
//===================================================================================
// The colour filter for "Places" places, a multiple of eight. A weight is the one of the step and of the
// short step, each with its real and imaginary part. Even and odd samples are apart.
template <size_t Places, size_t Taps>
void filter(const std::array<std::array<float, 4>, Taps>& weights, const std::array<const float*, 2>& steps, const std::array<const float*, 2>& short_steps,
            float* re, float* im)
{
    static_assert(Places % 8 == 0);
    std::array<float32x4_t, Taps> w;
    for (size_t k = 0; k < Taps; k++)
    {
        w[k] = vld1q_f32(weights[k].data());
    }
    for (size_t n = 0; n < Places; n += 8)
    {
        float32x4_t re_0 = vdupq_n_f32(0);
        float32x4_t re_1 = re_0;
        float32x4_t im_0 = re_0;
        float32x4_t im_1 = re_0;
        for (size_t k = 0; k < Taps; k++)
        {
            const float* step = steps[k & 1] + n + k / 2;
            const float* short_step = short_steps[k & 1] + n + k / 2;
            const float32x4_t step_0 = vld1q_f32(step);
            const float32x4_t step_1 = vld1q_f32(step + 4);
            const float32x4_t short_0 = vld1q_f32(short_step);
            const float32x4_t short_1 = vld1q_f32(short_step + 4);
            re_0 = vfmaq_laneq_f32(vfmaq_laneq_f32(re_0, step_0, w[k], 0), short_0, w[k], 2);
            re_1 = vfmaq_laneq_f32(vfmaq_laneq_f32(re_1, step_1, w[k], 0), short_1, w[k], 2);
            im_0 = vfmaq_laneq_f32(vfmaq_laneq_f32(im_0, step_0, w[k], 1), short_0, w[k], 3);
            im_1 = vfmaq_laneq_f32(vfmaq_laneq_f32(im_1, step_1, w[k], 1), short_1, w[k], 3);
        }
        vst1q_f32(re + n, re_0);
        vst1q_f32(re + n + 4, re_1);
        vst1q_f32(im + n, im_0);
        vst1q_f32(im + n + 4, im_1);
    }
}

//===================================================================================
//===================================================================================
// Turns the numbers by a unit that itself turns from place to place, and writes them with the real and
// the imaginary part side by side. "units" are the first four units, "step" is the turn over four places.
inline void turn(const float* re, const float* im, size_t count, const std::array<std::array<float, 4>, 2>& units, const std::array<float, 2>& step,
                 int16_t* out)
{
    float32x4_t unit_re = vld1q_f32(units[0].data());
    float32x4_t unit_im = vld1q_f32(units[1].data());
    const int16x4_t largest = vdup_n_s16(16384);
    for (size_t n = 0; n < count; n += 4)
    {
        const float32x4_t x = vld1q_f32(re + n);
        const float32x4_t y = vld1q_f32(im + n);
        const float32x4_t u = vfmsq_f32(vmulq_f32(x, unit_re), y, unit_im);
        const float32x4_t v = vfmaq_f32(vmulq_f32(x, unit_im), y, unit_re);
        const auto narrow = [largest](float32x4_t value)
        {
            return vmax_s16(vmin_s16(vqmovn_s32(vcvtq_s32_f32(value)), largest), vneg_s16(largest));
        };
        vst2_s16(out + 2 * n, (int16x4x2_t{{narrow(u), narrow(v)}}));
        const float32x4_t next = vfmsq_n_f32(vmulq_n_f32(unit_re, step[0]), unit_im, step[1]);
        unit_im = vfmaq_n_f32(vmulq_n_f32(unit_im, step[0]), unit_re, step[1]);
        unit_re = next;
    }
}

//===================================================================================
//===================================================================================
// Draws the colours between the places with straight lines. "count" is a multiple of eight. The place is
// in 1/65536, "places" has both parts side by side.
inline void colours(const int16_t* places, uint32_t place, uint32_t step, int16_t* out_u, int16_t* out_v, int count)
{
    for (int x = 0; x < count; x += 8)
    {
        const auto one = [&]
        {
            const int16x8_t both = vcombine_s16(vld1_s16(places + 2 * (place >> 16)), vdup_n_s16(0));
            const int16x4_t here = vget_low_s16(both);
            const int32_t t = static_cast<int32_t>((place >> 8) & 255);
            place += step;
            // The upper half of the products is that of the next place.
            const int32x4_t products = vmull_s16(here, vreinterpret_s16_s32(vset_lane_s32(t * 0x10001, vdup_n_s32((256 - t) * 0x10001), 1)));
            return vadd_s32(vget_low_s32(products), vget_high_s32(products));
        };
        const auto two = [&]
        {
            const int32x2_t first = one();
            return vshrn_n_s32(vcombine_s32(first, one()), 8);
        };
        const auto four = [&]
        {
            const int16x4_t first = two();
            return vcombine_s16(first, two());
        };
        const int16x8_t first = four();
        const int16x8_t second = four();
        vst1q_s16(out_u + x, vuzp1q_s16(first, second));
        vst1q_s16(out_v + x, vuzp2q_s16(first, second));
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
// Frequencies as pixel levels. "count" is a multiple of four.
inline void toLevels(const int32_t* brightness, float scale, int16_t* levels, size_t count)
{
    for (size_t n = 0; n < count; n += 4)
    {
        vst1_s16(levels + n, vqmovn_s32(vcvtq_s32_f32(vmulq_n_f32(vcvtq_f32_s32(vld1q_s32(brightness + n)), scale))));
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
        const uint16x8_t moving = vminq_u16(vqsubq_u16(sum, vdupq_n_u16(50)), vdupq_n_u16(80));
        const uint16x8_t resting = vsubq_u16(vdupq_n_u16(80), moving);
        const uint16x8_t steady = vshlq_n_u16(vaddl_u8(now, vld1_u8(before + x)), 1);
        const uint16x8_t alone = vaddw_u8(vmull_u8(now, vdup_n_u8(3)), vld1_u8(beside + x));
        const uint32x4_t low = vmlal_u16(vmull_u16(vget_low_u16(steady), vget_low_u16(resting)), vget_low_u16(alone), vget_low_u16(moving));
        const uint32x4_t high = vmlal_high_u16(vmull_high_u16(steady, resting), alone, moving);
        vst1_u8(out + x, vmovn_u16(vrshrn_high_n_u32(vrshrn_n_u32(vmulq_n_u32(low, 205), 16), vmulq_n_u32(high, 205), 16)));
    }
}

//===================================================================================
//===================================================================================
// The first part of a row of AnalogDecoder::finishColour(): how much of the new field goes into the mean, and that
// times the share of the colour that is shown until there is a mean. "pixels" has twice the width, which is a multiple
// of 16; "change" has two places before the first and after the last that stay 0.
inline void freshness(const uint8_t* pixels, uint8_t* old, int16_t* change, float still, float fading, float* fresh, float* strength, int width)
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
    const float32x4_t least = vdupq_n_f32(still);
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t beside = vaddq_s16(vaddq_s16(vld1q_s16(change + x - 2), vld1q_s16(change + x - 1)),
                                           vaddq_s16(vld1q_s16(change + x + 1), vld1q_s16(change + x + 2)));
        const uint16x8_t sum = vreinterpretq_u16_s16(vabsq_s16(vaddq_s16(beside, vld1q_s16(change + x))));
        const auto four = [&](uint32x4_t of, int place)
        {
            const float32x4_t wanted = vfmaq_n_f32(vdupq_n_f32(still - 4.0f * 0.0667f), vcvtq_f32_u32(of), 0.2f * 0.0667f);
            const float32x4_t share = vminq_f32(vmaxq_f32(wanted, least), vdupq_n_f32(1.0f));
            vst1q_f32(fresh + place, share);
            vst1q_f32(strength + place, vmulq_f32(share, vfmsq_n_f32(vdupq_n_f32(1.0f), vsubq_f32(share, least), fading)));
        };
        four(vmovl_u16(vget_low_u16(sum)), x);
        four(vmovl_high_u16(sum), x + 4);
    }
}

//===================================================================================
//===================================================================================
// The mean over the rows of a colour difference: NTSC 2 4 2, PAL 1 2 2 2 1. The width is a multiple of eight.
inline void overRows(const std::array<const int16_t*, 5>& rows, bool pal, float strength, float* sum, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t up = vld1q_s16(rows[1] + x);
        const int16x8_t here = vld1q_s16(rows[2] + x);
        const int16x8_t down = vld1q_s16(rows[3] + x);
        const int16x8_t higher = pal ? vld1q_s16(rows[0] + x) : here;
        const int16x8_t lower = pal ? vld1q_s16(rows[4] + x) : here;
        const int32x4_t low = vaddq_s32(vshlq_n_s32(vaddw_s16(vaddl_s16(vget_low_s16(up), vget_low_s16(down)), vget_low_s16(here)), 1),
                                        vaddl_s16(vget_low_s16(higher), vget_low_s16(lower)));
        const int32x4_t high = vaddq_s32(vshlq_n_s32(vaddw_high_s16(vaddl_high_s16(up, down), here), 1), vaddl_high_s16(higher, lower));
        vst1q_f32(sum + x, vmulq_n_f32(vcvtq_f32_s32(low), strength));
        vst1q_f32(sum + x + 4, vmulq_n_f32(vcvtq_f32_s32(high), strength));
    }
}

//===================================================================================
//===================================================================================
// Puts a row of a colour difference into its mean over the fields. "weights" are those of the place itself, of the next
// ones and of those after them; "sum" has two places more at both ends. The width is a multiple of eight.
inline void intoMean(const float* sum, const std::array<float, 3>& weights, const float* fresh, const float* strength, int16_t* mean, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t last = vld1q_s16(mean + x);
        const auto four = [&](int32x4_t of, int place)
        {
            const float32x4_t near = vaddq_f32(vld1q_f32(sum + place - 1), vld1q_f32(sum + place + 1));
            const float32x4_t far = vaddq_f32(vld1q_f32(sum + place - 2), vld1q_f32(sum + place + 2));
            const float32x4_t value = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(vld1q_f32(sum + place), weights[0]), near, weights[1]), far, weights[2]);
            const float32x4_t before = vcvtq_f32_s32(of);
            const float32x4_t next = vfmsq_f32(vfmaq_f32(before, value, vld1q_f32(strength + place)), before, vld1q_f32(fresh + place));
            return vcvtq_s32_f32(vminq_f32(vmaxq_f32(next, vdupq_n_f32(-4096.0f)), vdupq_n_f32(4096.0f)));
        };
        const int32x4_t low = four(vmovl_s16(vget_low_s16(last)), x);
        vst1q_s16(mean + x, vmovn_high_s32(vmovn_s32(low), four(vmovl_high_s16(last), x + 4)));
    }
}

//===================================================================================
//===================================================================================
// Squares of the strength of the colour. The width is a multiple of eight.
inline void squares(const int16_t* u, const int16_t* v, float* square, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const int16x8_t of_u = vld1q_s16(u + x);
        const int16x8_t of_v = vld1q_s16(v + x);
        vst1q_f32(square + x, vcvtq_f32_s32(vmlal_s16(vmull_s16(vget_low_s16(of_u), vget_low_s16(of_u)), vget_low_s16(of_v), vget_low_s16(of_v))));
        vst1q_f32(square + x + 4, vcvtq_f32_s32(vmlal_high_s16(vmull_high_s16(of_u, of_u), of_v, of_v)));
    }
}

//===================================================================================
//===================================================================================
// Holds the colour back where it is not stronger than its noise. "square" has two places more at both ends. The
// width is a multiple of eight.
inline void holdBack(const float* square, float doubtful, const int16_t* u, const int16_t* v, int16_t* shown_u, int16_t* shown_v, int width)
{
    for (int x = 0; x < width; x += 8)
    {
        const auto part = [&](int place)
        {
            const float32x4_t beside = vaddq_f32(vaddq_f32(vld1q_f32(square + place - 2), vld1q_f32(square + place - 1)),
                                                 vaddq_f32(vld1q_f32(square + place + 1), vld1q_f32(square + place + 2)));
            const float32x4_t all = vaddq_f32(vaddq_f32(beside, vld1q_f32(square + place)), vdupq_n_f32(1.0f + doubtful));
            // One step of refinement leaves 16 good bits, and is faster than a division.
            float32x4_t inverse = vrecpeq_f32(all);
            inverse = vmulq_f32(inverse, vrecpsq_f32(all, inverse));
            return vfmsq_n_f32(vdupq_n_f32(1.0f), inverse, doubtful);
        };
        const float32x4_t low = part(x);
        const float32x4_t high = part(x + 4);
        const auto weaker = [&](const int16_t* from, int16_t* to)
        {
            const int16x8_t mean = vld1q_s16(from + x);
            const int32x4_t first = vcvtq_s32_f32(vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(mean))), low));
            const int32x4_t second = vcvtq_s32_f32(vmulq_f32(vcvtq_f32_s32(vmovl_high_s16(mean)), high));
            vst1q_s16(to + x, vmovn_high_s32(vmovn_s32(first), second));
        };
        weaker(u, shown_u);
        weaker(v, shown_v);
    }
}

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
// Splits a row of RGB pixels into its colours and computes its brightness, see PictureEnlarger::keepRow(). Returns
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
// Leaves out what is not larger than the noise: detail^3 / (detail^2 + doubtful). The 8 good bits of the estimate are
// enough for this.
[[gnu::always_inline]] inline int32x4_t trusted(int32x4_t detail, float32x4_t doubtful)
{
    const float32x4_t value = vcvtq_f32_s32(detail);
    const float32x4_t square = vmulq_f32(value, value);
    const float32x4_t part = vrecpeq_f32(vaddq_f32(square, doubtful));
    return vcvtq_s32_f32(vmulq_f32(vmulq_f32(value, square), part));
}

//===================================================================================
//===================================================================================
// Adds the wanted share of the fine detail to the changes of two new pixels across from each other. The detail is what
// "between" and the change differ from the even mean around the pixel.
template <typename Enlarger>
[[gnu::always_inline]] inline std::array<int16x8_t, 2> sharpenPair(const Square::Values& value, const Around& at, const typename Enlarger::Numbers& numbers,
                                                                   const std::array<int16x8_t, 2>& between, const std::array<int16x8_t, 2>& change)
{
    constexpr auto kShare = [](float share) constexpr { return static_cast<int16_t>(32768.0f * share + 0.5f); };
    constexpr float kNear = Enlarger::evenShare(0.125f);
    constexpr float kOpposite = Enlarger::evenShare(1.125f);
    alignas(16) static constexpr std::array<int16_t, 8> kShares = {kShare(kNear + kOpposite), kShare(kNear - kOpposite),
                                                                   kShare(2.0f * Enlarger::evenShare(0.625f)), kShare(2.0f * Enlarger::evenShare(1.625f))};
    const int16x8_t shares = vld1q_s16(kShares.data());
    const auto mean = [&value](const std::array<uint8_t, 2>& two) { return vhaddq_s16(value[two[0]], value[two[1]]); };
    const int16x8_t both = vqrdmulhq_laneq_s16(mean(at.near), shares, 0);
    const int16x8_t apart = vqrdmulhq_laneq_s16(vhsubq_s16(value[at.near[0]], value[at.near[1]]), shares, 1);
    const int16x8_t beside = vqrdmulhq_laneq_s16(mean(at.beside), shares, 2);
    const int16x8_t first = vqrdmulhq_laneq_s16(mean(at.around[0]), shares, 3);
    const int16x8_t last = vqrdmulhq_laneq_s16(mean(at.around[3]), shares, 3);
    const int16x8_t shared = vaddq_s16(both, beside);
    const std::array<int16x8_t, 2> even = {vaddq_s16(vaddq_s16(shared, apart), first), vaddq_s16(vsubq_s16(shared, apart), last)};
    const int16x8_t sharpness = vdupq_n_s16(static_cast<int16_t>(numbers.sharpness * 16384.0f));
    const float32x4_t doubtful = vdupq_n_f32(numbers.doubtful);
    std::array<int16x8_t, 2> result;
    for (size_t n = 0; n < 2; n++)
    {
        int16x8_t detail = vsubq_s16(vaddq_s16(between[n], change[n]), even[n]);
        if (numbers.sharpness > 0.0f)
        {
            detail = vmovn_high_s32(vmovn_s32(trusted(vmovl_s16(vget_low_s16(detail)), doubtful)), trusted(vmovl_high_s16(detail), doubtful));
        }
        result[n] = vqaddq_s16(change[n], vqrdmulhq_s16(vqshlq_n_s16(detail, 1), sharpness));
    }
    return result;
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
template <typename Enlarger>
void enlargeRow(const typename Enlarger::Rows& rows, const typename Enlarger::Numbers& numbers, const std::array<uint8_t*, 2>& out, size_t count)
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
        if (numbers.follow_edges)
        {
            const int16x8_t above = vminq_s16(vmaxq_s16(vsubq_s16(vsubq_s16(highest, lowest), edge_start), vdupq_n_s16(0)), edge_end);
            edge = vqrdmulhq_n_s16(vshlq_s16(above, edge_room), edge_factor);
        }

        // Changes of the brightness of the four new pixels, in 1/16 of a step of the picture like the colours below.
        std::array<int16x8_t, 4> change = {vdupq_n_s16(0), vdupq_n_s16(0), vdupq_n_s16(0), vdupq_n_s16(0)};
        const bool has_edge = numbers.follow_edges && vmaxvq_s16(edge) > 0;
        if (numbers.sharpen || has_edge)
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
            std::array<int16x8_t, 2> outer = {vdupq_n_s16(0), vdupq_n_s16(0)};
            std::array<int16x8_t, 2> inner = outer;
            if (has_edge)
            {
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
                outer = changePair<Enlarger>(square, kFalling, numbers, outer_between);
                inner = changePair<Enlarger>(square, kRising, numbers, inner_between);
            }
            if (numbers.sharpen)
            {
                outer = sharpenPair<Enlarger>(value, kFalling, numbers, outer_between, outer);
                inner = sharpenPair<Enlarger>(value, kRising, numbers, inner_between, inner);
            }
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
        vst3q_u8(out[0] + 6 * x, pixels[0]);
        vst3q_u8(out[1] + 6 * x, pixels[1]);
    }
}

} // namespace gs::analog::neon

#endif
