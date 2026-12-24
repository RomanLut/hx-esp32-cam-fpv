#include "gs_analog_decoder.h"

#include <algorithm>
#include <cmath>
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
constexpr size_t kAcquireSamples = static_cast<size_t>((kAcquireLines + 3) * 64 * kRate);
// Room around a line that its processing reads.
constexpr int kBefore = 16;
constexpr int kAfter = 352;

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

} // namespace

const AnalogDecoder::Standard AnalogDecoder::kNtsc = {false, 63.5556 * kRate, 525, 2 * 17, 320, 240, 2.5f, 9.6f, 62.0f};
// The rows of PAL are the lines 23 to 310 and 336 to 623, as in digital video.
const AnalogDecoder::Standard AnalogDecoder::kPal = {true, 64.0 * kRate, 625, 2 * 22, 384, 288, 2.33f, 10.4f, 62.4f};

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
    std::fill(m_picture.begin(), m_picture.end(), static_cast<uint8_t>(0));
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
    m_phase_a.clear();
    m_phase_b.clear();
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
            m_phase_a.clear();
            m_phase_b.clear();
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
        m_start -= static_cast<double>(drop);
    }
}

//===================================================================================
//===================================================================================
// Unpacks the samples and turns them into phases.
void AnalogDecoder::appendPhases(const uint64_t* samples, size_t count)
{
    const size_t old = m_phase_a.size();
    m_phase_a.resize(old + count);
    m_phase_b.resize(old + count);
    int16_t* __restrict out_a = m_phase_a.data() + old;
    int16_t* __restrict out_b = m_phase_b.data() + old;
    const uint32_t* __restrict words = reinterpret_cast<const uint32_t*>(samples);
    for (size_t n = 0; n < count; n++)
    {
        const uint32_t low = words[2 * n];
        const uint32_t high = words[2 * n + 1];
        // 12 bit signed numbers, moved to the top of the word and back for their sign.
        const float a_i = static_cast<float>(static_cast<int32_t>(low << 20) >> 20);
        const float a_q = static_cast<float>(static_cast<int32_t>(low << 8) >> 20);
        const float b_i = static_cast<float>(static_cast<int32_t>((low >> 24 | high << 8) << 20) >> 20);
        const float b_q = static_cast<float>(static_cast<int32_t>(high << 16) >> 20);
        out_a[n] = static_cast<int16_t>(direction(a_i, a_q));
        out_b[n] = static_cast<int16_t>(direction(b_i, b_q));
    }
}

