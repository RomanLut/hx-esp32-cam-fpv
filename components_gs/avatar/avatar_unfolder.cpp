#include "avatar_unfolder.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <type_traits>
#include <utility>

#include "avatar_vector.h"

namespace gs::avatar
{

namespace
{

// The two samples of a word are so far apart, in microseconds.
constexpr double kBetween = 6.25e-3;
// 20 MS/s become 22.4 MS/s.
constexpr size_t kUp = 28;
constexpr size_t kDown = 25;
constexpr size_t kRateTaps = 8;
constexpr size_t kRateBefore = kRateTaps / 2 - 1;

// The largest values of the filters are 3.63 and 1.1, and a number of 16 bits means less than 1.
constexpr double kTapScale = 0.25;
constexpr double kRateScale = 0.8;
// Root mean square that the samples get: large enough for the rounding, small enough for interference, which the filter
// makes up to 7 times as strong. With twice as much, a weak signal lost 1 % more of its blocks.
constexpr double kLevel = 2500.0;
constexpr double kMostGain = 200.0;

//===================================================================================
//===================================================================================
// Solves a set of linear equations. The last value of each row is its right side.
template <size_t kCount>
std::array<double, kCount> solved(std::vector<std::array<double, kCount + 1>>& rows)
{
    for (size_t n = 0; n < kCount; n++)
    {
        for (size_t other = 0; other < kCount; other++)
        {
            const double factor = other == n ? 0.0 : rows[other][n] / rows[n][n];
            for (size_t k = n; k <= kCount && factor != 0.0; k++)
            {
                rows[other][k] -= factor * rows[n][k];
            }
        }
    }
    std::array<double, kCount> result;
    for (size_t n = 0; n < kCount; n++)
    {
        result[n] = rows[n][kCount] / rows[n][n];
    }
    return result;
}

// A number below 1 as a whole one of 16 bits.
int16_t fixed(double value) { return static_cast<int16_t>(std::lround(std::clamp(value * 32768.0, -32767.0, 32767.0))); }

//===================================================================================
//===================================================================================
// The filter of the change from 20 to 22.4 MS/s. Least squares: what would come out at wrong frequencies is to be 0,
// which is 47 dB below the signal then. That the signal itself passes evenly counts little: at its edges it comes out
// 1.2 dB weaker, and that looks like a part of the channel. So 8 values do as well as 12 of a usual filter.
std::vector<int16_t> makeRateTaps()
{
    constexpr size_t kUnknown = kUp * kRateTaps;
    constexpr double kReach = 9.3 / 20;
    constexpr double kOutRate = static_cast<double>(kUp) / kDown;
    constexpr int kSteps = 24;
    constexpr double kEven = 0.02;
    std::vector<std::array<double, kUnknown + 1>> rows(kUnknown);
    std::array<double, 2 * kUnknown> wrong = {};
    std::array<double, 2 * kUnknown> right = {};
    // Everything depends only on the difference of two times, and the band is the same to both sides.
    const auto add = [](std::array<double, 2 * kUnknown>& sums, double frequency)
    {
        for (size_t n = 0; n < sums.size(); n++)
        {
            sums[n] += std::cos(2.0 * std::numbers::pi * frequency * static_cast<double>(n) / kUp) / (2 * kSteps + 1);
        }
    };
    for (int step = -kSteps; step <= kSteps; step++)
    {
        const double frequency = kReach * step / kSteps;
        add(right, frequency);
        for (int image = 1 - static_cast<int>(kUp); image < static_cast<int>(kUp); image++)
        {
            const double at = frequency + image;
            if (image != 0 && std::abs(at - kOutRate * std::round(at / kOutRate)) <= kReach)
            {
                add(wrong, at);
            }
        }
    }
    constexpr size_t kMiddle = kUnknown / 2 - 1;
    for (size_t a = 0; a < kUnknown; a++)
    {
        for (size_t b = 0; b < kUnknown; b++)
        {
            const size_t apart = a > b ? a - b : b - a;
            rows[a][b] = wrong[apart] + kEven * right[apart] + (a == b ? 1e-9 : 0.0);
        }
        rows[a][kUnknown] = kEven * right[a > kMiddle ? a - kMiddle : kMiddle - a];
    }
    const std::array<double, kUnknown> values = solved<kUnknown>(rows);
    double sum = 0.0;
    for (const double value : values)
    {
        sum += value;
    }
    // An output sample is `phase` / 28 behind the input sample number kRateBefore of its 8.
    std::vector<int16_t> taps(kUp * kRateTaps);
    for (size_t phase = 0; phase < kUp; phase++)
    {
        for (size_t k = 0; k < kRateTaps; k++)
        {
            const ptrdiff_t time = static_cast<ptrdiff_t>(phase) - (static_cast<ptrdiff_t>(k) - static_cast<ptrdiff_t>(kRateBefore)) * static_cast<ptrdiff_t>(kUp);
            const ptrdiff_t at = time + static_cast<ptrdiff_t>(kMiddle);
            const double value = at >= 0 && at < static_cast<ptrdiff_t>(kUnknown) ? values[static_cast<size_t>(at)] : 0.0;
            taps[phase * kRateTaps + k] = fixed(value / sum * kUp * kRateScale);
        }
    }
    return taps;
}

inline Shorts load16(const int16_t* from)
{
    Shorts values;
    std::memcpy(&values, from, sizeof(values));
    return values;
}
inline void store16(int16_t* to, Shorts values) { std::memcpy(to, &values, sizeof(values)); }
inline Shorts all16(int16_t value) { return Shorts{value, value, value, value, value, value, value, value}; }
// The sums of neighbours: first those of a, then those of b.
inline Shorts pairs16(Shorts a, Shorts b)
{
#if defined(__aarch64__)
    return vpaddq_s16(a, b);
#else
    return picked<0, 2, 4, 6, 8, 10, 12, 14>(a, b) + picked<1, 3, 5, 7, 9, 11, 13, 15>(a, b);
#endif
}

// Of the functions below, times16() is the product of numbers that mean less than 1, and wideLow() and wideHigh() are 256
// times the lower and the upper eight bytes.
#if defined(__aarch64__) || defined(__ARM_NEON)
inline Shorts addSaturated16(Shorts a, Shorts b) { return vqaddq_s16(a, b); }
inline Shorts times16(Shorts a, Shorts b) { return vqrdmulhq_s16(a, b); }
inline Shorts wideLow(Bytes a) { return vshlq_n_s16(vmovl_s8(vget_low_s8(a)), 8); }
inline Shorts wideHigh(Bytes a) { return vshlq_n_s16(vmovl_s8(vget_high_s8(a)), 8); }
inline Four floatsLow(Shorts a) { return vcvtq_f32_s32(vmovl_s16(vget_low_s16(a))); }
inline Four floatsHigh(Shorts a) { return vcvtq_f32_s32(vmovl_s16(vget_high_s16(a))); }
inline void addSum(FourInts& sum, Bytes a) { sum = vpadalq_s16(sum, vpaddlq_s8(a)); }
inline void addSum16(FourInts& sum, Shorts a) { sum = vpadalq_s16(sum, a); }
inline void addProducts16(FourInts& sum, Shorts a, Shorts b)
{
    sum = vmlal_s16(sum, vget_low_s16(a), vget_low_s16(b));
    sum = vmlal_s16(sum, vget_high_s16(a), vget_high_s16(b));
}
inline void addProducts(FourInts& sum, Bytes a, Bytes b)
{
    sum = vpadalq_s16(sum, vmull_s8(vget_low_s8(a), vget_low_s8(b)));
    sum = vpadalq_s16(sum, vmull_s8(vget_high_s8(a), vget_high_s8(b)));
}
// The same with one of eight values of a filter. That needs no register of its own.
template <int kLane>
inline Shorts timesTap(Shorts a, Shorts taps)
{
#if defined(__aarch64__)
    return vqrdmulhq_laneq_s16(a, taps, kLane);
#else
    return vqrdmulhq_lane_s16(a, kLane < 4 ? vget_low_s16(taps) : vget_high_s16(taps), kLane % 4);
#endif
}
#else
inline Shorts addSaturated16(Shorts a, Shorts b)
{
#if defined(__SSE2__)
    return reinterpret_cast<Shorts>(_mm_adds_epi16(reinterpret_cast<__m128i>(a), reinterpret_cast<__m128i>(b)));
#else
    Shorts sum;
    for (int n = 0; n < 8; n++)
    {
        sum[n] = static_cast<int16_t>(std::clamp(a[n] + b[n], -32768, 32767));
    }
    return sum;
#endif
}
inline Shorts times16(Shorts a, Shorts b)
{
#if defined(__SSE2__)
    const auto x = reinterpret_cast<__m128i>(a);
    const auto y = reinterpret_cast<__m128i>(b);
    const __m128i low = _mm_mullo_epi16(x, y);
    const __m128i high = _mm_mulhi_epi16(x, y);
    // Bits 15 to 30 of the product, and one more when bit 14 is set.
    const __m128i whole = _mm_or_si128(_mm_slli_epi16(high, 1), _mm_srli_epi16(low, 15));
    return reinterpret_cast<Shorts>(_mm_add_epi16(whole, _mm_and_si128(_mm_srli_epi16(low, 14), _mm_set1_epi16(1))));
#else
    Shorts product;
    for (int n = 0; n < 8; n++)
    {
        product[n] = static_cast<int16_t>((a[n] * b[n] + 0x4000) >> 15);
    }
    return product;
#endif
}
inline Shorts wideLow(Bytes a) { return reinterpret_cast<Shorts>(picked<0, 16, 0, 17, 0, 18, 0, 19, 0, 20, 0, 21, 0, 22, 0, 23>(Bytes{}, a)); }
inline Shorts wideHigh(Bytes a) { return reinterpret_cast<Shorts>(picked<0, 24, 0, 25, 0, 26, 0, 27, 0, 28, 0, 29, 0, 30, 0, 31>(Bytes{}, a)); }
inline Four floatsLow(Shorts a) { return floatsOf(reinterpret_cast<FourInts>(picked<0, 8, 0, 9, 0, 10, 0, 11>(Shorts{}, a)) >> 16); }
inline Four floatsHigh(Shorts a) { return floatsOf(reinterpret_cast<FourInts>(picked<0, 12, 0, 13, 0, 14, 0, 15>(Shorts{}, a)) >> 16); }
// The sums of the products of neighbours.
inline void addProducts16(FourInts& sum, Shorts a, Shorts b)
{
#if defined(__SSE2__)
    sum += reinterpret_cast<FourInts>(_mm_madd_epi16(reinterpret_cast<__m128i>(a), reinterpret_cast<__m128i>(b)));
#else
    for (int n = 0; n < 8; n++)
    {
        sum[n / 2] += a[n] * b[n];
    }
#endif
}
inline void addSum16(FourInts& sum, Shorts a) { addProducts16(sum, a, all16(1)); }
inline void addProducts(FourInts& sum, Bytes a, Bytes b)
{
    addProducts16(sum, wideLow(a) >> 8, wideLow(b) >> 8);
    addProducts16(sum, wideHigh(a) >> 8, wideHigh(b) >> 8);
}
inline void addSum(FourInts& sum, Bytes a)
{
    addProducts16(sum, wideLow(a) >> 8, all16(1));
    addProducts16(sum, wideHigh(a) >> 8, all16(1));
}
template <int kLane>
inline Shorts timesTap(Shorts a, Shorts taps)
{
    return times16(a, all16(taps[kLane]));
}
#endif

inline double sumOf(FourInts a) { return static_cast<double>(a[0]) + a[1] + a[2] + a[3]; }

//===================================================================================
//===================================================================================
// Takes the bytes apart: kWords of each of the 8 bytes of a word.
void takeApart(const uint64_t* words, int8_t* to)
{
    for (size_t n = 0; n < Unfolder::kWords; n += 16)
    {
#if defined(__aarch64__) || defined(__ARM_NEON)
        // Read the four bytes of both antennas separately, then separate the antennas.
        const int8_t* from = reinterpret_cast<const int8_t*>(words + n);
        const int8x16x4_t a = vld4q_s8(from);
        const int8x16x4_t b = vld4q_s8(from + 64);
        const auto split = [&](size_t k)
        {
            const int8x16x2_t parts = vuzpq_s8(a.val[k], b.val[k]);
            vst1q_s8(to + k * Unfolder::kWords + n, parts.val[0]);
            vst1q_s8(to + (k + 4) * Unfolder::kWords + n, parts.val[1]);
        };
        split(0);
        split(1);
        split(2);
        split(3);
#else
        std::array<Bytes, 8> a;
        std::array<Bytes, 8> b;
        std::memcpy(a.data(), words + n, sizeof(a));
        const auto step = [](const std::array<Bytes, 8>& in, std::array<Bytes, 8>& out)
        {
            for (size_t k = 0; k < 4; k++)
            {
                out[k] = picked<0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30>(in[2 * k], in[2 * k + 1]);
                out[k + 4] = picked<1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31>(in[2 * k], in[2 * k + 1]);
            }
        };
        step(a, b);
        step(b, a);
        step(a, b);
        for (size_t k = 0; k < 8; k++)
        {
            std::memcpy(to + k * Unfolder::kWords + n, &b[k], sizeof(Bytes));
        }
#endif
    }
}

//===================================================================================
//===================================================================================
// Takes the words of an RTL8822E apart: kWords of each of the four parts, 64 times as large, so that they fill 16 bits.
void takeApart(const uint64_t* words, int16_t* to)
{
    const Shorts upper = all16(static_cast<int16_t>(0xf000));
    const Shorts lower = all16(0x0fc0);
    for (size_t n = 0; n < Unfolder::kWords; n += 8)
    {
        std::array<Shorts, 4> quarters;
#if defined(__aarch64__) || defined(__ARM_NEON)
        const int16x8x4_t from = vld4q_s16(reinterpret_cast<const int16_t*>(words + n));
        quarters = {from.val[0], from.val[1], from.val[2], from.val[3]};
#else
        std::memcpy(quarters.data(), words + n, sizeof(quarters));
        for (int turn = 0; turn < 2; turn++)
        {
            const std::array<Shorts, 4> in = quarters;
            for (size_t k = 0; k < 2; k++)
            {
                quarters[k] = picked<0, 2, 4, 6, 8, 10, 12, 14>(in[2 * k], in[2 * k + 1]);
                quarters[k + 2] = picked<1, 3, 5, 7, 9, 11, 13, 15>(in[2 * k], in[2 * k + 1]);
            }
        }
#endif
        for (size_t late = 0; late < 2; late++)
        {
            const Shorts low = quarters[2 * late];
            const Shorts high = quarters[2 * late + 1];
            store16(to + 2 * late * Unfolder::kWords + n, low << 6);
            store16(to + (2 * late + 1) * Unfolder::kWords + n, ((high << 12) & upper) | ((low >> 4) & lower));
        }
    }
}

//===================================================================================
//===================================================================================
// In 1 to 4 of 100 words the RTL8822E gives the upper four bits of the late imaginary part of another moment, and the value
// comes out 64 too high or too low. Without this no block of a real VTX could be read. 6.25 ns after the early sample the
// signal has hardly changed but for the turn of its centre, so a value is wrong when it is far from that. How far the right ones
// are is known from the real part, which has no such errors.
void repairLateSamples(int16_t* values, int centre_mhz)
{
    constexpr size_t kWords = Unfolder::kWords;
    constexpr auto kCount = static_cast<double>(kWords);
    const double angle = 2.0 * std::numbers::pi * centre_mhz * kBetween;
    const Shorts cosine = all16(fixed(std::cos(angle)));
    const Shorts sine = all16(fixed(std::sin(angle)));
    const Shorts minus_sine = all16(fixed(-std::sin(angle)));
    // 32 times the numbers of the converter: a difference of two of them has to fit.
    constexpr double kUnit = 32.0;
    const auto at = [values](size_t part, size_t n) { return load16(values + part * kWords + n) >> 1; };
    const auto awayFrom = [&](size_t part, size_t n)
    {
        const Shorts re = at(0, n);
        const Shorts im = at(1, n);
        const Shorts expected = part == 2 ? addSaturated16(times16(re, cosine), times16(im, minus_sine)) : addSaturated16(times16(re, sine), times16(im, cosine));
        return addSaturated16(at(part, n), -expected);
    };
    // Of both late parts: the mean values are those of the converters.
    std::array<FourInts, 2> sums = {};
    FourInts squares = {};
    for (size_t n = 0; n < kWords; n += 8)
    {
        const Shorts re = awayFrom(2, n) >> 5;
        addSum16(sums[0], re);
        addSum16(sums[1], awayFrom(3, n) >> 5);
        addProducts16(squares, re, re);
    }
    const double mean = sumOf(sums[0]) / kCount;
    const double spread = std::max(sumOf(squares) / kCount - mean * mean, 0.0);
    // The more likely one of the two values, with 2.5 of 100 wrong.
    constexpr double kStep = 64.0;
    const double most = std::min(kStep / 2 + spread * std::log(2.0 * 0.975 / 0.025) / kStep, 2.0 * kStep);
    // Half a unit was lost with the shift.
    const double middle = sumOf(sums[1]) / kCount + 0.5;
    const auto whole = [](double value) { return all16(static_cast<int16_t>(std::lround(std::clamp(value * kUnit, -32767.0, 32767.0)))); };
    const Shorts highest = whole(middle + most);
    const Shorts lowest = whole(middle - most);
    const Shorts step = whole(kStep);
    int16_t* late = values + 3 * kWords;
    for (size_t n = 0; n < kWords; n += 8)
    {
        const Shorts away = awayFrom(3, n);
        const Shorts change = (step & reinterpret_cast<Shorts>(away < lowest)) - (step & reinterpret_cast<Shorts>(away > highest));
        const Shorts right = addSaturated16(load16(late + n), addSaturated16(change, change));
        store16(late + n, right);
    }
}

//===================================================================================
//===================================================================================
// Real and imaginary part become a * real + b * imaginary + c each.
struct Correction
{
    std::array<double, 2> real;
    std::array<double, 2> imaginary;
    std::array<double, 2> more;
};

//===================================================================================
//===================================================================================
// How to take the mean values out and to make both parts of the samples equally strong and independent of each other, as
// they are in the signal, then to turn the late samples back by what the centre of the signal turned since the early ones.
//
// The converters deliver one part 0.2 to 0.7 dB stronger and the angle between them up to 4 degrees off, which adds a
// mirror image of the signal about 27 dB below it. The chip corrects that only behind the converters, and the unfolding
// makes it stronger. Measured in each piece, so that nothing has to be known about the adapter.
template <typename Value>
float findCorrections(const std::array<const Value*, 4>& parts, int centre_mhz, std::array<Correction, 2>& corrections, double& gain)
{
    // How many units of the converter one of the RTL8822B is.
    constexpr double kFiner = std::is_same_v<Value, int8_t> ? 1.0 : 4.0;
    std::array<double, 4> means;
    double real = 0.0;
    double imaginary = 0.0;
    double both = 0.0;
    for (size_t part = 0; part < 4; part += 2)
    {
        std::array<FourInts, 5> sums = {};
        for (size_t n = 0; n < Unfolder::kWords; n += 16)
        {
            if constexpr (std::is_same_v<Value, int8_t>)
            {
                Bytes re;
                std::memcpy(&re, parts[part] + n, sizeof(re));
                Bytes im;
                std::memcpy(&im, parts[part + 1] + n, sizeof(im));
                addSum(sums[0], re);
                addSum(sums[1], im);
                addProducts(sums[2], re, re);
                addProducts(sums[3], im, im);
                addProducts(sums[4], re, im);
            }
            else
            {
                for (size_t half = 0; half < 16; half += 8)
                {
                    const Shorts re = load16(parts[part] + n + half) >> 6;
                    const Shorts im = load16(parts[part + 1] + n + half) >> 6;
                    addSum16(sums[0], re);
                    addSum16(sums[1], im);
                    addProducts16(sums[2], re, re);
                    addProducts16(sums[3], im, im);
                    addProducts16(sums[4], re, im);
                }
            }
        }
        constexpr double kCount = static_cast<double>(Unfolder::kWords) * kFiner;
        constexpr double kSquares = kCount * kFiner;
        means[part] = sumOf(sums[0]) / kCount;
        means[part + 1] = sumOf(sums[1]) / kCount;
        real += sumOf(sums[2]) / kSquares - means[part] * means[part];
        imaginary += sumOf(sums[3]) / kSquares - means[part + 1] * means[part + 1];
        both += sumOf(sums[4]) / kSquares - means[part] * means[part + 1];
    }
    const double rest = real > 0.0 ? imaginary - both * both / real : 0.0;
    const double common = rest > 0.0 ? both / real : 0.0;
    const double scale = rest > 0.0 ? std::sqrt(real / rest) : 1.0;
    const double level = std::sqrt(std::max(real, 1e-3) / 2);
    gain = std::min(kLevel / level, kMostGain);
    for (size_t part = 0; part < 2; part++)
    {
        const double angle = -2.0 * std::numbers::pi * centre_mhz * (part == 0 ? 0.0 : kBetween);
        const double turn_re = std::cos(angle) * gain;
        const double turn_im = std::sin(angle) * gain;
        Correction& correction = corrections[part];
        correction.real = {turn_re + common * scale * turn_im, turn_im - common * scale * turn_re};
        correction.imaginary = {-scale * turn_im, scale * turn_re};
        for (size_t out = 0; out < 2; out++)
        {
            correction.more[out] = -correction.real[out] * means[2 * part] - correction.imaginary[out] * means[2 * part + 1];
        }
    }
    return static_cast<float>(std::sqrt((real + imaginary) / 2));
}

//===================================================================================
//===================================================================================
// In samples 100 ns apart, a signal whose centre is a multiple of 10 MHz above the adapter already is around 0. These
// turn the samples back by what is left with any other whole number of MHz.
struct Turns
{
    // The turns repeat after 10 samples.
    static constexpr size_t kRepeat = 10;

