// Runs the decoder of the ground station over a file of recordings, or makes such a file, see README.md.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "avatar_decoder.h"
#include "avatar_test_signal.h"

namespace
{

using namespace gs::avatar;

//===================================================================================
//===================================================================================
// Calls `work(n)` for each number below `count`, on all cores. Each thread gets its own object from `make`.
template <typename Make, typename Work>
void onAllCores(size_t count, Make make, Work work)
{
    std::atomic<size_t> next = {0};
    std::vector<std::thread> threads;
    for (unsigned n = 0; n < std::max(1u, std::thread::hardware_concurrency()); n++)
    {
        threads.emplace_back([&]
        {
            auto own = make();
            for (size_t at = next++; at < count; at = next++)
            {
                work(own, at);
            }
        });
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }
}

//===================================================================================
//===================================================================================
// Prints a line for each recording: number, repetition, pilots, offset, start of the burst, levels, then for the best block
// its place, symbols, bits, right words, all words, error, whether it is complete, and its number.
int decodeFile(const std::string& file, size_t samples, int offset_mhz)
{
    FILE* in = fopen(file.c_str(), "rb");
    if (in == nullptr)
    {
        fprintf(stderr, "cannot read %s\n", file.c_str());
        return 1;
    }
    std::vector<uint64_t> data;
    std::vector<uint64_t> part(samples);
    while (fread(part.data(), sizeof(uint64_t), samples, in) == samples)
    {
        data.insert(data.end(), part.begin(), part.end());
    }
    fclose(in);
    const size_t count = data.size() / samples;
    std::vector<Reception> results(count);
    onAllCores(count, [&] { return std::make_unique<RecordingDecoder>(offset_mhz); },
               [&](auto& decoder, size_t n) { results[n] = decoder->decode(&data[n * samples], samples, std::nullopt); });
    for (size_t n = 0; n < count; n++)
    {
        const Reception& r = results[n];
        printf("%zu %.2f %.2f %.3f %.1f %.0f %.0f", n, r.repetition, r.pilots, r.offset, r.burst_start, r.levels[0], r.levels[1]);
        const auto best = std::max_element(r.blocks.begin(), r.blocks.end(), [](const Block& a, const Block& b) { return a.words < b.words; });
        if (r.synced && best != r.blocks.end())
        {
            printf(" %d %d %d %d %d %.1f %d %d", best->place, best->symbols, best->bits_per_carrier, best->words, best->bits_per_carrier * kWordsPerBit, best->error_db,
                   best->complete ? 1 : 0, best->number);
        }
        printf("\n");
    }
    return 0;
}

//===================================================================================
//===================================================================================
// Computed recordings at 20 MS/s, the same ones each time. A long one is two of 819 us behind each other and holds a whole
// block, a short one 8 symbols of it.
int makeFile(const std::string& file, size_t count, int bits, double noise_db, bool whole_block)
{
    std::vector<std::vector<uint64_t>> recordings(count);
    // Made at the first use, which must not happen in several threads.
    rowOf(Layout::TwoAntennas, 0);
    dataScrambler();
    onAllCores(count, [] { return 0; }, [&](int, size_t n)
    {
        std::mt19937 random(static_cast<uint32_t>(n + 1));
        avatar_test::Content content;
        content.number = static_cast<uint8_t>(n);
        content.messages.assign(20, 7);
        content.video.resize(static_cast<size_t>(bits) * 900);
        std::generate(content.video.begin(), content.video.end(), [&] { return static_cast<uint8_t>(random()); });
        avatar_test::Conditions conditions;
        conditions.noise_db = noise_db;
        // Two whole turns in 819.2 us, so that the parts of a long recording fit together.
        conditions.carrier_error = 2441.40625;
        // Not the last block of a burst: the level is set for each part by itself, and would jump.
        const int place = static_cast<int>(n % 3);
        if (whole_block)
        {
            conditions.late_us = -150.0;
        }
        recordings[n] = avatar_test::makeRecording(content, place, bits, conditions, random);
        if (whole_block)
        {
            conditions.late_us += 819.2;
            const std::vector<uint64_t> second = avatar_test::makeRecording(content, place, bits, conditions, random);
            recordings[n].insert(recordings[n].end(), second.begin(), second.end());
        }
    });
    FILE* out = fopen(file.c_str(), "wb");
    if (out == nullptr)
    {
        return 1;
    }
    for (const std::vector<uint64_t>& recording : recordings)
    {
        fwrite(recording.data(), sizeof(uint64_t), recording.size(), out);
    }
    return fclose(out) == 0 ? 0 : 1;
}

} // namespace

//===================================================================================
//===================================================================================
// Usage: blocks decode <file> [samples of a recording] [MHz of the signal above the tuned frequency] | blocks make <file> <count> <bits> <noise dB> [whole]
int main(int argc, char** argv)
{
    const std::string mode = argc > 2 ? argv[1] : "";
    if (mode == "decode")
    {
        return decodeFile(argv[2], argc > 3 ? static_cast<size_t>(atoi(argv[3])) : 16384, argc > 4 ? atoi(argv[4]) : 10);
    }
    if (mode == "make" && argc > 5)
    {
        return makeFile(argv[2], static_cast<size_t>(atoi(argv[3])), atoi(argv[4]), atof(argv[5]), argc > 6);
    }
    if (argc > 1 && std::string(argv[1]) == "pilots")
    {
        // A line for each symbol of a burst: the places of the pilots among the carriers, each with its sign.
        for (int symbol = 0; symbol < kBurstSymbols; symbol++)
        {
            const Row& row = rowOf(Layout::TwoAntennas, symbol);
            for (size_t k = 0; k < row.pilots.size(); k++)
            {
                printf("%d %d ", row.pilots[k], row.pilot_signs[k] > 0 ? 1 : -1);
            }
            printf("\n");
        }
        return 0;
    }
    fprintf(stderr, "blocks decode <file> [samples of a recording: 16384] [offset in MHz: 10]\nblocks make <file> <count> <bits: 2, 4, 6> <noise dB> [whole]\n");
    return 2;
}
