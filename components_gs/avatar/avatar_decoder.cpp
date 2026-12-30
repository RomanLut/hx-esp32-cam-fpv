#include "avatar_decoder.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <cstring>
#include <numbers>
#include <type_traits>
#include <utility>

#include "avatar_vector.h"

namespace gs::avatar
{

namespace
{

using Complex = std::complex<double>;

constexpr float kPi = std::numbers::pi_v<float>;

// 20 MS/s become 22.4 MS/s: 28 samples from each 25.
constexpr int kUp = 28;
constexpr int kDown = 25;
constexpr int kTaps = 16;

// The spectrum is taken so many samples before the end of the prefix, so that an echo or a timing error does not bring
// in the next symbol.
constexpr int kGuard = 16;

constexpr float kLeastRepetition = 0.35f;
// With 8 symbols the pilots of the true place give 0.88 with a strong signal, 0.7 at 6 dB and 0.54 at 2 dB, where nothing
// can be decoded any more. Wrong places give less than half as much as the right one, but for those that
// searchPilots() sorts out.
constexpr float kLeastPilots = 0.5f;
constexpr int kFarthestShift = 18;
// Samples to each side of the place where a symbol is expected to start.
constexpr size_t kNearStart = 64;
// Of the error correction. A piece lacks a third of each code word, some words more of the bits that matter, and often a
// single one of 48 needs so many. With 12 to 25 rounds 9 % more blocks of a weak signal were lost, and reading the block in
// another way took longer than the other rounds.
constexpr int kMostRounds = 50;
// Code words that cannot be corrected, until the rest of them is left to the next way of reading the block. With 4 it took
// longer and got no more blocks through.
constexpr int kMostBadWords = 2;
// A quick way that failed so many times in a row is left out for so many blocks.
constexpr int kMostFailures = 3;
constexpr int kRest = 16;

// The channel is taken as the same over so many carriers to each side.
constexpr int kSmoothReach = 12;
// Pilots that take part in the first estimate of the channel at one of them.
constexpr int kFitPilots = 9;

// Bytes of a record: what two code words hold.
constexpr size_t kRecordSize = 2 * kInfoBits / 8;
constexpr size_t kRecordHeader = 8;
constexpr uint8_t kRecordMark = 0x5a;

// One carrier in eight is enough for the mean size of the bits.
constexpr size_t kMeanStep = 32;
// takeBits() asks for the points so many places ahead. All of them are 170 KB, too much for a cache that four threads share,
// and a processor that works strictly in order (Cortex-A55) stands still until each one has come.
constexpr size_t kPointsAhead = 96;
constexpr size_t kCacheLine = 64;

//===================================================================================
//===================================================================================
// Distance between two neighbouring levels of a constellation is 2 divided by this, for a mean power of 1.
constexpr float levelsPerUnit(int bits)
{
    return bits == 6 ? 6.4807407f : bits == 4 ? 3.1622777f : 1.4142136f;
}

//===================================================================================
//===================================================================================
// The nearest level of a constellation with 2, 4 or 8 levels on each axis.
template <int kBits>
inline Four nearestLevels(Four values)
{
    constexpr float kUnit = levelsPerUnit(kBits);
    constexpr float kHighest = static_cast<float>((1 << (kBits / 2)) - 1);
    const Four step = smaller(larger((values * all(kUnit) + all(kHighest)) * all(0.5f), all(0.0f)), all(kHighest));
    return (all(2.0f) * floatsOf(wholeOf(step + all(0.5f))) - all(kHighest)) * all(1.0f / kUnit);
}

//===================================================================================
//===================================================================================
// Sum of the kSmoothReach values to each side of every value and itself, four at a time. At the ends there are only those
// of one side: zeros are to be given for the others. Keeps only as many values as fit into the cache with everything
// else, so that whole chains of calculations go over the carriers just once.
class SumAround
{
public:
    // The sums come so many calls after their values.
    static constexpr size_t kLate = kSmoothReach / 4;
    // So many calls may come between two of moveOn().
    static constexpr size_t kMostCalls = 60;

    SumAround() { std::fill_n(m_values.begin(), 4 * kOut, 0.0f); }

    // Takes the next four values, with the number of calls since moveOn(). Every sum is the one before it, plus the value
    // that comes in, minus the one that goes out. Four of these differences are added up by two steps, so only one
    // addition in four has to wait for the one before.
    Four next(size_t call, Four values)
    {
        constexpr Four kZero = {};
        store(&m_values[4 * (call + kOut)], values);
        Four steps = values - load(&m_values[4 * call + 3]);
        steps += picked<0, 4, 5, 6>(kZero, steps);
        steps += picked<0, 1, 4, 5>(kZero, steps);
        const Four sums = m_last + steps;
        m_last = picked<3, 3, 3, 3>(sums, sums);
        return sums;
    }