    explicit Turns(int rest)
    {
        for (size_t n = 0; n < 8 * kRepeat; n++)
        {
            const double angle = -2.0 * std::numbers::pi * rest * static_cast<double>(n % kRepeat) / kRepeat;
            cosines[n / 8][n % 8] = fixed(std::cos(angle));
            sines[n / 8][n % 8] = fixed(std::sin(angle));
        }
    }

    // Those for a rest of -9 to 9 MHz, computed once.
    static const Turns& of(int rest)
    {
        static const std::vector<Turns> s_all = []
        {
            std::vector<Turns> all;
            for (int each = -9; each <= 9; each++)
            {
                all.emplace_back(each);
            }
            return all;
        }();
        return s_all[static_cast<size_t>(rest + 9)];
    }

    std::array<std::array<int16_t, 8>, kRepeat> cosines;
    std::array<std::array<int16_t, 8>, kRepeat> sines;
};

//===================================================================================
//===================================================================================
// Corrects the samples and turns them back. A byte is taken 256 times as large, as the values of the RTL8822E already are, and a
// product is divided by 32768.
template <typename Value>
void correct(const Value* real, const Value* imaginary, const Correction& correction, int centre_mhz, int16_t* to_real, int16_t* to_imaginary)
{
    const auto whole = [](double value) { return all16(static_cast<int16_t>(std::lround(std::clamp(value, -32767.0, 32767.0)))); };
    const std::array<Shorts, 2> by_real = {whole(correction.real[0] * 128), whole(correction.real[1] * 128)};
    const std::array<Shorts, 2> by_imaginary = {whole(correction.imaginary[0] * 128), whole(correction.imaginary[1] * 128)};
    const std::array<Shorts, 2> more = {whole(correction.more[0]), whole(correction.more[1])};
    const int rest = centre_mhz % 10;
    const Turns& turns = Turns::of(rest);
    size_t at = 0;
    for (size_t n = 0; n < Unfolder::kWords; n += 16)
    {
        std::array<Shorts, 2> wide_re;
        std::array<Shorts, 2> wide_im;
        if constexpr (std::is_same_v<Value, int8_t>)
        {
            Bytes re;
            std::memcpy(&re, real + n, sizeof(re));
            Bytes im;
            std::memcpy(&im, imaginary + n, sizeof(im));
            wide_re = {wideLow(re), wideHigh(re)};
            wide_im = {wideLow(im), wideHigh(im)};
        }
        else
        {
            wide_re = {load16(real + n), load16(real + n + 8)};
            wide_im = {load16(imaginary + n), load16(imaginary + n + 8)};
        }
        for (size_t half = 0; half < 2; half++)
        {
            const auto corrected = [&](size_t out)
            {
                return addSaturated16(addSaturated16(times16(wide_re[half], by_real[out]), times16(wide_im[half], by_imaginary[out])), more[out]);
            };
            const Shorts x = corrected(0);
            const Shorts y = corrected(1);
            if (rest == 0)
            {
                store16(to_real + n + 8 * half, x);
                store16(to_imaginary + n + 8 * half, y);
                continue;
            }
            const Shorts cosine = load16(turns.cosines[at].data());
            const Shorts sine = load16(turns.sines[at].data());
            at = at + 1 < Turns::kRepeat ? at + 1 : 0;
            store16(to_real + n + 8 * half, times16(x, cosine) - times16(y, sine));
            store16(to_imaginary + n + 8 * half, times16(x, sine) + times16(y, cosine));
        }
    }
}

//===================================================================================
//===================================================================================
// Half a difference without overflow. For the outer pairs the factor of two is in the taps.
inline Shorts halfDifference(Shorts a, Shorts b)
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    return vhsubq_s16(a, b);
#else
    return (a >> 1) - (b >> 1) - (~a & b & all16(1));
#endif
}

//===================================================================================
//===================================================================================
// The late sample is 1/16 of a word behind the early one. Subtract the early sample and an estimate of
// the change in that time. The long part of the filter then needs just this difference. Include one place
// beyond each end, where the estimate can still be nonzero.
void takeDifference(const int16_t* early, int16_t* late)
{
    late[-1] = 0;
    late[Unfolder::kWords] = 0;
    for (ptrdiff_t n = -8; n < static_cast<ptrdiff_t>(Unfolder::kWords) + 8; n += 8)
    {
        const Shorts slope = halfDifference(load16(early + n + 1), load16(early + n - 1));
#if defined(__aarch64__) || defined(__ARM_NEON)
        const Shorts change = vrshrq_n_s16(slope, 4);
        const Shorts difference = vqsubq_s16(load16(late + n), load16(early + n));
        store16(late + n, vqsubq_s16(difference, change));
#else
        for (size_t k = 0; k < 8; k++)
        {
            const ptrdiff_t at = n + static_cast<ptrdiff_t>(k);
            const int difference = std::clamp(late[at] - early[at], -32768, 32767);
            late[at] = static_cast<int16_t>(std::clamp(difference - ((slope[k] + 8) >> 4), -32768, 32767));
        }
#endif
    }
}

//===================================================================================
//===================================================================================
// The eight samples from place k. Read whole vectors and take the part across their boundary in registers.
template <size_t k>
inline Shorts window(const int16_t* from)
{
    constexpr size_t p = k % 8;
    const int16_t* at = from + k - p;
    return picked<p, p + 1, p + 2, p + 3, p + 4, p + 5, p + 6, p + 7>(load16(at), load16(at + 8));
}

//===================================================================================
//===================================================================================
// The middle sample after word 0. Fit the same response at 401 frequencies from -9.55 to 9.55 MHz,
// with noise of power 0.0001 on each converter. The unknowns are ten pairs of opposite taps on the
// differences at -12 and 13 through -3 and 4, then six taps on each of the differences and early
// samples at -2 through 3. See checks/taps.py for the least squares calculation. The error over
// -9.45 to 9.45 MHz is about 44 dB below the signal.
template <size_t... kPairs, size_t... kMiddle>
inline Shorts middleSamples(const int16_t* early, const int16_t* difference, std::index_sequence<kPairs...>, std::index_sequence<kMiddle...>)
{
    constexpr std::array<int16_t, 24> kValues = {270, 426, 677, 990, 1397, 1919, 2596, 3495, 4749, 6607,
                                                 4996, 8846, 29714, -23166, -8196, -4810, -31, -385, 4739, 4091, -216, -14, 0, 0};
    const std::array<Shorts, 3> taps = {load16(kValues.data()), load16(kValues.data() + 8), load16(kValues.data() + 16)};
    Shorts sum = {};
    const int16_t* from = difference - 12;
    ((sum += timesTap<kPairs % 8>(halfDifference(window<kPairs>(from), window<25 - kPairs>(from)), taps[kPairs / 8])), ...);
    ((sum += timesTap<kMiddle + 2>(window<10 + kMiddle>(from), taps[1])), ...);
    ((sum += timesTap<kMiddle>(window<kMiddle>(early - 2), taps[2])), ...);
    return sum;
}

//===================================================================================
//===================================================================================
// Interleave the early samples and those made by the filter, both at a quarter of the input scale.
void fillBetween(const int16_t* early, int16_t* late, int16_t* to)
{
    takeDifference(early, late);
    for (size_t n = 0; n < Unfolder::kWords; n += 8)
    {
        const Shorts middle = middleSamples(early + n, late + n, std::make_index_sequence<10>(), std::make_index_sequence<6>());
        const Shorts known = times16(load16(early + n), all16(fixed(kTapScale)));
        store16(to + 2 * n, picked<0, 8, 1, 9, 2, 10, 3, 11>(known, middle));
        store16(to + 2 * n + 8, picked<4, 12, 5, 13, 6, 14, 7, 15>(known, middle));
    }
}

//===================================================================================
//===================================================================================
// Four consecutive output samples. Their places and the filters repeat every 28 samples. Use the same four
// filters for both antennas and add up each set of products while they are still in registers.
template <size_t kAntennas, size_t kFirst>
inline void fourSamples(const std::array<const int16_t*, 4>& inputs, const std::array<float*, 4>& outputs,
                        const std::array<float, 4>& scales, const int16_t* taps, size_t block)
{
    const auto filter = [taps](size_t k) { return load16(taps + (kFirst + k) * kDown % kUp * kRateTaps); };
    const Shorts a = filter(0), b = filter(1), c = filter(2), d = filter(3);
    const auto change = [&](const int16_t* from)
    {
        const auto samples = [from](size_t k) { return load16(from + (kFirst + k) * kDown / kUp); };
        return pairs16(pairs16(times16(samples(0), a), times16(samples(1), b)), pairs16(times16(samples(2), c), times16(samples(3), d)));
    };
    const auto antenna = [&](size_t part)
    {
        const Shorts re = change(inputs[part] + block * kDown);
        const Shorts im = change(inputs[part + 1] + block * kDown);
        const Shorts both = pairs16(re, im);
        store(outputs[part] + block * kUp + kFirst, floatsLow(both) * all(scales[part]));
        store(outputs[part + 1] + block * kUp + kFirst, floatsHigh(both) * all(scales[part + 1]));
    };
    antenna(0);
    if constexpr (kAntennas == 2)
    {
        antenna(2);
    }
}

//===================================================================================
//===================================================================================
// From 20 to 22.4 MS/s.
template <size_t kAntennas>
void changeRate(const std::array<const int16_t*, 4>& inputs, const std::array<float*, 4>& outputs, const std::array<float, 4>& scales, const int16_t* taps)
{
    for (size_t block = 0; block < Unfolder::kOut / kUp; block++)
    {
        fourSamples<kAntennas, 0>(inputs, outputs, scales, taps, block);
        fourSamples<kAntennas, 4>(inputs, outputs, scales, taps, block);
        fourSamples<kAntennas, 8>(inputs, outputs, scales, taps, block);
        fourSamples<kAntennas, 12>(inputs, outputs, scales, taps, block);
        fourSamples<kAntennas, 16>(inputs, outputs, scales, taps, block);
        fourSamples<kAntennas, 20>(inputs, outputs, scales, taps, block);
        fourSamples<kAntennas, 24>(inputs, outputs, scales, taps, block);
    }
}

//===================================================================================
//===================================================================================
// How strong the early samples of an RTL8822E are, without the constant part of the converters.
class LevelSums
{
public:
    void add(const uint64_t* words, size_t count)
    {
        m_count += static_cast<double>(count);
        for (size_t n = 0; n < count; n++)
        {
            for (size_t part = 0; part < m_sums.size(); part++)
            {
                const auto value = static_cast<int32_t>(static_cast<uint32_t>(words[n]) << (22 - 10 * part)) >> 22;
                m_sums[part] += value;
                m_squares += value * value;
            }
        }
    }

