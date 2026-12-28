// Records an Avatar VTX with an RTL8812BU, RTL8822BU or RTL8812EU at 20 and at 10 MS/s and from its converters, see README.md. Sends nothing.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

#include "UsbOpen.h"
#include "WiFiDriver.h"
#include "realtek_iq_stream.h"

namespace
{

constexpr uint32_t kHalf = RealtekIqStream::kBankSamples;
// Times in fifths of a microsecond. The frame of the VTX, and how much further each recording starts in it than the one
// before: nobody has to know where the blocks are, some recordings hit them.
constexpr uint32_t kFrame = 35815;
constexpr uint32_t kStep = 487;

//===================================================================================
//===================================================================================
// What the chip writes: the filtered samples of both antennas, 12 bits, or those of its converters, 8 bits: two for each
// antenna in a word, 6.25 ns apart, 160 million in a second before the chip leaves words out. Only the RTL8822B has it.
enum class Source
{
    Filtered = 4,
    Converters = 11,
};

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
// Whole recordings of 16384 samples in the format of the RTL8822E, one behind the other.
struct Recordings
{
    std::vector<uint64_t> samples;
    size_t lost = 0;

    size_t count() const { return samples.size() / (2 * kHalf); }
};

//===================================================================================
//===================================================================================
// Both antennas of the RTL8822B get the wide filter. For 10 MS/s prepareRadio() would give them different ones, and the
// narrow one cuts off a part of the signal. Below 20 MS/s the chip leaves samples out without a filter: that is wanted.
void prepare(RealtekIqStream& stream, RealtekIqChip chip, int gain, int rate, Source source)
{
    stream.prepareRadio(gain, rate, static_cast<int>(source));
    if (chip == RealtekIqChip::Rtl8822B && source == Source::Filtered)
    {
        stream.update<uint32_t>(0x0c20, 0x80000000, 0);
        stream.update<uint32_t>(0x0e20, 0x80000000, 0);
        stream.update<uint32_t>(0x0948, 0x30000000, 0x10000000);
        stream.update<uint32_t>(0x094c, 0x30000000, 0);
    }
}

//===================================================================================
//===================================================================================
Recordings record(RealtekIqStream& stream, RealtekIqChip chip, int gain, int rate, Source source, double seconds)
{
    prepare(stream, chip, gain, rate, source);
    RealtekIqStream::Schedule schedule = {};
    schedule.intervals.fill(kFrame + kStep);
    schedule.length = 2 * kHalf * 5 / (80u >> rate);
    // The transmitter stays closed for the first three minutes, which is longer than this runs.
    schedule.gate_first = 1000000000;
    schedule.gate_open = 1000;
    schedule.gate_period = kFrame;
    const size_t wanted = static_cast<size_t>(seconds * 5e6 / (kFrame + kStep));
    Recordings result;
    result.samples.reserve(wanted * 2 * kHalf);
    stream.startSchedule(schedule);
    uint32_t seen = 0;
    std::optional<uint32_t> first;
    auto changed = std::chrono::steady_clock::now();
    while (result.count() < wanted)
    {
        stream.waitForMore(seen);
        stream.check();
        const auto now = std::chrono::steady_clock::now();
        if (stream.banks() != seen)
        {
            changed = now;
        }
        else if (now - changed > std::chrono::seconds(2))
        {
            throw std::runtime_error("the recordings stopped");
        }
        for (; seen < stream.banks(); seen++)
        {
            const uint32_t half = stream.scheduleReport(seen).half;
            const uint64_t* samples = reinterpret_cast<const uint64_t*>(stream.bank(seen));
            if (half % 2 == 0)
            {
                result.lost += first ? 1 : 0;
                first = half;
                result.samples.resize(result.count() * 2 * kHalf);
                result.samples.insert(result.samples.end(), samples, samples + kHalf);
            }
            else if (first && *first + 1 == half)
            {
                result.samples.insert(result.samples.end(), samples, samples + kHalf);
                first.reset();
            }
            else
            {
                result.lost++;
            }
        }
    }
    stream.stop();
    result.samples.resize(wanted * 2 * kHalf);
    return result;
}

//===================================================================================
//===================================================================================
// Strength of each antenna: half of the time it is lower. The VTX sends for 72 % of the time, but the beacons of its
// goggles, which may be much stronger, only for 13 %.
struct Level
{
    double rms[2];
};

Level levelOf(const Recordings& recordings, Source source)
{
    Level level = {};
    // Places of I and Q. RealtekIqStream moved the bits of the RTL8822B, so of the converters' four bytes of antenna B
    // only two are left, and those of A are apart.
    constexpr int kFiltered[2][2] = {{0, 12}, {44, 32}};
    constexpr int kConverters[2][2] = {{0, 8}, {52, 36}};
    const int bits = source == Source::Filtered ? 12 : 8;
    for (int antenna = 0; antenna < 2; antenna++)
    {
        std::vector<double> powers;
        for (size_t n = 0; n + 256 <= recordings.samples.size(); n += 256)
        {
            double sums[2] = {};
            double squares = 0;
            for (size_t k = n; k < n + 256; k++)
            {
                for (int part = 0; part < 2; part++)
                {
                    const uint64_t word = recordings.samples[k];
                    const int at = source == Source::Filtered ? kFiltered[antenna][part] : kConverters[antenna][part];
                    uint64_t bits_of = word >> at;
                    if (source == Source::Converters && antenna == 1 && part == 0)
                    {
                        // Byte 4 of the word was cut in two.
                        bits_of = (word >> 52 & 0xf) | (word >> 32 & 0xf) << 4;
                    }
                    const double value = static_cast<double>(static_cast<int64_t>(bits_of << (64 - bits)) >> (64 - bits));
                    sums[part] += value;
                    squares += value * value;
                }
            }
            powers.push_back(squares / 256 - (sums[0] * sums[0] + sums[1] * sums[1]) / 65536);
        }
        const auto place = powers.begin() + static_cast<std::ptrdiff_t>(powers.size() / 2);
        std::nth_element(powers.begin(), place, powers.end());
        level.rms[antenna] = std::sqrt(*place);
    }
    return level;
}

//===================================================================================
//===================================================================================
// A gain that leaves room for the peaks of the signal. A step of the index is about 1 dB less.
int findGain(RealtekIqStream& stream, RealtekIqChip chip, int rate, Source source)
{
    const double wanted = source == Source::Filtered ? 250.0 : 26.0;
    int gain = 0x40;
    for (int turn = 0; turn < 6; turn++)
    {
        const Level level = levelOf(record(stream, chip, gain, rate, source, 0.5), source);
        printf("gain 0x%02x: antenna A %.1f, B %.1f\n", gain, level.rms[0], level.rms[1]);
        const double strongest = std::max(level.rms[0], level.rms[1]);
        const int change = static_cast<int>(std::lround(20 * std::log10(std::max(strongest, 1.0) / wanted)));
        const int next = std::clamp(gain + change, 0x1c, 0x54);
        if (std::abs(next - gain) <= 1)
        {
            break;
        }
        gain = next;
    }
    return gain;
}

//===================================================================================
//===================================================================================
void save(const std::string& file, const Recordings& recordings, Source source)
{
    FILE* out = fopen(file.c_str(), "wb");
    if (out == nullptr || fwrite(recordings.samples.data(), 8, recordings.samples.size(), out) != recordings.samples.size() || fclose(out) != 0)
    {
        throw std::runtime_error("cannot write " + file);
    }
    const Level level = levelOf(recordings, source);
    printf("%s: %zu recordings, %zu halves lost, antenna A %.1f, B %.1f\n", file.c_str(), recordings.count(), recordings.lost, level.rms[0], level.rms[1]);
}

} // namespace

