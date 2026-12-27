// Test of gapless sample streaming from an RTL8812BU, RTL8822BU or RTL8812EU over USB 2, see README.md.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <libusb.h>
#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

#include "gs_analog_decoder.h"
#include "realtek_iq_stream.h"
#include "realtek_usb_speed.h"
#include "UsbOpen.h"
#include "WiFiDriver.h"

namespace
{

using gs::analog::AnalogDecoder;

constexpr uint32_t kBankSize = RealtekIqStream::kBankSize;
// Where the banks lie in the packet memory.
constexpr uint32_t kRing = 0x20000;

using Report = RealtekIqStream::Report;

//===================================================================================
//===================================================================================
// Handles the USB events of a context on a thread of its own.
class EventThread
{
public:
    explicit EventThread(libusb_context* context)
        : m_thread([this, context]
          {
              while (!m_stopping)
              {
                  timeval timeout = {0, 50000};
                  libusb_handle_events_timeout_completed(context, &timeout, nullptr);
              }
          })
    {
#ifdef _WIN32
        SetThreadPriority(m_thread.native_handle(), THREAD_PRIORITY_HIGHEST);
#endif
    }

    ~EventThread()
    {
        m_stopping = true;
        m_thread.join();
    }

private:
    std::atomic<bool> m_stopping = {false};
    std::thread m_thread;
};

//===================================================================================
//===================================================================================
// Waits until so many banks are there or none has come for a second.
void waitForBanks(const RealtekIqStream& stream, uint32_t banks)
{
    uint32_t seen = 0;
    auto changed = std::chrono::steady_clock::now();
    while (stream.banks() < banks)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        stream.check();
        const auto now = std::chrono::steady_clock::now();
        if (stream.banks() != seen)
        {
            seen = stream.banks();
            changed = now;
        }
        else if (now - changed > std::chrono::seconds(1))
        {
            break;
        }
    }
    printf("banks %u of %u, %u packets in no bank\n", stream.banks(), banks, stream.strayPackets());
}

//===================================================================================
//===================================================================================
// Reports of the first banks. Returns fewer if one is missing.
std::vector<Report> copyReports(const RealtekIqStream& stream)
{
    std::vector<Report> reports;
    while (reports.size() < stream.banks() && stream.report(static_cast<uint32_t>(reports.size())).sequence == reports.size())
    {
        reports.push_back(stream.report(static_cast<uint32_t>(reports.size())));
    }
    return reports;
}

//===================================================================================
//===================================================================================
// Prints how punctual the program was. Returns false if a bank was overwritten while it was sent.
bool printTiming(const std::vector<Report>& reports, double period_us)
{
    int worst_late = 0;
    int worst_send = 0;
    size_t delayed = 0;
    size_t overrun = 0;
    // A bank that is still being sent when the analyzer comes back to it loses samples.
    size_t collided = 0;
    std::vector<int> times;
    for (const Report& report : reports)
    {
        const int send = static_cast<int>(report.last_packet_us - report.due_us);
        worst_late = std::max(worst_late, report.late_us);
        worst_send = std::max(worst_send, send);
        times.push_back(send - report.late_us);
        collided += send > period_us ? 1 : 0;
        delayed += report.late_us > 2 ? 1 : 0;
        // The headers of a bank take about 50 us and must be in before the analyzer comes back.
        overrun += report.late_us > period_us - 150 ? 1 : 0;
    }
    printf("bank time %.1f us, %zu of %zu banks started late, by up to %d us, sent after up to %d us, overrun banks %zu\n", period_us, delayed, reports.size(), worst_late,
           worst_send, overrun);
    if (!times.empty())
    {
        std::sort(times.begin(), times.end());
        printf("sending takes %d us in half of the banks, %d us in 95 %% of them, %d us at most; %zu banks not sent in time\n", times[times.size() / 2],
               times[times.size() * 95 / 100], times.back(), collided);
    }
    return overrun == 0;
}

