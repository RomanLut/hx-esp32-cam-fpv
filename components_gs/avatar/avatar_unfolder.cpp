#include "avatar_unfolder.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

#include "avatar_vector.h"

namespace gs::avatar
{

namespace
{

// The two samples of a word are so far apart, in microseconds.
constexpr double kBetween = 6.25e-3;
// Neighbours that the filter takes, of each of the two samples.
constexpr size_t kTaps = 24;
constexpr size_t kBefore = kTaps / 2 - 1;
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
// The filter that makes the samples in the middle between two words out of the early and the late samples around. Least
// squares over the frequencies of the signal, up to 9.45 MHz to each side and 0.1 MHz more, with some noise: that of
// the converters, 40 dB below the signal. What the filter does wrong is 43 dB below the signal on average. Its values
// are real, as the signal's centre is moved to 0 before.
std::array<int16_t, 2 * kTaps> makeTaps()
{
    constexpr size_t kUnknown = 2 * kTaps;
    constexpr int kSteps = 400;
    constexpr double kReach = 9.55;
    constexpr double kNoise = 1e-4;
    std::vector<std::array<double, kUnknown + 1>> rows(kUnknown);
    std::array<double, kUnknown> times;
    for (size_t n = 0; n < kUnknown; n++)
    {
        times[n] = (static_cast<double>(n % kTaps) - static_cast<double>(kBefore)) / 10 + (n < kTaps ? 0.0 : kBetween);
        rows[n][n] = kNoise;
    }
    for (int step = 0; step <= kSteps; step++)
    {
        const double turn = 2.0 * std::numbers::pi * kReach * (2.0 * step / kSteps - 1.0);
        for (size_t a = 0; a < kUnknown; a++)
        {
            for (size_t b = 0; b < kUnknown; b++)
            {
                rows[a][b] += std::cos(turn * (times[a] - times[b])) / (kSteps + 1);
            }
            rows[a][kUnknown] += std::cos(turn * (times[a] - 0.05)) / (kSteps + 1);
        }
    }
    const std::array<double, kUnknown> values = solved<kUnknown>(rows);
    std::array<int16_t, kUnknown> taps;
    std::transform(values.begin(), values.end(), taps.begin(), [](double value) { return fixed(value * kTapScale); });
    return taps;
}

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
inline Shorts pairs16(Shorts a, Shorts b) { return picked<0, 2, 4, 6, 8, 10, 12, 14>(a, b) + picked<1, 3, 5, 7, 9, 11, 13, 15>(a, b); }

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
float findCorrections(const std::array<const int8_t*, 4>& parts, int centre_mhz, std::array<Correction, 2>& corrections, double& gain)
{
    std::array<double, 4> means;
    double real = 0.0;
    double imaginary = 0.0;
    double both = 0.0;
    for (size_t part = 0; part < 4; part += 2)
    {
        std::array<FourInts, 5> sums = {};
        for (size_t n = 0; n < Unfolder::kWords; n += 16)
        {
            Bytes re;
            Bytes im;
            std::memcpy(&re, parts[part] + n, sizeof(re));
            std::memcpy(&im, parts[part + 1] + n, sizeof(im));
            addSum(sums[0], re);
            addSum(sums[1], im);
            addProducts(sums[2], re, re);
            addProducts(sums[3], im, im);
            addProducts(sums[4], re, im);
        }
        constexpr auto kCount = static_cast<double>(Unfolder::kWords);
        means[part] = sumOf(sums[0]) / kCount;
        means[part + 1] = sumOf(sums[1]) / kCount;
        real += sumOf(sums[2]) / kCount - means[part] * means[part];
        imaginary += sumOf(sums[3]) / kCount - means[part + 1] * means[part + 1];
        both += sumOf(sums[4]) / kCount - means[part] * means[part + 1];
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
// Does that. A byte is taken 256 times as large, and a product is divided by 32768.
void correct(const int8_t* real, const int8_t* imaginary, const Correction& correction, int16_t* to_real, int16_t* to_imaginary)
{
    const auto whole = [](double value) { return all16(static_cast<int16_t>(std::lround(std::clamp(value, -32767.0, 32767.0)))); };
    const std::array<Shorts, 2> by_real = {whole(correction.real[0] * 128), whole(correction.real[1] * 128)};
    const std::array<Shorts, 2> by_imaginary = {whole(correction.imaginary[0] * 128), whole(correction.imaginary[1] * 128)};
    const std::array<Shorts, 2> more = {whole(correction.more[0]), whole(correction.more[1])};
    const std::array<int16_t*, 2> to = {to_real, to_imaginary};
    for (size_t n = 0; n < Unfolder::kWords; n += 16)
    {
        Bytes re;
        Bytes im;
        std::memcpy(&re, real + n, sizeof(re));
        std::memcpy(&im, imaginary + n, sizeof(im));
        const std::array<Shorts, 2> wide_re = {wideLow(re), wideHigh(re)};
        const std::array<Shorts, 2> wide_im = {wideLow(im), wideHigh(im)};
        for (size_t out = 0; out < 2; out++)
        {
            for (size_t half = 0; half < 2; half++)
            {
                const Shorts value = addSaturated16(addSaturated16(times16(wide_re[half], by_real[out]), times16(wide_im[half], by_imaginary[out])), more[out]);
                store16(to[out] + n + 8 * half, value);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// In samples 100 ns apart, a signal whose centre is a multiple of 10 MHz above the adapter already is around 0. Turns the
// samples back by what is left with any other whole number of MHz.
void turnBack(int centre_mhz, int16_t* real, int16_t* imaginary)
{
    const int rest = centre_mhz % 10;
    if (rest == 0)
    {
        return;
    }
    // The turns repeat after 10 samples.
    constexpr size_t kRepeat = 10;
    std::array<std::array<int16_t, 8>, kRepeat> cosines;
    std::array<std::array<int16_t, 8>, kRepeat> sines;
    for (size_t n = 0; n < 8 * kRepeat; n++)
    {
        const double angle = -2.0 * std::numbers::pi * rest * static_cast<double>(n % kRepeat) / kRepeat;
        cosines[n / 8][n % 8] = fixed(std::cos(angle));
        sines[n / 8][n % 8] = fixed(std::sin(angle));
    }
    for (size_t n = 0; n < Unfolder::kWords; n += 8)
    {
        const Shorts cosine = load16(cosines[n / 8 % kRepeat].data());
        const Shorts sine = load16(sines[n / 8 % kRepeat].data());
        const Shorts re = load16(real + n);
        const Shorts im = load16(imaginary + n);
        store16(real + n, times16(re, cosine) - times16(im, sine));
        store16(imaginary + n, times16(re, sine) + times16(im, cosine));
    }
}

// Vectors of samples that are computed together: each one that is read serves up to three of them.
constexpr size_t kAtOnce = 4;

//===================================================================================
//===================================================================================
// Adds what the samples `kPlace` behind the first one give to each of the sums.
template <size_t kPlace, size_t... kSums>
inline void addSamples(const int16_t* from, const std::array<Shorts, 3>& taps, std::array<Shorts, kAtOnce>& sums, std::index_sequence<kSums...>)
{
    const Shorts samples = load16(from + kPlace);
    const auto add = [&]<size_t kSum>(std::integral_constant<size_t, kSum>)
    {
        if constexpr (kPlace >= 8 * kSum && kPlace - 8 * kSum < kTaps)
        {
            constexpr size_t kTap = kPlace - 8 * kSum;
            sums[kSum] += timesTap<static_cast<int>(kTap % 8)>(samples, taps[kTap / 8]);
        }
    };
    (add(std::integral_constant<size_t, kSums>()), ...);
}

//===================================================================================
//===================================================================================
// The same for many places.
template <size_t... kPlaces>
inline void addAll(const int16_t* from, const std::array<Shorts, 3>& taps, std::array<Shorts, kAtOnce>& sums, std::index_sequence<kPlaces...>)
{
    (addSamples<kPlaces>(from, taps, sums, std::make_index_sequence<kAtOnce>()), ...);
}

//===================================================================================
//===================================================================================
// The samples at 20 MS/s of a real or an imaginary part: the early ones, and one in the middle behind each.
void fillBetween(const int16_t* early, const int16_t* late, const std::array<int16_t, 2 * kTaps>& all_taps, int16_t* to)
{
    std::array<std::array<Shorts, 3>, 2> taps;
    for (size_t n = 0; n < 6; n++)
    {
        taps[n / 3][n % 3] = load16(&all_taps[8 * n]);
    }
    const Shorts scale = all16(fixed(kTapScale));
    using Places = std::make_index_sequence<kTaps + 8 * (kAtOnce - 1)>;
    for (size_t n = 0; n < Unfolder::kWords; n += 8 * kAtOnce)
    {
        std::array<Shorts, kAtOnce> sums = {};
        addAll(early + n - kBefore, taps[0], sums, Places());
        addAll(late + n - kBefore, taps[1], sums, Places());
        for (size_t part = 0; part < kAtOnce; part++)
        {
            const Shorts known = times16(load16(early + n + 8 * part), scale);
            store16(to + 2 * n + 16 * part, picked<0, 8, 1, 9, 2, 10, 3, 11>(known, sums[part]));
            store16(to + 2 * n + 16 * part + 8, picked<4, 12, 5, 13, 6, 14, 7, 15>(known, sums[part]));
        }
    }
}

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
// The bytes of an antenna are the late sample and then the early one, each with the real part first.
void Unfolder::unfold(const uint64_t* words, int centre_mhz, const std::array<std::array<float*, 2>, 2>& out, std::array<float, 2>& levels)
{
    static const std::array<int16_t, 2 * kTaps> s_taps = makeTaps();
    takeApart(words, m_bytes.data());
    std::array<Four, 4> scales;
    std::array<const int16_t*, 4> inputs;
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        const int8_t* bytes = &m_bytes[4 * antenna * kWords];
        const std::array<const int8_t*, 4> parts = {bytes + 2 * kWords, bytes + 3 * kWords, bytes, bytes + kWords};
        std::array<int16_t*, 4> samples;
        for (size_t part = 0; part < 4; part++)
        {
            samples[part] = &m_samples[(4 * antenna + part) * (kWords + 2 * kMargin) + kMargin];
        }
        std::array<Correction, 2> corrections;
        double gain = 1.0;
        levels[antenna] = findCorrections(parts, centre_mhz, corrections, gain);
        for (size_t part = 0; part < 4; part += 2)
        {
            correct(parts[part], parts[part + 1], corrections[part / 2], samples[part], samples[part + 1]);
            turnBack(centre_mhz, samples[part], samples[part + 1]);
        }
        for (size_t part = 0; part < 2; part++)
        {
            int16_t* to = &m_between[(2 * antenna + part) * (2 * kWords + 2 * kMargin) + kMargin];
            fillBetween(samples[part], samples[part + 2], s_taps, to);
            inputs[2 * antenna + part] = to - kRateBefore;
            scales[2 * antenna + part] = all(static_cast<float>(1.0 / (std::max(levels[antenna], 1e-3f) * std::numbers::sqrt2 * gain * kTapScale * kRateScale)));
        }
    }
    const std::array<float*, 4> outputs = {out[0][0], out[0][1], out[1][0], out[1][1]};
    for (size_t block = 0; block < kOut / kUp; block++)
    {
        for (size_t k = 0; k < kUp; k += 4)
        {
            std::array<std::array<Shorts, 4>, 4> products;
            for (size_t lane = 0; lane < 4; lane++)
            {
                const size_t place = (k + lane) * kDown;
                const size_t at = block * kDown + place / kUp;
                const Shorts taps = load16(&m_taps[place % kUp * kRateTaps]);
                for (size_t part = 0; part < 4; part++)
                {
                    products[part][lane] = times16(load16(inputs[part] + at), taps);
                }
            }
            for (size_t antenna = 0; antenna < 4; antenna += 2)
            {
                const Shorts real = pairs16(pairs16(products[antenna][0], products[antenna][1]), pairs16(products[antenna][2], products[antenna][3]));
                const Shorts imaginary = pairs16(pairs16(products[antenna + 1][0], products[antenna + 1][1]), pairs16(products[antenna + 1][2], products[antenna + 1][3]));
                const Shorts both = pairs16(real, imaginary);
                store(outputs[antenna] + block * kUp + k, floatsLow(both) * scales[antenna]);
                store(outputs[antenna + 1] + block * kUp + k, floatsHigh(both) * scales[antenna + 1]);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Root mean square of the samples, without the constant part of the converters. Every eighth word will do.
float Unfolder::level(const uint64_t* words, size_t antenna)
{
    constexpr size_t kStep = 8;
    constexpr double kCount = static_cast<double>(kWords) / kStep;
    std::array<int32_t, 4> sums = {};
    int32_t squares = 0;
    for (size_t n = 0; n < kWords; n += kStep)
    {
        for (size_t part = 0; part < sums.size(); part++)
        {
            const int value = static_cast<int8_t>(words[n] >> (8 * (part + 4 * antenna)));
            sums[part] += value;
            squares += value * value;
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

} // namespace gs::avatar
