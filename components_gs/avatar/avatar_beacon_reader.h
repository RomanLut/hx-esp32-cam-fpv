#pragma once

#include <array>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "avatar_beacon.h"
#include "avatar_fft.h"

// Reads the beacons of goggles, to learn their ID and that of the VTX, and to notice that they are on.
namespace gs::avatar
{

//===================================================================================
//===================================================================================
// What a beacon tells about the link.
struct BeaconIds
{
    uint32_t goggles = 0;
    // Only when the goggles are connected with it.
    std::optional<uint32_t> vtx;
};

// Nothing when the message is of a kind that is not known.
std::optional<BeaconIds> beaconIds(const BeaconMessage& message);

//===================================================================================
//===================================================================================
// Finds a beacon in a recording of 16384 samples. That is a little shorter than a beacon, but its first symbols are
// always the same. Meant for goggles in the same room: it corrects no errors.
class BeaconReader
{
public:
    // Centre of the beacon above the frequency that the adapter is tuned to.
    explicit BeaconReader(double offset_hz);

    struct Found
    {
        // Start of the beacon in microseconds after that of the recording, mostly negative.
        double start_us = 0.0;
        // Only when enough of it was in the recording and no bit was wrong.
        std::optional<BeaconMessage> message;
    };
    // Samples in the format of the RTL8822E, as for RecordingDecoder.
    std::optional<Found> read(const uint64_t* samples, size_t count);

    // Where the beacon should start to be read: the middle of the possible places.
    static constexpr double kBestStartUs = -165.0;

private:
    // Real and imaginary parts apart, for the vector instructions.
    template <typename Values>
    struct Parts
    {
        Values re;
        Values im;
    };
    using Value = std::complex<float>;
    using Signal = Parts<std::vector<float>>;
    // With carrier 0 in the middle.
    using Spectrum = Parts<std::array<float, kBeaconFft>>;

    void resample(const uint64_t* samples, size_t count);
    // Start of the first whole symbol, and the error of the frequency in turns per sample.
    size_t findSymbols(double& turns) const;
    void transform(size_t antenna, size_t start, double turns, Spectrum& spectrum);

    const double m_offset_hz;
    std::vector<float> m_taps;
    // For each antenna.
    std::array<Signal, 2> m_input;
    // At kBeaconSampleRate, with the beacon around 0 Hz.
    std::array<Signal, 2> m_signal;
    Fft<kBeaconFft> m_fft;
};

} // namespace gs::avatar