    void moveOn(size_t calls) { std::copy_n(&m_values[4 * calls], 4 * kOut, m_values.begin()); }

private:
    static_assert(kSmoothReach % 4 == 0);
    static constexpr size_t kOut = 2 * kLate + 1;
    alignas(16) std::array<float, 4 * (kOut + kMostCalls)> m_values;
    Four m_last = {};
};

//===================================================================================
//===================================================================================
// Calls `run(at, d, count)` for the runs of carriers with data between the pilots: at which carrier each begins, and which
// value of the data that is. Each has 8 carriers, that around the middle up to 16, the first and the last one less; the
// others behind it are to be overwritten by the next one.
template <typename Run>
inline void forRunsOfData(const Row& row, Run run)
{
    constexpr std::integral_constant<size_t, 8> kUsual;
    size_t middle = kPilots / 2;
    while (row.pilots[middle] >= kCarriers / 2)
    {
        middle--;
    }
    run(size_t{0}, size_t{0}, kUsual);
    for (size_t k = 0; k < kPilots; k++)
    {
        const size_t at = row.pilots[k] + size_t{1};
        k == middle ? run(at, at - k - 1, std::integral_constant<size_t, kSpare>()) : run(at, at - k - 1, kUsual);
    }
}

//===================================================================================
//===================================================================================
// Copies `count` values, a multiple of four. A memcpy() of 64 bytes is a call on 32-bit ARM.
template <typename Count>
inline void copyRun(const float* from, float* to, Count count)
{
    static_assert(count % 4 == 0);
    for (size_t n = 0; n < count; n += 4)
    {
        store(to + n, load(from + n));
    }
}

//===================================================================================
//===================================================================================
// Leaves the pilots out.
inline void takeData(const Row& row, const CarrierValues& from, DataValues& to)
{
    forRunsOfData(row, [&](size_t at, size_t d, auto count) { copyRun(&from[at], &to[d], count); });
}

//===================================================================================
//===================================================================================
// The other way round. The places of the pilots get no useful values.
inline void putData(const Row& row, const DataValues& from, PaddedValues& to)
{
    forRunsOfData(row, [&](size_t at, size_t d, auto count) { copyRun(&from[d], &to[at], count); });
    to.clearEnd();
}

//===================================================================================
//===================================================================================
// Weights of a parabola through kFitPilots values: the value at the place `at` of them.
std::array<float, kFitPilots> parabolaWeights(int at)
{
    // Least squares, solved for the three coefficients by elimination.
    double matrix[3][3] = {};
    for (int k = 0; k < kFitPilots; k++)
    {
        const double x = k - at;
        const double powers[3] = {1.0, x, x * x};
        for (int a = 0; a < 3; a++)
        {
            for (int b = 0; b < 3; b++)
            {
                matrix[a][b] += powers[a] * powers[b];
            }
        }
    }
    double unit[3] = {1.0, 0.0, 0.0};
    for (int c = 0; c < 3; c++)
    {
        for (int r = 0; r < 3; r++)
        {
            if (r == c)
            {
                continue;
            }
            const double factor = matrix[r][c] / matrix[c][c];
            for (int k = 0; k < 3; k++)
            {
                matrix[r][k] -= factor * matrix[c][k];
            }
            unit[r] -= factor * unit[c];
        }
    }
    std::array<float, kFitPilots> weights = {};
    for (int k = 0; k < kFitPilots; k++)
    {
        const double x = k - at;
        weights[static_cast<size_t>(k)] =
            static_cast<float>(unit[0] / matrix[0][0] + unit[1] / matrix[1][1] * x + unit[2] / matrix[2][2] * x * x);
    }
    return weights;
}

//===================================================================================
//===================================================================================
// The weights for all places.
const std::array<std::array<float, kFitPilots>, kFitPilots>& allParabolaWeights()
{
    static const auto s_weights = []
    {
        std::array<std::array<float, kFitPilots>, kFitPilots> all;
        for (int at = 0; at < kFitPilots; at++)
        {
            all[static_cast<size_t>(at)] = parabolaWeights(at);
        }
        return all;
    }();
    return s_weights;
}

//===================================================================================
//===================================================================================
// Modified Bessel function of the first kind, for the window of the resampler.
double bessel(double x)
{
    double sum = 1.0;
    double term = 1.0;
    for (int k = 1; k < 30; k++)
    {
        term *= x * x / (4.0 * k * k);
        sum += term;
    }
    return sum;
}

//===================================================================================
//===================================================================================
// The filter of the resampler, one set of taps for each place between two input samples. The signal reaches 9.45 MHz to
// each side. With the higher rate, only what is beyond 22.4 - 9.45 = 12.95 MHz could land on it. So the filter may take
// from one to the other to close, and few taps do: what is left there is 45 dB down, and the best signals have 30 dB.
std::vector<float> resamplerTaps()
{
    constexpr double kShape = 4.0;
    constexpr double kCutoff = 1.12;
    std::vector<float> taps(static_cast<size_t>(kUp) * kTaps);
    for (int phase = 0; phase < kUp; phase++)
    {
        double sum = 0.0;
        std::array<double, kTaps> values = {};
        for (int k = 0; k < kTaps; k++)
        {
            const double x = k - (kTaps / 2 - 1) - static_cast<double>(phase) / kUp;
            const double inside = 1.0 - x * x / (kTaps * kTaps / 4.0);
            const double turns = std::numbers::pi * kCutoff * x;
            const double sinc = x == 0.0 ? 1.0 : std::sin(turns) / turns;
            values[static_cast<size_t>(k)] = inside > 0.0 ? sinc * bessel(kShape * std::sqrt(inside)) : 0.0;
            sum += values[static_cast<size_t>(k)];
        }
        for (int k = 0; k < kTaps; k++)
        {
            taps[static_cast<size_t>(phase * kTaps + k)] = static_cast<float>(values[static_cast<size_t>(k)] / sum);
        }
    }
    return taps;
}

//===================================================================================
//===================================================================================
// Place of a carrier in the spectrum of a Symbol.
constexpr int kMiddle = kFftSize / 2;

//===================================================================================
//===================================================================================
// For each half of a symbol's pilots, whether neighbours have the same sign (1) or not (-1).
constexpr size_t kHalfPilots = kPilots / 2;
using PilotSteps = std::array<std::array<float, kHalfPilots>, 2>;
const PilotSteps& pilotSteps(Layout layout, int symbol)
{
    static const auto s_steps = []
    {
        std::array<std::array<PilotSteps, kBurstSymbols>, 2> steps = {};
        for (const Layout which : {Layout::OneAntenna, Layout::TwoAntennas})
        {
            for (int row = 0; row < kBurstSymbols; row++)
            {
                const Row& known = rowOf(which, row);
                for (size_t k = 0; k + 2 < kPilots; k++)
                {
                    steps[static_cast<size_t>(which)][static_cast<size_t>(row)][k % 2][k / 2] = known.pilot_signs[k] * known.pilot_signs[k + 2];
                }
            }
        }
        return steps;
    }();
    return s_steps[static_cast<size_t>(layout)][static_cast<size_t>(symbol)];
}

//===================================================================================
//===================================================================================
// Places of a symbol's pilots in the spectrum, from the first carrier on.
const std::array<uint16_t, kPilots>& pilotPlaces(Layout layout, int symbol)
{
    using Places = std::array<uint16_t, kPilots>;
    static const auto s_places = []
    {
        std::array<std::array<Places, kBurstSymbols>, 2> places;
        for (const Layout which : {Layout::OneAntenna, Layout::TwoAntennas})
        {
            for (int row = 0; row < kBurstSymbols; row++)
            {
                const Row& known = rowOf(which, row);
                std::transform(known.pilots.begin(), known.pilots.end(), places[static_cast<size_t>(which)][static_cast<size_t>(row)].begin(),
                               [](uint16_t pilot) { return static_cast<uint16_t>(carrierNumber(pilot) + kCarriers / 2); });
            }
        }
        return places;
    }();
    return s_places[static_cast<size_t>(layout)][static_cast<size_t>(symbol)];
}

} // namespace

//===================================================================================
//===================================================================================
// Computes the filter.
RecordingDecoder::RecordingDecoder(int offset_mhz)
    : m_offset_mhz(offset_mhz), m_taps(resamplerTaps()), m_half(HalfReader::make())
{
    if (m_half != nullptr)
    {
        m_half_points.resize(kBlockSymbols);
    }
}

//===================================================================================
//===================================================================================
// Which bits of the code words the lines of m_quantized have. The groups of bits of the n-th word lie
// kCodeBits / bits_per_carrier * n groups behind those of the first one, going round at the end.
const std::vector<RecordingDecoder::LinePlace>& RecordingDecoder::placesOf(int bits_per_carrier)
{
    std::vector<LinePlace>& places = m_places[static_cast<size_t>(bits_per_carrier / 2 - 1)];
    if (places.empty())
    {
        const int groups_of_word = kCodeBits / bits_per_carrier;
        places.resize(kCodeBits);
        for (int i = 0; i < kCodeBits; i++)
        {
            const int place = placeOnAir(i, bits_per_carrier);
            const int carrier = place / bits_per_carrier % kDataCarriers;
            // Both demappers write groups of 16 carriers in reverse group order, keeping the lanes in
            // their original order. Complement the low four index bits here once instead of shuffling every vector.
            static_assert(kDataCarriers % 16 == 0 && kCodeBits / 2 % 16 == 0 && kCodeBits / 4 % 16 == 0 && kCodeBits / 6 % 16 == 0);
            const int group = place / (kDataCarriers * bits_per_carrier) * kDataCarriers + ((kDataCarriers - 1 - carrier) ^ 15);
            const int line = place % bits_per_carrier * groups_of_word + group % groups_of_word;
            const auto bit = static_cast<size_t>(bitOfWord(i));
            places[static_cast<size_t>(line)] = {static_cast<uint16_t>(bit), static_cast<uint16_t>(FillingDecoder::placeOf(bit)), static_cast<uint16_t>(group / groups_of_word)};
        }
    }
    return places;
}

//===================================================================================
//===================================================================================
// Takes the samples apart, moves the signal's centre to 0 and changes the rate.
void RecordingDecoder::resample(const uint64_t* samples, size_t count, std::array<float, 2>& levels)
{
    // Whole turns of the mixer: 20 samples for each MHz.
    constexpr int kMixer = 20;
    alignas(16) std::array<float, kMixer> turn_re = {};
    alignas(16) std::array<float, kMixer> turn_im = {};
    for (int n = 0; n < kMixer; n++)
    {
        const double angle = -2.0 * std::numbers::pi * ((m_offset_mhz % kMixer + kMixer) * n % kMixer) / kMixer;
        turn_re[static_cast<size_t>(n)] = static_cast<float>(std::cos(angle));
        turn_im[static_cast<size_t>(n)] = static_cast<float>(std::sin(angle));
    }

    const size_t groups = count / (kDown * 4);
    count = groups * kDown * 4;
    const size_t out_count = groups * kUp * 4;
    constexpr size_t kBefore = kTaps / 2 - 1;
    for (std::vector<float>& input : m_input)
    {
        input.assign(count + kTaps, 0.0f);
    }
    float* __restrict a_re = m_input[0].data() + kBefore;
    float* __restrict a_im = m_input[1].data() + kBefore;
    float* __restrict b_re = m_input[2].data() + kBefore;
    float* __restrict b_im = m_input[3].data() + kBefore;
    std::array<FourInts, 4> sums = {};
    for (size_t n = 0; n < count; n += 4)
    {
        const std::array<FourInts, 4> values = samplesAt(samples + n);
        sums[0] += values[0];
        sums[1] += values[1];
        sums[2] += values[2];
        sums[3] += values[3];
        store(a_re + n, floatsOf(values[0]));
        store(a_im + n, floatsOf(values[1]));
        store(b_re + n, floatsOf(values[2]));
        store(b_im + n, floatsOf(values[3]));
    }
    const auto meanOf = [count](FourInts sum) { return static_cast<float>(sum[0] + sum[1] + sum[2] + sum[3]) / static_cast<float>(count); };
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        float* __restrict re = m_input[2 * antenna].data() + kBefore;
        float* __restrict im = m_input[2 * antenna + 1].data() + kBefore;
        const Four mean_re = all(meanOf(sums[2 * antenna]));
        const Four mean_im = all(meanOf(sums[2 * antenna + 1]));
        Four power = {};
        for (size_t n = 0; n < count; n += kMixer)
        {
            for (size_t k = 0; k < kMixer; k += 4)
            {
                const Four r = load(re + n + k) - mean_re;
                const Four i = load(im + n + k) - mean_im;
                const Four t_re = load(&turn_re[k]);
                const Four t_im = load(&turn_im[k]);
                power += r * r + i * i;
                store(re + n + k, r * t_re - i * t_im);
                store(im + n + k, r * t_im + i * t_re);
            }
        }
        levels[antenna] = std::sqrt(sumOf(power) / static_cast<float>(count));
        m_re[antenna].resize(out_count);
        m_im[antenna].resize(out_count);
    }
    const float scale_a = 1.0f / std::max(levels[0], 1e-6f);
    const float scale_b = 1.0f / std::max(levels[1], 1e-6f);
    const Four scales = {scale_a, scale_a, scale_b, scale_b};
    const std::array<const float*, 4> inputs = {m_input[0].data(), m_input[1].data(), m_input[2].data(), m_input[3].data()};
    const std::array<float*, 4> outputs = {m_re[0].data(), m_im[0].data(), m_re[1].data(), m_im[1].data()};
    const float* const all_taps = m_taps.data();
    for (size_t block = 0; block < out_count / kUp; block++)
    {
        for (size_t k = 0; k < kUp; k += 4)
        {
            std::array<Four, 4> results;
            for (size_t lane = 0; lane < results.size(); lane++)
            {
                const size_t place = (k + lane) * kDown;
                const size_t at = block * kDown + place / kUp;
                const float* taps = all_taps + place % kUp * kTaps;
                std::array<Four, 4> parts = {};
                for (size_t t = 0; t < kTaps; t += 4)
                {
                    const Four tap = load(taps + t);
                    parts[0] += tap * load(inputs[0] + at + t);
                    parts[1] += tap * load(inputs[1] + at + t);
                    parts[2] += tap * load(inputs[2] + at + t);
                    parts[3] += tap * load(inputs[3] + at + t);
                }
                results[lane] = sumsOf(parts[0], parts[1], parts[2], parts[3]) * scales;
            }
            transpose(results[0], results[1], results[2], results[3]);
            for (size_t part = 0; part < results.size(); part++)
            {
                store(outputs[part] + block * kUp + k, results[part]);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// The prefix of a symbol is a copy of its end. The place where that fits best over all symbols is their start, and the
// angle between the two tells how much the signal is off. When that place is known, it is enough to look around it.
float RecordingDecoder::findSymbols(std::optional<size_t> expected, size_t& start, double& offset) const
{
    const size_t count = m_count;
    if (count < 4 * kSymbolSize)
    {
        return 0.0f;
    }
    // Everything folded to the length of a symbol. A whole number of symbols, or some places would count more.
    const size_t symbols = (count - kFftSize) / kSymbolSize;
    std::vector<float> same_re(kSymbolSize);
    std::vector<float> same_im(kSymbolSize);
    std::vector<float> power(kSymbolSize);
    // The places to try, and those that are needed for it. They may go on at the start of the symbol.
    const size_t first_place = expected ? (*expected + kSymbolSize - kNearStart) / 4 * 4 % kSymbolSize : 0;
    const size_t places = expected ? 2 * kNearStart : kSymbolSize;
    const size_t end = first_place + (expected ? places + kPrefix : kSymbolSize);
    const std::array<std::pair<size_t, size_t>, 2> parts = {{{first_place, std::min(end, size_t{kSymbolSize})}, {0, std::max(end, size_t{kSymbolSize}) - kSymbolSize}}};
    const auto add = [&](const auto& all_re, const auto& all_im, float scale)
    {
        const Four scales = all(scale);
        for (size_t s = 0; s < symbols; s++)
        {
            const auto* __restrict re = &all_re[s * kSymbolSize];
            const auto* __restrict im = &all_im[s * kSymbolSize];
            for (const auto& [from, until] : parts)
            {
                for (size_t n = from; n < until; n += 4)
                {
                    if (n % 16 == 0)
                    {
                        // The same place of the next symbol, too far away for the processor to know.
                        __builtin_prefetch(re + n + kSymbolSize);
                        __builtin_prefetch(im + n + kSymbolSize);
                        __builtin_prefetch(re + n + kSymbolSize + kFftSize);
                        __builtin_prefetch(im + n + kSymbolSize + kFftSize);
                    }
                    const Four r = loadScaled(re + n, scales);
                    const Four i = loadScaled(im + n, scales);
                    const Four late_r = loadScaled(re + n + kFftSize, scales);
                    const Four late_i = loadScaled(im + n + kFftSize, scales);
                    store(&same_re[n], load(&same_re[n]) + r * late_r + i * late_i);
                    store(&same_im[n], load(&same_im[n]) + r * late_i - i * late_r);
                    store(&power[n], load(&power[n]) + all(0.5f) * (r * r + i * i + late_r * late_r + late_i * late_i));
                }
            }
        }
    };
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        m_is_piece ? add(m_piece_re[antenna], m_piece_im[antenna], m_piece_scales[antenna]) : add(m_re[antenna], m_im[antenna], 1.0f);
    }
    double sum_re = 0.0;
    double sum_im = 0.0;
    double sum_power = 1e-9;
    const auto inside = [](size_t n) { return n < kSymbolSize ? n : n - kSymbolSize; };
    for (size_t k = 0; k < kPrefix; k++)
    {
        const size_t n = inside(first_place + k);
        sum_re += same_re[n];
        sum_im += same_im[n];
        sum_power += power[n];
    }
    // Squares are compared, and nothing is divided.
    double best_same = -1.0;
    double best_power = 1.0;
    for (size_t place = 0; place < places; place++)
    {
        const size_t n = inside(first_place + place);
        const double same = sum_re * sum_re + sum_im * sum_im;
        if (same * best_power > best_same * (sum_power * sum_power))
        {
            best_same = same;
            best_power = sum_power * sum_power;
            start = n;
            offset = std::atan2(sum_im, sum_re) / (2.0 * std::numbers::pi);
        }
        const size_t next = inside(n + kPrefix);
        sum_re += same_re[next] - same_re[n];
        sum_im += same_im[next] - same_im[n];
        sum_power += power[next] - power[n];
    }
    return static_cast<float>(std::sqrt(best_same / best_power));
}

//===================================================================================
//===================================================================================
// Finds the symbols that are there as a whole.
void RecordingDecoder::placeSymbols(size_t start)
{
    const int count = static_cast<int>(m_count);
    m_symbol_count = 0;
    int first = 0;
    for (int number = -1; number * kSymbolSize < count; number++)
    {
        const int begins = static_cast<int>(start) + number * kSymbolSize;
        // Anywhere inside the prefix will do. Near the ends of the recording there may be less than all of it.
        const int from = std::max(std::min(begins + kPrefix - kGuard, count - kFftSize), 0);
        if (from < begins + kGuard || from > begins + kPrefix)
        {
            continue;
        }
        if (m_symbol_count == 0)
        {
            first = number;
            m_first_start = begins;
        }
        m_symbols.resize(std::max(m_symbols.size(), m_symbol_count + 1));
        SymbolPlace& place = m_symbols[m_symbol_count++].place;
        place.number = number - first;
        place.early = begins + kPrefix - from;
        place.from = static_cast<size_t>(from);
    }
}

//===================================================================================
//===================================================================================
// The spectrum of one symbol, without the part of the offset that SymbolFft::setOffset() was told.
void RecordingDecoder::transformSymbol(const SymbolPlace& place, Symbol& symbol)
{
    static_assert(kFftSize == SymbolFft::kSize);
    symbol.place = place;
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        symbol.re[antenna].resize(kFftSize);
        symbol.im[antenna].resize(kFftSize);
        float* const to_re = symbol.re[antenna].data();
        float* const to_im = symbol.im[antenna].data();
        if (m_is_piece)
        {
            m_fft.transform(&m_piece_re[antenna][place.from], &m_piece_im[antenna][place.from], m_piece_scales[antenna], to_re, to_im);
            continue;
        }
        m_fft.transform(&m_re[antenna][place.from], &m_im[antenna][place.from], to_re, to_im);
    }
}

//===================================================================================
//===================================================================================
void RecordingDecoder::transformSymbols()
{
    for (size_t s = 0; s < m_symbol_count; s++)
    {
        transformSymbol(m_symbols[s].place, m_symbols[s]);
    }
}

//===================================================================================
//===================================================================================
void RecordingDecoder::takePilots(const Symbol& symbol, Layout layout, int burst_symbol, int shift, Pilots& pilots) const
{
    const std::array<uint16_t, kPilots>& places = pilotPlaces(layout, burst_symbol);
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        const float* from_re = &symbol.re[antenna][static_cast<size_t>(shift + kMiddle - kCarriers / 2)];
        const float* from_im = &symbol.im[antenna][static_cast<size_t>(shift + kMiddle - kCarriers / 2)];
        for (size_t k = 0; k < kPilots; k++)
        {
            pilots.re[antenna][k] = from_re[places[k]];
            pilots.im[antenna][k] = from_im[places[k]];
        }
    }
}

//===================================================================================
//===================================================================================
// How the received pilots turn from each one to the next.
void RecordingDecoder::measureTurns(const Pilots& pilots, Turns& turns) const
{
    turns.power = {1e-9f, 1e-9f};
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        for (size_t half = 0; half < 2; half++)
        {
            // One more, for the neighbour of the last one.
            alignas(16) std::array<float, kHalfPilots + 4> re = {};
            alignas(16) std::array<float, kHalfPilots + 4> im = {};
            for (size_t k = 0; k < kHalfPilots; k++)
            {
                re[k] = pilots.re[antenna][2 * k + half];
                im[k] = pilots.im[antenna][2 * k + half];
            }
            Four power = {};
            for (size_t k = 0; k < kHalfPilots; k += 4)
            {
                const Four r = load(&re[k]);
                const Four i = load(&im[k]);
                const Four next_r = load(&re[k + 1]);
                const Four next_i = load(&im[k + 1]);
                power += r * r + i * i;
                store(&turns.re[half][antenna][k], next_r * r + next_i * i);
                store(&turns.im[half][antenna][k], next_i * r - next_r * i);
            }
            turns.power[half] += sumOf(power);
        }
    }
}

//===================================================================================
//===================================================================================
// The same for the pilots of a spectrum, if they are where `burst_symbol` has them.
void RecordingDecoder::measureTurns(const Symbol& symbol, Layout layout, int burst_symbol, int shift, Turns& turns) const
{
    Pilots pilots;
    takePilots(symbol, layout, burst_symbol, shift, pilots);
    measureTurns(pilots, turns);
}

//===================================================================================
//===================================================================================
// How much of the power of one half of the pilots turns like that of a symbol of the burst.
float RecordingDecoder::sameOf(const Turns& turns, Layout layout, int burst_symbol, size_t half) const
{
    const std::array<float, kHalfPilots>& steps = pilotSteps(layout, burst_symbol)[half];
    float same = 0.0f;
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        std::array<Four, 2> sum_re = {};
        std::array<Four, 2> sum_im = {};
        const float* turns_re = turns.re[half][antenna].data();
        const float* turns_im = turns.im[half][antenna].data();
        for (size_t k = 0; k < kHalfPilots; k += 8)
        {
            for (size_t part = 0; part < 2; part++)
            {
                const Four step = load(&steps[k + 4 * part]);
                sum_re[part] += step * load(turns_re + k + 4 * part);
                sum_im[part] += step * load(turns_im + k + 4 * part);
            }
        }
        const float same_re = sumOf(sum_re[0] + sum_re[1]);
        const float same_im = sumOf(sum_im[0] + sum_im[1]);
        same += std::sqrt(same_re * same_re + same_im * same_im);
    }
    return same;
}

//===================================================================================
//===================================================================================
// How well the pilots match those of a symbol of the burst, 0 to 1. Each half of them by itself: only one is sent by a
// transmitter with one antenna, the other is noise.
float RecordingDecoder::fitOf(const Turns& turns, Layout layout, int burst_symbol) const
{
    const size_t half = turns.power[1] > turns.power[0] ? 1 : 0;
    return sameOf(turns, layout, burst_symbol, half) / turns.power[half];
}

//===================================================================================
//===================================================================================
// Adds one symbol.
void RecordingDecoder::addHalves(const Turns& turns, Layout layout, int burst_symbol, Halves& halves) const
{
    for (size_t half = 0; half < 2; half++)
    {
        halves.same[half] += sameOf(turns, layout, burst_symbol, half);
        halves.power[half] += turns.power[half];
    }
}

//===================================================================================
//===================================================================================
// Whether each half of the pilots comes from an antenna. The weaker one has to look like pilots, not like noise, and must
// not be so weak that it is only what leaks over from the other one and does no harm.
bool RecordingDecoder::areBothSent(const Halves& halves)
{
    constexpr float kLeastFit = 0.4f;
    constexpr float kLeastPart = 0.01f;
    const size_t weaker = halves.same[1] < halves.same[0] ? 1 : 0;
    return halves.same[weaker] > kLeastFit * halves.power[weaker] && halves.same[weaker] > kLeastPart * halves.same[1 - weaker];
}

//===================================================================================
//===================================================================================
// The mean of all symbols. Few of them fit by chance more easily than many.
float RecordingDecoder::pilotQuality(float sum, int symbols)
{
    return symbols >= kLeastSymbols ? sum / static_cast<float>(symbols + 1) : 0.0f;
}