//===================================================================================
//===================================================================================
// Sends a known pattern: finds errors of the transport without the radio, and its highest speed.
bool testTransport(libusb_context* context, libusb_device_handle* handle, RealtekIqChip chip, uint32_t banks)
{
    std::vector<uint8_t> pattern(2 * kBankSize);
    uint32_t random = 1;
    for (uint8_t& byte : pattern)
    {
        random = random * 1664525 + 1013904223;
        byte = static_cast<uint8_t>(random >> 24);
    }
    RealtekIqStream stream(context, handle, chip, banks);
    stream.prepareRadio(0x20, 4, 0);
    stream.writeMemory(kRing, pattern.data(), static_cast<uint32_t>(pattern.size()));
    RealtekIqStream::Settings settings;
    settings.period_us = 1;                           // as fast as it goes
    settings.period_fifths = 0;
    settings.latest_us = 0x7fffffff;
    settings.banks = banks;
    settings.arm = 0;
    settings.raw = true;
    stream.start(settings);
    waitForBanks(stream, banks);
    const std::vector<Report> reports = copyReports(stream);
    size_t wrong = 0;
    for (uint32_t bank = 0; bank < stream.banks(); bank++)
    {
        const uint8_t* got = stream.bank(bank);
        const uint8_t* want = &pattern[bank % 2 * kBankSize];
        for (uint32_t n = 0; n < kBankSize; n++)
        {
            // From the third bank on the headers of the round before are in the memory.
            wrong += got[n] != want[n] && !(bank >= 2 && stream.isOverwritten(n)) ? 1 : 0;
        }
    }
    double speed = 0;
    if (reports.size() > 1)
    {
        speed = static_cast<double>(reports.size() - 1) * kBankSize / (reports.back().last_packet_us - reports.front().last_packet_us);
    }
    const bool ok = reports.size() == banks && wrong == 0;
    printf("pattern: %s, %zu wrong bytes, %.1f MB/s (5 MS/s needs 40.0)\n", ok ? "OK" : "FAILED", wrong, speed);
    return ok;
}

//===================================================================================
//===================================================================================
// Records samples to a file: 8 bytes each, antenna A in bits 0-23 and B in 24-47, I and Q of 12 bits.
bool record(libusb_context* context, libusb_device_handle* handle, RealtekIqChip chip, double seconds, int gain_index, int rate, int source, const std::string& file,
            const std::vector<std::string>& changes)
{
    const uint32_t period_fifths = 512u << rate;      // 8192 samples at 80 MS/s >> rate, in 1/5 us
    const uint32_t banks = static_cast<uint32_t>(seconds * 5e6 / period_fifths);
    RealtekIqStream stream(context, handle, chip, banks);
    stream.prepareRadio(gain_index, rate, source);
    for (const std::string& change : changes)         // register=value/mask, all hexadecimal
    {
        unsigned reg = 0;
        unsigned value = 0;
        unsigned mask = 0;
        if (sscanf(change.c_str(), "%x=%x/%x", &reg, &value, &mask) != 3)
        {
            throw std::runtime_error("not register=value/mask: " + change);
        }
        const uint32_t before = stream.get<uint32_t>(static_cast<uint16_t>(reg));
        stream.update<uint32_t>(static_cast<uint16_t>(reg), mask, value);
        printf("register %04x: %08x -> %08x\n", reg, before, stream.get<uint32_t>(static_cast<uint16_t>(reg)));
    }
    RealtekIqStream::Settings settings = RealtekIqStream::Settings::forRate(rate);
    settings.banks = banks;
    stream.start(settings);
    waitForBanks(stream, banks);
    const std::vector<Report> reports = copyReports(stream);
    const bool ok = printTiming(reports, period_fifths / 5.0) && reports.size() == banks;

    // A stopped analyzer would send the same ring again and again.
    size_t stale = 0;
    for (uint32_t bank = 2; bank < stream.banks(); bank++)
    {
        const uint8_t* now = stream.bank(bank);
        const uint8_t* before = stream.bank(bank - 2);
        size_t same = 0;
        for (size_t n = 0; n < kBankSize; n += 8)
        {
            same += std::memcmp(now + n, before + n, 3) == 0 ? 1 : 0;
        }
        stale += same > kBankSize / 8 / 2 ? 1 : 0;
    }
    printf("stale banks %zu\n", stale);
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(stream.bank(0)), static_cast<std::streamsize>(stream.banks()) * kBankSize);
    out.close();
    printf("%s: %.2f s at %.1f MS/s\n", file.c_str(), stream.banks() * period_fifths / 5e6, 80.0 / (1 << rate));
    return ok && stale == 0 && out.good();
}

