#pragma once

#include <array>
#include <cstdint>
#include <random>
#include <vector>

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
    float level = 200.0f;
};

// The signal of an Avatar VTX for tests, made after the description of the format and not with the decoder's own steps.
// A recording of 16384 samples of an RTL8822E that holds a block at the given place of a burst.
std::vector<uint64_t> makeRecording(const Content& content, int place, int bits_per_carrier, const Conditions& conditions, std::mt19937& random);

} // namespace avatar_test