//===================================================================================
//===================================================================================
// Compares the pilots of all symbols with what each symbol of a burst has. Only neighbours of the same half of the
// pilots are compared with each other, so neither the channel nor a second antenna that is silent matters. `expected` is
// the symbol of the burst that the first received one should be; the others are not tried then.
RecordingDecoder::Match RecordingDecoder::findPilots(Layout layout, int shift, std::optional<int> expected) const
{
    // There are only three sets of places for the pilots, so all symbols of a burst can be compared with the same turns.
    constexpr size_t kPlaces = 9;
    std::vector<std::array<float, kBurstSymbols>> fits(m_symbol_count);
    for (size_t s = 0; s < m_symbol_count; s++)
    {
        const Symbol& symbol = m_symbols[s];
        std::array<Turns, kPlaces> all_turns;
        std::array<bool, kPlaces> are_known = {};
        const int from = expected ? std::clamp(*expected + symbol.place.number, 0, kBurstSymbols - 1) : 0;
        const int until = expected ? from + 1 : kBurstSymbols;
        for (int burst_symbol = from; burst_symbol < until; burst_symbol++)
        {
            const size_t places = rowOf(layout, burst_symbol).pilots[0];
            if (!std::exchange(are_known[places], true))
            {
                measureTurns(symbol, layout, burst_symbol, shift, all_turns[places]);
            }
            fits[s][static_cast<size_t>(burst_symbol)] = fitOf(all_turns[places], layout, burst_symbol);
        }
    }
    Match best;
    best.layout = layout;
    best.shift = shift;
    const int last = m_symbols[m_symbol_count - 1].place.number;
    for (int first = kLeastSymbols - 1 - last; first <= kBurstSymbols - kLeastSymbols; first++)
    {
        float sum = 0.0f;
        int inside = 0;
        for (size_t s = 0; s < m_symbol_count; s++)
        {
            const int row = first + m_symbols[s].place.number;
            if (row >= 0 && row < kBurstSymbols)
            {
                sum += fits[s][static_cast<size_t>(row)];
                inside++;
            }
        }
        const float quality = pilotQuality(sum, inside);
        if (quality > best.quality)
        {
            best.quality = quality;
            best.symbol = first;
        }
    }
    return best;
}

//===================================================================================
//===================================================================================
// The pilots with a known offset. Another decoder may have found that, and then this one does not know the layout yet: it
// takes the one that fits better, until a block shows that it is right.
RecordingDecoder::Match RecordingDecoder::findKnownPilots(int shift, std::optional<int> expected) const
{
    const Match match = findPilots(m_last_layout, shift, expected);
    if (m_layout_proven)
    {
        return match;
    }
    const Match other = findPilots(m_last_layout == Layout::TwoAntennas ? Layout::OneAntenna : Layout::TwoAntennas, shift, expected);
    return other.quality > match.quality ? other : match;
}

//===================================================================================
//===================================================================================
// Tries all layouts and offsets. The pilots repeat: six carriers lower and 26 symbols earlier, for example, they are the
// same. Of those that fit about as well as the best, the right one is where the carriers hold the most power, as the
// others reach beyond the edge of the signal.
RecordingDecoder::Match RecordingDecoder::searchPilots() const
{
    std::vector<Match> matches;
    float best = 0.0f;
    for (const Layout layout : {Layout::TwoAntennas, Layout::OneAntenna})
    {
        for (int shift = -kFarthestShift; shift <= kFarthestShift; shift++)
        {
            matches.push_back(findPilots(layout, shift));
            best = std::max(best, matches.back().quality);
        }
    }
    const auto powerAt = [this](int shift)
    {
        float power = 0.0f;
        for (size_t s = 0; s < m_symbol_count; s++)
        {
            for (size_t antenna = 0; antenna < m_antennas; antenna++)
            {
                const float* re = &m_symbols[s].re[antenna][static_cast<size_t>(shift + kMiddle - kCarriers / 2)];
                const float* im = &m_symbols[s].im[antenna][static_cast<size_t>(shift + kMiddle - kCarriers / 2)];
                Four sum = {};
                for (size_t n = 0; n < kCarriers; n += 4)
                {
                    const Four r = load(re + n);
                    const Four i = load(im + n);
                    sum += r * r + i * i;
                }
                power += sumOf(sum) + re[kCarriers] * re[kCarriers] + im[kCarriers] * im[kCarriers];
            }
        }
        return power;
    };
    constexpr float kAboutAsWell = 0.85f;
    Match right;
    float most = -1.0f;
    for (const Match& match : matches)
    {
        if (match.quality < kAboutAsWell * best)
        {
            continue;
        }
        const float power = powerAt(match.shift);
        // Both layouts can fit at the same place.
        if (power > most || (match.shift == right.shift && match.quality > right.quality))
        {
            most = power;
            right = match;
        }
    }
    return right;
}

//===================================================================================
//===================================================================================
// The carriers of a symbol at one antenna, turned back by `slope` for each carrier.
void RecordingDecoder::takeCarriers(const Symbol& symbol, size_t antenna, int shift, float slope, Carriers& to) const
{
    // The first ones of each half come from each other by one carrier, all others by eight.
    const std::complex<float> one = std::polar(1.0f, slope);
    const std::complex<float> two = one * one;
    const std::complex<float> four = two * two;
    const std::complex<float> eight = four * four;
    const Four step_re = all(eight.real());
    const Four step_im = all(eight.imag());
    for (size_t half = 0; half < 2; half++)
    {
        const size_t begin = half * kCarriers / 2;
        const int first = carrierNumber(static_cast<int>(begin));
        std::array<Four, 2> turn_re;
        std::array<Four, 2> turn_im;
        std::complex<float> turn = std::polar(1.0f, slope * static_cast<float>(first));
        for (size_t k = 0; k < 8; k++)
        {
            turn_re[k / 4][k % 4] = turn.real();
            turn_im[k / 4][k % 4] = turn.imag();
            turn *= one;
        }
        const float* __restrict from_re = &symbol.re[antenna][static_cast<size_t>(first + shift + kMiddle)];
        const float* __restrict from_im = &symbol.im[antenna][static_cast<size_t>(first + shift + kMiddle)];
        float* __restrict to_re = &to.re[begin];
        float* __restrict to_im = &to.im[begin];
        for (size_t n = 0; n < kCarriers / 2; n += 8)
        {
            for (size_t part = 0; part < 2; part++)
            {
                const size_t at = n + 4 * part;
                const Four r = load(from_re + at);
                const Four i = load(from_im + at);
                const Four t_re = turn_re[part];
                const Four t_im = turn_im[part];
                store(to_re + at, r * t_re - i * t_im);
                store(to_im + at, r * t_im + i * t_re);
                turn_re[part] = t_re * step_re - t_im * step_im;
                turn_im[part] = t_re * step_im + t_im * step_re;
            }
        }
    }
}

namespace
{

//===================================================================================
//===================================================================================
// Straight lines between the values at the pilots, and the last value beyond them. Real and imaginary parts at once.
void drawLines(const Row& row, const std::array<std::array<float, kPilots>, 2>& values, size_t first_pilot, size_t pilot_step, std::array<CarrierValues, 2>& to)
{
    // The places have one for carrier 0, which is not in use and does not get a value: `to` goes on with the next one.
    constexpr size_t kHalf = kCarriers / 2;
    const size_t count = kPilots / pilot_step;
    const auto placeOf = [&](size_t k) { return static_cast<size_t>(carrierNumber(row.pilots[first_pilot + k * pilot_step]) + kCarriers / 2); };
    const size_t first = placeOf(0);
    const size_t last = placeOf(count - 1);
    // All pilots have this distance but for the two around the middle.
    const size_t usual_width = placeOf(1) - first;
    const float usual_part = 1.0f / static_cast<float>(usual_width);
    for (size_t part = 0; part < 2; part++)
    {
        std::fill_n(to[part].begin(), first, values[part][0]);
    }
    size_t from = first;
    for (size_t k = 0; k + 1 < count; k++)
    {
        const size_t until = placeOf(k + 1);
        const size_t width = until - from;
        const float a_part = width == usual_width ? usual_part : 1.0f / static_cast<float>(width);
        for (size_t part = 0; part < 2; part++)
        {
            const float value = values[part][k];
            const float step = (values[part][k + 1] - value) * a_part;
            Four points = all(value) + all(step) * Four{0.0f, 1.0f, 2.0f, 3.0f};
            const Four steps = all(4.0f * step);
            // The one line across carrier 0 is drawn aside.
            std::array<float, 64> across;
            const bool is_across = from < kHalf && until > kHalf;
            float* const line = is_across ? across.data() : to[part].data() + (from < kHalf ? from : from - 1);
            for (size_t n = 0; n < width; n += 4)
            {
                store(line + n, points);
                points += steps;
            }
            if (is_across)
            {
                std::copy_n(across.begin(), kHalf - from, to[part].begin() + static_cast<ptrdiff_t>(from));
                std::copy_n(across.begin() + static_cast<ptrdiff_t>(kHalf + 1 - from), until - kHalf - 1, to[part].begin() + kHalf);
            }
        }
        from = until;
    }
    for (size_t part = 0; part < 2; part++)
    {
        // The lines may have written behind the last pilot.
        std::fill_n(to[part].begin() + static_cast<ptrdiff_t>(last - 1), kCarriers + 1 - last, values[part][count - 1]);
    }
}

//===================================================================================
//===================================================================================
// Calls `run` with the bits of an axis as a constant.
template <typename Run>
void withBits(int bits_per_carrier, Run run)
{
    bits_per_carrier == 6 ? run(std::integral_constant<int, 6>()) : bits_per_carrier == 4 ? run(std::integral_constant<int, 4>()) : run(std::integral_constant<int, 2>());
}

//===================================================================================
//===================================================================================
// Calls `run(n, call)` with n = 0, 4, 8 and so on for the carriers and `behind` steps more, in pieces that are short
// enough for all the `sums`.
template <size_t kCount, typename Run>
inline void forCarriers(size_t behind, std::initializer_list<SumAround*> sums, Run run)
{
    const size_t steps = kCount / 4 + behind;
    for (size_t done = 0; done < steps;)
    {
        const size_t calls = std::min(steps - done, SumAround::kMostCalls);
        for (size_t call = 0; call < calls; call++)
        {
            run(4 * (done + call), call);
        }
        for (SumAround* sum : sums)
        {
            sum->moveOn(calls);
        }
        done += calls;
    }
}

//===================================================================================
//===================================================================================
// What was sent on all carriers, or what is assumed.
struct Sent
{
    PaddedValues re;
    PaddedValues im;
    // One divided by the power that was sent on each carrier and its neighbours.
    PaddedValues weight;

    // To be called when re and im are there.
    void weigh()
    {
        SumAround around;
        const float* __restrict from_re = re.data();
        const float* __restrict from_im = im.data();
        // The first ones are written before the first carrier.
        float* __restrict to = weight.data() - 4 * SumAround::kLate;
        forCarriers<kCarriers>(SumAround::kLate, {&around}, [&](size_t n, size_t call)
        {
            const Four r = load(from_re + n);
            const Four i = load(from_im + n);
            store(to + n, inverseOf(larger(around.next(call, r * r + i * i), all(1e-6f))));
        });
        for (size_t n = 0; n < SumAround::kLate; n++)
        {
            store(to + 4 * n, Four{});
        }
    }
};

//===================================================================================
//===================================================================================
// Four carriers of an antenna: what was received, the channel, and what would have been received without noise.
struct Estimate
{
    Four in_re;
    Four in_im;
    Four channel_re;
    Four channel_im;
    Four clean_re;
    Four clean_im;
};

//===================================================================================
//===================================================================================
// The channel at each carrier, from all carriers around it and what was sent on them. Done a second time with what the
// first estimate leaves over: a plain mean flattens the channel. All that goes over the carriers in one pass, the later
// steps a little behind the earlier ones. Calls `use(n, estimate)` for the carriers from n on, and returns the mean
// noise.
template <typename Use>
float estimateChannel(const PaddedValues& received_re, const PaddedValues& received_im, const Sent& sent, Use use)
{
    constexpr size_t kLate = 4 * SumAround::kLate;
    static_assert(2 * kLate <= PaddedValues::kPad);
    const float* __restrict in_re = received_re.data();
    const float* __restrict in_im = received_im.data();
    const float* __restrict sent_re = sent.re.data();
    const float* __restrict sent_im = sent.im.data();
    const float* __restrict weight = sent.weight.data();
    // The first estimate, between its step and the next.
    constexpr size_t kKept = 4;
    std::array<Four, kKept> first_re = {};
    std::array<Four, kKept> first_im = {};
    SumAround sum_re;
    SumAround sum_im;
    SumAround more_re;
    SumAround more_im;
    Four noise = {};
    forCarriers<kCarriers>(2 * SumAround::kLate, {&sum_re, &sum_im, &more_re, &more_im}, [&](size_t n, size_t call)
    {
        // Three times the same places, first ahead of the others. Beyond the ends there are zeros.
        const Four ahead_re = load(in_re + n), ahead_im = load(in_im + n);
        const Four ahead_sent_re = load(sent_re + n), ahead_sent_im = load(sent_im + n);
        const Four first_sum_re = sum_re.next(call, ahead_re * ahead_sent_re + ahead_im * ahead_sent_im);
        const Four first_sum_im = sum_im.next(call, ahead_im * ahead_sent_re - ahead_re * ahead_sent_im);

        const Four middle_sent_re = load(sent_re + n - kLate), middle_sent_im = load(sent_im + n - kLate);
        const Four middle_weight = load(weight + n - kLate);
        const Four middle_re = first_sum_re * middle_weight;
        const Four middle_im = first_sum_im * middle_weight;
        const Four left_re = load(in_re + n - kLate) - (middle_re * middle_sent_re - middle_im * middle_sent_im);
        const Four left_im = load(in_im + n - kLate) - (middle_re * middle_sent_im + middle_im * middle_sent_re);
        const Four second_sum_re = more_re.next(call, left_re * middle_sent_re + left_im * middle_sent_im);
        const Four second_sum_im = more_im.next(call, left_im * middle_sent_re - left_re * middle_sent_im);
        const size_t slot = n / 4 % kKept;
        const size_t before = (slot + kKept - SumAround::kLate) % kKept;
        first_re[slot] = middle_re;
        first_im[slot] = middle_im;

        const Four last_sent_re = load(sent_re + n - 2 * kLate), last_sent_im = load(sent_im + n - 2 * kLate);
        const Four last_weight = load(weight + n - 2 * kLate);
        Estimate estimate;
        estimate.in_re = load(in_re + n - 2 * kLate);
        estimate.in_im = load(in_im + n - 2 * kLate);
        estimate.channel_re = first_re[before] + second_sum_re * last_weight;
        estimate.channel_im = first_im[before] + second_sum_im * last_weight;
        estimate.clean_re = estimate.channel_re * last_sent_re - estimate.channel_im * last_sent_im;
        estimate.clean_im = estimate.channel_re * last_sent_im + estimate.channel_im * last_sent_re;
        const Four error_re = estimate.in_re - estimate.clean_re;
        const Four error_im = estimate.in_im - estimate.clean_im;
        noise += error_re * error_re + error_im * error_im;
        if (n >= 2 * kLate)
        {
            use(n - 2 * kLate, estimate);
        }
    });
    return 1e-9f + sumOf(noise) / kCarriers;
}

//===================================================================================
//===================================================================================
// What an antenna adds to the points of the data: the carriers with the channel taken back, not divided by its power yet.
struct Share
{
    CarrierValues re;
    CarrierValues im;
    CarrierValues power;
    // How much this antenna counts. Without a value here: with one, GCC clears all of this for every symbol, 42 KB.
    float trust;

