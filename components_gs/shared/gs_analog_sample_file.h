#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// File with the raw samples of the analog mode, written by SampleRecorder and read by tests/analog_stream.
//
// A FileHeader, then blocks of the same size: a BlockHeader and kPackedSize bytes of samples. All numbers are little
// endian. A file that was cut off is good up to its last whole block.
namespace gs::analog::samplefile
{

constexpr uint32_t kBlockSamples = 8192;
// Of the 8 bytes of a sample only 6 are used: I and Q of both antennas with 12 bits each.
constexpr uint32_t kSampleBytes = 6;
constexpr uint32_t kPackedSize = kBlockSamples * kSampleBytes;
constexpr char kMagic[8] = {'G', 'S', 'A', 'N', 'I', 'Q', '1', '\n'};

struct FileHeader
{
    char magic[8];
    uint32_t block_samples;
    // 5 or 10 million. 0 if the file was cut off: then 5 million if two blocks of a run are 1.64 ms apart.
    uint32_t samples_per_second;
    // Start of the recording, seconds since 1970 on the clock of the ground station.
    int64_t unix_time;
    uint32_t reserved[2];
};
static_assert(sizeof(FileHeader) == 32);

// What was set while the block was received. The gain of a block may already be the next one: a change takes up to
// four blocks to arrive.
struct BlockHeader
{
    // Microseconds from the start of the recording to the arrival of the block.
    uint64_t time_us;
    // Counts the starts of the sample stream: another channel, a search or another adapter starts it again.
    uint32_t run;
    // Number of the block in the run. Missing ones were lost on USB, or because the decoder or the storage was late.
    uint32_t sequence;
    uint16_t channel_mhz;
    // RealtekIqStream::setGain(): 1 dB less gain per step.
    uint8_t gain[2];
    // The upper half of the samples is of antenna B. Otherwise it is of antenna A a second time (RTL8812EU).
    uint8_t both_antennas;
    uint8_t rtl8822e;
    uint8_t reserved[6];
};
static_assert(sizeof(BlockHeader) == 32);

constexpr size_t kBlockSize = sizeof(BlockHeader) + kPackedSize;

//===================================================================================
//===================================================================================
// Packs the samples of a block. Four samples of 8 bytes become three words.
inline void pack(const uint8_t* samples, uint8_t* packed)
{
    constexpr uint64_t kMask = 0xffffffffffffULL;
    for (uint32_t n = 0; n < kBlockSamples; n += 4)
    {
        uint64_t in[4];
        std::memcpy(in, samples + 8 * n, sizeof(in));
        const uint64_t out[3] = {
            (in[0] & kMask) | (in[1] << 48),
            ((in[1] & kMask) >> 16) | (in[2] << 32),
            ((in[2] & kMask) >> 32) | (in[3] << 16),
        };
        std::memcpy(packed + kSampleBytes * n, out, sizeof(out));
    }
}

//===================================================================================
//===================================================================================
// Makes the 8 byte samples of the decoder again.
inline void unpack(const uint8_t* packed, uint64_t* samples)
{
    for (uint32_t n = 0; n < kBlockSamples; n++)
    {
        samples[n] = 0;
        std::memcpy(&samples[n], packed + kSampleBytes * n, kSampleBytes);
    }
}

} // namespace gs::analog::samplefile
