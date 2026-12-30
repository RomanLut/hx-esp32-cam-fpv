#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "gs_analog_neon.h"

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Turns 5 MS/s samples that come in pairs into the phases that AnalogDecoder works with, and into momentary frequencies.
//
// An RTL8822B and an RTL8822E can record their converters in front of all filters, two samples for I and Q that lie 6.25 ns apart
// in each word of 5 MS/s (source 11 of RealtekIqStream). The turn between the two is the momentary frequency, and it is known
// modulo 160 MHz. The step to the next word is the mean frequency over 200 ns, but modulo 5 MHz. Both together show detail
// above 2.5 MHz.
//
// Which multiple of 5 MHz a step has is not decided here. A strong colour swings the frequency by more than 2 MHz between two
// words, and then the momentary ones beside a step may lie nearer to the wrong one: that became white dots on blue and orange
// things. AnalogDecoder::decideLine() also has the lines around and the last picture for it.
//
// The converters come before the filters: a pair is that much earlier than a normal sample of the same moment, 3 samples for
// antenna A and 2 1/8 for B. The phases are given out later by this. So the lines go on in their place when the adapter
// changes between the two kinds of samples.
//
// An RTL8822E records one antenna at a time. Its words have antenna A in the place of B too. Here B becomes antenna A 175 ns
// later in the signal, like the normal samples of this chip that are of antenna A only. Its filters delay less: a pair is 385 ns
// earlier than a normal sample of antenna A, given out as 2 samples. The 15 ns between are a fifth of a pixel.
class PairPhases
{
public:
    // Of AnalogDecoder::Balance, in the unit of the normal samples: a step of the converters is 16 of those.
    static constexpr float kUnit = 16.0f;
    // The frequencies are above this one, which lies in the middle of those of a camera: 4.6 MHz. 65536 are 160 MHz here, and
    // 32 times that is its phase step over 200 ns.
    static constexpr int32_t kMiddle = 1884;

    // Frequencies before and after those of a line that its detail needs.
    static constexpr int kBeside = 3;

    struct Out
    {
        int16_t* phase_a;
        int16_t* phase_b;
        int16_t* strength_a;
        int16_t* strength_b;
        // Momentary frequency at the time of phase_a, the mean of both antennas: 16384 for 5 MHz, above the middle.
        int16_t* frequency;
    };

    // How the detail within a step follows from what lies around it: weights, in 1/32768, for the differences of the
    // frequencies as far before the middle of the step as after it, and for the same of the steps beside it.
    struct Detail
    {
        std::array<int16_t, 3> frequencies = {};
        std::array<int16_t, 2> steps = {};
        float noise = 0;
    };

    // Whether a word holds pairs. The upper 16 bits of a normal sample are empty. Those of a pair are so too when antenna B gives
    // nothing at all; then the bits 24 to 31 tell, which belong to A in a pair and to B in a normal sample. With hardly any
    // signal a word may look like the other kind, thus a few have to agree.
    static bool isPair(uint64_t word) { return word >> 48 != 0 || (word >> 32 == 0 && word >> 24 != 0); }

    // The earlier samples of a word as a normal sample.
    static uint64_t earlier(uint64_t word)
    {
        const auto part = [word](int byte) { return (word >> (8 * byte) & 0xff) << 4; };
        return part(2) | part(3) << 12 | part(6) << 24 | part(7) << 36;
    }

    // Whether they are of one antenna only, in both halves. With two antennas a few words may have that by chance.
    static bool ofOneAntenna(const uint64_t* words, size_t count)
    {
        const size_t looked = std::min<size_t>(count, 64);
        size_t same = 0;
        for (size_t n = 0; n < looked; n++)
        {
            same += static_cast<uint32_t>(words[n]) == words[n] >> 32 ? 1 : 0;
        }
        return 2 * same > looked;
    }

    // The next words do not follow the ones before.
    void restart() { m_known = false; }

    // "noise" is the noise power of each antenna, for their weights.
    template <typename Balance>
    void take(const uint64_t* words, size_t count, const std::array<Balance, 2>& balance, const std::array<float, 2>& noise, const Out& out);

    // For a noise of the momentary frequencies in MHz squared.
    static Detail detailFor(float noise);

private:
    // Words before the present one that are still needed.
    static constexpr size_t kPast = 3;
    // Words that share the weights of the antennas.
    static constexpr size_t kShared = 64;

    bool m_known = false;
    bool m_one_antenna = false;
    // With the last kPast words of the time before in front: the phases in the middle of a pair, the turns within it, and the
    // strengths, of both antennas.
    struct Antenna
    {
        std::vector<int16_t> phase;
        std::vector<int16_t> turn;
        std::vector<int16_t> strength;
    };
    std::array<Antenna, 2> m_antennas;
};