    void set(size_t n, Four in_re, Four in_im, Four channel_re, Four channel_im)
    {
        store(&re[n], channel_re * in_re + channel_im * in_im);
        store(&im[n], channel_re * in_im - channel_im * in_re);
        store(&power[n], channel_re * channel_re + channel_im * channel_im);
    }
};

//===================================================================================
//===================================================================================
// The phase noise of both radios brings a little of each carrier into its neighbours, the same everywhere in the symbol.
// How much is what the errors have in common with the neighbours. Takes it out of `in_re` and `in_im`, and makes the
// antenna's share from what is left.
void removeNeighbours(const Sent& sent, PaddedValues& in_re, PaddedValues& in_im, Share& share)
{
    constexpr std::array<ptrdiff_t, 4> kPlaces = {-2, -1, 1, 2};
    constexpr size_t kNeighbours = kPlaces.size();
    // As they were sent and received without noise, with nothing beyond the ends.
    PaddedValues clean_re;
    PaddedValues clean_im;
    CarrierValues channel_re;
    CarrierValues channel_im;
    Four power = {};
    const float noise = estimateChannel(in_re, in_im, sent, [&](size_t n, const Estimate& estimate)
    {
        store(&clean_re[n], estimate.clean_re);
        store(&clean_im[n], estimate.clean_im);
        store(&channel_re[n], estimate.channel_re);
        store(&channel_im[n], estimate.channel_im);
        power += estimate.clean_re * estimate.clean_re + estimate.clean_im * estimate.clean_im;
    });
    share.trust = 1.0f / noise;

    std::array<Four, kNeighbours> common_re = {};
    std::array<Four, kNeighbours> common_im = {};
    const float* const from_re = clean_re.data();
    const float* const from_im = clean_im.data();
    for (size_t n = 0; n < kCarriers; n += 4)
    {
        const Four left_re = load(&in_re[n]) - load(from_re + n);
        const Four left_im = load(&in_im[n]) - load(from_im + n);
        for (size_t k = 0; k < kNeighbours; k++)
        {
            const Four re = load(from_re + n + kPlaces[k]);
            const Four im = load(from_im + n + kPlaces[k]);
            common_re[k] += left_re * re + left_im * im;
            common_im[k] += left_im * re - left_re * im;
        }
    }
    const float all_power = 1e-9f + sumOf(power);
    for (size_t k = 0; k < kNeighbours; k++)
    {
        common_re[k] = all(sumOf(common_re[k]) / all_power);
        common_im[k] = all(sumOf(common_im[k]) / all_power);
    }
    for (size_t n = 0; n < kCarriers; n += 4)
    {
        Four r = load(&in_re[n]);
        Four i = load(&in_im[n]);
        for (size_t k = 0; k < kNeighbours; k++)
        {
            const Four re = load(from_re + n + kPlaces[k]);
            const Four im = load(from_im + n + kPlaces[k]);
            r -= re * common_re[k] - im * common_im[k];
            i -= re * common_im[k] + im * common_re[k];
        }
        store(&in_re[n], r);
        store(&in_im[n], i);
        share.set(n, r, i, load(&channel_re[n]), load(&channel_im[n]));
    }
}

//===================================================================================
//===================================================================================
// Calls `run` with the number of antennas as a constant, for loops that run for every carrier.
template <typename Run>
void withAntennas(size_t antennas, Run run)
{
    if (antennas == 1)
    {
        run(std::integral_constant<size_t, 1>());
        return;
    }
    run(std::integral_constant<size_t, 2>());
}

//===================================================================================
//===================================================================================
// Four carriers of both antennas together, not divided by the power yet.
struct Sum
{
    Four re;
    Four im;
    Four power;
};

//===================================================================================
//===================================================================================
// The points of the data, without the sign that each carrier has, and one divided by the power of each. `sumAt(n, antennas)`
// gives the carriers from n on, and `antennas` is a constant.
template <typename SumAt>
void combine(size_t antennas, const Row& row, DataValues& point_re, DataValues& point_im, DataValues& inverse_power, SumAt sumAt)
{
    // Only some carriers at a time, which stay in the first cache: from `begin` to `done`.
    constexpr size_t kPiece = 128;
    // With the run of data that was not complete yet and what copyRun() reads behind the end.
    alignas(16) std::array<std::array<float, kPiece + 2 * kSpare>, 3> pieces;
    size_t begin = 0;
    size_t done = 0;
    withAntennas(antennas, [&](auto count)
    {
        const auto goOn = [&](size_t at)
        {
            const size_t kept = std::min(at / 4 * 4, done);
            for (std::array<float, kPiece + 2 * kSpare>& piece : pieces)
            {
                for (size_t n = kept; n < done; n += 4)
                {
                    store(&piece[n - kept], load(&piece[n - begin]));
                }
            }
            begin = kept;
            const size_t end = std::min<size_t>(done + kPiece, kCarriers);
            for (; done < end; done += 4)
            {
                const Sum sum = sumAt(done, count);
                const Four inverse = inverseOf(larger(sum.power, all(1e-9f)));
                store(&pieces[0][done - begin], sum.re * inverse);
                store(&pieces[1][done - begin], sum.im * inverse);
                store(&pieces[2][done - begin], inverse);
            }
        };
        forRunsOfData(row, [&](size_t at, size_t d, auto values)
        {
            if (at + values > done && done < kCarriers)
            {
                goOn(at);
            }
            copyRun(&pieces[0][at - begin], &point_re[d], values);
            copyRun(&pieces[1][at - begin], &point_im[d], values);
            copyRun(&pieces[2][at - begin], &inverse_power[d], values);
        });
    });
}

//===================================================================================
//===================================================================================
// How sure the points are, by how far those around each are off: a Wi-Fi network that covers a part of the signal makes
// only that part unsure. `wrong` has the squares of the errors. Four carriers at once are precise enough for that.
void weighPoints(const DataValues& wrong, const DataValues& inverse_power, DataValues& trust)
{
    constexpr float kLeastError = 2e-4f;
    constexpr size_t kFours = kDataCarriers / 4;
    constexpr size_t kReach = kSmoothReach / 4;
    // One divided by the number of values in the sum around each four.
    static const auto s_inverse_counts = []
    {
        std::array<float, kFours> inverse;
        for (size_t f = 0; f < kFours; f++)
        {
            inverse[f] = 1.0f / static_cast<float>(4 * (std::min(f + kReach, kFours - 1) - (f > kReach ? f - kReach : 0) + 1));
        }
        return inverse;
    }();
    // With nothing beyond the ends.
    alignas(16) std::array<float, kFours + 8> sums = {};
    static_assert(kReach <= 4 && kFours % 4 == 0);
    float* const middle = &sums[4];
    for (size_t f = 0; f < kFours; f += 4)
    {
        const float* const from = &wrong[4 * f];
        store(middle + f, sumsOf(load(from), load(from + 4), load(from + 8), load(from + 12)));
    }
    for (size_t f = 0; f < kFours; f += 4)
    {
        Four around = load(middle + f);
        for (size_t away = 1; away <= kReach; away++)
        {
            around += load(middle + f - away) + load(middle + f + away);
        }
        const Four mean = larger(around * load(&s_inverse_counts[f]), all(kLeastError));
        const std::array<Four, 4> means = {picked<0, 0, 0, 0>(mean, mean), picked<1, 1, 1, 1>(mean, mean), picked<2, 2, 2, 2>(mean, mean), picked<3, 3, 3, 3>(mean, mean)};
        for (size_t n = 0; n < 4; n++)
        {
            store(&trust[4 * (f + n)], inverseOf(larger(means[n], load(&inverse_power[4 * (f + n)]))));
        }
    }
}

//===================================================================================
//===================================================================================
// Parabolas through the values at the pilots and their neighbours. Returns how far the values are off, squared.
float smoothPilots(const std::array<float, kPilots>& values, size_t count, std::array<float, kPilots>& smooth)
{
    constexpr size_t kReach = kFitPilots / 2;
    const auto& weights = allParabolaWeights();
    const auto smoothOne = [&](size_t k)
    {
        const size_t from = std::min(k > kReach ? k - kReach : 0, count - kFitPilots);
        smooth[k] = 0.0f;
        for (size_t w = 0; w < kFitPilots; w++)
        {
            smooth[k] += weights[k - from][w] * values[from + w];
        }
    };
    // Those with neighbours on both sides are all alike.
    size_t k = kReach;
    for (; k + 4 + kReach <= count; k += 4)
    {
        Four sum = {};
        for (size_t w = 0; w < kFitPilots; w++)
        {
            sum += all(weights[kReach][w]) * load(&values[k - kReach + w]);
        }
        store(&smooth[k], sum);
    }
    for (; k < count; k++)
    {
        smoothOne(k);
    }
    for (k = 0; k < kReach; k++)
    {
        smoothOne(k);
    }
    float error = 0.0f;
    for (k = 0; k < count; k++)
    {
        error += (values[k] - smooth[k]) * (values[k] - smooth[k]);
    }
    return error;
}

//===================================================================================
//===================================================================================
// The pilots of an antenna, multiplied with the signs that they are sent with.
struct PilotValues
{
    std::array<float, kPilots> re;
    std::array<float, kPilots> im;
};

//===================================================================================
//===================================================================================
// How the carriers turn from each one to the next. The first `count` pilots are compared with those `distance` places on,
// which are `spacing` carriers away. `known_slope` comes from the samples that were taken too early.
float slopeOf(const PilotValues& pilots, size_t count, size_t distance, float spacing, float known_slope)
{
    const auto& [re, im] = pilots;
    float same_re = 0.0f;
    float same_im = 0.0f;
    for (size_t k = 0; k + distance < count; k++)
    {
        same_re += re[k + distance] * re[k] + im[k + distance] * im[k];
        same_im += im[k + distance] * re[k] - re[k + distance] * im[k];
    }
    const float rest = std::remainder(std::atan2(same_im, same_re) + known_slope * spacing, 2.0f * kPi);
    return known_slope - rest / spacing;
}

//===================================================================================
//===================================================================================
// The channel at each carrier from every `pilot_step`th pilot: a parabola through each one and its neighbours, and straight
// lines between them. Returns how far the pilots are off, squared.
float channelOf(const Row& row, const PaddedValues& in_re, const PaddedValues& in_im, size_t first_pilot, size_t pilot_step, std::array<CarrierValues, 2>& channel)
{
    const size_t count = kPilots / pilot_step;
    PilotValues pilots;
    for (size_t k = 0; k < count; k++)
    {
        const size_t pilot = first_pilot + k * pilot_step;
        pilots.re[k] = in_re[row.pilots[pilot]] * row.pilot_signs[pilot];
        pilots.im[k] = in_im[row.pilots[pilot]] * row.pilot_signs[pilot];
    }
    std::array<std::array<float, kPilots>, 2> smooth;
    const float noise = smoothPilots(pilots.re, count, smooth[0]) + smoothPilots(pilots.im, count, smooth[1]);
    drawLines(row, smooth, first_pilot, pilot_step, channel);
    return noise;
}

//===================================================================================
//===================================================================================
// Four points against the nearest ones that can be sent: these, and the squares of the distances.
struct Nearest
{
    Four re;
    Four im;
    Four off;
};
template <int kBits>
inline Nearest nearestPoints(Four re, Four im)
{
    const Four level_re = nearestLevels<kBits>(re);
    const Four level_im = nearestLevels<kBits>(im);
    const Four off_re = re - level_re;
    const Four off_im = im - level_im;
    return {level_re, level_im, off_re * off_re + off_im * off_im};
}

//===================================================================================
//===================================================================================
// Reception::shape of the points of a symbol.
class ShapeSum
{
public:
    void add(Four re, Four im)
    {
        const Four power = re * re + im * im;
        m_square += power;
        m_fourth += power * power;
    }
    float shape() const
    {
        const float square = 1e-9f + sumOf(m_square);
        return sumOf(m_fourth) * kDataCarriers / (square * square);
    }

private:
    Four m_square = {};
    Four m_fourth = {};
};

//===================================================================================
//===================================================================================
// How a symbol of a pair holds the two symbols of data, for each half of its pilots, which is one antenna of the VTX: which
// of them that antenna sends, and in the second symbol of the pair, which is mirrored, with which sign.
struct PairOrder
{
    std::array<size_t, 2> which;
    std::array<float, 2> signs;
};
PairOrder pairOrderOf(const Row& row, int block_row)
{
    // The antennas change places with the carriers of the pilots.
    const bool middle = block_row / 2 % 3 == 1;
    PairOrder order;
    for (size_t half = 0; half < 2; half++)
    {
        const bool other = (carrierNumber(row.pilots[half]) & 1) != 0;
        order.which[half] = middle == other ? 1 : 0;
        order.signs[half] = middle != other ? 1.0f : -1.0f;
    }
    return order;
}

} // namespace

//===================================================================================
//===================================================================================
// Which half of the pilots is sent, by the number of places where one is much stronger than its neighbour. False when
// neither is.
bool RecordingDecoder::findSilentPilots(const Pilots& pilots, Layout layout)
{
    m_silent_comb = -1;
    if (layout != Layout::TwoAntennas)
    {
        return true;
    }
    const auto powerAt = [&](size_t k)
    {
        Four power = {};
        for (size_t antenna = 0; antenna < m_antennas; antenna++)
        {
            const Four re = load(&pilots.re[antenna][k]);
            const Four im = load(&pilots.im[antenna][k]);
            power += re * re + im * im;
        }
        return power;
    };
    std::array<FourInts, 2> stronger = {};
    for (size_t k = 0; k < kPilots; k += 8)
    {
        const Four low = powerAt(k);
        const Four high = powerAt(k + 4);
        const Four even = picked<0, 2, 4, 6>(low, high);
        const Four odd = picked<1, 3, 5, 7>(low, high);
        const Four much = all(4.0f);
        // The mask of the comparison is -1.
        stronger[0] -= even > much * odd;
        stronger[1] -= odd > much * even;
    }
    const auto countOf = [](FourInts counts) { return static_cast<size_t>(counts[0] + counts[1] + counts[2] + counts[3]); };
    const size_t sent = countOf(stronger[1]) > countOf(stronger[0]) ? 1 : 0;
    if (countOf(stronger[sent]) < kPilots / 2 / 2)
    {
        return false;
    }
    m_silent_comb = 1 - static_cast<int>(sent);
    return true;
}

