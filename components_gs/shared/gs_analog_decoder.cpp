#include "gs_analog_decoder.h"

#include "gs_analog_neon.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <cstring>

namespace gs::analog
{
namespace
{

constexpr float kRate = 5.0f;                         // samples per microsecond
constexpr float kMhz = 65536.0f / kRate;              // one MHz in phase steps
// Black is taken to be 1 MHz above the lower end of the frequencies a sample can have.
constexpr int kMiddle = static_cast<int>(1.5f * kMhz);
constexpr int kAcquireLines = 120;
// Samples the search for the lines needs, with the longer lines of PAL.
constexpr size_t kAcquireSamples = static_cast<size_t>((kAcquireLines + 4) * 64 * kRate);
// Room around a line that its processing reads.
constexpr int kBefore = 18;
constexpr int kAfter = 352;
// Share of a new field in the averaged colour where nothing moves.
constexpr float kNewColour = 0.2f;

//===================================================================================
//===================================================================================
// Position of a time after the start of a line, in whole samples.
constexpr int at(float us)
{
    return static_cast<int>(us * kRate + 0.5f);
}

//===================================================================================
//===================================================================================
// Direction of a vector, 65536 for a full turn. Written without branches for the vectorizer;
// the error stays below 0.02 degrees.
inline int32_t direction(float x, float y)
{
    const float ax = std::fabs(x);
    const float ay = std::fabs(y);
    const float low = ax < ay ? ax : ay;
    const float high = ax < ay ? ay : ax;
    const float t = low / (high + 1e-9f);
    const float s = t * t;
    float r = t * (10429.0f + s * (-3459.0f + s * (1919.0f + s * (-895.0f + s * 199.0f))));
    r = ay > ax ? 16384.0f - r : r;
    r = x < 0 ? 32768.0f - r : r;
    r = y < 0 ? -r : r;
    return static_cast<int32_t>(r);
}

//===================================================================================
//===================================================================================
// The 12 bit signed numbers of a sample, moved to the top of the word and back for their sign.
inline std::array<float, 4> unpack(uint32_t low, uint32_t high)
{
    return {static_cast<float>(static_cast<int32_t>(low << 20) >> 20), static_cast<float>(static_cast<int32_t>(low << 8) >> 20),
            static_cast<float>(static_cast<int32_t>((low >> 24 | high << 8) << 20) >> 20), static_cast<float>(static_cast<int32_t>(high << 16) >> 20)};
}

//===================================================================================
//===================================================================================
// Difference of two phases, the short way round.
inline int16_t wrap(int32_t phase)
{
    return static_cast<int16_t>(static_cast<uint16_t>(phase));
}

//===================================================================================
//===================================================================================
// Mean of phases that lie around a known one.
template <typename Phase>
float meanPhase(int from, int to, float around, Phase phase)
{
    const int32_t centre = static_cast<int32_t>(std::lrint(around));
    int32_t sum = 0;
    for (int n = from; n < to; n++)
    {
        sum += wrap(phase(n) - centre);
    }
    return static_cast<float>(centre) + static_cast<float>(sum) / static_cast<float>(to - from);
}

//===================================================================================
//===================================================================================
// Cosine and sine of 256 directions.
const std::array<std::array<float, 2>, 256>& circle()
{
    static const auto s_table = []
    {
        std::array<std::array<float, 2>, 256> table = {};
        for (int n = 0; n < 256; n++)
        {
            const float angle = (static_cast<float>(n) + 0.5f) * 0.02454369f;
            table[static_cast<size_t>(n)] = {std::cos(angle), std::sin(angle)};
        }
        return table;
    }();
    return s_table;
}

//===================================================================================
//===================================================================================
// Sine of a phase, with two parabolas and a correction, at most 0.001 off. For loops that the compiler
// does for many samples at once, where a table would be slow.
inline float sine(int16_t phase)
{
    const float x = static_cast<float>(phase) * (1.0f / 32768.0f);
    const float y = 4.0f * x * (1.0f - std::fabs(x));
    return y + 0.225f * (y * std::fabs(y) - y);
}

//===================================================================================
//===================================================================================
// Weights of the four samples around a place, for the cubic curve through them, in 1/16384. One row for
// every 1/256 of the way from the second to the third sample.
const std::array<std::array<int16_t, 4>, 256>& cubic()
{
    static const auto s_table = []
    {
        std::array<std::array<int16_t, 4>, 256> table = {};
        for (int n = 0; n < 256; n++)
        {
            const float t = static_cast<float>(n) / 256.0f;
            const std::array<float, 4> weights = {0.5f * t * (-1.0f + t * (2.0f - t)), 1.0f + t * t * (-2.5f + 1.5f * t),
                                                  0.5f * t * (1.0f + t * (4.0f - 3.0f * t)), 0.5f * t * t * (t - 1.0f)};
            for (size_t k = 0; k < 4; k++)
            {
                table[static_cast<size_t>(n)][k] = static_cast<int16_t>(std::lrint(weights[k] * 16384.0f));
            }
        }
        return table;
    }();
    return s_table;
}

//===================================================================================
//===================================================================================
// Product of two complex numbers. The operator of the library looks for infinities, which takes many
// times as long.
inline std::complex<double> times(const std::complex<double>& a, const std::complex<double>& b)
{
    return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
}

} // namespace

const AnalogDecoder::Standard AnalogDecoder::kNtsc = {false, 63.5556 * kRate, 525, 2 * 17, 320, 240, 2.5f, 9.6f, 62.0f, 227.5};
// The rows of PAL are the lines 23 to 310 and 336 to 623, as in digital video.
const AnalogDecoder::Standard AnalogDecoder::kPal = {true, 64.0 * kRate, 625, 2 * 22, 384, 288, 2.33f, 10.4f, 62.4f, 283.7516};

//===================================================================================
//===================================================================================
// Starts without a lock.
AnalogDecoder::AnalogDecoder(FieldCallback on_field) : m_on_field(std::move(on_field)), m_picture(static_cast<size_t>(kMaxWidth) * kMaxHeight)
{
}

//===================================================================================
//===================================================================================
// Starts again, keeping the counters.
void AnalogDecoder::reset()
{
    m_locked = false;
    m_phase_a.clear();
    m_phase_b.clear();
    m_power_a.clear();
    m_power_b.clear();
    std::fill(m_picture.begin(), m_picture.end(), static_cast<uint8_t>(0));
}

//===================================================================================
//===================================================================================
// The memory for the colour is taken when it is first wanted.
void AnalogDecoder::setColour(bool wanted)
{
    if (wanted == m_colour)
    {
        return;
    }
    m_colour = wanted;
    m_stats.colour = 0;
    m_stats.burst_snr = 0;
    m_burst_lines = 0;
    m_carrier_step = 0;
    const size_t size = wanted ? static_cast<size_t>(kColourWidth) * kMaxHeight : 0;
    for (std::vector<int16_t>* plane : {&m_raw_u, &m_raw_v, &m_colour_u, &m_colour_v})
    {
        plane->assign(size, 0);
    }
    for (std::vector<uint8_t>& before : m_before)
    {
        before.assign(size, 0);
    }
}

//===================================================================================
//===================================================================================
// Goes on with the first line that begins after the gap. The clocks of both sides are crystals:
// even after a second without samples its place is known to a few microseconds.
void AnalogDecoder::skip(uint64_t count)
{
    if (m_locked)
    {
        const double next = static_cast<double>(m_phase_a.size()) + static_cast<double>(count) + kBefore;
        const auto lines = static_cast<int64_t>(std::ceil(std::max(next - m_start, 0.0) / m_period));
        m_start += static_cast<double>(lines) * m_period - next + kBefore;
        m_half_line += 2 * lines;
        for (Line& line : m_lines)
        {
            line.row = -1;
        }
    }
    m_dropped += static_cast<int64_t>(m_phase_a.size() + count);
    m_phase_a.clear();
    m_phase_b.clear();
    m_power_a.clear();
    m_power_b.clear();
}

//===================================================================================
//===================================================================================
// Decodes all lines that are complete with the new samples.
void AnalogDecoder::push(const uint64_t* samples, size_t count)
{
    appendPhases(samples, count);
    const double size = static_cast<double>(m_phase_a.size());
    while (true)
    {
        if (!m_locked)
        {
            if (m_phase_a.size() < kAcquireSamples || !acquire())
            {
                break;
            }
        }
        if (m_start + kAfter >= size)
        {
            break;
        }
        processLine();
    }
    if (!m_locked)
    {
        // Nothing found: the next try takes new samples only, or noise would cost more processor
        // time than a picture.
        if (m_phase_a.size() >= kAcquireSamples)
        {
            m_dropped += static_cast<int64_t>(m_phase_a.size());
            m_phase_a.clear();
            m_phase_b.clear();
            m_power_a.clear();
            m_power_b.clear();
        }
        return;
    }
    // Keep what the next line needs.
    const double keep_from = m_start - kBefore;
    if (keep_from >= 1)
    {
        const auto drop = static_cast<std::ptrdiff_t>(keep_from);
        m_phase_a.erase(m_phase_a.begin(), m_phase_a.begin() + drop);
        m_phase_b.erase(m_phase_b.begin(), m_phase_b.begin() + drop);
        m_power_a.erase(m_power_a.begin(), m_power_a.begin() + drop);
        m_power_b.erase(m_power_b.begin(), m_power_b.begin() + drop);
        m_start -= static_cast<double>(drop);
        m_dropped += drop;
    }
}

//===================================================================================
//===================================================================================
// Measures the balance from some of the samples.
//
// The signal is frequency modulated: its strength does not depend on its phase. With an offset it is
// stronger in one direction, and with unequal I and Q in two opposite ones. Without the correction
// the offset of antenna B, a tenth of the signal, turns the phase by 6 degrees back and forth. Where
// the brightness is even, that is a tone, and at some levels of the brightness it falls on the colour
// carrier: coloured rings, larger than the colours of a weak camera.
void AnalogDecoder::measureBalance(Balance& balance, const uint32_t* words, size_t count, bool antenna_b)
{
    constexpr size_t kStep = 32;
    const size_t first = antenna_b ? 2 : 0;
    float level = 0;
    std::array<float, 4> parts = {};
    float used = 0;
    for (size_t n = 0; n < count; n += kStep)
    {
        const std::array<float, 4> sample = unpack(words[2 * n], words[2 * n + 1]);
        const float i = sample[first] - balance.offset_i;
        const float q = (sample[first + 1] - balance.offset_q) * balance.gain + i * balance.skew;
        const float size = std::sqrt(i * i + q * q) + 1e-3f;
        const float c = i / size;
        const float s = q / size;
        const float more = balance.updates > 0 ? size - balance.level : 0.0f;
        level += size;
        parts[0] += more * c;
        parts[1] += more * s;
        parts[2] += more * (c * c - s * s);
        parts[3] += more * 2 * c * s;
        used += 1;
    }
    if (used < 16)
    {
        return;
    }
    // Fast at first, then over 0.2 s.
    const float share = std::max(0.01f, 1.0f / static_cast<float>(balance.updates + 1));
    level /= used;
    balance.level += share * (level - balance.level);
    if (balance.updates > 0)
    {
        const float step = 2.0f * share / used;
        balance.offset_i = std::clamp(balance.offset_i + step * parts[0], -64.0f, 64.0f);
        balance.offset_q = std::clamp(balance.offset_q + step * parts[1], -64.0f, 64.0f);
        const float relative = 2.0f * step / std::max(balance.level, 1.0f);
        balance.gain = std::clamp(balance.gain + relative * parts[2], 0.9f, 1.1f);
        balance.skew = std::clamp(balance.skew - relative * parts[3], -0.1f, 0.1f);
    }
    balance.updates++;
}

//===================================================================================
//===================================================================================
// Unpacks the samples and turns them into phases.
void AnalogDecoder::appendPhases(const uint64_t* samples, size_t count)
{
    const size_t old = m_phase_a.size();
    m_phase_a.resize(old + count);
    m_phase_b.resize(old + count);
    m_power_a.resize(old + count);
    m_power_b.resize(old + count);
    float* __restrict power_a = m_power_a.data() + old;
    float* __restrict power_b = m_power_b.data() + old;
    int16_t* __restrict out_a = m_phase_a.data() + old;
    int16_t* __restrict out_b = m_phase_b.data() + old;
    const uint32_t* __restrict words = reinterpret_cast<const uint32_t*>(samples);
    measureBalance(m_balance[0], words, count, false);
    measureBalance(m_balance[1], words, count, true);
    const Balance a = m_balance[0];
    const Balance b = m_balance[1];
    size_t first = 0;
#if defined(__aarch64__)
    first = count & ~static_cast<size_t>(3);
    neon::phases(words, first, a, b, out_a, out_b, power_a, power_b);
#endif
    for (size_t n = first; n < count; n++)
    {
        const uint32_t low = words[2 * n];
        const uint32_t high = words[2 * n + 1];
        // The same as unpack(), written out for the vectorizer.
        const float a_i = static_cast<float>(static_cast<int32_t>(low << 20) >> 20) - a.offset_i;
        const float a_q = static_cast<float>(static_cast<int32_t>(low << 8) >> 20) - a.offset_q;
        const float b_i = static_cast<float>(static_cast<int32_t>((low >> 24 | high << 8) << 20) >> 20) - b.offset_i;
        const float b_q = static_cast<float>(static_cast<int32_t>(high << 16) >> 20) - b.offset_q;
        const float a_y = a_q * a.gain + a_i * a.skew;
        const float b_y = b_q * b.gain + b_i * b.skew;
        out_a[n] = static_cast<int16_t>(direction(a_i, a_y));
        out_b[n] = static_cast<int16_t>(direction(b_i, b_y));
        power_a[n] = a_i * a_i + a_y * a_y;
        power_b[n] = b_i * b_i + b_y * b_y;
    }
}

//===================================================================================
//===================================================================================
// Averages many lines on top of each other as unit vectors, in which a place that is the same in
// every line stands out, and looks for the shape of the blanking there. With the line period of the
// other standard nothing stands out: over all lines it is off by most of a line. The antenna whose
// lines agree more counts more.
//
// It has to take much less time than the samples it uses last: without a signal it runs all the time, and
// samples that wait here are late when the signal comes.
float AnalogDecoder::findLines(const Standard& standard, double& start, float& black, float& depth) const
{
    const size_t bins = static_cast<size_t>(std::lrint(standard.period));
    std::array<std::vector<std::array<float, 2>>, 2> folds;
    std::array<float, 2> agreement = {};
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        std::vector<std::array<float, 2>>& fold = folds[antenna];
        fold.resize(bins);
        // The steps of B begin most of a sample later than those of A, or a little earlier than the
        // next ones.
        const int16_t* phase = antenna == 0 ? m_phase_a.data() + 1 : m_phase_b.data();
        std::array<std::vector<float>, 2> sums = {std::vector<float>(bins), std::vector<float>(bins)};
        float* __restrict sum_x = sums[0].data();
        float* __restrict sum_y = sums[1].data();
        for (int line = 0; line < kAcquireLines; line++)
        {
            const size_t first = static_cast<size_t>((line + 1) * standard.period + 0.5);
            const int16_t* __restrict now = phase + first;
            const int16_t* __restrict last = now - 1;
            for (size_t n = 0; n < bins; n++)
            {
                const int32_t step = now[n] - last[n];
                sum_x[n] += sine(static_cast<int16_t>(step + 16384));
                sum_y[n] += sine(static_cast<int16_t>(step));
            }
        }
        for (size_t n = 0; n < bins; n++)
        {
            fold[n] = {sum_x[n] / kAcquireLines, sum_y[n] / kAcquireLines};
            agreement[antenna] += fold[n][0] * fold[n][0] + fold[n][1] * fold[n][1];
        }
    }
    const float share_b = agreement[1] / std::max(agreement[0] + agreement[1], 1e-6f);
    std::vector<std::array<float, 2>> fold(bins);
    for (size_t n = 0; n < bins; n++)
    {
        for (size_t part = 0; part < 2; part++)
        {
            fold[n][part] = (1.0f - share_b) * folds[0][n][part] + share_b * folds[1][n][part];
        }
    }
    // Three copies one after another, so that a window may begin anywhere.
    std::vector<std::array<float, 2>> sum(3 * bins + 1);
    for (size_t n = 0; n < 3 * bins; n++)
    {
        sum[n + 1] = {sum[n][0] + fold[n % bins][0], sum[n][1] + fold[n % bins][1]};
    }
    struct Vector
    {
        float x;
        float y;
    };
    const auto mean = [&sum](size_t place, float from_us, float to_us) -> Vector
    {
        const size_t from = place + static_cast<size_t>(std::lrint(from_us * kRate));
        const size_t to = place + static_cast<size_t>(std::lrint(to_us * kRate));
        const float count = static_cast<float>(to - from);
        return {(sum[to][0] - sum[from][0]) / count, (sum[to][1] - sum[from][1]) / count};
    };
    float best = 0;
    for (size_t place = bins; place < 2 * bins; place++)
    {
        const Vector tip = mean(place, 0.4f, 4.4f);
        const Vector front = mean(place, -1.2f, -0.2f);
        const Vector back = mean(place, 5.0f, 9.0f);
        const float step = std::atan2(back.y * tip.x - back.x * tip.y, back.x * tip.x + back.y * tip.y) * 0.1591549f * kRate;
        if (step < 0.9f || step > 2.4f)
        {
            continue;
        }
        const float back_size = std::hypot(back.x, back.y);
        const float quality = std::hypot(tip.x, tip.y) + back_size * 0.5f + (front.x * back.x + front.y * back.y) / std::max(back_size, 1e-6f) * 0.5f;
        if (quality > best)
        {
            best = quality;
            start = static_cast<double>(place - bins) + standard.period;
            depth = step * kMhz;
            black = std::atan2(back.y, back.x) * 10430.378f;
        }
    }
    return best;
}