//===================================================================================
//===================================================================================
// Finds the best weights for signals like those of a camera: much at low frequencies, little detail, and the colour carrier.
//
// They are those of a Wiener filter. The momentary frequencies have some 11 times the noise of the steps. With more noise they
// count less, and in the end only the steps are left, which know nothing above 2.5 MHz.
inline PairPhases::Detail PairPhases::detailFor(float noise)
{
    constexpr size_t kAll = 5;
    constexpr int kFrequencies = 97;
    constexpr double kTurn = 6.283185307179586 * 0.2;
    std::array<std::array<double, kAll>, kAll> covariance = {};
    std::array<double, kAll> weights = {};
    for (int n = 1; n < kFrequencies; n++)
    {
        const double frequency = 0.05 * n;
        const double carrier = std::fabs(frequency - 4.43) < 0.45 || std::fabs(frequency - 3.58) < 0.45 ? 0.1 : 0.0;
        const double power = (0.6 / (1.0 + frequency * frequency) + 0.003 + carrier) / kFrequencies;
        const double turn = kTurn * frequency;
        const auto mean = [turn](double time) { return std::sin(0.5 * time * turn) / (0.5 * time * turn); };
        // Everything is odd around the middle of the step: only the sines are left.
        const std::array<double, kAll> of = {std::sin(0.5 * turn), std::sin(1.5 * turn), std::sin(2.5 * turn), mean(1.0) * std::sin(turn), mean(1.0) * std::sin(2.0 * turn)};
        const double wanted = 0.5 * mean(0.5) * std::sin(0.25 * turn);
        for (size_t k = 0; k < kAll; k++)
        {
            weights[k] += power * of[k] * wanted;
            for (size_t other = 0; other < kAll; other++)
            {
                covariance[k][other] += power * of[k] * of[other];
            }
        }
    }
    for (size_t k = 0; k < kAll; k++)
    {
        covariance[k][k] += (k < 3 ? noise : noise / (11.3 * 11.3)) * 0.5;
    }
    // Gauss, without a choice of rows: the matrix is positive definite.
    for (size_t k = 0; k < kAll; k++)
    {
        for (size_t row = k + 1; row < kAll; row++)
        {
            const double share = covariance[row][k] / covariance[k][k];
            for (size_t column = k; column < kAll; column++)
            {
                covariance[row][column] -= share * covariance[k][column];
            }
            weights[row] -= share * weights[k];
        }
    }
    Detail detail;
    detail.noise = noise;
    for (size_t k = kAll; k-- > 0;)
    {
        for (size_t column = k + 1; column < kAll; column++)
        {
            weights[k] -= covariance[k][column] * weights[column];
        }
        weights[k] /= covariance[k][k];
        // The first half of the step less the whole one: twice that of half the difference, for the sum of two sines.
        const auto weight = static_cast<int16_t>(std::lrint(32767.0 * std::clamp(weights[k], -1.0, 1.0)));
        (k < 3 ? detail.frequencies[k] : detail.steps[k - 3]) = weight;
    }
    return detail;
}

//===================================================================================
//===================================================================================
// Computes the phases and frequencies for "count" more words.
template <typename Balance>
void PairPhases::take(const uint64_t* words, size_t count, const std::array<Balance, 2>& balance, const std::array<float, 2>& noise, const Out& out)
{
    if (count == 0)
    {
        return;
    }
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        Antenna& of = m_antennas[antenna];
        for (std::vector<int16_t>* buffer : {&of.phase, &of.turn, &of.strength})
        {
            buffer->resize(std::max(buffer->size(), count + kPast + 8));
        }
    }
    const bool one_antenna = ofOneAntenna(words, count);
    m_known = m_known && one_antenna == m_one_antenna;
    m_one_antenna = one_antenna;
    const size_t antennas = one_antenna ? 1 : 2;
    size_t first = 0;
#if GS_ANALOG_NEON
    struct To
    {
        int16_t* phase;
        int16_t* turn;
        int16_t* strength;
    };
    const auto to = [](Antenna& of) { return To{of.phase.data() + kPast, of.turn.data() + kPast, of.strength.data() + kPast}; };
    first = count & ~static_cast<size_t>(7);
    if (one_antenna)
    {
        neon::onePairs(words, first, balance[0], static_cast<int16_t>(kMiddle), to(m_antennas[0]));
    }
    else
    {
        neon::pairs(words, first, balance, static_cast<int16_t>(kMiddle), std::array<To, 2>{to(m_antennas[0]), to(m_antennas[1])});
    }
