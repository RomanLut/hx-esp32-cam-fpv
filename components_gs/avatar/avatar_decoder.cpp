#include "avatar_decoder.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <cstring>
#include <numbers>
#include <type_traits>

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
// Of the error correction, for a channel that was refined and for one that is only as good as the pilots tell. The second
// one is still refined when that is not enough.
constexpr int kMostRounds = 25;
constexpr int kPlainRounds = 12;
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
// Between two pilots there are 8 carriers with data, 16 at most around the middle.
inline void copyRun(const float* from, float* to)
{
    std::memcpy(to, from, kSpare * sizeof(float));
}

//===================================================================================
//===================================================================================
// Leaves the pilots out. Each run overwrites what the one before it wrote too much.
inline void takeData(const Row& row, const CarrierValues& from, DataValues& to)
{
    copyRun(from.data(), to.data());
    for (size_t k = 0; k < kPilots; k++)
    {
        copyRun(&from[row.pilots[k] + 1u], &to[row.pilots[k] - k]);
    }
}

//===================================================================================
//===================================================================================
// The other way round. The places of the pilots get no useful values.
inline void putData(const Row& row, const DataValues& from, PaddedValues& to)
{
    copyRun(from.data(), to.data());
    for (size_t k = 0; k < kPilots; k++)
    {
        copyRun(&from[row.pilots[k] - k], &to[row.pilots[k] + 1u]);
    }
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
    : m_offset_mhz(offset_mhz), m_taps(resamplerTaps())
{
}

//===================================================================================
//===================================================================================
// Where correct() finds the bits of the first code word of a block, in the order of the air. The groups of bits of the
// n-th word lie kCodeBits / bits_per_carrier * n groups behind those of the first one, going round at the end.
const std::vector<RecordingDecoder::BitPlace>& RecordingDecoder::placesOf(int bits_per_carrier)
{
    std::vector<BitPlace>& places = m_places[static_cast<size_t>(bits_per_carrier / 2 - 1)];
    if (places.empty())
    {
        const int words = kWordsPerBit * bits_per_carrier;
        const int groups_of_word = kCodeBits / bits_per_carrier;
        places.resize(kCodeBits);
        for (int i = 0; i < kCodeBits; i++)
        {
            const int place = placeOnAir(i, bits_per_carrier);
            const int carrier = place / bits_per_carrier % kDataCarriers;
            // takeBits() has the carriers the other way round, as they are filled that way.
            const int group = place / (kDataCarriers * bits_per_carrier) * kDataCarriers + kDataCarriers - 1 - carrier;
            const int line = place % bits_per_carrier * groups_of_word + group % groups_of_word;
            places[static_cast<size_t>(i)] = {static_cast<uint32_t>(line * words), static_cast<uint16_t>(group / groups_of_word), static_cast<uint16_t>(bitOfWord(i))};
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
    const size_t count = m_re[0].size();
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
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        for (size_t s = 0; s < symbols; s++)
        {
            const float* __restrict re = &m_re[antenna][s * kSymbolSize];
            const float* __restrict im = &m_im[antenna][s * kSymbolSize];
            for (const auto& [from, until] : parts)
            {
                for (size_t n = from; n < until; n += 4)
                {
                    const Four r = load(re + n);
                    const Four i = load(im + n);
                    const Four late_r = load(re + n + kFftSize);
                    const Four late_i = load(im + n + kFftSize);
                    store(&same_re[n], load(&same_re[n]) + r * late_r + i * late_i);
                    store(&same_im[n], load(&same_im[n]) + r * late_i - i * late_r);
                    store(&power[n], load(&power[n]) + all(0.5f) * (r * r + i * i + late_r * late_r + late_i * late_i));
                }
            }
        }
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
// Spectra of all symbols that are there as a whole, without the part of the offset that is less than a carrier.
void RecordingDecoder::transformSymbols(size_t start, double offset)
{
    const int count = static_cast<int>(m_re[0].size());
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
        if (m_symbols.size() == m_symbol_count)
        {
            Symbol symbol = {};
            for (size_t antenna = 0; antenna < 2; antenna++)
            {
                symbol.re[antenna].resize(kFftSize);
                symbol.im[antenna].resize(kFftSize);
            }
            m_symbols.push_back(std::move(symbol));
        }
        Symbol& symbol = m_symbols[m_symbol_count++];
        symbol.number = number - first;
        symbol.early = begins + kPrefix - from;

        // The turn of the offset, eight samples at a time. Half a turn more with each sample brings the negative
        // carriers to the front.
        constexpr int kStep = 8;
        alignas(16) std::array<float, kStep> first_re = {};
        alignas(16) std::array<float, kStep> first_im = {};
        const double angle = -2.0 * std::numbers::pi * offset / kFftSize;
        for (int k = 0; k < kStep; k++)
        {
            const double sign = k % 2 == 0 ? 1.0 : -1.0;
            first_re[static_cast<size_t>(k)] = static_cast<float>(sign * std::cos(angle * k));
            first_im[static_cast<size_t>(k)] = static_cast<float>(sign * std::sin(angle * k));
        }
        const Four step_re = all(static_cast<float>(std::cos(angle * kStep)));
        const Four step_im = all(static_cast<float>(std::sin(angle * kStep)));
        std::array<Four, 2> turn_re = {load(&first_re[0]), load(&first_re[4])};
        std::array<Four, 2> turn_im = {load(&first_im[0]), load(&first_im[4])};
        const std::array<const float*, 2> in_re = {&m_re[0][static_cast<size_t>(from)], &m_re[1][static_cast<size_t>(from)]};
        const std::array<const float*, 2> in_im = {&m_im[0][static_cast<size_t>(from)], &m_im[1][static_cast<size_t>(from)]};
        const std::array<float*, 2> out_re = {symbol.re[0].data(), symbol.re[1].data()};
        const std::array<float*, 2> out_im = {symbol.im[0].data(), symbol.im[1].data()};
        for (size_t n = 0; n < kFftSize; n += kStep)
        {
            for (size_t part = 0; part < 2; part++)
            {
                const size_t at = n + 4 * part;
                const Four t_re = turn_re[part];
                const Four t_im = turn_im[part];
                for (size_t antenna = 0; antenna < 2; antenna++)
                {
                    const Four r = load(in_re[antenna] + at);
                    const Four i = load(in_im[antenna] + at);
                    store(out_re[antenna] + at, r * t_re - i * t_im);
                    store(out_im[antenna] + at, r * t_im + i * t_re);
                }
                turn_re[part] = t_re * step_re - t_im * step_im;
                turn_im[part] = t_re * step_im + t_im * step_re;
            }
        }
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            m_fft.transform(out_re[antenna], out_im[antenna]);
        }
    }
}

//===================================================================================
//===================================================================================
// Compares the pilots of all symbols with what each symbol of a burst has. Only neighbours of the same half of the
// pilots are compared with each other, so neither the channel nor a second antenna that is silent matters. `expected` is
// the symbol of the burst that the first received one should be; the others are not tried then.
RecordingDecoder::Match RecordingDecoder::findPilots(Layout layout, int shift, std::optional<int> expected) const
{
    // How the received pilots turn from each one to the next. There are only three sets of places for them, so all
    // symbols of a burst can be compared with the same turns.
    constexpr size_t kPlaces = 9;
    struct Turns
    {
        bool known = false;
        std::array<float, 2> power = {1e-9f, 1e-9f};
        // For each half of the pilots and each antenna.
        std::array<std::array<std::array<float, kHalfPilots>, 2>, 2> re;
        std::array<std::array<std::array<float, kHalfPilots>, 2>, 2> im;
    };
    std::vector<std::array<float, kBurstSymbols>> fits(m_symbol_count);
    for (size_t s = 0; s < m_symbol_count; s++)
    {
        const Symbol& symbol = m_symbols[s];
        std::array<Turns, kPlaces> all_turns;
        const int from = expected ? std::clamp(*expected + symbol.number, 0, kBurstSymbols - 1) : 0;
        const int until = expected ? from + 1 : kBurstSymbols;
        for (int burst_symbol = from; burst_symbol < until; burst_symbol++)
        {
            const Row& known = rowOf(layout, burst_symbol);
            Turns& turns = all_turns[known.pilots[0]];
            if (!turns.known)
            {
                turns.known = true;
                const std::array<uint16_t, kPilots>& places = pilotPlaces(layout, burst_symbol);
                for (size_t antenna = 0; antenna < 2; antenna++)
                {
                    const float* from_re = &symbol.re[antenna][static_cast<size_t>(shift + kMiddle - kCarriers / 2)];
                    const float* from_im = &symbol.im[antenna][static_cast<size_t>(shift + kMiddle - kCarriers / 2)];
                    for (size_t half = 0; half < 2; half++)
                    {
                        // One more, for the neighbour of the last one.
                        alignas(16) std::array<float, kHalfPilots + 4> re = {};
                        alignas(16) std::array<float, kHalfPilots + 4> im = {};
                        for (size_t k = 0; k < kHalfPilots; k++)
                        {
                            const size_t at = places[2 * k + half];
                            re[k] = from_re[at];
                            im[k] = from_im[at];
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
            // Each half of the pilots by itself. Only one is sent by a transmitter with one antenna, the other is noise.
            const size_t half = turns.power[1] > turns.power[0] ? 1 : 0;
            const std::array<float, kHalfPilots>& steps = pilotSteps(layout, burst_symbol)[half];
            float same = 0.0f;
            for (size_t antenna = 0; antenna < 2; antenna++)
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
            fits[s][static_cast<size_t>(burst_symbol)] = same / turns.power[half];
        }
    }
    Match best;
    best.layout = layout;
    best.shift = shift;
    const int last = m_symbols[m_symbol_count - 1].number;
    constexpr int kLeastSymbols = 4;
    for (int first = kLeastSymbols - 1 - last; first <= kBurstSymbols - kLeastSymbols; first++)
    {
        float sum = 0.0f;
        int inside = 0;
        for (size_t s = 0; s < m_symbol_count; s++)
        {
            const int row = first + m_symbols[s].number;
            if (row >= 0 && row < kBurstSymbols)
            {
                sum += fits[s][static_cast<size_t>(row)];
                inside++;
            }
        }
        // Few symbols fit by chance more easily than many.
        const float quality = inside >= kLeastSymbols ? sum / static_cast<float>(inside + 1) : 0.0f;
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
            for (size_t antenna = 0; antenna < 2; antenna++)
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
    constexpr float kStep = 8.0f;
    const Four step_re = all(std::cos(slope * kStep));
    const Four step_im = all(std::sin(slope * kStep));
    for (size_t half = 0; half < 2; half++)
    {
        const size_t begin = half * kCarriers / 2;
        const int first = carrierNumber(static_cast<int>(begin));
        std::array<Four, 2> turn_re;
        std::array<Four, 2> turn_im;
        for (size_t k = 0; k < 8; k++)
        {
            const float angle = slope * (static_cast<float>(first) + static_cast<float>(k));
            turn_re[k / 4][k % 4] = std::cos(angle);
            turn_im[k / 4][k % 4] = std::sin(angle);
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
    // With a place for carrier 0, which is not in use.
    std::array<std::array<float, kCarriers + 1 + kSpare>, 2> lines;
    const size_t count = kPilots / pilot_step;
    const auto placeOf = [&](size_t k) { return static_cast<size_t>(carrierNumber(row.pilots[first_pilot + k * pilot_step]) + kCarriers / 2); };
    const size_t first = placeOf(0);
    const size_t last = placeOf(count - 1);
    // All pilots have this distance but for the two around the middle.
    const size_t usual_width = placeOf(1) - first;
    const float usual_part = 1.0f / static_cast<float>(usual_width);
    for (size_t part = 0; part < 2; part++)
    {
        std::fill_n(lines[part].begin(), first, values[part][0]);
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
            float* line = lines[part].data() + from;
            for (size_t n = 0; n < width; n += 4)
            {
                store(line + n, points);
                points += steps;
            }
        }
        from = until;
    }
    constexpr size_t kHalf = kCarriers / 2;
    for (size_t part = 0; part < 2; part++)
    {
        // The lines may have written behind the last pilot.
        std::fill_n(lines[part].begin() + static_cast<ptrdiff_t>(last), kCarriers + 1 - last, values[part][count - 1]);
        std::copy_n(lines[part].begin(), kHalf, to[part].begin());
        std::copy_n(lines[part].begin() + kHalf + 1, kHalf, to[part].begin() + kHalf);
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
    // How much this antenna counts.
    float trust = 0.0f;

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
// Both antennas together, each by how well it receives: the points of the data, without the sign that each carrier has,
// and one divided by the power of each.
void combine(const std::array<Share, 2>& shares, const Row& row, DataValues& point_re, DataValues& point_im, DataValues& inverse_power)
{
    CarrierValues all_re;
    CarrierValues all_im;
    CarrierValues all_inverse;
    const Four trust_a = all(shares[0].trust);
    const Four trust_b = all(shares[1].trust);
    for (size_t n = 0; n < kCarriers; n += 4)
    {
        const Four power = trust_a * load(&shares[0].power[n]) + trust_b * load(&shares[1].power[n]);
        const Four inverse = inverseOf(larger(power, all(1e-9f)));
        store(&all_re[n], (trust_a * load(&shares[0].re[n]) + trust_b * load(&shares[1].re[n])) * inverse);
        store(&all_im[n], (trust_a * load(&shares[0].im[n]) + trust_b * load(&shares[1].im[n])) * inverse);
        store(&all_inverse[n], inverse);
    }
    takeData(row, all_re, point_re);
    takeData(row, all_im, point_im);
    takeData(row, all_inverse, inverse_power);
    for (size_t d = 0; d < kDataCarriers; d += 4)
    {
        const Four signs = load(&row.data_signs[d]);
        store(&point_re[d], load(&point_re[d]) * signs);
        store(&point_im[d], load(&point_im[d]) * signs);
    }
}

//===================================================================================
//===================================================================================
// One divided by the number of values that SumAround adds up for each data carrier.
const std::array<float, kDataCarriers>& inverseCounts()
{
    static const auto s_inverse = []
    {
        std::array<float, kDataCarriers> inverse;
        for (int d = 0; d < kDataCarriers; d++)
        {
            inverse[static_cast<size_t>(d)] = 1.0f / static_cast<float>(std::min(d + kSmoothReach, kDataCarriers - 1) - std::max(d - kSmoothReach, 0) + 1);
        }
        return inverse;
    }();
    return s_inverse;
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

} // namespace

//===================================================================================
//===================================================================================
// Finds out how the channel changed each carrier and takes that back: first from the pilots, then, with `refine` and
// unless that is good enough already, from all carriers, as most of the points can be told by then. Both antennas are
// added up by how well they receive. Leaves the points of the data in `points`. False when the symbol is no use.
bool RecordingDecoder::equalize(const Symbol& symbol, const Match& match, int burst_symbol, int bits_per_carrier, bool refine, Points& points, float& error, float& shape)
{
    const Row& row = rowOf(match.layout, burst_symbol);

    // Which half of the pilots is sent, by the number of places where one is much stronger than its neighbour.
    m_silent_comb = -1;
    if (match.layout == Layout::TwoAntennas)
    {
        std::array<int, 2> stronger = {};
        for (size_t k = 0; k < kPilots; k += 2)
        {
            std::array<float, 2> power = {};
            for (size_t half = 0; half < 2; half++)
            {
                const size_t at = static_cast<size_t>(carrierNumber(row.pilots[k + half]) + match.shift + kMiddle);
                for (size_t antenna = 0; antenna < 2; antenna++)
                {
                    power[half] += symbol.re[antenna][at] * symbol.re[antenna][at] + symbol.im[antenna][at] * symbol.im[antenna][at];
                }
            }
            constexpr float kMuch = 4.0f;
            stronger[0] += power[0] > kMuch * power[1] ? 1 : 0;
            stronger[1] += power[1] > kMuch * power[0] ? 1 : 0;
        }
        const size_t sent = stronger[1] > stronger[0] ? 1 : 0;
        if (stronger[sent] < kPilots / 2 / 2)
        {
            return false;
        }
        m_silent_comb = 1 - static_cast<int>(sent);
    }
    const size_t first_pilot = m_silent_comb == 0 ? 1 : 0;
    const size_t pilot_step = m_silent_comb < 0 ? 1 : 2;
    const size_t pilots = kPilots / pilot_step;
    const float spacing = 9.0f * static_cast<float>(pilot_step);

    std::array<Carriers, 2> received;
    std::array<Share, 2> shares;
    DataValues inverse_power;
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        // The turn from pilot to pilot, by how much the samples were taken too early and by the rest.
        std::array<float, kPilots> re;
        std::array<float, kPilots> im;
        for (size_t k = 0; k < pilots; k++)
        {
            const size_t pilot = first_pilot + k * pilot_step;
            const size_t at = static_cast<size_t>(carrierNumber(row.pilots[pilot]) + match.shift + kMiddle);
            re[k] = symbol.re[antenna][at] * row.pilot_signs[pilot];
            im[k] = symbol.im[antenna][at] * row.pilot_signs[pilot];
        }
        float same_re = 0.0f;
        float same_im = 0.0f;
        for (size_t k = 0; k + 1 < pilots; k++)
        {
            same_re += re[k + 1] * re[k] + im[k + 1] * im[k];
            same_im += im[k + 1] * re[k] - re[k + 1] * im[k];
        }
        const float known_slope = 2.0f * kPi * static_cast<float>(symbol.early) / kFftSize;
        const float rest = std::remainder(std::atan2(same_im, same_re) + known_slope * spacing, 2.0f * kPi);
        Carriers& in = received[antenna];
        takeCarriers(symbol, antenna, match.shift, known_slope - rest / spacing, in);
        for (size_t k = 0; k < pilots; k++)
        {
            const size_t pilot = first_pilot + k * pilot_step;
            re[k] = in.re[row.pilots[pilot]] * row.pilot_signs[pilot];
            im[k] = in.im[row.pilots[pilot]] * row.pilot_signs[pilot];
        }

        // A parabola through each pilot and its neighbours, and straight lines between them.
        std::array<std::array<float, kPilots>, 2> smooth;
        const float noise = 1e-9f + smoothPilots(re, pilots, smooth[0]) + smoothPilots(im, pilots, smooth[1]);
        std::array<CarrierValues, 2> channel;
        drawLines(row, smooth, first_pilot, pilot_step, channel);
        shares[antenna].trust = static_cast<float>(pilots) / noise;
        for (size_t n = 0; n < kCarriers; n += 4)
        {
            shares[antenna].set(n, load(&in.re[n]), load(&in.im[n]), load(&channel[0][n]), load(&channel[1][n]));
        }
    }
    combine(shares, row, points.re, points.im, inverse_power);
    Four square = {};
    Four fourth = {};
    for (size_t d = 0; d < kDataCarriers; d += 4)
    {
        const Four r = load(&points.re[d]);
        const Four i = load(&points.im[d]);
        const Four power = r * r + i * i;
        square += power;
        fourth += power * power;
    }
    const float all_square = 1e-9f + sumOf(square);
    shape = sumOf(fourth) * kDataCarriers / (all_square * all_square);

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
            DataValues nearest_re;
            DataValues nearest_im;
            Four total = {};
            for (size_t d = 0; d < kDataCarriers; d += 4)
            {
                const Four signs = load(&row.data_signs[d]);
                const Four point_re = load(&points.re[d]);
                const Four point_im = load(&points.im[d]);
                const Four level_re = nearestLevels<kBits>(point_re);
                const Four level_im = nearestLevels<kBits>(point_im);
                const Four off_re = point_re - level_re;
                const Four off_im = point_im - level_im;
                const Four off = off_re * off_re + off_im * off_im;
                total += off;
                store(&wrong[d], off);
                store(&nearest_re[d], level_re * signs);
                store(&nearest_im[d], level_im * signs);
            }
            error = (1e-9f + sumOf(total)) / kDataCarriers;
            if (round == rounds || error * kUnit * kUnit < kGoodEnough)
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
            for (size_t antenna = 0; antenna < 2; antenna++)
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
            combine(shares, row, points.re, points.im, inverse_power);
        }

        // How far the points around each carrier are off: a Wi-Fi network that covers a part of the signal makes only
        // that part unsure.
        constexpr float kLeastError = 2e-4f;
        constexpr size_t kLate = 4 * SumAround::kLate;
        const std::array<float, kDataCarriers>& inverse_counts = inverseCounts();
        SumAround around;
        forCarriers<kDataCarriers>(SumAround::kLate, {&around}, [&](size_t d, size_t call)
        {
            const Four sum = around.next(call, d < kDataCarriers ? load(&wrong[d]) : Four{});
            if (d >= kLate)
            {
                const size_t to = d - kLate;
                const Four mean = sum * load(&inverse_counts[to]);
                store(&points.trust[to], inverseOf(larger(larger(mean, load(&inverse_power[to])), all(kLeastError))));
            }
        });
    });
    return true;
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

namespace
{

//===================================================================================
//===================================================================================
// Rows of 16 bytes, `from_step` apart, become columns.
inline void transposeBytes(const int8_t* from, size_t from_step, int8_t* to, size_t to_step)
{
    std::array<Bytes, 16> rows;
    for (size_t n = 0; n < rows.size(); n++)
    {
        std::memcpy(&rows[n], from + n * from_step, sizeof(Bytes));
    }
    // Four times each row and the one eight behind it are mixed like cards.
    for (int round = 0; round < 4; round++)
    {
        std::array<Bytes, 16> mixed;
        for (size_t n = 0; n < rows.size() / 2; n++)
        {
            mixed[2 * n] = picked<0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23>(rows[n], rows[n + 8]);
            mixed[2 * n + 1] = picked<8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31>(rows[n], rows[n + 8]);
        }
        rows = mixed;
    }
    for (size_t n = 0; n < rows.size(); n++)
    {
        std::memcpy(to + n * to_step, &rows[n], sizeof(Bytes));
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Brings the bits of all symbols into the numbers of LdpcDecoder, of the same mean size for every block, and all code
// words side by side: a line for each bit of the first word, with those of the others behind it.
template <int kBits>
void RecordingDecoder::takeBits(size_t symbols)
{
    constexpr size_t kGroups = static_cast<size_t>(kBlockSymbols) * kDataCarriers;
    constexpr size_t kLines = kCodeBits / kBits;
    constexpr size_t kWords = static_cast<size_t>(kWordsPerBit) * kBits;
    // One carrier in four is enough for a mean.
    Four sum = {};
    for (size_t s = 0; s < symbols; s++)
    {
        for (size_t d = 0; d < kDataCarriers; d += 16)
        {
            for (size_t axis = 0; axis < 2; axis++)
            {
                forBits<kBits>(m_points[s], axis, d, [&sum](size_t, Four value) { sum += sizeOf(value); });
            }
        }
    }
    constexpr float kMeanSize = 20.0f;
    const Four scale = all(kMeanSize * static_cast<float>(symbols * kDataCarriers / 4 * kBits) / std::max(sumOf(sum), 1e-9f));

    // A bit that was not received is 0, and only that.
    constexpr auto kOne = static_cast<int8_t>(LdpcDecoder::kMostSure);
    constexpr Bytes kMost = {kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne, kOne};
    m_quantized.assign(kGroups * kBits, 0);
    for (size_t s = 0; s < symbols; s++)
    {
        const Points& points = m_points[s];
        int8_t* to = &m_quantized[static_cast<size_t>(points.row) * kDataCarriers];
        for (size_t d = 0; d < kDataCarriers; d += 16)
        {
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
                bytes = picked<15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0>(bytes, bytes);
                std::memcpy(to + bit * kGroups + kDataCarriers - 16 - d, &bytes, sizeof(bytes));
            }
        }
    }

    m_lines.resize(kBits * kLines * kWords);
    static_assert(kLines % 16 == 0 && kWords % 16 == 0);
    for (size_t bit = 0; bit < kBits; bit++)
    {
        for (size_t line = 0; line < kLines; line += 16)
        {
            const int8_t* from = &m_quantized[bit * kGroups + line];
            int8_t* to = &m_lines[(bit * kLines + line) * kWords];
            for (size_t word = 0; word < kWords; word += 16)
            {
                transposeBytes(from + word * kLines, kLines, to + word, kWords);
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
// Corrects the code words of a block and reads what they hold. The bits that are not sure count as missing at first: with
// a good signal the checks give those of most words, all words at once. Only the others need a decoder that weighs the
// bits, which takes much longer for each of them.
void RecordingDecoder::correct(Block& block, bool refined)
{
    const int words = kWordsPerBit * block.bits_per_carrier;
    const std::vector<BitPlace>& places = placesOf(block.bits_per_carrier);
    const std::vector<uint8_t>& scrambler = scramblerBytes();
    constexpr size_t kInfoBytes = kInfoBits / 8;
    std::vector<uint8_t> content(static_cast<size_t>(words) * kInfoBytes);
    uint64_t filled = 0;
    if (m_filling_way.pays())
    {
        // Of kMostSure, with a mean size of 20.
        constexpr int8_t kUnsure = 3;
        const uint64_t all_words = ~uint64_t{0} >> (64 - words);
        // Each line begins with another word.
        const auto turned = [words, all_words](uint64_t bits, int by) { return (bits >> by | bits << (words - by)) & all_words; };
        for (const BitPlace& place : places)
        {
            uint64_t ones = 0;
            uint64_t missing = 0;
            for (int first = 0; first < words; first += 16)
            {
                const Signs signs = signsOf(&m_lines[place.line + static_cast<size_t>(first)], kUnsure);
                ones |= static_cast<uint64_t>(signs.negative & ~signs.small) << first;
                missing |= static_cast<uint64_t>(signs.small) << first;
            }
            m_filling.ones()[place.bit] = turned(ones, place.word);
            m_filling.missing()[place.bit] = turned(missing, place.word);
        }
        filled = m_filling.correct(all_words);
        m_filling.information(static_cast<size_t>(words), content.data());
        // It costs as much as seven or eight words of the other way.
        m_filling_way.tried(std::popcount(filled) * 5 >= words);
    }
    block.words = std::popcount(filled);
    int failures = 0;
    for (int word = 0; word < words; word++)
    {
        if ((filled >> word & 1) != 0)
        {
            continue;
        }
        int8_t* bits = m_ldpc.bits();
        for (const BitPlace& place : places)
        {
            const int at = place.word + word;
            bits[place.bit] = m_lines[place.line + static_cast<size_t>(at < words ? at : at - words)];
        }
        if (m_ldpc.correct(refined ? kMostRounds : kPlainRounds))
        {
            block.words++;
            m_ldpc.information(&content[static_cast<size_t>(word) * kInfoBytes]);
        }
        else
        {
            failures++;
        }
        // Without a word the others are of no use, and it takes long to find out that words cannot be corrected. But one
        // that is right tells that the modulation is, so some more are tried.
        constexpr int kTries = 4;
        if (failures > 0 && (block.words > 0 || !refined || failures == kTries))
        {
            break;
        }
    }
    if (block.words == words)
    {
        for (size_t at = 0; at < content.size(); at++)
        {
            content[at] ^= scrambler[at];
        }
        block.complete = readContent(content, block);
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
    resample(samples, count, result.levels);
    return decodeSamples(std::move(result), offset, std::nullopt);
}

//===================================================================================
//===================================================================================
Reception RecordingDecoder::decodePiece(const uint64_t* words, std::optional<double> offset, std::optional<double> start)
{
    if (m_unfolder == nullptr)
    {
        m_unfolder = std::make_unique<Unfolder>();
    }
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        m_re[antenna].resize(Unfolder::kOut);
        m_im[antenna].resize(Unfolder::kOut);
    }
    Reception result;
    m_unfolder->unfold(words, m_offset_mhz, {{{m_re[0].data(), m_im[0].data()}, {m_re[1].data(), m_im[1].data()}}}, result.levels);
    return decodeSamples(std::move(result), offset, start);
}

//===================================================================================
//===================================================================================
// From the signal at 22.4 MS/s to the blocks. `result` has the levels.
Reception RecordingDecoder::decodeSamples(Reception result, std::optional<double> offset, std::optional<double> expected)
{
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
    transformSymbols(start, part);
    if (m_symbol_count < 4)
    {
        return result;
    }

    // The part of the offset jumps by a whole carrier when it passes half of one; the known offset tells where it is.
    Match match;
    if (offset)
    {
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
        match = searchPilots();
        m_layout_proven = false;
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
        const auto inside = [&](const Symbol& symbol)
        {
            const int row = match.symbol + symbol.number;
            return row >= first && row < first + kBlockSymbols;
        };
        const int symbols = static_cast<int>(std::count_if(m_symbols.begin(), m_symbols.begin() + static_cast<ptrdiff_t>(m_symbol_count), inside));
        if (symbols < kSymbolsNeeded)
        {
            continue;
        }
        Block best;
        // The pilots alone are enough for a good signal; only a block that does not come out right is worth the refining,
        // and the other modulations. When nearly every block needs it, trying without is only lost time.
        const std::array<std::pair<int, bool>, 4> ways = {{{m_last_bits, false}, {m_last_bits, true}, {m_last_bits == 6 ? 4 : 6, true}, {m_last_bits == 2 ? 4 : 2, true}}};
        const bool plain_pays = m_plain_way.pays();
        // With a weak signal the other modulations took as long as the right one, for each block that was lost anyway.
        const bool others_pay = !m_asked_bits || m_other_bits_way.pays();
        bool has_shape = false;
        for (const auto& [bits, refine] : ways)
        {
            const bool other = bits != m_last_bits && bits != m_asked_bits;
            if ((!refine && !plain_pays) || (other && !others_pay))
            {
                continue;
            }
            Block block;
            block.place = place;
            block.symbols = symbols;
            block.bits_per_carrier = bits;
            size_t usable = 0;
            float errors = 0.0f;
            for (size_t s = 0; s < m_symbol_count; s++)
            {
                if (!inside(m_symbols[s]))
                {
                    continue;
                }
                const int burst_symbol = match.symbol + m_symbols[s].number;
                float error = 1.0f;
                float shape = 0.0f;
                Points& points = m_points[usable];
                if (!equalize(m_symbols[s], match, burst_symbol, bits, refine, points, error, shape))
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
                points.signs = {1.0f, 1.0f};
                if (m_silent_comb >= 0)
                {
                    // A pair of symbols carries the same two symbols of data at both antennas, at one of them in the
                    // other order and mirrored. Which of the two is silent changes with the carriers of the pilots.
                    const int pair = row / 2;
                    const bool second = row % 2 != 0;
                    const Row& known = rowOf(match.layout, burst_symbol);
                    const bool other = (carrierNumber(known.pilots[m_silent_comb == 0 ? 1 : 0]) & 1) != 0;
                    const bool middle = pair % 3 == 1;
                    if (second)
                    {
                        const float sign = middle != other ? 1.0f : -1.0f;
                        points.signs = {sign, -sign};
                    }
                    row = 2 * pair + (middle == other ? 1 : 0);
                }
                points.row = row;
                usable++;
            }
            // It is the same whatever is done with the points.
            has_shape = true;
            block.error_db = 10.0f * std::log10(errors / static_cast<float>(symbols));
            if (usable > 0)
            {
                withBits(bits, [this, usable](auto constant) { takeBits<decltype(constant)::value>(usable); });
                correct(block, refine);
            }
            if (!refine)
            {
                m_plain_way.tried(block.complete);
                if (!block.complete)
                {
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
            m_last_bits = best.bits_per_carrier;
            m_layout_proven = true;
        }
        result.blocks.push_back(std::move(best));
    }
    result.shape = measured > 0 ? shapes / static_cast<float>(measured) : 0.0f;
    return result;
}

} // namespace gs::avatar