//===================================================================================
//===================================================================================
// Finds the lines and the standard.
bool AnalogDecoder::acquire()
{
    float best = 0;
    for (const Standard* standard : {&kNtsc, &kPal})
    {
        double start = 0;
        float black = 0;
        float depth = 0;
        const float quality = findLines(*standard, start, black, depth);
        if (quality > best)
        {
            best = quality;
            m_standard = standard;
            m_start = start;
            m_black = black;
            m_depth = depth;
        }
    }
    if (best < 1.1f)
    {
        return false;
    }
    m_stats.acquisitions++;
    // The phase from antenna A to B at the black level.
    const int16_t* a = m_phase_a.data();
    const int16_t* b = m_phase_b.data();
    float x = 0;
    float y = 0;
    m_period = m_standard->period;
    for (int line = 0; line < 30; line++)
    {
        const int first = static_cast<int>(m_start + line * m_period);
        for (int n = at(7.9f); n < at(9.2f); n++)
        {
            const auto& unit = circle()[static_cast<uint16_t>(b[first + n] - a[first + n]) >> 8];
            x += unit[0];
            y += unit[1];
        }
    }
    m_black_ab = std::atan2(y, x) * 10430.378f;
    m_split = -0.77f;                                 // what the receive filters give: 177 ns
    m_quality = 1.0f;
    m_noise = {};
    m_noise_lines = {};
    m_last_row = -2;
    m_locked = true;
    m_broad_run = 0;
    m_field_start = -1;
    m_missed_fields = 0;
    m_burst_lines = 0;
    m_carrier_step = 0;
    m_filter.split = 0;
    m_stats.colour = 0;
    m_stats.burst_snr = 0;
    for (Line& line : m_lines)
    {
        line.row = -1;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Takes the mean of the phase steps of both antennas, weighted by their signal to noise ratio.
//
// Where many paths of the signal cancel each other, an antenna can be without a signal within a
// millisecond, while the other one has a good one. The strength of the samples tells it at once, line by
// line. The noise power, which it is compared to, changes slowly.
void AnalogDecoder::mixAntennas(int first, Line& line)
{
    const int16_t* __restrict a = m_phase_a.data() + first;
    const int16_t* __restrict b = m_phase_b.data() + first;
    const float* power_a = m_power_a.data() + first;
    const float* power_b = m_power_b.data() + first;
    float sum_a = 0;
    float sum_b = 0;
    constexpr int kStep = 8;
    for (int n = 0; n < kLineSamples; n += kStep)
    {
        sum_a += power_a[n];
        sum_b += power_b[n];
    }
    // Mean squares of the noise of a step of each antenna. A noise that is not known yet counts as
    // equal for both.
    const bool known = m_noise_lines[0] > 0 && m_noise_lines[1] > 0;
    const float noise_a = std::max((known ? m_noise[0] : 1.0f) * (kLineSamples / kStep) / std::max(sum_a, 1.0f), 1e-6f);
    const float noise_b = std::max((known ? m_noise[1] : 1.0f) * (kLineSamples / kStep) / std::max(sum_b, 1.0f), 1e-6f);
    line.share_b = noise_a / (noise_a + noise_b);
    line.early = line.share_b * 0.5f * (1.0f + m_split);
    line.certainty = known ? std::min(0.002f / (noise_a + noise_b), 4.0f) : 1.0f;

    const int32_t share = static_cast<int32_t>(line.share_b * 32767.0f);
    int16_t* __restrict steps = m_steps.data() + kLeading;
    int16_t* __restrict added = line.added.data();
    for (int n = -kLeading; n < kLineSamples; n++)
    {
        const int32_t step = a[n + 1] - a[n];
        const int32_t more = (static_cast<int16_t>(b[n] - b[n - 1] - step) * share) >> 15;
        steps[n] = static_cast<int16_t>(step + more);
    }
    for (int n = 0; n < kLineSamples; n++)
    {
        added[n] = static_cast<int16_t>(steps[n] - (a[n + 1] - a[n]));
    }
}

//===================================================================================
//===================================================================================
// Follows the start of the lines and the levels with the line whose first sample is given.
void AnalogDecoder::trackSync(int first, const Line& line)
{
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const int16_t* steps = m_steps.data() + kLeading;
    const auto step = [steps](int n) { return static_cast<int32_t>(steps[n]); };

    // The pulse begins in the middle of this window and lasts beyond its end, also the short
    // ones of the vertical interval: the time at the low level tells where.
    constexpr int kFrom = -7;
    constexpr int kTo = 11;
    const int black = static_cast<int>(std::lrint(m_black));
    const float scale = 1.0f / m_depth;
    float low = 0;
    for (int n = kFrom; n < kTo; n++)
    {
        // Around -1 MHz, so that a noisy pulse does not wrap to white.
        const float value = static_cast<float>(wrap(step(n) - black + static_cast<int>(kMhz))) - kMhz;
        low += std::clamp(-value * scale, 0.0f, 1.0f);
    }
    const double error = first + kTo - static_cast<double>(low + line.early) - m_start;
    const bool plausible = std::fabs(error) < 4.0;

    const float tip = meanPhase(at(1.0f), at(2.0f), m_black - m_depth, step);
    const bool tip_seen = std::fabs(m_black - m_depth - tip) < 0.5f * kMhz;
    // Slow enough to go on through a short fade: the line period hardly changes meanwhile, and
    // finding the lines anew takes 8 ms.
    m_quality += ((plausible && tip_seen ? 1.0f : 0.0f) - m_quality) * 0.004f;
    m_stats.good_lines += plausible && tip_seen ? 1 : 0;
    if (plausible && tip_seen)
    {
        m_start += 0.15 * error;
        m_period = std::clamp(m_period + 0.002 * error, m_standard->period * 0.999, m_standard->period * 1.001);
    }

    if (plausible)
    {
        // The level is constant in the pulse, so what changes there is noise.
        const auto square = [](int32_t centre, auto phase)
        {
            float sum = 0;
            for (int n = at(1.0f); n < at(2.0f); n++)
            {
                const float off = static_cast<float>(wrap(phase(n) - centre)) / 65536.0f;
                sum += off * off;
            }
            // The mean is that of the same five samples, hence four.
            return sum / static_cast<float>(at(2.0f) - at(1.0f) - 1);
        };
        m_step_noise += (square(static_cast<int32_t>(std::lrint(tip)), step) - m_step_noise) * 0.002f;
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            const int16_t* phase = antenna == 0 ? a + 1 : b;
            const float* power = (antenna == 0 ? m_power_a : m_power_b).data() + first;
            const auto own_step = [phase](int n) { return phase[n] - phase[n - 1]; };
            const float own_tip = meanPhase(at(1.0f), at(2.0f), tip, own_step);
            const float mean_power = 0.25f * (power[at(1.1f)] + power[at(1.3f)] + power[at(1.6f)] + power[at(1.8f)]);
            const float noise = square(static_cast<int32_t>(std::lrint(own_tip)), own_step) * mean_power;
            // Fast at first, then over 500 lines.
            m_noise_lines[antenna]++;
            m_noise[antenna] += (noise - m_noise[antenna]) * std::max(0.002f, 1.0f / static_cast<float>(m_noise_lines[antenna]));
        }
    }

    // In the vertical interval other pulses lie here: then the level is far off and not used.
    const float porch = meanPhase(at(7.9f), at(9.2f), m_black, step);
    if (std::fabs(porch - m_black) < 0.5f * kMhz && tip_seen)
    {
        const auto cross = [a, b](int n) { return b[n] - a[n]; };
        const float porch_ab = meanPhase(at(7.9f), at(9.2f), m_black_ab, cross);
        const float long_tip = meanPhase(at(1.0f), at(4.0f), m_black - m_depth, step);
        const float depth = porch - long_tip;
        // With one bad antenna the phase between the two is noise.
        const float trust = std::min(line.certainty, 1.0f);
        m_black += 0.15f * (porch - m_black);
        m_depth += 0.02f * (std::clamp(depth, 0.9f * kMhz, 2.4f * kMhz) - m_depth);
        // The pulse is a known step down: the part of it between the antennas gives the skew.
        const float part = 0.5f * (1.0f - m_split);
        const float tip_ab = meanPhase(at(1.0f), at(4.0f), porch_ab - depth * part, cross);
        const float split = 1.0f - 2.0f * (porch_ab - tip_ab) / depth;
        m_split += 0.005f * trust * (std::clamp(split, -0.95f, -0.55f) - m_split);
        m_black_ab += 0.05f * trust * (porch_ab - m_black_ab);
        // Both stay phases.
        m_black = m_black > 32768.0f ? m_black - 65536.0f : m_black < -32768.0f ? m_black + 65536.0f : m_black;
        m_black_ab = m_black_ab > 32768.0f ? m_black_ab - 65536.0f : m_black_ab < -32768.0f ? m_black_ab + 65536.0f : m_black_ab;
    }
}

//===================================================================================
//===================================================================================
// Works on the next line and draws the one before it, which needs its neighbours.
void AnalogDecoder::processLine()
{
    const int first = static_cast<int>(std::ceil(m_start));
    Line& line = m_lines[m_line_number % 3];
    mixAntennas(first, line);
    trackSync(first, line);

    line.offset = static_cast<float>(first - m_start);
    const int16_t* __restrict a = m_phase_a.data() + first;
    const int16_t* __restrict b = m_phase_b.data() + first;
    int32_t* __restrict value = line.value.data();
    int16_t* __restrict evidence = line.evidence.data();
    int16_t* __restrict lower = line.lower.data();
    const int32_t black = static_cast<int32_t>(std::lrint(m_black));
    const int16_t* __restrict steps = m_steps.data() + kLeading;
    // The phases of two samples of antenna A less those of the two of B that lie just before them:
    // twice the time between the antennas, a little of the step and, if the frequency is 5 MHz higher,
    // a quarter of a turn.
    const int32_t black_split = static_cast<int32_t>(std::lrint(2 * (m_black - m_black_ab)));
    const int32_t split = static_cast<int32_t>(std::lrint((1.0f + m_split) * 32768.0f));
    const int32_t middle_split = static_cast<int32_t>(std::lrint((1.0f + m_split) * static_cast<float>(kMiddle)));
    // Where that lies if the frequency is 5 MHz higher.
    const int32_t higher = wrap(static_cast<int32_t>(std::lrint(m_split * 65536.0f)));
    for (int n = 0; n < kLineSamples; n++)
    {
        const int32_t around_middle = static_cast<int16_t>(steps[n] - black - kMiddle);
        value[n] = around_middle + kMiddle;
        const int32_t expected = ((around_middle * split) >> 15) + middle_split + black_split;
        const int32_t turn = a[n] + a[n + 1] - b[n - 1] - b[n] - expected;
        const int32_t as_it_is = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn)));
        const int32_t as_higher = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn - higher)));
        const int32_t as_lower = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn + higher)));
        evidence[n] = static_cast<int16_t>((as_higher - as_it_is) >> 1);
        lower[n] = static_cast<int16_t>((as_it_is - as_lower) >> 1);
    }
    trackVertical(line);
    if (m_colour)
    {
        const int32_t black_short = static_cast<int32_t>(std::lrint(m_black - m_black_ab));
        int16_t* __restrict short_step = line.short_step.data();
        for (int n = 0; n < kLineSamples; n++)
        {
            short_step[n] = static_cast<int16_t>(a[n + 1] - b[n] - black_short);
        }
        if (m_carrier_step == 0)
        {
            m_carrier_step = m_standard->carrier_turns / m_standard->period;
        }
        if (std::fabs(m_filter.split - m_split) > 0.01f)
        {
            designColourFilter();
        }
        const int64_t sample = m_dropped + first;
        m_carrier += m_carrier_step * static_cast<double>(sample - m_carrier_sample);
        m_carrier -= std::floor(m_carrier);
        m_carrier_sample = sample;
        line.carrier = static_cast<float>(m_carrier);
        // trackVertical() has counted this line already. Which of the two kinds of lines is which, the
        // burst tells.
        const bool odd = ((m_half_line >> 1) & 1) != 0;
        line.red = !m_standard->pal ? 1.0f : odd ? -1.0f : 1.0f;
        if (line.row >= 0)
        {
            trackBurst(line);
        }
    }

    if (m_line_number >= 2)
    {
        const Line& middle = m_lines[(m_line_number + 2) % 3];
        if (middle.row >= 0)
        {
            drawLine(m_lines[(m_line_number + 1) % 3], middle, line);
            if (middle.row == m_standard->height - 1)
            {
                Field field;
                field.pixels = m_picture.data();
                field.width = m_standard->width;
                field.height = m_standard->height;
                field.pal = m_standard->pal;
                field.second = (m_field_start & 1) != 0;
                field.number = m_field_number++;
                if (m_colour)
                {
                    finishColour(field.second);
                    if (m_stats.colour > 0.0f)
                    {
                        field.colour_u = m_colour_u.data();
                        field.colour_v = m_colour_v.data();
                    }
                }
                m_on_field(field);
            }
        }
    }
    m_line_number++;
    m_stats.lines++;
    m_start += m_period;
    if (m_quality < 0.4f)
    {
        m_locked = false;
    }
}

