#include "avatar_half.h"

#if defined(__aarch64__) && defined(__ARM_FEATURE_FP16_VECTOR_ARITHMETIC)

#include <arm_neon.h>
#include <math.h>
#ifdef __linux__
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

namespace gs::avatar
{

namespace
{

using Eight = float16x8_t;

constexpr double kPi = 3.14159265358979323846;
constexpr size_t kSize = kFftSize;
constexpr size_t kParts = 8;
constexpr size_t kPartSize = kSize / kParts;
constexpr int kMiddle = kFftSize / 2;
// Carriers from one pilot to the next.
constexpr int kPilotSpacing = 9;

#define GS_INLINE inline __attribute__((always_inline))

GS_INLINE Eight load(const uint16_t* from) { return vreinterpretq_f16_u16(vld1q_u16(from)); }
GS_INLINE void store(uint16_t* to, Eight values) { vst1q_u16(to, vreinterpretq_u16_f16(values)); }
GS_INLINE Eight all(float value) { return vdupq_n_f16(static_cast<float16_t>(value)); }
GS_INLINE Eight halvesOf(const float* from) { return vcombine_f16(vcvt_f16_f32(vld1q_f32(from)), vcvt_f16_f32(vld1q_f32(from + 4))); }
GS_INLINE float sumOf(Eight values) { return vaddvq_f32(vaddq_f32(vcvt_f32_f16(vget_low_f16(values)), vcvt_high_f32_f16(values))); }

// One divided by a positive number, right to 10 bits.
GS_INLINE Eight inverseOf(Eight a)
{
    const Eight inverse = vrecpeq_f16(a);
    return vmulq_f16(inverse, vrecpsq_f16(a, inverse));
}

//===================================================================================
//===================================================================================
// Real and imaginary parts of eight complex numbers.
struct Complexes
{
    Eight re;
    Eight im;
};

GS_INLINE Complexes turned(Complexes a, Eight re, Eight im)
{
    return {vfmsq_f16(vmulq_f16(a.re, re), a.im, im), vfmaq_f16(vmulq_f16(a.re, im), a.im, re)};
}

template <int kLane>
GS_INLINE Complexes turnedBy(Complexes a, Eight re, Eight im)
{
    return {vfmsq_laneq_f16(vmulq_laneq_f16(a.re, re, kLane), a.im, im, kLane), vfmaq_laneq_f16(vmulq_laneq_f16(a.re, im, kLane), a.im, re, kLane)};
}

GS_INLINE Complexes loadBoth(const uint16_t* from) { return {load(from), load(from + 8)}; }
GS_INLINE void storeBoth(uint16_t* to, Complexes a)
{
    store(to, a.re);
    store(to + 8, a.im);
}

//===================================================================================
//===================================================================================
// A transform of 4, in place.
GS_INLINE void transformFour(Complexes& a, Complexes& b, Complexes& c, Complexes& d)
{
    const Complexes s = {vaddq_f16(a.re, c.re), vaddq_f16(a.im, c.im)};
    const Complexes t = {vaddq_f16(b.re, d.re), vaddq_f16(b.im, d.im)};
    const Complexes u = {vsubq_f16(a.re, c.re), vsubq_f16(a.im, c.im)};
    const Complexes v = {vsubq_f16(b.re, d.re), vsubq_f16(b.im, d.im)};
    a = {vaddq_f16(s.re, t.re), vaddq_f16(s.im, t.im)};
    b = {vaddq_f16(u.re, v.im), vsubq_f16(u.im, v.re)};
    c = {vsubq_f16(s.re, t.re), vsubq_f16(s.im, t.im)};
    d = {vsubq_f16(u.re, v.im), vaddq_f16(u.im, v.re)};
}

//===================================================================================
//===================================================================================
// The two results that differ in the sign of the odd one.
GS_INLINE void addAndSubtract(Complexes& a, Complexes& b, Complexes even, Complexes odd)
{
    a = {vaddq_f16(even.re, odd.re), vaddq_f16(even.im, odd.im)};
    b = {vsubq_f16(even.re, odd.re), vsubq_f16(even.im, odd.im)};
}

//===================================================================================
//===================================================================================
// A transform of 8, in place, like the one of SymbolFft.
GS_INLINE void transformEight(Complexes* x)
{
    const Eight scale = all(0.70710678f);
    transformFour(x[0], x[2], x[4], x[6]);
    transformFour(x[1], x[3], x[5], x[7]);
    const Complexes one = x[1];
    const Complexes two = {vmulq_f16(vaddq_f16(x[3].re, x[3].im), scale), vmulq_f16(vsubq_f16(x[3].im, x[3].re), scale)};
    const Complexes three = {x[5].im, vnegq_f16(x[5].re)};
    const Complexes four = {vmulq_f16(vsubq_f16(x[7].im, x[7].re), scale), vnegq_f16(vmulq_f16(vaddq_f16(x[7].re, x[7].im), scale))};
    const Complexes even[4] = {x[0], x[2], x[4], x[6]};
    addAndSubtract(x[0], x[4], even[0], one);
    addAndSubtract(x[1], x[5], even[1], two);
    addAndSubtract(x[2], x[6], even[2], three);
    addAndSubtract(x[3], x[7], even[3], four);
}

GS_INLINE void turnSeven(Complexes* x, Eight re, Eight im)
{
    x[1] = turnedBy<1>(x[1], re, im);
    x[2] = turnedBy<2>(x[2], re, im);
    x[3] = turnedBy<3>(x[3], re, im);
    x[4] = turnedBy<4>(x[4], re, im);
    x[5] = turnedBy<5>(x[5], re, im);
    x[6] = turnedBy<6>(x[6], re, im);
    x[7] = turnedBy<7>(x[7], re, im);
}

//===================================================================================
//===================================================================================
// Rows become columns.
GS_INLINE void transpose(Eight& r0, Eight& r1, Eight& r2, Eight& r3, Eight& r4, Eight& r5, Eight& r6, Eight& r7)
{
    const auto twos = [](Eight a, Eight b) __attribute__((always_inline)) { return float32x4x2_t{{vreinterpretq_f32_f16(vtrn1q_f16(a, b)), vreinterpretq_f32_f16(vtrn2q_f16(a, b))}}; };
    const float32x4x2_t a = twos(r0, r1), b = twos(r2, r3), c = twos(r4, r5), d = twos(r6, r7);
    const auto fours = [](float32x4_t x, float32x4_t y) __attribute__((always_inline)) { return float64x2x2_t{{vreinterpretq_f64_f32(vtrn1q_f32(x, y)), vreinterpretq_f64_f32(vtrn2q_f32(x, y))}}; };
    const float64x2x2_t ab_even = fours(a.val[0], b.val[0]), ab_odd = fours(a.val[1], b.val[1]);
    const float64x2x2_t cd_even = fours(c.val[0], d.val[0]), cd_odd = fours(c.val[1], d.val[1]);
    r0 = vreinterpretq_f16_f64(vtrn1q_f64(ab_even.val[0], cd_even.val[0]));
    r4 = vreinterpretq_f16_f64(vtrn2q_f64(ab_even.val[0], cd_even.val[0]));
    r2 = vreinterpretq_f16_f64(vtrn1q_f64(ab_even.val[1], cd_even.val[1]));
    r6 = vreinterpretq_f16_f64(vtrn2q_f64(ab_even.val[1], cd_even.val[1]));
    r1 = vreinterpretq_f16_f64(vtrn1q_f64(ab_odd.val[0], cd_odd.val[0]));
    r5 = vreinterpretq_f16_f64(vtrn2q_f64(ab_odd.val[0], cd_odd.val[0]));
    r3 = vreinterpretq_f16_f64(vtrn1q_f64(ab_odd.val[1], cd_odd.val[1]));
    r7 = vreinterpretq_f16_f64(vtrn2q_f64(ab_odd.val[1], cd_odd.val[1]));
}

// Distance between two neighbouring levels is 2 divided by this, for a mean power of 1.
constexpr float unitsOf(int bits)
{
    return bits == 6 ? 6.4807407f : bits == 4 ? 3.1622777f : 1.4142136f;
}

//===================================================================================
//===================================================================================
// How far a value is off the nearest level: all levels are odd numbers.
template <int kBits>
GS_INLINE Eight distanceOf(Eight value)
{
    Eight size = vabsq_f16(value);
    if constexpr (kBits == 6)
    {
        size = vabdq_f16(size, all(4.0f));
    }
    if constexpr (kBits >= 4)
    {
        size = vabdq_f16(size, all(2.0f));
    }
    return vabdq_f16(size, all(1.0f));
}

//===================================================================================
//===================================================================================
// A straight line of the channel over the carriers behind a place.
struct Line
{
    float re;
    float im;
    float step_re;
    float step_im;
};

//===================================================================================
//===================================================================================
class Reader final : public HalfReader
{
public:
    Reader();
    void setOffset(double carriers) override;
    void transform(size_t antenna, const int16_t* re, const int16_t* im, float scale) override;
    void takePilots(size_t antenna, const uint16_t* places, int first, float* re, float* im) const override;
    Result equalize(const Task& task, Points& points) override;
    void addAxes(const Points& points, float* sums) const override;
    void takeBits(const Points& points, int bits_per_carrier, float scale, int8_t* to, size_t distance) const override;

private:
    // The lines from each pilot on, in the order of the antennas, with the turning taken into them.
    struct Lines
    {
        alignas(16) uint16_t re[kPilots];
        alignas(16) uint16_t im[kPilots];
        alignas(16) uint16_t step_re[kPilots];
        alignas(16) uint16_t step_im[kPilots];
    };
    template <size_t kAntennas>
    void combine(const Task& task, Points& points);
    template <int kBits>
    Result weigh(Points& points) const;
    template <int kBits>
    static void takeAll(const Points& points, float scale, int8_t* to, size_t distance);