    float level() const
    {
        double power = static_cast<double>(m_squares) / m_count;
        for (const int32_t sum : m_sums)
        {
            power -= sum / m_count * (sum / m_count);
        }
        return static_cast<float>(std::sqrt(std::max(power, 0.0)));
    }

private:
    double m_count = 0.0;
    std::array<int32_t, 2> m_sums = {};
    int64_t m_squares = 0;
};

} // namespace

//===================================================================================
//===================================================================================
// Computes the filters and reserves the memory.
Unfolder::Unfolder()
    : m_samples(8 * (kWords + 2 * kMargin)), m_between(4 * (2 * kWords + 2 * kMargin)), m_bytes(8 * kWords)
{
    static const std::vector<int16_t> s_rate_taps = makeRateTaps();
    m_taps = s_rate_taps;
}

//===================================================================================
//===================================================================================
template <typename Value>
void Unfolder::fillAntenna(const std::array<const Value*, 4>& parts, int centre_mhz, size_t antenna, float& level, std::array<const int16_t*, 4>& inputs, std::array<float, 4>& scales)
{
    std::array<int16_t*, 4> samples;
    for (size_t part = 0; part < 4; part++)
    {
        samples[part] = &m_samples[(4 * antenna + part) * (kWords + 2 * kMargin) + kMargin];
    }
    std::array<Correction, 2> corrections;
    double gain = 1.0;
    level = findCorrections(parts, centre_mhz, corrections, gain);
    for (size_t part = 0; part < 4; part += 2)
    {
        correct(parts[part], parts[part + 1], corrections[part / 2], centre_mhz, samples[part], samples[part + 1]);
    }
    for (size_t part = 0; part < 2; part++)
    {
        int16_t* to = &m_between[(2 * antenna + part) * (2 * kWords + 2 * kMargin) + kMargin];
        fillBetween(samples[part], samples[part + 2], to);
        inputs[2 * antenna + part] = to - kRateBefore;
        scales[2 * antenna + part] = static_cast<float>(1.0 / (std::max(level, 1e-3f) * std::numbers::sqrt2 * gain * kTapScale * kRateScale));
    }
}

