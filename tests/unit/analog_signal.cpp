#include "analog_signal.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdlib>

namespace
{

constexpr double kRateMhz = 5.0;
// The two receive filters of the adapter, in sixteenths of a sample: 175 ns.
constexpr int kDelaySteps = 14;
constexpr float kAmplitude = 170.0f * 1.41421356f;

} // namespace

//===================================================================================
//===================================================================================
// Both standards count in half lines: five or six before the vertical sync with short pulses, as
// many low ones, and as many short ones after it. A field of an odd number of half lines makes the
// second one begin in the middle of a line.
double AnalogSignal::level(double us) const
{
    const double line_us = m_pal ? 64.0 : 63.5556;
    const int field_half_lines = m_pal ? 625 : 525;
    const int pulses = m_pal ? 5 : 6;
    const auto half_line = static_cast<int64_t>(us / (line_us / 2));
    const double in_half = us - static_cast<double>(half_line) * line_us / 2;
    const int64_t field = half_line / field_half_lines;
    const int in_field = static_cast<int>(half_line % field_half_lines);
    // The vertical sync begins the field.
    if (in_field < pulses)
    {
        return in_half < line_us / 2 - 4.7 ? -m_depth_mhz : 0.0;
    }
    if (in_field < 2 * pulses || in_field >= field_half_lines - pulses)
    {
        return in_half < 2.35 ? -m_depth_mhz : 0.0;
    }
    // Lines begin at even half lines of the whole signal.
    const double in_line = (half_line % 2 != 0 ? line_us / 2 : 0.0) + in_half;
    if (in_line < 4.7)
    {
        return -m_depth_mhz;
    }
    const double turns = (m_pal ? 283.7516 : 227.5) * us / line_us;
    const double angle = 6.283185307179586 * (turns - std::floor(turns));
    // PAL turns the red part round in every other line, and its burst by 90 degrees with it.
    const double red = m_pal && half_line / 2 % 2 != 0 ? -1.0 : 1.0;
    if (m_colours && m_pal && in_line > 5.6 && in_line < 7.85)
    {
        return 0.5 * -m_depth_mhz * static_cast<double>(m_carrier) * (std::sin(angle) - red * std::cos(angle)) * 0.70710678;
    }
    if (m_colours && !m_pal && in_line > 5.3 && in_line < 7.8)
    {
        // Opposite to the blue direction and half as large as the sync pulse, which is negative.
        return 0.5 * -m_depth_mhz * static_cast<double>(m_carrier) * std::sin(angle);
    }
    const double first = m_pal ? 10.4 : 9.6;
    const double last = m_pal ? 62.4 : 62.0;
    const int rows = m_pal ? 288 : 240;
    const int first_half_line = m_pal ? 44 : 34;
    const int64_t line_start = half_line - half_line % 2;
    const int from_top = static_cast<int>(line_start - field * field_half_lines) - first_half_line;
    const double white = m_depth_mhz * (m_pal ? 2.33 : 2.5);
    if (m_late_letter && in_line > line_us - 1.8 && in_line < line_us - 0.8 && from_top >= rows / 2 && from_top < rows)
    {
        return white;
    }
    if (in_line < first || in_line > last || from_top < 0 || from_top >= 2 * rows)
    {
        return 0.0;
    }
    const float x = static_cast<float>((in_line - first) / (last - first));
    const float y = static_cast<float>(from_top) / static_cast<float>(2 * rows);
    if (m_colours)
    {
        const std::array<float, 3> rgb = m_colours(x, y);
        const float grey = 0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2];
        const double u = static_cast<double>(m_carrier * 0.493f * (rgb[2] - grey));
        const double v = static_cast<double>(m_carrier * 0.877f * (rgb[0] - grey));
        return white * (static_cast<double>(grey) + u * std::sin(angle) + red * v * std::cos(angle));
    }
    return white * static_cast<double>(std::clamp(m_picture(x, y), 0.0f, 1.0f));
}

//===================================================================================
//===================================================================================
// Frequency modulation: the phase is the sum of the frequency.
void AnalogSignal::step()
{
    const double us = static_cast<double>(m_step) / (kRateMhz * kSteps);
    m_phase += (level(us) + m_offset_mhz) / (kRateMhz * kSteps);
    m_phase -= std::floor(m_phase);
    m_history[m_step % m_history.size()] = m_phase;
    m_step++;
}

