// Records 8 symbols of all four blocks of every Avatar frame with an RTL8812BU or RTL8822BU and sends them over USB 2, see
// README.md. Without a VTX it tests how much gets lost, with one it follows the VTX and records it. Only listens.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#define _popen popen
#define _pclose pclose
#else
#include <windows.h>
#include <timeapi.h>
#endif

#include "recorder.h"

namespace
{

//===================================================================================
//===================================================================================
// Strength of each antenna: half of the time it is lower. So the beacons of the VRX do not count, which may be much
// stronger than the VTX.
std::array<double, 2> measureLevels(RealtekIqStream& stream)
{
    std::vector<double> powers[2];
    run(stream, makePieces(), [&](const RealtekIqStream::ScheduleReport&, const uint64_t* words)
    {
        for (size_t start = 0; start < kPieceWords; start += 256)
        {
            for (int antenna = 0; antenna < 2; antenna++)
            {
                const int8_t* bytes = reinterpret_cast<const int8_t*>(words + start) + 4 * antenna;
                double sums[2] = {};
                double squares = 0;
                for (size_t n = 0; n < 256; n++)
                {
                    for (int part = 0; part < 2; part++)
                    {
                        const double value = bytes[8 * n + part];
                        sums[part] += value;
                        squares += value * value;
                    }
                }
                powers[antenna].push_back(squares / 256 - (sums[0] * sums[0] + sums[1] * sums[1]) / 65536);
            }
        }
        return powers[0].size() < 32 * 160;
    });
    std::array<double, 2> levels = {};
    for (size_t antenna = 0; antenna < 2; antenna++)
    {
        std::vector<double>& those = powers[antenna];
        const auto place = those.begin() + static_cast<std::ptrdiff_t>(those.size() / 2);
        std::nth_element(those.begin(), place, those.end());
        levels[antenna] = std::sqrt(*place);
    }
    return levels;
}

//===================================================================================
//===================================================================================
// Sets the gain of each antenna by itself. A step of the index is about 1 dB less.
//
// The samples have only 8 bits, and separating the frequencies makes their rounding errors larger. So the level must be
// high: computed pieces with 6 bits per carrier need at least 16, are best at 50 and break at 80, where the peaks are cut
// off. With the same gain for both, 28 and 9, 29 % of the blocks of a real VTX were lost.
void setGains(RealtekIqStream& stream)
{
    constexpr double kLevel = 42.0;
    std::array<int, 2> gains = {0x40, 0x40};
    for (int turn = 0;; turn++)
    {
        stream.prepareRadio(gains[0], 3, 11);
        stream.setGain(1, gains[1]);
        if (turn == 6)
        {
            return;
        }
        const std::array<double, 2> levels = measureLevels(stream);
        printf("antenna A: gain 0x%02x, level %.1f; B: 0x%02x, %.1f\n", gains[0], levels[0], gains[1], levels[1]);
        bool good = true;
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            const int change = static_cast<int>(std::lround(20 * std::log10(std::max(levels[antenna], 1.0) / kLevel)));
            const int next = std::clamp(gains[antenna] + change, 0x1c, 0x54);
            good = good && std::abs(next - gains[antenna]) <= 1;
            gains[antenna] = next;
        }
        turn = good ? 5 : turn;
    }
}

//===================================================================================
//===================================================================================
// Runs the program `pieces` and returns what it prints. With WSL it needs another name for the file. The signal is
// `centre_mhz` above the frequency of the adapter.
std::string runPieces(const std::string& program, const std::string& mode, std::string file, int centre_mhz)
{
    if (program.rfind("wsl", 0) == 0)
    {
        std::replace(file.begin(), file.end(), '\\', '/');
        file = "/mnt/" + std::string(1, static_cast<char>(tolower(file[0]))) + file.substr(2);
    }
    FILE* pipe = _popen((program + " " + mode + " " + file + " " + std::to_string(centre_mhz)).c_str(), "r");
    if (pipe == nullptr)
    {
        return "";
    }
    std::string text;
    char line[512];
    while (fgets(line, sizeof(line), pipe) != nullptr)
    {
        text += line;
    }
    _pclose(pipe);
    return text;
}

