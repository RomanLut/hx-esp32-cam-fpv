#pragma once

#include <cstdint>
#include <deque>
#include <vector>

#include "gs_spectrum_dsp.h"
#include "gs_spectrum_model.h"

namespace gs::spectrum
{

// Sample rate of the captures made during a pass over the band.
constexpr float kSweepRateMhz = 40.0f;

//===================================================================================
//===================================================================================
// One tuning of a pass over the band and the part of the band taken from it.
struct SweepStep
{
    float center_mhz;
    float from_mhz;
    float to_mhz;
    // Primary channel of the 40 MHz wide setting with the second half above it.
    int channel;
};

const std::vector<SweepStep>& sweepSteps(Band band);

// Channel number of a frequency for a 20 MHz wide setting: the closest one the tuner has.
// It tunes in steps of 5 MHz between the real channels too, but not on 2.4 GHz.
int tuneChannel(float mhz);
float tunedMhz(int channel);
// Wi-Fi channels on which a signal's packets may be received, most likely first. The receiver
// decodes nothing when it is tuned between the sender's channels.
std::vector<int> packetChannels(const Signal& signal);

//===================================================================================
//===================================================================================
// Puts the power spectra of the steps together to the levels above the noise.
//
// The noise is the low part of each step's spectrum. A signal that fills a step lifts even
// that, and a strong burst makes the receiver lower its gain, which sinks the noise by up to
// 15 dB. So every step has a usual noise level, the median of its last passes, and only a
// clearly lower one replaces it.
//
// A transmitter a few meters away overloads the receiver even when it is tuned hundreds of MHz
// away from it: each burst lifts the whole step by 10 to 25 dB, evenly or with a slope, just
// like a wide signal would. This happens in a tenth of the captures all over the band, which a
// real signal never does. Such steps have to be measured again with a lower gain. That gain
// hides signals up to 20 dB above the noise, so it is not used all the time.
class SweepLevels
{
public:
    explicit SweepLevels(Band band);

    // Returns true when the receiver was overloaded, so that the step needs repeatStep().
    bool addStep(size_t index, const PowerSpectrum& spectrum);
    // The same step measured with the low gain. The strongest of several measurements counts:
    // the burst that caused the overload is over by then, and the next one is worth waiting for.
    void repeatStep(size_t index, const PowerSpectrum& spectrum);
    // Levels of the kColumns columns after the last step of a pass.
    std::vector<float> finish();
    // Whether a transmitter nearby disturbed most of the band lately.
    bool overloaded() const;

private:
    // Noise of the receiver with one gain.
    struct Noise
    {
        explicit Noise(size_t steps) : floors(steps), history(steps), quiet(steps) { shape.fill(0.0f); }

        void learn(size_t index, const PowerSpectrum& spectrum, bool lifted);
        void updateShape();
        PowerSpectrum withoutShape(const PowerSpectrum& spectrum) const;
        // Low part of a spectrum without the shape.
        float floorOf(const PowerSpectrum& spectrum) const;
        // Usual noise of a step, near that of the whole band.
        float usual(size_t index) const;

        // Of the last passes, per step.
        std::vector<std::deque<float>> floors;
        // Last captures above their low part, per step, and the level that a quarter of them
        // stays below: packets come and go, the receiver's noise is always there.
        std::vector<std::deque<PowerSpectrum>> history;
        std::vector<PowerSpectrum> quiet;
        // The receiver's filter makes the noise in the middle of a step up to 6 dB higher than
        // on its sides. The same in all steps, unlike signals.
        PowerSpectrum shape;
    };

    Band m_band;
    std::vector<PowerSpectrum> m_spectra;
    Noise m_normal;
    Noise m_low;
    // Steps of this pass measured with the low gain.
    std::vector<bool> m_repeated;
    // Passes since the noise of a step was last lifted.
    std::vector<int> m_since_lift;
};

} // namespace gs::spectrum
