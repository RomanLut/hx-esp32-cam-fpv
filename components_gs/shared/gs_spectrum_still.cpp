#include "gs_spectrum_still.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>

namespace gs::spectrum
{
namespace
{

constexpr double kTwoPi = 6.283185307179586;
constexpr double kNtscLineUs = 63.5556;
constexpr double kPalLineUs = 64.0;
constexpr size_t kMaxCaptures = 130;
// Parts of a TV line, from the start of its sync.
constexpr float kSyncUs = 4.7f;
constexpr float kBlankFromUs = 6.0f;
constexpr float kBlankToUs = 8.6f;
constexpr float kPictureFromUs = 10.7f;
constexpr float kPictureToUs = 61.2f;
// The broad pulses of the vertical sync keep the signal low for most of half a line.
constexpr float kBroadPulseUs = 27.0f;
// Quartz errors of the camera and the adapter together.
constexpr double kPeriodTolerance = 200e-6;

//===================================================================================
//===================================================================================
// Running sums, so that the mean of any stretch of the signal costs one subtraction.
class Averager
{
public:
    explicit Averager(const std::vector<float>& signal) : m_sums(signal.size() + 1, 0.0)
    {
        for (size_t n = 0; n < signal.size(); n++)
        {
            m_sums[n + 1] = m_sums[n] + signal[n];
        }
    }

