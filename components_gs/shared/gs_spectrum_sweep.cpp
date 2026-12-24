#include "gs_spectrum_sweep.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace gs::spectrum
{
namespace
{

constexpr size_t kFloorHistory = 15;
// How far the usual noise of a step may differ from that of the whole band.
constexpr float kFloorSpreadDb = 4.0f;
// The noise sinks this much when the receiver lowers its gain.
constexpr float kGainDropDb = 4.0f;
// Noise this much above the usual: a signal as wide as the step, or an overload.
constexpr float kLiftDb = 5.0f;
constexpr size_t kMinFloors = 4;
// Signals weaker than this could be missing with the low gain.
constexpr float kStrongDb = 20.0f;
// With a tenth of the captures overloaded, most steps have one within this many passes.
constexpr int kOverloadPasses = 20;
// Captures of a step its quiet spectrum is taken from.
constexpr size_t kShapeHistory = 40;

//===================================================================================
//===================================================================================
// Returns the middle value.
float median(std::vector<float> values)
{
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

//===================================================================================
//===================================================================================
// Level that a fifth of a spectrum stays below: the noise between signals. The outermost bins
// lie on the slopes of the receiver's filter.
float lowPart(const PowerSpectrum& spectrum)
{
    std::vector<float> inner(spectrum.begin() + 30, spectrum.end() - 30);
    const auto low = inner.begin() + static_cast<std::ptrdiff_t>(inner.size() / 5);
    std::nth_element(inner.begin(), low, inner.end());
    return *low;
}

//===================================================================================
//===================================================================================
// Level that a tenth of a spectrum lies above.
float highPart(const PowerSpectrum& spectrum)
{
    std::vector<float> all(spectrum.begin(), spectrum.end());
    const auto high = all.end() - static_cast<std::ptrdiff_t>(all.size() / 10);
    std::nth_element(all.begin(), high, all.end());
    return *high;
}

//===================================================================================
//===================================================================================
// Index in a spectrum of a frequency away from the tuned one; whole numbers are the middles
// of the bins.
float binOf(float offset_mhz)
{
    return static_cast<float>(kFftSize) * 0.5f + offset_mhz / kSweepRateMhz * kFftSize;
}

//===================================================================================
//===================================================================================
// Divides a band into steps.
std::vector<SweepStep> makeSteps(Band band)
{
    const BandInfo& info = bandInfo(band);
    std::vector<float> centers;
    if (band == Band::Ghz24)
    {
        centers = {2422.0f, 2447.0f, 2472.0f};
    }
    else
    {
        // The receiver is flat for 15 MHz on either side. With 15 MHz at the start of the
        // 5.8 GHz band there would be a step at 5835 MHz. That is one of the places where an
        // RTL8822E has a spur of its own, and its driver takes 70 ms instead of 5 to tune
        // there and away.
        const float first = info.from_mhz + (band == Band::Ghz58 ? 10.0f : 15.0f);
        for (float center = first; center + 15.0f <= info.to_mhz + 1.0f; center += 30.0f)
        {
            centers.push_back(center);
        }
        if (centers.back() + 15.0f < info.to_mhz)
        {
            centers.push_back(info.to_mhz - 10.0f);
        }
    }
    std::vector<SweepStep> steps;
    for (size_t n = 0; n < centers.size(); n++)
    {
        const float from = n == 0 ? info.from_mhz : (centers[n - 1] + centers[n]) * 0.5f;
        const float to = n + 1 == centers.size() ? info.to_mhz : (centers[n] + centers[n + 1]) * 0.5f;
        steps.push_back({centers[n], from, to, tuneChannel(centers[n] - 10.0f)});
    }
    return steps;
}

} // namespace

//===================================================================================
//===================================================================================
// Returns the steps of a pass over a band.
const std::vector<SweepStep>& sweepSteps(Band band)
{
    static const std::array<std::vector<SweepStep>, 3> s_steps = {
        makeSteps(Band::Ghz24), makeSteps(Band::Ghz52), makeSteps(Band::Ghz58)};
    return s_steps[static_cast<size_t>(band)];
}

//===================================================================================
//===================================================================================
// Returns the channel number closest to a frequency.
int tuneChannel(float mhz)
{
    if (mhz < 3000.0f)
    {
        return std::clamp(static_cast<int>(std::lround((mhz - 2407.0f) / 5.0f)), 1, 13);
    }
    return static_cast<int>(std::lround((mhz - 5000.0f) / 5.0f));
}

//===================================================================================
//===================================================================================
// Returns the frequency of a channel number.
float tunedMhz(int channel)
{
    return (channel <= 14 ? 2407.0f : 5000.0f) + 5.0f * static_cast<float>(channel);
}

//===================================================================================
//===================================================================================
// A 40 or 80 MHz wide signal covers several channels, and the beacons are on one of them. A
// signal cut off by the edge of the band has its middle elsewhere, so the closest channel on
// either side is tried at least, if it reaches into the signal: a sender farther away is
// another one. Empty when the signal is off all channels.
std::vector<int> packetChannels(const Signal& signal)
{
    constexpr size_t kMostChannels = 4;
    constexpr float kHalfChannelMhz = 10.0f;
    std::vector<int> channels;
    if (signal.mhz < 3000.0f)
    {
        for (int channel = 1; channel <= 13; channel++)
        {
            channels.push_back(channel);
        }
    }
    else
    {
        for (int channel = 36; channel <= 177; channel += channel == 64 ? 36 : channel == 144 ? 5 : 4)
        {
            channels.push_back(channel);
        }
    }
    const auto distance = [&signal](int channel)
    {
        return std::abs(tunedMhz(channel) - signal.mhz);
    };
    std::sort(channels.begin(),
              channels.end(),
              [&distance](int a, int b)
              {
                  return distance(a) < distance(b);
              });
    size_t count = 0;
    while (count < channels.size() && distance(channels[count]) <= signal.width_mhz * 0.5f - 7.0f)
    {
        count++;
    }
    if (signal.mhz < 3000.0f && signal.width_mhz <= 25.0f)
    {
        // The channels are 5 MHz apart here: only the closest one fits.
        count = 1;
    }
    else if (distance(channels[0]) > 3.0f)
    {
        count = std::max<size_t>(count, 2);
    }
    channels.resize(std::clamp<size_t>(count, 1, kMostChannels));
    while (!channels.empty() && distance(channels.back()) > signal.width_mhz * 0.5f + kHalfChannelMhz)
    {
        channels.pop_back();
    }
    return channels;
}

//===================================================================================
//===================================================================================
// Starts without knowing the noise.
SweepLevels::SweepLevels(Band band)
    : m_band(band),
      m_spectra(sweepSteps(band).size()),
      m_normal(sweepSteps(band).size()),
      m_low(sweepSteps(band).size()),
      m_repeated(sweepSteps(band).size(), false),
      m_since_lift(sweepSteps(band).size(), kOverloadPasses)
{
}

//===================================================================================
//===================================================================================
// Subtracts the shape of the receiver.
PowerSpectrum SweepLevels::Noise::withoutShape(const PowerSpectrum& spectrum) const
{
    PowerSpectrum flat;
    for (size_t bin = 0; bin < flat.size(); bin++)
    {
        flat[bin] = spectrum[bin] - shape[bin];
    }
    return flat;
}

//===================================================================================
//===================================================================================
// Returns the noise level in a spectrum.
float SweepLevels::Noise::floorOf(const PowerSpectrum& spectrum) const
{
    return lowPart(withoutShape(spectrum));
}

//===================================================================================
//===================================================================================
// Returns the noise level a step normally has.
float SweepLevels::Noise::usual(size_t index) const
{
    std::vector<float> all;
    for (const std::deque<float>& step : floors)
    {
        if (!step.empty())
        {
            all.push_back(median({step.begin(), step.end()}));
        }
    }
    if (all.empty())
    {
        return 0.0f;
    }
    const float band_floor = median(all);
    const std::deque<float>& own = floors[index];
    return own.empty() ? band_floor
                       : std::clamp(median({own.begin(), own.end()}), band_floor - kFloorSpreadDb, band_floor + kFloorSpreadDb);
}

//===================================================================================
//===================================================================================
// Takes a spectrum into the history. A lifted one says nothing about the shape.
void SweepLevels::Noise::learn(size_t index, const PowerSpectrum& spectrum, bool lifted)
{
    floors[index].push_back(floorOf(spectrum));
    if (floors[index].size() > kFloorHistory)
    {
        floors[index].pop_front();
    }
    if (lifted)
    {
        return;
    }
    const float low = lowPart(spectrum);
    std::deque<PowerSpectrum>& last = history[index];
    last.push_back(spectrum);
    for (float& level : last.back())
    {
        level -= low;
    }
    if (last.size() > kShapeHistory)
    {
        last.pop_front();
    }
    std::vector<float> levels(last.size());
    for (size_t bin = 0; bin < spectrum.size(); bin++)
    {
        std::transform(last.begin(),
                       last.end(),
                       levels.begin(),
                       [bin](const PowerSpectrum& capture)
                       {
                           return capture[bin];
                       });
        const auto quarter = levels.begin() + static_cast<std::ptrdiff_t>(levels.size() / 4);
        std::nth_element(levels.begin(), quarter, levels.end());
        quiet[index][bin] = *quarter;
    }
}

//===================================================================================
//===================================================================================
// A signal is in one or two steps, so the median over the steps leaves only the receiver.
//
// The three steps of the 2.4 GHz band are 25 MHz apart, just like the Wi-Fi channels 1, 6 and
// 11 that everybody uses: their signals are at the same place in every step and would be taken
// for the receiver. So the quietest step counts there, and in time the quiet moments between
// the packets.
void SweepLevels::Noise::updateShape()
{
    constexpr size_t kMinSteps = 3;
    constexpr size_t kFewSteps = 5;
    std::vector<size_t> known;
    for (size_t step = 0; step < history.size(); step++)
    {
        if (!history[step].empty())
        {
            known.push_back(step);
        }
    }
    if (known.size() < kMinSteps)
    {
        return;
    }
    PowerSpectrum next;
    for (size_t bin = 0; bin < next.size(); bin++)
    {
        std::vector<float> values;
        for (const size_t step : known)
        {
            values.push_back(quiet[step][bin]);
        }
        next[bin] = history.size() <= kFewSteps ? *std::min_element(values.begin(), values.end()) : median(std::move(values));
    }
    // The noise levels in the history were measured with the old shape.
    const float change = lowPart(next) - lowPart(shape);
    for (std::deque<float>& step : floors)
    {
        for (float& floor : step)
        {
            floor -= change;
        }
    }
    shape = next;
}

//===================================================================================
//===================================================================================
// Signals fill some steps, an overload shows up everywhere sooner or later. The few steps of
// the 2.4 GHz band are all busy anyway: taking that for an overload hid the upper half of the
// band, Bluetooth and Wi-Fi included.
bool SweepLevels::overloaded() const
{
    constexpr size_t kMinSteps = 6;
    if (m_since_lift.size() < kMinSteps)
    {
        return false;
    }
    const auto lifted = std::count_if(m_since_lift.begin(),
                                      m_since_lift.end(),
                                      [](int passes)
                                      {
                                          return passes < kOverloadPasses;
                                      });
    return static_cast<size_t>(lifted) * 2 >= m_since_lift.size();
}

//===================================================================================
//===================================================================================
// Stores the spectrum of one step and its noise.
bool SweepLevels::addStep(size_t index, const PowerSpectrum& spectrum)
{
    m_spectra[index] = spectrum;
    m_repeated[index] = false;
    const bool known = m_normal.floors[index].size() >= kMinFloors;
    const bool lifted = known && m_normal.floorOf(spectrum) > m_normal.usual(index) + kLiftDb;
    m_since_lift[index] = lifted ? 0 : std::min(m_since_lift[index] + 1, kOverloadPasses);
    // Some overloads are so steep that they lift only one side of a step. A real signal of this
    // level is also visible with the low gain.
    const bool strong = known && highPart(m_normal.withoutShape(spectrum)) > m_normal.usual(index) + kStrongDb;
    m_normal.learn(index, spectrum, lifted);
    return (lifted || strong) && overloaded();
}

//===================================================================================
//===================================================================================
// Replaces the spectrum of a step if the new one is stronger or the first with the low gain.
void SweepLevels::repeatStep(size_t index, const PowerSpectrum& spectrum)
{
    if (!m_repeated[index] || highPart(spectrum) > highPart(m_spectra[index]))
    {
        m_spectra[index] = spectrum;
    }
    m_repeated[index] = true;
    const bool known = !m_low.floors[index].empty();
    m_low.learn(index, spectrum, known && m_low.floorOf(spectrum) > m_low.usual(index) + kLiftDb);
}

//===================================================================================
//===================================================================================
// Subtracts the noise and converts the bins of the steps to columns.
std::vector<float> SweepLevels::finish()
{
    m_normal.updateShape();
    m_low.updateShape();
    std::vector<float> floors(m_spectra.size(), 0.0f);
    std::vector<PowerSpectrum> flat = m_spectra;
    for (size_t step = 0; step < m_spectra.size(); step++)
    {
        const Noise& noise = m_repeated[step] ? m_low : m_normal;
        if (noise.floors[step].empty())
        {
            continue;
        }
        const float current = noise.floorOf(m_spectra[step]);
        const float usual = noise.usual(step);
        floors[step] = current < usual - kGainDropDb ? current : usual;
        flat[step] = noise.withoutShape(m_spectra[step]);
    }

    const BandInfo& info = bandInfo(m_band);
    const std::vector<SweepStep>& steps = sweepSteps(m_band);
    const float column_mhz = (info.to_mhz - info.from_mhz) / kColumns;
    std::vector<float> levels(kColumns, 0.0f);
    size_t index = 0;
    for (int column = 0; column < kColumns; column++)
    {
        const float mhz = info.from_mhz + column_mhz * (static_cast<float>(column) + 0.5f);
        while (index + 1 < steps.size() && mhz >= steps[index].to_mhz)
        {
            index++;
        }
        if (m_normal.floors[index].empty())
        {
            continue;
        }

        // Mean of the bins inside the column, or a point between two bins when the columns
        // are finer.
        const PowerSpectrum& spectrum = flat[index];
        const float offset = mhz - steps[index].center_mhz;
        const int first = static_cast<int>(std::ceil(binOf(offset - column_mhz * 0.5f)));
        const int last = static_cast<int>(std::floor(binOf(offset + column_mhz * 0.5f)));
        float level = 0.0f;
        if (last > first)
        {
            int count = 0;
            for (int bin = std::max(first, 0); bin <= std::min(last, kFftSize - 1); bin++, count++)
            {
                level += spectrum[static_cast<size_t>(bin)];
            }
            level /= static_cast<float>(std::max(count, 1));
        }
        else
        {
            const float place = std::clamp(binOf(offset), 0.0f, static_cast<float>(kFftSize) - 1.001f);
            const size_t bin = static_cast<size_t>(place);
            const float part = place - static_cast<float>(bin);
            level = spectrum[bin] * (1.0f - part) + spectrum[bin + 1] * part;
        }
        levels[static_cast<size_t>(column)] = level - floors[index];
    }
    return levels;
}

} // namespace gs::spectrum
