#include "gs_spectrum_dsp.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>

namespace gs::spectrum
{
namespace
{

constexpr float kPi = 3.14159265f;
// The receiver's DC offset fills these bins around the tuned frequency.
constexpr int kDcHalfBins = 3;
// Measured on Avatar with linked goggles: subcarriers 10.9375 kHz apart.
constexpr float kAvatarSymbolUs = 91.43f;
constexpr float kAvatarSymbolToleranceUs = 0.08f;
// Shifts compared with it. Those close by are left out, the peak has slopes.
constexpr float kAvatarNearUs = 0.7f;
constexpr float kAvatarFarUs = 6.5f;
// Averages of four captures of Avatar had at least 0.077 and 1.6 times the other shifts.
// Analog video can reach 0.13, but less than at the other shifts. Noise has 0.01.
constexpr float kMinAvatarStrength = 0.04f;
constexpr float kMinAvatarContrast = 1.5f;
constexpr int kMinAvatarCaptures = 4;

//===================================================================================
//===================================================================================
// Window and twiddle factors of the FFT, computed once.
struct FftTables
{
    std::array<float, kFftSize> window;
    std::array<std::complex<float>, kFftSize / 2> twiddle;
    std::array<uint16_t, kFftSize> reversed;

    FftTables()
    {
        int bits = 0;
        while ((1 << bits) < kFftSize)
        {
            bits++;
        }
        for (int n = 0; n < kFftSize; n++)
        {
            window[n] = 0.5f - 0.5f * std::cos(2.0f * kPi * static_cast<float>(n) / kFftSize);
            int value = 0;
            for (int bit = 0; bit < bits; bit++)
            {
                value |= ((n >> bit) & 1) << (bits - 1 - bit);
            }
            reversed[n] = static_cast<uint16_t>(value);
        }
        for (int n = 0; n < kFftSize / 2; n++)
        {
            twiddle[n] = std::polar(1.0f, -2.0f * kPi * static_cast<float>(n) / kFftSize);
        }
    }
};

//===================================================================================
//===================================================================================
// In-place radix-2 FFT of samples stored in bit-reversed order.
void transform(std::array<std::complex<float>, kFftSize>& data, const FftTables& tables)
{
    for (int half = 1; half < kFftSize; half *= 2)
    {
        const int step = kFftSize / (2 * half);
        for (int start = 0; start < kFftSize; start += 2 * half)
        {
            for (int n = 0; n < half; n++)
            {
                const std::complex<float> w = tables.twiddle[n * step];
                const std::complex<float> b = data[start + n + half];
                const std::complex<float> odd(b.real() * w.real() - b.imag() * w.imag(),
                                              b.real() * w.imag() + b.imag() * w.real());
                data[start + n + half] = data[start + n] - odd;
                data[start + n] += odd;
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Highest similarity of the signal with itself shifted by from..to samples, -1..1; lag receives
// the shift. The signal must have no offset, energy is its mean square.
float bestSimilarity(const std::vector<float>& signal, float energy, int from, int to, int& lag)
{
    // Energy of the two parts compared: all but the last and all but the first samples.
    const double whole = static_cast<double>(energy) * static_cast<double>(signal.size());
    double front = whole;
    double back = whole;
    for (int n = 0; n < from; n++)
    {
        front -= signal[signal.size() - 1 - static_cast<size_t>(n)] * signal[signal.size() - 1 - static_cast<size_t>(n)];
        back -= signal[static_cast<size_t>(n)] * signal[static_cast<size_t>(n)];
    }
    float best = -1.0f;
    for (int shift = from; shift <= to; shift++)
    {
        const size_t count = signal.size() - static_cast<size_t>(shift);
        float sum = 0.0f;
        for (size_t n = 0; n < count; n++)
        {
            sum += signal[n] * signal[n + shift];
        }
        const double both = front * back;
        const float value = both > 0.0 ? static_cast<float>(sum / std::sqrt(both)) : 0.0f;
        if (value > best)
        {
            best = value;
            lag = shift;
        }
        front -= signal[count - 1] * signal[count - 1];
        back -= signal[static_cast<size_t>(shift)] * signal[static_cast<size_t>(shift)];
    }
    return best;
}

//===================================================================================
//===================================================================================
// Marks samples in samples[begin, end) that stand out alone.
//
// With a strong transmitter just outside of the range received, an RTL8812EU gives wrong values
// for a few percent of the samples, each one alone and up to 20 times too high. Such a spike
// has all frequencies in it: analog video at 5825 MHz lifted the noise from 5785 to 5815 MHz by
// 12 dB, which looked like digital video there. A real signal in this range lasts for more than
// a sample, and noise never gets that far from its middle value.
void findSpikes(const std::vector<IqSample>& samples, size_t begin, size_t end, std::vector<bool>& spikes)
{
    constexpr size_t kAround = 9;
    constexpr int kTimesAmplitude = 5;
    spikes.assign(end - begin, false);
    if (end - begin < kAround)
    {
        return;
    }
    const auto power = [&](size_t n)
    {
        const int i = samples[n].i;
        const int q = samples[n].q;
        return i * i + q * q;
    };
    for (size_t n = begin; n < end; n++)
    {
        const size_t first = std::clamp(n, begin + kAround / 2, end - 1 - kAround / 2) - kAround / 2;
        std::array<int, kAround> around;
        for (size_t place = 0; place < kAround; place++)
        {
            around[place] = power(first + place);
        }
        std::nth_element(around.begin(), around.begin() + kAround / 2, around.end());
        spikes[n - begin] = power(n) > kTimesAmplitude * kTimesAmplitude * std::max(around[kAround / 2], 1);
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Averages the power of half-overlapping windows. Spikes count as zero.
PowerSpectrum measurePower(const std::vector<IqSample>& samples, size_t piece)
{
    static const FftTables s_tables;
    if (piece == 0)
    {
        piece = samples.size();
    }
    std::array<float, kFftSize> sum = {};
    int windows = 0;
    std::array<std::complex<float>, kFftSize> data;
    std::vector<bool> spikes;
    for (size_t begin = 0; begin + kFftSize <= samples.size(); begin += piece)
    {
        const size_t end = std::min(begin + piece, samples.size());
        findSpikes(samples, begin, end, spikes);
        for (size_t start = begin; start + kFftSize <= end; start += kFftSize / 2)
        {
            for (int n = 0; n < kFftSize; n++)
            {
                const IqSample sample = spikes[start + n - begin] ? IqSample{} : samples[start + n];
                data[s_tables.reversed[n]] = {static_cast<float>(sample.i) * s_tables.window[n],
                                              static_cast<float>(sample.q) * s_tables.window[n]};
            }
            transform(data, s_tables);
            for (int n = 0; n < kFftSize; n++)
            {
                sum[(n + kFftSize / 2) % kFftSize] += std::norm(data[n]);
            }
            windows++;
        }
    }

    PowerSpectrum spectrum;
    const float scale = 1.0f / (static_cast<float>(std::max(windows, 1)) * kFftSize * kFftSize);
    for (int n = 0; n < kFftSize; n++)
    {
        spectrum[n] = 10.0f * std::log10(sum[n] * scale + 1e-6f);
    }
    constexpr int kMiddle = kFftSize / 2;
    const float left = spectrum[kMiddle - kDcHalfBins - 1];
    const float right = spectrum[kMiddle + kDcHalfBins + 1];
    for (int n = -kDcHalfBins; n <= kDcHalfBins; n++)
    {
        const float part = static_cast<float>(n + kDcHalfBins + 1) / static_cast<float>(2 * kDcHalfBins + 2);
        spectrum[kMiddle + n] = left + (right - left) * part;
    }
    return spectrum;
}

//===================================================================================
//===================================================================================
// Turns the phase step between neighboring samples into a frequency. The short smoothing
// keeps the video and removes most of the FM noise.
std::vector<float> demodulateFm(const std::vector<IqSample>& samples, float rate_mhz)
{
    constexpr std::array<float, 7> kSmooth = {0.0366f, 0.1250f, 0.2134f, 0.2500f, 0.2134f, 0.1250f, 0.0366f};
    constexpr int kHalf = static_cast<int>(kSmooth.size()) / 2;
    if (samples.size() < 2)
    {
        return {};
    }
    const int count = static_cast<int>(samples.size()) - 1;
    const float scale = rate_mhz / (2.0f * kPi);
    std::vector<float> raw(count);
    for (int n = 0; n < count; n++)
    {
        const float i0 = samples[n].i;
        const float q0 = samples[n].q;
        const float i1 = samples[n + 1].i;
        const float q1 = samples[n + 1].q;
        raw[n] = std::atan2(q1 * i0 - i1 * q0, i1 * i0 + q1 * q0) * scale;
    }
    std::vector<float> smooth(count);
    for (int n = 0; n < count; n++)
    {
        float sum = 0.0f;
        for (int k = -kHalf; k <= kHalf; k++)
        {
            sum += raw[std::clamp(n + k, 0, count - 1)] * kSmooth[k + kHalf];
        }
        smooth[n] = sum;
    }
    return smooth;
}

//===================================================================================
//===================================================================================
// Neighboring lines of a TV picture look alike, so the signal resembles itself one line
// later. Five lines later PAL (64.0 us) and NTSC (63.56 us) are 2.2 us apart, enough to tell
// them from each other.
AnalogVideo detectAnalogVideo(const std::vector<float>& demodulated, float rate_mhz)
{
    AnalogVideo result;
    if (static_cast<float>(demodulated.size()) < 400.0f * rate_mhz)
    {
        return result;
    }
    std::vector<float> signal = demodulated;
    float mean = 0.0f;
    for (const float value : signal)
    {
        mean += value;
    }
    mean /= static_cast<float>(signal.size());
    float energy = 0.0f;
    for (float& value : signal)
    {
        value -= mean;
        energy += value * value;
    }
    energy /= static_cast<float>(signal.size());
    if (energy <= 0.0f)
    {
        return result;
    }

    const auto samples = [rate_mhz](float us)
    {
        return static_cast<int>(std::lround(us * rate_mhz));
    };
    int lag = 0;
    result.strength = bestSimilarity(signal, energy, samples(63.3f), samples(64.25f), lag);
    // A signal that resembles itself at any shift has no line rhythm.
    int other_lag = 0;
    const float other = std::max(bestSimilarity(signal, energy, samples(40.0f), samples(40.5f), other_lag),
                                 bestSimilarity(signal, energy, samples(24.0f), samples(24.5f), other_lag));
    if (result.strength < 0.45f || result.strength < other + 0.2f)
    {
        return result;
    }
    result.found = true;
    bestSimilarity(signal, energy, samples(317.0f), samples(321.0f), lag);
    result.pal = static_cast<float>(lag) / (5.0f * rate_mhz) > 63.78f;

    const size_t low = signal.size() / 200;
    std::nth_element(signal.begin(), signal.begin() + low, signal.end());
    const float bottom = signal[low];
    const size_t high = signal.size() - 1 - low;
    std::nth_element(signal.begin(), signal.begin() + high, signal.end());
    result.center_mhz = mean + 0.5f * (bottom + signal[high]);
    return result;
}

//===================================================================================
//===================================================================================
// Adds the similarities of one capture.
void AvatarRhythm::add(const std::vector<IqSample>& samples, float rate_mhz)
{
    if (static_cast<float>(samples.size()) < 400.0f * rate_mhz)
    {
        return;
    }
    std::complex<float> mean;
    for (const IqSample& sample : samples)
    {
        mean += std::complex<float>(sample.i, sample.q);
    }
    mean /= static_cast<float>(samples.size());
    std::vector<std::complex<float>> signal(samples.size());
    // Energy of the samples before each one.
    std::vector<double> energy(samples.size() + 1, 0.0);
    for (size_t n = 0; n < samples.size(); n++)
    {
        signal[n] = std::complex<float>(samples[n].i, samples[n].q) - mean;
        energy[n + 1] = energy[n] + std::norm(signal[n]);
    }

    const auto similarity = [&](size_t shift)
    {
        const size_t count = signal.size() - shift;
        float re = 0.0f;
        float im = 0.0f;
        for (size_t n = 0; n < count; n++)
        {
            const std::complex<float> a = signal[n];
            const std::complex<float> b = signal[n + shift];
            re += a.real() * b.real() + a.imag() * b.imag();
            im += a.imag() * b.real() - a.real() * b.imag();
        }
        const double both = energy[count] * (energy[signal.size()] - energy[shift]);
        return both > 0.0 ? static_cast<float>((static_cast<double>(re) * re + static_cast<double>(im) * im) / both) : 0.0f;
    };
    const auto addShifts = [&](std::vector<float>& sums, float from_us, float to_us, size_t at)
    {
        const size_t from = static_cast<size_t>(std::ceil(from_us * rate_mhz));
        const size_t to = static_cast<size_t>(to_us * rate_mhz);
        sums.resize(std::max(sums.size(), at + to - from + 1), 0.0f);
        for (size_t shift = from; shift <= to; shift++)
        {
            sums[at + shift - from] += similarity(shift);
        }
        return at + to - from + 1;
    };
    addShifts(m_at_symbol, kAvatarSymbolUs - kAvatarSymbolToleranceUs, kAvatarSymbolUs + kAvatarSymbolToleranceUs, 0);
    const size_t below = addShifts(m_beside, kAvatarSymbolUs - kAvatarFarUs, kAvatarSymbolUs - kAvatarNearUs, 0);
    addShifts(m_beside, kAvatarSymbolUs + kAvatarNearUs, kAvatarSymbolUs + kAvatarFarUs, below);
    m_count++;
}

//===================================================================================
//===================================================================================
// Returns the similarity at the symbol length.
float AvatarRhythm::strength() const
{
    return m_count == 0 ? 0.0f : std::sqrt(*std::max_element(m_at_symbol.begin(), m_at_symbol.end()) / static_cast<float>(m_count));
}

//===================================================================================
//===================================================================================
// Returns the highest similarity at the shifts around it.
float AvatarRhythm::other() const
{
    return m_count == 0 ? 0.0f : std::sqrt(*std::max_element(m_beside.begin(), m_beside.end()) / static_cast<float>(m_count));
}

//===================================================================================
//===================================================================================
// Whether the captures so far are Avatar for sure.
bool AvatarRhythm::found() const
{
    return m_count >= kMinAvatarCaptures && strength() >= kMinAvatarStrength &&
           strength() >= kMinAvatarContrast * other();
}

} // namespace gs::spectrum
