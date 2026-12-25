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

constexpr double kNtscCarrierMhz = 315.0 / 88.0;
constexpr double kPalCarrierMhz = 4.43361875;
// Middle of the burst from the start of the line sync, and the lengths of signal, weighted with a
// raised cosine, that the carrier is measured over: well inside the burst, and in the picture so long
// that little brightness detail passes.
constexpr double kNtscBurstUs = 6.55;
constexpr double kPalBurstUs = 6.72;
constexpr double kBurstWindowUs = 1.8;
constexpr double kColorWindowUs = 1.4;
// Power of the mean burst against its uncertainty. At 8 the hue is right to about 15 degrees. Noise
// alone gives 1.
constexpr float kClearBurst = 8.0f;
// Smallest burst, as a share of the sync depth. It should be 0.5; cameras with a quarter of that exist.
constexpr float kSmallestBurst = 0.04f;
constexpr int kMinColorCaptures = 3;
constexpr float kMinColorShare = 0.5f;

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

//===================================================================================
//===================================================================================
// Raised cosine of a length in samples with the sum 1.
std::vector<float> window(double length)
{
    const int half = static_cast<int>(length / 2.0);
    std::vector<float> weights(2 * half + 1);
    float sum = 0.0f;
    for (int n = -half; n <= half; n++)
    {
        weights[n + half] = static_cast<float>(0.5 + 0.5 * std::cos(kTwoPi * n / length));
        sum += weights[n + half];
    }
    for (float& weight : weights)
    {
        weight /= sum;
    }
    return weights;
}

} // namespace

//===================================================================================
//===================================================================================
// Starts a new picture.
void AnalogStill::reset(bool pal)
{
    m_pal = pal;
    m_period_us = nominalPeriod();
    m_phase = 0.0;
    m_captures.clear();
    m_color_share = 0.0f;
    m_burst_mhz = 0.0f;
}

//===================================================================================
//===================================================================================
// Length of a TV line in microseconds.
double AnalogStill::nominalPeriod() const
{
    return m_pal ? kPalLineUs : kNtscLineUs;
}

//===================================================================================
//===================================================================================
// Frequency of the color carrier.
double AnalogStill::carrierMhz() const
{
    return m_pal ? kPalCarrierMhz : kNtscCarrierMhz;
}

