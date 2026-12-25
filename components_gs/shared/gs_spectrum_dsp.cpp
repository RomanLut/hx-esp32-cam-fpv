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
// Timing of the symbols of a digital video system.
struct Rhythm
{
    DigitalSystem system;
    // Without the copy in front.
    float symbol_us;
    float copy_us;
    // From one symbol to the next, on average: DJI makes every 7th or 14th copy longer, as LTE does.
    float period_us;
    float min_strength;
};

// DJI: published measurements of O2 to O4 drones, checked with recordings of an Air 2S, an Air 3S
// and a Mini 5 Pro. HDZero: 1024 samples and a copy of 32, at 27 or 17 MS/s; not checked with a
// real one. Noise reaches 0.09 with DJI's timing and 0.15 with HDZero's, whose copies are shorter.
constexpr std::array<Rhythm, SymbolRhythm::kRhythms> kRhythmTable = {{
    {DigitalSystem::Dji, 1000.0f / 15.0f, 4.69f, 500.0f / 7.0f, 0.25f},
    {DigitalSystem::Dji, 1000.0f / 30.0f, 2.34f, 500.0f / 14.0f, 0.25f},
    {DigitalSystem::HdZero, 1024.0f / 27.0f, 32.0f / 27.0f, 1056.0f / 27.0f, 0.3f},
    {DigitalSystem::HdZero, 1024.0f / 17.0f, 32.0f / 17.0f, 1056.0f / 17.0f, 0.3f},
}};
// A carrier without modulation and analog video of an even area resemble themselves at every
// shift, OFDM only at the symbol length.
constexpr std::array<float, 6> kBesideUs = {-3.7f, -2.3f, -1.1f, 1.3f, 2.1f, 3.9f};
constexpr float kMinRhythmContrast = 1.8f;
constexpr int kMinRhythmCaptures = 4;
// Part of the copy that is compared: echoes and the averaged period blur its ends.
constexpr float kCopyPart = 0.8f;

//===================================================================================
//===================================================================================
// Similarity of the signal with itself `shift` samples later in the best place of the symbol,
// 0..1, with all symbols of the capture laid over each other.
float foldedSimilarity(const std::vector<std::complex<float>>& signal, size_t shift, float period, size_t window)
{
    const size_t bins = static_cast<size_t>(period);
    std::vector<float> re(bins, 0.0f);
    std::vector<float> im(bins, 0.0f);
    std::vector<float> power(bins, 0.0f);
    const size_t count = signal.size() - shift;
    for (int symbol = 0;; symbol++)
    {
        const size_t start = static_cast<size_t>(std::lround(static_cast<float>(symbol) * period));
        if (start >= count)
        {
            break;
        }
        const std::complex<float>* first = signal.data() + start;
        const std::complex<float>* second = first + shift;
        const size_t length = std::min(bins, count - start);
        for (size_t n = 0; n < length; n++)
        {
            const std::complex<float> a = first[n];
            const std::complex<float> b = second[n];
            re[n] += a.real() * b.real() + a.imag() * b.imag();
            im[n] += a.real() * b.imag() - a.imag() * b.real();
            power[n] += 0.5f * (a.real() * a.real() + a.imag() * a.imag() + b.real() * b.real() + b.imag() * b.imag());
        }
    }
    float best = 0.0f;
    std::complex<double> sum;
    double sum_power = 0.0;
    for (size_t n = 0; n < bins + window; n++)
    {
        sum += std::complex<double>(re[n % bins], im[n % bins]);
        sum_power += power[n % bins];
        if (n >= window)
        {
            sum -= std::complex<double>(re[n - window], im[n - window]);
            sum_power -= power[n - window];
        }
        if (n + 1 >= window && sum_power > 0.0)
        {
            best = std::max(best, static_cast<float>(std::abs(sum) / sum_power));
        }
    }
    return std::min(best, 1.0f);
}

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
// Real and imaginary parts apart, which the compiler can make vector instructions of.
struct FftData
{
    std::array<float, kFftSize> re;
    std::array<float, kFftSize> im;
};