//===================================================================================
//===================================================================================
// Finds the vertical sync, six half lines (five in PAL) that are low for most of their time, keeps
// counting when it is missed, and gives the line its row.
void AnalogDecoder::trackVertical(const Line& line)
{
    // The sync level looks like a grey 5 MHz higher. "evidence" cannot tell them apart: both 5 MHz
    // too low and exactly right are equally far from 5 MHz too high. "lower" does.
    const int32_t tip = static_cast<int32_t>(std::lrint(5.0f * kMhz - m_depth));
    const auto broad = [&line, tip](float from_us, float to_us)
    {
        int count = 0;
        int32_t lower = 0;
        for (int n = at(from_us); n < at(to_us); n++)
        {
            const size_t k = static_cast<size_t>(n);
            count += std::abs(line.value[k] - tip) < static_cast<int32_t>(0.7f * kMhz) ? 1 : 0;
            lower += line.lower[k];
        }
        return lower > 0 && count * 3 > (at(to_us) - at(from_us)) * 2;
    };
    const int field_length = m_standard->half_lines_per_field;
    for (const bool is_broad : {broad(8.0f, 25.0f), broad(39.8f, 56.8f)})
    {
        m_broad_run = is_broad ? m_broad_run + 1 : 0;
        if (m_broad_run == 4)
        {
            const int64_t start = m_half_line - 3;
            const bool expected = m_field_start >= 0 && std::llabs(start - m_field_start - field_length) <= 1;
            if (expected || m_field_start < 0 || m_missed_fields >= 3)
            {
                m_field_start = start;
                m_missed_fields = 0;
            }
        }
        m_half_line++;
    }
    if (m_field_start >= 0 && m_half_line - m_field_start > field_length + 8)
    {
        m_field_start += field_length;
        m_missed_fields++;
    }
    // The second field starts in the middle of a line. Rounding down puts its rows half a line below
    // those of the first field, as they are on a screen.
    const int64_t row = m_field_start < 0 ? -1 : (m_half_line - 2 - m_field_start - m_standard->first_row) >> 1;
    m_lines[m_line_number % 3].row = row >= 0 && row < m_standard->height ? static_cast<int>(row) : -1;
}