//===================================================================================
//===================================================================================
// Estimates the channel and the noise at the pilots. The data carriers are left to m_half.
bool RecordingDecoder::equalizeHalf(const Pilots& pilots, const SymbolPlace& place, const Match& match, int burst_symbol, int bits_per_carrier, HalfReader::Points& points, float& error, float& shape, float& size)
{
    if (!findSilentPilots(pilots, match.layout))
    {
        return false;
    }
    const Row& row = rowOf(match.layout, burst_symbol);
    HalfReader::Task task = {};
    task.antennas = m_antennas;
    task.row = &row;
    task.symbol = burst_symbol;
    task.shift = match.shift;
    task.first_pilot = m_silent_comb == 0 ? 1 : 0;
    task.pilot_step = m_silent_comb < 0 ? 1 : 2;
    task.bits_per_carrier = bits_per_carrier;
    const size_t count = kPilots / task.pilot_step;
    const float spacing = 9.0f * static_cast<float>(task.pilot_step);
    const float known_slope = 2.0f * kPi * static_cast<float>(place.early) / kFftSize;
    // How the carriers of the pilots are turned, and the channel there. One more behind the last one, for whole vectors.
    using Values = std::array<float, kPilots + kSpare>;
    std::array<std::array<Values, 2>, 2> turns;
    std::array<std::array<Values, 2>, 2> smooth;
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        PilotValues sent;
        for (size_t k = 0; k < count; k++)
        {
            const size_t pilot = task.first_pilot + k * task.pilot_step;
            sent.re[k] = pilots.re[antenna][pilot] * row.pilot_signs[pilot];
            sent.im[k] = pilots.im[antenna][pilot] * row.pilot_signs[pilot];
        }
        const float slope = slopeOf(sent, count, 1, spacing, known_slope);
        // The distance is the same everywhere but around the middle.
        const std::complex<float> four = std::polar(1.0f, slope * spacing * 4.0f);
        PilotValues turned;
        for (size_t k = 0; k < count;)
        {
            const int first = carrierNumber(row.pilots[task.first_pilot + k * task.pilot_step]);
            const size_t end = first < 0 ? std::min(count, k + (static_cast<size_t>(-first) + static_cast<size_t>(spacing) - 1) / static_cast<size_t>(spacing)) : count;
            Four re;
            Four im;
            for (size_t lane = 0; lane < 4; lane++)
            {
                const std::complex<float> turn = std::polar(1.0f, slope * (static_cast<float>(first) + spacing * static_cast<float>(lane)));
                re[lane] = turn.real();
                im[lane] = turn.imag();
            }
            for (; k < end; k += 4)
            {
                store(&turns[antenna][0][k], re);
                store(&turns[antenna][1][k], im);
                const Four next_re = re * all(four.real()) - im * all(four.imag());
                im = re * all(four.imag()) + im * all(four.real());
                re = next_re;
            }
            k = end;
        }
        for (size_t k = 0; k < count; k++)
        {
            turned.re[k] = sent.re[k] * turns[antenna][0][k] - sent.im[k] * turns[antenna][1][k];
            turned.im[k] = sent.re[k] * turns[antenna][1][k] + sent.im[k] * turns[antenna][0][k];
        }
        std::array<std::array<float, kPilots>, 2> values;
        const float noise = smoothPilots(turned.re, count, values[0]) + smoothPilots(turned.im, count, values[1]);
        if (m_antennas == 2 && bits_per_carrier == 6)
        {
            // A strong antenna can still have deep fades on some carriers. Sample the noise divided by
            // channel power across the band. Limit the effect of any one null to ten times the pilot count.
            const float floor = 1e-9f + noise * 0.1f / static_cast<float>(count);
            float error_sum = 0.0f;
            for (size_t k = 0; k < count; k += 4)
            {
                const float re = values[0][k];
                const float im = values[1][k];
                error_sum += noise / (floor + re * re + im * im);
            }
            m_pilot_error[antenna] += error_sum;
        }
        for (size_t part = 0; part < 2; part++)
        {
            std::copy_n(values[part].begin(), count, smooth[antenna][part].begin());
            std::fill_n(smooth[antenna][part].begin() + static_cast<ptrdiff_t>(count), kSpare, values[part][count - 1]);
        }
        task.channels[antenna] = {smooth[antenna][0].data(), smooth[antenna][1].data(), turns[antenna][0].data(), turns[antenna][1].data(), slope, static_cast<float>(count) / (1e-9f + noise)};
    }
    const HalfReader::Result result = m_half->equalize(task, points);
    error = result.error;
    shape = result.shape;
    size += result.size;
    return true;
}

//===================================================================================
//===================================================================================
// Finds out how the channel changed each carrier and takes that back: first from the pilots, then, with `refine` and
// unless that is good enough already, from all carriers, as most of the points can be told by then. Both antennas are
// added up by how well they receive. Leaves the points of the data in `points`. False when the symbol is no use.
bool RecordingDecoder::equalize(const Symbol& symbol, const Match& match, int burst_symbol, int bits_per_carrier, bool refine, Points& points, float& error, float& shape)
{
    const Row& row = rowOf(match.layout, burst_symbol);

    Pilots all_pilots;
    takePilots(symbol, match.layout, burst_symbol, match.shift, all_pilots);
    if (!findSilentPilots(all_pilots, match.layout))
    {
        return false;
    }
    const size_t first_pilot = m_silent_comb == 0 ? 1 : 0;
    const size_t pilot_step = m_silent_comb < 0 ? 1 : 2;
    const size_t pilots = kPilots / pilot_step;
    const float spacing = 9.0f * static_cast<float>(pilot_step);

    std::array<Carriers, 2> received;
    std::array<std::array<CarrierValues, 2>, 2> channels;
    std::array<Share, 2> shares;
    DataValues inverse_power;
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        PilotValues sent;
        for (size_t k = 0; k < pilots; k++)
        {
            const size_t pilot = first_pilot + k * pilot_step;
            sent.re[k] = all_pilots.re[antenna][pilot] * row.pilot_signs[pilot];
            sent.im[k] = all_pilots.im[antenna][pilot] * row.pilot_signs[pilot];
        }
        const float known_slope = 2.0f * kPi * static_cast<float>(symbol.place.early) / kFftSize;
        Carriers& in = received[antenna];
        takeCarriers(symbol, antenna, match.shift, slopeOf(sent, pilots, 1, spacing, known_slope), in);
        const float noise = channelOf(row, in.re, in.im, first_pilot, pilot_step, channels[antenna]);
        shares[antenna].trust = static_cast<float>(pilots) / (1e-9f + noise);
    }
    combine(m_antennas, row, points.re, points.im, inverse_power, [&](size_t n, auto antennas)
    {
        Sum sum = {};
        for (size_t antenna = 0; antenna < antennas; antenna++)
        {
            const Four in_re = load(&received[antenna].re[n]);
            const Four in_im = load(&received[antenna].im[n]);
            const Four channel_re = load(&channels[antenna][0][n]);
            const Four channel_im = load(&channels[antenna][1][n]);
            const Four trust = all(shares[antenna].trust);
            const Four weight_re = trust * channel_re;
            const Four weight_im = trust * channel_im;
            sum.re += weight_re * in_re + weight_im * in_im;
            sum.im += weight_re * in_im - weight_im * in_re;
            sum.power += weight_re * channel_re + weight_im * channel_im;
        }
        return sum;
    });

    withBits(bits_per_carrier, [&](auto bits)
    {
        constexpr int kBits = decltype(bits)::value;
        const int rounds = !refine ? 0 : kBits == 2 ? 1 : 2;
        // Mean square of the errors for a distance of 2 between the levels. Below that the words need no more rounds of
        // correction than without noise, and better points are of no use.
        constexpr float kGoodEnough = 0.125f;
        constexpr float kUnit = levelsPerUnit(kBits);
        DataValues wrong;
        for (int round = 0;; round++)
        {
            const bool last = round == rounds;
            DataValues nearest_re;
            DataValues nearest_im;
            Four total = {};
            ShapeSum shape_sum;
            for (size_t d = 0; d < kDataCarriers; d += 4)
            {
                const Four signs = load(&row.data_signs[d]);
                const Four point_re = load(&points.re[d]) * signs;
                const Four point_im = load(&points.im[d]) * signs;
                store(&points.re[d], point_re);
                store(&points.im[d], point_im);
                shape_sum.add(point_re, point_im);
                const Nearest nearest = nearestPoints<kBits>(point_re, point_im);
                total += nearest.off;
                store(&wrong[d], nearest.off);
                if (!last)
                {
                    store(&nearest_re[d], nearest.re * signs);
                    store(&nearest_im[d], nearest.im * signs);
                }
            }
            if (round == 0)
            {
                shape = shape_sum.shape();
            }
            error = (1e-9f + sumOf(total)) / kDataCarriers;
            if (last || error * kUnit * kUnit < kGoodEnough)
            {
                break;
            }
            Sent sent;
            putData(row, nearest_re, sent.re);
            putData(row, nearest_im, sent.im);
            for (size_t k = 0; k < kPilots; k++)
            {
                const bool silent = m_silent_comb >= 0 && k % 2 == static_cast<size_t>(m_silent_comb);
                sent.re[row.pilots[k]] = silent ? 0.0f : row.pilot_signs[k];
                sent.im[row.pilots[k]] = 0.0f;
            }
            sent.weigh();
            for (size_t antenna = 0; antenna < m_antennas; antenna++)
            {
                Carriers& in = received[antenna];
                Share& share = shares[antenna];
                if (round == 0)
                {
                    removeNeighbours(sent, in.re, in.im, share);
                    continue;
                }
                const float noise = estimateChannel(in.re, in.im, sent, [&share](size_t n, const Estimate& estimate)
                {
                    share.set(n, estimate.in_re, estimate.in_im, estimate.channel_re, estimate.channel_im);
                });
                share.trust = 1.0f / noise;
            }
            combine(m_antennas, row, points.re, points.im, inverse_power, [&shares](size_t n, auto antennas)
            {
                Sum sum = {};
                for (size_t antenna = 0; antenna < antennas; antenna++)
                {
                    const Share& share = shares[antenna];
                    const Four trust = all(share.trust);
                    sum.re += trust * load(&share.re[n]);
                    sum.im += trust * load(&share.im[n]);
                    sum.power += trust * load(&share.power[n]);
                }
                return sum;
            });
        }
        weighPoints(wrong, inverse_power, points.trust);
    });
    return true;
}

//===================================================================================
//===================================================================================
// Whether the block that begins with the symbol `first` of the burst comes from both antennas of the VTX, by one symbol in
// the middle of the recording.
bool RecordingDecoder::isFromBothAntennas(const Match& match, int first, bool has_spectra)
{
    int nearest = kBurstSymbols;
    const Symbol* symbol = nullptr;
    for (size_t s = 0; s < m_symbol_count; s++)
    {
        const int row = match.symbol + m_symbols[s].place.number - first;
        const int away = std::abs(static_cast<int>(s) - static_cast<int>(m_symbol_count / 2));
        if (row >= 0 && row < kBlockSymbols && away < nearest)
        {
            nearest = away;
            symbol = &m_symbols[s];
        }
    }
    if (symbol == nullptr)
    {
        return false;
    }
    const int burst_symbol = match.symbol + symbol->place.number;
    if (!has_spectra)
    {
        transformSymbol(symbol->place, m_passing);
        symbol = &m_passing;
    }
    measureTurns(*symbol, match.layout, burst_symbol, match.shift, m_turns);
    Halves halves;
    addHalves(m_turns, match.layout, burst_symbol, halves);
    return areBothSent(halves);
}

//===================================================================================
//===================================================================================
// Adds a symbol that both antennas of the VTX sent to m_pair. Each has its own half of the pilots, so the channel from each
// one is known. What was received of the second symbol of a pair is mirrored here, and then both are alike: two unknown
// points in two equations for each receiving antenna.
void RecordingDecoder::addToPair(const Symbol& symbol, const Match& match, int burst_symbol)
{
    const Row& row = rowOf(match.layout, burst_symbol);
    const int block_row = (burst_symbol - kHeaderSymbols) % kBlockSymbols;
    const bool mirrored = block_row % 2 != 0;
    const PairOrder order = pairOrderOf(row, block_row);
    // The half of the pilots that belongs to each symbol of data.
    const std::array<size_t, 2> half_of = {order.which[0] == 0 ? size_t{0} : size_t{1}, order.which[0] == 0 ? size_t{1} : size_t{0}};

    std::array<Carriers, 2> received;
    // For each receiving antenna and each symbol of data.
    std::array<std::array<std::array<CarrierValues, 2>, 2>, 2> channels;
    std::array<float, 2> trusts;
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        PilotValues sent;
        for (size_t k = 0; k < kPilots; k++)
        {
            const size_t at = static_cast<size_t>(carrierNumber(row.pilots[k]) + match.shift + kMiddle);
            sent.re[k] = symbol.re[antenna][at] * row.pilot_signs[k];
            sent.im[k] = symbol.im[antenna][at] * row.pilot_signs[k];
        }
        const float known_slope = 2.0f * kPi * static_cast<float>(symbol.place.early) / kFftSize;
        Carriers& in = received[antenna];
        takeCarriers(symbol, antenna, match.shift, slopeOf(sent, kPilots, 2, 18.0f, known_slope), in);
        float noise = 1e-9f;
        for (size_t which = 0; which < 2; which++)
        {
            noise += channelOf(row, in.re, in.im, half_of[which], 2, channels[antenna][which]);
        }
        trusts[antenna] = kPilots / noise;
    }

    // The signs at the carriers. Those of the pilots do not matter, as nothing is read there.
    DataValues data_signs;
    std::copy(row.data_signs.begin(), row.data_signs.end(), data_signs.begin());
    PaddedValues signs;
    putData(row, data_signs, signs);

    const bool is_first = m_pair.symbols++ == 0;
    withAntennas(m_antennas, [&](auto antennas)
    {
        // The mirrored data comes with a sign, and what the symbols have in common turns the other way.
        const std::array<Four, 2> mirror_re = {all(mirrored ? order.signs[half_of[0]] : 1.0f), all(mirrored ? order.signs[half_of[1]] : 1.0f)};
        const std::array<Four, 2> mirror_im = {mirrored ? -mirror_re[0] : mirror_re[0], mirrored ? -mirror_re[1] : mirror_re[1]};
        const Four alike_sign = all(mirrored ? -1.0f : 1.0f);
        for (size_t n = 0; n < kCarriers; n += 4)
        {
            std::array<Four, 2> power = {};
            std::array<Four, 2> sum_re = {};
            std::array<Four, 2> sum_im = {};
            Four alike_re = {};
            Four alike_im = {};
            const Four sign = load(&signs[n]);
            for (size_t antenna = 0; antenna < antennas; antenna++)
            {
                const Four in_re = load(&received[antenna].re[n]) * sign;
                const Four in_im = load(&received[antenna].im[n]) * sign;
                const Four trust = all(trusts[antenna]);
                std::array<Four, 2> channel_re;
                std::array<Four, 2> channel_im;
                std::array<Four, 2> weight_re;
                std::array<Four, 2> weight_im;
                for (size_t which = 0; which < 2; which++)
                {
                    channel_re[which] = load(&channels[antenna][which][0][n]);
                    channel_im[which] = load(&channels[antenna][which][1][n]);
                    weight_re[which] = trust * channel_re[which];
                    weight_im[which] = trust * channel_im[which];
                    power[which] += weight_re[which] * channel_re[which] + weight_im[which] * channel_im[which];
                    sum_re[which] += weight_re[which] * in_re + weight_im[which] * in_im;
                    sum_im[which] += weight_re[which] * in_im - weight_im[which] * in_re;
                }
                alike_re += weight_re[0] * channel_re[1] + weight_im[0] * channel_im[1];
                alike_im += weight_re[0] * channel_im[1] - weight_im[0] * channel_re[1];
            }
            const auto add = [&](CarrierValues& to, Four value) { store(&to[n], is_first ? value : load(&to[n]) + value); };
            for (size_t which = 0; which < 2; which++)
            {
                add(m_pair.power[which], power[which]);
                add(m_pair.sum_re[which], sum_re[which] * mirror_re[which]);
                add(m_pair.sum_im[which], sum_im[which] * mirror_im[which]);
            }
            add(m_pair.alike_re, alike_re * alike_sign);
            add(m_pair.alike_im, alike_im);
        }
    });
}