//===================================================================================
//===================================================================================
// In-place radix-2 FFT of samples stored in bit-reversed order.
void transform(FftData& data, const FftTables& tables)
{
    std::array<float, kFftSize / 2> w_re;
    std::array<float, kFftSize / 2> w_im;
    for (int half = 1; half < kFftSize; half *= 2)
    {
        const int step = kFftSize / (2 * half);
        for (int n = 0; n < half; n++)
        {
            w_re[n] = tables.twiddle[n * step].real();
            w_im[n] = tables.twiddle[n * step].imag();
        }
        for (int start = 0; start < kFftSize; start += 2 * half)
        {
            float* __restrict a_re = data.re.data() + start;
            float* __restrict a_im = data.im.data() + start;
            float* __restrict b_re = a_re + half;
            float* __restrict b_im = a_im + half;
            for (int n = 0; n < half; n++)
            {
                const float odd_re = b_re[n] * w_re[n] - b_im[n] * w_im[n];
                const float odd_im = b_re[n] * w_im[n] + b_im[n] * w_re[n];
                b_re[n] = a_re[n] - odd_re;
                b_im[n] = a_im[n] - odd_im;
                a_re[n] += odd_re;
                a_im[n] += odd_im;
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Angles of the vectors, times a scale: std::atan2() to 0.00002, without a branch, so that the compiler can make vector
// instructions of it. On the Raspberry Pi 4 it takes a fraction of the time.
void scaledAngles(const float* __restrict x, const float* __restrict y, float scale, float* __restrict out, int count)
{
    for (int n = 0; n < count; n++)
    {
        const float ax = std::fabs(x[n]);
        const float ay = std::fabs(y[n]);
        const float t = std::min(ax, ay) / (std::max(ax, ay) + 1e-9f);
        const float s = t * t;
        float angle = t * (0.99997726f + s * (-0.33262347f + s * (0.19354346f + s * (-0.11643287f + s * (0.05265332f - s * 0.01172120f)))));
        angle = ay > ax ? 0.5f * kPi - angle : angle;
        angle = x[n] < 0.0f ? kPi - angle : angle;
        out[n] = scale * (y[n] < 0.0f ? -angle : angle);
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
void findSpikes(const std::vector<IqSample>& samples, size_t begin, size_t end, std::vector<uint8_t>& spikes)
{
    constexpr size_t kAround = 9;
    constexpr int kTimesAmplitude = 5;
    const size_t count = end - begin;
    spikes.assign(count, 0);
    if (count < kAround)
    {
        return;
    }
    std::vector<int> power(count);
    for (size_t n = 0; n < count; n++)
    {
        const int i = samples[begin + n].i;
        const int q = samples[begin + n].q;
        power[n] = i * i + q * q;
    }
    // The middle value of the nine samples around each: these exchanges sort them so far that it is the fifth. All
    // samples of a block go through the same ones, so that the compiler can make vector instructions of it.
    constexpr std::array<std::array<uint8_t, 2>, 19> kExchanges = {{{1, 2}, {4, 5}, {7, 8}, {0, 1}, {3, 4}, {6, 7}, {1, 2}, {4, 5}, {7, 8}, {0, 3},
                                                                    {5, 8}, {4, 7}, {3, 6}, {1, 4}, {2, 5}, {4, 7}, {4, 2}, {6, 4}, {4, 2}}};
    constexpr size_t kBlock = 64;
    std::array<std::array<int, kBlock>, kAround> around = {};
    const size_t places = count - kAround + 1;
    for (size_t first = 0; first < places; first += kBlock)
    {
        const size_t block = std::min(kBlock, places - first);
        for (size_t place = 0; place < kAround; place++)
        {
            std::copy_n(power.data() + first + place, block, around[place].data());
        }
        for (const auto& [lower, higher] : kExchanges)
        {
            int* __restrict a = around[lower].data();
            int* __restrict b = around[higher].data();
            for (size_t n = 0; n < kBlock; n++)
            {
                const int low = std::min(a[n], b[n]);
                b[n] = std::max(a[n], b[n]);
                a[n] = low;
            }
        }
        const int* middle = around[kAround / 2].data();
        for (size_t n = 0; n < block; n++)
        {
            const int limit = kTimesAmplitude * kTimesAmplitude * std::max(middle[n], 1);
            // The first and the last samples share the middle value of those at the ends.
            const size_t from = first + n == 0 ? 0 : first + n + kAround / 2;
            const size_t to = first + n == places - 1 ? count : first + n + kAround / 2 + 1;
            for (size_t k = from; k < to; k++)
            {
                spikes[k] = power[k] > limit ? 1 : 0;
            }
        }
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
    FftData data;
    std::vector<uint8_t> spikes;
    for (size_t begin = 0; begin + kFftSize <= samples.size(); begin += piece)
    {
        const size_t end = std::min(begin + piece, samples.size());
        findSpikes(samples, begin, end, spikes);
        for (size_t start = begin; start + kFftSize <= end; start += kFftSize / 2)
        {
            for (int n = 0; n < kFftSize; n++)
            {
                const IqSample sample = spikes[start + n - begin] != 0 ? IqSample{} : samples[start + n];
                data.re[s_tables.reversed[n]] = static_cast<float>(sample.i) * s_tables.window[n];
                data.im[s_tables.reversed[n]] = static_cast<float>(sample.q) * s_tables.window[n];
            }
            transform(data, s_tables);
            for (int n = 0; n < kFftSize; n++)
            {
                sum[(n + kFftSize / 2) % kFftSize] += data.re[n] * data.re[n] + data.im[n] * data.im[n];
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
std::vector<float> demodulateFm(const std::vector<IqSample>& samples, float rate_mhz, std::vector<float>* unsmoothed)
{
    constexpr std::array<float, 7> kSmooth = {0.0366f, 0.1250f, 0.2134f, 0.2500f, 0.2134f, 0.1250f, 0.0366f};
    constexpr int kHalf = static_cast<int>(kSmooth.size()) / 2;
    if (samples.size() < 2)
    {
        if (unsmoothed != nullptr)
        {
            unsmoothed->clear();
        }
        return {};
    }
    const int count = static_cast<int>(samples.size()) - 1;
    const float scale = rate_mhz / (2.0f * kPi);
    // Real and imaginary part of each sample times the conjugate of the one before.
    std::vector<float> along(count);
    std::vector<float> across(count);
    for (int n = 0; n < count; n++)
    {
        const float i0 = samples[n].i;
        const float q0 = samples[n].q;
        const float i1 = samples[n + 1].i;
        const float q1 = samples[n + 1].q;
        along[n] = i1 * i0 + q1 * q0;
        across[n] = q1 * i0 - i1 * q0;
    }
    std::vector<float> raw(count);
    scaledAngles(along.data(), across.data(), scale, raw.data(), count);
    // The ends go on with their last value.
    std::vector<float> longer(count + 2 * kHalf);
    std::fill_n(longer.begin(), kHalf, raw.front());
    std::copy(raw.begin(), raw.end(), longer.begin() + kHalf);
    std::fill_n(longer.end() - kHalf, kHalf, raw.back());
    std::vector<float> smooth(count);
    const float* __restrict from = longer.data();
    float* __restrict to = smooth.data();
    static_assert(kSmooth.size() == 7);
    for (int n = 0; n < count; n++)
    {
        to[n] = kSmooth[0] * (from[n] + from[n + 6]) + kSmooth[1] * (from[n + 1] + from[n + 5]) + kSmooth[2] * (from[n + 2] + from[n + 4]) + kSmooth[3] * from[n + 3];
    }
    if (unsmoothed != nullptr)
    {
        *unsmoothed = std::move(raw);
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

//===================================================================================
//===================================================================================
// Adds the similarities of one capture.
void SymbolRhythm::add(const std::vector<IqSample>& samples, float rate_mhz)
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
    std::transform(samples.begin(),
                   samples.end(),
                   signal.begin(),
                   [mean](const IqSample& sample)
                   {
                       return std::complex<float>(sample.i, sample.q) - mean;
                   });
    for (size_t r = 0; r < kRhythms; r++)
    {
        const Rhythm& rhythm = kRhythmTable[r];
        const float period = rhythm.period_us * rate_mhz;
        const size_t window = static_cast<size_t>(rhythm.copy_us * rate_mhz * kCopyPart);
        // The symbol length lies between two samples: the closer one resembles more.
        const size_t shift = static_cast<size_t>(rhythm.symbol_us * rate_mhz);
        const float similarity = std::max(foldedSimilarity(signal, shift, period, window),
                                          foldedSimilarity(signal, shift + 1, period, window));
        m_at_symbol[r] += similarity * similarity;
        for (size_t n = 0; n < kShiftsBeside; n++)
        {
            const size_t beside = static_cast<size_t>((rhythm.symbol_us + kBesideUs[n]) * rate_mhz);
            const float value = foldedSimilarity(signal, beside, period, window);
            m_beside[r][n] += value * value;
        }
    }
    m_count++;
}

//===================================================================================
//===================================================================================
// Returns the similarity at one of the symbol lengths.
float SymbolRhythm::strength(size_t rhythm) const
{
    return m_count == 0 ? 0.0f : std::sqrt(m_at_symbol[rhythm] / static_cast<float>(m_count));
}

//===================================================================================
//===================================================================================
// Returns the highest similarity at the shifts around it.
float SymbolRhythm::other(size_t rhythm) const
{
    const std::array<float, kShiftsBeside>& beside = m_beside[rhythm];
    return m_count == 0 ? 0.0f
                        : std::sqrt(*std::max_element(beside.begin(), beside.end()) / static_cast<float>(m_count));
}

//===================================================================================
//===================================================================================
// Returns the system whose symbol length stands out most, if any does clearly.
DigitalSystem SymbolRhythm::system() const
{
    DigitalSystem result = DigitalSystem::None;
    float best = 0.0f;
    for (size_t r = 0; r < kRhythms && m_count >= kMinRhythmCaptures; r++)
    {
        if (strength(r) >= kRhythmTable[r].min_strength && strength(r) >= kMinRhythmContrast * other(r) &&
            strength(r) > best)
        {
            best = strength(r);
            result = kRhythmTable[r].system;
        }
    }
    return result;
}

} // namespace gs::spectrum
