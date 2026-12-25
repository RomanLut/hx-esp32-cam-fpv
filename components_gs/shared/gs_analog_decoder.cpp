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
// Largest and smallest share of a new field in the averaged colour where nothing moves.
constexpr float kNewColour = 0.2f;
constexpr float kLeastNewColour = 0.03f;
// Part of the noise is the same in many fields and does not get less in a longer mean than that of this share.
constexpr float kLeastDoubt = 0.06f;
// Noise of the colour, as a part of white, that the largest share is good for, and the most that is shown
// where something moves and there is no average.
constexpr float kCalmColour = 0.07f;
constexpr float kMovingColour = 0.1f;
// Most noise of a phase between the antennas that is counted, in turns squared: one that points anywhere has
// 1/12.
constexpr float kMostNoise = 0.1f;
// Lines after which the carrier is followed exactly.
constexpr int kSettled = 800;
// Weight of a line in the size and the noise of the colour burst: a mean over about a field. Over a third of a field
// the ratio of the two came out anywhere from half to twice its value with a weak signal.
constexpr float kBurstWeight = 0.003f;
// Power of the burst, as a multiple of its noise in a line, from which on colour is shown, and shown fully. Noise alone
// stays below 0.05. In a recording at 8 dB it was 0.16, and the mean over the fields still made right colours of that.
constexpr float kWeakestBurst = 0.08f;
constexpr float kSureBurst = 0.2f;
// Unit of a phase, squared, for one radian squared.
constexpr float kPhaseUnits = 65536.0f * 65536.0f / 39.4784f;
// Least noise of a phase that the colour filter is made for, in radians squared.
constexpr float kLeastPhaseNoise = 0.0003f;
// Difference between the two parts of a step that the receive filters give, as a share of it: 177 ns.
constexpr float kFilterSplit = -0.77f;

// Lines and blocks are counted up to here, for means that are fast at first. More would overflow after
// some hours.
constexpr int kCounted = 1000;
// The noise of an antenna is at least that of rounding its samples to whole numbers. Without this,
// an antenna that gives only zeros would be the best one.
constexpr float kLeastNoise = 0.004f;

// Where the phase between the antennas lies if a frequency is 5 MHz higher than it looks.
constexpr int32_t kHigher = static_cast<int32_t>((1.0f + kFilterSplit) * 65536.0f);
// How large the parts of the curve of the echoes are at most times: mean squares in turns, for a frequency
// in units of 5 MHz.
constexpr std::array<float, 3> kEchoVariance = {0.0025f, 0.0144f, 0.0064f};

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
inline std::array<float, 4> unpack(uint64_t sample)
{
    const uint32_t low = static_cast<uint32_t>(sample);
    const uint32_t high = static_cast<uint32_t>(sample >> 32);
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
AnalogDecoder::AnalogDecoder(FieldCallback on_field, bool second_thread, RowsCallback on_rows)
    : m_on_field(std::move(on_field)), m_on_rows(std::move(on_rows)), m_picture(static_cast<size_t>(kMaxWidth) * kMaxHeight), m_shown(m_picture.size()), m_drawings(second_thread ? kDrawings : 1)
{
    m_fields.fill(m_picture);
    if (second_thread)
    {
        m_second_thread = std::thread([this] { runSecondThread(); });
    }
}

//===================================================================================
//===================================================================================
// Ends the second thread after the last line.
AnalogDecoder::~AnalogDecoder()
{
    if (m_second_thread.joinable())
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_more.notify_one();
        m_second_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Draws the lines in the order in which they were given.
void AnalogDecoder::runSecondThread()
{
    uint64_t drawn = 0;
    while (true)
    {
        if (drawn == m_given.load(std::memory_order_acquire))
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_more.wait(lock, [this, drawn] { return m_stopping || drawn != m_given; });
            if (drawn == m_given)
            {
                return;
            }
        }
        drawLine(m_drawings[drawn % m_drawings.size()]);
        drawn++;
        // Either this sees that the other thread waits, or that one sees the new count before it does:
        // both are in the one order of all such accesses.
        m_drawn = drawn;
        if (drawn >= m_awaited)
        {
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
            }
            m_less.notify_one();
        }
    }
}