//===================================================================================
//===================================================================================
// Decides for every sample of a line whether it is 5 MHz higher than it looks, and draws it.
//
// One sample is not enough on a weak signal. The lines above and below count too where they have
// the same frequency, and of all ways through the line the best one is taken, with a price for
// jumps of the brightness. When one antenna fades, the time between the two tells nothing any more:
// then the jumps decide, with a hint from the line above and from the last picture. Both hints are
// weak on purpose. With twice the hint of the last picture, fast movements had twice the errors, and
// a stronger one of the line above damages the text of the OSD. A white stripe over the whole width is
// lost with one antenna at 0 dB: it is 5 MHz above black, so there is not even a jump.
//
// This is where most of the processor time goes. The Oculus Go runs at 1.1 GHz, so the loops are split
// in a way that leaves only the search itself and the look-ups to be done value by value.
void AnalogDecoder::drawLine(const Line& above, const Line& line, const Line& below)
{
    constexpr int kFrom = 44;
    constexpr int kTo = 316;
    constexpr int32_t kSame = static_cast<int32_t>(0.5f * kMhz);
    constexpr int32_t kLargestJump = static_cast<int32_t>(6.0f * kMhz);
    constexpr int32_t kHighest = static_cast<int32_t>(2.5f * kMhz);

    const float step = (m_standard->last_pixel_us - m_standard->first_pixel_us) * kRate / static_cast<float>(m_standard->width - 1);
    const float scale = 255.0f / (m_depth * m_standard->white);
    const float first_place = m_standard->first_pixel_us * kRate - 0.5f - line.offset + line.early;
    uint8_t* out = &m_picture[static_cast<size_t>(line.row * m_standard->width)];

    std::array<int32_t, kLineSamples> votes;
    // In 1/256.
    const int32_t weight = static_cast<int32_t>(line.certainty * 512.0f);
    const int32_t weight_above = static_cast<int32_t>(above.certainty * 256.0f);
    const int32_t weight_below = static_cast<int32_t>(below.certainty * 256.0f);
    const int32_t hint_above = m_last_row == line.row - 1 ? 8 : 0;
    constexpr int32_t kHintBefore = 13;
    // A difference larger than this tells nothing more.
    constexpr int32_t kFar = static_cast<int32_t>(3.0f * kMhz);
    const float from_pixel = 1.0f / scale;
    // The pixels of the last picture at the samples.
    std::array<uint8_t, kLineSamples> last_pixels;
    const int32_t pixels_per_sample = static_cast<int32_t>(65536.0f / step);
    int32_t pixel = static_cast<int32_t>(((static_cast<float>(kFrom) - first_place) / step + 0.5f) * 65536.0f);
    for (size_t n = kFrom; n < kTo; n++)
    {
        last_pixels[n] = out[std::clamp(pixel >> 16, 0, m_standard->width - 1)];
        pixel += pixels_per_sample;
    }
    const int32_t* __restrict values = line.value.data();
    const int32_t* __restrict values_above = above.value.data();
    const int32_t* __restrict values_below = below.value.data();
    const int32_t* __restrict last_brightness = m_last_brightness.data();
    // Prices of the change to each sample: with the same answer as before, from "as it is" to "higher",
    // and back. A frequency that is too high as it is cannot be higher still.
    std::array<int32_t, kLineSamples> stay;
    std::array<int32_t, kLineSamples> up;
    std::array<int32_t, kLineSamples> down;
    constexpr int32_t kTooHigh = 1 << 18;
#if defined(__aarch64__)
    static_assert((kTo - kFrom) % 4 == 0);
    const neon::Votes set = {weight, weight_above, weight_below, hint_above, kHintBefore, kSame, kFar, kHighest, kTooHigh, kLargestJump, from_pixel};
    for (size_t n = kFrom; n < kTo; n += 4)
    {
        neon::weigh(set, values + n, values_above + n, values_below + n, &line.evidence[n], &above.evidence[n], &below.evidence[n], last_brightness + n,
                    &last_pixels[n], &votes[n], &stay[n], &up[n], &down[n]);
    }
#else
    for (size_t n = kFrom; n < kTo; n++)
    {
        const int32_t value = values[n];
        // All bits are set where the lines have the same frequency.
        const int32_t same_above = -static_cast<int32_t>(std::abs(values_above[n] - value) < kSame);
        const int32_t same_below = -static_cast<int32_t>(std::abs(values_below[n] - value) < kSame);
        const auto hint = [=](int32_t known)
        {
            return std::min(std::abs(value + 65536 - known), kFar) - std::min(std::abs(value - known), kFar);
        };
        const int32_t before = static_cast<int32_t>(static_cast<float>(last_pixels[n]) * from_pixel);
        votes[n] = (weight * line.evidence[n] + weight_above * (above.evidence[n] & same_above) + weight_below * (below.evidence[n] & same_below) +
                    hint_above * hint(last_brightness[n]) + kHintBefore * hint(before)) >> 8;
    }

    for (size_t n = kFrom; n < kTo; n++)
    {
        const int32_t change = values[n] - values[n - 1];
        stay[n] = std::min(std::abs(change), kLargestJump) >> 3;
        up[n] = std::min(std::abs(change + 65536), kLargestJump) >> 3;
        down[n] = std::min(std::abs(change - 65536), kLargestJump) >> 3;
        votes[n] += values[n] > kHighest ? kTooHigh : 0;
    }
#endif
    // The first sample has none before it.
    stay[kFrom] = 0;
    up[kFrom] = 65536 >> 3;
    down[kFrom] = 65536 >> 3;
    // What the best way to "higher" costs more than the best one to "as it is", and where each came from.
    // Only this difference matters.
    std::array<uint8_t, kLineSamples> came;
    int32_t more = 1 << 20;
    for (size_t n = kFrom; n < kTo; n++)
    {
        const int32_t low_from_high = more + down[n];
        const int32_t high_from_high = more + stay[n];
        came[n] = static_cast<uint8_t>(static_cast<int>(low_from_high < stay[n]) + 2 * static_cast<int>(high_from_high < up[n]));
        more = std::min(high_from_high, up[n]) - std::min(low_from_high, stay[n]) + votes[n];
    }
    std::array<int32_t, kLineSamples> brightness;
    int state = more < 0 ? 1 : 0;
    for (size_t n = kTo; n-- > kFrom;)
    {
        brightness[n] = line.value[n] + (state << 16);
        state = (came[n] >> state) & 1;
    }
    m_last_brightness = brightness;
    m_last_row = line.row;

    if (m_colour)
    {
        for (size_t n = kColourFrom - kReach; n < kFrom; n++)
        {
            brightness[n] = line.value[n];
        }
        for (size_t n = kTo; n < kLineSamples; n++)
        {
            brightness[n] = line.value[n];
        }
        drawColour(line, brightness);
    }

    // Pixels between the samples, with a cubic curve through the four nearest. The levels are in 1/32 of
    // a pixel value.
    std::array<int16_t, kLineSamples> levels;
    for (size_t n = kFrom; n < kLineSamples; n++)
    {
        levels[n] = static_cast<int16_t>(std::clamp(static_cast<float>(brightness[n]) * (32.0f * scale), -32767.0f, 32767.0f));
    }
    const auto& weights = cubic();
    const int32_t width = m_standard->width;
    const uint32_t places_per_pixel = static_cast<uint32_t>(step * 65536.0f + 0.5f);
    uint32_t place = static_cast<uint32_t>(first_place * 65536.0f + 128.0f);
#if defined(__aarch64__)
    neon::pixels(levels.data(), weights.data(), place, places_per_pixel, out, width);
#else
    for (int32_t x = 0; x < width; x++)
    {
        const int16_t* p = &levels[(place >> 16) - 1];
        const std::array<int16_t, 4>& w = weights[(place >> 8) & 255];
        const int32_t sum = p[0] * w[0] + p[1] * w[1] + p[2] * w[2] + p[3] * w[3];
        out[x] = static_cast<uint8_t>(std::clamp(sum >> 19, 0, 255));
        place += places_per_pixel;
    }
#endif
}

