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
#include "recording_reader.h"

using gs::analog::AnalogDecoder;

namespace
{

//===================================================================================
//===================================================================================
// Processor time of this thread, or of all threads, in seconds.
double processorSeconds([[maybe_unused]] bool all_threads)
{
#ifdef _WIN32
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
#else
    timespec time = {};
    clock_gettime(all_threads ? CLOCK_PROCESS_CPUTIME_ID : CLOCK_THREAD_CPUTIME_ID, &time);
    return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
#endif
}

} // namespace

//===================================================================================
//===================================================================================
// Usage: decoder_bench <recording> [rounds] [picture prefix] [color] [threads] [rate]
int main(int argc, char** argv)
{
    if (argc < 2)
    {
        printf("decoder_bench <recording> [rounds] [picture prefix or -] [color or -] [threads, 1 to 3] [10 for 10 MS/s, which a recording of the ground station says itself, or pairs]\n");
        return 2;
    }
    // Block by block, as a recording of the ground station has up to 3.6 GB.
    RecordingReader recording(argv[1]);
    if (!recording.next())
    {
        printf("cannot read %s\n", argv[1]);
        return 1;
    }
    const int rounds = argc > 2 ? atoi(argv[2]) : 1;
    const bool pictures = argc > 3 && std::string(argv[3]) != "-";
    const bool colour = argc > 4 && std::string(argv[4]) == "color";
    const int threads = argc > 5 ? atoi(argv[5]) : 1;
    const bool fine = (argc > 6 && atoi(argv[6]) == 10) || recording.samplesPerSecond() == 10000000;
    const bool pairs = argc > 6 && std::string(argv[6]) == "pairs";
    constexpr size_t kBank = RecordingReader::kBlock;
    size_t blocks = 0;
    uint32_t lost = 0;
    uint32_t restarts = 0;
    uint32_t both_antennas = 0;
    int least_gain = 0;
    int most_gain = 255;
    double total = 0;
    // The search for the lines runs once, so it is kept apart from the blocks after it.
    double worst_search = 0;
    double worst = 0;
    double drawing = 0;
    const double before = processorSeconds(true);
    const auto clock_before = std::chrono::steady_clock::now();
    std::vector<uint8_t> rgba(16 * AnalogDecoder::kMaxWidth * AnalogDecoder::kMaxHeight);
    uint32_t fields = 0;
    AnalogDecoder::Stats stats;
    for (int round = 0; round < rounds; round++)
    {
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
        {
            fields++;
            const double start = processorSeconds(false);
            gs::analog::drawField(field, rgba.data());
            drawing += processorSeconds(false) - start;
            if (pictures && round == 0)
            {
                std::ofstream out(std::string(argv[3]) + "_" + std::to_string(field.number) + ".ppm", std::ios::binary);
                out << "P6\n" << field.width << " " << field.height << "\n255\n";
                for (size_t n = 0; n < static_cast<size_t>(field.width * field.height); n++)
                {
                    out.write(reinterpret_cast<const char*>(&rgba[4 * n]), 3);
                }
            }
        }, threads, nullptr, pairs  ? AnalogDecoder::Rate::Paired
                              : fine ? AnalogDecoder::Rate::Fine
                                     : AnalogDecoder::Rate::Normal);
        decoder.setColour(colour);
        recording.rewind();
        while (recording.next())
        {
            blocks++;
            if (recording.isNewRun())
            {
                decoder.reset();
            }
            if (recording.lost() > 0)
            {
                decoder.skip(uint64_t{recording.lost()} * kBank);
            }
            if (round == 0 && recording.hasHeaders())
            {
                lost += recording.lost();
                restarts += recording.isNewRun() ? 1 : 0;
                both_antennas += recording.header().both_antennas;
                // A higher index is less gain.
                least_gain = std::max<int>(least_gain, recording.header().gain[0]);
                most_gain = std::min<int>(most_gain, recording.header().gain[0]);
            }
            const uint32_t lines_before = decoder.stats().lines;
            const double start = processorSeconds(false);
            decoder.push(recording.samples(), kBank);
            const double spent = processorSeconds(false) - start;
            total += spent;
            double& longest = lines_before == 0 ? worst_search : worst;
            longest = std::max(longest, spent);
        }
        stats = decoder.stats();
        decoder.finish();
    }
    const double all = processorSeconds(true) - before;
    const double clock = std::chrono::duration<double>(std::chrono::steady_clock::now() - clock_before).count();
    const double signal = static_cast<double>(blocks * kBank) / (fine ? 10e6 : 5e6);
    if (recording.hasHeaders())
    {
        printf("recorded by a ground station with an RTL88%s on %d MHz: %u blocks lost, %u restarts, both antennas in %.0f %% of the blocks, gain index of antenna A %#x to %#x\n",
               recording.header().rtl8822e != 0 ? "12EU" : "x2BU", recording.header().channel_mhz, lost, restarts, 100.0 * both_antennas * rounds / static_cast<double>(blocks), most_gain, least_gain);
    }
    printf("%.2f s of signal, %u fields (%.1f per second), %u of %u lines good, acquired %u times\n", signal, fields, fields / signal,
           stats.good_lines, stats.lines, stats.acquisitions);
    printf("%s, line %.4f us, sync %.2f MHz, skew %.0f ns, SNR %.1f dB\n", stats.pal ? "PAL" : "NTSC", static_cast<double>(stats.period_us), static_cast<double>(stats.sync_depth_mhz), static_cast<double>(stats.skew_ns), static_cast<double>(stats.snr_db));
    if (colour)
    {
        printf("burst %.2f MHz, %.1f times the power of the noise, %.0f %% of the colour shown\n", static_cast<double>(stats.burst_mhz), static_cast<double>(stats.burst_snr), static_cast<double>(100 * stats.colour));
    }
    printf("drawing the pictures %.1f %% of one core, included below unless pictures are written\n", 100 * drawing / signal);
    printf("processor time %.1f %% of one core, longest block %.2f ms, %.2f ms while searching (a block lasts %.2f ms)\n",
           100 * total / signal, 1000 * worst, 1000 * worst_search, fine ? 0.82 : 1.64);
    if (threads > 1)
    {
        // The first thread waits when the others are behind, so the clock shows whether both keep up.
        printf("the other threads %.1f %% of one core, all took %.1f %% of the time of the signal\n", 100 * (all - total) / signal, 100 * clock / signal);
    }
    return 0;
}
