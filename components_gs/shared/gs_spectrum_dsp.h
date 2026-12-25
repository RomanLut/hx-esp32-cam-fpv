#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gs::spectrum
{

//===================================================================================
//===================================================================================
// One baseband sample of the radio's receiver.
struct IqSample
{
    int16_t i = 0;
    int16_t q = 0;
};

constexpr int kFftSize = 256;
// Power per frequency bin in dB, lowest frequency first. The scale has no absolute zero.
using PowerSpectrum = std::array<float, kFftSize>;

//===================================================================================
//===================================================================================
// What the demodulated signal tells about analog video.
struct AnalogVideo
{
    bool found = false;
    bool pal = false;
    // Similarity of neighboring TV lines, -1..1.
    float strength = 0.0f;
    // Middle of the video's frequency swing from the tuned frequency.
    float center_mhz = 0.0f;
};

// Mean power spectrum of the samples. The receiver's own line in the middle and wrong single
// samples are removed.
// The samples may be pieces of a longer capture, each of `piece` samples without a gap;
// 0 = all in one piece.
PowerSpectrum measurePower(const std::vector<IqSample>& samples, size_t piece = 0);

// Frequency demodulation: the deviation from the tuned frequency in MHz, lightly smoothed.
// "unsmoothed", if wanted, gets it as it is: the smoothing takes most of the color carrier away.
std::vector<float> demodulateFm(const std::vector<IqSample>& samples,
                                float rate_mhz,
                                std::vector<float>* unsmoothed = nullptr);

// Looks for the line rhythm of PAL or NTSC. Needs at least 0.4 ms of signal.
AnalogVideo detectAnalogVideo(const std::vector<float>& demodulated, float rate_mhz);

//===================================================================================
//===================================================================================
// Recognizes Walksnail Avatar by the length of its symbols. It sends OFDM: the start of each
// symbol is a copy of its end, 91.43 us later, so the signal resembles itself at that shift.
// The copy is only about 7% of the signal, so several captures are needed to be sure.
class AvatarRhythm
{
public:
    // A capture of the unmodified baseband signal, at least 0.4 ms long.
    void add(const std::vector<IqSample>& samples, float rate_mhz);
    int captureCount() const { return m_count; }
    // Similarity at the shift of Avatar and the highest one at the shifts around it, 0..1.
    float strength() const;
    float other() const;
    bool found() const;

private:
    // Sums of the squared similarities of the captures, by shift.
    std::vector<float> m_at_symbol;
    std::vector<float> m_beside;
    int m_count = 0;
};

//===================================================================================
//===================================================================================
// Digital video systems told by the length of their symbols and of the copy in front of each.
enum class DigitalSystem
{
    None,
    Dji,
    HdZero,
};

//===================================================================================
//===================================================================================
// Recognizes DJI (OcuSync) and HDZero, which send OFDM as Avatar does. HDZero copies only 3% of
// each symbol, too little to find in the whole capture, so all symbols of a capture are laid
// over each other first: then the copies stand out in one place.
class SymbolRhythm
{
public:
    // A capture of the unmodified baseband signal, at least 0.4 ms long.
    void add(const std::vector<IqSample>& samples, float rate_mhz);
    int captureCount() const { return m_count; }
    // The system the captures so far show for sure.
    DigitalSystem system() const;

    // Symbol lengths looked for: DJI with 15 and 30 kHz between the carriers, HDZero wide and narrow.
    static constexpr size_t kRhythms = 4;
    // Similarity of the copies at the symbol length and the highest one at the shifts around it, 0..1.
    float strength(size_t rhythm) const;
    float other(size_t rhythm) const;

private:
    static constexpr size_t kShiftsBeside = 6;
    // Sums of the squared similarities of the captures.
    std::array<float, kRhythms> m_at_symbol = {};
    std::array<std::array<float, kShiftsBeside>, kRhythms> m_beside = {};
    int m_count = 0;
};

} // namespace gs::spectrum
