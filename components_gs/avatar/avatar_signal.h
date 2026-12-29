#pragma once

#include <array>
#include <cstdint>
#include <vector>

// The signal of a Walksnail Avatar video transmitter (VTX), as far as a receiver needs it.
//
// Time is divided into frames of 7163 us. The goggles send a short beacon in each, and the VTX follows with a burst:
// 50 OFDM symbols at 22.4 MS/s, two of a header that is not needed here and four blocks of 12. A block carries 8 LDPC
// code words for each bit per carrier, and with them about 2 to 7 KB of the H.265 stream.
namespace gs::avatar
{

constexpr int kFftSize = 2048;
constexpr int kPrefix = 256;
constexpr int kSymbolSize = kFftSize + kPrefix;
constexpr double kSampleRate = 22.4e6;

// Carriers in use: -864 to 864 without 0. Every ninth one is a pilot, at other places in each symbol.
constexpr int kCarriers = 1728;
constexpr int kPilots = 192;
constexpr int kDataCarriers = kCarriers - kPilots;

constexpr int kBurstSymbols = 50;
constexpr int kHeaderSymbols = 2;
constexpr int kBlocks = 4;
constexpr int kBlockSymbols = 12;

constexpr int kCodeBits = 2304;
constexpr int kInfoBits = kCodeBits / 2;
// Code words of a block for each bit per carrier.
constexpr int kWordsPerBit = 8;
// Bits per carrier of 64QAM.
constexpr int kMostBits = 6;

// Length of a frame, in microseconds.
constexpr double kFrameUs = 7163.055;
constexpr double kSymbolUs = kSymbolSize / 22.4;

// Number of the n-th carrier in use.
constexpr int carrierNumber(int n)
{
    return n < kCarriers / 2 ? n - kCarriers / 2 : n - kCarriers / 2 + 1;
}

//===================================================================================
//===================================================================================
// What is known before of one symbol of a burst.
struct Row
{
    // Places of the pilots and of the data among the carriers, and the signs they are sent with.
    std::array<uint16_t, kPilots> pilots;
    std::array<float, kPilots> pilot_signs;
    std::array<uint16_t, kDataCarriers> data;
    std::array<float, kDataCarriers> data_signs;
};

// The VTX sends for one or for two antennas. A VTX with one antenna can send the signal for two and leave the second
// one out: then only every other pilot is there.
enum class Layout
{
    OneAntenna,
    TwoAntennas,
};

const Row& rowOf(Layout layout, int symbol);

// Whether the data of the carrier `number` is sent with the other sign, in the first symbol of a burst. In a later one the
// carrier `number + symbol % 32` has that sign.
bool isDataInverted(int number);

// Where the bit `i` of a block, counted code word by code word in the order of the air, is found among the bits of the
// block's carriers: row * kDataCarriers * bits + carrier * bits + bit.
int placeOnAir(int i, int bits_per_carrier);
// Which bit of its code word that is.
int bitOfWord(int i);

// The scrambler of the data: 32767 bits that repeat.
const std::vector<uint8_t>& dataScrambler();

// Bits of a shift register with feedback: each new one is the sum of those `lags` places before.
std::vector<uint8_t> shiftRegister(std::vector<uint8_t> first, std::initializer_list<int> lags, size_t count);

} // namespace gs::avatar