//===================================================================================
//===================================================================================
// Makes the filter that passes the colour carrier and stops the brightness, for the present time
// between the antennas.
//
// A phase has a weight for each sample of both antennas around the middle. The weights are the best
// ones in the sense of least squares for a list of frequencies: one at the carrier, falling off to
// both sides, and none at all others, above all at the low ones, where the brightness is strong. The
// noise counts like a further frequency. The sum of the weights has to be zero, because the phase
// itself has no meaning.
void AnalogDecoder::designColourFilter()
{
    using Complex = std::complex<double>;
    constexpr int kUnknowns = 2 * kTaps - 1;
    constexpr int kFrequencies = 110;
    constexpr double kTurn = 6.283185307179586;
    constexpr double kNoise = 0.05;
    constexpr double kZeroSum = 1e6;
    constexpr double kWidth = 0.4;                    // MHz
    const double carrier = m_standard->carrier_turns / m_standard->period * static_cast<double>(kRate);
    const double later = 0.5 * (1.0 - static_cast<double>(m_split));

    // Times in samples: antenna A from -kReach to kReach, then B, of which the last is outside.
    std::array<double, kUnknowns> time;
    for (int n = 0; n < kUnknowns; n++)
    {
        time[static_cast<size_t>(n)] = n < kTaps ? n - kReach : n - kTaps - kReach + later;
    }
    std::array<std::array<Complex, kUnknowns + 1>, kUnknowns> matrix = {};
    for (size_t row = 0; row < kUnknowns; row++)
    {
        for (size_t column = 0; column < kUnknowns; column++)
        {
            matrix[row][column] = kZeroSum + (row == column ? kNoise * kFrequencies : 0.0);
        }
    }
    for (int k = 0; k < kFrequencies; k++)
    {
        const double mhz = -5.5 + 11.0 * (k + 0.5) / kFrequencies;
        const double wanted = std::exp(-(mhz - carrier) * (mhz - carrier) / (kWidth * kWidth));
        double weight = 1.0;
        if (std::fabs(mhz) < 3.0)
        {
            // The phase of a frequency modulated signal falls with the frequency.
            weight = 3.0 / std::max(std::fabs(mhz), 0.15);
        }
        else if (std::fabs(std::fabs(mhz) - carrier) > 0.9)
        {
            weight = 0.2;
        }
        std::array<Complex, kUnknowns> wave;
        for (size_t n = 0; n < kUnknowns; n++)
        {
            wave[n] = std::polar(weight, kTurn * mhz / static_cast<double>(kRate) * time[n]);
        }
        for (size_t row = 0; row < kUnknowns; row++)
        {
            const Complex turned = std::conj(wave[row]);
            for (size_t column = row; column < kUnknowns; column++)
            {
                matrix[row][column] += times(turned, wave[column]);
            }
            matrix[row][kUnknowns] += turned * (wanted * weight);
        }
    }
    // The other half mirrors it.
    for (size_t row = 0; row < kUnknowns; row++)
    {
        for (size_t column = 0; column < row; column++)
        {
            matrix[row][column] = std::conj(matrix[column][row]);
        }
    }
    // The matrix is positive definite, so the elimination needs no exchange of rows.
    for (size_t pivot = 0; pivot < kUnknowns; pivot++)
    {
        for (size_t row = pivot + 1; row < kUnknowns; row++)
        {
            const Complex factor = matrix[row][pivot] / matrix[pivot][pivot];
            for (size_t column = pivot; column <= kUnknowns; column++)
            {
                matrix[row][column] -= times(factor, matrix[pivot][column]);
            }
        }
    }
    std::array<Complex, 2 * kTaps> weights = {};
    for (size_t row = kUnknowns; row-- > 0;)
    {
        Complex rest = matrix[row][kUnknowns];
        for (size_t column = row + 1; column < kUnknowns; column++)
        {
            rest -= times(matrix[row][column], weights[column]);
        }
        weights[row] = rest / matrix[row][row];
    }

    Complex gain = 0;
    for (size_t n = 0; n < kUnknowns; n++)
    {
        gain += weights[n] * std::polar(1.0, kTurn * carrier / static_cast<double>(kRate) * time[n]);
    }
    m_filter.gain = static_cast<float>(std::abs(gain));

    // From weights of phases to weights of phase steps, which are small numbers. A phase after the
    // middle is the sum of the steps up to it, and that of antenna B the one of the next A less the
    // short step.
    for (int k = -kReach; k <= kReach; k++)
    {
        Complex sum = 0;
        for (int other = -kReach; other <= kReach; other++)
        {
            const Complex a = weights[static_cast<size_t>(other + kReach)];
            const Complex b = weights[static_cast<size_t>(other + kReach + kTaps)];
            if (k >= 0)
            {
                sum += (other > k ? a : 0.0) + (other >= k ? b : 0.0);
            }
            else
            {
                sum -= (other <= k ? a : 0.0) + (other < k ? b : 0.0);
            }
        }
        const size_t tap = static_cast<size_t>(k + kReach);
        const Complex b = weights[tap + kTaps];
        m_filter.step_re[tap] = static_cast<float>(sum.real());
        m_filter.step_im[tap] = static_cast<float>(sum.imag());
        m_filter.short_re[tap] = static_cast<float>(-b.real());
        m_filter.short_im[tap] = static_cast<float>(-b.imag());
    }
    m_filter.split = m_split;
}