//===================================================================================
//===================================================================================
// The two symbols of data of m_pair, for the rows `first_row` and the next one of the block. `errors` gets the sum of both,
// `shape` the mean.
void RecordingDecoder::separatePair(const Row& row, int first_row, int bits_per_carrier, Points* points, float& errors, float& shape) const
{
    std::array<CarrierValues, 2> all_re;
    std::array<CarrierValues, 2> all_im;
    std::array<CarrierValues, 2> all_inverse;
    for (size_t n = 0; n < kCarriers; n += 4)
    {
        const std::array<Four, 2> power = {load(&m_pair.power[0][n]), load(&m_pair.power[1][n])};
        const std::array<Four, 2> sum_re = {load(&m_pair.sum_re[0][n]), load(&m_pair.sum_re[1][n])};
        const std::array<Four, 2> sum_im = {load(&m_pair.sum_im[0][n]), load(&m_pair.sum_im[1][n])};
        const Four alike_re = load(&m_pair.alike_re[n]);
        const Four alike_im = load(&m_pair.alike_im[n]);
        // One divided by the determinant. With both symbols of a pair it is large, with one the channels may be too similar.
        const Four product = power[0] * power[1];
        const Four inverse = inverseOf(larger(product - alike_re * alike_re - alike_im * alike_im, larger(product * all(1e-5f), all(1e-18f))));
        store(&all_re[0][n], (sum_re[0] * power[1] - (alike_re * sum_re[1] - alike_im * sum_im[1])) * inverse);
        store(&all_im[0][n], (sum_im[0] * power[1] - (alike_re * sum_im[1] + alike_im * sum_re[1])) * inverse);
        store(&all_re[1][n], (sum_re[1] * power[0] - (alike_re * sum_re[0] + alike_im * sum_im[0])) * inverse);
        store(&all_im[1][n], (sum_im[1] * power[0] - (alike_re * sum_im[0] - alike_im * sum_re[0])) * inverse);
        store(&all_inverse[0][n], power[1] * inverse);
        store(&all_inverse[1][n], power[0] * inverse);
    }
    shape = 0.0f;
    for (size_t which = 0; which < 2; which++)
    {
        Points& to = points[which];
        to.signs = {1.0f, 1.0f};
        to.row = first_row + static_cast<int>(which);
        DataValues inverse_power;
        takeData(row, all_re[which], to.re);
        takeData(row, all_im[which], to.im);
        takeData(row, all_inverse[which], inverse_power);
        withBits(bits_per_carrier, [&](auto bits)
        {
            DataValues wrong;
            Four total = {};
            ShapeSum shape_sum;
            for (size_t d = 0; d < kDataCarriers; d += 4)
            {
                const Four re = load(&to.re[d]);
                const Four im = load(&to.im[d]);
                shape_sum.add(re, im);
                const Four off = nearestPoints<decltype(bits)::value>(re, im).off;
                total += off;
                store(&wrong[d], off);
            }
            errors += (1e-9f + sumOf(total)) / kDataCarriers;
            shape += 0.5f * shape_sum.shape();
            weighPoints(wrong, inverse_power, to.trust);
        });
    }
}

//===================================================================================
//===================================================================================
// In an answer of the VTX nearly all points of a symbol lie on one line through the centre, 0.73 to 0.86 of 1 in a real
// recording. The bits of a video are scrambled, so its points lie all around: up to 0.05, with any modulation.
bool RecordingDecoder::isAnswer(const Points& points)
{
    Four all_square = {};
    Four re = {};
    Four im = {};
    for (size_t d = 0; d < kDataCarriers; d += 4)
    {
        const Four x = load(&points.re[d]);
        const Four y = load(&points.im[d]);
        all_square += x * x + y * y;
        re += x * x - y * y;
        im += x * y;
    }
    constexpr float kLine = 0.4f;
    return std::hypot(sumOf(re), 2.0f * sumOf(im)) > kLine * sumOf(all_square);
}

//===================================================================================
//===================================================================================
bool RecordingDecoder::isAnswer(const HalfReader::Points& points) const
{
    constexpr float kLine = 0.4f;
    std::array<float, 3> sums = {};
    m_half->addAxes(points, sums.data());
    return std::hypot(sums[1], 2.0f * sums[2]) > kLine * sums[0];
}

//===================================================================================
//===================================================================================
// Like takeBits() for m_half_points. `size` is the mean size of the bits.
void RecordingDecoder::takeHalfBits(size_t symbols, int bits_per_carrier, float size)
{
    constexpr size_t kGroups = static_cast<size_t>(kBlockSymbols) * kDataCarriers;
    constexpr float kMeanSize = 20.0f;
    m_quantized.resize(kGroups * kMostBits);
    m_has_row = {};
    for (size_t s = 0; s < symbols; s++)
    {
        const HalfReader::Points& points = m_half_points[s];
        m_has_row[static_cast<size_t>(points.row)] = true;
        m_half->takeBits(points, bits_per_carrier, kMeanSize / std::max(size, 1e-9f), &m_quantized[static_cast<size_t>(points.row) * kDataCarriers], kGroups);
    }
}

//===================================================================================
//===================================================================================
// How sure each bit of the points is: positive for 0. The levels of each axis are counted in Gray code, so the first bit
// is the side of the axis, the second one tells the inner levels from the outer ones, and so on. Calls `run(bit, value)`
// for the bits of an axis and the carriers from d on.
template <int kBits, typename Run>
inline void RecordingDecoder::forBits(const Points& points, size_t axis, size_t d, Run run)
{
    constexpr size_t kHalf = kBits / 2;
    constexpr float kMiddle = kBits == 6 ? 4.0f : 2.0f;
    const Four trust = load(&points.trust[d]);
    const Four level = load(axis == 0 ? &points.re[d] : &points.im[d]) * all(levelsPerUnit(kBits));
    // The transmitter sends all bits inverted but the very first one.
    run(axis * kHalf, level * trust * all(points.signs[axis] * (axis == 0 ? -1.0f : 1.0f)));
    if constexpr (kHalf > 1)
    {
        const Four inner = all(kMiddle) - sizeOf(level);
        run(axis * kHalf + 1, inner * trust);
        if constexpr (kHalf > 2)
        {
            run(axis * kHalf + 2, (all(2.0f) - sizeOf(inner)) * trust);
        }
    }
}

//===================================================================================
//===================================================================================
// Adds a symbol to m_sizes, for the mean that takeBits() needs. To be called while its points are still in the cache.
template <int kBits>
void RecordingDecoder::addSizes(const Points& points)
{
    Four sum = load(m_sizes.data());
    for (size_t d = 0; d < kDataCarriers; d += kMeanStep)
    {
        for (size_t axis = 0; axis < 2; axis++)
        {
            forBits<kBits>(points, axis, d, [&sum](size_t, Four value) { sum += sizeOf(value); });
        }
    }
    store(m_sizes.data(), sum);
}

//===================================================================================
//===================================================================================
// Brings the bits of all symbols into the numbers of LdpcDecoder, of the same mean size for every block.
template <int kBits>
void RecordingDecoder::takeBits(size_t symbols)
{
    constexpr size_t kGroups = static_cast<size_t>(kBlockSymbols) * kDataCarriers;
    constexpr float kMeanSize = 20.0f;
    const Four scale = all(kMeanSize * static_cast<float>(symbols * kDataCarriers / kMeanStep * 4 * kBits) / std::max(sumOf(load(m_sizes.data())), 1e-9f));

    // A bit that was not received is 0, and only that.
    constexpr auto kOne = static_cast<int8_t>(LdpcDecoder::kMostSure);
    constexpr Bytes kMost = {kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne};
    m_quantized.resize(kGroups * kMostBits);
    m_has_row = {};
    for (size_t s = 0; s < symbols; s++)
    {
        const Points& points = m_points[s];
        m_has_row[static_cast<size_t>(points.row)] = true;
        int8_t* to = &m_quantized[static_cast<size_t>(points.row) * kDataCarriers];
        for (size_t d = 0; d < kDataCarriers; d += 16)
        {
            __builtin_prefetch(&points.re[d] + kPointsAhead);
            __builtin_prefetch(&points.im[d] + kPointsAhead);
            __builtin_prefetch(&points.trust[d] + kPointsAhead);
            std::array<std::array<FourInts, 4>, kBits> numbers;
            for (size_t axis = 0; axis < 2; axis++)
            {
                for (size_t part = 0; part < 4; part++)
                {
                    forBits<kBits>(points, axis, d + 4 * part, [&](size_t bit, Four value)
                    {
                        numbers[bit][part] = roundedOf(value * scale);
                    });
                }
            }
            for (size_t bit = 0; bit < kBits; bit++)
            {
                const std::array<FourInts, 4>& four = numbers[bit];
                Bytes bytes = bytesOf(four[0], four[1], four[2], four[3]);
                bytes = bytes > kMost ? kMost : bytes;
                bytes = bytes < -kMost ? -kMost : bytes;
                // The mask of the comparison is -1.
                bytes -= reinterpret_cast<Bytes>(bytes == 0);
                stored(to + bit * kGroups + kDataCarriers - 16 - d, bytes);
            }
        }
    }
}

namespace
{

//===================================================================================
//===================================================================================
// Turn 16 lines of m_quantized side by side for kVectors * 16 words, skipping whole missing vectors when possible.
// On the Cortex-A55, fetching individual bits instead stalled on the address of each following load.
template <size_t kVectors>
class TurnedLines
{
public:
    static constexpr size_t kLines = 16;

    explicit TurnedLines(const std::array<bool, kBlockSymbols>& has_row)
    {
        if constexpr (kVectors == 3)
        {
            // At 64-QAM four symbols occupy exactly 16 stretches. The adapter usually records either
            // the first eight symbols or the last eight. Leave the absent vector zero in both copies for
            // the whole block. Check every row first, since an offset capture can straddle these groups.
            constexpr size_t kStretch = kCodeBits / 6;
            static_assert(kDataCarriers == 4 * kStretch && kBlockSymbols == 12);
            const size_t first = has_row[0] ? 0 : 4;
            for (size_t row = 0; row < kBlockSymbols; row++)
            {
                if (has_row[row] != (row >= first && row < first + 8))
                {
                    return;
                }
            }
            m_first = first / 4;
            const size_t empty = m_first == 0 ? 32 : 0;
            for (auto& line : m_lines)
            {
                stored(&line[empty], Bytes{});
                stored(&line[empty + kWords], Bytes{});
            }
        }
    }

    // `part` consists of stretches of `size` lines. `line` is a multiple of kLines and goes up from 0.
    void take(const int8_t* part, size_t size, size_t line, const std::array<bool, kBlockSymbols>& has_row)
    {
        if constexpr (kVectors == 3)
        {
            if (m_first < 2)
            {
                constexpr size_t kStretch = kCodeBits / 6;
                for (size_t v = m_first; v < m_first + 2; v++)
                {
                    std::array<Bytes, 16> rows;
                    const int8_t* const base = part + v * 16 * kStretch + line;
                    for (size_t n = 0; n < rows.size(); n++)
                    {
                        rows[n] = loaded<Bytes>(base + n * kStretch);
                    }
                    // Spread the 16 prefetches over the four visits to each cache line.
                    if (line + kCacheLine < kStretch)
                    {
                        for (size_t n = line / kLines % (kCacheLine / kLines); n < rows.size(); n += kCacheLine / kLines)
                        {
                            __builtin_prefetch(base + n * kStretch + kCacheLine);
                        }
                    }
                    put(v, rows);
                }
                return;
            }
        }
        // At the earliest after so many lines a stretch goes on in another symbol, with 4 bits per carrier.
        constexpr size_t kSymbolEnds = 192;
        static_assert(kDataCarriers % kSymbolEnds == 0 && kCodeBits / 2 % kSymbolEnds == 0 && kCodeBits / 4 % kSymbolEnds == 0 && kCodeBits / 6 % kSymbolEnds == 0);
        if (line % kSymbolEnds == 0)
        {
            for (size_t stretch = 0; stretch < kWords; stretch++)
            {
                const bool has = has_row[(stretch * size + line) / kDataCarriers];
                m_begins[stretch] = has ? part + stretch * size : m_nothing.data();
                m_steps[stretch] = has ? ~size_t{0} : 0;
            }
        }
        // Each cache line is needed four times. The next ones are asked for in four turns, as the processor waits when too
        // many are on their way.
        const size_t turn = line / kLines % (kCacheLine / kLines);
        for (size_t v = 0; v < kVectors; v++)
        {
            std::array<Bytes, 16> rows;
            for (size_t n = 0; n < rows.size(); n++)
            {
                const int8_t* const from = m_begins[v * 16 + n] + (line & m_steps[v * 16 + n]);
                if (n % (kCacheLine / kLines) == turn)
                {
                    __builtin_prefetch(from + kCacheLine);
                }
                rows[n] = loaded<Bytes>(from);
            }
            put(v, rows);
        }
    }
    // The bits of all words, one word after the other, when the first one has its bit in this stretch.
    const int8_t* words(size_t line, size_t stretch) const { return &m_lines[line][stretch]; }

private:
    static constexpr size_t kWords = kVectors * 16;

    void put(size_t v, std::array<Bytes, 16>& rows)
    {
        transpose(rows);
        for (size_t n = 0; n < kLines; n++)
        {
            stored(&m_lines[n][v * 16], rows[n]);
            stored(&m_lines[n][kWords + v * 16], rows[n]);
        }
    }

    // The first of two full vectors, or 2 for the general layout.
    size_t m_first = 2;
    // Twice, one behind the other, for the words that go round at the end.
    alignas(16) std::array<std::array<int8_t, 2 * kWords>, kLines> m_lines;
    // Of each stretch. Those of symbols that were not received read zeros, and always the same ones.
    std::array<const int8_t*, kWords> m_begins;
    std::array<size_t, kWords> m_steps;
    alignas(16) std::array<int8_t, 16> m_nothing = {};
};

} // namespace

//===================================================================================
//===================================================================================
// Tells m_filling which bits of m_quantized are 1 and which are not sure.
template <size_t kVectors>
void RecordingDecoder::fillFilling(const std::vector<LinePlace>& places)
{
    // Of kMostSure, with a mean size of 20. The checks can find 9 % of the bits besides the 4 of 12 symbols that a recording
    // lacks. With 4 that is what a signal of 22 dB leaves unsure, and few of the sure ones are wrong: of 48 words 3 to 12
    // were left for LdpcDecoder in seven recordings. With 3 it was 6 to 16, and with 5 the checks often got stuck.
    const Bytes unsure = Bytes{} + int8_t{4};
    constexpr size_t kParts = 2 * kVectors;
    constexpr size_t kStretch = kCodeBits / kParts;
    TurnedLines<kVectors> turned(m_has_row);
    const LinePlace* place = places.data();
    for (size_t part = 0; part < kParts; part++)
    {
        for (size_t line = 0; line < kStretch; line += turned.kLines)
        {
            turned.take(&m_quantized[part * kStretch * kVectors * 16], kStretch, line, m_has_row);
            for (size_t n = 0; n < turned.kLines; n++, place++)
            {
                const int8_t* const from = turned.words(n, place->stretch);
                std::array<Bytes, 2 * kVectors> masks;
                for (size_t v = 0; v < kVectors; v++)
                {
                    const Bytes bits = loaded<Bytes>(from + v * 16);
                    masks[v] = reinterpret_cast<Bytes>(sizeOf(bits) <= unsure);
                    masks[kVectors + v] = reinterpret_cast<Bytes>(bits < -unsure);
                }
                std::array<uint16_t, 8> numbers;
                storeBits(numbers, masks);
                m_filling.set<kVectors>(place->filling, numbers.data(), numbers.data() + kVectors);
            }
        }
    }
}