//===================================================================================
//===================================================================================
// Processor time in seconds, of this thread or of the whole program. Not measured on Windows.
double processorSeconds([[maybe_unused]] bool whole_program)
{
#ifdef _WIN32
    return 0;
#else
    timespec time = {};
    clock_gettime(whole_program ? CLOCK_PROCESS_CPUTIME_ID : CLOCK_THREAD_CPUTIME_ID, &time);
    return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
#endif
}

//===================================================================================
//===================================================================================
// Receives and decodes at the same time. Prints a line every 10 seconds and keeps one picture of
// each, written at the end so that the storage does not disturb the test.
bool live(libusb_context* context, libusb_device_handle* handle, RealtekIqChip chip, double seconds, int gain_index, const std::string& prefix, int source, bool fine)
{
    const int rate = fine ? 3 : 4;
    const uint32_t kSlots = fine ? 256 : 128;         // 210 ms
    const uint32_t kInterval = fine ? 12200 : 6100;   // 10 s
    const double kBankMs = fine ? 0.8192 : 1.6384;
    const uint32_t banks = static_cast<uint32_t>(seconds * 1000 / kBankMs);
    RealtekIqStream stream(context, handle, chip, kSlots);
    stream.prepareRadio(gain_index, rate, source);
    printf("%s\n", source == 4 ? "both antennas" : chip == RealtekIqChip::Rtl8822E ? "antenna A twice" : "antenna A only");

    std::atomic<bool> ended = {false};
    uint32_t skipped = 0;
    uint32_t stale = 0;
    uint32_t lost = 0;
    uint32_t fields = 0;
    double longest_delay = 0;
    uint32_t most_waiting = 0;
    AnalogDecoder::Stats stats;
    std::vector<std::vector<uint8_t>> pictures;
    std::vector<Report> reports;
    reports.reserve(banks);
    int picture_width = 0;
    int picture_height = 0;
    std::thread decoding([&]
    {
        bool want_picture = false;
        AnalogDecoder decoder([&](const AnalogDecoder::Field& field)
        {
            fields++;
            if (want_picture)
            {
                std::vector<uint8_t>& picture = pictures.emplace_back(static_cast<size_t>(4 * field.width * field.height));
                gs::analog::drawField(field, picture.data());
                picture_width = field.width;
                picture_height = field.height;
                want_picture = false;
            }
        }, false, nullptr, fine ? AnalogDecoder::Rate::Fine : AnalogDecoder::Rate::Normal);
        decoder.setColour(true);
        uint32_t next = 0;
        uint32_t expected_sequence = 0;
        uint32_t interval_fields = 0;
        uint32_t interval_waiting = 0;
        double interval_delay = 0;
        double delay_sum = 0;
        double thread_before = processorSeconds(false);
        double program_before = processorSeconds(true);
        while (true)
        {
            const uint32_t have = stream.banks();
            if (next >= have)
            {
                if (ended)
                {
                    break;
                }
                stream.waitForMore(next);
                continue;
            }
            if (have - next >= kSlots - 2)
            {
                // Too far behind: the oldest banks are being overwritten.
                skipped += have - 1 - next;
                next = have - 1;
            }
            interval_waiting = std::max(interval_waiting, have - next);
            const uint8_t* bank = stream.bank(next);
            reports.push_back(stream.report(next));
            const uint32_t sequence = reports.back().sequence;
            if (sequence != expected_sequence)
            {
                // Banks that never came: USB paused for longer than the chip can wait.
                lost += sequence - expected_sequence;
                decoder.skip(static_cast<uint64_t>(sequence - expected_sequence) * (kBankSize / 8));
            }
            expected_sequence = sequence + 1;
            if (next >= 2)
            {
                // A stopped analyzer would send the same ring again and again.
                const uint8_t* before = stream.bank(next - 2);
                int same = 0;
                for (uint32_t n = 0; n < kBankSize; n += 1024)
                {
                    same += std::memcmp(bank + n, before + n, 3) == 0 ? 1 : 0;
                }
                stale += same > 32 ? 1 : 0;
            }
            decoder.push(reinterpret_cast<const uint64_t*>(bank), kBankSize / 8);
            const double delay = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stream.arrival(next)).count();
            interval_delay = std::max(interval_delay, delay);
            delay_sum += delay;
            next++;
            if (next % kInterval == 0)
            {
                const double thread_now = processorSeconds(false);
                const double program_now = processorSeconds(true);
                stats = decoder.stats();
                const double kSpan = kInterval * kBankMs / 1000;
                printf("%4.0f s: %.1f fields/s, %u of %u lines bad, locked %u times, delay %.1f ms, longest %.1f, waiting blocks up to %u, decoder %.1f %%, program %.1f %% of a core\n",
                       next * kBankMs / 1000, (fields - interval_fields) / kSpan, stats.lines - stats.good_lines, stats.lines, stats.acquisitions, delay_sum / kInterval,
                       interval_delay, interval_waiting, 100 * (thread_now - thread_before) / kSpan, 100 * (program_now - program_before) / kSpan);
                thread_before = thread_now;
                program_before = program_now;
                interval_fields = fields;
                most_waiting = std::max(most_waiting, interval_waiting);
                longest_delay = std::max(longest_delay, interval_delay);
                interval_waiting = 0;
                interval_delay = 0;
                delay_sum = 0;
                want_picture = true;
            }
        }
        stats = decoder.stats();
        most_waiting = std::max(most_waiting, interval_waiting);
        longest_delay = std::max(longest_delay, interval_delay);
    });
    try
    {
        RealtekIqStream::Settings settings = RealtekIqStream::Settings::forRate(rate);
        settings.banks = banks;
        stream.start(settings);
        waitForBanks(stream, banks);
    }
    catch (...)
    {
        ended = true;
        decoding.join();
        throw;
    }
    ended = true;
    decoding.join();
    const bool in_time = printTiming(reports, kBankMs * 1000);
    const double span = stream.banks() * kBankMs / 1000;
    printf("%.1f s, %u fields (%.2f per second), %u of %u lines bad, locked %u times, longest delay %.1f ms, up to %u blocks waiting, %u skipped, %u lost, %u stale\n", span, fields,
           fields / span, stats.lines - stats.good_lines, stats.lines, stats.acquisitions, longest_delay, most_waiting, skipped, lost, stale);
    for (size_t n = 0; !prefix.empty() && n < pictures.size(); n++)
    {
        std::ofstream out(prefix + "_" + std::to_string(n) + ".ppm", std::ios::binary);
        out << "P6\n" << picture_width << " " << picture_height << "\n255\n";
        for (size_t pixel = 0; pixel < pictures[n].size(); pixel += 4)
        {
            out.write(reinterpret_cast<const char*>(&pictures[n][pixel]), 3);
        }
    }
    return in_time && stream.banks() == banks && skipped == 0 && lost == 0 && stale == 0 && stream.strayPackets() <= 1;
}

} // namespace

