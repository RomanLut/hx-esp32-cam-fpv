// Runs AnalogDecoder over a recording and measures what it costs, see README.md.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

#include "gs_analog_decoder.h"

using gs::analog::AnalogDecoder;

namespace
{

//===================================================================================
//===================================================================================
// Processor time of this thread in seconds.
double threadSeconds()
{
#ifdef _WIN32
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
#else
    timespec time = {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
    return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
#endif
}

} // namespace

//===================================================================================
//===================================================================================
// Usage: decoder_bench <recording> [rounds] [picture prefix] [color]
int main(int argc, char** argv)
{
    if (argc < 2)
    {
        printf("decoder_bench <recording> [rounds] [picture prefix or -] [color]\n");
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
    std::vector<uint64_t> samples(file ? static_cast<size_t>(file.tellg()) / 8 : 0);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(samples.data()), static_cast<std::streamsize>(samples.size() * 8));
    if (samples.empty())
    {
        printf("cannot read %s\n", argv[1]);
        return 1;
    }
    const int rounds = argc > 2 ? atoi(argv[2]) : 1;
    const bool pictures = argc > 3 && std::string(argv[3]) != "-";
    const bool colour = argc > 4 && std::string(argv[4]) == "color";
    constexpr size_t kBank = 8192;
    double total = 0;
    // The search for the lines runs once, so it is kept apart from the blocks after it.
    double worst_search = 0;
    double worst = 0;
    double drawing = 0;
    std::vector<uint8_t> rgba(4 * AnalogDecoder::kMaxWidth * AnalogDecoder::kMaxHeight);
    uint32_t fields = 0;
    AnalogDecoder::Stats stats;
    for (int round = 0; round < rounds; round++)
    {
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
        {
            fields++;
            const double start = threadSeconds();
            gs::analog::drawField(field, rgba.data());
            drawing += threadSeconds() - start;
            if (pictures && round == 0)
            {
                std::ofstream out(std::string(argv[3]) + "_" + std::to_string(field.number) + ".ppm", std::ios::binary);
                out << "P6\n" << field.width << " " << field.height << "\n255\n";
                for (size_t n = 0; n < static_cast<size_t>(field.width * field.height); n++)
                {
                    out.write(reinterpret_cast<const char*>(&rgba[4 * n]), 3);
                }
            }
        });
        decoder.setColour(colour);
        for (size_t n = 0; n + kBank <= samples.size(); n += kBank)
        {
            const uint32_t lines_before = decoder.stats().lines;
            const double start = threadSeconds();
            decoder.push(&samples[n], kBank);
            const double spent = threadSeconds() - start;
            total += spent;
            double& longest = lines_before == 0 ? worst_search : worst;
            longest = std::max(longest, spent);
        }
        stats = decoder.stats();
    }
    const double signal = static_cast<double>(samples.size() / kBank * kBank) / 5e6 * rounds;
    printf("%.2f s of signal, %u fields (%.1f per second), %u of %u lines good, acquired %u times\n", signal, fields, fields / signal,
           stats.good_lines, stats.lines, stats.acquisitions);
    printf("%s, line %.4f us, sync %.2f MHz, skew %.0f ns, SNR %.1f dB\n", stats.pal ? "PAL" : "NTSC", static_cast<double>(stats.period_us), static_cast<double>(stats.sync_depth_mhz), static_cast<double>(stats.skew_ns), static_cast<double>(stats.snr_db));
    if (colour)
    {
        printf("burst %.2f MHz, %.1f times the power of the noise, %.0f %% of the colour shown\n", static_cast<double>(stats.burst_mhz), static_cast<double>(stats.burst_snr), static_cast<double>(100 * stats.colour));
    }
    printf("drawing the pictures %.1f %% of one core, included below unless pictures are written\n", 100 * drawing / signal);
    printf("processor time %.1f %% of one core, longest block %.2f ms, %.2f ms while searching (a block lasts 1.64 ms)\n",
           100 * total / signal, 1000 * worst, 1000 * worst_search);
    return 0;
}