#endif
    for (size_t antenna = 0; antenna < antennas; antenna++)
    {
        Antenna& of = m_antennas[antenna];
        const Balance& set = balance[antenna];
        const int shift = antenna == 0 ? 0 : 32;
        for (size_t n = first; n < count; n++)
        {
            const uint32_t half = static_cast<uint32_t>(words[n] >> shift);
            const auto direction_of = [&set](float i, float q, float& size)
            {
                i -= set.offset_i;
                q = (q - set.offset_q) * set.gain + i * set.skew;
                // As AnalogDecoder::takePhases() has it.
                size = std::max(std::fabs(i), std::fabs(q)) + 0.375f * std::min(std::fabs(i), std::fabs(q));
                return static_cast<int32_t>(std::lrint(std::atan2(q, i) * 10430.378f));
            };
            float size = 0;
            float unused = 0;
            const int32_t early = direction_of(kUnit * static_cast<int8_t>(half >> 16), kUnit * static_cast<int8_t>(half >> 24), size);
            const int32_t late = direction_of(kUnit * static_cast<int8_t>(half), kUnit * static_cast<int8_t>(half >> 8), unused);
            const int16_t turn = static_cast<int16_t>(late - early);
            of.turn[kPast + n] = static_cast<int16_t>(turn - kMiddle);
            of.phase[kPast + n] = static_cast<int16_t>(early + (turn >> 1));
            of.strength[kPast + n] = static_cast<int16_t>(8.0f * size);
        }
        if (!m_known)
        {
            // Nothing before: as if the first word had been there all the time.
            for (std::vector<int16_t>* buffer : {&of.phase, &of.turn, &of.strength})
            {
                std::fill(buffer->begin(), buffer->begin() + kPast, (*buffer)[kPast]);
            }
        }
    }
    // The words that the first ones given out are from: with one antenna a word less before the present ones.
    struct From
    {
        const int16_t* phase;
        const int16_t* turn;
        const int16_t* strength;
    };
    const auto from_of = [one_antenna](const Antenna& of)
    {
        const size_t later = one_antenna ? 1 : 0;
        return From{of.phase.data() + later, of.turn.data() + later, of.strength.data() + later};
    };
    const From a = from_of(m_antennas[0]);
    const From b = from_of(m_antennas[one_antenna ? 0 : 1]);
    std::memcpy(out.phase_a, a.phase, count * sizeof(int16_t));
    std::memcpy(out.strength_a, a.strength, count * sizeof(int16_t));
    std::memcpy(out.strength_b, b.strength, count * sizeof(int16_t));
    for (size_t from = 0; from < count; from += kShared)
    {
        const size_t to = std::min(from + kShared, count);
        // The antennas count by their strength.
        float power_a = 1.0f;
        float power_b = 1.0f;
        for (size_t n = from; n < to; n += 8)
        {
            const float of_a = a.strength[n];
            const float of_b = b.strength[n];
            power_a += of_a * of_a;
            power_b += of_b * of_b;
        }
        power_a /= std::max(noise[0], 1e-6f);
        power_b /= std::max(noise[1], 1e-6f);
        const int32_t share = static_cast<int32_t>(32767.0f * power_b / (power_a + power_b));
        size_t done = from;
#if GS_ANALOG_NEON
        done += (to - from) & ~static_cast<size_t>(7);
        neon::mixPairs(a.turn + from, b.turn + from, b.phase + from, static_cast<int16_t>(share), 4095, static_cast<int16_t>(kMiddle),
                       out.frequency + from, out.phase_b + from, done - from);
#endif
        for (size_t n = done; n < to; n++)
        {
            const auto mean = [&a, &b, share](size_t at)
            {
                const int32_t apart = std::clamp(b.turn[at] - a.turn[at], -32768, 32767);
                return std::clamp(a.turn[at] + ((apart * share) >> 15), -4095, 4095);
            };
            out.frequency[n] = static_cast<int16_t>(8 * mean(n));
            // Antenna B an eighth of a sample before its next one, by the momentary frequency there: 25 ns are 4 times 6.25.
            out.phase_b[n] = static_cast<int16_t>(b.phase[n + 1] - 4 * (kMiddle + mean(n + 1)));
        }
    }
    for (size_t antenna = 0; antenna < antennas; antenna++)
    {
        Antenna& of = m_antennas[antenna];
        for (std::vector<int16_t>* buffer : {&of.phase, &of.turn, &of.strength})
        {
            std::memmove(buffer->data(), buffer->data() + count, kPast * sizeof(int16_t));
        }
    }
    m_known = true;
}

} // namespace gs::analog
