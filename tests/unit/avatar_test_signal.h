#pragma once

#include <array>
#include <cstdint>
#include <random>
#include <vector>

#include "avatar_decoder.h"
#include "avatar_signal.h"

namespace avatar_test
{

//===================================================================================
//===================================================================================
// What a block carries.
struct Content
{
    uint8_t number = 0;
    std::vector<uint8_t> messages;
    std::vector<uint8_t> video;
};

//===================================================================================
//===================================================================================
// How a recording comes out.
struct Conditions
{
    // Signal centre above the frequency of the adapter.
    double offset_mhz = 10.0;
    // Error of that, in Hz.
    double carrier_error = 0.0;
    double noise_db = 40.0;
    // Start of the recording after the start of the first symbol of the block.
    double late_us = 3.4;
    // Two echoes, 60 and 180 ns later.
    bool echoes = true;
    // Spread of the phase in a random walk, in radians for each microsecond.
    double phase_noise = 0.0;
    // Root mean square of the samples of a recording. Those of a piece are 5 times as small with 8 bits, and 4 times as small
    // with 10.
    float level = 200.0f;
    // A BPSK reply, with the carrier repetition used during discovery.
    bool answer = false;
    bool repeated = true;
    // The second antenna of the VTX sends too, so many times as strong as the first one. 0: it is silent.
    double second_antenna = 0.0;
    // The format for a VTX with one antenna: all pilots are sent and the symbols are no pairs.
    bool one_antenna_layout = false;
};

// The signal of an Avatar VTX for tests, made after the description of the format and not with the decoder's own steps.
// A recording of 16384 samples of an RTL8822E that holds a block at the given place of a burst.
std::vector<uint64_t> makeRecording(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, std::mt19937& random);

// The same signal as 8192 words of the converters of an RTL8822B, see gs::avatar::Unfolder: with a constant part, and the
// imaginary part a little too strong and not quite independent of the real one. Or as those of an RTL8822E, with the noise of its
// converters and with its wrong values.
std::vector<uint64_t> makePiece(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, std::mt19937& random,
                                gs::avatar::PieceFormat format = gs::avatar::PieceFormat::BothAntennas);

} // namespace avatar_test