//===================================================================================
//===================================================================================
// The bytes of an antenna are the late sample and then the early one, each with the real part first.
void Unfolder::unfold(const uint64_t* words, int centre_mhz, const std::array<std::array<float*, 2>, 2>& out, std::array<float, 2>& levels)
{
    takeApart(words, m_bytes.data());
    std::array<float, 4> scales;
    std::array<const int16_t*, 4> inputs;
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        const int8_t* bytes = &m_bytes[4 * antenna * kWords];
        const std::array<const int8_t*, 4> parts = {bytes + 2 * kWords, bytes + 3 * kWords, bytes, bytes + kWords};
        fillAntenna(parts, centre_mhz, antenna, levels[antenna], inputs, scales);
    }
    changeRate<2>(inputs, {out[0][0], out[0][1], out[1][0], out[1][1]}, scales, m_taps.data());
}

//===================================================================================
//===================================================================================
void Unfolder::unfoldOne(const uint64_t* words, int centre_mhz, const std::array<float*, 2>& out, float& level)
{
    m_values.resize(4 * kWords);
    int16_t* values = m_values.data();
    takeApart(words, values);
    repairLateSamples(values, centre_mhz);
    std::array<float, 4> scales = {};
    std::array<const int16_t*, 4> inputs = {};
    const std::array<const int16_t*, 4> parts = {values, values + kWords, values + 2 * kWords, values + 3 * kWords};
    fillAntenna(parts, centre_mhz, 0, level, inputs, scales);
    changeRate<1>(inputs, {out[0], out[1], nullptr, nullptr}, scales, m_taps.data());
    // Four times as fine as with 8 bits.
    level *= 4.0f;
}