//===================================================================================
//===================================================================================
// When the bursts of the VTX start, on the clock of the chip.
struct Timing
{
    double start;
    double period;
};

//===================================================================================
//===================================================================================
// Follows the VTX: takes some pieces out of the stream again and again, has the burst found in them, and moves the
// recordings.
class Follower
{
public:
    Follower(RealtekIqStream& stream, std::string program, std::string file, int centre_mhz)
        : m_stream(stream), m_program(std::move(program)), m_file(std::move(file)), m_centre_mhz(centre_mhz)
    {
    }

    // Waits for the search that still runs.
    ~Follower()
    {
        if (m_search.valid())
        {
            m_search.wait();
        }
    }

    // Whether the recordings are where they should be.
    bool aligned() const { return m_aligned; }
    int tries() const { return m_tries; }

    void add(const Piece& piece)
    {
        if (m_search.valid() && m_search.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            use(m_search.get());
        }
        if (!m_search.valid() && secondsSince(m_searched) > (m_timing ? 1.0 : 0.0))
        {
            m_pieces.push_back(piece);
            // Half a second.
            if (m_pieces.size() == 280)
            {
                m_search = std::async(std::launch::async, [this, pieces = std::move(m_pieces)]
                {
                    savePieces(m_file, pieces);
                    return runPieces(m_program, "find", m_file, m_centre_mhz);
                });
                m_pieces.clear();
            }
        }
        if (m_timing && piece.number % 4 == 0 && static_cast<int32_t>(piece.number / 4 - m_wait_until) >= 0)
        {
            steer(piece);
        }
    }

private:
    void use(const std::string& text)
    {
        m_searched = Clock::now();
        m_tries++;
        Timing timing = {};
        const size_t at = text.find("timing ");
        size_t used = 0;
        double rest = 0;
        if (at == std::string::npos || sscanf(text.c_str() + at, "timing %lf %lf %zu %lf", &timing.start, &timing.period, &used, &rest) != 4)
        {
            printf("%s", text.empty() ? "the program for the search printed nothing\n" : text.c_str());
            return;
        }
        if (m_timing)
        {
            // Over a longer time the period comes out more exactly.
            const double away = distance(m_first->start, timing.start);
            timing.period = away / std::round(away / m_timing->period);
            const double error = std::remainder(distance(m_timing->start, timing.start), m_timing->period);
            printf("bursts every %.4f us, %.1f us from where they were expected\n", timing.period / 5, error / 5);
        }
        else
        {
            m_first = timing;
            printf("found the VTX: %zu pieces, bursts every %.3f us, spread %.2f us\n", used, timing.period / 5, rest / 5);
        }
        m_timing = timing;
    }

    void steer(const Piece& piece)
    {
        // The recording starts so long after the block does: late enough for the end of the eighth symbol, and before the
        // prefix of the first one is over.
        constexpr double kInto = 6.5 * gs::avatar::kTicksPerUs;
        const double wanted = gs::avatar::kHeaderSymbols * gs::avatar::kSymbolTicks + kInto;
        double error = std::remainder(distance(m_timing->start, piece.start) - wanted, m_timing->period);
        m_aligned = std::abs(error) < 6;
        // What it will be when the chip follows.
        error += 4 * (kMeanFrame - m_timing->period);
        if (std::abs(error) < 1.5)
        {
            return;
        }
        if (error > 1000)
        {
            // Never far back: the next recording would already be over.
            error -= m_timing->period;
        }
        m_stream.steer(++m_tag == 0 ? ++m_tag : m_tag, static_cast<int32_t>(std::lround(-error)));
        // Until it shows in what arrives.
        m_wait_until = piece.number / 4 + 8;
    }

    // The clock overflows.
    static double distance(double from, double to)
    {
        return std::remainder(to - from, 4294967296.0);
    }

    RealtekIqStream& m_stream;
    const std::string m_program;
    const std::string m_file;
    const int m_centre_mhz;
    std::vector<Piece> m_pieces;
    std::future<std::string> m_search;
    Clock::time_point m_searched = {};
    std::optional<Timing> m_first;
    std::optional<Timing> m_timing;
    uint32_t m_wait_until = 0;
    uint8_t m_tag = 1;
    bool m_aligned = false;
    int m_tries = 0;
};