//===================================================================================
//===================================================================================
// Computes the next samples as the adapter delivers them.
void AnalogSignal::read(uint64_t* samples, size_t count)
{
    std::normal_distribution<float> noise(0.0f, kAmplitude * 0.70710678f);
    const auto bits = [this, &noise](const std::complex<double>& signal, const std::array<float, 3>& error, float amount)
    {
        const auto part = [this, &noise, amount](double value, float offset, float gain)
        {
            const float with_noise = kAmplitude * gain * static_cast<float>(value) + offset + (amount > 0.0f ? amount * noise(m_random) : 0.0f);
            return static_cast<uint64_t>(static_cast<uint32_t>(std::lround(std::clamp(with_noise, -2047.0f, 2047.0f))) & 0xfffu);
        };
        const uint64_t i = part(signal.real(), error[0], 1.0f);
        const uint64_t q = part(signal.imag(), error[1], error[2]);
        return i | q << 12;
    };
    // The signal some steps ago, turned.
    const auto past = [this](int steps, double turns)
    {
        const size_t place = static_cast<size_t>((m_step - 1 + m_history.size() - static_cast<uint64_t>(steps)) % m_history.size());
        return std::polar(1.0, (m_history[place] + turns) * 6.283185307179586);
    };
    for (size_t n = 0; n < count; n++)
    {
        for (int k = 0; k < m_steps_per_sample; k++)
        {
            step();
        }
        if (m_pairs)
        {
            samples[n] = pair();
            continue;
        }
        const int late = m_filter_steps;
        const std::complex<double> b = past(late, 0.0) + static_cast<double>(m_echo.strength) * past(late + m_echo.late, m_echo.turns);
        samples[n] = bits(past(late + kDelaySteps, 0.0), {0.0f, 0.0f, 1.0f}, m_noise[0]) | bits(b, m_error, m_noise[1]) << 24;
        samples[n] &= m_dead == 0 ? ~0xffffffull : m_dead == 1 ? 0xffffffull : ~0ull;
    }
}

// Level of the pairs before the receiver.
constexpr float kPairAmplitude = 60.0f;

//===================================================================================
//===================================================================================
// Two samples of 8 bits of each converter, 6.25 ns apart: half a step. Most of the noise is the same in both, as in recordings.
uint64_t AnalogSignal::pair()
{
    std::normal_distribution<float> noise(0.0f, kPairAmplitude * 0.70710678f);
    const auto phase = [this](int steps)
    { return m_history[static_cast<size_t>((m_step - 1 + m_history.size() - static_cast<uint64_t>(steps)) % m_history.size())]; };
    const int middle = m_filter_steps + kDelaySteps - m_pairs_earlier;
    double turn = phase(middle - 1) - phase(middle + 1);
    turn = 0.5 * (turn - std::floor(turn + 0.5));
    uint64_t word = 0;
    for (int antenna = 0; antenna < 2; antenna++)
    {
        const float amount = m_noise[static_cast<size_t>(antenna)];
        const std::array<float, 2> shared = {0.986f * amount * noise(m_random), 0.986f * amount * noise(m_random)};
        for (int early = 0; early < 2; early++)
        {
            const std::complex<double> signal = std::polar(1.0, (phase(middle) + (early != 0 ? -0.25 : 0.25) * turn) * 6.283185307179586);
            for (int part = 0; part < 2; part++)
            {
                const float value = kPairAmplitude * static_cast<float>(part == 0 ? signal.real() : signal.imag()) + shared[static_cast<size_t>(part)] +
                                    0.166f * amount * noise(m_random);
                const uint8_t byte = m_dead == antenna ? 0 : static_cast<uint8_t>(static_cast<int8_t>(std::lround(std::clamp(value, -127.0f, 127.0f))));
                word |= static_cast<uint64_t>(byte) << (32 * antenna + 16 * early + 8 * part);
            }
        }
    }
    return m_one_antenna_pairs ? (word & 0xffffffff) | word << 32 : word;
}

//===================================================================================
//===================================================================================
// The same into a new buffer.
std::vector<uint64_t> AnalogSignal::read(size_t count)
{
    std::vector<uint64_t> samples(count);
    read(samples.data(), count);
    return samples;
}