//===================================================================================
//===================================================================================
// Root mean square of the samples, without the constant part of the converters. An eighth of the words will do.
float Unfolder::level(const uint64_t* words, size_t antenna)
{
    // Whole cache lines, an eighth of them: reading the others would take longer than the rest.
    constexpr size_t kLine = 8;
    constexpr size_t kStep = 8 * kLine;
    constexpr double kCount = static_cast<double>(kWords) / 8;
    std::array<int32_t, 4> sums = {};
    int32_t squares = 0;
    for (size_t first = 0; first < kWords; first += kStep)
    {
        const int8_t* values = reinterpret_cast<const int8_t*>(words + first) + 4 * antenna;
        for (size_t n = 0; n < kLine; n++)
        {
            for (size_t part = 0; part < sums.size(); part++)
            {
                const int value = values[8 * n + part];
                sums[part] += value;
                squares += value * value;
            }
        }
    }
    double power = squares / kCount;
    for (const int32_t sum : sums)
    {
        const double mean = sum / kCount;
        power -= mean * mean;
    }
    // Of the four, two make one sample.
    return static_cast<float>(std::sqrt(std::max(power, 0.0) / 2));
}

//===================================================================================
//===================================================================================
// From the early samples alone, which have no wrong values. As in level(), an eighth of the words.
float Unfolder::levelOfOne(const uint64_t* words)
{
    LevelSums sums;
    constexpr size_t kLine = 8;
    for (size_t first = 0; first < kWords; first += 8 * kLine)
    {
        sums.add(words + first, kLine);
    }
    return sums.level();
}

//===================================================================================
//===================================================================================
float Unfolder::levelOfFew(const uint64_t* words, size_t count)
{
    LevelSums sums;
    sums.add(words, count);
    return sums.level();
}

} // namespace gs::avatar