//===================================================================================
//===================================================================================
// Finds the line syncs of the capture, which are its lowest level, and cuts out the lines.
bool AnalogStill::addCapture(const std::vector<float>& demodulated,
                             const std::vector<float>& unsmoothed,
                             float rate_mhz,
                             double time_us)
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
    capture.depth = blank_level - sync_level;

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
    if (unsmoothed.size() == demodulated.size())
    {
        measureColor(unsmoothed, rate_mhz, first_sync, blank_level, capture);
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
// Shifts the color carrier down to zero and averages it at the burst and at the places of the
// picture. The lines are those that addCapture() cut out.
void AnalogStill::measureColor(const std::vector<float>& unsmoothed,
                               float rate_mhz,
                               double first_sync,
                               float blank,
                               Capture& capture) const
{
    const int size = static_cast<int>(unsmoothed.size());
    std::vector<std::complex<float>> shifted(size);
    const std::complex<double> turn = std::polar(1.0, -kTwoPi * carrierMhz() / rate_mhz);
    std::complex<double> carrier = 1.0;
    for (int n = 0; n < size; n++)
    {
        shifted[n] = 2.0f * (unsmoothed[n] - blank) * std::complex<float>(carrier);
        carrier *= turn;
    }
    const auto measure = [&shifted, size](double middle, const std::vector<float>& weights)
    {
        const int from = static_cast<int>(std::lround(middle)) - static_cast<int>(weights.size() / 2);
        std::complex<float> sum;
        for (int n = 0; n < static_cast<int>(weights.size()); n++)
        {
            sum += weights[n] * shifted[std::clamp(from + n, 0, size - 1)];
        }
        return sum;
    };
    const std::vector<float> burst_window = window(kBurstWindowUs * rate_mhz);
    const std::vector<float> color_window = window(kColorWindowUs * rate_mhz);
    const double burst_at = (m_pal ? kPalBurstUs : kNtscBurstUs) * rate_mhz;
    const double step = (kPictureToUs - kPictureFromUs) * rate_mhz / kStillColorWidth;
    for (size_t line = 0; line < capture.lines.size(); line++)
    {
        const double start = first_sync + static_cast<double>(line) * m_period_us * rate_mhz;
        capture.bursts.push_back(measure(start + burst_at, burst_window));
        capture.colors.emplace_back();
        for (int x = 0; x < kStillColorWidth; x++)
        {
            capture.colors.back()[x] = measure(start + kPictureFromUs * rate_mhz + (x + 0.5) * step, color_window);
        }
    }
}

//===================================================================================
//===================================================================================
// Measured by how far the bursts turn from one line to the next, or in PAL, where the burst swings
// between two directions, to the one after it. Without this a quartz error of 100 ppm would turn the
// hue by 100 degrees within a capture.
double AnalogStill::carrierError() const
{
    const size_t lag = m_pal ? 2 : 1;
    std::complex<float> sum;
    for (const Capture& capture : m_captures)
    {
        for (size_t line = lag; line < capture.bursts.size(); line++)
        {
            sum += capture.bursts[line] * std::conj(capture.bursts[line - lag]);
        }
    }
    return std::arg(sum) / kTwoPi / (static_cast<double>(lag) * nominalPeriod());
}

//===================================================================================
//===================================================================================
// Mean of the bursts of a capture. In PAL the part that changes its sign with every line is measured
// too: it lies at a right angle to the rest and shows the sign of red.
AnalogStill::Burst AnalogStill::measureBurst(const Capture& capture, double carrier_error) const
{
    Burst result;
    const size_t count = capture.bursts.size();
    if (count < 4)
    {
        return result;
    }
    std::vector<std::complex<float>> bursts(count);
    std::complex<float> steady;
    std::complex<float> swing;
    for (size_t line = 0; line < count; line++)
    {
        const double angle = -kTwoPi * carrier_error * static_cast<double>(line) * nominalPeriod();
        bursts[line] = capture.bursts[line] * std::complex<float>(std::polar(1.0, angle));
        steady += bursts[line];
        swing += line % 2 == 0 ? bursts[line] : -bursts[line];
    }
    steady /= static_cast<float>(count);
    swing = m_pal ? swing / static_cast<float>(count) : 0.0f;
    float scatter = 0.0f;
    for (size_t line = 0; line < count; line++)
    {
        scatter += std::norm(bursts[line] - steady - (line % 2 == 0 ? swing : -swing));
    }
    scatter /= static_cast<float>(count - (m_pal ? 2 : 1));

    std::complex<float> mean = steady;
    if (m_pal)
    {
        result.red = (swing * std::conj(steady)).imag() < 0.0f ? 1.0f : -1.0f;
        mean = (steady + std::complex<float>(0.0f, result.red) * swing) * std::sqrt(0.5f);
    }
    result.size = std::abs(mean);
    result.clear = result.size > kSmallestBurst * capture.depth &&
                   std::norm(mean) * static_cast<float>(count) > kClearBurst * scatter;
    if (result.clear)
    {
        result.direction = mean / result.size;
    }
    return result;
}

//===================================================================================
//===================================================================================
// The burst points to the negative blue direction, and its size stands for half the sync depth.
// What the camera and the receiver take from the carrier, they take from the burst as well.
void AnalogStill::renderColor(const std::vector<std::vector<int>>& places, std::vector<ColorLine>& rows)
{
    rows.clear();
    m_color_share = 0.0f;
    m_burst_mhz = 0.0f;
    const double error = carrierError();
    std::vector<Burst> bursts;
    std::vector<float> sizes;
    std::vector<float> depths;
    for (const Capture& capture : m_captures)
    {
        bursts.push_back(measureBurst(capture, error));
        if (bursts.back().clear)
        {
            sizes.push_back(bursts.back().size);
            depths.push_back(capture.depth);
        }
    }
    const int clear = static_cast<int>(sizes.size());
    m_color_share = static_cast<float>(clear) / static_cast<float>(m_captures.size());
    if (clear < kMinColorCaptures || m_color_share < kMinColorShare)
    {
        return;
    }
    // Captures with the vertical sync have lines without a burst, so the middle one counts.
    std::nth_element(sizes.begin(), sizes.begin() + clear / 2, sizes.end());
    std::nth_element(depths.begin(), depths.begin() + clear / 2, depths.end());
    m_burst_mhz = sizes[clear / 2];
    const float scale = 0.5f * depths[clear / 2] / m_burst_mhz;

    const double burst_us = m_pal ? kPalBurstUs : kNtscBurstUs;
    std::array<std::complex<float>, kStillColorWidth> along;
    for (int x = 0; x < kStillColorWidth; x++)
    {
        const double us = kPictureFromUs + (x + 0.5) * (kPictureToUs - kPictureFromUs) / kStillColorWidth - burst_us;
        along[x] = std::complex<float>(std::polar(1.0, -kTwoPi * error * us));
    }
    rows.resize(kStillHeight);
    std::vector<int> hits(kStillHeight, 0);
    for (size_t c = 0; c < m_captures.size(); c++)
    {
        const Capture& capture = m_captures[c];
        for (size_t line = 0; bursts[c].clear && line < capture.colors.size(); line++)
        {
            const int row = places[c][line];
            if (row < 0)
            {
                continue;
            }
            hits[row]++;
            const double angle = -kTwoPi * error * static_cast<double>(line) * nominalPeriod();
            const std::complex<float> turn =
                -scale * std::conj(bursts[c].direction) * std::complex<float>(std::polar(1.0, angle));
            const float red = m_pal && line % 2 != 0 ? -bursts[c].red : bursts[c].red;
            for (int x = 0; x < kStillColorWidth; x++)
            {
                const std::complex<float> color = capture.colors[line][x] * along[x] * turn;
                rows[row][x] += std::complex<float>(color.real(), red * color.imag());
            }
        }
    }
    const std::vector<ColorLine> sums = rows;
    for (int row = 0; row < kStillHeight; row++)
    {
        // The mean with the rows beside it: the eye does not see fine color, but it sees noise. It
        // also fills missing rows.
        const int from = std::max(0, row - 1);
        const int to = std::min(kStillHeight - 1, row + 1);
        int count = 0;
        rows[row].fill(0.0f);
        for (int near = from; near <= to; near++)
        {
            count += hits[near];
            for (int x = 0; x < kStillColorWidth; x++)
            {
                rows[row][x] += sums[near][x];
            }
        }
        for (int x = 0; count > 0 && x < kStillColorWidth; x++)
        {
            rows[row][x] /= static_cast<float>(count);
        }
    }
}

//===================================================================================
//===================================================================================
// Finds the line period at which the syncs of all captures fall on the same place of the
// line. One capture is off by up to a third of a line, so only all of them together tell it.
void AnalogStill::fitLinePeriod()
{
    const double nominal = nominalPeriod();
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
float AnalogStill::render(std::vector<uint8_t>& rgb)
{
    rgb.assign(static_cast<size_t>(kStillWidth) * kStillHeight * 3, 0);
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
    // Row of every line of every capture, -1 outside the picture.
    std::vector<std::vector<int>> rows_of;
    for (const Capture& capture : m_captures)
    {
        const double first = line_number(capture);
        rows_of.emplace_back(capture.lines.size(), -1);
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
            rows_of.back()[n] = row;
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
    std::vector<ColorLine> colors;
    renderColor(rows_of, colors);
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
            std::complex<float> color;
            if (!colors.empty())
            {
                // Between the two nearest places of the color.
                const float place = std::clamp((static_cast<float>(x) + 0.5f) * kStillColorWidth / kStillWidth - 0.5f,
                                               0.0f,
                                               kStillColorWidth - 1.0f);
                const int left = std::min(static_cast<int>(place), kStillColorWidth - 2);
                const float share = place - static_cast<float>(left);
                color = (1.0f - share) * colors[source][left] + share * colors[source][left + 1];
            }
            const float blue = color.real();
            const float red = color.imag();
            const std::array<float, 3> parts = {1.140f * red, -0.395f * blue - 0.581f * red, 2.032f * blue};
            for (size_t k = 0; k < parts.size(); k++)
            {
                rgb[(static_cast<size_t>(row) * kStillWidth + x) * 3 + k] = static_cast<uint8_t>(
                    std::clamp((sums[source][x] + parts[k]) / white * 235.0f + 16.0f, 0.0f, 255.0f));
            }
        }
    }
    return static_cast<float>(present) / kStillHeight;
}

} // namespace gs::spectrum
