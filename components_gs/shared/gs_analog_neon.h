#pragma once

// The loops of AnalogDecoder that take most of its processor time, for 64 bit ARM. Next to each call in
// gs_analog_decoder.cpp is the same loop in plain C++, which the other processors use and which says
// what is computed.

#if defined(__aarch64__)

#include <arm_neon.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gs::analog::neon
{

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

} // namespace gs::analog::neon

#endif
