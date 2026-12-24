#pragma once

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

    AnalogSignal(bool pal, Picture picture) : m_pal(pal), m_picture(std::move(picture)) {}

    // Share of the noise in the signal of each antenna, as an amplitude.
    void setNoise(float noise) { m_noise = noise; }
    // Frequency of the black level beside the tuned one.
    void setOffset(double mhz) { m_offset_mhz = mhz; }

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
    float m_noise = 0.0f;
    double m_offset_mhz = 0.0;
    uint64_t m_step = 0;
    double m_phase = 0.0;
    std::vector<double> m_history = std::vector<double>(kSteps + 1, 0.0);
    std::mt19937 m_random{1};
};