//===================================================================================
//===================================================================================
// Lets time pass without samples, as when blocks are lost.
void AnalogSignal::skip(size_t count)
{
    for (size_t n = 0; n < count * static_cast<size_t>(m_steps_per_sample); n++)
    {
        step();
    }
}

//===================================================================================
//===================================================================================
// Prepares the noise.
AnalogReceiver::AnalogReceiver(float noise_level) : m_noise_level(noise_level), m_noise(65536)
{
    std::normal_distribution<float> noise(0.0f, 0.70710678f);
    for (float& value : m_noise)
    {
        value = noise(m_random);
    }
}

//===================================================================================
//===================================================================================
// Every antenna has its own part of the noise, another one in every call.
void AnalogReceiver::receive(uint64_t* samples, size_t count, const std::array<Antenna, 2>& antennas, const std::array<int, 2>& gain_index)
{
    constexpr int kUsualGain = 0x38;
    constexpr int kHighestGain = 0x1c;
    const auto gain = [](int db) { return std::pow(10.0f, 0.05f * static_cast<float>(db)); };
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        const Antenna& received = antennas[antenna];
        const float signal = received.dead ? 0.0f : received.camera * gain(kUsualGain - gain_index[antenna]) / kAmplitude;
        const float other = received.other * gain(kUsualGain - gain_index[antenna]);
        const float own = m_noise_level * gain(kHighestGain - gain_index[antenna]);
        const float noise = received.dead ? 0.0f : std::sqrt(other * other + own * own);
        const int shift = antenna == 0 ? 0 : 24;
        size_t place = m_random() % m_noise.size();
        const auto part = [&](uint64_t bits)
        {
            const float before = static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(bits & 0xfff) << 20) >> 20);
            const float value = before * signal + m_noise[place] * noise;
            place = (place + 1) % m_noise.size();
            return static_cast<uint64_t>(static_cast<uint32_t>(std::lrint(std::clamp(value, -2047.0f, 2047.0f))) & 0xfffu);
        };
        for (size_t n = 0; n < count; n++)
        {
            const uint64_t i = part(samples[n] >> shift);
            const uint64_t q = part(samples[n] >> (shift + 12));
            samples[n] = (samples[n] & ~(0xffffffull << shift)) | (i | q << 12) << shift;
        }
    }
}

//===================================================================================
//===================================================================================
// Both samples of a pair have nearly the same noise. The values are 7.2 times smaller than those of normal samples, as measured.
void AnalogReceiver::receivePairs(uint64_t* samples, size_t count, const std::array<Antenna, 2>& antennas, const std::array<int, 2>& gain_index)
{
    constexpr int kUsualGain = 0x38;
    constexpr int kHighestGain = 0x1c;
    constexpr float kSmaller = 7.2f;
    const auto gain = [](int db) { return std::pow(10.0f, 0.05f * static_cast<float>(db)) / kSmaller; };
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        const Antenna& received = antennas[antenna];
        const float signal = received.dead ? 0.0f : received.camera * gain(kUsualGain - gain_index[antenna]) / kPairAmplitude;
        const float other = received.other * gain(kUsualGain - gain_index[antenna]);
        const float own = m_noise_level * gain(kHighestGain - gain_index[antenna]);
        const float noise = received.dead ? 0.0f : std::sqrt(other * other + own * own);
        size_t place = m_random() % m_noise.size();
        for (size_t n = 0; n < count; n++)
        {
            for (int part = 0; part < 2; part++)
            {
                const float shared = m_noise[place] * noise;
                place = (place + 1) % m_noise.size();
                for (int early = 0; early < 2; early++)
                {
                    const int shift = static_cast<int>(32 * antenna) + 16 * early + 8 * part;
                    const float value = static_cast<float>(static_cast<int8_t>(samples[n] >> shift)) * signal + shared;
                    const uint8_t byte = static_cast<uint8_t>(static_cast<int8_t>(std::lrint(std::clamp(value, -127.0f, 127.0f))));
                    samples[n] = (samples[n] & ~(0xffull << shift)) | static_cast<uint64_t>(byte) << shift;
                }
            }
        }
    }
}
