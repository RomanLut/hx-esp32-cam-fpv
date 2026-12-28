// Evaluates the recordings of `full record`, or computes such recordings, see README.md.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "avatar_decoder.h"
#include "avatar_test_signal.h"
#include "avatar_unfolder.h"
#include "pieces.h"

namespace
{

using namespace gs::avatar;

static_assert(kPieceWords == Unfolder::kWords);
// The decoder's samples are 50 ns long.
constexpr double kTicksPerSample = 0.25;
// Length of a frame of a VTX that nobody sends beacons to.
constexpr double kFrame = 35815.275;
// The signal is so far above the frequency of the adapter.
int s_centre_mhz = 0;
// What the VTX was asked for, or 0.
int s_asked_bits = 0;

//===================================================================================
//===================================================================================
// Calls `work(own, n)` for each number below `count`, on all cores. Each thread gets its own object from `make`.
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
std::vector<Piece> load(const std::string& file)
{
    FILE* in = fopen(file.c_str(), "rb");
    if (in == nullptr)
    {
        fprintf(stderr, "cannot read %s\n", file.c_str());
        exit(1);
    }
    fseek(in, 0, SEEK_END);
    std::vector<Piece> pieces(static_cast<size_t>(ftell(in)) / sizeof(Piece));
    rewind(in);
    if (fread(pieces.data(), sizeof(Piece), pieces.size(), in) != pieces.size())
    {
        exit(1);
    }
    fclose(in);
    return pieces;
}

//===================================================================================
//===================================================================================
// Decodes all pieces, and gives the error of the carrier.
std::vector<Reception> decodeAll(const std::vector<Piece>& pieces, double& offset)
{
    struct Decoder
    {
        std::unique_ptr<RecordingDecoder> decoder = std::make_unique<RecordingDecoder>(s_centre_mhz);
        std::optional<double> offset;
    };
    std::vector<Reception> results(pieces.size());
    onAllCores(pieces.size(), [] { return Decoder(); }, [&](Decoder& own, size_t n)
    {
        if (s_asked_bits != 0)
        {
            own.decoder->expectBits(s_asked_bits);
        }
        results[n] = own.decoder->decodePiece(pieces[n].words, own.offset, std::nullopt);
        if (results[n].synced)
        {
            own.offset = results[n].offset;
        }
    });
    std::vector<double> offsets;
    for (const Reception& result : results)
    {
        if (result.synced)
        {
            offsets.push_back(result.offset);
        }
    }
    if (!offsets.empty())
    {
        std::nth_element(offsets.begin(), offsets.begin() + static_cast<ptrdiff_t>(offsets.size() / 2), offsets.end());
        offset = offsets[offsets.size() / 2];
    }
    return results;
}

//===================================================================================
//===================================================================================
// When the bursts start: a line through the times at which they were found.
struct Timing
{
    bool found = false;
    uint32_t start = 0;                               // of one burst, on the clock of the chip
    double part = 0.0;                                // the rest of that
    double period = kFrame;
    size_t used = 0;
    double rest = 0.0;                                // root mean square of the distances
};

Timing fitTiming(const std::vector<Piece>& pieces, const std::vector<Reception>& results)
{
    Timing timing;
    std::vector<std::array<double, 2>> points;        // number of the frame, place in it
    std::optional<double> first;
    const uint32_t zero = pieces.empty() ? 0 : pieces[0].start;
    for (size_t n = 0; n < pieces.size(); n++)
    {
        // The second and the fourth piece begin with some words of the end of the one before.
        const uint32_t number = pieces[n].number % 4;
        if (!results[n].synced || number % 2 != 0)
        {
            continue;
        }
        const double time = static_cast<double>(static_cast<int32_t>(pieces[n].start - zero)) + kPieceStarts[number] + results[n].burst_start * kTicksPerSample;
        first = first ? first : time;
        const double frame = std::round((time - *first) / kFrame);
        points.push_back({frame, time - *first - frame * kFrame});
    }
    if (points.size() < 20)
    {
        return timing;
    }
    // The first one may itself be wrong.
    std::vector<double> places;
    for (const auto& point : points)
    {
        places.push_back(point[1]);
    }
    std::nth_element(places.begin(), places.begin() + static_cast<ptrdiff_t>(places.size() / 2), places.end());
    double at = places[places.size() / 2];
    double slope = 0.0;
    for (const double limit : {1000.0, 500.0, 100.0, 30.0, 15.0, 15.0})
    {
        double n = 0, x = 0, y = 0, xx = 0, xy = 0, rest = 0;
        for (const auto& [frame, place] : points)
        {
            const double away = place - at - slope * frame;
            if (std::abs(away) < limit)
            {
                n++;
                x += frame;
                y += place;
                xx += frame * frame;
                xy += frame * place;
                rest += away * away;
            }
        }
        if (n < 20 || n * xx - x * x <= 0)
        {
            return timing;
        }
        slope = (n * xy - x * y) / (n * xx - x * x);
        at = (y - slope * x) / n;
        timing.used = static_cast<size_t>(n);
        timing.rest = std::sqrt(rest / n);
    }
    timing.found = timing.used * 2 > points.size();
    timing.period = kFrame + slope;
    const double start = *first + at;
    timing.start = zero + static_cast<uint32_t>(static_cast<int32_t>(std::floor(start)));
    timing.part = start - std::floor(start);
    return timing;
}

//===================================================================================
//===================================================================================
// For the recorder: prints the start of a burst, the period, how many pieces that comes from, and their spread, times in
// fifths of a microsecond.
int find(const std::string& file)
{
    const std::vector<Piece> pieces = load(file);
    double offset = 0.0;
    const std::vector<Reception> results = decodeAll(pieces, offset);
    const Timing timing = fitTiming(pieces, results);
    if (!timing.found)
    {
        const long synced = std::count_if(results.begin(), results.end(), [](const Reception& r) { return r.synced; });
        printf("nothing found, signal in %ld of %zu pieces\n", synced, pieces.size());
        return 1;
    }
    printf("timing %.2f %.4f %zu %.2f\n", timing.start + timing.part, timing.period, timing.used, timing.rest);
    return 0;
}

//===================================================================================
//===================================================================================
// A line for each piece: its number, start, levels, pilots, offset, start of the burst, and of its block the right words, all
// words, error, whether it is complete, and its number in the stream.
int list(const std::string& file)
{
    const std::vector<Piece> pieces = load(file);
    double offset = 0.0;
    const std::vector<Reception> results = decodeAll(pieces, offset);
    for (size_t n = 0; n < pieces.size(); n++)
    {
        const Reception& r = results[n];
        const auto own = std::find_if(r.blocks.begin(), r.blocks.end(), [&](const Block& block) { return block.place == static_cast<int>(pieces[n].number % 4); });
        const Block block = own != r.blocks.end() ? *own : Block();
        printf("%u %u %.0f %.0f %.3f %.3f %.1f %d %d %.1f %d %d\n", pieces[n].number, pieces[n].start, r.levels[0], r.levels[1], r.pilots, r.offset, r.burst_start,
               block.words, block.bits_per_carrier * kWordsPerBit, block.error_db, block.complete ? 1 : 0, block.number);
    }
    return 0;
}

//===================================================================================
//===================================================================================
// How many of the blocks came through.
int evaluate(const std::string& file)
{
    const std::vector<Piece> pieces = load(file);
    double offset = 0.0;
    const std::vector<Reception> results = decodeAll(pieces, offset);
    const Timing timing = fitTiming(pieces, results);
    struct Count
    {
        int pieces = 0;
        int synced = 0;
        int tried = 0;
        int complete = 0;
        double error = 0.0;
    };
    std::array<Count, 4> places;
    std::map<int, Count> starts;
    std::map<uint32_t, int> frames;
    std::map<int, int> bits;
    for (size_t n = 0; n < pieces.size(); n++)
    {
        const uint32_t number = pieces[n].number;
        Count& count = places[number % 4];
        count.pieces++;
        frames.try_emplace(number / 4, 0);
        if (!results[n].synced)
        {
            continue;
        }
        count.synced++;
        const auto own = std::find_if(results[n].blocks.begin(), results[n].blocks.end(), [number](const Block& block) { return block.place == static_cast<int>(number % 4); });
        // How long after the start of the block the recording started, if that is only a little.
        const double late = -results[n].burst_start / 20.0 - (kHeaderSymbols + kBlockSymbols * static_cast<int>(number % 4) + kFirstSymbols[number % 4]) * kSymbolUs;
        Count* start = std::abs(late) < 15.0 ? &starts[static_cast<int>(std::floor(late))] : nullptr;
        if (start != nullptr)
        {
            start->pieces++;
        }
        if (own == results[n].blocks.end())
        {
            continue;
        }
        for (Count* to : {&count, start})
        {
            if (to != nullptr)
            {
                to->tried++;
                to->complete += own->complete ? 1 : 0;
                to->error += own->error_db;
            }
        }
        bits[own->bits_per_carrier]++;
        frames[number / 4] += own->complete ? 1 : 0;
    }
    if (timing.found)
    {
        printf("bursts every %.3f us, carrier off by %.3f of 10.9 kHz, times spread by %.2f us\n", timing.period / 5, offset, timing.rest / 5);
    }
    for (size_t k = 0; k < 4; k++)
    {
        const Count& c = places[k];
        printf("block %zu: %d pieces, signal in %d, 8 symbols in %d, complete %d, points %.1f dB\n", k, c.pieces, c.synced, c.tried, c.complete, c.error / std::max(c.tried, 1));
    }
    printf("start of the piece after that of the first symbol, in us:\n");
    for (const auto& [late, c] : starts)
    {
        printf("  %3d: %d pieces, 8 symbols in %d, complete %d\n", late, c.pieces, c.tried, c.complete);
    }
    std::array<int, 5> whole = {};
    for (const auto& [frame, complete] : frames)
    {
        whole[static_cast<size_t>(complete)]++;
    }
    printf("frames with 0, 1, 2, 3, 4 blocks: %d %d %d %d %d\n", whole[0], whole[1], whole[2], whole[3], whole[4]);
    printf("bits per carrier:");
    for (const auto& [value, count] : bits)
    {
        printf(" %d in %d", value, count);
    }
    printf("\n");
    return 0;
}

//===================================================================================
//===================================================================================
// Computes pieces of a VTX whose clock is wrong by 10 ppm. The first piece of a frame starts `late` us after the start of
// block 0. `level` is the root mean square of the samples of antenna A.
int make(const std::string& file, size_t frames, int bits, double noise_db, double late, double level)
{
    const double period = kFrame * (1 + 10e-6);
    constexpr uint32_t kZero = 4294000000u;           // the clock overflows on the way
    rowOf(Layout::TwoAntennas, 0);
    dataScrambler();
    std::vector<Piece> pieces(frames * 4);
    onAllCores(pieces.size(), [] { return 0; }, [&](int, size_t n)
    {
        std::mt19937 random(static_cast<uint32_t>(n + 1));
        const size_t frame = n / 4;
        const size_t number = n % 4;
        // The chip keeps its times to a microsecond.
        const double exact = static_cast<double>(frame) * period;
        const double wrong = std::uniform_real_distribution<double>(-2.5, 2.5)(random);
        const double start = std::floor(static_cast<double>(frame) * period + 0.5);
        Piece& piece = pieces[n];
        piece.number = static_cast<uint32_t>(n);
        piece.start = kZero + static_cast<uint32_t>(start);
        // Of the second and the fourth piece some words are missing, or the end of the piece before is there too.
        const int early = number % 2 != 0 ? std::uniform_int_distribution<int>(-4, 6)(random) : 0;
        const double into = (start - exact + kPieceStarts[number] + wrong) / 5.0 + late - early / 10.0;
        const int place = std::clamp(static_cast<int>(std::floor((into + 50.0) / (kBlockSymbols * kSymbolUs))), 0, 3);
        avatar_test::Content content;
        content.number = static_cast<uint8_t>(n);
        content.messages.assign(20, 7);
        content.video.resize(static_cast<size_t>(bits) * 900);
        std::generate(content.video.begin(), content.video.end(), [&] { return static_cast<uint8_t>(random()); });
        avatar_test::Conditions conditions;
        conditions.offset_mhz = s_centre_mhz;
        conditions.carrier_error = 7000.0;
        conditions.noise_db = noise_db;
        conditions.late_us = into - place * kBlockSymbols * kSymbolUs;
        // makePiece() takes a fifth of it.
        conditions.level = static_cast<float>(5 * level);
        const std::vector<uint64_t> words = avatar_test::makePiece(content, place, bits, conditions, random);
        std::copy(words.begin(), words.end(), piece.words);
        std::generate_n(piece.words, std::max(early, 0), [&] { return static_cast<uint64_t>(random() & 0x1f1f1f1f) * 0x100000001ull; });
    });
    FILE* out = fopen(file.c_str(), "wb");
    if (out == nullptr || fwrite(pieces.data(), sizeof(Piece), pieces.size(), out) != pieces.size())
    {
        return 1;
    }
    return fclose(out) == 0 ? 0 : 1;
}

} // namespace

//===================================================================================
//===================================================================================
int main(int argc, char** argv)
{
    const std::string mode = argc > 2 ? argv[1] : "";
    if (argc > 3 && mode != "make")
    {
        s_centre_mhz = atoi(argv[3]);
        s_asked_bits = argc > 4 ? atoi(argv[4]) : 0;
    }
    if (mode == "find")
    {
        return find(argv[2]);
    }
    if (mode == "decode")
    {
        return evaluate(argv[2]);
    }
    if (mode == "list")
    {
        return list(argv[2]);
    }
    if (mode == "make" && argc > 6)
    {
        s_centre_mhz = argc > 8 ? atoi(argv[8]) : 0;
        return make(argv[2], static_cast<size_t>(atoi(argv[3])), atoi(argv[4]), atof(argv[5]), atof(argv[6]), argc > 7 ? atof(argv[7]) : 26.0);
    }
    fprintf(stderr, "pieces find|decode|list <file> [MHz of the signal above the frequency of the adapter: 0] [bits the VTX was asked for]\npieces make <file> <frames> <bits: 2, 4, 6> <noise dB> <start in us after block 0> [level: 26] [MHz: 0]\n");
    return 2;
}
