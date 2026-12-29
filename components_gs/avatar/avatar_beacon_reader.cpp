#include "avatar_beacon_reader.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "avatar_vector.h"

namespace gs::avatar
{

namespace
{

constexpr double kInputRate = 20e6;
constexpr size_t kSymbol = kBeaconFft + kBeaconPrefix;

// 20 MS/s to 5.6 MS/s: each output sample is 25/7 input samples after the one before.
constexpr size_t kUp = 7;
constexpr size_t kDown = 25;
constexpr size_t kTaps = 80;

// So much earlier than its symbol a spectrum starts, still in the prefix.
constexpr size_t kEarly = 16;

//===================================================================================
//===================================================================================
// Place of a carrier in a spectrum that is moved up by `shift` carriers.
size_t binOf(size_t carrier, int shift)
{
    const int half = static_cast<int>(kBeaconCarriers / 2);
    const int number = static_cast<int>(carrier) - half + (static_cast<int>(carrier) >= half ? 1 : 0);
    return static_cast<size_t>(number + shift + static_cast<int>(kBeaconFft / 2));
}

} // namespace

//===================================================================================
//===================================================================================
// The two IDs are at the same place in all of them.
std::optional<BeaconIds> beaconIds(const BeaconMessage& message)
{
    const auto idAt = [&message](size_t at)
    {
        uint32_t id = 0;
        for (size_t n = 0; n < 4; n++)
        {
            id = id << 8 | message[at + n];
        }
        return id;
    };
    constexpr uint8_t kLeastLength = 22;
    constexpr uint8_t kMostLength = 33;
    constexpr uint32_t kAny = 0xffffffff;
    BeaconIds ids;
    ids.goggles = idAt(17);
    if (message[2] < kLeastLength || message[2] > kMostLength || ids.goggles == 0 || ids.goggles == kAny)
    {
        return {};
    }
    constexpr uint8_t kConnected = 3;
    const uint32_t vtx = idAt(21);
    if (message[3] >> 6 == kConnected && vtx != 0 && vtx != kAny)
    {
        ids.vtx = vtx;
    }
    return ids;
}

//===================================================================================
//===================================================================================
BeaconReader::BeaconReader(double offset_hz) : m_offset_hz(offset_hz), m_taps(kUp * kTaps)
{
    // Between the beacon's edge at 2.4 MHz and what would fold onto it from 3.2 MHz on.
    constexpr double kCutoff = 2.8e6 / kInputRate;
    for (size_t phase = 0; phase < kUp; phase++)
    {
        for (size_t n = 0; n < kTaps; n++)
        {
            const double x = static_cast<double>(n) - (kTaps / 2 - 1) - static_cast<double>(phase) / kUp;
            const double window = 0.5 + 0.5 * std::cos(std::numbers::pi * std::min(1.0, std::abs(x) / (kTaps / 2)));
            const double angle = 2.0 * std::numbers::pi * kCutoff * x;
            m_taps[phase * kTaps + n] = static_cast<float>(2.0 * kCutoff * window * (std::abs(angle) < 1e-9 ? 1.0 : std::sin(angle) / angle));
        }
    }
}

//===================================================================================
//===================================================================================
// Takes the samples apart, moves the beacon's centre to 0 and changes the rate.
void BeaconReader::resample(const uint64_t* samples, size_t count)
{
    // Silence around the recording saves asking for its ends.
    constexpr size_t kMargin = kTaps;
    for (Signal& input : m_input)
    {
        input.re.assign(count + 2 * kMargin, 0.0f);
        input.im.assign(count + 2 * kMargin, 0.0f);
    }
    // The turns are started anew every so many samples, or the errors would add up.
    constexpr size_t kRun = 256;
    const double angle = -2.0 * std::numbers::pi * m_offset_hz / kInputRate;
    const Four step_re = all(static_cast<float>(std::cos(4.0 * angle)));
    const Four step_im = all(static_cast<float>(std::sin(4.0 * angle)));
    for (size_t run = 0; run + 4 <= count; run += kRun)
    {
        Four turn_re;
        Four turn_im;
        for (size_t lane = 0; lane < 4; lane++)
        {
            turn_re[lane] = static_cast<float>(std::cos(angle * static_cast<double>(run + lane)));
            turn_im[lane] = static_cast<float>(std::sin(angle * static_cast<double>(run + lane)));
        }
        for (size_t n = run; n < run + kRun && n + 4 <= count; n += 4)
        {
            const std::array<FourInts, 4> values = samplesAt(samples + n);
            for (size_t antenna = 0; antenna < m_input.size(); antenna++)
            {
                const Four re = floatsOf(values[2 * antenna]);
                const Four im = floatsOf(values[2 * antenna + 1]);
                store(&m_input[antenna].re[kMargin + n], re * turn_re - im * turn_im);
                store(&m_input[antenna].im[kMargin + n], re * turn_im + im * turn_re);
            }
            const Four before = turn_re;
            turn_re = before * step_re - turn_im * step_im;
            turn_im = before * step_im + turn_im * step_re;
        }
    }
    const size_t size = count * kUp / kDown;
    for (size_t antenna = 0; antenna < m_signal.size(); antenna++)
    {
        Signal& signal = m_signal[antenna];
        signal.re.resize(size);
        signal.im.resize(size);
        for (size_t n = 0; n < size; n++)
        {
            const size_t place = n * kDown;
            const size_t from = kMargin + place / kUp - (kTaps / 2 - 1);
            const std::array<float, 2> sums = filtered<kTaps>(&m_taps[place % kUp * kTaps], &m_input[antenna].re[from], &m_input[antenna].im[from]);
            signal.re[n] = sums[0];
            signal.im[n] = sums[1];
        }
    }
}

//===================================================================================
//===================================================================================
// Each symbol starts with a copy of its end.
size_t BeaconReader::findSymbols(double& turns) const
{
    const size_t size = m_signal[0].re.size() - kBeaconFft;
    std::vector<float> products_re(size);
    std::vector<float> products_im(size);
    for (const Signal& signal : m_signal)
    {
        const float* __restrict re = signal.re.data();
        const float* __restrict im = signal.im.data();
        float* __restrict to_re = products_re.data();
        float* __restrict to_im = products_im.data();
        for (size_t n = 0; n < size; n++)
        {
            to_re[n] += re[n + kBeaconFft] * re[n] + im[n + kBeaconFft] * im[n];
            to_im[n] += im[n + kBeaconFft] * re[n] - re[n + kBeaconFft] * im[n];
        }
    }
    std::vector<std::complex<double>> sums(size + 1);
    for (size_t n = 0; n < size; n++)
    {
        sums[n + 1] = sums[n] + std::complex<double>(products_re[n], products_im[n]);
    }
    size_t best = 0;
    std::complex<double> highest;
    for (size_t start = 0; start < kSymbol; start++)
    {
        std::complex<double> sum;
        for (size_t at = start; at + kBeaconPrefix <= size; at += kSymbol)
        {
            sum += sums[at + kBeaconPrefix] - sums[at];
        }
        if (std::norm(sum) > std::norm(highest))
        {
            highest = sum;
            best = start;
        }
    }
    turns = std::arg(highest) / (2.0 * std::numbers::pi * kBeaconFft);
    return best;
}

//===================================================================================
//===================================================================================
// The angle is taken from the start of the recording on, so that all symbols are turned alike. Half a turn more with each
// sample brings carrier 0 into the middle.
void BeaconReader::transform(size_t antenna, size_t start, double turns, Spectrum& spectrum)
{
    const double angle = 2.0 * std::numbers::pi * (0.5 - turns);
    const double first = -2.0 * std::numbers::pi * std::remainder(turns * static_cast<double>(start), 1.0);
    const Four step_re = all(static_cast<float>(std::cos(4.0 * angle)));
    const Four step_im = all(static_cast<float>(std::sin(4.0 * angle)));
    Four turn_re;
    Four turn_im;
    for (int lane = 0; lane < 4; lane++)
    {
        turn_re[lane] = static_cast<float>(std::cos(first + angle * lane));
        turn_im[lane] = static_cast<float>(std::sin(first + angle * lane));
    }
    for (size_t n = 0; n < kBeaconFft; n += 4)
    {
        const Four re = load(&m_signal[antenna].re[start + n]);
        const Four im = load(&m_signal[antenna].im[start + n]);
        store(&spectrum.re[n], re * turn_re - im * turn_im);
        store(&spectrum.im[n], re * turn_im + im * turn_re);
        const Four before = turn_re;
        turn_re = before * step_re - turn_im * step_im;
        turn_im = before * step_im + turn_im * step_re;
    }
    m_fft.transform(spectrum.re.data(), spectrum.im.data());
}

//===================================================================================
//===================================================================================
// Symbol 2 has known signs on all carriers. It tells the place of the beacon, the error of the frequency in whole
// carriers, and how the way through the air changes each carrier.
std::optional<BeaconReader::Found> BeaconReader::read(const uint64_t* samples, size_t count)
{
    resample(samples, count);
    double turns = 0.0;
    // Start of the first prefix; the symbol itself comes after it.
    const size_t first = findSymbols(turns);
    const size_t size = m_signal[0].re.size();
    // The symbols whose spectrum lies in the recording: from `begin` on, one every kSymbol samples.
    const size_t in_first = first + kBeaconPrefix - kEarly;
    const size_t begin = in_first >= kSymbol ? in_first - kSymbol : in_first;
    std::vector<std::array<Spectrum, 2>> symbols;
    for (size_t at = begin; at + kBeaconFft <= size; at += kSymbol)
    {
        std::array<Spectrum, 2>& both = symbols.emplace_back();
        for (size_t antenna = 0; antenna < both.size(); antenna++)
        {
            transform(antenna, at, turns, both[antenna]);
        }
    }

    // From one carrier to the next the phase changes little but for the signs, wherever exactly the symbol starts. The
    // two carriers beside the middle are not compared, as there is one between them.
    constexpr int kMostShift = 12;
    constexpr size_t kHalf = kBeaconCarriers / 2;
    std::array<bool, kBeaconCarriers> minus{};
    // Whether a carrier has the sign of the one before (1) or not (-1).
    alignas(16) std::array<float, kBeaconCarriers> same{};
    for (size_t k = 0; k < kBeaconCarriers; k++)
    {
        minus[k] = beaconCarrier(kFirstBeaconCarriers, k).minus;
        same[k] = k % kHalf == 0 ? 0.0f : minus[k] == minus[k - 1] ? 1.0f : -1.0f;
    }
    size_t place = 0;
    int shift = 0;
    float likeness = 0.0f;
    for (size_t n = 0; n < symbols.size(); n++)
    {
        // Each place of the spectrum with the one before, for both antennas.
        std::array<float, kBeaconFft> steps_re{};
        std::array<float, kBeaconFft> steps_im{};
        std::array<float, kBeaconFft> sizes{};
        for (const Spectrum& spectrum : symbols[n])
        {
            for (size_t k = 1; k < kBeaconFft; k++)
            {
                const float re = spectrum.re[k] * spectrum.re[k - 1] + spectrum.im[k] * spectrum.im[k - 1];
                const float im = spectrum.im[k] * spectrum.re[k - 1] - spectrum.re[k] * spectrum.im[k - 1];
                steps_re[k] += re;
                steps_im[k] += im;
                sizes[k] += std::sqrt(re * re + im * im);
            }
        }
        // All carriers count alike. Each recording starts with a short click of the adapter, and there can be a steady tone in
        // the band: a few strong carriers then looked like a beacon, and listen() stayed at a place where none ever came.
        for (size_t k = 1; k < kBeaconFft; k++)
        {
            const float scale = 1.0f / std::max(sizes[k], 1e-9f);
            steps_re[k] *= scale;
            steps_im[k] *= scale;
        }
        for (int tried = -kMostShift; tried <= kMostShift; tried++)
        {
            Four sum_re = {};
            Four sum_im = {};
            for (const size_t half : {size_t{0}, kHalf})
            {
                const size_t from = binOf(half, tried);
                for (size_t k = 0; k < kHalf; k += 4)
                {
                    const Four sign = load(&same[half + k]);
                    sum_re += sign * load(&steps_re[from + k]);
                    sum_im += sign * load(&steps_im[from + k]);
                }
            }
            const float sum = std::abs(Value(sumOf(sum_re), sumOf(sum_im))) / kBeaconCarriers;
            if (sum > likeness)
            {
                likeness = sum;
                place = n;
                shift = tried;
            }
        }
    }
    // Noise reaches 0.15 and the video of a VTX 0.25. A beacon has 0.98, and with such a video on it mostly 0.3 to 0.7.
    constexpr float kLeastLikeness = 0.28f;
    if (likeness < kLeastLikeness)
    {
        return {};
    }
    Found found;
    const double symbol_start = static_cast<double>(begin + place * kSymbol + kEarly);
    constexpr double kBefore = static_cast<double>(kBeaconLead + kFirstBeaconCarriers * kSymbol + kBeaconPrefix);
    found.start_us = (symbol_start - kBefore) * 1e6 / kBeaconSampleRate;
    constexpr size_t kDataSymbols = kBeaconSymbols - kFirstBeaconCarriers - 1;
    if (place + kDataSymbols >= symbols.size())
    {
        return found;
    }

    const auto valueAt = [&](size_t symbol, size_t antenna, size_t carrier)
    {
        const Spectrum& spectrum = symbols[symbol][antenna];
        const size_t bin = binOf(carrier, shift);
        return Value(spectrum.re[bin], spectrum.im[bin]);
    };
    // What the way does to each carrier, averaged over its neighbours after the phase was straightened.
    std::array<std::array<Value, kBeaconCarriers>, 2> way{};
    for (size_t antenna = 0; antenna < way.size(); antenna++)
    {
        std::array<Value, kBeaconCarriers> raw{};
        Value slope;
        for (size_t k = 0; k < kBeaconCarriers; k++)
        {
            const Value value = valueAt(place, antenna, k);
            raw[k] = minus[k] ? -value : value;
            slope += k > 0 ? raw[k] * std::conj(raw[k - 1]) : Value();
        }
        const float angle = std::arg(slope);
        std::array<Value, kBeaconCarriers> turn{};
        for (size_t k = 0; k < kBeaconCarriers; k++)
        {
            turn[k] = std::polar(1.0f, angle * static_cast<float>(k));
            raw[k] *= std::conj(turn[k]);
        }
        constexpr int kReach = 4;
        for (int k = 0; k < static_cast<int>(kBeaconCarriers); k++)
        {
            Value sum;
            const int last = std::min(k + kReach, static_cast<int>(kBeaconCarriers) - 1);
            for (int other = std::max(k - kReach, 0); other <= last; other++)
            {
                sum += raw[static_cast<size_t>(other)];
            }
            way[antenna][static_cast<size_t>(k)] = sum * turn[static_cast<size_t>(k)];
        }
    }

    // Each coded bit is on four carriers, or on two when the beacon has two messages.
    std::array<float, 576> sums{};
    std::array<float, 576> shared_sums{};
    for (size_t n = 1; n <= kDataSymbols; n++)
    {
        std::array<Value, kBeaconCarriers> values{};
        Value fixed;
        for (size_t k = 0; k < kBeaconCarriers; k++)
        {
            for (size_t antenna = 0; antenna < way.size(); antenna++)
            {
                values[k] += valueAt(place + n, antenna, k) * std::conj(way[antenna][k]);
            }
            const BeaconCarrier carrier = beaconCarrier(kFirstBeaconCarriers + n, k);
            fixed += !carrier.fixed ? Value() : carrier.minus ? -values[k] : values[k];
        }
        for (size_t k = 0; k < kBeaconCarriers; k++)
        {
            const BeaconCarrier carrier = beaconCarrier(kFirstBeaconCarriers + n, k);
            const float value = (values[k] * std::conj(fixed)).real() / std::max(std::abs(fixed), 1e-9f);
            if (carrier.fixed)
            {
                continue;
            }
            const float plain = carrier.minus ? -value : value;
            sums[carrier.bit] += plain;
            const SharedBeaconCarrier shared = sharedBeaconCarrier(kFirstBeaconCarriers + n, k);
            if (shared.second_message)
            {
                continue;
            }
            // The check bits are inverted.
            const float sent = shared.bit >= shared_sums.size() / 2 ? -plain : plain;
            shared_sums[shared.bit] += sent;
            if (shared.or_next)
            {
                // When the two bits differ, about nothing remains, and they count as not received.
                shared_sums[shared.bit + 1] += sent;
            }
        }
    }
    found.message = decodeBeacon(sums);
    if (!found.message)
    {
        found.message = decodeBeacon(shared_sums);
    }
    return found;
}

} // namespace gs::avatar