//===================================================================================
//===================================================================================
// Usage: analog_stream usb <2 or 3> | test [blocks] | record <channel> <seconds> <file> [gain index] [rate] [source]
//        | live <channel> <seconds> [picture prefix] [gain index] [source] [rate]
int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    timeBeginPeriod(1);                               // or the start of the radio takes 46 s
#endif
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode != "test" && !(mode == "usb" && argc > 2) && !(mode == "record" && argc > 4) && !(mode == "live" && argc > 3))
    {
        printf("analog_stream usb <2 or 3>\nanalog_stream test [blocks of 64 KB, all kept in memory: 6000]\nanalog_stream record <channel> <seconds> <file> [gain index, 0x38] [rate: 5 = 2.5, 4 = 5, 3 = 10 MS/s] [source: 0 = antenna A, on the RTL8812EU twice, 4 = both] [register=value/mask ...]\nanalog_stream live <channel> <seconds> [picture prefix] [gain index, 0x38] [source: 4 = both, 0 = RTL8812EU: antenna A twice, as the ground station with a strong signal] [rate: 4, or 3 with USB 3]\n");
        return 2;
    }
    libusb_context* context = nullptr;
    libusb_init(&context);
    libusb_device_handle* handle = nullptr;
    for (const auto& id : {std::pair<int, int>{0x2357, 0x0138}, {0x2357, 0x012d}, {0x2357, 0x0115}, {0x0bda, 0xb812}, {0x0bda, 0xb82c}, {0x0bda, 0xa81a}})
    {
        handle = handle != nullptr ? handle : libusb_open_device_with_vid_pid(context, static_cast<uint16_t>(id.first), static_cast<uint16_t>(id.second));
    }
    if (handle == nullptr)
    {
        printf("no RTL8812BU, RTL8822BU or RTL8812EU adapter\n");
        return 1;
    }
    printf("USB %s\n", libusb_get_device_speed(libusb_get_device(handle)) >= LIBUSB_SPEED_SUPER ? "3" : "2");

    int result = 1;
    try
    {
        auto log = std::make_shared<Logger>();
        log->set_level(Logger::Level::Warn);
        devourer::DeviceConfig config;
        config.tuning.skip_dig = true;
        config.tuning.thermal_track = false;          // no register access beside the stream
        config.tuning.j3_runtime_thread = false;      // it would take packets of the stream
#ifdef __ANDROID__
        config.usb.lock_dir = "/data/local/tmp";      // there is no /tmp
#endif
        std::shared_ptr<devourer::UsbDeviceLock> lock;
        const int interface_number = devourer::find_wifi_interface(handle);
        if (devourer::claim_interface_then_reset(handle, interface_number, log, false, lock, config.usb.lock_dir, context) != 0)
        {
            throw std::runtime_error("the adapter is used by another program");
        }
        WiFiDriver driver(log);
        auto radio = driver.CreateRadio(handle, context, lock, config);
        if (!radio)
        {
            throw std::runtime_error("the adapter does not answer");
        }
        const std::optional<RealtekIqChip> chip = realtekIqChipNamed(radio->GetAdapterCaps().chip_name);
        if (!chip)
        {
            throw std::runtime_error("neither an RTL8822B nor an RTL8822E");
        }
        SelectedChannel channel = {};
        channel.Channel = static_cast<uint8_t>(mode != "test" ? atoi(argv[2]) : 165);
        channel.ChannelWidth = CHANNEL_WIDTH_20;
        radio->InitWrite(channel);
        const EventThread events(context);
        if (mode == "usb")
        {
            // As the ground station does it: with the adapter in use so far.
            const bool usb3 = atoi(argv[2]) == 3;
            const RealtekUsbSpeed speed = realtekUsbSpeed(handle);
            if (speed == (usb3 ? RealtekUsbSpeed::CanSwitch : RealtekUsbSpeed::Super))
            {
                switchRealtekUsb(handle, usb3);
                printf("the adapter leaves the bus and comes back\n");
            }
            else
            {
                printf("%s\n", usb3 && speed == RealtekUsbSpeed::High ? "USB 3 is not possible here" : "nothing to do");
            }
            result = 0;
        }
        else if (mode == "test")
        {
            result = testTransport(context, handle, *chip, argc > 2 ? static_cast<uint32_t>(atoi(argv[2])) : 6000) ? 0 : 1;
        }
        else if (mode == "live")
        {
            result = live(context, handle, *chip, atof(argv[3]), argc > 5 ? static_cast<int>(strtol(argv[5], nullptr, 0)) : 0x38, argc > 4 ? argv[4] : "",
                          argc > 6 ? atoi(argv[6]) : 4, argc > 7 && atoi(argv[7]) == 3) ? 0 : 1;
        }
        else
        {
            result = record(context, handle, *chip, atof(argv[3]), argc > 5 ? static_cast<int>(strtol(argv[5], nullptr, 0)) : 0x38,
                            argc > 6 ? atoi(argv[6]) : 4, argc > 7 ? atoi(argv[7]) : 4, argv[4],
                            std::vector<std::string>(argv + std::min(argc, 8), argv + argc)) ? 0 : 1;
        }
        radio->Stop();
        radio.reset();
        libusb_release_interface(handle, interface_number);
    }
    catch (const std::exception& error)
    {
        printf("error: %s\n", error.what());
    }
    libusb_close(handle);
    libusb_exit(context);
    return result;
}