//===================================================================================
//===================================================================================
// Lets the second thread go on if it sleeps.
void AnalogDecoder::wakeSecondThread()
{
    {
        // It may be between its look at the count and its sleep.
        const std::lock_guard<std::mutex> lock(m_mutex);
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Waits until so many lines are drawn.
void AnalogDecoder::waitForDrawing(uint64_t count)
{
    if (!m_second_thread.joinable() || m_drawn.load(std::memory_order_acquire) >= count)
    {
        return;
    }
    wakeSecondThread();
    std::unique_lock<std::mutex> lock(m_mutex);
    m_awaited = count;
    m_less.wait(lock, [this, count] { return m_drawn >= count; });
    m_awaited = UINT64_MAX;
}

//===================================================================================
//===================================================================================
// Without a second thread there is nothing to wait for.
void AnalogDecoder::finish()
{
    waitForDrawing(m_given.load(std::memory_order_relaxed));
}

//===================================================================================
//===================================================================================
// The place in the ring that is filled next. When the second thread is a whole ring behind, this waits
// for it, so that no line gets lost.
AnalogDecoder::Drawing& AnalogDecoder::nextDrawing()
{
    const uint64_t given = m_given.load(std::memory_order_relaxed);
    if (given >= m_drawings.size())
    {
        waitForDrawing(given + 1 - m_drawings.size());
    }
    return m_drawings[given % m_drawings.size()];
}

//===================================================================================
//===================================================================================
// Has the line drawn that nextDrawing() gave the place for.
void AnalogDecoder::giveDrawing()
{
    const uint64_t given = m_given.load(std::memory_order_relaxed);
    Drawing& drawing = m_drawings[given % m_drawings.size()];
    if (!m_second_thread.joinable())
    {
        drawLine(drawing);
        return;
    }
    m_row_given[static_cast<size_t>(drawing.row)] = given + 1;
    m_given = given + 1;
    // Waking a thread costs about as much as drawing a line, so not for each.
    if (drawing.ends_field || (given + 1) % 8 == 0)
    {
        wakeSecondThread();
    }
}

//===================================================================================
//===================================================================================
// Starts again, keeping the counters.
void AnalogDecoder::reset()
{
    m_locked = false;
    drop(m_phase_a.size());
    clearPicture();
}

//===================================================================================
//===================================================================================
// Forgets the pictures, which the next ones would take hints and colours from.
void AnalogDecoder::clearPicture()
{
    finish();
    m_drawn_field = -1;
    std::fill(m_picture.begin(), m_picture.end(), static_cast<uint8_t>(0));
    m_fields.fill(m_picture);
    for (std::vector<int16_t>* plane : {&m_raw_u, &m_raw_v, &m_mean_u, &m_mean_v, &m_colour_u, &m_colour_v})
    {
        std::fill(plane->begin(), plane->end(), static_cast<int16_t>(0));
    }
    for (std::vector<uint8_t>& before : m_before)
    {
        std::fill(before.begin(), before.end(), static_cast<uint8_t>(0));
    }
}

//===================================================================================
//===================================================================================
// Forgets the lines worked on so far: the next ones do not follow them.
void AnalogDecoder::clearLines()
{
    for (Line& line : m_lines)
    {
        line.row = -1;
        line.certainty = 0;
    }
    m_last_row = -2;
    m_broad_run = 0;
    m_broad_lower = 0;
}

//===================================================================================
//===================================================================================
// Takes samples off the start of the buffers.
void AnalogDecoder::drop(size_t count)
{
    const auto end = static_cast<std::ptrdiff_t>(count);
    m_phase_a.erase(m_phase_a.begin(), m_phase_a.begin() + end);
    m_phase_b.erase(m_phase_b.begin(), m_phase_b.begin() + end);
    m_power_a.erase(m_power_a.begin(), m_power_a.begin() + end);
    m_power_b.erase(m_power_b.begin(), m_power_b.begin() + end);
    m_start -= static_cast<double>(count);
    m_dropped += static_cast<int64_t>(count);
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
    finish();
    m_colour = wanted;
    m_stats.colour = 0;
    m_stats.burst_snr = 0;
    m_burst_lines = 0;
    m_colour_fields = 0;
    m_planned_field = -1;
    m_carrier_step = 0;
    const size_t size = wanted ? static_cast<size_t>(kColourWidth) * kMaxHeight : 0;
    for (std::vector<int16_t>* plane : {&m_raw_u, &m_raw_v, &m_mean_u, &m_mean_v, &m_colour_u, &m_colour_v})
    {
        plane->assign(size, 0);
    }
    for (std::vector<uint8_t>& before : m_before)
    {
        before.assign(size, 0);
    }
    // The lines worked on so far were not prepared for the colour.
    clearLines();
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
        // drop() takes the samples in the buffer off again.
        m_start += static_cast<double>(lines) * m_period - static_cast<double>(count);
        m_half_line += 2 * lines;
        m_curve.age(static_cast<float>(lines));
        clearLines();
    }
    drop(m_phase_a.size());
    m_dropped += static_cast<int64_t>(count);
}

//===================================================================================
//===================================================================================
// Decodes all lines that are complete with the new samples.
void AnalogDecoder::push(const uint64_t* samples, size_t count)
{
    appendPhases(samples, count);
    while (true)
    {
        if (!m_locked)
        {
            if (m_phase_a.size() < kAcquireSamples || !acquire())
            {
                break;
            }
        }
        if (m_start + kAfter >= static_cast<double>(m_phase_a.size()))
        {
            break;
        }
        processLine();
        if (!m_locked)
        {
            // The search goes on after the samples that led to nothing, or it would find the same again.
            drop(static_cast<size_t>(m_start));
        }
    }
    if (!m_locked)
    {
        // Nothing found: the next try takes new samples only, or noise would cost more processor
        // time than a picture.
        if (m_phase_a.size() >= kAcquireSamples)
        {
            drop(m_phase_a.size());
        }
        return;
    }
    // Keep what the next line needs. After a gap it may begin beyond the samples that are here.
    const double keep_from = m_start - kBefore;
    if (keep_from >= 1)
    {
        drop(std::min(static_cast<size_t>(keep_from), m_phase_a.size()));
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
void AnalogDecoder::measureBalance(Balance& balance, const uint64_t* samples, size_t count, bool antenna_b)
{
    constexpr size_t kStep = 32;
    // An RTL8822B has offsets of about 14, antenna B of an RTL8822E of 60 to 110.
    constexpr float kLargestOffset = 192.0f;
    // The samples end at 2047. Overloaded ones lie on a square instead of a circle, whose middle they do not
    // tell.
    constexpr float kNearTheEnd = 2000.0f;
    constexpr float kFewOverloaded = 0.02f;
    const size_t first = antenna_b ? 2 : 0;
    float level = 0;
    // Sums of the directions of the samples, and of the same times their strength.
    std::array<float, 4> directions = {};
    std::array<float, 4> parts = {};
    float used = 0;
    float power = 0;
    float overloaded = 0;
    for (size_t n = 0; n < count; n += kStep)
    {
        const std::array<float, 4> sample = unpack(samples[n]);
        power += sample[first] * sample[first] + sample[first + 1] * sample[first + 1];
        overloaded += std::max(std::fabs(sample[first]), std::fabs(sample[first + 1])) >= kNearTheEnd ? 1.0f : 0.0f;
        const float i = sample[first] - balance.offset_i;
        const float q = (sample[first + 1] - balance.offset_q) * balance.gain + i * balance.skew;
        const float size = std::sqrt(i * i + q * q) + 1e-3f;
        const float c = i / size;
        const float s = q / size;
        const std::array<float, 4> direction = {c, s, c * c - s * s, 2 * c * s};
        level += size;
        for (size_t part = 0; part < 4; part++)
        {
            directions[part] += direction[part];
            parts[part] += size * direction[part];
        }
        used += 1;
    }
    if (used < 16 || overloaded > kFewOverloaded * used)
    {
        return;
    }
    // Fast at first, then over 0.2 s.
    const float share = std::max(0.01f, 1.0f / static_cast<float>(balance.updates + 1));
    level /= used;
    for (size_t part = 0; part < 4; part++)
    {
        // What counts is how much stronger a sample is than the others of now. The level so far may be from
        // before a change of the gain.
        parts[part] -= level * directions[part];
    }
    balance.level += share * (level - balance.level);
    if (balance.updates > 0)
    {
        const float step = 2.0f * share / used;
        balance.offset_i += step * parts[0];
        balance.offset_q += step * parts[1];
        // Seen from outside the circle of the samples, its middle looks right too, and the picture would never
        // come back: the offset has to be smaller than the signal. "power" is that of both.
        const float largest = std::min(0.7f * std::sqrt(power / used), kLargestOffset);
        const float shorter = std::min(1.0f, largest / std::max(std::hypot(balance.offset_i, balance.offset_q), 1e-3f));
        balance.offset_i *= shorter;
        balance.offset_q *= shorter;
        const float relative = 2.0f * step / std::max(balance.level, 1.0f);
        balance.gain = std::clamp(balance.gain + relative * parts[2], 0.9f, 1.1f);
        balance.skew = std::clamp(balance.skew - relative * parts[3], -0.1f, 0.1f);
    }
    balance.updates = std::min(balance.updates + 1, kCounted);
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
    measureBalance(m_balance[0], samples, count, false);
    measureBalance(m_balance[1], samples, count, true);
    const Balance a = m_balance[0];
    const Balance b = m_balance[1];
    size_t first = 0;
#if GS_ANALOG_NEON
    first = count & ~static_cast<size_t>(3);
    neon::phases(samples, first, a, b, out_a, out_b, power_a, power_b);
#endif
    for (size_t n = first; n < count; n++)
    {
        const uint32_t low = static_cast<uint32_t>(samples[n]);
        const uint32_t high = static_cast<uint32_t>(samples[n] >> 32);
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
// lines agree more counts more, but only by what changes along the line: the lines of a dead antenna, or
// of one that hears a plain carrier, agree perfectly.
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
        std::array<float, 2> constant = {};
        for (size_t n = 0; n < bins; n++)
        {
            fold[n] = {sum_x[n] / kAcquireLines, sum_y[n] / kAcquireLines};
            agreement[antenna] += fold[n][0] * fold[n][0] + fold[n][1] * fold[n][1];
            constant[0] += fold[n][0];
            constant[1] += fold[n][1];
        }
        agreement[antenna] -= (constant[0] * constant[0] + constant[1] * constant[1]) / static_cast<float>(bins);
        agreement[antenna] = std::max(agreement[antenna], 0.0f);
    }
    const float share_b = (agreement[1] + 1e-6f) / (agreement[0] + agreement[1] + 2e-6f);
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
    const Standard* const last_standard = m_standard;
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
    if (m_standard != last_standard)
    {
        // Its rows have another length.
        clearPicture();
    }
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
    m_split = kFilterSplit;
    m_curve.reset();
    m_misfit = 0;
    m_quality = 1.0f;
    m_noise = {};
    m_antenna_noise = {};
    m_noise_lines = {};
    clearLines();
    m_locked = true;
    m_field_start = -1;
    m_missed_fields = 0;
    m_burst_lines = 0;
    m_colour_fields = 0;
    m_planned_field = -1;
    m_carrier_step = 0;
    m_filter.split = 0;
    m_stats.colour = 0;
    m_stats.burst_snr = 0;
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
    const float noise_a = std::max((known ? std::max(m_noise[0], kLeastNoise) : 1.0f) * (kLineSamples / kStep) / std::max(sum_a, 1.0f), 1e-6f);
    const float noise_b = std::max((known ? std::max(m_noise[1], kLeastNoise) : 1.0f) * (kLineSamples / kStep) / std::max(sum_b, 1.0f), 1e-6f);
    line.share_b = noise_a / (noise_a + noise_b);
    line.early = line.share_b * 0.5f * (1.0f + m_split);
    line.noise = known ? noise_a + noise_b : 0.002f;
    line.certainty = std::min(0.002f / (line.noise + m_misfit), 4.0f);

    const int32_t share = static_cast<int32_t>(line.share_b * 32767.0f);
    int16_t* __restrict steps = m_steps.data() + kLeading;
    int16_t* __restrict added = line.added.data();
    // What is added before the line itself is not needed.
    std::array<int16_t, kLeading> added_before;
    const auto mix = [&](int from, int count, int16_t* out)
    {
#if GS_ANALOG_NEON
        neon::mix(a + from, b + from, static_cast<int16_t>(share), steps + from, out, count);
#else
        for (int n = 0; n < count; n++)
        {
            const int32_t step = a[from + n + 1] - a[from + n];
            out[n] = static_cast<int16_t>((static_cast<int16_t>(b[from + n] - b[from + n - 1] - step) * share) >> 15);
            steps[from + n] = static_cast<int16_t>(step + out[n]);
        }
#endif
    };
    mix(-kLeading, kLeading, added_before.data());
    mix(0, kLineSamples, added);
}

//===================================================================================
//===================================================================================
// Follows the start of the lines and the levels with the line whose first sample is given.
void AnalogDecoder::trackSync(int first, Line& line)
{
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const int16_t* steps = m_steps.data() + kLeading;
    const auto step = [steps](int n) { return static_cast<int32_t>(steps[n]); };

    const float tip = meanPhase(at(1.0f), at(2.0f), m_black - m_depth, step);
    const bool tip_seen = std::fabs(m_black - m_depth - tip) < 0.5f * kMhz;

    // The pulse begins in the middle of this window and lasts beyond its end, also the short
    // ones of the vertical interval: the time at the low level tells where. It is counted from inside the pulse
    // to its edge and no further: the OSD of a camera may write its last letter into the gap before the pulse,
    // where white looks like a low level too, and that moved the rows with such a letter by 3 pixels.
    // The camera lets black and the depth of the pulse drift by a tenth over a field. So the pulse is measured
    // by its own level, and what is almost low or almost black counts fully, or many small errors would add up.
    constexpr int kFrom = -7;
    constexpr int kTo = 11;
    constexpr float kFlat = 0.12f;
    const int black = static_cast<int>(std::lrint(m_black));
    const float scale = 1.0f / (tip_seen ? m_black - tip : m_depth);
    float low = 0;
    for (int n = kTo - 1; n >= kFrom; n--)
    {
        // Around -1 MHz, so that a noisy pulse does not wrap to white.
        const float value = static_cast<float>(wrap(step(n) - black + static_cast<int>(kMhz))) - kMhz;
        const float here = -value * scale;
        if (here < kFlat)
        {
            break;
        }
        low += here > 1.0f - kFlat ? 1.0f : here;
    }
    const double error = first + kTo - static_cast<double>(low + line.early) - m_start;
    const bool plausible = std::fabs(error) < 4.0;

    // Slow enough to go on through a short fade: the line period hardly changes meanwhile, and
    // finding the lines anew takes 8 ms.
    line.good = plausible && tip_seen;
    m_quality += ((line.good ? 1.0f : 0.0f) - m_quality) * 0.004f;
    m_stats.good_lines += line.good ? 1 : 0;
    if (line.good)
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
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            const int16_t* phase = antenna == 0 ? a + 1 : b;
            const float* power = (antenna == 0 ? m_power_a : m_power_b).data() + first;
            const auto own_step = [phase](int n) { return phase[n] - phase[n - 1]; };
            const float mean_power = 0.25f * (power[at(1.1f)] + power[at(1.3f)] + power[at(1.6f)] + power[at(1.8f)]);
            const float own_tip = meanPhase(at(1.0f), at(2.0f), tip, own_step);
            // An antenna that gives another level than that of the pulse is no use, however steady it is.
            // Small differences are no noise: the level is not known that well.
            const float wrong = std::max(std::fabs(own_tip - (m_black - m_depth)) - 0.4f * kMhz, 0.0f) / 65536.0f;
            const float step_error = square(static_cast<int32_t>(std::lrint(own_tip)), own_step) + wrong * wrong;
            const float noise = step_error * mean_power;
            // Fast at first, then over 500 lines.
            m_noise_lines[antenna] = std::min(m_noise_lines[antenna] + 1, kCounted);
            const float part = std::max(0.002f, 1.0f / static_cast<float>(m_noise_lines[antenna]));
            m_noise[antenna] += (noise - m_noise[antenna]) * part;
            m_antenna_noise[antenna] += (step_error - m_antenna_noise[antenna]) * part;
        }
        const float step_noise = square(static_cast<int32_t>(std::lrint(tip)), step);
        m_step_noise += (step_noise - m_step_noise) * std::max(0.002f, 1.0f / static_cast<float>(m_noise_lines[0]));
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
        // The pulse is a known step down: the part of it between the antennas gives the skew.
        // Around the vertical sync there are pulses of half the length, with a smaller mean.
        if (depth > 0.7f * m_depth)
        {
            m_depth += 0.02f * (std::clamp(depth, 0.9f * kMhz, 2.4f * kMhz) - m_depth);
            const float part = 0.5f * (1.0f - m_split);
            const float tip_ab = meanPhase(at(1.0f), at(4.0f), porch_ab - depth * part, cross);
            const float split = 1.0f - 2.0f * (porch_ab - tip_ab) / depth;
            m_split += 0.005f * trust * (std::clamp(split, -0.95f, -0.55f) - m_split);
        }
        m_black_ab += 0.05f * trust * (porch_ab - m_black_ab);
        // Both stay phases.
        m_black = m_black > 32768.0f ? m_black - 65536.0f : m_black < -32768.0f ? m_black + 65536.0f : m_black;
        m_black_ab = m_black_ab > 32768.0f ? m_black_ab - 65536.0f : m_black_ab < -32768.0f ? m_black_ab + 65536.0f : m_black_ab;
    }
}

//===================================================================================
//===================================================================================
// Starts without any echoes, and with how large they may be.
void AnalogDecoder::EchoCurve::reset()
{
    parts = {};
    variance = {};
    for (size_t n = 0; n < kParts; n++)
    {
        variance[n][n] = kEchoVariance[n];
    }
}

//===================================================================================
//===================================================================================
// What was not seen for a while goes back to the start, over about 500 lines.
void AnalogDecoder::EchoCurve::age(float lines)
{
    const float kept = std::exp(-0.002f * lines);
    for (size_t n = 0; n < kParts; n++)
    {
        parts[n] *= kept;
        for (float& value : variance[n])
        {
            value *= kept * kept;
        }
        variance[n][n] += (1.0f - kept * kept) * kEchoVariance[n];
    }
}

//===================================================================================
//===================================================================================
// The step of a Kalman filter for a single number.
void AnalogDecoder::EchoCurve::learn(float frequency, float phase, float error)
{
    const std::array<float, kParts> powers = {1.0f, frequency, frequency * frequency};
    std::array<float, kParts> gain = {};
    float total = error;
    float off = phase;
    for (size_t n = 0; n < kParts; n++)
    {
        for (size_t k = 0; k < kParts; k++)
        {
            gain[n] += variance[n][k] * powers[k];
        }
        total += powers[n] * gain[n];
        off -= powers[n] * parts[n];
    }
    off -= std::round(off);
    for (size_t n = 0; n < kParts; n++)
    {
        parts[n] += gain[n] / total * off;
        for (size_t k = 0; k < kParts; k++)
        {
            variance[n][k] -= gain[n] * gain[k] / total;
        }
    }
}

//===================================================================================
//===================================================================================
// Value and mean square error of the curve at a frequency.
std::array<float, 2> AnalogDecoder::EchoCurve::at(float frequency) const
{
    const float square = frequency * frequency;
    const float value = parts[0] + frequency * parts[1] + square * parts[2];
    const float error = variance[0][0] + square * variance[1][1] + square * square * variance[2][2] +
                        2.0f * (frequency * variance[0][1] + square * variance[0][2] + square * frequency * variance[1][2]);
    return {value, std::max(error, 0.0f)};
}

//===================================================================================
//===================================================================================
// Place of a frequency above black in the tables.
size_t AnalogDecoder::EchoCurve::place(int32_t frequency)
{
    return static_cast<size_t>(std::clamp((frequency - kLowest) >> kPlaceShift, 0, kPlaces - 1));
}

//===================================================================================
//===================================================================================
// The middle of a place, in units of 5 MHz.
float AnalogDecoder::EchoCurve::frequency(size_t place)
{
    return static_cast<float>((static_cast<int32_t>(place) << kPlaceShift) + (1 << (kPlaceShift - 1)) + kLowest) / 65536.0f;
}

//===================================================================================
//===================================================================================
// Fills the tables. Where the curve itself is not sure, the evidence counts less, as with more noise.
void AnalogDecoder::EchoCurve::draw(float error)
{
    std::array<float, kPlaces> value;
    std::array<float, kPlaces> unsure;
    for (size_t n = 0; n < kPlaces; n++)
    {
        const std::array<float, 2> here = at(frequency(n));
        value[n] = here[0] - std::round(here[0]);
        unsure[n] = here[1];
    }
    const auto byte = [](float turns) { return static_cast<int8_t>(static_cast<uint8_t>(static_cast<int32_t>(std::floor(turns * 256.0f + 0.5f)))); };
    constexpr int kTurn = 65536 >> kPlaceShift;       // places in 5 MHz
    for (int n = 0; n < kPlaces; n++)
    {
        const size_t here = static_cast<size_t>(n);
        const size_t above = static_cast<size_t>(std::min(n + kTurn, kPlaces - 1));
        as_it_is[here] = byte(value[here]);
        higher[here] = byte(value[above]);
        lower[here] = byte(value[static_cast<size_t>(std::max(n - kTurn, 0))]);
        share[here] = static_cast<int8_t>(127.0f * error / (error + unsure[here] + unsure[above]));
    }
}

//===================================================================================
//===================================================================================
// Teaches the curve with the sync pulse and the black level after it, whose frequencies are known, and
// draws it for the line.
void AnalogDecoder::learnFromSync(int first, const Line& line)
{
    m_curve.age(1.0f);
    const float error = std::max(line.noise + m_misfit, 1e-5f);
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const int16_t* steps = m_steps.data() + kLeading;
    const auto learn = [&](int from, int to, float level)
    {
        const int32_t centre = static_cast<int32_t>(std::lrint(m_black + level));
        const int32_t expected = static_cast<int32_t>(std::lrint(2.0f * (m_black - m_black_ab) + (1.0f + kFilterSplit) * level));
        int32_t start = 0;
        int32_t sum = 0;
        int32_t miss = 0;
        float square = 0;
        for (int n = from; n < to; n++)
        {
            const int32_t beside = wrap(steps[n] - centre);
            miss += beside;
            const int32_t more = static_cast<int32_t>((1.0f + kFilterSplit) * static_cast<float>(beside));
            const int16_t turn = wrap(a[n] + a[n + 1] - b[n - 1] - b[n] - expected - more);
            start = n == from ? turn : start;
            // From the first one on, so that it does not matter where the turn begins.
            const int32_t off = wrap(turn - start);
            sum += off;
            square += static_cast<float>(off) * static_cast<float>(off);
        }
        const float count = static_cast<float>(to - from);
        const float mean = static_cast<float>(sum) / count;
        // In the vertical interval there are other levels. And a phase that is not constant is noise.
        if (std::fabs(static_cast<float>(miss)) < 0.5f * kMhz * count && square / count - mean * mean < 0.01f * 65536.0f * 65536.0f)
        {
            m_curve.learn(level / 65536.0f, (static_cast<float>(start) + mean) / 65536.0f, error / 3.0f);
        }
    };
    learn(at(1.0f), at(4.0f), -m_depth);
    learn(at(7.9f), at(9.2f), 0.0f);
    m_curve.draw(error + 0.0005f);
}

//===================================================================================
//===================================================================================
// Teaches the curve with the decoded picture, which has all the other frequencies, and measures how well
// the curve fits.
//
// Decisions may be wrong, and then they would teach the wrong curve and confirm themselves: so they
// count much less than the sync, which is always right. Only places without edges count, because the
// antennas see an edge at different times.
void AnalogDecoder::learnFromPicture(const Line& line, const std::array<int32_t, kLineSamples>& brightness)
{
    constexpr size_t kFrom = 46;
    constexpr size_t kTo = 312;
    constexpr int32_t kEven = static_cast<int32_t>(0.3f * kMhz);
    constexpr float kDecisions = 0.02f;
    std::array<int32_t, EchoCurve::kPlaces> sums = {};
    std::array<int32_t, EchoCurve::kPlaces> counts = {};
    float square = 0;
    int count = 0;
    for (size_t n = kFrom; n < kTo; n += 2)
    {
        const int32_t now = brightness[n];
        if (std::abs(brightness[n + 1] - now) > kEven || std::abs(now - brightness[n - 1]) > kEven)
        {
            continue;
        }
        const size_t place = EchoCurve::place(now);
        const int32_t off = wrap(line.turn[n] - (now > line.value[n] ? kHigher : 0) - m_curve.as_it_is[place] * 256);
        sums[place] += off;
        counts[place]++;
        square += static_cast<float>(off) * static_cast<float>(off);
        count++;
    }
    if (count < 10)
    {
        return;
    }
    const float misfit = square / static_cast<float>(count) / (65536.0f * 65536.0f) - line.noise;
    m_misfit = std::max(m_misfit + 0.05f * (misfit - m_misfit), 0.0f);
    // In a deep fade the phase of an antenna turns round and round. Phases that point anywhere have a mean
    // square of 1/12, however large their error is, and tell nothing: without this the curve followed
    // them, away from all that echoes can do, and needed ten fields to come back.
    const float spread = std::max(line.noise + m_misfit, 1e-5f);
    if (spread > 0.08f)
    {
        return;
    }
    const float error = spread / (1.0f - 12.0f * spread) / kDecisions;
    for (size_t place = 0; place < counts.size(); place++)
    {
        if (counts[place] >= 2)
        {
            const float number = static_cast<float>(counts[place]);
            const float phase = (static_cast<float>(sums[place]) / number + static_cast<float>(m_curve.as_it_is[place] * 256)) / 65536.0f;
            m_curve.learn(EchoCurve::frequency(place), phase, error / std::min(number, 5.0f));
        }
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
    constexpr int32_t kSplit = static_cast<int32_t>((1.0f + kFilterSplit) * 32768.0f + 0.5f);
    constexpr int32_t kMiddleSplit = static_cast<int32_t>((1.0f + kFilterSplit) * static_cast<float>(kMiddle) + 0.5f);
    // Echoes change the time between the antennas, by up to 40 ns in a fade when somebody walks by, and not
    // for all frequencies alike. So the time of the filters is taken here, and the curve adds the rest.
    learnFromSync(first, line);
    const int32_t offset = kMiddleSplit + black_split;
    int16_t* __restrict turns = line.turn.data();
#if GS_ANALOG_NEON
    static_assert(kLineSamples % 8 == 0);
    const neon::Evidence set = {static_cast<int16_t>(black + kMiddle), kMiddle, static_cast<int16_t>(kSplit), wrap(offset), wrap(kHigher),
                                EchoCurve::kLowest, m_curve.as_it_is.data(), m_curve.higher.data(), m_curve.lower.data(), m_curve.share.data()};
    neon::evidence<EchoCurve::kPlaceShift>(set, steps, a, b, value, turns, evidence, lower, kLineSamples);
#else
    for (int n = 0; n < kLineSamples; n++)
    {
        const int32_t around_middle = static_cast<int16_t>(steps[n] - black - kMiddle);
        value[n] = around_middle + kMiddle;
        const int32_t expected = ((around_middle * kSplit) >> 15) + offset;
        const int32_t turn = a[n] + a[n + 1] - b[n - 1] - b[n] - expected;
        turns[n] = static_cast<int16_t>(turn);
        const size_t place = EchoCurve::place(value[n]);
        const int32_t as_it_is = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn - m_curve.as_it_is[place] * 256)));
        const int32_t as_higher = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn - kHigher - m_curve.higher[place] * 256)));
        const int32_t as_lower = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn + kHigher - m_curve.lower[place] * 256)));
        evidence[n] = static_cast<int16_t>((((as_higher - as_it_is) >> 1) * m_curve.share[place]) >> 7);
        lower[n] = static_cast<int16_t>((as_it_is - as_lower) >> 1);
    }