//===================================================================================
//===================================================================================
// Records the VTX for some time from when the recordings are aligned to it.
void recordVtx(RealtekIqStream& stream, const std::string& name, double seconds, const std::string& program, int centre_mhz)
{
    setGains(stream);
    const std::string file = name + "_pieces.bin";
    {
        Follower follower(stream, program, name + "_find.bin", centre_mhz);
        Losses losses;
        FILE* out = fopen(file.c_str(), "wb");
        if (out == nullptr)
        {
            throw std::runtime_error("cannot write " + file);
        }
        std::unique_ptr<FILE, int (*)(FILE*)> closing(out, fclose);
        std::optional<Clock::time_point> start;
        auto piece = std::make_unique<Piece>();
        run(stream, makePieces(), [&](const RealtekIqStream::ScheduleReport& report, const uint64_t* words)
        {
            piece->number = report.half & 0xffffff;
            piece->start = report.start;
            piece->steering = report.steering;
            piece->sent = report.sent;
            std::copy(words, words + kPieceWords, piece->words);
            follower.add(*piece);
            if (!start)
            {
                if (follower.aligned() && piece->number % 4 == 3)
                {
                    start = Clock::now();
                    printf("aligned, recording for %.0f s\n", seconds);
                }
                else if (follower.tries() == 15 && !follower.aligned())
                {
                    throw std::runtime_error("no VTX found");
                }
                return true;
            }
            losses.add(report, words);
            if (fwrite(piece.get(), sizeof(Piece), 1, out) != 1)
            {
                throw std::runtime_error("cannot write " + file);
            }
            return secondsSince(*start) < seconds;
        });
        losses.print();
    }
    printf("recorded, the VTX can be switched off\n%s", runPieces(program, "decode", file, centre_mhz).c_str());
}

//===================================================================================
//===================================================================================
// Counts what gets lost, without a VTX.
void test(RealtekIqStream& stream, double seconds)
{
    stream.prepareRadio(0x1c, 3, 11);
    Losses losses;
    const auto start = Clock::now();
    run(stream, makePieces(), [&](const RealtekIqStream::ScheduleReport& report, const uint64_t* words)
    {
        losses.add(report, words);
        return secondsSince(start) < seconds;
    });
    losses.print();
}

//===================================================================================
//===================================================================================
// Whether the gain counts in frames without a beacon, without a VTX: the level of the noise has to fall with each line.
void testGain(RealtekIqStream& stream)
{
    for (const int gain : {0x1c, 0x28, 0x34, 0x40, 0x54})
    {
        stream.prepareRadio(gain, 3, 11);
        const std::array<double, 2> levels = measureLevels(stream);
        printf("gain 0x%02x: level %.1f and %.1f\n", static_cast<unsigned>(gain), levels[0], levels[1]);
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Usage: full test [seconds] | full record <channel in MHz> <whole path for the files, without spaces> <the program pieces> [seconds]
int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    timeBeginPeriod(1);                               // or the start of the radio takes 46 s
#endif
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool recording = mode == "record" && argc > 4;
    const int mhz = recording ? atoi(argv[2]) : 5735;
    const char* length = recording ? (argc > 5 ? argv[5] : "15") : (argc > 2 ? argv[2] : "20");
    const double seconds = atof(length);
    const gs::avatar::Channel* channel = gs::avatar::findChannel(mhz);
    if ((!recording && mode != "test" && mode != "gain") || seconds < 1 || seconds > 60 || channel == nullptr)
    {
        printf("full test [seconds, 1 to 60: 20]\nfull gain\nfull record <5735, 5770, 5805, 5839> <whole path for the files> <the program pieces> [seconds: 15]\n");
        return 2;
    }
    try
    {
        Adapter adapter(selected(*channel));
        if (recording)
        {
            recordVtx(adapter.stream(), argv[3], seconds, argv[4], channel->videoOffsetMhz());
        }
        else if (mode == "gain")
        {
            testGain(adapter.stream());
        }
        else
        {
            test(adapter.stream(), seconds);
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        printf("error: %s\n", error.what());
        return 1;
    }
}
