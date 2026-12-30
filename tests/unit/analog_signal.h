#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

//===================================================================================
//===================================================================================
// An analog video camera and the receiver in front of the decoder: gives the samples that
// RealtekIqStream would. The picture is a function of the place, so that a test can compare it
// with what comes out.
class AnalogSignal
{
public:
    // Brightness 0..1 at x and y, both 0..1 over the visible picture.
    using Picture = std::function<float(float x, float y)>;

    // Red, green and blue 0..1 at the same places.
    using Colours = std::function<std::array<float, 3>(float x, float y)>;

    AnalogSignal(bool pal, Picture picture) : m_pal(pal), m_picture(std::move(picture)) {}
    // Gives 10 samples a microsecond instead of 5.
    void setFine(bool fine = true) { m_steps_per_sample = fine ? kSteps / 2 : kSteps; }

    // Gives pairs of the converters from the next sample on, or no more, see gs_analog_pairs.h. The first call makes the normal
    // samples come later, as the converters lie before the filters.
    void setPairs(bool pairs = true)
    {
        m_pairs = pairs;
        m_filter_steps = m_pairs_earlier;
    }
    // As from an RTL8822E: the pairs are of antenna A only and in the place of B too, and the filters delay less.
    void setOneAntennaPairs()
    {
        m_one_antenna_pairs = true;
        m_pairs_earlier = 2 * kSteps;
    }

    // Share of the noise in the signal of each antenna, as an amplitude.
    void setNoise(float noise) { m_noise = {noise, noise}; }
    void setNoise(float noise_a, float noise_b) { m_noise = {noise_a, noise_b}; }
    // Makes it a colour camera. Real ones may send the carrier weaker than they should.
    void setColours(Colours colours, float carrier = 1.0f)
    {
        m_colours = std::move(colours);
        m_carrier = carrier;
    }
    // An antenna without any samples but zero, as with a broken receiver. Negative for none.
    void setDead(int antenna) { m_dead = antenna; }
    // An echo at antenna B: how strong it is beside the direct signal, how late in sixteenths of a sample,
    // up to 16, and its phase in turns. In a fade it is nearly as strong and opposite.
    void setEcho(float strength, int late, double turns) { m_echo = {strength, late, turns}; }
    // Frequency of the black level beside the tuned one.
    void setOffset(double mhz) { m_offset_mhz = mhz; }
    // How far the sync level is below black. White is 2.33 times as far above it in PAL, 2.5 times in NTSC.
    void setDepth(double mhz) { m_depth_mhz = mhz; }

    // White that the OSD writes beyond the right edge, up to just before the sync pulse, in the second quarter of
    // the picture's height.
    void setLateLetter(bool late_letter) { m_late_letter = late_letter; }

    // What the receiver of antenna B adds to its samples, of which the signal is 240 large, and how
    // much larger than I its Q is.
    void setReceiverError(float offset_i, float offset_q, float gain_q)
    {
        m_error = {offset_i, offset_q, gain_q};
    }

    // The next samples, 5 a microsecond unless setFine() was called: antenna A in bits 0-23, B, 177 ns later in the signal, in
    // bits 24-47.
    void read(uint64_t* samples, size_t count);
    std::vector<uint64_t> read(size_t count);
    // Goes on without giving the samples.
    void skip(size_t count);

    // Frequency above black in MHz at a time in microseconds: the video itself.
    double level(double us) const;

private:
    // Steps per sample of 200 ns in which the frequency is summed up.
    static constexpr int kSteps = 16;
    int m_steps_per_sample = kSteps;
    // How much earlier a pair is than a normal sample of antenna A.
    static constexpr int kMostPairsEarlier = 3 * kSteps;
    int m_pairs_earlier = kMostPairsEarlier;
    bool m_one_antenna_pairs = false;
    bool m_pairs = false;
    int m_filter_steps = 0;

    void step();
    uint64_t pair();

    bool m_pal;
    Picture m_picture;
    Colours m_colours;
    float m_carrier = 1.0f;
    std::array<float, 2> m_noise = {};
    int m_dead = -1;
    bool m_late_letter = false;
    struct Echo
    {
        float strength;
        int late;
        double turns;
    };
    Echo m_echo = {0.0f, 0, 0.0};
    double m_offset_mhz = 0.0;
    double m_depth_mhz = 2.1;
    std::array<float, 3> m_error = {0.0f, 0.0f, 1.0f};
    uint64_t m_step = 0;
    double m_phase = 0.0;
    std::vector<double> m_history = std::vector<double>(2 * kSteps + kMostPairsEarlier + 1, 0.0);
    std::mt19937 m_random{1};
};

//===================================================================================
//===================================================================================
// The receiver between an AnalogSignal and the sample stream: antennas that receive differently well, the
// gain, the receiver's own noise and the end of the range of a sample.
class AnalogReceiver
{
public:
    // What an antenna receives, as the level of the samples at gain index 0x38.
    struct Antenna
    {
        float camera = 170.0f;
        // Another transmitter on the channel, like noise.
        float other = 0.0f;
        // Gives zero, not even noise.
        bool dead = false;
    };

    // noise_level is that of the receiver's own noise at gain index 0x1c.
    explicit AnalogReceiver(float noise_level);
    // Changes samples of an AnalogSignal. The gain is 1 dB less per step of the index. For antenna A twice give
    // it as both antennas.
    void receive(uint64_t* samples, size_t count, const std::array<Antenna, 2>& antennas, const std::array<int, 2>& gain_index);
    // The same for pairs of the converters.
    void receivePairs(uint64_t* samples, size_t count, const std::array<Antenna, 2>& antennas, const std::array<int, 2>& gain_index);

private:
    float m_noise_level;
    // Normally distributed. Computing it for every sample takes too long.
    std::vector<float> m_noise;
    std::mt19937 m_random{2};
};