//===================================================================================
//===================================================================================
// Turns the carrier so that the burst of every line lies at 180 degrees, where it is by definition,
// and measures how strong it is. In PAL it lies 45 degrees to one side and to the other by turns,
// which shows the lines whose red part is turned round.
void AnalogDecoder::trackBurst(const Line& line)
{
    float re = 0;
    float im = 0;
    constexpr int kFrom = 31;
    constexpr int kTo = 36;
    for (int n = kFrom; n < kTo; n++)
    {
        float x = 0;
        float y = 0;
        for (int k = 0; k < kTaps; k++)
        {
            const size_t from = static_cast<size_t>(n + k - kReach);
            const size_t tap = static_cast<size_t>(k);
            const float step = static_cast<float>(line.value[from] - line.added[from]);
            const float short_step = static_cast<float>(line.short_step[from]);
            x += m_filter.step_re[tap] * step + m_filter.short_re[tap] * short_step;
            y += m_filter.step_im[tap] * step + m_filter.short_im[tap] * short_step;
        }
        const float angle = -6.2831853f * (line.carrier + static_cast<float>(n * m_carrier_step));
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        re -= (x * c - y * s) / static_cast<float>(kTo - kFrom);
        im -= (x * s + y * c) / static_cast<float>(kTo - kFrom);
    }
    // Fast at first, then over about 20 lines for the phase and 100 for the size.
    m_burst_lines++;
    if (m_burst_lines == 1)
    {
        m_burst_re = std::hypot(re, im);
        m_burst_im = 0;
        m_swing = 0;
        m_burst = m_burst_re;
        m_burst_noise = m_burst_re * m_burst_re;
        m_carrier += static_cast<double>(std::atan2(im, re)) / 6.283185307179586;
        return;
    }
    const float gain = std::max(0.05f, 1.0f / static_cast<float>(m_burst_lines));
    const float size = std::max(m_burst_re, 1.0f);
    const float slow = std::max(0.01f, 1.0f / static_cast<float>(m_burst_lines));
    if (m_standard->pal)
    {
        m_swing += slow * (im * line.red - m_swing);
        im -= m_swing * line.red;
    }
    const float turns = std::clamp(im / size, -1.0f, 1.0f) * 0.1591549f;
    m_carrier += static_cast<double>(gain * turns);
    m_carrier_step += static_cast<double>(0.25f * gain * gain * turns) / m_period;
    m_burst_re += slow * (re - m_burst_re);
    m_burst_im += slow * (im - m_burst_im);
    const float off_re = re - m_burst_re;
    const float off_im = im - m_burst_im;
    m_burst_noise += slow * (off_re * off_re + off_im * off_im - m_burst_noise);
    m_burst = std::hypot(m_burst_re, m_swing);
}