namespace
{

//===================================================================================
//===================================================================================
// What the scrambler does to each byte of a block.
const std::vector<uint8_t>& scramblerBytes()
{
    static const std::vector<uint8_t> s_bytes = []
    {
        constexpr size_t kStart = 5097;
        const std::vector<uint8_t>& bits = dataScrambler();
        std::vector<uint8_t> bytes(static_cast<size_t>(kWordsPerBit * kMostBits * kInfoBits / 8));
        for (size_t n = 0; n < bytes.size() * 8; n++)
        {
            bytes[n / 8] |= static_cast<uint8_t>(bits[(kStart + n) % bits.size()] << (7 - n % 8));
        }
        return bytes;
    }();
    return s_bytes;
}

} // namespace

//===================================================================================
//===================================================================================
// Read the identity record in a BPSK reply. The search response carries two copies of each bit,
// 768 carriers apart. After the VTX switches modes all 1536 carriers can carry distinct bits.
void RecordingDecoder::readReply(size_t symbols, Block& block)
{
    std::array<const Points*, kBlockSymbols> rows{};
    double correlation = 0;
    double magnitude = 0;
    for (size_t s = 0; s < symbols; ++s)
    {
        const Points& points = m_points[s];
        rows[points.row] = &points;
        for (int d = 0; d < kDataCarriers / 2; ++d)
        {
            const float product = points.re[d] * points.re[d + kDataCarriers / 2];
            correlation += product;
            magnitude += std::abs(product);
        }
    }

    const bool repeated = correlation > 0.15 * magnitude;
    const int width = repeated ? kDataCarriers / 2 : kDataCarriers;
    const int stride = repeated ? 2593 : 5185;
    constexpr int kBytes = kInfoBits / 8;
    std::array<uint8_t, 2 * kBytes> data{};
    const auto& mask = scramblerBytes();
    const auto readWord = [&](int word)
    {
        std::array<float, kCodeBits> soft{};
        float total = 0;
        int count = 0;
        for (int i = 0; i < kCodeBits; ++i)
        {
            const int at = (word * kCodeBits + i) * stride % (kBlockSymbols * width);
            if (const Points* row = rows[at / width])
            {
                const int d = width - 1 - at % width;
                const float value = row->re[d] + (repeated ? row->re[d + width] : 0.0f);
                soft[bitOfWord(i)] = -value * row->signs[0];
                total += std::abs(value);
                ++count;
            }
        }
        if (!(total > 0))
        {
            return false;
        }
        const float scale = 20.0f * count / total;
        // A short device record leaves zeros after byte 60. Use this extra information only
        // if ordinary error correction failed. MessageReader also checks both frame sums.
        for (int attempt = 0; attempt < (word == 0 ? 2 : 1); ++attempt)
        {
            for (int i = 0; i < kCodeBits; ++i)
            {
                float value = soft[i] * scale;
                if (attempt && i >= 60 * 8 && i < kInfoBits)
                {
                    value += (mask[i / 8] >> (7 - i % 8) & 1) ? -30.0f : 30.0f;
                }
                constexpr float limit = LdpcDecoder::kMostSure;
                m_ldpc.bits()[i] = static_cast<int8_t>(std::round(std::clamp(value, -limit, limit)));
            }
            if (m_ldpc.correct(40))
            {
                const int start = word * kBytes;
                m_ldpc.information(data.data() + start);
                for (int n = start; n < start + kBytes; ++n)
                {
                    data[n] ^= mask[n];
                }
                return true;
            }
        }
        return false;
    };
    if (!readWord(0) || data[7] != kRecordMark)
    {
        return;
    }
    const size_t size = (uint32_t(data[3]) << 24 | data[4] << 16 | data[5] << 8 | data[6]) / 32;
    const size_t available = size > kBytes - kRecordHeader && readWord(1) ? data.size() : kBytes;
    block.messages.assign(data.begin() + kRecordHeader, data.begin() + std::min(kRecordHeader + size, available));
}

//===================================================================================
//===================================================================================
// After some failures the way rests, and the first failure after that makes it rest again.
bool RecordingDecoder::QuickWay::pays()
{
    if (m_rest == 0)
    {
        return true;
    }
    m_rest--;
    return false;
}

//===================================================================================
//===================================================================================
// Counts the failures in a row.
void RecordingDecoder::QuickWay::tried(bool worked)
{
    m_failures = worked ? 0 : m_failures + 1;
    m_rest = m_failures >= kMostFailures ? kRest : 0;
}

//===================================================================================
//===================================================================================
// Every eighth piece takes both antennas in any case: only these tell how good the signal is.
bool RecordingDecoder::OneAntennaWay::isNext()
{
    constexpr uint32_t kBothEvery = 8;
    if (m_rest > 0)
    {
        m_rest--;
        return false;
    }
    return ++m_count % kBothEvery != 0;
}

//===================================================================================
//===================================================================================
// A try that failed costs about as much as three save. After one, the other antenna has its turn.
void RecordingDecoder::OneAntennaWay::tried(bool worked)
{
    constexpr float kSmoothing = 0.1f;
    constexpr float kLeastWorked = 0.75f;
    constexpr int kPieces = 64;
    m_worked += kSmoothing * ((worked ? 1.0f : 0.0f) - m_worked);
    if (worked)
    {
        return;
    }
    m_antenna = 1 - m_antenna;
    if (m_worked < kLeastWorked)
    {
        m_worked = kAfterRest;
        m_rest = kPieces;
    }
}

//===================================================================================
//===================================================================================
// Corrects the code words of a block and reads what they hold. The bits that are not sure count as missing at first: with
// a good signal the checks give those of most words, all words at once. Only the others need a decoder that weighs the
// bits, which takes much longer for each of them.
void RecordingDecoder::correct(Block& block)
{
    const int words = kWordsPerBit * block.bits_per_carrier;
    const std::vector<LinePlace>& places = placesOf(block.bits_per_carrier);
    const std::vector<uint8_t>& scrambler = scramblerBytes();
    constexpr size_t kInfoBytes = kInfoBits / 8;
    const uint64_t all_words = ~uint64_t{0} >> (64 - words);
    if (m_known.place != block.place || m_known.bits_per_carrier != block.bits_per_carrier)
    {
        m_known.place = block.place;
        m_known.bits_per_carrier = block.bits_per_carrier;
        m_known.right = 0;
    }
    std::vector<uint8_t>& content = m_known.content;
    content.resize(static_cast<size_t>(words) * kInfoBytes);
    if (m_filling_way.pays())
    {
        m_filling.begin(static_cast<size_t>(words));
        withBits(block.bits_per_carrier, [&](auto constant) { fillFilling<decltype(constant)::value / 2>(places); });
        const uint64_t filled = m_filling.correct();
        if (m_known.right == 0)
        {
            m_filling.information(content.data());
        }
        else if ((filled & ~m_known.right) != 0)
        {
            m_filled_content.resize(content.size());
            m_filling.information(m_filled_content.data());
            for (uint64_t left = filled & ~m_known.right; left != 0; left &= left - 1)
            {
                const size_t at = static_cast<size_t>(std::countr_zero(left)) * kInfoBytes;
                std::copy_n(&m_filled_content[at], kInfoBytes, &content[at]);
            }
        }
        m_known.right |= filled;
        // It costs as much as some words of the other way.
        m_filling_way.tried(std::popcount(filled) * 5 >= words);
    }
    int failures = 0;
    const int8_t* left_word = nullptr;
    for (int word = 0; word < words; word++)
    {
        if ((m_known.right >> word & 1) != 0)
        {
            continue;
        }
        if (left_word == nullptr)
        {
            withBits(block.bits_per_carrier, [&](auto constant) { collectWords<decltype(constant)::value / 2>(places, all_words & ~m_known.right); });
            left_word = m_left_words.data();
        }
        std::copy_n(left_word, kCodeBits, m_ldpc.bits());
        left_word += kCodeBits;
        if (m_ldpc.correct(kMostRounds))
        {
            m_known.right |= uint64_t{1} << word;
            m_ldpc.information(&content[static_cast<size_t>(word) * kInfoBytes]);
        }
        else
        {
            failures++;
        }
        // It takes long to find out that a word cannot be corrected, and when there are many, the next way will not get
        // them all.
        if (failures == kMostBadWords)
        {
            break;
        }
    }
    block.words = std::popcount(m_known.right);
    if (m_known.right == all_words)
    {
        // The next block has none of them.
        m_known.place = -1;
        // As pointers: with the vectors themselves the compiler goes byte by byte, which took 2 % of all time.
        uint8_t* const to = content.data();
        const uint8_t* const mask = scrambler.data();
        for (size_t at = 0; at < static_cast<size_t>(words) * kInfoBytes; at++)
        {
            to[at] ^= mask[at];
        }
        block.complete = readContent(content, block);
    }
}