    float mean(int from, int count) const
    {
        const int last = static_cast<int>(m_sums.size()) - 1;
        const int begin = std::clamp(from, 0, last - 1);
        const int end = std::clamp(from + count, begin + 1, last);
        return static_cast<float>((m_sums[end] - m_sums[begin]) / (end - begin));
    }

private:
    std::vector<double> m_sums;
};

} // namespace

//===================================================================================
//===================================================================================
// Starts a new picture.
void AnalogStill::reset(bool pal)
{
    m_pal = pal;
    m_period_us = pal ? kPalLineUs : kNtscLineUs;
    m_phase = 0.0;
    m_captures.clear();
}

//===================================================================================
//===================================================================================
// Finds the line syncs of the capture, which are its lowest level, and cuts out the lines.
bool AnalogStill::addCapture(const std::vector<float>& demodulated, float rate_mhz, double time_us)
{
    const Averager average(demodulated);
    const int size = static_cast<int>(demodulated.size());
    const double period = m_period_us * rate_mhz;
    const int sync_samples = static_cast<int>(kSyncUs * rate_mhz);
    const int line_count = static_cast<int>(size / period) - 1;
    if (line_count < 4)
    {
        return false;
    }

    // Mean of all lines at each position within a line.
    const int positions = static_cast<int>(period);
    std::vector<float> folded(positions);
    for (int position = 0; position < positions; position++)
    {
        float sum = 0.0f;
        for (int line = 0; line < line_count; line++)
        {
            sum += average.mean(position + static_cast<int>(line * period + 0.5), sync_samples);
        }
        folded[position] = sum / static_cast<float>(line_count);
    }
    const auto lowest = std::min_element(folded.begin(), folded.end());
    const float sync_level = *lowest;
    const double first_sync = static_cast<double>(lowest - folded.begin());
    const float blank_level = average.mean(static_cast<int>(first_sync + kBlankFromUs * rate_mhz),
                                           static_cast<int>((kBlankToUs - kBlankFromUs) * rate_mhz));
    std::nth_element(folded.begin(), folded.begin() + positions / 2, folded.end());
    if (folded[positions / 2] - sync_level < 0.5f)
    {
        return false;
    }

    Capture capture;
    capture.sync_us = time_us + first_sync / rate_mhz;

    const int broad_samples = static_cast<int>(kBroadPulseUs * rate_mhz);
    float broad_level = blank_level;
    int broad_start = 0;
    for (int start = 0; start + broad_samples < size; start += 4)
    {
        const float level = average.mean(start, broad_samples);
        if (level < broad_level)
        {
            broad_level = level;
            broad_start = start;
        }
    }
    if (broad_level < blank_level - 0.75f * (blank_level - sync_level))
    {
        capture.has_vertical = true;
        capture.vertical_lines = (broad_start - first_sync) / period;
    }

    const float pixel = (kPictureToUs - kPictureFromUs) * rate_mhz / kStillWidth;
    const int pixel_samples = std::max(1, static_cast<int>(pixel + 0.5f));
    for (int line = 0;; line++)
    {
        const double start = first_sync + line * period;
        if (start + 62.5 * rate_mhz >= size)
        {
            break;
        }
        const float blank = average.mean(static_cast<int>(start + kBlankFromUs * rate_mhz),
                                         static_cast<int>((kBlankToUs - kBlankFromUs) * rate_mhz));
        capture.lines.emplace_back();
        std::array<float, kStillWidth>& pixels = capture.lines.back();
        for (int x = 0; x < kStillWidth; x++)
        {
            const int from = static_cast<int>(start + kPictureFromUs * rate_mhz + x * pixel);
            pixels[x] = average.mean(from, pixel_samples) - blank;
        }
    }
    m_captures.push_back(std::move(capture));
    if (m_captures.size() > kMaxCaptures)
    {
        m_captures.pop_front();
    }
    return true;
}

//===================================================================================
//===================================================================================
// Finds the line period at which the syncs of all captures fall on the same place of the
// line. One capture is off by up to a third of a line, so only all of them together tell it.
void AnalogStill::fitLinePeriod()
{
    const double nominal = m_pal ? kPalLineUs : kNtscLineUs;
    const double origin = m_captures.front().sync_us;
    const double span = std::max(1000.0, m_captures.back().sync_us - origin);
    // A quarter of a line over the whole time between two tried periods.
    const double step = 0.25 * nominal / span;
    const int steps = std::min(4000, static_cast<int>(kPeriodTolerance / step) + 1);
    double best = -1.0;
    for (int n = -steps; n <= steps; n++)
    {
        const double period = nominal * (1.0 + n * step);
        std::complex<double> sum = 0.0;
        for (const Capture& capture : m_captures)
        {
            const double lines = (capture.sync_us - origin) / period;
            const double angle = kTwoPi * (lines - std::floor(lines));
            sum += std::complex<double>(std::cos(angle), std::sin(angle));
        }
        if (std::abs(sum) > best)
        {
            best = std::abs(sum);
            m_period_us = period;
            m_phase = std::arg(sum) / kTwoPi;
        }
    }
}

//===================================================================================
//===================================================================================
// Counts the lines between the captures and averages all lines that belong to one row.
float AnalogStill::render(std::vector<uint8_t>& pixels)
{
    pixels.assign(static_cast<size_t>(kStillWidth) * kStillHeight, 0);
    if (m_captures.size() < 3)
    {
        return 0.0f;
    }
    fitLinePeriod();

    const double origin = m_captures.front().sync_us;
    const double field = fieldLines();
    const auto line_number = [&](const Capture& capture)
    {
        return std::round((capture.sync_us - origin) / m_period_us - m_phase);
    };

    // The vertical sync comes at the same line of every field. The place most captures agree
    // on wins; a wrong one, from a noisy capture, stands alone.
    std::vector<double> places;
    for (const Capture& capture : m_captures)
    {
        if (capture.has_vertical)
        {
            places.push_back(std::fmod(line_number(capture) + capture.vertical_lines + 1e6 * field, field));
        }
    }
    if (places.empty())
    {
        return 0.0f;
    }
    const auto distance = [field](double a, double b)
    {
        return std::remainder(a - b, field);
    };
    double vertical = places.front();
    size_t votes = 0;
    for (const double place : places)
    {
        size_t near = 0;
        double shift = 0.0;
        for (const double other : places)
        {
            if (std::abs(distance(other, place)) < 1.5)
            {
                near++;
                shift += distance(other, place);
            }
        }
        if (near > votes)
        {
            votes = near;
            vertical = place + shift / static_cast<double>(near);
        }
    }

    // Lines of the picture area: 240 of the 262 in NTSC, 288 of the 312 in PAL.
    const double first_row = m_pal ? 20.0 : 18.0;
    const double rows = m_pal ? 288.0 : 240.0;
    std::vector<std::array<float, kStillWidth>> sums(kStillHeight);
    std::vector<int> hits(kStillHeight, 0);
    for (const Capture& capture : m_captures)
    {
        const double first = line_number(capture);
        for (size_t n = 0; n < capture.lines.size(); n++)
        {
            double place = std::fmod(first + static_cast<double>(n) - vertical, field);
            if (place < 0.0)
            {
                place += field;
            }
            const int row = static_cast<int>(std::floor((std::floor(place) - first_row) * kStillHeight / rows));
            if (row < 0 || row >= kStillHeight)
            {
                continue;
            }
            if (hits[row]++ == 0)
            {
                sums[row].fill(0.0f);
            }
            for (int x = 0; x < kStillWidth; x++)
            {
                sums[row][x] += capture.lines[n][x];
            }
        }
    }

    std::vector<float> levels;
    int present = 0;
    for (int row = 0; row < kStillHeight; row++)
    {
        if (hits[row] == 0)
        {
            continue;
        }
        present++;
        for (int x = 0; x < kStillWidth; x++)
        {
            sums[row][x] /= static_cast<float>(hits[row]);
            if (x % 4 == 0)
            {
                levels.push_back(sums[row][x]);
            }
        }
    }
    if (levels.empty())
    {
        return 0.0f;
    }
    const size_t bright = levels.size() - 1 - levels.size() / 200;
    std::nth_element(levels.begin(), levels.begin() + bright, levels.end());
    const float white = std::max(0.3f, levels[bright]);
    for (int row = 0; row < kStillHeight; row++)
    {
        // A single missing line takes the picture of a neighbor.
        int source = row;
        if (hits[row] == 0)
        {
            source = row > 0 && hits[row - 1] != 0                 ? row - 1
                     : row + 1 < kStillHeight && hits[row + 1] != 0 ? row + 1
                                                                    : -1;
        }
        for (int x = 0; source >= 0 && x < kStillWidth; x++)
        {
            pixels[static_cast<size_t>(row) * kStillWidth + x] =
                static_cast<uint8_t>(std::clamp(sums[source][x] / white * 235.0f + 16.0f, 0.0f, 255.0f));
        }
    }
    return static_cast<float>(present) / kStillHeight;
}

} // namespace gs::spectrum