//===================================================================================
//===================================================================================
// Decodes the colour of a line and takes the carrier out of its brightness, where it would be seen
// as dots.
void AnalogDecoder::drawColour(const Line& line, std::array<int32_t, kLineSamples>& brightness)
{
    // Even and odd samples apart, so that neighbouring places are neighbours in memory.
    constexpr size_t kFrom = kColourFrom - kReach;
    constexpr size_t kHalf = kColourPlaces + kReach + 1;
    std::array<std::array<float, kHalf>, 2> steps;
    std::array<std::array<float, kHalf>, 2> short_steps;
    constexpr size_t kInside = (kLineSamples - kFrom) / 2;
    static_assert(kInside < kHalf);
    for (size_t n = 0; n < kInside; n++)
    {
        const size_t from = kFrom + 2 * n;
        steps[0][n] = static_cast<float>(brightness[from] - line.added[from]);
        steps[1][n] = static_cast<float>(brightness[from + 1] - line.added[from + 1]);
        short_steps[0][n] = static_cast<float>(line.short_step[from]);
        short_steps[1][n] = static_cast<float>(line.short_step[from + 1]);
    }
    // Beyond the end the last sample goes on.
    for (size_t n = kInside; n < kHalf; n++)
    {
        for (size_t odd = 0; odd < 2; odd++)
        {
            const size_t from = std::min(kFrom + 2 * n + odd, static_cast<size_t>(kLineSamples - 1));
            steps[odd][n] = static_cast<float>(brightness[from] - line.added[from]);
            short_steps[odd][n] = static_cast<float>(line.short_step[from]);
        }
    }
    std::array<float, kColourPlaces + 1> re = {};
    std::array<float, kColourPlaces + 1> im = {};
#if defined(__aarch64__)
    std::array<std::array<float, 4>, kTaps> weights;
    for (size_t k = 0; k < kTaps; k++)
    {
        weights[k] = {m_filter.step_re[k], m_filter.step_im[k], m_filter.short_re[k], m_filter.short_im[k]};
    }
    neon::filter<kColourPlaces>(weights, {steps[0].data(), steps[1].data()}, {short_steps[0].data(), short_steps[1].data()}, re.data(), im.data());
#else
    // Four weights at a time, or most of the time would go into reading and writing the sums.
    static_assert(kTaps == 11);
    for (size_t k = 0; k < kTaps; k += 4)
    {
        const float* __restrict step_0 = steps[0].data() + k / 2;
        const float* __restrict step_1 = steps[1].data() + k / 2;
        const float* __restrict short_0 = short_steps[0].data() + k / 2;
        const float* __restrict short_1 = short_steps[1].data() + k / 2;
        float* __restrict out_re = re.data();
        float* __restrict out_im = im.data();
        const auto four = [k](const std::array<float, kTaps>& weights)
        {
            return std::array<float, 4>{weights[k], weights[k + 1], weights[k + 2], k + 3 < kTaps ? weights[k + 3] : 0.0f};
        };
        const std::array<float, 4> a_re = four(m_filter.step_re);
        const std::array<float, 4> a_im = four(m_filter.step_im);
        const std::array<float, 4> b_re = four(m_filter.short_re);
        const std::array<float, 4> b_im = four(m_filter.short_im);
        for (size_t n = 0; n < kColourPlaces; n++)
        {
            out_re[n] += a_re[0] * step_0[n] + a_re[1] * step_1[n] + a_re[2] * step_0[n + 1] + a_re[3] * step_1[n + 1] +
                         b_re[0] * short_0[n] + b_re[1] * short_1[n] + b_re[2] * short_0[n + 1] + b_re[3] * short_1[n + 1];
            out_im[n] += a_im[0] * step_0[n] + a_im[1] * step_1[n] + a_im[2] * step_0[n + 1] + a_im[3] * step_1[n + 1] +
                         b_im[0] * short_0[n] + b_im[1] * short_1[n] + b_im[2] * short_0[n + 1] + b_im[3] * short_1[n + 1];
        }
    }
#endif

    if (m_stats.colour > 0.0f)
    {
        // The filter gives half of the carrier in the phase, the part that turns forwards. The step
        // of a sample is the difference of two phases. The places between are the mean of those
        // beside them, turned by one sample each.
        const float angle = 6.2831853f * static_cast<float>(m_carrier_step);
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        // A weak carrier gives no visible dots, but the noise found with it would be: so only as much
        // is taken out as the carrier is above the noise.
        const float size = 2.0f / m_filter.gain * m_stats.burst_snr / (m_stats.burst_snr + 10.0f);
        // The steps of antenna B see it a little earlier.
        const float back = angle * 0.5f * (1.0f + m_split);
        const std::complex<float> z(c, s);
        const std::complex<float> mix = size * ((1.0f - line.share_b) + line.share_b * std::polar(1.0f, -back));
        const std::complex<float> even = mix * (z - 1.0f);
        const std::complex<float> next = 0.5f * mix * (1.0f - std::conj(z));
        const std::complex<float> last = 0.5f * mix * (z * z - z);
        for (size_t n = 0; n + 1 < kColourPlaces; n++)
        {
            const size_t place = kColourFrom + 2 * n;
            brightness[place] -= static_cast<int32_t>(even.real() * re[n] - even.imag() * im[n]);
            brightness[place + 1] -= static_cast<int32_t>(last.real() * re[n] - last.imag() * im[n] + next.real() * re[n + 1] - next.imag() * im[n + 1]);
        }
    }

    // Down to the colour: the carrier turns by the same angle from place to place.
    const double turn = -6.283185307179586;
    const double start = turn * (static_cast<double>(line.carrier) + kColourFrom * m_carrier_step);
    // The burst is half as large as the sync pulse is deep. What the camera and the transmitter take
    // from the carrier is the same for the burst and for the picture.
    const float burst = std::max(m_burst, 0.002f * m_depth);
    const float scale = 0.5f / (burst * m_standard->white) * static_cast<float>(kColourUnit);
    // Where red is not turned round, the burst swings towards it. The burst was measured opposite to
    // the way it is sent, so there it is negative.
    const float red = m_swing > 0.0f ? -line.red : line.red;
    for (float& value : re)
    {
        value *= scale;
    }
    for (float& value : im)
    {
        value *= scale;
    }
    // The first four units, and the turn over four places. No colour is larger than 0.63 of white, and
    // noise that is may not overflow. Real and imaginary part side by side.
    std::array<std::array<float, 4>, 2> units;
    for (size_t n = 0; n < 4; n++)
    {
        units[0][n] = static_cast<float>(std::cos(start + static_cast<double>(2 * n) * turn * m_carrier_step));
        units[1][n] = static_cast<float>(std::sin(start + static_cast<double>(2 * n) * turn * m_carrier_step));
    }
    const std::array<float, 2> four_places = {static_cast<float>(std::cos(8 * turn * m_carrier_step)), static_cast<float>(std::sin(8 * turn * m_carrier_step))};
    std::array<int16_t, 2 * (kColourPlaces + 1)> places;
#if defined(__aarch64__)
    neon::turn(re.data(), im.data(), kColourPlaces, units, four_places, places.data());
#else
    for (size_t n = 0; n < kColourPlaces; n++)
    {
        float& unit_re = units[0][n % 4];
        float& unit_im = units[1][n % 4];
        places[2 * n] = static_cast<int16_t>(std::clamp(re[n] * unit_re - im[n] * unit_im, -4096.0f, 4096.0f));
        places[2 * n + 1] = static_cast<int16_t>(std::clamp(re[n] * unit_im + im[n] * unit_re, -4096.0f, 4096.0f));
        const float next = unit_re * four_places[0] - unit_im * four_places[1];
        unit_im = unit_re * four_places[1] + unit_im * four_places[0];
        unit_re = next;
    }
#endif
    places[2 * kColourPlaces] = places[2 * kColourPlaces - 2];
    places[2 * kColourPlaces + 1] = places[2 * kColourPlaces - 1];
    if (red < 0.0f)
    {
        for (size_t n = 0; n <= kColourPlaces; n++)
        {
            places[2 * n + 1] = static_cast<int16_t>(-places[2 * n + 1]);
        }
    }

    const int width = m_standard->width / 2;
    const float pixel = (m_standard->last_pixel_us - m_standard->first_pixel_us) * kRate / static_cast<float>(m_standard->width - 1);
    int16_t* out_u = &m_raw_u[static_cast<size_t>(line.row * width)];
    int16_t* out_v = &m_raw_v[static_cast<size_t>(line.row * width)];
    const float first_place = 0.5f * (m_standard->first_pixel_us * kRate + 0.5f * pixel - line.offset - static_cast<float>(kColourFrom));
    uint32_t place = static_cast<uint32_t>(first_place * 65536.0f + 128.0f);
    const uint32_t places_per_pixel = static_cast<uint32_t>(pixel * 65536.0f + 0.5f);
#if defined(__aarch64__)
    neon::colours(places.data(), place, places_per_pixel, out_u, out_v, width);
#else
    for (int x = 0; x < width; x++)
    {
        const int16_t* here = &places[2 * (place >> 16)];
        const int32_t t = static_cast<int32_t>((place >> 8) & 255);
        out_u[x] = static_cast<int16_t>((here[0] * (256 - t) + here[2] * t) >> 8);
        out_v[x] = static_cast<int16_t>((here[1] * (256 - t) + here[3] * t) >> 8);
        place += places_per_pixel;
    }
#endif
}

