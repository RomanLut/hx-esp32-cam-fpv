#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gs::avatar
{

//===================================================================================
//===================================================================================
// Makes the signal of a piece at 22.4 MS/s out of samples of the converters of an RTL8822B or RTL8822E at 10 million words a
// second, which is half as much as the signal needs. Two frequencies 10 MHz apart lie on top of each other in samples 100 ns
// apart, and the second sample of each word, 6.25 ns later, tells them from each other. The early samples already are
// every other one of those at 20 MS/s, and a filter makes the ones between them. Works with whole numbers of 16 bits: the
// processor of the Oculus Go is slow in reading memory, so what counts is how many values are in each register.
//
// A word of the RTL8822B has 8 bytes: of each antenna the late sample and then the early one, each with the real part first.
// One of the RTL8822E holds a single antenna with 10 bits for each part: the early sample from bit 0 on, the late one from
// bit 32 on.
class Unfolder
{
public:
    static constexpr size_t kWords = 8192;
    // 28 samples from each 25 at 20 MS/s.
    static constexpr size_t kOut = 2 * kWords / 25 * 28;

    Unfolder();

    // The signal of kWords words is `centre_mhz` above the frequency that the adapter is tuned to; its centre is at 0 in
    // the result, and its mean power is 1. For each antenna: real and imaginary parts, kOut of each. `levels` are how
    // strong the antennas were in units of the converter.
    void unfold(const uint64_t* words, int centre_mhz, const std::array<std::array<float*, 2>, 2>& out, std::array<float, 2>& levels);

    // How strong one antenna is in such a piece, without anything else: much faster.
    static float level(const uint64_t* words, size_t antenna);

    // The same two for a piece of an RTL8822E, with its only antenna.
    void unfoldOne(const uint64_t* words, int centre_mhz, const std::array<float*, 2>& out, float& level);
    static float levelOfOne(const uint64_t* words);
    // Of a few words in a row.
    static float levelOfFew(const uint64_t* words, size_t count);

private:
    // Fills m_between for one antenna. `parts` are its early and then its late samples.
    template <typename Value>
    void fillAntenna(const std::array<const Value*, 4>& parts, int centre_mhz, size_t antenna, float& level, std::array<const int16_t*, 4>& inputs, std::array<float, 4>& scales);

    static constexpr size_t kMargin = 32;
    // Early and late samples of an antenna, real and imaginary parts, with zeros around them.
    std::vector<int16_t> m_samples;
    // Those at 20 MS/s.
    std::vector<int16_t> m_between;
    std::vector<int8_t> m_bytes;
    // The four parts of a word of the RTL8822E, 64 times as large. Only when there are such.
    std::vector<int16_t> m_values;
    // For each place of an output sample between two input samples.
    std::vector<int16_t> m_taps;
};

} // namespace gs::avatar