//===================================================================================
//===================================================================================
// Averages many lines on top of each other as unit vectors, in which a place that is the same in
// every line stands out, and looks for the shape of the blanking there. With the line period of the
// other standard nothing stands out: over all lines it is off by most of a line.
float AnalogDecoder::findLines(const Standard& standard, double& start, float& black, float& depth) const
{
    const size_t bins = static_cast<size_t>(std::lrint(standard.period));
    const int16_t* a = m_phase_a.data();
    std::vector<std::array<float, 2>> fold(bins);
    for (int line = 0; line < kAcquireLines; line++)
    {
        const size_t first = static_cast<size_t>(line * standard.period + 0.5);
        for (size_t n = 0; n < bins; n++)
        {
            const auto& unit = circle()[static_cast<uint16_t>(a[first + n + 1] - a[first + n]) >> 8];
            fold[n][0] += unit[0] / kAcquireLines;
            fold[n][1] += unit[1] / kAcquireLines;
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
    m_locked = true;
    m_broad_run = 0;
    m_field_start = -1;
    m_missed_fields = 0;
    for (Line& line : m_lines)
    {
        line.row = -1;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Follows the start of the lines and the levels with the line whose first sample is given.
void AnalogDecoder::trackSync(int first)
{
    const int16_t* a = m_phase_a.data() + first;
    const int16_t* b = m_phase_b.data() + first;
    const auto step = [a](int n) { return a[n + 1] - a[n]; };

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
    const double error = first + kTo - static_cast<double>(low) - m_start;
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
        const int32_t centre = static_cast<int32_t>(std::lrint(tip));
        float square = 0;
        for (int n = at(1.0f); n < at(2.0f); n++)
        {
            const float off = static_cast<float>(wrap(step(n) - centre)) / 65536.0f;
            square += off * off;
        }
        // The mean is that of the same five samples, hence four.
        m_noise += (square / static_cast<float>(at(2.0f) - at(1.0f) - 1) - m_noise) * 0.002f;
    }

    // In the vertical interval other pulses lie here: then the level is far off and not used.
    const float porch = meanPhase(at(7.9f), at(9.2f), m_black, step);
    if (std::fabs(porch - m_black) < 0.5f * kMhz && tip_seen)
    {
        const auto cross = [a, b](int n) { return b[n] - a[n]; };
        const float porch_ab = meanPhase(at(7.9f), at(9.2f), m_black_ab, cross);
        const float long_tip = meanPhase(at(1.0f), at(4.0f), m_black - m_depth, step);
        const float depth = porch - long_tip;
        m_black += 0.15f * (porch - m_black);
        m_depth += 0.02f * (std::clamp(depth, 0.9f * kMhz, 2.4f * kMhz) - m_depth);
        // The pulse is a known step down: the part of it between the antennas gives the skew.
        const float part = 0.5f * (1.0f - m_split);
        const float tip_ab = meanPhase(at(1.0f), at(4.0f), porch_ab - depth * part, cross);
        const float split = 1.0f - 2.0f * (porch_ab - tip_ab) / depth;
        m_split += 0.005f * (std::clamp(split, -0.95f, -0.55f) - m_split);
        m_black_ab += 0.05f * (porch_ab - m_black_ab);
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
    trackSync(first);

    Line& line = m_lines[m_line_number % 3];
    line.offset = static_cast<float>(first - m_start);
    const int16_t* __restrict a = m_phase_a.data() + first;
    const int16_t* __restrict b = m_phase_b.data() + first;
    int32_t* __restrict value = line.value.data();
    int16_t* __restrict evidence = line.evidence.data();
    int16_t* __restrict lower = line.lower.data();
    const int32_t black = static_cast<int32_t>(std::lrint(m_black));
    const int32_t black_split = static_cast<int32_t>(std::lrint(m_black - 2 * m_black_ab));
    const int32_t split = static_cast<int32_t>(std::lrint(m_split * 32768.0f));
    const int32_t middle_split = static_cast<int32_t>(std::lrint(m_split * static_cast<float>(kMiddle)));
    // Where the split lies if the frequency is 5 MHz higher.
    const int32_t higher = wrap(static_cast<int32_t>(std::lrint(m_split * 65536.0f)));
    for (int n = 0; n < kLineSamples; n++)
    {
        const int32_t step = a[n + 1] - a[n];
        const int32_t around_middle = static_cast<int16_t>(step - black - kMiddle);
        value[n] = around_middle + kMiddle;
        const int32_t expected = ((around_middle * split) >> 15) + middle_split + black_split;
        const int32_t turn = step - 2 * (b[n] - a[n]) - expected;
        const int32_t as_it_is = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn)));
        const int32_t as_higher = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn - higher)));
        const int32_t as_lower = std::abs(static_cast<int32_t>(static_cast<int16_t>(turn + higher)));
        evidence[n] = static_cast<int16_t>((as_higher - as_it_is) >> 1);
        lower[n] = static_cast<int16_t>((as_it_is - as_lower) >> 1);
    }
    trackVertical(line);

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
// jumps of the brightness.
void AnalogDecoder::drawLine(const Line& above, const Line& line, const Line& below)
{
    constexpr int kFrom = 44;
    constexpr int kTo = 316;
    constexpr int32_t kSame = static_cast<int32_t>(0.5f * kMhz);
    constexpr int32_t kLargestJump = static_cast<int32_t>(6.0f * kMhz);
    constexpr int32_t kHighest = static_cast<int32_t>(2.5f * kMhz);

    std::array<int32_t, kLineSamples> votes;
    for (size_t n = kFrom; n < kTo; n++)
    {
        const int32_t from_above = std::abs(above.value[n] - line.value[n]) < kSame ? above.evidence[n] : 0;
        const int32_t from_below = std::abs(below.value[n] - line.value[n]) < kSame ? below.evidence[n] : 0;
        votes[n] = 2 * line.evidence[n] + from_above + from_below;
    }

    // Price of the best way to each of the two answers, and where it came from.
    std::array<uint8_t, kLineSamples> came;
    int32_t as_it_is = 0;
    int32_t higher = 1 << 20;
    int32_t before = line.value[kFrom];
    for (size_t n = kFrom; n < kTo; n++)
    {
        const int32_t value = line.value[n];
        const int32_t change = value - before;
        const int32_t stay = std::min(std::abs(change), kLargestJump) >> 3;
        const int32_t up = std::min(std::abs(change + 65536), kLargestJump) >> 3;
        const int32_t down = std::min(std::abs(change - 65536), kLargestJump) >> 3;
        const int32_t low_from_low = as_it_is + stay;
        const int32_t low_from_high = higher + down;
        const int32_t high_from_low = as_it_is + up;
        const int32_t high_from_high = higher + stay;
        came[n] = static_cast<uint8_t>((low_from_high < low_from_low ? 1 : 0) | (high_from_high < high_from_low ? 2 : 0));
        const int32_t vote = votes[n];
        as_it_is = std::min(low_from_low, low_from_high) + std::max(-vote, 0);
        higher = std::min(high_from_low, high_from_high) + std::max(vote, 0) + (value > kHighest ? 1 << 18 : 0);
        before = value;
    }
    std::array<int32_t, kLineSamples> brightness;
    int state = higher < as_it_is ? 1 : 0;
    for (size_t n = kTo; n-- > kFrom;)
    {
        brightness[n] = line.value[n] + (state << 16);
        state = (came[n] >> state) & 1;
    }

    // Pixels between the samples, with a cubic curve through the four nearest.
    const float step = (m_standard->last_pixel_us - m_standard->first_pixel_us) * kRate / static_cast<float>(m_standard->width - 1);
    const float scale = 255.0f / (m_depth * m_standard->white);
    uint8_t* out = &m_picture[static_cast<size_t>(line.row * m_standard->width)];
    float place = m_standard->first_pixel_us * kRate - 0.5f - line.offset;
    for (int x = 0; x < m_standard->width; x++)
    {
        const int n = static_cast<int>(place);
        const float t = place - static_cast<float>(n);
        const int32_t* p = &brightness[static_cast<size_t>(n - 1)];
        const float p0 = static_cast<float>(p[0]);
        const float p1 = static_cast<float>(p[1]);
        const float p2 = static_cast<float>(p[2]);
        const float p3 = static_cast<float>(p[3]);
        const float y = p1 + 0.5f * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
        out[x] = static_cast<uint8_t>(std::clamp(y * scale, 0.0f, 255.0f));
        place += step;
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
    const float radians = 39.4784f * m_noise;
    result.snr_db = m_locked ? -10.0f * std::log10(std::max(radians, 1e-5f)) : 0.0f;
    result.period_us = static_cast<float>(m_period / kRate);
    result.sync_depth_mhz = m_depth / kMhz;
    result.skew_ns = 0.5f * (1.0f - m_split) * 1000.0f / kRate;
    return result;
}

//===================================================================================
//===================================================================================
// The rows of the first field lie at 0, 2, 4... and those of the second at 1, 3, 5... Both are drawn
// for the heights in the middle: a quarter of the way to the next row, or to the one before.
void drawField(const AnalogDecoder::Field& field, uint8_t* rgba)
{
    for (int row = 0; row < field.height; row++)
    {
        const int other = std::clamp(field.second ? row - 1 : row + 1, 0, field.height - 1);
        const uint8_t* near_row = field.pixels + row * field.width;
        const uint8_t* far_row = field.pixels + other * field.width;
        uint8_t* __restrict out = rgba + 4 * row * field.width;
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