//===================================================================================
//===================================================================================
// Takes the noise out of the colour of a field and decides how much of it is shown.
//
// Colour needs much more signal than brightness, and it may be coarse. So it is averaged with the
// rows above and below, and with the fields before where the picture does not move.
void AnalogDecoder::finishColour(bool second)
{
    const float snr = (m_burst * m_burst) / std::max(m_burst_noise, 1.0f);
    // With less than that the colours are only noise.
    m_stats.colour = std::clamp((snr - 1.0f) * 0.5f, 0.0f, 1.0f);
    m_stats.burst_snr = snr;

    const int width = m_standard->width / 2;
    const int height = m_standard->height;
    uint8_t* before = m_before[second ? 1 : 0].data();
    // Change of the brightness, with two places without any at both ends.
    std::array<int16_t, kColourWidth + 4> change = {};
    std::array<float, kColourWidth> fresh;
    for (int row = 0; row < height; row++)
    {
        const uint8_t* __restrict pixels = m_picture.data() + row * m_standard->width;
        uint8_t* __restrict old = before + row * width;
        int16_t* __restrict out_change = change.data() + 2;
        for (int x = 0; x < width; x++)
        {
            const int now = (pixels[2 * x] + pixels[2 * x + 1] + 1) >> 1;
            out_change[x] = static_cast<int16_t>(now - old[x]);
            old[x] = static_cast<uint8_t>(now);
        }
        // Mean change over five places: less than 4 of 255 is noise, 16 surely a movement.
        const int16_t* __restrict c = change.data();
        for (int x = 0; x < width; x++)
        {
            const float sum = std::fabs(static_cast<float>(c[x] + c[x + 1] + c[x + 2] + c[x + 3] + c[x + 4]));
            const float share = (sum * 0.2f - 4.0f) * 0.0667f + kNewColour;
            const float at_least = share < kNewColour ? kNewColour : share;
            fresh[static_cast<size_t>(x)] = at_least > 1.0f ? 1.0f : at_least;
        }
        // Brightness that got through the filter changes its sign with every line in NTSC, and turns by
        // a quarter in PAL: over three or five rows it cancels.
        const auto from_row = [row, height, width](int offset) { return std::clamp(row + offset, 0, height - 1) * width; };
        for (const auto& [raw, shown] : {std::pair{&m_raw_u, &m_colour_u}, std::pair{&m_raw_v, &m_colour_v}})
        {
            const int16_t* __restrict higher = raw->data() + from_row(-2);
            const int16_t* __restrict up = raw->data() + from_row(-1);
            const int16_t* __restrict here = raw->data() + from_row(0);
            const int16_t* __restrict down = raw->data() + from_row(1);
            const int16_t* __restrict lower = raw->data() + from_row(2);
            int16_t* __restrict out = shown->data() + row * width;
            const float strength = 0.125f * m_stats.colour;
            const int beside = m_standard->pal ? 1 : 0;
            for (int x = 0; x < width; x++)
            {
                const float value = static_cast<float>(2 * (up[x] + here[x] + down[x]) + beside * (higher[x] + lower[x]) + (1 - beside) * 2 * here[x]) * strength;
                const float last = static_cast<float>(out[x]);
                out[x] = static_cast<int16_t>(last + fresh[static_cast<size_t>(x)] * (value - last));
            }
        }
    }
}

//===================================================================================
//===================================================================================
// What the decoder found out about the signal.
AnalogDecoder::Stats AnalogDecoder::stats() const
{
    Stats result = m_stats;
    result.locked = m_locked;
    result.pal = m_standard->pal;
    // A phase step is the difference of two phases, whose noise is half that of the signal each.
    const float radians = 39.4784f * m_step_noise;
    result.snr_db = m_locked ? -10.0f * std::log10(std::max(radians, 1e-5f)) : 0.0f;
    result.period_us = static_cast<float>(m_period / kRate);
    result.sync_depth_mhz = m_depth / kMhz;
    result.skew_ns = 0.5f * (1.0f - m_split) * 1000.0f / kRate;
    if (!m_locked || !m_colour)
    {
        result.colour = 0;
        result.burst_snr = 0;
    }
    else
    {
        // The filter works on phases: a frequency is as much larger as the carrier turns in a sample.
        result.burst_mhz = 2.0f * 6.2831853f * static_cast<float>(m_carrier_step) * m_burst / (kMhz * m_filter.gain);
    }
    return result;
}

//===================================================================================
//===================================================================================
// The rows of the first field lie at 0, 2, 4... and those of the second at 1, 3, 5... Both are drawn
// for the heights in the middle: a quarter of the way to the next row, or to the one before. The
// colour is already an average over more rows than that.
void drawField(const AnalogDecoder::Field& field, uint8_t* rgba)
{
    for (int row = 0; row < field.height; row++)
    {
        const int other = std::clamp(field.second ? row - 1 : row + 1, 0, field.height - 1);
        const uint8_t* near_row = field.pixels + row * field.width;
        const uint8_t* far_row = field.pixels + other * field.width;
        uint8_t* __restrict out = rgba + 4 * row * field.width;
        if (field.colour_u != nullptr)
        {
            const int width = field.width / 2;
            const int16_t* __restrict u = field.colour_u + row * width;
            const int16_t* __restrict v = field.colour_v + row * width;
#if defined(__aarch64__)
            std::array<std::array<int16_t, AnalogDecoder::kMaxWidth / 2 + 2>, 2> wider;
            for (const auto& [from, to] : {std::pair{u, wider[0].data()}, std::pair{v, wider[1].data()}})
            {
                std::copy(from, from + width, to + 1);
                to[0] = from[0];
                to[width + 1] = from[width - 1];
            }
            neon::colourRow(near_row, far_row, wider[0].data() + 1, wider[1].data() + 1, out, field.width);
#else
            for (int x = 0; x < width; x++)
            {
                const int left = std::max(x - 1, 0);
                const int right = std::min(x + 1, width - 1);
                for (int k = 0; k < 2; k++)
                {
                    // Between the two nearest places of the colour. All in 1/1024 of a step of the
                    // picture, 1/16 of which is a step of the colour.
                    const int beside = k == 0 ? left : right;
                    const int32_t blue = (3 * u[x] + u[beside]) >> 2;
                    const int32_t red = (3 * v[x] + v[beside]) >> 2;
                    const int32_t y = ((3 * near_row[2 * x + k] + far_row[2 * x + k]) << 8) + 512;
                    uint8_t* pixel = out + 4 * (2 * x + k);
                    pixel[0] = static_cast<uint8_t>(std::clamp((y + 73 * red) >> 10, 0, 255));
                    pixel[1] = static_cast<uint8_t>(std::clamp((y - 25 * blue - 37 * red) >> 10, 0, 255));
                    pixel[2] = static_cast<uint8_t>(std::clamp((y + 130 * blue) >> 10, 0, 255));
                    pixel[3] = 255;
                }
            }
#endif
            continue;
        }
        for (int x = 0; x < field.width; x++)
        {
            const uint8_t value = static_cast<uint8_t>((3 * near_row[x] + far_row[x] + 2) >> 2);
            out[4 * x] = value;
            out[4 * x + 1] = value;
            out[4 * x + 2] = value;
            out[4 * x + 3] = 255;
        }
    }
}

} // namespace gs::analog