//===================================================================================
//===================================================================================
// Fills m_left_words with the words of the mask `which`, all in one pass.
template <size_t kVectors>
void RecordingDecoder::collectWords(const std::vector<LinePlace>& places, uint64_t which)
{
    constexpr size_t kParts = 2 * kVectors;
    constexpr size_t kStretch = kCodeBits / kParts;
    constexpr size_t kAtOnce = 16;
    const auto count = static_cast<size_t>(std::popcount(which));
    std::array<Bytes, kVectors> wanted = {};
    for (size_t n = 0; n < count; n++, which &= which - 1)
    {
        wanted[n / kAtOnce][n % kAtOnce] = static_cast<int8_t>(std::countr_zero(which));
    }
    // 16 words side by side, then the next 16.
    const size_t groups = (count + kAtOnce - 1) / kAtOnce;
    m_left_by_bit.resize(groups * kCodeBits * kAtOnce);
    TurnedLines<kVectors> turned(m_has_row);
    const LinePlace* place = places.data();
    for (size_t part = 0; part < kParts; part++)
    {
        for (size_t line = 0; line < kStretch; line += turned.kLines)
        {
            turned.take(&m_quantized[part * kStretch * kVectors * 16], kStretch, line, m_has_row);
            for (size_t n = 0; n < turned.kLines; n++, place++)
            {
                const int8_t* const from = turned.words(n, place->stretch);
                int8_t* to = &m_left_by_bit[place->bit * kAtOnce];
                for (size_t group = 0; group < groups; group++, to += kCodeBits * kAtOnce)
                {
                    stored(to, bytesAt<kVectors>(from, wanted[group]));
                }
            }
        }
    }
    m_left_words.resize(count * kCodeBits);
    for (size_t first = 0; first < count; first += kAtOnce)
    {
        const size_t words = std::min(kAtOnce, count - first);
        for (size_t bit = 0; bit < kCodeBits; bit += kAtOnce)
        {
            std::array<Bytes, kAtOnce> rows;
            for (size_t n = 0; n < kAtOnce; n++)
            {
                rows[n] = loaded<Bytes>(&m_left_by_bit[(first * kCodeBits + (bit + n) * kAtOnce)]);
            }
            transpose(rows);
            for (size_t n = 0; n < words; n++)
            {
                stored(&m_left_words[(first + n) * kCodeBits + bit], rows[n]);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// A block consists of records of 288 bytes that all begin alike: number of the block, length of the video in bytes, its
// start in 32nds of a byte, a mark. Behind that they hold the messages, then the video, then zeros.
bool RecordingDecoder::readContent(const std::vector<uint8_t>& content, Block& block)
{
    const size_t records = content.size() / kRecordSize;
    for (size_t r = 1; r < records; r++)
    {
        if (std::memcmp(content.data(), &content[r * kRecordSize], kRecordHeader) != 0)
        {
            return false;
        }
    }
    if (content[7] != kRecordMark)
    {
        return false;
    }
    const size_t length = static_cast<size_t>(content[1] << 8 | content[2]);
    const size_t start = (static_cast<uint32_t>(content[3]) << 24 | static_cast<uint32_t>(content[4]) << 16 | static_cast<uint32_t>(content[5]) << 8 | content[6]) / 32;
    std::vector<uint8_t> data;
    data.reserve(records * (kRecordSize - kRecordHeader));
    for (size_t r = 0; r < records; r++)
    {
        const auto record = content.begin() + static_cast<ptrdiff_t>(r * kRecordSize);
        data.insert(data.end(), record + kRecordHeader, record + kRecordSize);
    }
    if (start > data.size() || length > data.size() - start ||
        std::any_of(data.begin() + static_cast<ptrdiff_t>(start + length), data.end(), [](uint8_t byte) { return byte != 0; }))
    {
        return false;
    }
    block.number = content[0];
    block.messages.assign(data.begin(), data.begin() + static_cast<ptrdiff_t>(start));
    block.video.assign(data.begin() + static_cast<ptrdiff_t>(start), data.begin() + static_cast<ptrdiff_t>(start + length));
    return true;
}

//===================================================================================
//===================================================================================
Reception RecordingDecoder::decode(const uint64_t* samples, size_t count, std::optional<double> offset)
{
    Reception result;
    m_antennas = 2;
    m_is_piece = false;
    m_known.place = -1;
    resample(samples, count, result.levels);
    m_count = m_re[0].size();
    return decodeSamples(std::move(result), offset, std::nullopt);
}

//===================================================================================
//===================================================================================
Reception RecordingDecoder::decodePiece(const uint64_t* words, std::optional<double> offset, std::optional<double> start, PieceFormat format)
{
    if (m_unfolder == nullptr)
    {
        m_unfolder = std::make_unique<Unfolder>();
    }
    m_known.place = -1;
    m_antennas = format == PieceFormat::OneAntenna ? 1 : 2;
    for (size_t antenna = 0; antenna < m_antennas; antenna++)
    {
        m_piece_re[antenna].resize(Unfolder::kOut);
        m_piece_im[antenna].resize(Unfolder::kOut);
    }
    m_is_piece = true;
    m_count = Unfolder::kOut;
    Reception result;
    if (format == PieceFormat::OneAntenna)
    {
        m_unfolder->unfoldOne(words, m_offset_mhz, {m_piece_re[0].data(), m_piece_im[0].data()}, m_piece_scales[0], result.levels[0]);
        return decodeSamples(std::move(result), offset, start);
    }
    const auto isRead = [](const Reception& reception)
    {
        return reception.answer || std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; });
    };
    const auto readWith = [&](size_t antenna)
    {
        Reception quick;
        m_antennas = 1;
        m_unfolder->unfoldAntenna(words, antenna, m_offset_mhz, {m_piece_re[0].data(), m_piece_im[0].data()}, m_piece_scales[0], quick.levels[antenna]);
        quick.levels[1 - antenna] = Unfolder::level(words, 1 - antenna);
        quick = decodeSamples(std::move(quick), offset, start, true);
        quick.one_antenna = true;
        m_antennas = 2;
        return quick;
    };
    const bool is_known = offset && start;
    if (is_known && m_one_antenna_way.isNext())
    {
        m_both_left = true;
        Reception quick = readWith(m_one_antenna_way.antenna());
        m_both_left = false;
        const bool worked = isRead(quick);
        m_one_antenna_way.tried(worked);
        if (worked)
        {
            return quick;
        }
        result.second_try = true;
    }
    m_unfolder->unfold(words, m_offset_mhz, {{{m_piece_re[0].data(), m_piece_im[0].data()}, {m_piece_re[1].data(), m_piece_im[1].data()}}}, m_piece_scales, result.levels);
    m_pilot_error = {};
    result = decodeSamples(std::move(result), offset, start);
    const size_t current = m_one_antenna_way.antenna();
    const size_t other = 1 - current;
    // Both antennas may decode every block while one needs many more soft LDPC rounds. Use the
    // regular dual-antenna samples to choose between them, with a margin for measurement noise.
    constexpr float kSwitchRatio = 1.08f;
    if (is_known && !result.second_try && !result.answer && isRead(result) && m_last_bits == 6 &&
        m_pilot_error[current] > kSwitchRatio * m_pilot_error[other])
    {
        m_one_antenna_way.prefer(other);
    }
    // One that has nothing but noise can spoil what the other one receives. Nothing fits then, and the other one alone got
    // 13 of 20 such pieces through, but only 1 in 40 of the others.
    constexpr float kSpoiledDb = -6.0f;
    const bool spoiled = std::any_of(result.blocks.begin(), result.blocks.end(), [](const Block& block) { return block.error_db > kSpoiledDb; });
    // A failed quick pass switches antennas but skips channel refinement. When just one word is
    // missing, refining the original antenna can recover it even after the combined pass failed.
    const bool last_word = result.second_try && m_pilot_error[other] < m_pilot_error[current] &&
        std::any_of(result.blocks.begin(), result.blocks.end(), [](const Block& block)
        {
            return block.bits_per_carrier == 6 && block.words == 6 * kWordsPerBit - 1;
        });
    if (is_known && result.synced && !isRead(result) && (spoiled || m_rescue_way.pays()))
    {
        Reception quick = readWith(current);
        if (last_word && !isRead(quick))
        {
            quick = readWith(other);
        }
        const bool worked = isRead(quick);
        m_rescue_way.tried(worked);
        if (worked)
        {
            quick.second_try = true;
            return quick;
        }
    }
    return result;
}

//===================================================================================
//===================================================================================
// How many of the received symbols belong to the block at this place of the burst.
int RecordingDecoder::symbolsIn(const Match& match, int place) const
{
    const int first = kHeaderSymbols + place * kBlockSymbols;
    return static_cast<int>(std::count_if(m_symbols.begin(), m_symbols.begin() + static_cast<ptrdiff_t>(m_symbol_count), [&](const Symbol& symbol)
    {
        const int row = match.symbol + symbol.place.number;
        return row >= first && row < first + kBlockSymbols;
    }));
}

//===================================================================================
//===================================================================================
// The place in the burst of the block with enough symbols to be tried.
std::optional<int> RecordingDecoder::placeOf(const Match& match) const
{
    for (int place = 0; place < kBlocks; place++)
    {
        if (symbolsIn(match, place) >= kSymbolsNeeded)
        {
            return place;
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// From the signal at 22.4 MS/s to the blocks. `result` has the levels.
Reception RecordingDecoder::decodeSamples(Reception result, std::optional<double> offset, std::optional<double> expected, bool quick)
{
    result.blocks.clear();
    size_t start = 0;
    double part = 0.0;
    if (expected)
    {
        const double symbols = *expected * kUp / kDown / kSymbolSize;
        const auto near = static_cast<size_t>(std::lround((symbols - std::floor(symbols)) * kSymbolSize)) % kSymbolSize;
        result.repetition = findSymbols(near, start, part);
        // At the edge of what was looked at the best place is probably further away.
        constexpr size_t kEdge = 8;
        const size_t from_edge = (start + kSymbolSize + kNearStart - near) % kSymbolSize;
        if (result.repetition < kLeastRepetition || from_edge < kEdge || from_edge > 2 * kNearStart - kEdge)
        {
            expected.reset();
        }
    }
    if (!expected)
    {
        result.repetition = findSymbols(std::nullopt, start, part);
    }
    if (result.repetition < kLeastRepetition)
    {
        return result;
    }
    placeSymbols(start);
    m_fft.setOffset(part);
    if (m_symbol_count < kLeastSymbols)
    {
        return result;
    }

    // The part of the offset jumps by a whole carrier when it passes half of one; the known offset tells where it is.
    Match match;
    // When all is known already, each symbol goes from its samples to its points at once, and its pilots are only checked on
    // the way. The spectra of all symbols are 260 KB, for which there is no room in the cache: the four threads of a
    // Raspberry Pi 4 share 1 MB, and waited for the memory during more than a third of the time.
    bool one_pass = offset && expected && m_layout_proven;
    if (one_pass)
    {
        match.layout = m_last_layout;
        match.shift = static_cast<int>(std::lround(*offset - part));
        match.symbol = static_cast<int>(std::lround((m_first_start - *expected * kUp / kDown) / kSymbolSize));
        one_pass = placeOf(match).has_value();
    }
    if (quick && !one_pass)
    {
        return result;
    }
    if (one_pass)
    {
        // Until the pilots were seen.
        match.quality = kLeastPilots;
    }
    else if (offset)
    {
        transformSymbols();
        const int shift = static_cast<int>(std::lround(*offset - part));
        if (expected)
        {
            match = findKnownPilots(shift, static_cast<int>(std::lround((m_first_start - *expected * kUp / kDown) / kSymbolSize)));
        }
        if (match.quality < kLeastPilots)
        {
            match = findKnownPilots(shift, std::nullopt);
        }
    }
    else
    {
        transformSymbols();
        match = searchPilots();
        m_layout_proven = false;
        m_senders = Senders::Unknown;
    }
    result.pilots = match.quality;
    result.synced = match.quality >= kLeastPilots;
    if (!result.synced)
    {
        return result;
    }
    m_last_layout = match.layout;
    result.offset = match.shift + part;
    result.burst_start = (static_cast<double>(m_first_start) - static_cast<double>(match.symbol) * kSymbolSize) * kDown / kUp;

    float shapes = 0.0f;
    int measured = 0;
    for (int place = 0; place < kBlocks; place++)
    {
        const int first = kHeaderSymbols + place * kBlockSymbols;
        const int symbols = symbolsIn(match, place);
        // The repeated BPSK reply can yield its ID from six symbols while the adapter
        // is still aligning its capture window. Video needs the usual eight.
        if (symbols < (m_read_replies ? 6 : kSymbolsNeeded))
        {
            continue;
        }
        Block best;
        // The pilots alone are enough for a good signal; only a block that does not come out right is worth the refining,
        // and the other modulations. When nearly every block needs it, trying without is only lost time.
        const std::array<std::pair<int, bool>, 4> ways = {{{m_last_bits, false}, {m_last_bits, true}, {m_last_bits == 6 ? 4 : 6, true}, {m_last_bits == 2 ? 4 : 2, true}}};
        QuickWay& plain_way = quick ? m_plain_quick_way : m_plain_way;
        const bool plain_pays = plain_way.pays();
        // With a weak signal the other modulations took as long as the right one, for each block that was lost anyway.
        const bool others_pay = !quick && (!m_asked_bits || (m_unread_pieces >= kUnreadUntilOthers && m_other_bits_way.pays()));
        bool has_shape = false;
        // Whether both antennas of the VTX send. That is looked at again only when blocks do not come out right, as it takes
        // time. To take one for two does no harm, it only costs more.
        bool both = m_senders == Senders::Both;
        if (match.layout == Layout::OneAntenna)
        {
            both = false;
        }
        else if (!quick && (m_senders == Senders::Unknown || m_unread_pieces >= kUnreadUntilOthers))
        {
            both = isFromBothAntennas(match, first, !one_pass);
        }
        Halves halves;
        for (const auto& [bits, refine] : ways)
        {
            const bool other = bits != m_last_bits && (quick || bits != m_asked_bits);
            // The refining is only for one antenna.
            const bool useless = both ? refine && bits == m_last_bits : !refine && !plain_pays;
            if (useless || (other && !others_pay))
            {
                continue;
            }
            if (has_shape && std::exchange(one_pass, false))
            {
                // The second way needs the spectra again.
                transformSymbols();
            }
            Block block;
            block.place = place;
            block.symbols = symbols;
            block.bits_per_carrier = bits;
            // The replies are read from the points of the other way.
            const bool half = one_pass && m_half != nullptr && !refine && !both && !m_read_replies;
            if (half)
            {
                m_half->setOffset(part);
            }
            m_sizes = {};
            float half_sizes = 0.0f;
            size_t usable = 0;
            float errors = 0.0f;
            int counted = 0;
            float fits = 0.0f;
            halves = {};
            m_pair.symbols = 0;
            for (size_t s = 0; s < m_symbol_count; s++)
            {
                const int burst_symbol = match.symbol + m_symbols[s].place.number;
                if (burst_symbol < first || burst_symbol >= first + kBlockSymbols)
                {
                    continue;
                }
                if (half)
                {
                    const size_t from = m_symbols[s].place.from;
                    const int first_carrier = match.shift + kMiddle - kCarriers / 2;
                    for (size_t antenna = 0; antenna < m_antennas; antenna++)
                    {
                        m_half->transform(antenna, &m_piece_re[antenna][from], &m_piece_im[antenna][from], m_piece_scales[antenna]);
                        m_half->takePilots(antenna, pilotPlaces(match.layout, burst_symbol).data(), first_carrier, m_pilots.re[antenna].data(), m_pilots.im[antenna].data());
                    }
                    measureTurns(m_pilots, m_turns);
                    fits += fitOf(m_turns, match.layout, burst_symbol);
                }
                else if (one_pass)
                {
                    transformSymbol(m_symbols[s].place, m_passing);
                    measureTurns(m_passing, match.layout, burst_symbol, match.shift, m_turns);
                    fits += fitOf(m_turns, match.layout, burst_symbol);
                }
                const Symbol& symbol = one_pass ? m_passing : m_symbols[s];
                float error = 1.0f;
                float shape = 0.0f;
                if (both)
                {
                    if (!one_pass)
                    {
                        measureTurns(symbol, match.layout, burst_symbol, match.shift, m_turns);
                    }
                    addHalves(m_turns, match.layout, burst_symbol, halves);
                    addToPair(symbol, match, burst_symbol);
                    const int row = burst_symbol - first;
                    if (row % 2 == 0 && s + 1 < m_symbol_count)
                    {
                        continue;
                    }
                    // Half a pair at an end of the recording is enough with two receiving antennas.
                    if (std::exchange(m_pair.symbols, 0) == 2 || m_antennas == 2)
                    {
                        separatePair(rowOf(match.layout, burst_symbol), row / 2 * 2, bits, &m_points[usable], errors, shape);
                        withBits(bits, [&](auto constant)
                        {
                            addSizes<decltype(constant)::value>(m_points[usable]);
                            addSizes<decltype(constant)::value>(m_points[usable + 1]);
                        });
                        usable += 2;
                        counted += 2;
                        shapes += has_shape ? 0.0f : 2.0f * shape;
                        measured += has_shape ? 0 : 2;
                    }
                    continue;
                }
                counted++;
                Points& points = m_points[usable];
                if (half ? !equalizeHalf(m_pilots, m_symbols[s].place, match, burst_symbol, bits, m_half_points[usable], error, shape, half_sizes)
                         : !equalize(symbol, match, burst_symbol, bits, refine, points, error, shape))
                {
                    errors += error;
                    continue;
                }
                errors += error;
                if (!has_shape)
                {
                    shapes += shape;
                    measured++;
                }
                int row = burst_symbol - first;
                std::array<float, 2> signs = {1.0f, 1.0f};
                if (m_silent_comb >= 0)
                {
                    // A pair of symbols carries the same two symbols of data at both antennas, at one of them in the
                    // other order and mirrored. Which of the two is silent changes with the carriers of the pilots.
                    const PairOrder order = pairOrderOf(rowOf(match.layout, burst_symbol), row);
                    const size_t sent = m_silent_comb == 0 ? 1 : 0;
                    if (row % 2 != 0)
                    {
                        signs = {order.signs[sent], -order.signs[sent]};
                    }
                    row = row / 2 * 2 + static_cast<int>(order.which[sent]);
                }
                if (half)
                {
                    std::copy(signs.begin(), signs.end(), m_half_points[usable].signs);
                    m_half_points[usable++].row = row;
                    continue;
                }
                points.signs = signs;
                points.row = row;
                withBits(bits, [&](auto constant) { addSizes<decltype(constant)::value>(points); });
                usable++;
            }
            if (one_pass)
            {
                result.pilots = pilotQuality(fits, symbols);
                if (result.pilots < kLeastPilots)
                {
                    // The burst is not where it was expected.
                    result.synced = false;
                    return quick ? result : decodeSamples(std::move(result), offset, std::nullopt);
                }
            }
            // It is the same whatever is done with the points.
            has_shape = true;
            block.error_db = counted > 0 ? 10.0f * std::log10(errors / static_cast<float>(counted)) : 0.0f;
            // To try all ways took so long that the threads were 250 ms behind when the video began, and its first blocks
            // were lost.
            const auto isAnswerAt = [&](size_t n) { return half ? isAnswer(m_half_points[n]) : isAnswer(m_points[n]); };
            if (usable > 0 && isAnswerAt(0) && isAnswerAt(usable - 1))
            {
                result.answer = true;
                if (m_read_replies)
                {
                    readReply(usable, block);
                }
                best = std::move(block);
                break;
            }
            if (symbols < kSymbolsNeeded)
            {
                break;
            }
            if (usable > 0)
            {
                if (half)
                {
                    takeHalfBits(usable, bits, half_sizes / static_cast<float>(usable));
                }
                else
                {
                    withBits(bits, [this, usable](auto constant) { takeBits<decltype(constant)::value>(usable); });
                }
                correct(block);
            }
            if (!refine && !both)
            {
                plain_way.tried(block.complete);
                if (!block.complete)
                {
                    if (quick && m_both_left)
                    {
                        // Refined, it often comes out right with one antenna, but only word by word: 11 ms on a
                        // Raspberry Pi 4, and the pictures behind it were late. Both antennas together need 4 ms.
                        break;
                    }
                    continue;
                }
            }
            if (other)
            {
                m_other_bits_way.tried(block.words > 0);
            }
            if (bits == m_last_bits || block.words > best.words)
            {
                best = std::move(block);
            }
            // With some words right the modulation is, and the block is just damaged.
            if (best.words > 0)
            {
                break;
            }
        }
        if (best.complete)
        {
            m_unread_pieces = 0;
            m_last_bits = best.bits_per_carrier;
            m_layout_proven = true;
            m_senders = both && areBothSent(halves) ? Senders::Both : Senders::One;
        }
        else if (!quick)
        {
            m_unread_pieces++;
        }
        result.blocks.push_back(std::move(best));
    }
    result.shape = measured > 0 ? shapes / static_cast<float>(measured) : 0.0f;
    return result;
}

} // namespace gs::avatar
