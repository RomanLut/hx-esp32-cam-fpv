#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

// Finds a Walksnail Avatar VTX for the Spectrum mode, by the pilots of its signal. Receives no video and sends nothing.
namespace gs::avatar
{

class RecordingDecoder;

// The channel that a signal with its middle here can be on, in MHz. The middle is only measured, and a part of the signal
// can be missing in it.
std::optional<int> channelNear(float mhz);

// A sample of both antennas in the format of the RTL8822E, as RecordingDecoder takes it.
constexpr uint64_t packSample(int i_a, int q_a, int i_b, int q_b)
{
    return static_cast<uint64_t>(i_a & 0xfff) | static_cast<uint64_t>(q_a & 0xfff) << 12 | static_cast<uint64_t>(q_b & 0xfff) << 32 |
           static_cast<uint64_t>(i_b & 0xfff) << 44;
}

//===================================================================================
//===================================================================================
// What was seen in a recording.
struct Sighting
{
    // Symbols as long as those of Avatar. The power that a VTX spreads beside its channel has them too.
    bool symbols = false;
    // How well the pilots match, 0 to 1.
    float pilots = 0.0f;

    // The VTX is on this channel for sure.
    bool found() const;
    // Its signal is good enough to receive video.
    bool clear() const;
};

//===================================================================================
//===================================================================================
// Looks for the signal in recordings of 16384 samples at 20 MS/s. The VTX pauses between its bursts, so about one
// recording in four shows nothing.
class SignalFinder
{
public:
    SignalFinder();
    ~SignalFinder();

    // `offset_mhz`: the channel above the frequency that the adapter is tuned to, up to 10 MHz to each side.
    Sighting look(const std::vector<uint64_t>& samples, int offset_mhz);

private:
    // For the offset of the last recording. A decoder cannot change it.
    std::unique_ptr<RecordingDecoder> m_decoder;
    int m_offset_mhz = 0;
};

} // namespace gs::avatar
