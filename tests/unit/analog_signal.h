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

    // Share of the noise in the signal of each antenna, as an amplitude.
    void setNoise(float noise) { m_noise = {noise, noise}; }
    void setNoise(float noise_a, float noise_b) { m_noise = {noise_a, noise_b}; }
    // Makes it a colour camera. Real ones may send the carrier weaker than they should.
    void setColours(Colours colours, float carrier = 1.0f)
    {
        m_colours = std::move(colours);
        m_carrier = carrier;
    }
    // Frequency of the black level beside the tuned one.
    void setOffset(double mhz) { m_offset_mhz = mhz; }

    // What the receiver of antenna B adds to its samples, of which the signal is 240 large, and how
    // much larger than I its Q is.
    void setReceiverError(float offset_i, float offset_q, float gain_q)
    {
        m_error = {offset_i, offset_q, gain_q};
    }

    // The next samples, 5 a microsecond: antenna A in bits 0-23, B, 177 ns later in the signal, in
    // bits 24-47.
    void read(uint64_t* samples, size_t count);
    std::vector<uint64_t> read(size_t count);
    // Goes on without giving the samples.
    void skip(size_t count);

    // Frequency above black in MHz at a time in microseconds: the video itself.
    double level(double us) const;

private:
    // Steps per sample in which the frequency is summed up.
    static constexpr int kSteps = 16;

    void step();

    bool m_pal;
    Picture m_picture;
    Colours m_colours;
    float m_carrier = 1.0f;
    std::array<float, 2> m_noise = {};
    double m_offset_mhz = 0.0;
    std::array<float, 3> m_error = {0.0f, 0.0f, 1.0f};
    uint64_t m_step = 0;
    double m_phase = 0.0;
    std::vector<double> m_history = std::vector<double>(kSteps + 1, 0.0);
    std::mt19937 m_random{1};
};