    // The turns between the parts and the rest with the offset, for each eight samples of all parts: 8 real numbers, then 8
    // imaginary ones, part by part.
    alignas(64) uint16_t m_turns[kPartSize / 8 * kParts * 16];
    // The same without the offset.
    alignas(16) float m_plain_turns[kPartSize / 8 * kParts * 16];
    float m_part_re[kParts];
    float m_part_im[kParts];
    // Of the transform of a part: 8 groups for a step of 8, then 64 for one of 4.
    alignas(16) uint16_t m_eight_turns[8 * 16];
    alignas(16) uint16_t m_four_turns[64 * 8];
    // All parts side by side.
    alignas(64) uint16_t m_work[kPartSize * 16];
    alignas(64) uint16_t m_re[2][kSize + kSpare];
    alignas(64) uint16_t m_im[2][kSize + kSpare];
    // The sign bits of the data. Those of a symbol of the burst begin so many places later for each one before it.
    static constexpr int kSignSteps = 32;
    alignas(16) uint16_t m_signs[kCarriers + kSignSteps + kSpare];
    Lines m_lines[2][2];
    alignas(16) uint16_t m_inverse_power[kDataCarriers + kSpare];
    // One divided by the number of values around each four.
    alignas(16) uint16_t m_inverse_counts[kDataCarriers / 4];
};

constexpr int kReach = 3;

GS_INLINE void storeHalf(uint16_t* to, double value)
{
    const float16_t half = static_cast<float16_t>(value);
    __builtin_memcpy(to, &half, sizeof(half));
}

//===================================================================================
//===================================================================================
// Computes all tables.
Reader::Reader()
{
    const auto angleOf = [](size_t numerator, size_t size) { return -2.0 * kPi * static_cast<double>(numerator % size) / static_cast<double>(size); };
    for (size_t n = 0; n < kPartSize; n++)
    {
        for (size_t part = 0; part < kParts; part++)
        {
            float* const to = &m_plain_turns[(n / 8 * kParts + part) * 16 + n % 8];
            to[0] = static_cast<float>(cos(angleOf(n * part, kSize)));
            to[8] = static_cast<float>(sin(angleOf(n * part, kSize)));
        }
    }
    for (size_t group = 0; group < 8; group++)
    {
        for (size_t k = 0; k < 8; k++)
        {
            storeHalf(&m_eight_turns[16 * group + k], cos(angleOf(group * k, 64)));
            storeHalf(&m_eight_turns[16 * group + 8 + k], sin(angleOf(group * k, 64)));
        }
    }
    for (size_t group = 0; group < 64; group++)
    {
        for (size_t k = 0; k < 4; k++)
        {
            storeHalf(&m_four_turns[8 * group + k], cos(angleOf(group * k, 256)));
            storeHalf(&m_four_turns[8 * group + 4 + k], sin(angleOf(group * k, 256)));
        }
    }
    for (int n = 0; n < static_cast<int>(sizeof(m_signs) / sizeof(m_signs[0])); n++)
    {
        m_signs[n] = isDataInverted(n - kCarriers / 2 - (kSignSteps - 1)) ? 0x8000 : 0;
    }
    constexpr int kFours = kDataCarriers / 4;
    for (int f = 0; f < kFours; f++)
    {
        const int from = f > kReach ? f - kReach : 0;
        const int until = f + kReach < kFours ? f + kReach : kFours - 1;
        storeHalf(&m_inverse_counts[f], 1.0 / (4 * (until - from + 1)));
    }
    setOffset(0.0);
}

//===================================================================================
//===================================================================================
// A sample n of the part p is turned by p / 8 and n / 2048 of the offset.
void Reader::setOffset(double carriers)
{
    const double angle = -2.0 * kPi * carriers / static_cast<double>(kSize);
    for (size_t part = 0; part < kParts; part++)
    {
        m_part_re[part] = static_cast<float>(cos(angle * static_cast<double>(part * kPartSize)));
        m_part_im[part] = static_cast<float>(sin(angle * static_cast<double>(part * kPartSize)));
    }
    float first_re[8];
    float first_im[8];
    for (int lane = 0; lane < 8; lane++)
    {
        first_re[lane] = static_cast<float>(cos(angle * lane));
        first_im[lane] = static_cast<float>(sin(angle * lane));
    }
    float32x4_t re[2] = {vld1q_f32(first_re), vld1q_f32(first_re + 4)};
    float32x4_t im[2] = {vld1q_f32(first_im), vld1q_f32(first_im + 4)};
    const float step_re = static_cast<float>(cos(angle * 8.0));
    const float step_im = static_cast<float>(sin(angle * 8.0));
    const float* plain = m_plain_turns;
    uint16_t* to = m_turns;
    for (size_t n = 0; n < kPartSize; n += 8)
    {
        for (size_t part = 0; part < kParts; part++, plain += 16, to += 16)
        {
            float16x4_t turn_re[2];
            float16x4_t turn_im[2];
            for (size_t half = 0; half < 2; half++)
            {
                const float32x4_t p_re = vld1q_f32(plain + 4 * half);
                const float32x4_t p_im = vld1q_f32(plain + 8 + 4 * half);
                turn_re[half] = vcvt_f16_f32(vfmsq_f32(vmulq_f32(p_re, re[half]), p_im, im[half]));
                turn_im[half] = vcvt_f16_f32(vfmaq_f32(vmulq_f32(p_re, im[half]), p_im, re[half]));
            }
            store(to, vcombine_f16(turn_re[0], turn_re[1]));
            store(to + 8, vcombine_f16(turn_im[0], turn_im[1]));
        }
        for (size_t half = 0; half < 2; half++)
        {
            const float32x4_t next_re = vfmsq_n_f32(vmulq_n_f32(re[half], step_re), im[half], step_im);
            im[half] = vfmaq_n_f32(vmulq_n_f32(im[half], step_re), re[half], step_im);
            re[half] = next_re;
        }
    }
}

//===================================================================================
//===================================================================================
// The steps of SymbolFft, but with all eight parts side by side.
void Reader::transform(size_t antenna, const int16_t* in_re, const int16_t* in_im, float scale)
{
    // The samples come as parts of 32768. The carriers get about the size of the samples with this, far away from the
    // smallest and the largest numbers.
    constexpr int kFraction = 15;
    constexpr float kDown = 32768.0f / 32.0f;
    constexpr size_t kSamplesAhead = 64;
    float part_re[kParts];
    float part_im[kParts];
    for (size_t part = 0; part < kParts; part++)
    {
        part_re[part] = m_part_re[part] * scale * kDown;
        part_im[part] = m_part_im[part] * scale * kDown;
    }
    const Eight parts_re = halvesOf(part_re);
    const Eight parts_im = halvesOf(part_im);
    for (size_t part = 0; part < kParts; part++)
    {
        for (size_t n = 0; n < kSamplesAhead; n += 32)
        {
            __builtin_prefetch(in_re + n + part * kPartSize);
            __builtin_prefetch(in_im + n + part * kPartSize);
        }
    }
    const uint16_t* turns = m_turns;
    for (size_t n = 0; n < kPartSize; n += 8, turns += kParts * 16)
    {
        Complexes x[kParts];
        for (size_t part = 0; part < kParts; part++)
        {
            x[part].re = vcvtq_n_f16_s16(vld1q_s16(in_re + n + part * kPartSize), kFraction);
            x[part].im = vcvtq_n_f16_s16(vld1q_s16(in_im + n + part * kPartSize), kFraction);
        }
        // So many places at once are too much for the processor to fetch by itself what comes next.
        const size_t next = n / 8 % 4 * 2;
        for (size_t part = next; part < next + 2; part++)
        {
            __builtin_prefetch(in_re + n + kSamplesAhead + part * kPartSize);
            __builtin_prefetch(in_im + n + kSamplesAhead + part * kPartSize);
        }
        x[0] = turnedBy<0>(x[0], parts_re, parts_im);
        turnSeven(x, parts_re, parts_im);
        transformEight(x);
        for (size_t part = 0; part < kParts; part++)
        {
            x[part] = turned(x[part], load(turns + 16 * part), load(turns + 16 * part + 8));
        }
        transpose(x[0].re, x[1].re, x[2].re, x[3].re, x[4].re, x[5].re, x[6].re, x[7].re);
        transpose(x[0].im, x[1].im, x[2].im, x[3].im, x[4].im, x[5].im, x[6].im, x[7].im);
        for (size_t k = 0; k < 8; k++)
        {
            storeBoth(m_work + 16 * (n + k), x[k]);
        }
    }
    for (size_t n = 0; n < 32; n++)
    {
        Complexes x[8];
        for (size_t k = 0; k < 8; k++)
        {
            x[k] = loadBoth(m_work + 16 * (n + 32 * k));
        }
        transformEight(x);
        for (size_t k = 0; k < 8; k++)
        {
            storeBoth(m_work + 16 * (n + 32 * k), x[k]);
        }
    }
    for (size_t group = 0; group < 8; group++)
    {
        const Complexes turn = loadBoth(m_eight_turns + 16 * group);
        for (size_t n = 0; n < 4; n++)
        {
            Complexes x[8];
            for (size_t k = 0; k < 8; k++)
            {
                x[k] = loadBoth(m_work + 16 * (32 * group + 4 * k + n));
            }
            turnSeven(x, turn.re, turn.im);
            transformEight(x);
            for (size_t k = 0; k < 8; k++)
            {
                storeBoth(m_work + 16 * (32 * group + 4 * k + n), x[k]);
            }
        }
    }
    uint16_t* const to_re = m_re[antenna];
    uint16_t* const to_im = m_im[antenna];
    for (size_t group = 0; group < 64; group++)
    {
        const uint16_t* const from = m_work + 64 * (group / 8 + group % 8 * 8);
        Complexes a = loadBoth(from);
        Complexes b = loadBoth(from + 16);
        Complexes c = loadBoth(from + 32);
        Complexes d = loadBoth(from + 48);
        const Eight turn = load(m_four_turns + 8 * group);
        b = {vfmsq_laneq_f16(vmulq_laneq_f16(b.re, turn, 1), b.im, turn, 5), vfmaq_laneq_f16(vmulq_laneq_f16(b.re, turn, 5), b.im, turn, 1)};
        c = {vfmsq_laneq_f16(vmulq_laneq_f16(c.re, turn, 2), c.im, turn, 6), vfmaq_laneq_f16(vmulq_laneq_f16(c.re, turn, 6), c.im, turn, 2)};
        d = {vfmsq_laneq_f16(vmulq_laneq_f16(d.re, turn, 3), d.im, turn, 7), vfmaq_laneq_f16(vmulq_laneq_f16(d.re, turn, 7), d.im, turn, 3)};
        transformFour(a, b, c, d);
        // The upper half of the carriers are the negative ones.
        constexpr size_t kQuarter = kSize / 4;
        const size_t at = 8 * group;
        store(to_re + at, c.re);
        store(to_im + at, c.im);
        store(to_re + at + kQuarter, d.re);
        store(to_im + at + kQuarter, d.im);
        store(to_re + at + 2 * kQuarter, a.re);
        store(to_im + at + 2 * kQuarter, a.im);
        store(to_re + at + 3 * kQuarter, b.re);
        store(to_im + at + 3 * kQuarter, b.im);
    }
}

//===================================================================================
//===================================================================================
void Reader::takePilots(size_t antenna, const uint16_t* places, int first, float* re, float* im) const
{
    const float16_t* const from_re = reinterpret_cast<const float16_t*>(m_re[antenna]) + first;
    const float16_t* const from_im = reinterpret_cast<const float16_t*>(m_im[antenna]) + first;
    for (size_t k = 0; k < kPilots; k++)
    {
        re[k] = static_cast<float>(from_re[places[k]]);
        im[k] = static_cast<float>(from_im[places[k]]);
    }
}

//===================================================================================
//===================================================================================
// Takes the channel back and puts both antennas together. The channel is a straight line from each pilot to the next one
// that is sent. The carriers would have to be turned back by the slope first; instead the lines are turned the other way,
// and only the turns within the eight carriers are left to be done here.
template <size_t kAntennas>
void Reader::combine(const Task& task, Points& points)
{
    const Row& row = *task.row;
    const size_t count = kPilots / task.pilot_step;
    const auto numberOf = [&row, &task](size_t u) { return carrierNumber(row.pilots[task.first_pilot + u * task.pilot_step]); };
    // The last one before the middle.
    size_t middle = count / 2;
    while (numberOf(middle) > 0)
    {
        middle--;
    }

    float power = 0.0f;
    float most_trust = 0.0f;
    for (size_t antenna = 0; antenna < kAntennas; antenna++)
    {
        const Channel& channel = task.channels[antenna];
        for (size_t u = 0; u < count; u++)
        {
            power += channel.re[u] * channel.re[u] + channel.im[u] * channel.im[u];
        }
        most_trust = channel.trust > most_trust ? channel.trust : most_trust;
    }
    // So that the channel is about 1.
    const float down = 1.0f / sqrtf(power / static_cast<float>(count * kAntennas) + 1e-20f);
    const float units = unitsOf(task.bits_per_carrier);

    Eight ramp_re[kAntennas];
    Eight ramp_im[kAntennas];
    Eight share[kAntennas];
    for (size_t antenna = 0; antenna < kAntennas; antenna++)
    {
        const Channel& channel = task.channels[antenna];
        float re[8];
        float im[8];
        for (int lane = 0; lane < 8; lane++)
        {
            re[lane] = cosf(channel.slope * static_cast<float>(lane + 1)) * down * units;
            im[lane] = sinf(channel.slope * static_cast<float>(lane + 1)) * down * units;
        }
        ramp_re[antenna] = halvesOf(re);
        ramp_im[antenna] = halvesOf(im);
        share[antenna] = all(channel.trust / most_trust);

        // The lines from the pilots on, and those from the silent pilots between them.
        const float next_re = cosf(channel.slope * kPilotSpacing);
        const float next_im = sinf(channel.slope * kPilotSpacing);
        const float part = down / static_cast<float>(kPilotSpacing * static_cast<int>(task.pilot_step));
        const float32x4_t parts = vdupq_n_f32(part);
        for (size_t u = 0; u < count; u += 4)
        {
            const float32x4_t s_re = vld1q_f32(channel.re + u);
            const float32x4_t s_im = vld1q_f32(channel.im + u);
            const float32x4_t d_re = vmulq_f32(vsubq_f32(vld1q_f32(channel.re + u + 1), s_re), parts);
            const float32x4_t d_im = vmulq_f32(vsubq_f32(vld1q_f32(channel.im + u + 1), s_im), parts);
            const float32x4_t t_re = vld1q_f32(channel.turn_re + u);
            const float32x4_t t_im = vld1q_f32(channel.turn_im + u);
            const auto put = [u](Lines& lines, float32x4_t a_re, float32x4_t a_im, float32x4_t b_re, float32x4_t b_im) __attribute__((always_inline))
            {
                vst1_u16(lines.re + u, vreinterpret_u16_f16(vcvt_f16_f32(a_re)));
                vst1_u16(lines.im + u, vreinterpret_u16_f16(vcvt_f16_f32(a_im)));
                vst1_u16(lines.step_re + u, vreinterpret_u16_f16(vcvt_f16_f32(b_re)));
                vst1_u16(lines.step_im + u, vreinterpret_u16_f16(vcvt_f16_f32(b_im)));
            };
            // Multiplied with the turn mirrored.
            const float32x4_t step_re = vfmaq_f32(vmulq_f32(d_re, t_re), d_im, t_im);
            const float32x4_t step_im = vfmsq_f32(vmulq_f32(d_im, t_re), d_re, t_im);
            const float32x4_t here_re = vmulq_n_f32(vfmaq_f32(vmulq_f32(s_re, t_re), s_im, t_im), down);
            const float32x4_t here_im = vmulq_n_f32(vfmsq_f32(vmulq_f32(s_im, t_re), s_re, t_im), down);
            put(m_lines[0][antenna], here_re, here_im, step_re, step_im);
            if (task.pilot_step == 2)
            {
                const float32x4_t late_re = vfmaq_n_f32(here_re, step_re, static_cast<float>(kPilotSpacing));
                const float32x4_t late_im = vfmaq_n_f32(here_im, step_im, static_cast<float>(kPilotSpacing));
                put(m_lines[1][antenna], vfmaq_n_f32(vmulq_n_f32(late_re, next_re), late_im, next_im), vfmsq_n_f32(vmulq_n_f32(late_im, next_re), late_re, next_im),
                    vfmaq_n_f32(vmulq_n_f32(step_re, next_re), step_im, next_im), vfmsq_n_f32(vmulq_n_f32(step_im, next_re), step_re, next_im));
            }
        }
    }

    static const float16_t s_places[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const Eight places = vld1q_f16(s_places);
    const Eight least = all(1e-3f);
    const Eight inverse_scale = all(down * down * units * units / most_trust);
    const uint16_t* const signs = m_signs + kCarriers / 2 + (kSignSteps - 1) - task.symbol % kSignSteps;
    // The eight carriers behind `carrier`, which are the data from d on. What is not data among them is overwritten by the next.
    const auto run = [&](int carrier, size_t d, const auto& lineOf) __attribute__((always_inline))
    {
        const int at = carrier + 1 + task.shift + kMiddle;
        Eight sum_re = all(0.0f);
        Eight sum_im = all(0.0f);
        Eight sum_power = all(0.0f);
        for (size_t antenna = 0; antenna < kAntennas; antenna++)
        {
            const Complexes in = turned({load(m_re[antenna] + at), load(m_im[antenna] + at)}, ramp_re[antenna], ramp_im[antenna]);
            Complexes channel;
            lineOf(antenna, channel);
            Complexes weight = channel;
            if constexpr (kAntennas > 1)
            {
                weight = {vmulq_f16(channel.re, share[antenna]), vmulq_f16(channel.im, share[antenna])};
                sum_re = vfmaq_f16(vfmaq_f16(sum_re, weight.re, in.re), weight.im, in.im);
                sum_im = vfmsq_f16(vfmaq_f16(sum_im, weight.re, in.im), weight.im, in.re);
                sum_power = vfmaq_f16(vfmaq_f16(sum_power, weight.re, channel.re), weight.im, channel.im);
            }
            else
            {
                sum_re = vfmaq_f16(vmulq_f16(weight.re, in.re), weight.im, in.im);
                sum_im = vfmsq_f16(vmulq_f16(weight.re, in.im), weight.im, in.re);
                sum_power = vfmaq_f16(vmulq_f16(weight.re, channel.re), weight.im, channel.im);
            }
        }
        const Eight inverse = inverseOf(vmaxq_f16(sum_power, least));
        const uint16x8_t sign = vld1q_u16(signs + carrier + 1);
        vst1q_u16(points.re + d, veorq_u16(vreinterpretq_u16_f16(vmulq_f16(sum_re, inverse)), sign));
        vst1q_u16(points.im + d, veorq_u16(vreinterpretq_u16_f16(vmulq_f16(sum_im, inverse)), sign));
        store(m_inverse_power + d, vmulq_f16(inverse, inverse_scale));
    };
    const auto runFrom = [&](size_t kind, size_t u, int carrier, size_t d) __attribute__((always_inline))
    {
        run(carrier, d, [&](size_t antenna, Complexes& channel) __attribute__((always_inline))
        {
            const Lines& lines = m_lines[kind][antenna];
            channel.re = vfmaq_f16(vreinterpretq_f16_u16(vld1q_dup_u16(lines.re + u)), places, vreinterpretq_f16_u16(vld1q_dup_u16(lines.step_re + u)));
            channel.im = vfmaq_f16(vreinterpretq_f16_u16(vld1q_dup_u16(lines.im + u)), places, vreinterpretq_f16_u16(vld1q_dup_u16(lines.step_im + u)));
        });
    };
    // For the few that are not like the others: from the pilot u on, or with its value alone.
    const auto runAt = [&](size_t u, bool constant, int carrier, size_t d)
    {
        float line[kAntennas][4];
        for (size_t antenna = 0; antenna < kAntennas; antenna++)
        {
            const Channel& channel = task.channels[antenna];
            const float part = constant ? 0.0f : 1.0f / static_cast<float>(numberOf(u + 1) - numberOf(u));
            const float step_re = constant ? 0.0f : (channel.re[u + 1] - channel.re[u]) * part;
            const float step_im = constant ? 0.0f : (channel.im[u + 1] - channel.im[u]) * part;
            const float away = static_cast<float>(carrier - numberOf(u));
            const float re = channel.re[u] + step_re * away;
            const float im = channel.im[u] + step_im * away;
            const float turn_re = cosf(channel.slope * static_cast<float>(carrier)) * down;
            const float turn_im = sinf(channel.slope * static_cast<float>(carrier)) * down;
            line[antenna][0] = re * turn_re + im * turn_im;
            line[antenna][1] = im * turn_re - re * turn_im;
            line[antenna][2] = step_re * turn_re + step_im * turn_im;
            line[antenna][3] = step_im * turn_re - step_re * turn_im;
        }
        run(carrier, d, [&](size_t antenna, Complexes& channel) __attribute__((always_inline))
        {
            channel.re = vfmaq_f16(all(line[antenna][0]), places, all(line[antenna][2]));
            channel.im = vfmaq_f16(all(line[antenna][1]), places, all(line[antenna][3]));
        });
    };
    const auto dataBehind = [&row](size_t pilot) { return row.pilots[pilot] - pilot; };

    runAt(0, true, carrierNumber(0) - 1, 0);
    if (task.first_pilot == 1)
    {
        runAt(0, true, carrierNumber(row.pilots[0]), dataBehind(0));
    }
    for (size_t u = 0; u + 1 < count; u++)
    {
        const size_t pilot = task.first_pilot + u * task.pilot_step;
        const int carrier = numberOf(u);
        if (u != middle)
        {
            runFrom(0, u, carrier, dataBehind(pilot));
            if (task.pilot_step == 2)
            {
                runFrom(1, u, carrier + kPilotSpacing, dataBehind(pilot + 1));
            }
            continue;
        }
        // Carrier 0 is not in use, so what is behind it begins a run of its own.
        bool passed = false;
        for (size_t k = pilot; k < pilot + task.pilot_step; k++)
        {
            const int number = carrierNumber(row.pilots[k]);
            if (number > 0 && !passed)
            {
                runAt(u, false, 0, kCarriers / 2 - k);
                passed = true;
            }
            runAt(u, false, number, dataBehind(k));
        }
        if (!passed)
        {
            runAt(u, false, 0, kCarriers / 2 - (pilot + task.pilot_step));
        }
    }
    const size_t last = task.first_pilot + (count - 1) * task.pilot_step;
    for (size_t k = last; k < kPilots; k++)
    {
        runAt(count - 1, true, carrierNumber(row.pilots[k]), dataBehind(k));
    }
}

//===================================================================================
//===================================================================================
// How far the points are off, and how sure each is by those around it, like weighPoints() of RecordingDecoder.
template <int kBits>
HalfReader::Result Reader::weigh(Points& points) const
{
    constexpr size_t kFours = kDataCarriers / 4;
    constexpr float kUnits = unitsOf(kBits);
    // With nothing beyond the ends.
    alignas(16) uint16_t sums[kFours + 16] = {};
    uint16_t* const middle = sums + 8;
    Eight square = all(0.0f);
    Eight fourth = all(0.0f);
    float32x4_t total = vdupq_n_f32(0.0f);
    for (size_t d = 0; d < kDataCarriers; d += 32)
    {
        Eight wrong[4];
        for (size_t part = 0; part < 4; part++)
        {
            const Eight re = load(points.re + d + 8 * part);
            const Eight im = load(points.im + d + 8 * part);
            const Eight off_re = distanceOf<kBits>(re);
            const Eight off_im = distanceOf<kBits>(im);
            wrong[part] = vfmaq_f16(vmulq_f16(off_re, off_re), off_im, off_im);
            const Eight power = vmulq_n_f16(vfmaq_f16(vmulq_f16(re, re), im, im), static_cast<float16_t>(1.0f / (kUnits * kUnits)));
            square = vaddq_f16(square, power);
            fourth = vfmaq_f16(fourth, power, power);
        }
        const Eight four = vpaddq_f16(vpaddq_f16(wrong[0], wrong[1]), vpaddq_f16(wrong[2], wrong[3]));
        store(middle + d / 4, four);
        total = vaddq_f32(total, vaddq_f32(vcvt_f32_f16(vget_low_f16(four)), vcvt_high_f32_f16(four)));
    }

    constexpr float kLeastError = 2e-4f * kUnits * kUnits;
    float32x4_t sizes = vdupq_n_f32(0.0f);
    for (size_t f = 0; f < kFours; f += 8)
    {
        const uint16_t* const from = middle + f;
        Eight around = vaddq_f16(vaddq_f16(vaddq_f16(load(from - 3), load(from + 3)), vaddq_f16(load(from - 2), load(from + 2))), vaddq_f16(load(from), vaddq_f16(load(from - 1), load(from + 1))));
        const Eight mean = vmaxq_f16(vmulq_f16(around, load(m_inverse_counts + f)), all(kLeastError));
        const Eight low = vzip1q_f16(mean, mean);
        const Eight high = vzip2q_f16(mean, mean);
        const Eight means[4] = {vzip1q_f16(low, low), vzip2q_f16(low, low), vzip1q_f16(high, high), vzip2q_f16(high, high)};
        for (size_t part = 0; part < 4; part++)
        {
            const size_t d = 4 * f + 8 * part;
            const Eight trust = inverseOf(vmaxq_f16(means[part], load(m_inverse_power + d)));
            store(points.trust + d, trust);
            if (part == 0)
            {
                // Some carriers are enough for the mean size of the bits.
                Eight size = all(0.0f);
                for (const uint16_t* axis : {points.re + d, points.im + d})
                {
                    Eight level = vabsq_f16(load(axis));
                    size = vaddq_f16(size, level);
                    if constexpr (kBits >= 4)
                    {
                        level = vabdq_f16(level, all(kBits == 6 ? 4.0f : 2.0f));
                        size = vaddq_f16(size, level);
                    }
                    if constexpr (kBits == 6)
                    {
                        size = vaddq_f16(size, vabdq_f16(level, all(2.0f)));
                    }
                }
                size = vmulq_f16(size, trust);
                sizes = vaddq_f32(sizes, vaddq_f32(vcvt_f32_f16(vget_low_f16(size)), vcvt_high_f32_f16(size)));
            }
        }
    }
    const float all_square = 1e-9f + sumOf(square);
    return {(1e-9f + vaddvq_f32(total) / (kUnits * kUnits)) / kDataCarriers, sumOf(fourth) * kDataCarriers / (all_square * all_square),
            vaddvq_f32(sizes) / static_cast<float>(kFours / 8 * 8 * kBits)};
}

//===================================================================================
//===================================================================================
HalfReader::Result Reader::equalize(const Task& task, Points& points)
{
    task.antennas == 1 ? combine<1>(task, points) : combine<2>(task, points);
    return task.bits_per_carrier == 6 ? weigh<6>(points) : task.bits_per_carrier == 4 ? weigh<4>(points) : weigh<2>(points);
}

//===================================================================================
//===================================================================================
void Reader::addAxes(const Points& points, float* sums) const
{
    // Small enough for the sum of all, whatever the modulation is.
    const Eight down = all(0.1f);
    Eight power = all(0.0f);
    Eight difference = all(0.0f);
    Eight product = all(0.0f);
    for (size_t d = 0; d < kDataCarriers; d += 8)
    {
        const Eight re = vmulq_f16(load(points.re + d), down);
        const Eight im = vmulq_f16(load(points.im + d), down);
        power = vfmaq_f16(vfmaq_f16(power, re, re), im, im);
        difference = vfmsq_f16(vfmaq_f16(difference, re, re), im, im);
        product = vfmaq_f16(product, re, im);
    }
    sums[0] += sumOf(power);
    sums[1] += sumOf(difference);
    sums[2] += sumOf(product);
}

//===================================================================================
//===================================================================================
// See RecordingDecoder::forBits() for what each bit is.
template <int kBits>
void Reader::takeAll(const Points& points, float scale, int8_t* to, size_t distance)
{
    constexpr size_t kHalf = kBits / 2;
    constexpr size_t kAhead = 96;
    constexpr int8_t kOne = 63;
    const int8x16_t most = vdupq_n_s8(kOne);
    const Eight scales = all(scale);
    // The transmitter sends all bits inverted but the very first one.
    const uint16x8_t signs[2] = {vdupq_n_u16(points.signs[0] > 0.0f ? 0x8000 : 0), vdupq_n_u16(points.signs[1] > 0.0f ? 0 : 0x8000)};
    for (size_t d = 0; d < kDataCarriers; d += 16)
    {
        if (d % 32 == 0)
        {
            __builtin_prefetch(points.re + d + kAhead);
            __builtin_prefetch(points.im + d + kAhead);
            __builtin_prefetch(points.trust + d + kAhead);
        }
        const Eight trust[2] = {vmulq_f16(load(points.trust + d), scales), vmulq_f16(load(points.trust + d + 8), scales)};
        const auto put = [&](size_t bit, Eight a, Eight b) __attribute__((always_inline))
        {
            int8x16_t bytes = vcombine_s8(vqmovn_s16(vcvtaq_s16_f16(a)), vqmovn_s16(vcvtaq_s16_f16(b)));
            bytes = vmaxq_s8(vminq_s8(bytes, most), vnegq_s8(most));
            // A bit that was not received is 0, and only that. The mask of the comparison is -1.
            bytes = vsubq_s8(bytes, vreinterpretq_s8_u8(vceqzq_s8(bytes)));
            bytes = vrev64q_s8(bytes);
            vst1q_s8(to + bit * distance + kDataCarriers - 16 - d, vextq_s8(bytes, bytes, 8));
        };
        for (size_t axis = 0; axis < 2; axis++)
        {
            const uint16_t* const from = (axis == 0 ? points.re : points.im) + d;
            const Eight level[2] = {load(from), load(from + 8)};
            const auto signedOf = [&](size_t n) __attribute__((always_inline)) { return vreinterpretq_f16_u16(veorq_u16(vreinterpretq_u16_f16(vmulq_f16(level[n], trust[n])), signs[axis])); };
            put(axis * kHalf, signedOf(0), signedOf(1));
            if constexpr (kHalf > 1)
            {
                const Eight highest = all(kBits == 6 ? 4.0f : 2.0f);
                const Eight inner[2] = {vsubq_f16(highest, vabsq_f16(level[0])), vsubq_f16(highest, vabsq_f16(level[1]))};
                put(axis * kHalf + 1, vmulq_f16(inner[0], trust[0]), vmulq_f16(inner[1], trust[1]));
                if constexpr (kHalf > 2)
                {
                    const Eight two = all(2.0f);
                    put(axis * kHalf + 2, vmulq_f16(vsubq_f16(two, vabsq_f16(inner[0])), trust[0]), vmulq_f16(vsubq_f16(two, vabsq_f16(inner[1])), trust[1]));
                }
            }
        }
    }
}

//===================================================================================
//===================================================================================
void Reader::takeBits(const Points& points, int bits_per_carrier, float scale, int8_t* to, size_t distance) const
{
    bits_per_carrier == 6 ? takeAll<6>(points, scale, to, distance) : bits_per_carrier == 4 ? takeAll<4>(points, scale, to, distance) : takeAll<2>(points, scale, to, distance);
}

} // namespace

//===================================================================================
//===================================================================================
std::unique_ptr<HalfReader> HalfReader::make()
{
#ifdef __linux__
    if ((getauxval(AT_HWCAP) & HWCAP_ASIMDHP) == 0)
    {
        return nullptr;
    }
#endif
    return std::unique_ptr<HalfReader>(new Reader);
}

} // namespace gs::avatar

#else

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Not compiled for a processor that has it.
std::unique_ptr<HalfReader> HalfReader::make()
{
    return nullptr;
}

} // namespace gs::avatar

#endif