//===================================================================================
//===================================================================================
// Usage: record <channel in MHz: 5735, 5770, 5805, 5839> <name of the files> [seconds]
int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    timeBeginPeriod(1);                               // or the start of the radio takes 46 s
#endif
    const int mhz = argc > 2 ? atoi(argv[1]) : 0;
    // The adapter is tuned 10 MHz below, 9 for the last one, as in avatar_link.cpp.
    const int tuned = mhz == 5839 ? 5830 : mhz - 10;
    const double seconds = argc > 3 ? atof(argv[3]) : 10.0;
    if ((mhz != 5735 && mhz != 5770 && mhz != 5805 && mhz != 5839) || seconds < 1 || seconds > 30)
    {
        printf("record <channel in MHz: 5735, 5770, 5805, 5839> <name of the files> [seconds, 1 to 30: 10]\n");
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
        printf("no RTL8812BU, RTL8822BU or RTL8812EU adapter, or another program uses it\n");
        return 1;
    }
    int result = 1;
    try
    {
        auto log = std::make_shared<Logger>();
        log->set_level(Logger::Level::Warn);
        // As in AndroidAvatarTransport::deviceConfig().
        devourer::DeviceConfig config;
        config.tuning.skip_dig = true;
        config.tuning.thermal_track = false;
        config.tuning.j3_runtime_thread = false;
        config.tuning.skip_spur_elimination = true;
        config.tuning.wide_tx_igi_floor = 0;
        std::shared_ptr<devourer::UsbDeviceLock> lock;
        const int interface_number = devourer::find_wifi_interface(handle);
        if (devourer::claim_interface_then_reset(handle, interface_number, log, false, lock, config.usb.lock_dir, context) != 0)
        {
            throw std::runtime_error("the adapter is used by another program");
        }
        WiFiDriver driver(log);
        auto radio = driver.CreateRadio(handle, context, lock, config);
        const std::optional<RealtekIqChip> chip = radio ? realtekIqChipNamed(radio->GetAdapterCaps().chip_name) : std::nullopt;
        if (!chip)
        {
            throw std::runtime_error("no RTL8822B or RTL8822E answers");
        }
        SelectedChannel channel = {};
        channel.Channel = static_cast<uint8_t>((tuned - 5000) / 5 - 2);
        channel.ChannelOffset = 1;
        channel.ChannelWidth = CHANNEL_WIDTH_40;
        radio->InitWrite(channel);
        radio->SetTxPower(0);
        {
            const EventThread events(context);
            RealtekIqStream stream(context, handle, *chip, 64);
            const std::string name = argv[2];
            printf("%s\n", *chip == RealtekIqChip::Rtl8822B ? "RTL8822B" : "RTL8822E");
            const int gain = findGain(stream, *chip, 2, Source::Filtered);
            save(name + "_20.u64", record(stream, *chip, gain, 2, Source::Filtered, seconds), Source::Filtered);
            save(name + "_10.u64", record(stream, *chip, gain, 3, Source::Filtered, seconds / 2), Source::Filtered);
            if (*chip == RealtekIqChip::Rtl8822B)
            {
                // Right on the channel, with a filter of 20 MHz: nothing beside the signal may come in.
                channel.Channel = static_cast<uint8_t>((mhz - 5000) / 5);
                channel.ChannelOffset = 0;
                channel.ChannelWidth = CHANNEL_WIDTH_20;
                radio->SetMonitorChannel(channel);
                radio->SetTxPower(0);
                const int converter_gain = findGain(stream, *chip, 3, Source::Converters);
                save(name + "_raw.u64", record(stream, *chip, converter_gain, 3, Source::Converters, seconds / 2), Source::Converters);
            }
        }
        radio->Stop();
        radio.reset();
        libusb_release_interface(handle, interface_number);
        result = 0;
    }
    catch (const std::exception& error)
    {
        printf("error: %s\n", error.what());
    }
    libusb_close(handle);
    libusb_exit(context);
    return result;
}