#endif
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
            designBurstFilter();
        }
        const float speed = std::max(0.005f, 1.0f / static_cast<float>(m_burst_lines + 1));
        // The noise is known from the sync pulses. With the receiver tuned a little off they can lie at the edge
        // of its band, and then there is far more of it than in the picture. The bursts, on black, show that.
        const float less = m_burst_lines > 50 ? std::min(m_burst_noise / std::max(m_burst_expected, 1.0f), 1.0f) : 1.0f;
        const float noise = less * 0.5f * 39.4784f * std::min(line.noise, kMostNoise);
        m_phase_noise[0] += speed * (noise * line.share_b - m_phase_noise[0]);
        m_phase_noise[1] += speed * (noise * (1.0f - line.share_b) - m_phase_noise[1]);
        const auto differs = [this](size_t antenna)
        {
            const float before = std::max(m_filter.noise[antenna], kLeastPhaseNoise);
            const float now = std::max(m_phase_noise[antenna], kLeastPhaseNoise);
            return now > 1.25f * before || now < 0.8f * before;
        };
        // Making the filter takes longer than a line, so not in every line while the noise is still being measured.
        const bool due = m_filter.split == 0.0f || m_line_number % 32 == 0;
        if (due && (std::fabs(m_filter.split - m_split) > 0.01f || differs(0) || differs(1)))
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
            trackBurst(first, line);
        }
    }

    if (m_line_number >= 2)
    {
        const Line& middle = m_lines[(m_line_number + 2) % 3];
        if (middle.row >= 0)
        {
            Drawing& drawing = nextDrawing();
            decideLine(m_lines[(m_line_number + 1) % 3], middle, line, drawing);
            if (m_planned_field != m_field_start)
            {
                m_planned_field = m_field_start;
                m_mean = m_colour ? planColour() : ColourMean();
            }
            drawing.field = m_field_start;
            drawing.second = (m_field_start & 1) != 0;
            drawing.mean = m_mean;
            drawing.ends_field = middle.row == m_standard->height - 1;
            if (drawing.ends_field)
            {
                drawing.number = m_field_number++;
                drawing.sample = static_cast<uint64_t>(m_dropped + first);
            }
            giveDrawing();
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
    // too low and exactly right are equally far from 5 MHz too high. "lower" does, but with echoes a
    // single half line of it may tell nothing. So the length finds the sync, and "lower" of all its
    // half lines together only has to exclude a grey area.
    const int32_t tip = static_cast<int32_t>(std::lrint(5.0f * kMhz - m_depth));
    const auto broad = [this, &line, tip](float from_us, float to_us)
    {
        int count = 0;
        int32_t lower = 0;
        for (int n = at(from_us); n < at(to_us); n++)
        {
            const size_t k = static_cast<size_t>(n);
            count += std::abs(line.value[k] - tip) < static_cast<int32_t>(0.7f * kMhz) ? 1 : 0;
            lower += line.lower[k];
        }
        const int samples = at(to_us) - at(from_us);
        const bool found = count * 3 > samples * 2;
        const bool ends = !found && m_broad_run >= 4 && m_broad_run <= 7;
        const int run = m_broad_run;
        const float sure = m_broad_lower / static_cast<float>(std::max(run, 1));
        m_broad_run = found ? run + 1 : 0;
        m_broad_lower = found ? m_broad_lower + static_cast<float>(lower) / static_cast<float>(samples * (kHigher / 2)) : 0.0f;
        return std::pair{ends ? run : 0, sure};
    };
    const int field_length = m_standard->half_lines_per_field;
    // The braces keep their order.
    for (const auto& [run, sure] : {broad(8.0f, 25.0f), broad(39.8f, 56.8f)})
    {
        if (run > 0)
        {
            const int64_t start = m_half_line - run;
            const bool expected = m_field_start >= 0 && std::llabs(start - m_field_start - field_length) <= 1;
            // A grey area has -1.
            if ((expected && sure > -0.3f) || ((m_field_start < 0 || m_missed_fields >= 3) && sure > 0.0f))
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
// Decides for every sample of a line whether it is 5 MHz higher than it looks, and collects what drawing it
// needs.
//
// One sample is not enough on a weak signal. The lines above and below count too where they have
// the same frequency, and of all ways through the line the best one is taken, with a price for
// jumps of the brightness. When one antenna fades, the time between the two tells nothing any more:
// then the jumps decide, with a hint from the line above and from the last picture. Both hints are
// weak on purpose. With twice the hint of the last picture, fast movements had twice the errors, and
// a stronger one of the line above damages the text of the OSD.
//
// No camera sends anything much darker than black or brighter than white, so each has its price too.
// White of a PAL camera is 4.2 MHz above black and looks like 0.8 MHz below it: this price alone tells
// them apart, also with a single antenna. Without it white letters turned dark in fades. White of an NTSC
// camera is 5 MHz above black and looks exactly like it. A white stripe over the whole width is lost there
// with one antenna at 0 dB, because there is not even a jump.
//
// This is where most of the processor time goes. The Oculus Go runs at 1.1 GHz, so the loops are split
// in a way that leaves only the search itself and the look-ups to be done value by value.
void AnalogDecoder::decideLine(const Line& above, const Line& line, const Line& below, Drawing& drawing)
{
    constexpr int kFrom = 44;
    constexpr int kTo = 316;
    constexpr int32_t kSame = static_cast<int32_t>(0.5f * kMhz);
    constexpr int32_t kLargestJump = static_cast<int32_t>(6.0f * kMhz);
    constexpr int32_t kHighest = static_cast<int32_t>(2.5f * kMhz);

    const float step = (m_standard->last_pixel_us - m_standard->first_pixel_us) * kRate / static_cast<float>(m_standard->width - 1);
    const float scale = 255.0f / (m_depth * m_standard->white);
    const float first_place = m_standard->first_pixel_us * kRate - 0.5f - line.offset + line.early;
    waitForDrawing(m_row_given[static_cast<size_t>(line.row)]);
    const uint8_t* last_row = &m_picture[static_cast<size_t>(line.row * m_standard->width)];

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
#if GS_ANALOG_NEON
    static_assert((kTo - kFrom) % 8 == 0);
    neon::pick(last_row, m_standard->width, pixel, pixels_per_sample, &last_pixels[kFrom], kTo - kFrom);
#else
    for (size_t n = kFrom; n < kTo; n++)
    {
        last_pixels[n] = last_row[std::clamp(pixel >> 16, 0, m_standard->width - 1)];
        pixel += pixels_per_sample;
    }
#endif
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
    // The price for what no camera sends rises over half a MHz up to about that of a jump: edges overshoot,
    // and the levels are not exact.
    constexpr int32_t kUnlikely = 8000;
    constexpr int32_t kDarkest = static_cast<int32_t>(-0.35f * kMhz);
    const int32_t brightest = static_cast<int32_t>(1.2f * m_depth * m_standard->white) - 65536;
#if GS_ANALOG_NEON
    static_assert((kTo - kFrom) % 4 == 0);
    const neon::Votes set = {weight, weight_above, weight_below, hint_above, kHintBefore, kSame, kFar, kHighest, kTooHigh, kDarkest, brightest, kUnlikely, kLargestJump, from_pixel};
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
        const auto price = [=](int32_t beyond) { return std::clamp(beyond + (beyond >> 2), 0, kUnlikely); };
        votes[n] += price(values[n] - brightest) - price(kDarkest - values[n]);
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
    std::array<int32_t, kLineSamples>& brightness = drawing.brightness;
    // A line ends in black, like it begins. Otherwise, where a bright picture ends, black and white look alike to a
    // single antenna, and the hint of the last picture kept a white edge there: in a recording at 8 dB in 23 % of the
    // rows, now in 0.6 %. It is not certain, as the OSD of some cameras writes into this gap.
    constexpr int32_t kBrightEnd = 16384;
    int state = more + kBrightEnd < 0 ? 1 : 0;
    for (size_t n = kTo; n-- > kFrom;)
    {
        brightness[n] = line.value[n] + (state << 16);
        state = (came[n] >> state) & 1;
    }
    // Beside the picture is only black.
    std::copy(line.value.begin(), line.value.begin() + kFrom, brightness.begin());
    std::copy(line.value.begin() + kTo, line.value.end(), brightness.begin() + kTo);
    learnFromPicture(line, brightness);
    m_last_brightness = brightness;
    m_last_row = line.row;

    drawing.standard = m_standard;
    drawing.row = line.row;
    drawing.good = line.good;
    drawing.first_place = first_place;
    drawing.step = step;
    drawing.scale = scale;
    drawing.in_colour = m_colour;
    if (m_colour)
    {
        drawing.added = line.added;
        drawing.short_step = line.short_step;
        drawing.offset = line.offset;
        drawing.share_b = line.share_b;
        drawing.carrier = line.carrier;
        drawing.red = line.red;
        drawing.filter = m_filter;
        drawing.carrier_step = m_carrier_step;
        drawing.split = m_split;
        drawing.depth = m_depth;
        drawing.burst = m_burst;
        drawing.swing = m_swing;
        drawing.colour_noise = colourNoise();
        drawing.colour = m_stats.colour;
    }
}

//===================================================================================
//===================================================================================
// Draws a line, and after the last one of a field hands the picture over.
void AnalogDecoder::drawLine(Drawing& drawing)
{
    const Standard& standard = *drawing.standard;
    if (drawing.in_colour)
    {
        drawColour(drawing);
    }

    // Pixels between the samples, with a cubic curve through the four nearest. The levels are in 1/32 of
    // a pixel value.
    constexpr size_t kFrom = 44;
    std::array<int16_t, kLineSamples> levels;
#if GS_ANALOG_NEON
    static_assert((kLineSamples - kFrom) % 4 == 0);
    neon::toLevels(&drawing.brightness[kFrom], 32.0f * drawing.scale, &levels[kFrom], kLineSamples - kFrom);
#else
    for (size_t n = kFrom; n < kLineSamples; n++)
    {
        levels[n] = static_cast<int16_t>(std::clamp(static_cast<float>(drawing.brightness[n]) * (32.0f * drawing.scale), -32767.0f, 32767.0f));
    }
#endif
    const auto& weights = cubic();
    const int32_t width = standard.width;
    uint8_t* out = &m_picture[static_cast<size_t>(drawing.row * width)];
    const uint32_t places_per_pixel = static_cast<uint32_t>(drawing.step * 65536.0f + 0.5f);
    uint32_t place = static_cast<uint32_t>(drawing.first_place * 65536.0f + 128.0f);
#if GS_ANALOG_NEON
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

    // The shown picture follows the lines. When it was only made after the last one, that took some 4 ms on the
    // Radxa ZERO 3, by which every picture came later.
    constexpr int kRowsAtOnce = 8;
    if (drawing.field != m_drawn_field || drawing.row < m_next_row)
    {
        m_drawn_field = drawing.field;
        m_finished_rows = 0;
        m_good_rows = 0;
    }
    m_good_rows += drawing.good ? 1 : 0;
    m_next_row = drawing.row + 1;
    if (!drawing.ends_field)
    {
        if (drawing.row - 1 - m_finished_rows >= kRowsAtOnce)
        {
            finishRows(drawing, drawing.row - 1);
        }
        return;
    }
    finishRows(drawing, standard.height);
    Field field = shownField(drawing);
    field.number = drawing.number;
    field.sample = drawing.sample;
    field.good_lines = static_cast<float>(m_good_rows) / static_cast<float>(standard.height);
    m_on_field(field);
}

//===================================================================================
//===================================================================================
// Describes the shown picture, without what is known only at its end.
AnalogDecoder::Field AnalogDecoder::shownField(const Drawing& drawing) const
{
    const Standard& standard = *drawing.standard;
    Field field;
    field.pixels = m_shown.data();
    field.width = standard.width;
    field.height = standard.height;
    field.pal = standard.pal;
    field.second = drawing.second;
    if (drawing.in_colour && drawing.mean.colour > 0.0f)
    {
        field.colour_u = m_colour_u.data();
        field.colour_v = m_colour_v.data();
    }
    return field;
}

//===================================================================================
//===================================================================================
// Goes on with the shown picture up to a row, also over rows that a gap left out: they show the last field.
void AnalogDecoder::finishRows(const Drawing& drawing, int to)
{
    steadyPicture(*drawing.standard, drawing.second, m_finished_rows, to);
    if (drawing.in_colour)
    {
        finishColour(*drawing.standard, drawing.second, drawing.mean, m_finished_rows, to);
    }
    if (m_on_rows)
    {
        m_on_rows(shownField(drawing), m_finished_rows, to);
    }
    m_finished_rows = to;
}

//===================================================================================
//===================================================================================
// Makes the filter that passes the colour carrier and stops the brightness, for the present time
// between the antennas.
//
// A phase has a weight for each sample of both antennas around the middle. The weights are the best
// ones in the sense of least squares for a list of frequencies: one at the carrier, falling off to
// both sides, and none at all others, above all at the low ones, where the brightness is strong. The
// noise of each antenna counts like a further frequency: while one of them is in a fade the filter leans
// on the other, as far as it can without letting the brightness through, which would be seen as coloured
// edges. The sum of the weights of each antenna has to be zero, because the phase itself has no meaning.
void AnalogDecoder::designColourFilter()
{
    using Complex = std::complex<double>;
    constexpr int kUnknowns = 2 * kTaps - 1;
    constexpr int kFrequencies = 110;
    constexpr double kTurn = 6.283185307179586;
    constexpr double kNoise = 2000.0;                 // for a radian squared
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
            const size_t antenna = row < kTaps ? 0 : 1;
            const double noise = kNoise * static_cast<double>(std::max(m_phase_noise[antenna], kLeastPhaseNoise));
            matrix[row][column] = (row < kTaps) == (column < kTaps) ? kZeroSum : 0.0;
            matrix[row][column] += row == column ? noise : 0.0;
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
    m_filter.energy = {};
    for (size_t n = 0; n < kUnknowns; n++)
    {
        m_filter.energy[n < kTaps ? 0 : 1] += static_cast<float>(std::norm(weights[n]));
    }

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
    m_filter.noise = m_phase_noise;
}

//===================================================================================
//===================================================================================
// Makes the filter for the burst. It lies on black, so unlike in the picture there is no brightness that
// has to be kept out: the best fit of a wave beside a constant and a slope uses all of the signal. With
// one antenna in a fade the burst is thirty times stronger against the noise than behind the filter of the
// picture, which needs both antennas.
void AnalogDecoder::designBurstFilter()
{
    m_burst_filter = {};
    std::array<std::array<double, kBurstLength>, 2> wave;
    for (int part = 0; part < 2; part++)
    {
        std::array<double, kBurstLength>& here = wave[static_cast<size_t>(part)];
        double mean = 0;
        double slope = 0;
        double squares = 0;
        for (int n = 0; n < kBurstLength; n++)
        {
            const double angle = 6.283185307179586 * m_carrier_step * (kBurstFrom + n);
            const double place = n - (kBurstLength - 1) / 2;
            here[static_cast<size_t>(n)] = part == 0 ? std::cos(angle) : std::sin(angle);
            mean += here[static_cast<size_t>(n)] / kBurstLength;
            slope += here[static_cast<size_t>(n)] * place;
            squares += place * place;
        }
        for (int n = 0; n < kBurstLength; n++)
        {
            here[static_cast<size_t>(n)] -= mean + slope / squares * (n - (kBurstLength - 1) / 2);
        }
    }
    const auto product = [&wave](size_t a, size_t b)
    {
        double sum = 0;
        for (size_t n = 0; n < kBurstLength; n++)
        {
            sum += wave[a][n] * wave[b][n];
        }
        return sum;
    };
    const double cc = product(0, 0);
    const double cs = product(0, 1);
    const double ss = product(1, 1);
    const double determinant = cc * ss - cs * cs;
    for (size_t n = 0; n < kBurstLength; n++)
    {
        m_burst_filter.re[n] = static_cast<float>((ss * wave[0][n] - cs * wave[1][n]) / determinant);
        m_burst_filter.im[n] = static_cast<float>((cs * wave[0][n] - cc * wave[1][n]) / determinant);
        m_burst_filter.energy += m_burst_filter.re[n] * m_burst_filter.re[n] + m_burst_filter.im[n] * m_burst_filter.im[n];
    }
}

//===================================================================================
//===================================================================================
// Turns the carrier so that the burst of every line lies at 180 degrees, where it is by definition,
// and measures how strong it is. In PAL it lies 45 degrees to one side and to the other by turns,
// which shows the lines whose red part is turned round.
void AnalogDecoder::trackBurst(int first, const Line& line)
{
    const int32_t black = static_cast<int32_t>(std::lrint(m_black));
    // The antennas count by their noise, like in the picture.
    const auto fit = [this, black](const int16_t* phase)
    {
        std::array<float, 2> sum = {};
        int32_t total = 0;
        for (int n = 1; n < kBurstLength; n++)
        {
            total += wrap(phase[kBurstFrom + n] - phase[kBurstFrom + n - 1] - black);
            sum[0] += m_burst_filter.re[static_cast<size_t>(n)] * static_cast<float>(total);
            sum[1] += m_burst_filter.im[static_cast<size_t>(n)] * static_cast<float>(total);
        }
        return std::complex<float>(sum[0], sum[1]);
    };
    const float later = 0.5f * (1.0f - m_split);
    const std::complex<float> a = fit(m_phase_a.data() + first);
    const std::complex<float> b = fit(m_phase_b.data() + first) * std::polar(1.0f, -6.2831853f * static_cast<float>(m_carrier_step) * later);
    // Half of the carrier, the part that turns forwards, like in the picture.
    const std::complex<float> burst = -0.5f * ((1.0f - line.share_b) * a + line.share_b * b) * std::polar(1.0f, -6.2831853f * line.carrier);
    const float re = burst.real();
    float im = burst.imag();
    // Fast at first, then over about 20 lines for the phase and a field for the size.
    m_burst_lines = std::min(m_burst_lines + 1, kCounted);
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
    const float slow = std::max(kBurstWeight, 1.0f / static_cast<float>(m_burst_lines));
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
    // Of two values that count by the noise of the other, the noise is the product through the sum.
    const float phase_noise = 0.5f * std::min(line.noise, kMostNoise) * line.share_b * (1.0f - line.share_b) * 65536.0f * 65536.0f;
    m_burst_expected += slow * (0.25f * m_burst_filter.energy * phase_noise - m_burst_expected);
}

//===================================================================================
//===================================================================================
// Decodes the colour of a line and takes the carrier out of its brightness, where it would be seen
// as dots.
void AnalogDecoder::drawColour(Drawing& drawing)
{
    const Standard& standard = *drawing.standard;
    const ColourFilter& filter = drawing.filter;
    std::array<int32_t, kLineSamples>& brightness = drawing.brightness;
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
        steps[0][n] = static_cast<float>(brightness[from] - drawing.added[from]);
        steps[1][n] = static_cast<float>(brightness[from + 1] - drawing.added[from + 1]);
        short_steps[0][n] = static_cast<float>(drawing.short_step[from]);
        short_steps[1][n] = static_cast<float>(drawing.short_step[from + 1]);
    }
    // Beyond the end the last sample goes on.
    for (size_t n = kInside; n < kHalf; n++)
    {
        for (size_t odd = 0; odd < 2; odd++)
        {
            const size_t from = std::min(kFrom + 2 * n + odd, static_cast<size_t>(kLineSamples - 1));
            steps[odd][n] = static_cast<float>(brightness[from] - drawing.added[from]);
            short_steps[odd][n] = static_cast<float>(drawing.short_step[from]);
        }
    }
    std::array<float, kColourPlaces + 1> re = {};
    std::array<float, kColourPlaces + 1> im = {};
#if GS_ANALOG_NEON
    std::array<std::array<float, 4>, kTaps> weights;
    for (size_t k = 0; k < kTaps; k++)
    {
        weights[k] = {filter.step_re[k], filter.step_im[k], filter.short_re[k], filter.short_im[k]};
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
        const std::array<float, 4> a_re = four(filter.step_re);
        const std::array<float, 4> a_im = four(filter.step_im);
        const std::array<float, 4> b_re = four(filter.short_re);
        const std::array<float, 4> b_im = four(filter.short_im);
        for (size_t n = 0; n < kColourPlaces; n++)
        {
            out_re[n] += a_re[0] * step_0[n] + a_re[1] * step_1[n] + a_re[2] * step_0[n + 1] + a_re[3] * step_1[n + 1] +
                         b_re[0] * short_0[n] + b_re[1] * short_1[n] + b_re[2] * short_0[n + 1] + b_re[3] * short_1[n + 1];
            out_im[n] += a_im[0] * step_0[n] + a_im[1] * step_1[n] + a_im[2] * step_0[n + 1] + a_im[3] * step_1[n + 1] +
                         b_im[0] * short_0[n] + b_im[1] * short_1[n] + b_im[2] * short_0[n + 1] + b_im[3] * short_1[n + 1];
        }
    }
#endif

    if (drawing.colour > 0.0f)
    {
        // The filter gives half of the carrier in the phase, the part that turns forwards. The step
        // of a sample is the difference of two phases. The places between are the mean of those
        // beside them, turned by one sample each.
        const float angle = 6.2831853f * static_cast<float>(drawing.carrier_step);
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        // A weak carrier gives no visible dots, but the noise found with it would be: so only as much
        // is taken out as the carrier is above the noise.
        const float picture_snr = filter.gain * filter.gain * drawing.burst * drawing.burst / std::max(drawing.colour_noise, 1.0f);
        const float size = 2.0f / filter.gain * picture_snr / (picture_snr + 10.0f);
        // The steps of antenna B see it a little earlier.
        const float back = angle * 0.5f * (1.0f + drawing.split);
        const std::complex<float> z(c, s);
        const std::complex<float> mix = size * ((1.0f - drawing.share_b) + drawing.share_b * std::polar(1.0f, -back));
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
    const double start = turn * (static_cast<double>(drawing.carrier) + kColourFrom * drawing.carrier_step);
    // The burst is half as large as the sync pulse is deep. What the camera and the transmitter take
    // from the carrier is the same for the burst and for the picture.
    const float burst = std::max(drawing.burst, 0.002f * drawing.depth);
    const float scale = 0.5f / (burst * filter.gain * standard.white) * static_cast<float>(kColourUnit);
    // Where red is not turned round, the burst swings towards it. The burst was measured opposite to
    // the way it is sent, so there it is negative.
    const float red = drawing.swing > 0.0f ? -drawing.red : drawing.red;
    for (float& value : re)
    {
        value *= scale;
    }
    for (float& value : im)
    {
        value *= scale;
    }
    // The first four units, and the turn over four places. No colour is larger than 0.63 of white, but
    // with a weak signal its noise is, and cutting that off would make the mean paler: there is room for
    // four times white. Real and imaginary part side by side.
    std::array<std::array<float, 4>, 2> units;
    for (size_t n = 0; n < 4; n++)
    {
        units[0][n] = static_cast<float>(std::cos(start + static_cast<double>(2 * n) * turn * drawing.carrier_step));
        units[1][n] = static_cast<float>(std::sin(start + static_cast<double>(2 * n) * turn * drawing.carrier_step));
    }
    const std::array<float, 2> four_places = {static_cast<float>(std::cos(8 * turn * drawing.carrier_step)), static_cast<float>(std::sin(8 * turn * drawing.carrier_step))};
    std::array<int16_t, 2 * (kColourPlaces + 1)> places;
#if GS_ANALOG_NEON
    neon::turn(re.data(), im.data(), kColourPlaces, units, four_places, places.data());
#else
    for (size_t n = 0; n < kColourPlaces; n++)
    {
        float& unit_re = units[0][n % 4];
        float& unit_im = units[1][n % 4];
        places[2 * n] = static_cast<int16_t>(std::clamp(re[n] * unit_re - im[n] * unit_im, -16384.0f, 16384.0f));
        places[2 * n + 1] = static_cast<int16_t>(std::clamp(re[n] * unit_im + im[n] * unit_re, -16384.0f, 16384.0f));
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

    const int width = standard.width / 2;
    const float pixel = (standard.last_pixel_us - standard.first_pixel_us) * kRate / static_cast<float>(standard.width - 1);
    int16_t* out_u = &m_raw_u[static_cast<size_t>(drawing.row * width)];
    int16_t* out_v = &m_raw_v[static_cast<size_t>(drawing.row * width)];
    const float first_place = 0.5f * (standard.first_pixel_us * kRate + 0.5f * pixel - drawing.offset - static_cast<float>(kColourFrom));
    uint32_t place = static_cast<uint32_t>(first_place * 65536.0f + 128.0f);
    const uint32_t places_per_pixel = static_cast<uint32_t>(pixel * 65536.0f + 0.5f);
#if GS_ANALOG_NEON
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
// Square of what the noise of the phases becomes behind the colour filter, in the unit of the phases.
float AnalogDecoder::colourNoise() const
{
    return kPhaseUnits * (m_phase_noise[0] * m_filter.energy[0] + m_phase_noise[1] * m_filter.energy[1]);
}

//===================================================================================
//===================================================================================
// Makes a picture that does not nod. In a frame the rows of the first field lie at 0, 2, 4... and those of the
// second at 1, 3, 5... So both are drawn for the heights in the middle: a quarter of the way to the next row,
// or to the one before. But the OSD of a camera writes the same rows into both fields, and then just this
// makes its letters nod, 25 times a second. The mean of the last two fields stands still in both cases, so it
// is shown wherever nothing moves. Where something moves only the new field is shown, without any delay.
void AnalogDecoder::steadyPicture(const Standard& standard, bool second, int from, int to)
{
    const int width = standard.width;
    const int height = standard.height;
    std::vector<uint8_t>& last = m_fields[second ? 1 : 0];
    const std::vector<uint8_t>& other = m_fields[second ? 0 : 1];
    // Change since the last field of the same kind, with two places without any at both ends.
    std::array<uint8_t, kMaxWidth + 4> change = {};
    for (int row = from; row < to; row++)
    {
        const uint8_t* __restrict here = m_picture.data() + row * width;
        const uint8_t* __restrict beside = m_picture.data() + std::clamp(second ? row - 1 : row + 1, 0, height - 1) * width;
        const uint8_t* __restrict before = other.data() + row * width;
        uint8_t* __restrict old = last.data() + row * width;
        uint8_t* __restrict out = m_shown.data() + row * width;
#if GS_ANALOG_NEON
        neon::steadyRow(here, beside, before, old, change.data() + 2, out, width);
#else
        uint8_t* __restrict out_change = change.data() + 2;
        for (int x = 0; x < width; x++)
        {
            const int16_t off = static_cast<int16_t>(here[x] - old[x]);
            out_change[x] = static_cast<uint8_t>(off < 0 ? -off : off);
            old[x] = here[x];
        }
        // Mean change over five places: less than 10 of 255 is noise, also at the edges of a weak picture, 26
        // surely a movement.
        const uint8_t* __restrict c = change.data();
        for (int x = 0; x < width; x++)
        {
            const int16_t sum = static_cast<int16_t>(c[x] + c[x + 1] + c[x + 2] + c[x + 3] + c[x + 4] - 50);
            const int16_t positive = sum < 0 ? int16_t{0} : sum;
            const int16_t moving = positive > 80 ? int16_t{80} : positive;
            const int16_t steady = static_cast<int16_t>(2 * (here[x] + before[x]));
            const int16_t alone = static_cast<int16_t>(3 * here[x] + beside[x]);
            const int32_t value = (steady * (80 - moving) + alone * moving) * 205 + 32768;
            out[x] = static_cast<uint8_t>(value >> 16);
        }
#endif
    }
}

//===================================================================================
//===================================================================================
// Decides how much of the colour of the next field is shown and how it is averaged, from the noise of the
// signal so far.
AnalogDecoder::ColourMean AnalogDecoder::planColour()
{
    const float snr = (m_burst * m_burst) / std::max(m_burst_noise, 1.0f);
    // The first field after the start is coloured by a carrier that is not followed exactly yet, and would stay in
    // the mean for half a second.
    m_stats.colour = m_burst_lines < kSettled ? 0.0f : std::clamp((snr - kWeakestBurst) / (kSureBurst - kWeakestBurst), 0.0f, 1.0f);
    m_stats.burst_snr = snr;
    // A moment without the carrier must not end the mean over the fields: the colour would vanish at once, and come
    // back with all its noise. It fades instead.
    m_colour_fields = m_stats.colour > 0.0f ? std::min(m_colour_fields + 1, kCounted) : std::max(m_colour_fields - 1, 0);

    // Noise of a field after the mean over the rows, as a part of white; drawing between two places takes a
    // fifth of it. The more there is, the longer the average over the fields gets and the coarser the colour.
    const float burst = std::max(m_burst, 0.002f * m_depth);
    const float noise = (m_standard->pal ? 0.47f : 0.61f) * 0.8f * 0.5f * std::sqrt(colourNoise()) / (burst * m_filter.gain * m_standard->white);
    const float calm = kCalmColour / std::max(noise, 0.001f);
    // The first fields count equally, or the colour would come only slowly.
    const float still = std::max(std::clamp(kNewColour * calm * calm, kLeastNewColour, kNewColour), 1.0f / static_cast<float>(std::max(m_colour_fields, 1)));
    const float coarse = std::clamp(noise * 15.0f - 1.0f, 0.0f, 1.0f);
    // Where something moves there is no average yet. Rather pale for a moment than coloured noise.
    const float fading = (1.0f - std::min(kMovingColour / std::max(noise, 0.001f), 1.0f)) / std::max(1.0f - still, 0.01f);
    // Ten times the square of the noise that is left in the mean, twice that of five places, and with a weak
    // signal twice as much again.
    const float left = noise * (1.0f - 0.35f * coarse) * static_cast<float>(kColourUnit);
    const float doubt = std::max(still, kLeastDoubt);
    const float doubtful = 10.0f * (1.0f + coarse) * left * left * doubt / (2.0f - doubt);
    return {m_stats.colour, still, coarse, fading, doubtful};
}

//===================================================================================
//===================================================================================
// Takes the noise out of the colour of a field.
//
// Colour needs much more signal than brightness, and it may be coarse. So it is averaged with the
// rows above and below, and with the fields before where the picture does not move. How much, follows from
// the noise of the signal.
void AnalogDecoder::finishColour(const Standard& standard, bool second, const ColourMean& mean, int from, int to)
{
    const float still = mean.still;
    const float fading = mean.fading;
    const float doubtful = mean.doubtful;
    const float far_weight = mean.coarse * 0.1111f;
    const float near_weight = mean.coarse * 0.2222f;
    const float own_weight = 1.0f - mean.coarse * 0.6667f;

    const int width = standard.width / 2;
    const int height = standard.height;
    uint8_t* before = m_before[second ? 1 : 0].data();
    // Change of the brightness, with two places without any at both ends.
    std::array<int16_t, kColourWidth + 4> change = {};
    std::array<float, kColourWidth> fresh;
    // The same times the share of the colour that is shown until there is a mean.
    std::array<float, kColourWidth> fresh_colour;
    for (int row = from; row < to; row++)
    {
        const uint8_t* __restrict pixels = m_picture.data() + row * standard.width;
        uint8_t* __restrict old = before + row * width;
#if GS_ANALOG_NEON
        neon::freshness(pixels, old, change.data() + 2, still, fading, fresh.data(), fresh_colour.data(), width);
#else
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
            const float share = (sum * 0.2f - 4.0f) * 0.0667f + still;
            const float at_least = share < still ? still : share;
            const float limited = at_least > 1.0f ? 1.0f : at_least;
            fresh[static_cast<size_t>(x)] = limited;
            fresh_colour[static_cast<size_t>(x)] = limited * (1.0f - fading * (limited - still));
        }
#endif
        // Brightness that got through the filter changes its sign with every line in NTSC, and turns by
        // a quarter in PAL: over three or five rows it cancels.
        const auto from_row = [row, height, width](int offset) { return std::clamp(row + offset, 0, height - 1) * width; };
        for (const auto& [raw, shown] : {std::pair{&m_raw_u, &m_mean_u}, std::pair{&m_raw_v, &m_mean_v}})
        {
            const int16_t* __restrict higher = raw->data() + from_row(-2);
            const int16_t* __restrict up = raw->data() + from_row(-1);
            const int16_t* __restrict here = raw->data() + from_row(0);
            const int16_t* __restrict down = raw->data() + from_row(1);
            const int16_t* __restrict lower = raw->data() + from_row(2);
            int16_t* __restrict out = shown->data() + row * width;
            const float strength = 0.125f * mean.colour;
            std::array<float, kColourWidth + 4> sums;
            float* __restrict sum = sums.data() + 2;
#if GS_ANALOG_NEON
            neon::overRows({higher, up, here, down, lower}, standard.pal, strength, sum, width);
#else
            const int beside = standard.pal ? 1 : 0;
            for (int x = 0; x < width; x++)
            {
                sum[x] = static_cast<float>(2 * (up[x] + here[x] + down[x]) + beside * (higher[x] + lower[x]) + (1 - beside) * 2 * here[x]) * strength;
            }
#endif
            sums[0] = sums[1] = sum[0];
            sum[width] = sum[width + 1] = sum[width - 1];
#if GS_ANALOG_NEON
            neon::intoMean(sum, {own_weight, near_weight, far_weight}, fresh.data(), fresh_colour.data(), out, width);
#else
            for (int x = 0; x < width; x++)
            {
                const float value = own_weight * sum[x] + near_weight * (sum[x - 1] + sum[x + 1]) + far_weight * (sum[x - 2] + sum[x + 2]);
                const float last = static_cast<float>(out[x]);
                const float next = last + value * fresh_colour[static_cast<size_t>(x)] - last * fresh[static_cast<size_t>(x)];
                out[x] = static_cast<int16_t>(next < -4096.0f ? -4096.0f : next > 4096.0f ? 4096.0f : next);
            }
#endif
        }
        // Where the mean is not stronger than its noise it is mostly noise, and is held back. The strength is
        // that of five places, so that single ones do not stand out.
        const int16_t* __restrict mean_u = m_mean_u.data() + row * width;
        const int16_t* __restrict mean_v = m_mean_v.data() + row * width;
        int16_t* __restrict shown_u = m_colour_u.data() + row * width;
        int16_t* __restrict shown_v = m_colour_v.data() + row * width;
        std::array<float, kColourWidth + 4> squares;
        float* __restrict square = squares.data() + 2;
#if GS_ANALOG_NEON
        neon::squares(mean_u, mean_v, square, width);
#else
        for (int x = 0; x < width; x++)
        {
            const float u = static_cast<float>(mean_u[x]);
            const float v = static_cast<float>(mean_v[x]);
            square[x] = u * u + v * v;
        }
#endif
        squares[0] = squares[1] = square[0];
        square[width] = square[width + 1] = square[width - 1];
#if GS_ANALOG_NEON
        neon::holdBack(square, doubtful, mean_u, mean_v, shown_u, shown_v, width);
#else
        for (int x = 0; x < width; x++)
        {
            const float strength = square[x - 2] + square[x - 1] + square[x] + square[x + 1] + square[x + 2];
            const float part = (strength + 1.0f) / (strength + 1.0f + doubtful);
            shown_u[x] = static_cast<int16_t>(static_cast<float>(mean_u[x]) * part);
            shown_v[x] = static_cast<int16_t>(static_cast<float>(mean_v[x]) * part);
        }
#endif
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
    const auto decibels = [this](float step_noise) { return m_locked ? -10.0f * std::log10(std::max(39.4784f * step_noise, 1e-5f)) : 0.0f; };
    result.snr_db = decibels(m_step_noise);
    result.antenna_snr_db = {decibels(m_antenna_noise[0]), decibels(m_antenna_noise[1])};
    result.picture_noise = m_locked ? std::sqrt(m_step_noise) * 65536.0f / std::max(m_depth * m_standard->white, 1.0f) : 0.0f;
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
        result.burst_mhz = 2.0f * 6.2831853f * static_cast<float>(m_carrier_step) * m_burst / kMhz;
    }
    return result;
}

//===================================================================================
//===================================================================================
// Draws rows of a field, in colour if it has one.
void drawField(const AnalogDecoder::Field& field, uint8_t* rgba, int from_row, int to_row)
{
    for (int row = from_row; row < to_row; row++)
    {
        const uint8_t* pixels = field.pixels + row * field.width;
        uint8_t* __restrict out = rgba + 4 * row * field.width;
        if (field.colour_u != nullptr)
        {
            const int width = field.width / 2;
            const int16_t* __restrict u = field.colour_u + row * width;
            const int16_t* __restrict v = field.colour_v + row * width;
#if GS_ANALOG_NEON
            std::array<std::array<int16_t, AnalogDecoder::kMaxWidth / 2 + 2>, 2> wider;
            for (const auto& [from, to] : {std::pair{u, wider[0].data()}, std::pair{v, wider[1].data()}})
            {
                std::copy(from, from + width, to + 1);
                to[0] = from[0];
                to[width + 1] = from[width - 1];
            }
            neon::colourRow(pixels, wider[0].data() + 1, wider[1].data() + 1, out, field.width);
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
                    const int32_t y = (pixels[2 * x + k] << 10) + 512;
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
            const uint8_t value = pixels[x];
            out[4 * x] = value;
            out[4 * x + 1] = value;
            out[4 * x + 2] = value;
            out[4 * x + 3] = 255;
        }
    }
}

//===================================================================================
//===================================================================================
// Mixes the two nearest pixels of the row for each new one. The picture gets its real shape here and
// not on the screen, so that the OSD, the recordings and other video players have it too.
void widenPicture(const uint8_t* rgba, int width, int height, uint8_t* wide, int from_row, int to_row)
{
    struct Place
    {
        int left;
        uint32_t right_share; // of 256
    };
    const int wide_width = wideWidth(height);
    std::vector<Place> places(static_cast<size_t>(wide_width));
    for (int x = 0; x < wide_width; x++)
    {
        const float at = std::clamp((static_cast<float>(x) + 0.5f) * static_cast<float>(width) / static_cast<float>(wide_width) - 0.5f,
                                    0.0f,
                                    static_cast<float>(width - 1));
        const int left = std::min(static_cast<int>(at), width - 2);
        places[static_cast<size_t>(x)] = {left, static_cast<uint32_t>(std::lround((at - static_cast<float>(left)) * 256.0f))};
    }
    for (int row = from_row; row < to_row; row++)
    {
        const uint8_t* from = rgba + 4 * row * width;
        uint8_t* to = wide + 4 * row * wide_width;
        for (const Place& place : places)
        {
            std::array<uint32_t, 2> pixels;
            std::memcpy(pixels.data(), from + 4 * place.left, sizeof(pixels));
            // Two of the four bytes at a time, each with 8 bits of room above it.
            constexpr uint32_t kBytes = 0x00ff00ff;
            constexpr uint32_t kHalf = 0x00800080;
            const uint32_t left_share = 256 - place.right_share;
            const uint32_t even = (pixels[0] & kBytes) * left_share + (pixels[1] & kBytes) * place.right_share + kHalf;
            const uint32_t odd = ((pixels[0] >> 8) & kBytes) * left_share + ((pixels[1] >> 8) & kBytes) * place.right_share + kHalf;
            const uint32_t mixed = ((even >> 8) & kBytes) | (odd & ~kBytes);
            std::memcpy(to, &mixed, sizeof(mixed));
            to += 4;
        }
    }
}

} // namespace gs::analog
