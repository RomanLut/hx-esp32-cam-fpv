// Switching the GS mode from the menu, without a camera, a USB adapter or a headset: the
// production switchActiveTransport(), Android transport manager and transports on fake
// radios (fake_usb_radio.h). The test plays the app's other parts: the USB controller
// that reopens the adapter in the new mode and the runtime thread.

#include "test_framework.h"

#include <fcntl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <jpeglib.h>

#include "analog_signal.h"
#include "avatar_test_signal.h"
#include "../analog_stream/recording_reader.h"
#include "android_transport_manager.h"
#include "avatar_link.h"
#include "avi_buffers.h"
#include "fake_usb_radio.h"
#include "fec.h"
#include "fec_block_decoder.h"
#include "flight_osd.h"
#include "gs_analog_radio.h"
#include "gs_analog_sample_recorder.h"
#include "gs_analog_search.h"
#include "gs_analog_statistics.h"
#include "gs_avatar_settings.h"
#include "gs_latency_trace.h"
#include "gs_openipc_config.h"
#include "gs_playback_manager.h"
#include "gs_recordings_storage.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_shared_runtime.h"
#include "gs_spectrum_model.h"
#include "gs_spectrum_sweep.h"
#include "gs_wifi_scan_model.h"
#include "openipc_wfb_key.h"
#include "realtek_iq_stream.h"
#include "settings_storage.h"

using gs::core::TransportKind;

namespace
{

constexpr std::array<TransportKind, 9> kModes = {TransportKind::RawBroadcast, TransportKind::APFPV,
                                                 TransportKind::TestTransport, TransportKind::WifiChannelScan,
                                                 TransportKind::OpenIpcWfb, TransportKind::OpenIpcApfpv,
                                                 TransportKind::Spectrum, TransportKind::Avatar, TransportKind::Analog};
// Far above any normal switch (well under a second), so only a real hang reaches it.
constexpr auto kHangTimeout = std::chrono::seconds(20);

//===================================================================================
//===================================================================================
// Label of a mode for failure messages.
std::string modeName(TransportKind kind)
{
    return gs::core::TransportManagerBase::transportModeLabel(kind);
}

//===================================================================================
//===================================================================================
// Runs one step and ends the test program with a message when it does not return: a hung
// thread cannot be stopped, and waiting for it would hide which step hangs.
void withoutHang(const std::string& what, const std::function<void()>& step)
{
    std::mutex mutex;
    std::condition_variable done_cv;
    bool done = false;
    std::thread watchdog([&]()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!done_cv.wait_for(lock, kHangTimeout, [&]() { return done; }))
        {
            std::printf("[FAIL] hung: %s\n", what.c_str());
            std::fflush(stdout);
            std::_Exit(EXIT_FAILURE);
        }
    });
    step();
    {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
    }
    done_cv.notify_all();
    watchdog.join();
}

//===================================================================================
//===================================================================================
// Waits until condition holds; false after two seconds.
bool waitUntil(const std::function<bool()>& condition, std::chrono::seconds limit = std::chrono::seconds(2))
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() > deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

//===================================================================================
//===================================================================================
// A running GS: settings in a temporary directory, the transports, the runtime thread and
// the app's USB controller.
class RunningGs
{
public:
    explicit RunningGs(TransportKind initial)
    {
        fakeusb::reset();
        // The transports load ../assets_gs/*.jpg and gs.ini relative to the work directory.
        m_directory = std::filesystem::temp_directory_path() / ("gs_mode_switch_" + std::to_string(getpid()));
        std::filesystem::remove_all(m_directory);
        std::filesystem::create_directories(m_directory / "gs");
        std::filesystem::create_directory_symlink(std::filesystem::path(REPO_ROOT) / "assets_gs",
                                                  m_directory / "assets_gs");
        std::filesystem::current_path(m_directory / "gs");
        s_settingsStorage.setPath(settingsPath());
        s_groundstation_config = {};
        s_groundstation_config.deviceId = 1;
        s_groundstation_config.transportKind = initial;
        s_openipcConfig = {};
        std::ofstream((m_directory / "gs.key").string()) << std::string(64, 'k');
        gs::openipc::OpenIpcWfbTransport::setKeyPaths({"gs.key", (m_directory / "gs.key").string()});

        s_runtimeCore.resetState(1);
        m_manager = std::make_unique<AndroidTransportManager>();
        s_transportManager = m_manager.get();
        gs::core::RXDescriptor rx;
        rx.coding_k = FEC_K;
        rx.coding_n = FEC_N;
        rx.mtu = AIR2GROUND_MAX_MTU;
        gs::core::TXDescriptor tx;
        tx.coding_k = 2;
        tx.coding_n = 3;
        tx.mtu = GROUND2AIR_MAX_MTU;
        m_started = m_manager->init(initial, rx, tx);
        m_runtime = std::thread(&RunningGs::runtimeLoop, this);
    }

    ~RunningGs()
    {
        withoutHang("GS shutdown", [this]()
        {
            m_stop.store(true);
            m_runtime.join();
            closeAdapter();
            // The transports stop their own threads.
            m_manager->activeTransport().deactivate();
            s_transportManager = nullptr;
            m_manager.reset();
        });
        std::filesystem::current_path(std::filesystem::temp_directory_path());
        std::filesystem::remove_all(m_directory);
    }

    bool started() const
    {
        return m_started;
    }

    AndroidTransportManager& manager()
    {
        return *m_manager;
    }

    // Choosing a mode in the menu.
    bool chooseMode(TransportKind kind)
    {
        bool ok = false;
        withoutHang(modeName(m_manager->activeKind()) + " -> " + modeName(kind),
                    [&]() { ok = switchActiveTransport(kind); });
        return ok;
    }

    // What the app does with a plugged-in adapter: joins what the previous mode left of
    // it and opens it in the current one. Returns the descriptor, -1 for a mode that uses
    // no USB radio.
    int openAdapter()
    {
        const int fd = m_next_fd++;
        bool opened = false;
        withoutHang("opening the adapter in " + modeName(m_manager->activeKind()), [&]()
        {
            closeAdapter();
            const TransportKind kind = m_manager->activeKind();
            if (gs::core::usesOwnAdapterTransport(kind))
            {
                opened = m_manager->activeMeasurementTransport()->startUsbAdapter(fd, 1);
            }
            else if (kind == TransportKind::RawBroadcast || gs::core::isOpenIpcTransportKind(kind))
            {
                opened = m_manager->rawBroadcastTransport().startUsbAdapter(fd, true, 1) ==
                         AndroidRawBroadcastTransport::UsbAdapterStartResult::Started;
            }
        });
        return opened ? fd : -1;
    }

    // A second adapter next to the one of openAdapter(), for the modes that use two.
    bool openSecondAdapter()
    {
        bool opened = false;
        withoutHang("opening the second adapter", [&]()
        {
            opened = m_manager->rawBroadcastTransport().startUsbAdapter(m_next_fd++, true, 2) ==
                     AndroidRawBroadcastTransport::UsbAdapterStartResult::Started;
        });
        return opened;
    }

    void closeAdapter()
    {
        m_manager->rawBroadcastTransport().stopUsbAdapter();
        m_manager->stopMeasurementUsbAdapter();
    }

    // transport_kind as the next start of the app reads it.
    int savedMode() const
    {
        std::ifstream file(settingsPath());
        std::string line;
        while (std::getline(file, line))
        {
            line.erase(std::remove(line.begin(), line.end(), ' '), line.end());
            if (line.rfind("transport_kind=", 0) == 0)
            {
                return std::atoi(line.c_str() + std::strlen("transport_kind="));
            }
        }
        return -1;
    }

private:
    std::string settingsPath() const
    {
        return (m_directory / "gs" / "gs.ini").string();
    }

    // The GS runtime loop: works on the active transport and stands back during a switch.
    void runtimeLoop()
    {
        std::vector<uint8_t> buffer(AIR2GROUND_MAX_MTU);
        while (!m_stop.load())
        {
            if (isTransportReconnectPauseRequested())
            {
                setTransportReconnectPauseObserved(true);
            }
            else
            {
                std::lock_guard<std::mutex> lock(s_transport_mutex);
                s_transport->process();
                size_t size = 0;
                bool restored = false;
                while (s_transport->receive(buffer.data(), size, restored))
                {
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::filesystem::path m_directory;
    std::unique_ptr<AndroidTransportManager> m_manager;
    bool m_started = false;
    int m_next_fd = 100;
    std::atomic<bool> m_stop = {false};
    std::thread m_runtime;
};

//===================================================================================
//===================================================================================
// True for the modes that receive through a USB Wi-Fi adapter.
bool usesUsbRadio(TransportKind kind)
{
    return kind == TransportKind::RawBroadcast || gs::core::usesOwnAdapterTransport(kind) ||
           gs::core::isOpenIpcTransportKind(kind);
}

//===================================================================================
//===================================================================================
// Fails the test for each recorded misuse of the USB stack.
void checkNoViolations(const std::string& step)
{
    for (const std::string& text : fakeusb::violations())
    {
        test::reportFailure(__FILE__, __LINE__, step + ": " + text);
    }
}

//===================================================================================
//===================================================================================
// Records into a directory of the test.
class FileRecordingsStorage final : public RecordingsStorage
{
public:
    explicit FileRecordingsStorage(std::string directory) : m_directory(std::move(directory)) {}
    ~FileRecordingsStorage() override { stopRecording("test"); }

protected:
    bool queryGroundStorageStatus(GroundStorageStatus& status) const override
    {
        status.free_space_bytes = uint64_t{1} << 40;
        status.total_space_bytes = uint64_t{1} << 40;
        return true;
    }
    std::string recordingDirectory() const override { return m_directory; }
    std::string sampleRecordingDirectory() const override { return m_directory; }
    bool openRecordingFile(const std::string& path) override
    {
        m_path = path;
        m_file = std::fopen(path.c_str(), "wb");
        return m_file != nullptr;
    }
    bool writeRecordingData(const void* data, size_t size) override { return std::fwrite(data, 1, size, m_file) == size; }
    bool seekRecordingFile(long offset, int origin) override { return std::fseek(m_file, offset, origin) == 0; }
    bool flushRecordingFile(bool) override { return std::fflush(m_file) == 0; }
    bool truncateRecordingFile(uint64_t size) override
    {
        return std::fflush(m_file) == 0 && ftruncate(fileno(m_file), static_cast<off_t>(size)) == 0 && std::fseek(m_file, 0, SEEK_END) == 0;
    }
    bool closeRecordingFile(bool keep) override
    {
        const bool closed = std::fclose(m_file) == 0;
        m_file = nullptr;
        return (keep || std::filesystem::remove(m_path)) && closed;
    }

private:
    std::string m_directory;
    std::string m_path;
    std::FILE* m_file = nullptr;
};

//===================================================================================
//===================================================================================
// Plays a recording to its end and decodes every picture.
class PlayedPictures final : public PlaybackManager
{
public:
    bool startPlayback(const RecordingEntry& entry) override
    {
        runPlaybackFile(entry.path);
        return true;
    }
    void stopPlayback() override { m_stop_requested = true; }

    int count = 0;
    int width = 0;
    int height = 0;
    // Red and blue in the middle of the left and of the right half of the last picture.
    int left = 0;
    int right = 0;
    int left_blue = 0;
    int right_blue = 0;

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& jpeg_frame, uint32_t current_frame) override
    {
        // At its end the player stays paused at the last picture.
        if (static_cast<int>(current_frame) < count)
        {
            stopPlayback();
            return;
        }
        count++;
        jpeg_decompress_struct info = {};
        jpeg_error_mgr error = {};
        info.err = jpeg_std_error(&error);
        jpeg_create_decompress(&info);
        jpeg_mem_src(&info, jpeg_frame.data(), static_cast<unsigned long>(jpeg_frame.size()));
        jpeg_read_header(&info, TRUE);
        info.out_color_space = JCS_EXT_RGBA;
        jpeg_start_decompress(&info);
        width = static_cast<int>(info.output_width);
        height = static_cast<int>(info.output_height);
        std::vector<uint8_t> line(static_cast<size_t>(4 * width));
        while (info.output_scanline < info.output_height)
        {
            JSAMPROW row = line.data();
            jpeg_read_scanlines(&info, &row, 1);
            if (static_cast<int>(info.output_scanline) == height / 2)
            {
                left = line[static_cast<size_t>(4 * (width / 4))];
                right = line[static_cast<size_t>(4 * (3 * width / 4))];
                left_blue = line[static_cast<size_t>(4 * (width / 4) + 2)];
                right_blue = line[static_cast<size_t>(4 * (3 * width / 4) + 2)];
            }
        }
        jpeg_finish_decompress(&info);
        jpeg_destroy_decompress(&info);
    }
};

//===================================================================================
//===================================================================================
// Sends the samples of a camera in the packets of the chip's program (realtek_stream.S), as the receiver gives
// them with the gain and the input that are set.
class FakeSampleStream
{
public:
    FakeSampleStream(int channel, AnalogSignal signal) : m_channel(channel), m_signal(std::move(signal)) {}

    // At first both antennas receive the camera well.
    void setAntennas(const AnalogReceiver::Antenna& a, const AnalogReceiver::Antenna& b)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_antennas = {a, b};
    }

    // To be called for every packet. On other channels there is only the noise of the receiver.
    int nextPacket(int channel, uint8_t* buffer)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        constexpr size_t kPacket = 16352;
        constexpr size_t kHeader = 24;
        constexpr size_t kBank = 65536;
        if (m_starts != fakeusb::programStarts())
        {
            m_starts = fakeusb::programStarts();
            m_bank = 0;
            m_packet = -1;
        }
        if (m_packet < 0)
        {
            m_packet = 0;
            return finish(buffer, 8);
        }
        if (m_packet == 0)
        {
            readBank(channel == m_channel, reinterpret_cast<uint64_t*>(m_data.data()), kBank / 8);
        }
        // Where the headers lie in the bank, in the order of the packets, and the bytes behind them all.
        const bool is_8822e = fakeusb::chip() == fakeusb::Chip::Rtl8822E;
        const std::array<size_t, 4> headers = is_8822e ? std::array<size_t, 4>{57280, 8096, 24576, 40928} : std::array<size_t, 4>{0, 16376, 32752, 49128};
        const size_t tail = is_8822e ? 24472 : 65504;
        const size_t tail_size = is_8822e ? 104 : 32;
        // The RTL8822B has samples in the header too, except for its first word.
        const size_t kept = is_8822e ? kHeader : 4;
        if (m_packet < 4)
        {
            // It may go on at the start of the bank.
            const size_t start = headers[static_cast<size_t>(m_packet)] + kHeader;
            const size_t before_end = std::min(kPacket, kBank - start);
            std::memcpy(buffer + kHeader, &m_data[start], before_end);
            std::memcpy(buffer + kHeader + before_end, m_data.data(), kPacket - before_end);
            const int size = finish(buffer, kPacket);
            std::memcpy(buffer + kept, &m_data[headers[static_cast<size_t>(m_packet)] + kept], kHeader - kept);
            m_packet++;
            return size;
        }
        const uint32_t report[4] = {m_bank, 0, 0, 0};
        std::memcpy(buffer + kHeader, report, sizeof(report));
        for (size_t n = 0; n < 4; n++)
        {
            std::memcpy(buffer + kHeader + 16 + n * kept, &m_data[headers[n]], kept);
        }
        std::memcpy(buffer + kHeader + 16 + 4 * kept, &m_data[tail], tail_size);
        m_bank++;
        m_packet = 0;
        // About as fast as the chip.
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        return finish(buffer, 16 + 4 * kept + tail_size);
    }

private:
    // Samples in the format of the RTL8822B, as the receiver gives them.
    void readReceiver(bool tuned, uint64_t* samples, size_t count)
    {
        std::array<AnalogReceiver::Antenna, 2> antennas = m_antennas;
        std::array<int, 2> gains = {fakeusb::gainIndex(0), fakeusb::gainIndex(1)};
        const bool is_8822e = fakeusb::chip() == fakeusb::Chip::Rtl8822E;
        if (is_8822e && fakeusb::debugPort() != fakeusb::kPortAntennaB)
        {
            antennas[1] = antennas[0];
            gains[1] = gains[0];
        }
        if (!tuned)
        {
            antennas = {AnalogReceiver::Antenna{0.0f}, AnalogReceiver::Antenna{0.0f}};
        }
        // 10 MS/s only come through with USB 3.
        m_signal.setFine(fakeusb::isUsb3() && fakeusb::analyzerRate() == 3);
        const bool pairs = fakeusb::analyzerSource() == (is_8822e ? 16 : 11);
        if (is_8822e)
        {
            m_signal.setOneAntennaPairs();
        }
        m_signal.setPairs(pairs);
        m_signal.read(samples, count);
        if (pairs)
        {
            (is_8822e ? m_receiver_8822e : m_receiver_8822b).receivePairs(samples, count, antennas, gains);
            return;
        }
        (is_8822e ? m_receiver_8822e : m_receiver_8822b).receive(samples, count, antennas, gains);
    }

    // On the RTL8822E antenna B is a sample ahead.
    void readBank(bool tuned, uint64_t* samples, size_t count)
    {
        if (fakeusb::chip() != fakeusb::Chip::Rtl8822E)
        {
            readReceiver(tuned, samples, count);
            return;
        }
        std::vector<uint64_t> read(count + 1);
        read[0] = m_last_sample;
        readReceiver(tuned, &read[1], count);
        m_last_sample = read[count];
        const bool pairs = fakeusb::analyzerSource() == 16;
        for (size_t n = 0; n < count; n++)
        {
            samples[n] = pairs ? fakeusb::rtl8822ePair(read[n + 1]) : fakeusb::rtl8822eSample(read[n], read[n + 1]);
        }
    }

    static int finish(uint8_t* buffer, size_t size)
    {
        std::memset(buffer, 0, 24);
        buffer[0] = static_cast<uint8_t>(size);
        buffer[1] = static_cast<uint8_t>(size >> 8);
        buffer[11] = 0x10;
        return static_cast<int>(size + 24);
    }

    std::mutex m_mutex;
    int m_channel;
    AnalogSignal m_signal;
    std::array<AnalogReceiver::Antenna, 2> m_antennas = {};
    AnalogReceiver m_receiver_8822b{48.0f};
    AnalogReceiver m_receiver_8822e{88.0f};
    std::vector<uint8_t> m_data = std::vector<uint8_t>(65536);
    uint64_t m_last_sample = 0;
    int m_starts = 0;
    uint32_t m_bank = 0;
    int m_packet = -1;
};

//===================================================================================
//===================================================================================
// Recordings of the logic analyzer with a camera on 5825 MHz, at antenna B only. Antenna A may hear a
// transmitter without video that is louder.
class FakeRecordings
{
public:
    // Amplitude at the gain of the search, also beyond the 2047 that a sample can have.
    void setCamera(double amplitude) { m_amplitude = amplitude; }
    void setOther(double mhz, double amplitude) { m_other = {mhz, amplitude}; }

    void record(int channel, uint64_t* samples, size_t count)
    {
        constexpr double kRateMhz = 20.0;
        // The black level lies below the channel, which is the middle of the swing.
        const double black = 5825.0 - 1.4 - (5000 + 5 * channel);
        std::normal_distribution<float> noise(0.0f, 20.0f);
        const auto word = [](double value) { return static_cast<uint64_t>(static_cast<int>(std::lround(std::clamp(value, -2048.0, 2047.0))) & 0xfff); };
        const int search_gain = fakeusb::chip() == fakeusb::Chip::Rtl8822E ? 0x30 : 0x20;
        const auto gain = [search_gain](int antenna) { return std::pow(10.0, 0.05 * (search_gain - fakeusb::gainIndex(antenna))); };
        const double other = m_other[0] - (5000 + 5 * channel);
        for (size_t n = 0; n < count; n++)
        {
            m_us += 1.0 / kRateMhz;
            const double mhz = black + m_camera.level(m_us);
            m_turns += mhz / kRateMhz;
            m_turns -= std::floor(m_turns);
            // The receiver's filter.
            const double strength = std::fabs(mhz) < 9.0 ? m_amplitude * gain(1) : 0.0;
            const double other_strength = std::fabs(other) < 9.0 ? m_other[1] * gain(0) : 0.0;
            const double other_angle = 6.283185307179586 * other * m_us;
            const double i = strength * std::cos(6.283185307179586 * m_turns) + noise(m_random);
            const double q = strength * std::sin(6.283185307179586 * m_turns) + noise(m_random);
            const double other_i = other_strength * std::cos(other_angle) + noise(m_random);
            const double other_q = other_strength * std::sin(other_angle) + noise(m_random);
            samples[n] = word(other_i) | word(other_q) << 12 | word(i) << 24 | word(q) << 36;
        }
        m_us += 1000.0;
    }

private:
    AnalogSignal m_camera{true, [](float x, float) { return 0.3f + 0.4f * x; }};
    std::mt19937 m_random{1};
    double m_us = 0.0;
    double m_turns = 0.0;
    double m_amplitude = 300.0;
    std::array<double, 2> m_other = {0.0, 0.0};
};

//===================================================================================
//===================================================================================
// True once the mode receives through its adapter. The analog and the Avatar mode need another chip than the
// default one to get further than that: they only open this one.
bool receives(TransportKind kind, int frames_before)
{
    const bool samples = kind == TransportKind::Analog || kind == TransportKind::Avatar;
    return samples ? fakeusb::liveRadios() == 1
                   : fakeusb::counters().frames_delivered >= frames_before + 3;
}

//===================================================================================
//===================================================================================
// Switches from one mode to another, optionally with a receiving adapter, and checks that
// the new mode is active and saved and that its adapter receives.
void checkSwitch(TransportKind from, TransportKind to, bool with_adapter)
{
    const std::string step = modeName(from) + " -> " + modeName(to) + (with_adapter ? "" : " without an adapter");
    {
        RunningGs gs(from);
        REQUIRE(gs.started());
        if (with_adapter && usesUsbRadio(from))
        {
            REQUIRE(gs.openAdapter() >= 0);
            // Leave the mode while frames arrive, as in use.
            if (!waitUntil([from]() { return receives(from, 0); }))
            {
                test::reportFailure(__FILE__, __LINE__, step + ": the first mode receives nothing");
            }
        }
        if (!gs.chooseMode(to))
        {
            test::reportFailure(__FILE__, __LINE__, step + ": refused");
        }
        CHECK(gs.manager().activeKind() == to);
        CHECK(s_transport == &gs.manager().activeTransport());
        CHECK_EQ(gs.savedMode(), gs::core::transportKindToInt(to));
        if (with_adapter && usesUsbRadio(to))
        {
            REQUIRE(gs.openAdapter() >= 0);
            const int before = fakeusb::counters().frames_delivered;
            if (!waitUntil([to, before]() { return receives(to, before); }))
            {
                test::reportFailure(__FILE__, __LINE__, step + ": the new mode receives nothing");
            }
        }
    }
    checkNoViolations(step);
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

}

TEST(ModeSwitch, EveryModeToEveryOtherWithAdapter)
{
    for (TransportKind from : kModes)
    {
        for (TransportKind to : kModes)
        {
            if (from != to)
            {
                checkSwitch(from, to, true);
            }
        }
    }
}

TEST(ModeSwitch, EveryModeToEveryOtherWithoutAdapter)
{
    for (TransportKind from : kModes)
    {
        for (TransportKind to : kModes)
        {
            if (from != to)
            {
                checkSwitch(from, to, false);
            }
        }
    }
}

// The last picture goes at a mode change, and the flight OSD of its camera with it. Choosing the active mode again
// changes nothing.
TEST(ModeSwitch, TheFlightOsdGoesWithTheLastPicture)
{
    constexpr uint8_t kMark = 'Z';
    const auto osdShown = []() { return s_flightOSD.copyBuffer().screenLow[3][5] == kMark; };
    OSDBuffer osd = {};
    osd.screenLow[3][5] = kMark;
    for (TransportKind from : kModes)
    {
        for (TransportKind to : kModes)
        {
            RunningGs gs(from);
            REQUIRE(gs.started());
            if (from == TransportKind::RawBroadcast)
            {
                s_flightOSD.setBuffer(osd);
                CHECK(gs.chooseMode(from));
                CHECK(osdShown());
            }
            s_flightOSD.setBuffer(osd);
            CHECK(gs.chooseMode(to));
            if (from != to && osdShown())
            {
                test::reportFailure(__FILE__, __LINE__, modeName(from) + " -> " + modeName(to) + ": the old flight OSD stays");
            }
        }
    }
    s_flightOSD.clear();
}

// Leaving Wi-Fi scan mode froze the GS: the radio outlived its libusb context and its
// power-down never returned. The switch itself, on the menu's thread, must end the radio.
TEST(ModeSwitch, LeavingWifiScanEndsTheRadioBeforeItsUsbConnection)
{
    RunningGs gs(TransportKind::WifiChannelScan);
    REQUIRE(gs.openAdapter() >= 0);
    REQUIRE(waitUntil([]() { return fakeusb::counters().frames_delivered > 0; }));
    CHECK(gs.chooseMode(TransportKind::OpenIpcWfb));
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
    checkNoViolations("leaving Wi-Fi scan");
}

// Silence without a radio would make every channel look free: the scan measures only while
// its adapter works, not during the bring-up, and says so otherwise.
TEST(ModeSwitch, WifiScanMeasuresOnlyWithAdapter)
{
    s_groundstation_config.wifiBand = GS_WIFI_BAND_2_4_GHZ;
    {
        RunningGs gs(TransportKind::APFPV);
        REQUIRE(gs.chooseMode(TransportKind::WifiChannelScan));
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        gs::scan::WifiScanSnapshot scan = gs::scan::copyWifiScan();
        CHECK(!scan.listening);
        CHECK(!scan.message.empty());
        CHECK_EQ(scan.measured_channels, 0);

        // Longer than the fixed second the scan once waited before its first retune.
        fakeusb::setBringUpTime(1200);
        const int fd = gs.openAdapter();
        REQUIRE(fd >= 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        CHECK(!gs::scan::copyWifiScan().listening);
        CHECK(waitUntil([]() { return gs::scan::copyWifiScan().measured_channels >= 1; }));
        scan = gs::scan::copyWifiScan();
        CHECK(scan.listening);
        CHECK(scan.channels[0].load > 0.0f);

        // Dual band starts on the same channel again: the request must still be answered.
        s_groundstation_config.wifiBand = GS_WIFI_BAND_DUAL;
        CHECK(waitUntil([]()
        {
            const gs::scan::WifiScanSnapshot state = gs::scan::copyWifiScan();
            return state.channels.size() == WIFI_CHANNELS_COUNT && state.measured_channels >= 2;
        }));

        fakeusb::unplug(fd);
        CHECK(waitUntil([]() { return !gs::scan::copyWifiScan().listening; }));
        const int measured = gs::scan::copyWifiScan().measured_channels;
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        CHECK_EQ(gs::scan::copyWifiScan().measured_channels, measured);
    }
    checkNoViolations("Wi-Fi scan");
}

// The spectrum starts on the default band of the Wi-Fi band setting, measures only with an
// adapter that can, and survives the loss of it.
TEST(ModeSwitch, SpectrumMeasuresOnlyWithASuitableAdapter)
{
    {
        RunningGs gs(TransportKind::APFPV);
        // The start of the GS loads the settings.
        s_groundstation_config.wifiBand = GS_WIFI_BAND_5_8_GHZ;
        REQUIRE(gs.chooseMode(TransportKind::Spectrum));
        CHECK(waitUntil([]() { return !gs::spectrum::currentSpectrum()->message.empty(); }));
        CHECK(!gs::spectrum::currentSpectrum()->listening);
        CHECK(gs::spectrum::currentSpectrum()->band == gs::spectrum::Band::Ghz58);
        CHECK_EQ(gs::spectrum::currentSpectrum()->bands.size(), 2u);

        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([]()
        {
            return gs::spectrum::currentSpectrum()->message.find("RTL8812BU") != std::string::npos;
        }));
        CHECK_EQ(fakeusb::counters().control_transfers, 0);

        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        fakeusb::setBringUpTime(300);
        const int fd = gs.openAdapter();
        REQUIRE(fd >= 0);
        CHECK(waitUntil([]() { return gs::spectrum::currentSpectrum()->listening; }));
        CHECK(gs::spectrum::currentSpectrum()->signals.empty());

        // A transmitter that fills one step of the pass is found there and nowhere else.
        const gs::spectrum::SweepStep step = gs::spectrum::sweepSteps(gs::spectrum::Band::Ghz58)[4];
        fakeusb::setNoiseSource(step.channel);
        CHECK(waitUntil([]() { return !gs::spectrum::currentSpectrum()->signals.empty(); }));
        for (const gs::spectrum::Signal& signal : gs::spectrum::currentSpectrum()->signals)
        {
            CHECK(std::abs(signal.mhz - step.center_mhz) < 16.0f);
        }

        // The screen passes the setting on when the menu changes it.
        gs::spectrum::allowSpectrumBands(GS_WIFI_BAND_2_4_GHZ);
        CHECK(waitUntil([]()
        {
            const auto state = gs::spectrum::currentSpectrum();
            return state->listening && state->band == gs::spectrum::Band::Ghz24;
        }));

        fakeusb::unplug(fd);
        CHECK(waitUntil([]() { return !gs::spectrum::currentSpectrum()->listening; }));
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        CHECK(gs.openAdapter() >= 0);
    }
    checkNoViolations("spectrum");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

// Both kinds of adapters record the VTX, and can send its beacons meanwhile. An RTL8812BU took them, but none ever left:
// stopping its processor had given the radio to Bluetooth.
TEST(ModeSwitch, AvatarCanSendWhileItRecords)
{
    // Without a VTX it would not record.
    gs::avatar::Settings settings;
    settings.goggles = 0x11223344;
    settings.vtx = 0x55667788;
    gs::avatar::setSettings(settings);
    for (const fakeusb::Chip chip : {fakeusb::Chip::Rtl8822B, fakeusb::Chip::Rtl8822E})
    {
        {
            RunningGs gs(TransportKind::APFPV);
            REQUIRE(gs.chooseMode(TransportKind::Avatar));
            fakeusb::setChip(chip);
            REQUIRE(gs.openAdapter() >= 0);
            CHECK(waitUntil([]() { return fakeusb::programStarts() > 0 && fakeusb::programCanSend(); }));
            CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        }
        checkNoViolations("Avatar");
        CHECK_EQ(fakeusb::liveRadios(), 0);
        CHECK_EQ(fakeusb::liveContexts(), 0);
    }
    gs::avatar::setSettings({});
}

namespace
{

//===================================================================================
//===================================================================================
// An RTL8812BU or RTL8812EU in Avatar mode. Simulates quiet goggles, optional binding replies and
// then video. Packs the banks as realtek_schedule.S and
// realtek_pieces.S do. Antenna B of the RTL8812EU receives 5 dB more than A.
class FakeAvatarReceiver
{
public:
    // Send discovery replies, silence during the VTX restart, addressed replies or video.
    enum class Signal
    {
        Discovery,
        Silent,
        Addressed,
        Video,
    };
    std::atomic<Signal> signal{Signal::Video};
    // The video goes on with new blocks. The first ones are repeated all the time, and only count once: checking the video of
    // a binding takes them all, so without this there would be no picture after it. Needs prepareBinding().
    std::atomic<bool> has_more_video{false};

    void prepareBinding(uint32_t receiver)
    {
        makeVideo(kVideoBlocks, m_more_pieces);
        std::mt19937 random(17);
        avatar_test::Conditions conditions;
        conditions.answer = true;
        for (const uint32_t id : {0xffffffffu, receiver})
        {
            avatar_test::Content content;
            auto& data = content.messages;
            data = {0xff, 0x5a, 0x0f, 29, 0, 0x85, 1, 0, 2};
            for (int shift = 24; shift >= 0; shift -= 8)
            {
                data.push_back(static_cast<uint8_t>(id >> shift));
            }
            data.insert(data.end(), {0x19, 0x11, 0x22, 0x33});
            data.resize(35);
            unsigned sum = 0;
            for (size_t i = 6; i < data.size(); ++i)
            {
                sum += data[i];
            }
            data.push_back(static_cast<uint8_t>(sum));
            data.push_back(static_cast<uint8_t>(sum >> 8));
            for (int n = 0; n < 4; ++n)
            {
                conditions.late_us = 6.5 + (n >= 2 ? 4 * gs::avatar::kSymbolUs : 0.0);
                m_replies.push_back(avatar_test::makePiece(content, n, 2, conditions, random));
            }
        }
        signal = Signal::Discovery;
    }

    explicit FakeAvatarReceiver(fakeusb::Chip chip)
        : m_one_antenna(chip == fakeusb::Chip::Rtl8822E)
    {
        makeVideo(0, m_pieces);
    }

    int nextPacket(uint8_t* buffer)
    {
        if (const int starts = fakeusb::programStarts(); starts != m_starts)
        {
            m_starts = starts;
            // Of the pieces, this is when the transmitter opens first, and in the other program something else.
            m_sends_pieces = fakeusb::programParameter(80) == static_cast<uint32_t>(gs::avatar::piecePlan().first_beacon);
            m_start = std::chrono::steady_clock::now();
            m_bank = 0;
            m_packet = 0;
        }
        constexpr uint32_t kFrame = gs::avatar::kFrameTicks;
        const uint32_t part = m_bank % (m_sends_pieces ? 4 : 2);
        if (m_packet == 0 && part == 0)
        {
            // With the sanitizers the decoders are too slow for every frame.
            const auto now = std::chrono::steady_clock::now();
            const auto frame = static_cast<uint32_t>(std::chrono::duration<double, std::micro>(now - m_start).count() * 5 / kFrame) + (m_sends_pieces ? 10 : 1);
            m_bank = frame * (m_sends_pieces ? 4 : 2);
            std::this_thread::sleep_until(m_start + std::chrono::microseconds(frame * uint64_t{kFrame} / 5));
            m_steering = fakeusb::steering();
            if (m_one_antenna && m_sends_pieces)
            {
                const fakeusb::WantedReceiver wanted = fakeusb::wantedReceiver();
                m_antenna = static_cast<size_t>(wanted.antenna);
                m_steering = (m_steering & 0xff000000) | static_cast<uint32_t>(wanted.antenna) << 16 | static_cast<uint32_t>(wanted.gain_index[1]) << 8 | static_cast<uint32_t>(wanted.gain_index[0]);
            }
        }
        static const std::vector<uint64_t> s_silence(8192);
        if (m_packet == 0)
        {
            m_signal = m_sends_pieces ? signal.load() : Signal::Silent;
            if (part == 0 && m_signal == Signal::Video)
            {
                // One after the other, whatever frames were left out above. By the time, a receiver that takes two frames for
                // each would never see half of the blocks. The new ones come after all of the first, or some would be missing.
                m_video_block = (m_video_block + 4) % kVideoBlocks;
                m_sends_more = m_video_block == 0 ? has_more_video.load() : m_sends_more;
            }
        }
        const auto& samples = m_signal == Signal::Silent ? s_silence :
                              m_signal == Signal::Video ? (m_sends_more ? m_more_pieces : m_pieces)[m_antenna][m_video_block + part] :
                              m_replies[(m_signal == Signal::Discovery ? 0 : 4) + part];
        const auto* bank = reinterpret_cast<const uint8_t*>(samples.data());
        constexpr size_t kLarge = 16352;
        constexpr size_t kHeader = 24;
        constexpr size_t kBank = 65536;
        constexpr size_t kTail = kBank - 4 * kLarge - kHeader;
        const size_t copied = m_sends_pieces && part == 1 && !m_one_antenna ? 5760 : 0;
        std::vector<uint8_t> payload;
        // Adds bytes from a place on the USB side, where the RTL8822E has the first 0x6000 bytes of a bank behind the rest.
        const auto add = [&](size_t from, size_t size)
        {
            for (size_t n = 0; n < size; n++)
            {
                payload.push_back(bank[(from + n + (m_one_antenna ? 0x6000 : 0)) % kBank]);
            }
        };
        const auto large = [&](size_t n) { return (n + (m_one_antenna ? 2 : 0)) % 4 * kLarge; };
        if (m_packet < 4)
        {
            add(large(m_packet) + kHeader, kLarge - (m_packet == 3 ? copied : 0));
        }
        else
        {
            const uint32_t start = 0xfff00000 + (m_bank / (m_sends_pieces ? 4 : 2)) * kFrame;
            const std::array<uint32_t, 4> report = {m_sends_pieces ? m_bank | 7u << 24 : m_bank, start, m_steering, start + 8000 * (part + 1)};
            const auto* bytes = reinterpret_cast<const uint8_t*>(report.data());
            payload.assign(bytes, bytes + sizeof(report));
            for (size_t n = 0; n < 4; n++)
            {
                add(large(n), kHeader);
            }
            add(kBank - kTail, kTail);
            add(kBank - kTail - copied, copied);
            if (m_one_antenna && m_sends_pieces && part == 2)
            {
                // The look at the other antenna.
                const auto* other = reinterpret_cast<const uint8_t*>(m_pieces[1 - m_antenna][m_bank % 8].data()) + kBank / 2;
                payload.insert(payload.end(), other, other + RealtekIqStream::kProbeWords * sizeof(uint64_t));
            }
        }
        m_bank += m_packet == 4 ? 1 : 0;
        m_packet = (m_packet + 1) % 5;
        std::fill_n(buffer, kHeader, static_cast<uint8_t>(0));
        buffer[0] = static_cast<uint8_t>(payload.size());
        buffer[1] = static_cast<uint8_t>(payload.size() >> 8);
        std::copy(payload.begin(), payload.end(), buffer + kHeader);
        return static_cast<int>(kHeader + payload.size());
    }

private:
    static constexpr int kVideoBlocks = 8;
    using Pieces = std::array<std::vector<std::vector<uint64_t>>, 2>;

    // Blocks with pictures, numbered from `first` on.
    void makeVideo(int first, Pieces& pieces) const
    {
        std::mt19937 random(31);
        avatar_test::Conditions conditions;
        conditions.level = 300.0f;
        for (int n = 0; n < kVideoBlocks; n++)
        {
            avatar_test::Content content;
            content.number = static_cast<uint8_t>(first + n);
            // The gauge measures recent video, not beacon traffic. Give the fake decoder
            // an Annex-B first slice and the Avatar suffix SEI that ends each picture.
            content.video = {0, 0, 1, 0x02, 1, 0x80};
            content.video.resize(494, static_cast<uint8_t>(n + 1));
            content.video.insert(content.video.end(), {0, 0, 1, 0x50, 1, 0x80});
            conditions.late_us = 6.5 + (n % 4 >= 2 ? 4 * gs::avatar::kSymbolUs : 0.0);
            if (!m_one_antenna)
            {
                pieces[0].push_back(avatar_test::makePiece(content, n % 4, 4, conditions, random));
                continue;
            }
            for (size_t antenna = 0; antenna < 2; antenna++)
            {
                conditions.level = antenna == 0 ? 160.0f : 280.0f;
                pieces[antenna].push_back(avatar_test::makePiece(content, n % 4, 4, conditions, random, gs::avatar::PieceFormat::OneAntenna));
            }
        }
    }

    const bool m_one_antenna;
    Signal m_signal = Signal::Silent;
    std::vector<std::vector<uint64_t>> m_replies;
    // Of each antenna with the RTL8812EU. The first ones have both with the RTL8812BU.
    Pieces m_pieces;
    Pieces m_more_pieces;
    bool m_sends_more = false;
    // The first one of the frame.
    size_t m_video_block = kVideoBlocks - 4;
    size_t m_antenna = 0;
    int m_starts = 0;
    bool m_sends_pieces = false;
    std::chrono::steady_clock::time_point m_start;
    uint32_t m_bank = 0;
    size_t m_packet = 0;
    uint32_t m_steering = 0;
};

}

//===================================================================================
//===================================================================================
// Run direct binding through the USB transport, including the handoff to ordinary video.
TEST(ModeSwitch, AvatarDirectBinding)
{
    constexpr auto chip = fakeusb::Chip::Rtl8822B;
    FakeAvatarReceiver receiver(chip);
    RunningGs gs(TransportKind::APFPV);
    gs::avatar::setSettings({});
    fakeusb::setChip(chip);
    REQUIRE(gs.chooseMode(TransportKind::Avatar));
    gs::avatar::startBinding();
    const uint32_t id = gs::avatar::bindingId();
    receiver.prepareBinding(id);
    fakeusb::setBulkSource([&receiver](int, uint8_t* buffer, int) { return receiver.nextPacket(buffer); });
    REQUIRE(gs.openAdapter() >= 0);
    const AndroidAvatarTransport& avatar = gs.manager().avatarTransport();
    const auto prompted = [&](const char* text)
    {
        return waitUntil([&]() { return avatar.getTransportMessage().find(text) != std::string::npos; }, std::chrono::seconds(15));
    };
    REQUIRE(prompted("keep it powered"));
    CHECK(fakeusb::counters().packets_sent > 0);
    receiver.signal = FakeAvatarReceiver::Signal::Silent;
    REQUIRE(prompted("restart"));
    receiver.signal = FakeAvatarReceiver::Signal::Addressed;
    REQUIRE(prompted("checking video"));
    CHECK(!gs::avatar::settings().isPaired());
    const int starts = fakeusb::programStarts();
    receiver.signal = FakeAvatarReceiver::Signal::Video;
    REQUIRE(waitUntil([]() { return gs::avatar::settings().isPaired(); }, std::chrono::seconds(15)));
    CHECK_EQ(gs::avatar::settings().goggles, id);
    CHECK_EQ(gs::avatar::settings().vtx, 0x19112233u);
    receiver.has_more_video = true;
    CHECK(waitUntil([&]() { return avatar.videoQuality() > 0.5f; }, std::chrono::seconds(30)));
    // The VTX would leave during a pause.
    CHECK_EQ(fakeusb::programStarts(), starts);
    const int sent = fakeusb::counters().packets_sent;
    CHECK(waitUntil([&]() { return fakeusb::counters().packets_sent > sent + 100; }));
    // Without a VTX it sends nothing and waits for the user.
    gs::avatar::unpair();
    REQUIRE(prompted("No VTX paired"));
    const int quiet = fakeusb::counters().packets_sent;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(fakeusb::counters().packets_sent, quiet);
    gs::avatar::startPairing();
    REQUIRE(prompted("Switch on goggles and VTX"));
    gs::avatar::cancelPairing();
    REQUIRE(prompted("No VTX paired"));
    CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
    fakeusb::setBulkSource(nullptr);
    gs::avatar::setSettings({});
}

//===================================================================================
//===================================================================================
// It listens for the goggles, then records all blocks of the VTX, sets the gain of both antennas and sends a beacon in every
// frame. An RTL8812EU, which records only one of them, takes the better one. Unplugging it ends all of that.
static void checkAvatarReceivesAllBlocks(fakeusb::Chip chip)
{
    {
        FakeAvatarReceiver receiver(chip);
        RunningGs gs(TransportKind::APFPV);
        gs::avatar::Settings settings;
        settings.goggles = 0x11223344;
        settings.vtx = 0x55667788;
        gs::avatar::setSettings(settings);
        fakeusb::setChip(chip);
        fakeusb::setBulkSource([&receiver](int, uint8_t* buffer, int) { return receiver.nextPacket(buffer); });
        REQUIRE(gs.chooseMode(TransportKind::Avatar));
        const int fd = gs.openAdapter();
        REQUIRE(fd >= 0);
        const AndroidAvatarTransport& avatar = gs.manager().avatarTransport();
        CHECK(waitUntil([&]() { return avatar.videoQuality() > 0.5f; }, std::chrono::seconds(60)));
        // The estimated SNR follows the channel. A missing picture has no extra warning chip.
        CHECK(waitUntil([&]()
                        {
                            const std::vector<gs::imgui::ExternalLinkChip> chips = avatar.overlayChips();
                            return chips.size() >= 2 && chips[1].text.starts_with("SNR: ") &&
                                   (chips[1].text.ends_with(" dB") || (chips.size() == 2 && chips[1].text == "SNR: -"));
                        }));
        CHECK(waitUntil([]() { return fakeusb::counters().packets_sent > 200; }, std::chrono::seconds(20)));
        CHECK_EQ(fakeusb::programParameter(80), static_cast<uint32_t>(gs::avatar::piecePlan().first_beacon));
        CHECK(fakeusb::programCanSend());
        if (chip == fakeusb::Chip::Rtl8822E)
        {
            CHECK(waitUntil([]() { return fakeusb::wantedReceiver().antenna == 1; }));
            // Its level is too high.
            CHECK(waitUntil([]() { return fakeusb::wantedReceiver().gain_index[1] > gs::avatar::PieceGain::kLeast; }));
        }
        else
        {
            CHECK_EQ(fakeusb::analyzerRate(), 3);
            // The same level at both antennas, but too much of it.
            CHECK(fakeusb::gainIndex(0) > gs::avatar::PieceGain::kLeast);
            CHECK(fakeusb::gainIndex(1) > gs::avatar::PieceGain::kLeast);
        }
        fakeusb::unplug(fd);
        CHECK(waitUntil([&]() { return avatar.videoQuality() == 0.0f; }, std::chrono::seconds(5)));
        fakeusb::setBulkSource(nullptr);
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        gs::avatar::setSettings({});
    }
    checkNoViolations("Avatar with all blocks");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

TEST(ModeSwitch, AvatarReceivesAllBlocks) { checkAvatarReceivesAllBlocks(fakeusb::Chip::Rtl8822B); }
TEST(ModeSwitch, AvatarReceivesAllBlocksRtl8812eu) { checkAvatarReceivesAllBlocks(fakeusb::Chip::Rtl8822E); }

// An RTL8812BU that has changed to USB 3 only answers short reads, and stores wrong values while it receives packets. The
// spectrum gave up at the first recording.
TEST(ModeSwitch, SpectrumWorksOverUsb3)
{
    {
        RunningGs gs(TransportKind::APFPV);
        s_groundstation_config.wifiBand = GS_WIFI_BAND_5_8_GHZ;
        REQUIRE(gs.chooseMode(TransportKind::Spectrum));
        const gs::spectrum::SweepStep step = gs::spectrum::sweepSteps(gs::spectrum::Band::Ghz58)[4];
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        fakeusb::setUsb3Port(true, true);
        fakeusb::setNoiseSource(step.channel);
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([]() { return !gs::spectrum::currentSpectrum()->signals.empty(); }));
        for (const gs::spectrum::Signal& signal : gs::spectrum::currentSpectrum()->signals)
        {
            CHECK(std::abs(signal.mhz - step.center_mhz) < 16.0f);
        }
        CHECK(gs::spectrum::currentSpectrum()->listening);
        CHECK(fakeusb::isUsb3());
        CHECK_EQ(fakeusb::analyzerRate(), 1);
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
    }
    checkNoViolations("spectrum over USB 3");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

// An RTL8812EU has other registers and no 2.4 GHz receiver.
TEST(ModeSwitch, SpectrumWorksWithAnRtl8812eu)
{
    {
        RunningGs gs(TransportKind::APFPV);
        s_groundstation_config.wifiBand = GS_WIFI_BAND_5_8_GHZ;
        REQUIRE(gs.chooseMode(TransportKind::Spectrum));
        const gs::spectrum::SweepStep step = gs::spectrum::sweepSteps(gs::spectrum::Band::Ghz58)[4];
        fakeusb::setChip(fakeusb::Chip::Rtl8822E);
        fakeusb::setNoiseSource(step.channel);
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([]() { return !gs::spectrum::currentSpectrum()->signals.empty(); }));
        for (const gs::spectrum::Signal& signal : gs::spectrum::currentSpectrum()->signals)
        {
            CHECK(std::abs(signal.mhz - step.center_mhz) < 16.0f);
        }

        gs::spectrum::allowSpectrumBands(GS_WIFI_BAND_2_4_GHZ);
        CHECK(waitUntil([]()
        {
            return gs::spectrum::currentSpectrum()->message.find("2.4 GHz") != std::string::npos;
        }));
        CHECK(!gs::spectrum::currentSpectrum()->listening);
        gs::spectrum::allowSpectrumBands(GS_WIFI_BAND_5_8_GHZ);
        CHECK(waitUntil([]() { return gs::spectrum::currentSpectrum()->listening; }));
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
    }
    checkNoViolations("spectrum with an RTL8812EU");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

//===================================================================================
//===================================================================================
// A VTX on 5805 MHz, a little off, so near that the samples are cut off at the normal gain. The spectrum gives its exact
// channel. In a third of the recordings it pauses.
static void checkAvatarInSpectrum(fakeusb::Chip chip)
{
    {
        RunningGs gs(TransportKind::APFPV);
        s_groundstation_config.wifiBand = GS_WIFI_BAND_5_8_GHZ;
        constexpr float kMhz = 5805.0f;
        std::mt19937 random(5);
        avatar_test::Content content;
        content.video.resize(1000, 0x35);
        avatar_test::Conditions conditions;
        conditions.offset_mhz = 0.0;
        conditions.carrier_error = 25000.0;
        conditions.noise_db = 25.0;
        const std::vector<uint64_t> signal = avatar_test::makeRecording(content, 1, 4, conditions, random);
        std::atomic<int> recordings = {0};
        fakeusb::setRecordingSource([&](int channel, uint64_t* samples, size_t count)
        {
            // The passes over the band are 40 MHz wide, with the channel at the lower half.
            const bool look = channel == gs::spectrum::tuneChannel(kMhz);
            const auto& steps = gs::spectrum::sweepSteps(gs::spectrum::Band::Ghz58);
            const bool sweep = std::any_of(steps.begin(), steps.end(), [&](const gs::spectrum::SweepStep& step)
            {
                return step.channel == channel && kMhz >= step.from_mhz && kMhz < step.to_mhz;
            });
            const bool pause = !sweep && recordings++ % 3 == 0;
            const int receiver_gain = fakeusb::gainIndex(0) - (chip == fakeusb::Chip::Rtl8822E ? 0x30 : 0x20);
            const float gain = (look || sweep) && !pause ? 12.0f * std::pow(10.0f, -0.05f * static_cast<float>(receiver_gain)) : 0.01f;
            for (size_t n = 0; n < count; n++)
            {
                const auto part = [&](int shift)
                {
                    const int value = static_cast<int>(static_cast<int64_t>(signal[n % signal.size()] << (52 - shift)) >> 52);
                    return static_cast<uint64_t>(std::clamp(static_cast<int>(std::lround(gain * static_cast<float>(value))), -2048, 2047) & 0xfff);
                };
                samples[n] = part(0) | part(12) << 12 | part(44) << 24 | part(32) << 36;
            }
        });
        fakeusb::setChip(chip);
        REQUIRE(gs.chooseMode(TransportKind::Spectrum));
        REQUIRE(gs.openAdapter() >= 0);
        const auto avatar = []() -> std::optional<gs::spectrum::Signal>
        {
            for (const gs::spectrum::Signal& found : gs::spectrum::currentSpectrum()->signals)
            {
                if (found.kind == gs::spectrum::SignalKind::Avatar)
                {
                    return found;
                }
            }
            return std::nullopt;
        };
        CHECK(waitUntil([&]() { return avatar().has_value(); }, std::chrono::seconds(20)));
        const std::optional<gs::spectrum::Signal> found = avatar();
        REQUIRE(found.has_value());
        CHECK_EQ(found->mhz, kMhz);
        CHECK(found->reception == gs::spectrum::Reception::Good);
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        fakeusb::setRecordingSource(nullptr);
    }
    checkNoViolations("Avatar in the spectrum");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

TEST(ModeSwitch, SpectrumFindsTheChannelOfAnAvatar)
{
    checkAvatarInSpectrum(fakeusb::Chip::Rtl8822B);
}

TEST(ModeSwitch, SpectrumFindsTheChannelOfAnAvatarRtl8812eu)
{
    checkAvatarInSpectrum(fakeusb::Chip::Rtl8822E);
}

//===================================================================================
//===================================================================================
// The rows of the Statistics overlay in the Analog mode.
static std::map<std::string, std::string> analogStatistics()
{
    std::map<std::string, std::string> rows;
    for (const OpenIpcStatsRow& row : gs::analog::statistics().rows)
    {
        rows[row.name] = row.value;
    }
    return rows;
}

//===================================================================================
//===================================================================================
// The whole way of the picture, from the chip's packets to the renderer.
static void checkAnalogPicture(fakeusb::Chip chip)
{
    {
        RunningGs gs(TransportKind::APFPV);
        gs::analog::selectChannel(gs::analog::channelIndex("A1"));
        std::atomic<int> pictures = {0};
        std::atomic<int> clears = {0};
        std::atomic<int> width = {0};
        std::atomic<int> middle = {0};
        AndroidAnalogTransport& analog = gs.manager().analogTransport();
        analog.setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int w, int h, uint32_t number)
        {
            if (!pixels)
            {
                clears++;
                return;
            }
            // A display that shows only every second picture, and each of them for two refreshes.
            gs::latency::markShown(number / 2);
            gs::latency::markShown(number / 2);
            width = w;
            middle = (*pixels)[static_cast<size_t>(4 * (h / 2 * w + w / 2))];
            pictures++;
        });
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });

        REQUIRE(gs.chooseMode(TransportKind::Analog));
        CHECK(!s_transport->getTransportMessage().empty());
        // The adapter is there, but cannot do it.
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([]() { return s_transport->getTransportMessage().find("RTL8812BU") != std::string::npos; }));
        CHECK_EQ(fakeusb::counters().control_transfers, 0);

        fakeusb::setChip(chip);
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([]() { return fakeusb::programStarts() == 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK_EQ(pictures.load(), 0);
        CHECK_EQ(analog.overlayChips().size(), 2u);
        CHECK(analog.overlayChips().back().text.starts_with("SNR: "));

        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        CHECK(waitUntil([&]() { return pictures > 3; }));
        // A strong signal may already come as pairs of the converters.
        CHECK(width == 384 || width == 768);
        CHECK(std::abs(middle - 128) < 12);
        CHECK_EQ(fakeusb::programStarts(), 2);
        CHECK_EQ(fakeusb::programEnds(), 1);
        // 34 dB above the noise with an RTL8812EU, 39 dB with an RTL8812BU.
        CHECK(waitUntil([&]() { return analog.videoQuality() > 0.8f; }));
        CHECK(analog.overlayChips().front().text == "A3 5825 MHz");
        // Received and shown pictures have a number each. Half of the pictures missing on the display is an alert.
        const auto numbers_are_right = [&]()
        {
            const std::vector<gs::imgui::ExternalLinkChip> chips = analog.overlayChips();
            int received = 0;
            int shown = 0;
            return chips.size() == 4 && chips[1].text.ends_with(" dB") && !chips[2].alert && chips[3].alert &&
                   std::sscanf(chips[2].text.c_str(), "PAL %d FPS", &received) == 1 &&
                   std::sscanf(chips[3].text.c_str(), "%d", &shown) == 1 && chips[3].text == std::to_string(shown) && shown > 0 && std::abs(2 * shown - received) <= 8;
        };
        CHECK(waitUntil(numbers_are_right, std::chrono::seconds(4)));
        // The Statistics overlay follows once a second. Decoding and drawing have one or two threads.
        CHECK(waitUntil([]()
        {
            const std::map<std::string, std::string> rows = analogStatistics();
            float samples = 0.0f;
            int lines = 0;
            int received = 0;
            int shown = 0;
            int load = 0;
            int delay = 0;
            return (std::sscanf(rows.at("Samples").c_str(), "%f of 5 MS/s", &samples) == 1 || std::sscanf(rows.at("Samples").c_str(), "%f/5 MS/s, pairs", &samples) == 1) && samples > 1.0f && std::sscanf(rows.at("Sync").c_str(), "%d %%, 0 relocks", &lines) == 1 &&
                   lines > 95 && std::sscanf(rows.at("Pictures/s").c_str(), "PAL %d, shown %d", &received, &shown) == 2 && std::abs(2 * shown - received) <= 8 &&
                   std::sscanf(rows.at("CPU load %").c_str(), "%d", &load) == 1 && load > 0 && std::sscanf(rows.at("Delay ms").c_str(), "%d, screen -", &delay) == 1 && delay < 500;
        }, std::chrono::seconds(6)));
        for (const auto& [name, text] : analogStatistics())
        {
            LOGI("Statistics: {}: {}", name, text);
        }
        if (chip == fakeusb::Chip::Rtl8822E)
        {
            // This camera is near: antenna A twice, and the gain of antenna B goes with it.
            CHECK(waitUntil([]() { return fakeusb::debugPort() == fakeusb::kPortAntennaA && fakeusb::gainIndex(0) == fakeusb::gainIndex(1); },
                            std::chrono::seconds(8)));
        }

        // The last picture stays on another channel without a camera.
        gs::analog::selectChannel(gs::analog::channelIndex("A4"));
        CHECK(waitUntil([&]() { return fakeusb::programStarts() == 3 && analog.overlayChips().size() == 2; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        CHECK(analog.isPictureShown());
        CHECK(std::abs(middle - 128) < 12);
        CHECK(waitUntil([]() { return analogStatistics().at("Sync") == "unlocked"; }));
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        const int before = pictures;
        CHECK(waitUntil([&]() { return pictures > before; }));

        // Leaving the mode while pictures come. Only this takes the picture from the screen.
        CHECK_EQ(clears.load(), 0);
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        CHECK_EQ(clears.load(), 1);
        CHECK(!analog.showLastPicture());
        CHECK_EQ(fakeusb::programEnds(), fakeusb::programStarts());
        CHECK_EQ(fakeusb::liveRadios(), 0);

        // And an adapter that is pulled out.
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        const int fd = gs.openAdapter();
        REQUIRE(fd >= 0);
        const int shown = pictures;
        CHECK(waitUntil([&]() { return pictures > shown; }));
        fakeusb::unplug(fd);
        CHECK(waitUntil([&]() { return !analog.isUsbAdapterRunning(); }));
        CHECK_EQ(clears.load(), 1);
        // For the end of a playback.
        const int last = pictures;
        CHECK(analog.showLastPicture());
        CHECK_EQ(pictures.load(), last + 1);
        CHECK(gs.chooseMode(TransportKind::Spectrum));
        CHECK_EQ(clears.load(), 2);
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

TEST(ModeSwitch, AnalogShowsThePictureOfTheChosenChannel)
{
    checkAnalogPicture(fakeusb::Chip::Rtl8822B);
}

TEST(ModeSwitch, AnalogShowsThePictureOfTheChosenChannelRtl8812eu)
{
    checkAnalogPicture(fakeusb::Chip::Rtl8822E);
}

//===================================================================================
//===================================================================================
// A strong signal is received with pairs of the converters and shown larger, a weak one as before. The change takes no picture
// away, and a recording of the raw samples gets normal ones.
static void checkAnalogPairs(fakeusb::Chip chip)
{
    const bool is_8822e = chip == fakeusb::Chip::Rtl8822E;
    {
        constexpr std::chrono::seconds kLong(20);
        const auto pairs = [is_8822e] { return fakeusb::analyzerSource() == (is_8822e ? 16 : 11); };
        const auto normal = [is_8822e] { return fakeusb::analyzerSource() == (is_8822e ? 0 : 4); };
        RunningGs gs(TransportKind::APFPV);
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        std::atomic<int> pictures = {0};
        std::atomic<int> width = {0};
        std::atomic<int> clears = {0};
        gs.manager().analogTransport().setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int w, int, uint32_t)
        {
            width = w;
            pictures += pixels ? 1 : 0;
            clears += pixels ? 0 : 1;
        });
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float x, float) { return 0.2f + 0.6f * x; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(chip);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        // The camera of the test is slower than a real one, so that a second of its signal takes longer.
        CHECK(waitUntil(pairs, kLong));
        CHECK(waitUntil([&] { return width == 768; }, kLong));
        CHECK(waitUntil([] { return analogStatistics().at("Samples").ends_with(", pairs"); }, kLong));
        // The gain settles at about 9 dB more than for normal samples.
        std::this_thread::sleep_for(std::chrono::seconds(1));
        CHECK(pairs());
        CHECK(std::abs(fakeusb::gainIndex(0) - 0x2f) <= 4);
        CHECK(waitUntil([] { return analogStatistics().at("Sync") == "100 %, 0 relocks"; }, kLong));

        const AnalogReceiver::Antenna weak = {4.0f};
        camera.setAntennas(weak, weak);
        CHECK(waitUntil(normal, kLong));
        CHECK(waitUntil([&] { return width == 384; }, kLong));
        std::this_thread::sleep_for(std::chrono::seconds(2));
        CHECK(normal());
        camera.setAntennas({170.0f}, {170.0f});
        CHECK(waitUntil(pairs, kLong));
        if (is_8822e)
        {
            // Its pairs are of antenna A only, and B is needed now.
            CHECK(fakeusb::debugPort() != fakeusb::kPortAntennaB);
            camera.setAntennas(weak, {170.0f});
            CHECK(waitUntil([] { return fakeusb::debugPort() == fakeusb::kPortAntennaB; }, kLong));
            std::this_thread::sleep_for(std::chrono::seconds(4));
            CHECK(normal());
            CHECK_EQ(width.load(), 384);
            camera.setAntennas({170.0f}, {170.0f});
            CHECK(waitUntil(pairs, kLong));
            CHECK(fakeusb::debugPort() != fakeusb::kPortAntennaB);
        }

        CHECK_EQ(clears.load(), 0);
        CHECK_EQ(fakeusb::programStarts(), 1);

        // Switched off in the menu: as before there were pairs.
        CHECK(gs::analog::finerDetailsPossible());
        gs::analog::setFinerDetails(false);
        CHECK(waitUntil(normal, kLong));
        CHECK(waitUntil([&] { return width == 384; }, kLong));
        std::this_thread::sleep_for(std::chrono::seconds(4));
        CHECK(normal());
        CHECK_EQ(width.load(), 384);
        CHECK_EQ(fakeusb::programStarts(), 2);
        gs::analog::setFinerDetails(true);
        CHECK(waitUntil(pairs, kLong));
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog pairs");
}

TEST(ModeSwitch, AnalogTakesPairsOfAStrongSignal) { checkAnalogPairs(fakeusb::Chip::Rtl8822B); }

TEST(ModeSwitch, AnalogTakesPairsOfAStrongSignalRtl8812eu) { checkAnalogPairs(fakeusb::Chip::Rtl8822E); }

// A camera that goes away in the middle of a field: snow must not be what stays on the screen.
TEST(ModeSwitch, AnalogKeepsTheLastGoodPicture)
{
    {
        RunningGs gs(TransportKind::APFPV);
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        AndroidAnalogTransport& analog = gs.manager().analogTransport();
        std::mutex mutex;
        AndroidAnalogTransport::Pixels shown;
        std::atomic<int> pictures = {0};
        std::atomic<int> clears = {0};
        analog.setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int, int, uint32_t)
        {
            const std::lock_guard<std::mutex> lock(mutex);
            shown = pixels;
            pictures += pixels ? 1 : 0;
            clears += pixels ? 0 : 1;
        });
        // Share of the pixels that are far from the grey of the camera.
        const auto snow = [&]
        {
            const std::lock_guard<std::mutex> lock(mutex);
            size_t far = 0;
            for (size_t n = 0; shown && n < shown->size(); n += 4)
            {
                far += std::abs((*shown)[n] - 128) > 40 ? 1 : 0;
            }
            return shown ? 4.0 * static_cast<double>(far) / static_cast<double>(shown->size()) : 1.0;
        };
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        const AnalogReceiver::Antenna near = {170.0f};
        const AnalogReceiver::Antenna gone = {0.0f};
        // The field is cut at another place every time.
        for (int round = 0; round < 6; round++)
        {
            const int before = pictures;
            camera.setAntennas(near, near);
            // The status line follows after half a second. A camera that was there for less than 0.2 s leaves no snow.
            // The camera of the test may need several times as long as a real one to compute its samples.
            constexpr std::chrono::seconds kLong(20);
            REQUIRE(waitUntil([&]() { return pictures > before + 30 && analog.overlayChips().size() == 4; }, kLong));
            CHECK(!gs::analog::pictureStalled());
            std::this_thread::sleep_for(std::chrono::milliseconds(3 * round));
            camera.setAntennas(gone, gone);
            CHECK(waitUntil([&]() { return analog.overlayChips().size() == 2; }));
            // Like an analog receiver it goes on with snow for three seconds, and then the good picture is back.
            CHECK(snow() > 0.2);
            CHECK(!gs::analog::pictureStalled());
            CHECK(waitUntil([&]() { return snow() < 0.05; }, kLong));
            CHECK(waitUntil([]() { return gs::analog::pictureStalled(); }));
            const int last = pictures;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            CHECK_EQ(pictures.load(), last);
        }
        CHECK_EQ(clears.load(), 0);
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        CHECK_EQ(clears.load(), 1);
        CHECK(!gs::analog::pictureStalled());
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog last picture");
}

// The RTL8812EU gives antenna A twice while that one receives the camera well, and both antennas otherwise.
TEST(ModeSwitch, AnalogTakesTheSecondAntennaWhenTheFirstOneFails)
{
    {
        // A change back takes 2 s.
        constexpr std::chrono::seconds kLong(10);
        using Antenna = AnalogReceiver::Antenna;
        const Antenna near = {170.0f};
        const Antenna nearer = {500.0f};
        const Antenna faded = {1.5f};
        const Antenna disturbed = {0.0f, 400.0f};
        const Antenna dead = {0.0f, 0.0f, true};
        const auto antennaA = [] { return fakeusb::debugPort() == fakeusb::kPortAntennaA; };
        const auto bothAntennas = [] { return fakeusb::debugPort() == fakeusb::kPortAntennaB; };

        RunningGs gs(TransportKind::APFPV);
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        std::atomic<int> pictures = {0};
        gs.manager().analogTransport().setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int, int, uint32_t) { pictures += pixels ? 1 : 0; });
        const auto picturesCome = [&]
        {
            const int before = pictures;
            return waitUntil([&]() { return pictures >= before + 20; }, kLong);
        };
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(false, [](float x, float) { return 0.2f + 0.6f * x; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(fakeusb::Chip::Rtl8822E);
        camera.setAntennas(near, nearer);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(picturesCome());
        CHECK(waitUntil(antennaA, kLong));

        const size_t states_before = fakeusb::receiverStates().size();
        camera.setAntennas(faded, nearer);
        CHECK(waitUntil(bothAntennas, kLong));
        CHECK(picturesCome());
        CHECK(bothAntennas());
        // Antenna B is strong, so it must never get more gain after the change, as the weak antenna A needs.
        const std::vector<fakeusb::ReceiverState> states = fakeusb::receiverStates();
        for (size_t n = states_before + 1; n < states.size(); n++)
        {
            CHECK(states[n - 1].port != fakeusb::kPortAntennaB || states[n].gain_index[1] >= states[n - 1].gain_index[1]);
        }
        CHECK(std::abs(fakeusb::gainIndex(1) - 0x41) <= 4);

        camera.setAntennas(near, nearer);
        CHECK(waitUntil(antennaA, kLong));
        CHECK(picturesCome());
        CHECK(antennaA());

        // Antenna A is loud, but not from the camera. It must not come back for that.
        camera.setAntennas(disturbed, near);
        CHECK(waitUntil(bothAntennas, kLong));
        CHECK(picturesCome());
        std::this_thread::sleep_for(std::chrono::seconds(3));
        CHECK(bothAntennas());
        CHECK(picturesCome());

        // From the start of the reception.
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        camera.setAntennas(dead, near);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(picturesCome());
        CHECK(bothAntennas());
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog antennas");
}

// One failed register write ends the reception, but the adapter is still there: its program must not go on
// sending.
TEST(ModeSwitch, AnalogEndsTheProgramAfterAnError)
{
    for (const fakeusb::Chip chip : {fakeusb::Chip::Rtl8822B, fakeusb::Chip::Rtl8822E})
    {
        RunningGs gs(TransportKind::APFPV);
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        gs.manager().analogTransport().setFrameSink([](const AndroidAnalogTransport::Pixels&, int, int, uint32_t) {});
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(false, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(chip);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([&]() { return gs.manager().analogTransport().isPictureShown(); }));
        const int starts = fakeusb::programStarts();
        CHECK_EQ(fakeusb::programEnds(), starts - 1);
        // The level changes, so the gain has to.
        fakeusb::failNextGainWrite();
        camera.setAntennas({1000.0f}, {1000.0f});
        CHECK(waitUntil([&]() { return !gs.manager().analogTransport().isUsbAdapterRunning(); }));
        CHECK_EQ(fakeusb::programEnds(), starts);
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog error");
}

// Leaving the mode while a transfer of the sample stream is being submitted again: a cancel that comes
// before that must not leave it waiting for samples that never come.
TEST(ModeSwitch, AnalogEndsWhileATransferIsSubmitted)
{
    {
        RunningGs gs(TransportKind::APFPV);
        fakeusb::setBulkSource([](int, uint8_t*, int) { return 0; });
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        for (int n = 0; n < 5; n++)
        {
            REQUIRE(gs.chooseMode(TransportKind::Analog));
            const int starts = fakeusb::programStarts();
            REQUIRE(gs.openAdapter() >= 0);
            REQUIRE(waitUntil([starts]() { return fakeusb::programStarts() == starts + 1; }));
            fakeusb::setBulkSubmitTime(20);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
            fakeusb::setBulkSubmitTime(0);
        }
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog transfers");
}

//===================================================================================
//===================================================================================
// What the receiver of the search has to cope with: a camera right beside it, whose signal is ten times
// too large for the converter, and at one antenna something louder than the camera.
static void checkAnalogSearchReceiver(fakeusb::Chip chip, bool usb3 = false)
{
    {
        RunningGs gs(TransportKind::APFPV);
        FakeRecordings recordings;
        fakeusb::setRecordingSource([&recordings](int channel, uint64_t* samples, size_t count) { recordings.record(channel, samples, count); });
        fakeusb::setChip(chip);
        fakeusb::setUsb3Port(usb3, usb3);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        const auto finds = [](const std::string& what)
        {
            gs::analog::selectChannel(gs::analog::channelIndex("A6"));
            gs::analog::startSearch();
            CHECK(waitUntil([] { return !gs::analog::searchWanted(); }, std::chrono::seconds(15)));
            if (gs::analog::selectedChannel() != gs::analog::channelIndex("A3"))
            {
                test::reportFailure(__FILE__, __LINE__, what + ": " + gs::analog::channels()[static_cast<size_t>(gs::analog::selectedChannel())].name);
            }
        };
        recordings.setCamera(20000.0);
        finds("a near camera");
        recordings.setCamera(300.0);
        recordings.setOther(5822.0, 900.0);
        finds("a louder transmitter at the other antenna");
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        fakeusb::setRecordingSource(nullptr);
        gs::analog::takeChannelFound();
    }
    checkNoViolations("near camera");
}

TEST(ModeSwitch, AnalogSearchHearsNearCamerasAndBothAntennas)
{
    checkAnalogSearchReceiver(fakeusb::Chip::Rtl8822B);
}

TEST(ModeSwitch, AnalogSearchHearsNearCamerasAndBothAntennasUsb3)
{
    checkAnalogSearchReceiver(fakeusb::Chip::Rtl8822B, true);
}

TEST(ModeSwitch, AnalogSearchHearsNearCamerasAndBothAntennasRtl8812eu)
{
    checkAnalogSearchReceiver(fakeusb::Chip::Rtl8822E);
}

//===================================================================================
//===================================================================================
// From the menu's request to the picture of the camera found.
static void checkAnalogSearch(fakeusb::Chip chip)
{
    {
        RunningGs gs(TransportKind::APFPV);
        gs::analog::takeChannelFound();
        gs::analog::selectChannel(gs::analog::channelIndex("A1"));
        std::atomic<int> pictures = {0};
        AndroidAnalogTransport& analog = gs.manager().analogTransport();
        analog.setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int, int, uint32_t) { pictures += pixels ? 1 : 0; });
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        FakeRecordings recordings;
        fakeusb::setRecordingSource([&recordings](int channel, uint64_t* samples, size_t count) { recordings.record(channel, samples, count); });
        fakeusb::setChip(chip);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        // Without an adapter it waits for one.
        gs::analog::startSearch();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(gs::analog::searchView().running);
        CHECK(analog.overlayChips().back().text == "Searching");
        REQUIRE(gs.openAdapter() >= 0);
        const auto ended = [] { return !gs::analog::searchWanted(); };
        // A round over the band takes 2 s here.
        constexpr std::chrono::seconds kRound(15);
        CHECK(waitUntil(ended, kRound));
        CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
        CHECK(gs::analog::takeChannelFound());
        CHECK(waitUntil([&]() { return pictures > 3; }));

        // The same camera again is not another one.
        gs::analog::startSearch();
        CHECK(waitUntil(ended, kRound));
        CHECK(gs::analog::searchView().message == "No other camera found");
        CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
        int before = pictures;
        CHECK(waitUntil([&]() { return pictures > before + 3; }));

        // A stopped search leaves the channel, and the picture comes back.
        gs::analog::startSearch();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(gs::analog::searchWanted());
        gs::analog::stopSearch();
        before = pictures;
        CHECK(waitUntil([&]() { return pictures > before + 3; }));
        CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
        CHECK(!gs::analog::takeChannelFound());

        // Leaving the mode ends the search.
        gs::analog::startSearch();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        CHECK(!gs::analog::searchWanted());
        CHECK(!gs::analog::searchView().visible);
        CHECK_EQ(fakeusb::programEnds(), fakeusb::programStarts());
        CHECK_EQ(fakeusb::liveRadios(), 0);

        // An adapter that is pulled out: the search goes on with the next one.
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        gs::analog::selectChannel(gs::analog::channelIndex("A1"));
        gs::analog::startSearch();
        const int fd = gs.openAdapter();
        REQUIRE(fd >= 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        fakeusb::unplug(fd);
        CHECK(waitUntil([&]() { return !analog.isUsbAdapterRunning(); }));
        CHECK(gs::analog::searchWanted());
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil(ended, kRound));
        CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
        CHECK(gs.chooseMode(TransportKind::WifiChannelScan));
        fakeusb::setBulkSource(nullptr);
        fakeusb::setRecordingSource(nullptr);
        gs::analog::takeChannelFound();
    }
    checkNoViolations("analog search");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

TEST(ModeSwitch, AnalogSearchFindsTheCameraAndShowsIt)
{
    checkAnalogSearch(fakeusb::Chip::Rtl8822B);
}

TEST(ModeSwitch, AnalogSearchFindsTheCameraAndShowsItRtl8812eu)
{
    checkAnalogSearch(fakeusb::Chip::Rtl8822E);
}

// The MP4 recorder reads the header back when it ends a file, to write the duration into it:
// the descriptor the transport gives it must be readable too.
TEST(ModeSwitch, OpenIpcRecordsIntoAReadableFile)
{
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / ("gs_openipc_recording_" + std::to_string(getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    FileRecordingsStorage storage(directory.string());
    s_recordingsStorage = &storage;
    {
        RunningGs gs(TransportKind::RawBroadcast);
        REQUIRE(gs.chooseMode(TransportKind::OpenIpcWfb));
        storage.toggleRecording(0, 0, "test");
        CHECK(storage.isRecording());
        const auto descriptor = [&directory]()
        {
            for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd"))
            {
                std::error_code error;
                const std::filesystem::path target = std::filesystem::read_symlink(entry.path(), error);
                if (!error && target.parent_path() == directory && target.extension() == ".mp4")
                {
                    return std::stoi(entry.path().filename().string());
                }
            }
            return -1;
        };
        // The thread of the recorder creates it.
        REQUIRE(waitUntil([&]() { return descriptor() >= 0; }));
        CHECK_EQ(fcntl(descriptor(), F_GETFL) & O_ACCMODE, O_RDWR);
        storage.toggleRecording(0, 0, "test");
        CHECK(!storage.isRecording());
        CHECK(storage.recordingAlert().empty());
    }
    s_recordingsStorage = nullptr;
    // No video came, and an empty file is of no use.
    CHECK_EQ(storage.listRecordings().size(), size_t{0});
    std::filesystem::remove_all(directory);
}

// The raw samples of the Analog mode in a file, with a video beside it.
TEST(ModeSwitch, AnalogSamplesAreRecorded)
{
    prepareAviBuffersOnce();
    gs::analog::SampleRecorder& recorder = gs::analog::sampleRecorder();
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / ("gs_analog_samples_" + std::to_string(getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const auto files = [&directory](const std::string& extension)
    {
        std::vector<std::filesystem::path> found;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
        {
            if (entry.path().extension() == extension)
            {
                found.push_back(entry.path());
            }
        }
        return found;
    };
    FileRecordingsStorage storage(directory.string());
    s_recordingsStorage = &storage;
    {
        RunningGs gs(TransportKind::APFPV);
        // Not in another mode.
        recorder.toggle();
        CHECK(!recorder.isRecording());

        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        std::atomic<int> pictures = {0};
        gs.manager().analogTransport().setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int, int, uint32_t)
        {
            pictures += pixels ? 1 : 0;
        });
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float x, float) { return x < 0.5f ? 0.3f : 0.7f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        const auto waitForPictures = [&](int count)
        {
            const int before = pictures;
            return waitUntil([&]() { return pictures >= before + count; });
        };
        REQUIRE(gs.chooseMode(TransportKind::Analog));

        // Without an adapter there is nothing to record, and the user is told.
        recorder.toggle();
        CHECK(recorder.isRecording());
        recorder.toggle();
        CHECK(waitUntil([&]() { return !recorder.isRecording(); }));
        CHECK(!recorder.alert().empty());
        CHECK(files(".iq").empty());

        REQUIRE(gs.openAdapter() >= 0);
        REQUIRE(waitForPictures(3));
        recorder.toggle();
        CHECK(waitForPictures(10));
        CHECK(storage.isRecording());
        CHECK(recorder.alert().empty());
        // It goes on after another channel.
        gs::analog::selectChannel(gs::analog::channelIndex("A4"));
        CHECK(waitUntil([]() { return fakeusb::programStarts() == 2; }));
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        CHECK(waitForPictures(10));
        recorder.toggle();
        CHECK(waitUntil([&]() { return !recorder.isRecording(); }));
        // The video that it started ends with it.
        CHECK(!storage.isRecording());
        CHECK_EQ(files(".iq").size(), size_t{1});

        // A video of the user goes on. Leaving the mode ends both.
        storage.toggleRecording(0, 0, "test");
        recorder.toggle();
        CHECK(waitForPictures(5));
        recorder.toggle();
        CHECK(waitUntil([&]() { return !recorder.isRecording(); }));
        CHECK(storage.isRecording());
        recorder.toggle();
        CHECK(waitForPictures(5));
        CHECK(gs.chooseMode(TransportKind::APFPV));
        CHECK(!recorder.isRecording());
        CHECK(!storage.isRecording());
        CHECK_EQ(files(".iq").size(), size_t{3});
        fakeusb::setBulkSource(nullptr);
    }
    s_recordingsStorage = nullptr;

    // The first file gives the same picture again.
    std::vector<std::filesystem::path> samples = files(".iq");
    REQUIRE(!samples.empty());
    std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return std::filesystem::last_write_time(a) < std::filesystem::last_write_time(b); });
    RecordingReader reader(samples[0].string());
    REQUIRE(reader.hasHeaders());
    int fields = 0;
    int left = 0;
    int right = 0;
    gs::analog::AnalogDecoder decoder([&](const gs::analog::AnalogDecoder::Field& field)
    {
        fields++;
        const uint8_t* middle = field.pixels + field.width * (field.height / 2);
        left = middle[field.width / 4];
        right = middle[3 * field.width / 4];
    });
    uint32_t restarts = 0;
    uint64_t last_time = 0;
    while (reader.next())
    {
        const gs::analog::samplefile::BlockHeader& header = reader.header();
        CHECK(header.time_us >= last_time);
        last_time = header.time_us;
        CHECK(header.channel_mhz == 5825 || header.channel_mhz == 5845 || header.channel_mhz == 5805);
        CHECK(header.gain[0] >= gs::analog::kMinGainIndex && header.gain[0] <= gs::analog::kMaxGainIndex);
        CHECK_EQ(int{header.both_antennas}, 1);
        CHECK_EQ(int{header.rtl8822e}, 0);
        if (reader.isNewRun())
        {
            restarts++;
            decoder.reset();
        }
        if (reader.lost() > 0)
        {
            decoder.skip(uint64_t{reader.lost()} * RecordingReader::kBlock);
        }
        decoder.push(reader.samples(), RecordingReader::kBlock);
    }
    // The other channel may have ended before its first block came.
    CHECK(restarts == 1 || restarts == 2);
    CHECK_EQ(int{reader.header().channel_mhz}, 5825);
    CHECK(fields > 15);
    CHECK(std::abs(left - 77) < 12);
    CHECK(std::abs(right - 179) < 12);
    std::filesystem::remove_all(directory);
    checkNoViolations("analog samples");
}

// From the record key over the file to the pictures of the playback.
TEST(ModeSwitch, AnalogIsRecordedAndPlayed)
{
    prepareAviBuffersOnce();
    for (const auto& [pal, wide] : {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}, std::pair{false, true}})
    {
        const std::filesystem::path directory =
            std::filesystem::temp_directory_path() / ("gs_analog_recording_" + std::to_string(getpid()));
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        FileRecordingsStorage storage(directory.string());
        s_recordingsStorage = &storage;
        {
            RunningGs gs(TransportKind::APFPV);
            gs::analog::selectChannel(gs::analog::channelIndex("A3"));
            gs::analog::setWidePicture(wide);
            // Of the 16:9 pictures the display stretches those of PAL. In the file they are stretched all the same.
            gs.manager().analogTransport().setStretchedByDisplay([pal = pal]() { return pal; });
            std::atomic<int> pictures = {0};
            std::atomic<int> picture_width = {0};
            gs.manager().analogTransport().setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int width, int, uint32_t)
            {
                pictures += pixels ? 1 : 0;
                picture_width = pixels ? width : picture_width.load();
            });
            AnalogSignal signal(pal, [](float x, float) { return x < 0.5f ? 0.3f : 0.7f; });
            signal.setColours([](float x, float) { return x < 0.5f ? std::array{0.3f, 0.5f, 0.7f} : std::array{0.7f, 0.5f, 0.3f}; });
            FakeSampleStream camera(gs::analog::tuneChannel(5825), std::move(signal));
            fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
            fakeusb::setChip(fakeusb::Chip::Rtl8822B);
            const auto waitForPictures = [&](int count)
            {
                const int before = pictures;
                return waitUntil([&]() { return pictures >= before + count; });
            };

            REQUIRE(gs.chooseMode(TransportKind::Analog));
            REQUIRE(gs.openAdapter() >= 0);
            REQUIRE(waitForPictures(3));
            // Pairs of the converters may be there already.
            const int narrow = pal ? 384 : wide ? 426 : 320;
            CHECK(picture_width == narrow || picture_width == 2 * narrow);
            CHECK(storage.listRecordings().empty());
            storage.toggleRecording(0, 0, "test");
            CHECK(storage.isRecording());
            CHECK(waitForPictures(10));
            // The recording goes on after another channel.
            gs::analog::selectChannel(gs::analog::channelIndex("A4"));
            CHECK(waitUntil([]() { return fakeusb::programStarts() == 2; }));
            gs::analog::selectChannel(gs::analog::channelIndex("A3"));
            CHECK(waitForPictures(10));
            CHECK(storage.isRecording());
            // Leaving the mode ends it, with a file that can be played.
            CHECK(gs.chooseMode(TransportKind::APFPV));
            CHECK(!storage.isRecording());
            fakeusb::setBulkSource(nullptr);
        }
        s_recordingsStorage = nullptr;

        const std::vector<RecordingEntry> entries = storage.listRecordings();
        REQUIRE(entries.size() == 1);
        CHECK(entries[0].extension == "avi");
        PlayedPictures played;
        CHECK(played.startPlayback(entries[0]));
        CHECK(!played.status().broken);
        CHECK(played.count > 18);
        CHECK_EQ(static_cast<uint32_t>(played.count), played.status().total_frames);
        CHECK_EQ(played.status().total_ms / played.status().total_frames, pal ? 20u : 16u);
        // One size from the first picture on, that of pairs of the converters.
        CHECK_EQ(played.width, wide ? (pal ? 1024 : 852) : (pal ? 768 : 640));
        CHECK_EQ(played.height, pal ? 576 : 480);
        CHECK(std::abs(played.left - 77) < 12);
        CHECK(std::abs(played.right - 179) < 12);
        // Blue on the left and orange on the right.
        CHECK(std::abs(played.left_blue - 179) < 12);
        CHECK(std::abs(played.right_blue - 77) < 12);
        std::filesystem::remove_all(directory);
    }
    gs::analog::setWidePicture(false);
    checkNoViolations("analog recording");
}

// A playback ends a running recording, and the live video is not decoded meanwhile. It comes back at once.
TEST(ModeSwitch, AnalogRestsDuringAPlayback)
{
    prepareAviBuffersOnce();
    class Player final : public PlaybackManager
    {
    public:
        bool startPlayback(const RecordingEntry&) override { return playing = true; }
        void stopPlayback() override { playing = false; }
        PlaybackStatus status() const override
        {
            PlaybackStatus status;
            status.active = playing;
            return status;
        }
        std::atomic<bool> playing = {false};

    private:
        void submitPlaybackFrame(const std::vector<uint8_t>&, uint32_t) override {}
    };
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / ("gs_analog_playback_" + std::to_string(getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    FileRecordingsStorage storage(directory.string());
    Player player;
    s_recordingsStorage = &storage;
    PlaybackManager* const before = std::exchange(s_playbackManager, &player);
    {
        RunningGs gs(TransportKind::APFPV);
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        std::atomic<int> pictures = {0};
        gs.manager().analogTransport().setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int, int, uint32_t) { pictures += pixels ? 1 : 0; });
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        const auto picturesCome = [&](int count)
        {
            const int start = pictures;
            return waitUntil([&]() { return pictures >= start + count; });
        };
        const auto picturesStop = [&]()
        {
            for (int i = 0; i < 100; i++)
            {
                const int start = pictures;
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                if (pictures == start)
                {
                    return true;
                }
            }
            return false;
        };
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        REQUIRE(picturesCome(3));
        storage.toggleRecording(0, 0, "test");
        CHECK(picturesCome(10));
        CHECK(storage.isRecording());
        CHECK(player.play({}));
        CHECK(!storage.isRecording());
        CHECK_EQ(storage.listRecordings().size(), size_t{1});
        CHECK(picturesStop());
        player.stopPlayback();
        CHECK(picturesCome(10));
        CHECK(!storage.isRecording());
        CHECK(gs.chooseMode(TransportKind::APFPV));
        fakeusb::setBulkSource(nullptr);
    }
    s_playbackManager = before;
    s_recordingsStorage = nullptr;
    std::filesystem::remove_all(directory);
    checkNoViolations("analog playback");
}

// The playback menu closes the adapter of every mode, and the mode receives again when the menu is left.
TEST(ModeSwitch, EveryModeReceivesAgainAfterThePlaybackMenu)
{
    for (TransportKind kind : kModes)
    {
        if (!usesUsbRadio(kind))
        {
            continue;
        }
        const std::string step = "playback menu in " + modeName(kind);
        {
            RunningGs gs(kind);
            REQUIRE(gs.openAdapter() >= 0);
            REQUIRE(waitUntil([kind]() { return receives(kind, 0); }));
            for (int visit = 0; visit < 2; visit++)
            {
                setReceptionPaused(true);
                withoutHang(step, [&]() { gs.closeAdapter(); });
                CHECK_EQ(fakeusb::liveRadios(), 0);
                setReceptionPaused(false);
                CHECK(gs.manager().activeKind() == kind);
                const int before = fakeusb::counters().frames_delivered;
                REQUIRE(gs.openAdapter() >= 0);
                if (!waitUntil([kind, before]() { return receives(kind, before); }))
                {
                    test::reportFailure(__FILE__, __LINE__, step + ": receives nothing afterwards");
                }
            }
        }
        checkNoViolations(step);
    }
}

// The test picture has no adapter. It must stand still too, and a recording ends with a file that is complete.
TEST(ModeSwitch, PlaybackMenuStopsTheTestPictureAndTheRecording)
{
    prepareAviBuffersOnce();
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / ("gs_playback_menu_" + std::to_string(getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    FileRecordingsStorage storage(directory.string());
    s_recordingsStorage = &storage;
    {
        RunningGs gs(TransportKind::TestTransport);
        const auto received = []()
        {
            std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
            return s_gs_stats.loopbackJpegBytes;
        };
        const auto goesOn = [&received]()
        {
            const auto before = received();
            return waitUntil([&]() { return received() != before; });
        };
        CHECK(goesOn());
        storage.toggleRecording(1280, 720, "test");
        CHECK(storage.isRecording());
        setReceptionPaused(true);
        CHECK(isReceptionPaused());
        CHECK(!storage.isRecording());
        // What was on its way when the menu was opened.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const auto before = received();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(received() == before);
        setReceptionPaused(false);
        CHECK(!isReceptionPaused());
        CHECK(Clock::now() - receptionResumedAt() < std::chrono::seconds(1));
        CHECK(goesOn());
    }
    s_recordingsStorage = nullptr;
    std::filesystem::remove_all(directory);
}

// The high detail lets the adapter change to USB 3 and come back, and the picture gets twice as large. In a USB 2 port it
// changes once and then stays with the normal detail. The adapter must not be asked again and again.
TEST(ModeSwitch, AnalogHighDetailNeedsUsb3)
{
    prepareAviBuffersOnce();
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / ("gs_analog_detail_" + std::to_string(getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    FileRecordingsStorage storage(directory.string());
    s_recordingsStorage = &storage;
    using gs::analog::HighDetailState;
    for (const bool usb3 : {true, false})
    {
        RunningGs gs(TransportKind::APFPV);
        AndroidAnalogTransport& analog = gs.manager().analogTransport();
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        std::atomic<int> pictures = {0};
        std::atomic<int> width = {0};
        std::atomic<int> height = {0};
        std::atomic<int> middle = {0};
        analog.setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int picture_width, int picture_height, uint32_t)
        {
            if (pixels)
            {
                CHECK_EQ(pixels->size(), static_cast<size_t>(4 * picture_width * picture_height));
                middle = (*pixels)[static_cast<size_t>(4 * (picture_height / 2 * picture_width + picture_width / 2))];
                width = picture_width;
                height = picture_height;
                pictures++;
            }
        });
        std::atomic<bool> in_planes = {false};
        std::atomic<int> plane_pictures = {0};
        std::atomic<int> plane_rows = {0};
        analog.setPlaneSinks({[&]() { return in_planes.load(); },
                              [&](const AndroidAnalogTransport::Pixels&, int, int, int rows) { plane_rows = rows; },
                              [&](const AndroidAnalogTransport::Pixels& pixels, int picture_width, int picture_height, uint32_t)
        {
            CHECK_EQ(picture_width, 768);
            CHECK_EQ(pixels->size(), gs::planesSize(picture_width, picture_height));
            middle = (*pixels)[static_cast<size_t>(picture_height / 2 * picture_width + picture_width / 2)];
            plane_pictures++;
        }});
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera](int channel, uint8_t* buffer, int) { return camera.nextPacket(channel, buffer); });
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        fakeusb::setUsb3Port(usb3);
        const auto waitForPictures = [&](int wanted_width)
        {
            const int before = pictures;
            return waitUntil([&]() { return pictures >= before + 5 && width == wanted_width; });
        };
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitForPictures(384));
        CHECK_EQ(fakeusb::analyzerRate(), 4);
        CHECK(gs::analog::highDetailState() == HighDetailState::Unknown);

        gs::analog::setDetail(gs::analog::Detail::High);
        CHECK(waitUntil([&]() { return !analog.isUsbAdapterRunning(); }));
        CHECK_EQ(fakeusb::isUsb3(), usb3);
        CHECK(gs::analog::highDetailState() == HighDetailState::Unknown);
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitForPictures(usb3 ? 768 : 384));
        CHECK_EQ(height.load(), usb3 ? 576 : 288);
        CHECK(std::abs(middle - 128) < 12);
        CHECK_EQ(fakeusb::analyzerRate(), usb3 ? 3 : 4);
        CHECK(gs::analog::highDetailState() == (usb3 ? HighDetailState::On : HighDetailState::NoUsb3));
        CHECK_EQ(analog.getTransportMessage(), usb3 ? "" : "Can not set USB3.0 mode, change Detail to Normal");
        CHECK(analog.isUsbAdapterRunning());

        if (usb3)
        {
            gs::analog::setWidePicture(true);
            CHECK(waitForPictures(1024));
            gs::analog::setWidePicture(false);
            CHECK(waitForPictures(768));
            // A display that takes planes gets them, and nobody else does then. The last one can be shown again.
            in_planes = true;
            CHECK(waitUntil([&]() { return plane_pictures >= 5; }));
            CHECK(std::abs(middle - 128) < 12);
            CHECK(plane_rows > 0);
            const int before = plane_pictures;
            CHECK(analog.showLastPicture());
            CHECK(waitUntil([&]() { return plane_pictures > before; }));
            // A stretched picture is always RGBA.
            gs::analog::setWidePicture(true);
            CHECK(waitForPictures(1024));
            gs::analog::setWidePicture(false);
            in_planes = false;
            CHECK(waitForPictures(768));
            // A recording of samples ends with the change of the rate.
            gs::analog::sampleRecorder().toggle();
            CHECK(waitUntil([&]() { return storage.isRecording(); }));
            CHECK(waitForPictures(768));
            CHECK(gs::analog::sampleRecorder().isRecording());
        }
        gs::analog::setDetail(gs::analog::Detail::Normal);
        CHECK(waitForPictures(384));
        CHECK(gs::analog::highDetailState() == HighDetailState::Unknown);
        CHECK_EQ(analog.getTransportMessage(), "");
        CHECK(waitUntil([]() { return !gs::analog::sampleRecorder().isRecording(); }));
        CHECK(gs.chooseMode(TransportKind::APFPV));
        // Each one has ended by itself: with USB 3 the chip takes the data of the access before for a write.
        CHECK_EQ(fakeusb::programEnds(), fakeusb::programStarts());
        fakeusb::setBulkSource(nullptr);
    }
    s_recordingsStorage = nullptr;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
    {
        if (entry.path().extension() == ".iq")
        {
            RecordingReader reader(entry.path().string());
            CHECK_EQ(reader.samplesPerSecond(), 10000000u);
            CHECK(reader.next());
        }
    }
    std::filesystem::remove_all(directory);
    checkNoViolations("analog high detail");
}

// When the high detail does not work, the normal picture comes and a hint says so.
TEST(ModeSwitch, AnalogWithoutHighDetailThatDoesNotWork)
{
    // Only the high rate does not work, or nothing at all with USB 3.
    for (const bool only_high : {true, false})
    {
        constexpr std::chrono::seconds kLong(10);
        const std::string hint = "Can not set USB3.0 mode, change Detail to Normal";
        RunningGs gs(TransportKind::APFPV);
        AndroidAnalogTransport& analog = gs.manager().analogTransport();
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        std::atomic<int> pictures = {0};
        std::atomic<int> width = {0};
        analog.setFrameSink([&](const AndroidAnalogTransport::Pixels& pixels, int picture_width, int, uint32_t)
        {
            width = picture_width;
            pictures += pixels ? 1 : 0;
        });
        const auto picturesCome = [&]
        {
            const int before = pictures;
            return waitUntil([&]() { return pictures >= before + 5 && width == 384; }, kLong);
        };
        FakeSampleStream camera(gs::analog::tuneChannel(5825), AnalogSignal(true, [](float, float) { return 0.5f; }));
        fakeusb::setBulkSource([&camera, only_high](int channel, uint8_t* buffer, int)
        {
            const bool works = only_high ? fakeusb::analyzerRate() != 3 : !fakeusb::isUsb3();
            return works ? camera.nextPacket(channel, buffer) : 0;
        });
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        fakeusb::setUsb3Port(true);
        gs::analog::setDetail(gs::analog::Detail::High);
        REQUIRE(gs.chooseMode(TransportKind::Analog));
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(waitUntil([&]() { return !analog.isUsbAdapterRunning(); }));
        CHECK(fakeusb::isUsb3());
        REQUIRE(gs.openAdapter() >= 0);
        if (!only_high)
        {
            CHECK(waitUntil([&]() { return !analog.isUsbAdapterRunning(); }, kLong));
            CHECK(!fakeusb::isUsb3());
            REQUIRE(gs.openAdapter() >= 0);
        }
        CHECK(picturesCome());
        CHECK(analog.isUsbAdapterRunning());
        CHECK_EQ(fakeusb::isUsb3(), only_high);
        CHECK_EQ(analog.getTransportMessage(), hint);
        // It is tried again only when it is chosen again.
        gs::analog::selectChannel(gs::analog::channelIndex("A4"));
        gs::analog::selectChannel(gs::analog::channelIndex("A3"));
        CHECK(picturesCome());
        CHECK_EQ(analog.getTransportMessage(), hint);
        gs::analog::setDetail(gs::analog::Detail::Normal);
        CHECK(waitUntil([&]() { return analog.getTransportMessage().empty(); }));
        CHECK(picturesCome());
        CHECK(gs.chooseMode(TransportKind::APFPV));
        fakeusb::setBulkSource(nullptr);
    }
    checkNoViolations("analog high detail that does not work");
}

// The channel, the aspect and how the picture is drawn are settings.
TEST(ModeSwitch, AnalogSettingsAreSaved)
{
    RunningGs gs(TransportKind::APFPV);
    CHECK(!gs::analog::widePicture());
    CHECK(!gs::analog::highDetail());
    CHECK(gs::analog::finerDetails());
    const gs::analog::PictureSettings defaults;
    CHECK_EQ(gs::analog::pictureSettings().sharpness, 0);
    gs::analog::selectChannel(gs::analog::channelIndex("R7"));
    gs::analog::setWidePicture(true);
    gs::analog::setDetail(gs::analog::Detail::High);
    gs::analog::setFinerDetails(false);
    gs::analog::PictureSettings picture;
    s_settingsStorage["gs"]["analog_sharp_scaling"] = "0";
    picture.sharpness = 2;
    picture.brightness = -1;
    picture.contrast = 1;
    // Beyond the lowest step, as from a damaged file.
    picture.saturation = -7;
    gs::analog::setPictureSettings(picture);
    s_settingsStorage.saveGroundStationConfig();
    gs::analog::selectChannel(0);
    gs::analog::setWidePicture(false);
    gs::analog::setDetail(gs::analog::Detail::Normal);
    gs::analog::setFinerDetails(true);
    gs::analog::setPictureSettings(defaults);
    s_settingsStorage.read();
    s_settingsStorage.loadGroundStationConfig();
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R7"));
    CHECK(gs::analog::widePicture());
    CHECK(gs::analog::highDetail());
    CHECK(!gs::analog::finerDetails());
    CHECK(!s_settingsStorage["gs"].has("analog_sharp_scaling"));
    CHECK_EQ(gs::analog::pictureSettings().sharpness, 2);
    CHECK_EQ(gs::analog::pictureSettings().brightness, -1);
    CHECK_EQ(gs::analog::pictureSettings().contrast, 1);
    CHECK_EQ(gs::analog::pictureSettings().saturation, -gs::analog::PictureSettings::kSteps);
    CHECK(!s_settingsStorage["gs"].has("analog_high_detail"));
    gs::analog::setDetail(gs::analog::Detail::Smooth);
    s_settingsStorage.saveGroundStationConfig();
    gs::analog::setDetail(gs::analog::Detail::Normal);
    s_settingsStorage.read();
    s_settingsStorage.loadGroundStationConfig();
    CHECK(gs::analog::detail() == gs::analog::Detail::Smooth);
    CHECK(!gs::analog::highDetail());
    s_settingsStorage["gs"].remove("analog_detail");
    // A file of an older version.
    s_settingsStorage["gs"].remove("analog_finer_details");
    s_settingsStorage["gs"]["analog_high_detail"] = "1";
    s_settingsStorage.loadGroundStationConfig();
    CHECK(gs::analog::finerDetails());
    CHECK(gs::analog::highDetail());
    gs::analog::selectChannel(0);
    gs::analog::setWidePicture(false);
    gs::analog::setDetail(gs::analog::Detail::Normal);
    gs::analog::setPictureSettings(defaults);
    s_settingsStorage.saveGroundStationConfig();
}

// Those of the Avatar VTXs, each with its own. A file of an older version has those of one only.
TEST(ModeSwitch, AvatarSettingsAreSavedForEachVtx)
{
    RunningGs gs(TransportKind::APFPV);
    const std::map<uint8_t, int> first = {{gs::avatar::kFlipSetting, 180}, {2, -7}};
    gs::avatar::Settings settings;
    settings.goggles = 0x11;
    settings.vtx = 0x1234;
    settings.vtx_values = first;
    gs::avatar::setSettings(settings);
    gs::avatar::finishPairing(0x11, 0xabcdef01);
    settings = gs::avatar::settings();
    CHECK(settings.vtx_values.empty());
    settings.vtx_values = {{3, 9}};
    gs::avatar::setSettings(settings);
    // The size of its memory too, also when another one is paired.
    gs::avatar::learnVtxStorage(0x1234, 284);
    const auto reload = []
    {
        gs::avatar::setSettings({});
        s_settingsStorage.clear();
        s_settingsStorage.read();
        s_settingsStorage.loadGroundStationConfig();
    };
    s_settingsStorage.saveGroundStationConfig();
    reload();
    CHECK_EQ(gs::avatar::settings().vtx, 0xabcdef01u);
    CHECK(gs::avatar::settings().vtx_values == settings.vtx_values);
    gs::avatar::finishPairing(0x11, 0x1234);
    CHECK(gs::avatar::settings().vtx_values == first);
    s_settingsStorage.saveGroundStationConfig();
    reload();
    CHECK(gs::avatar::settings().vtx_values == first);
    CHECK((gs::avatar::settings().most_free_tenths == std::map<uint32_t, uint32_t>{{0x1234, 284}}));

    s_settingsStorage["gs"]["avatar_vtx"] = "00005678";
    s_settingsStorage["gs"]["avatar_saturation"] = "8";
    s_settingsStorage["gs"]["avatar_noise_3d"] = "77";
    s_settingsStorage["gs"]["avatar_power"] = "2";
    s_settingsStorage.loadGroundStationConfig();
    CHECK((gs::avatar::settings().vtx_values == std::map<uint8_t, int>{{3, 8}}));
    s_settingsStorage.saveGroundStationConfig();
    reload();
    CHECK((gs::avatar::settings().vtx_values == std::map<uint8_t, int>{{3, 8}}));
    CHECK(!s_settingsStorage["gs"].has("avatar_saturation"));
    CHECK(!s_settingsStorage["gs"].has("avatar_power"));
    gs::avatar::setSettings({});
    s_settingsStorage.saveGroundStationConfig();
}

// The USB controller starts the adapter on its own thread and may be late.
TEST(ModeSwitch, AdapterStartRacesWithLeavingTheMode)
{
    {
        RunningGs gs(TransportKind::APFPV);
        for (int round = 0; round < 12; round++)
        {
            REQUIRE(gs.chooseMode(TransportKind::Spectrum));
            AndroidWifiScanTransport* transport = gs.manager().activeMeasurementTransport();
            REQUIRE(transport != nullptr);
            std::thread start([transport, round]() { transport->startUsbAdapter(100 + round, 1); });
            std::this_thread::sleep_for(std::chrono::microseconds(round * 300));
            CHECK(gs.chooseMode(TransportKind::APFPV));
            start.join();
            // Without the controller's next visit.
            CHECK_EQ(fakeusb::liveRadios(), 0);
            CHECK_EQ(fakeusb::liveContexts(), 0);
        }
    }
    checkNoViolations("start while leaving the mode");
}

TEST(ModeSwitch, ManySwitchesInOneSession)
{
    {
        RunningGs gs(TransportKind::RawBroadcast);
        for (int round = 0; round < 3; round++)
        {
            for (TransportKind kind : {TransportKind::WifiChannelScan, TransportKind::OpenIpcWfb, TransportKind::APFPV,
                                       TransportKind::WifiChannelScan, TransportKind::OpenIpcApfpv,
                                       TransportKind::RawBroadcast})
            {
                CHECK(gs.chooseMode(kind));
                CHECK(gs.manager().activeKind() == kind);
                CHECK_EQ(gs.openAdapter() >= 0, usesUsbRadio(kind));
            }
        }
    }
    checkNoViolations("many switches");
    CHECK_EQ(fakeusb::liveRadios(), 0);
    CHECK_EQ(fakeusb::liveContexts(), 0);
}

TEST(ModeSwitch, AdapterUnpluggedBeforeTheSwitch)
{
    for (TransportKind from : {TransportKind::WifiChannelScan, TransportKind::RawBroadcast, TransportKind::OpenIpcWfb,
                               TransportKind::OpenIpcApfpv, TransportKind::Spectrum})
    {
        {
            RunningGs gs(from);
            const int fd = gs.openAdapter();
            REQUIRE(fd >= 0);
            REQUIRE(waitUntil([]() { return fakeusb::counters().frames_delivered > 0; }));
            fakeusb::unplug(fd);
            // The driver notices at its next register access, in its own threads.
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const TransportKind to = from == TransportKind::OpenIpcWfb ? TransportKind::WifiChannelScan
                                                                       : TransportKind::OpenIpcWfb;
            CHECK(gs.chooseMode(to));
            CHECK(gs.manager().activeKind() == to);
            // A new adapter works in the new mode.
            CHECK(gs.openAdapter() >= 0);
        }
        checkNoViolations("unplugged in " + modeName(from));
        CHECK_EQ(fakeusb::liveRadios(), 0);
        CHECK_EQ(fakeusb::liveContexts(), 0);
    }
}

// A radio that stays on the bus but receives nothing any more is no running radio.
TEST(ModeSwitch, ReceiveLoopEndsByItself)
{
    using State = AndroidRawBroadcastTransport::UsbAdapterState;
    for (TransportKind kind : {TransportKind::RawBroadcast, TransportKind::OpenIpcWfb, TransportKind::OpenIpcApfpv,
                               TransportKind::WifiChannelScan})
    {
        {
            RunningGs gs(kind);
            const int fd = gs.openAdapter();
            REQUIRE(fd >= 0);
            REQUIRE(waitUntil([]() { return fakeusb::counters().frames_delivered > 0; }));
            auto* const measuring = gs.manager().activeMeasurementTransport();
            const auto running = [&]()
            {
                return measuring != nullptr ? measuring->isUsbAdapterRunning() :
                       gs.manager().rawBroadcastTransport().usbAdapterState(fd) == State::Running;
            };
            CHECK(running());
            fakeusb::endReceiveLoops();
            CHECK(waitUntil([&]() { return !running(); }));
        }
        checkNoViolations("the receive loop ended in " + modeName(kind));
    }
}

// The Linux GS follows cards that are plugged in and out: one goes, the other one works on and gives
// its place to nobody, and a new card takes the place of the first.
TEST(ModeSwitch, OneOfTwoAdaptersIsReplaced)
{
    using State = AndroidRawBroadcastTransport::UsbAdapterState;
    for (TransportKind kind : {TransportKind::RawBroadcast, TransportKind::OpenIpcWfb})
    {
        {
            RunningGs gs(kind);
            const int first = gs.openAdapter();
            REQUIRE(first >= 0);
            REQUIRE(gs.openSecondAdapter());
            const int second = first + 1;
            auto& raw = gs.manager().rawBroadcastTransport();
            CHECK(raw.usbAdapterState(first) == State::Running);
            fakeusb::unplug(first);
            CHECK(waitUntil([&]() { return raw.usbAdapterState(first) == State::Failed; }));
            withoutHang("stopping the unplugged adapter", [&]() { CHECK(raw.stopUsbAdapter(first)); });
            CHECK_EQ(fakeusb::liveRadios(), 1);
            CHECK(raw.usbAdapterState(second) == State::Running);
            const int frames = fakeusb::counters().frames_delivered;
            CHECK(waitUntil([&]() { return fakeusb::counters().frames_delivered > frames; }));
            // Again, or an adapter that never was: nothing happens.
            CHECK(raw.stopUsbAdapter(first));

            CHECK(raw.startUsbAdapter(second + 1, false, 1) == AndroidRawBroadcastTransport::UsbAdapterStartResult::Started);
            CHECK(raw.copyInterfaceModels() == (std::vector<std::string>{"RTL8812AU 0bda:8866", "RTL8812AU 0bda:8865"}));
            raw.requestUsbAdapterStop();
            CHECK(raw.usbAdapterState(second) == State::StopRequested);
        }
        checkNoViolations("replacing one adapter in " + modeName(kind));
        CHECK_EQ(fakeusb::liveRadios(), 0);
        CHECK_EQ(fakeusb::liveContexts(), 0);
    }
}

// The decoder gives up an incomplete block when every radio is past it. A radio that was unplugged never
// gets there: the picture after a lost packet came later until the GS was started again.
TEST(FecBlockDecoder, DoesNotWaitForAnUnpluggedRadio)
{
    for (const bool forget : {false, true})
    {
        FecBlockDecoder decoder;
        FecBlockDecoder::Descriptor descriptor;
        descriptor.coding_k = 2;
        descriptor.coding_n = 3;
        descriptor.mtu = 16;
        descriptor.interface_count = 2;
        REQUIRE(decoder.init(descriptor));
        const auto send = [&decoder](size_t radio, uint32_t block, uint32_t packet)
        {
            std::vector<uint8_t> data(sizeof(Packet_Header) + 16, static_cast<uint8_t>(block));
            Packet_Header header = {};
            header.size = 16;
            header.block_index = block;
            header.packet_index = packet;
            std::memcpy(data.data(), &header, sizeof(header));
            decoder.pushPacket(data.data(), data.size(), radio, Clock::now());
            decoder.process(Clock::now());
        };
        const auto received = [&decoder]()
        {
            int count = 0;
            uint8_t data[64];
            size_t size = sizeof(data);
            bool restored = false;
            for (; decoder.receive(data, size, restored); size = sizeof(data))
            {
                count++;
            }
            return count;
        };
        for (size_t radio : {0, 1})
        {
            send(radio, 1, 0);
            send(radio, 1, 1);
        }
        CHECK_EQ(received(), 2);
        if (forget)
        {
            decoder.forgetInterface(0);
            // A new start of the stream does not bring the radio back.
            decoder.reset(Clock::now());
        }
        // Radio 0 is gone, block 2 comes without its first packet.
        send(1, 2, 1);
        send(1, 3, 0);
        send(1, 3, 1);
        CHECK_EQ(received(), forget ? 2 : 0);
        // It is back and counts again.
        send(0, 4, 0);
        send(1, 4, 1);
        send(1, 5, 0);
        CHECK(received() >= 2);

        // Radio 1 waits in block 10, radio 0 has all of block 11 and is in block 12. Giving up
        // block 10 leaves block 11 whole.
        send(0, 9, 0);
        send(0, 9, 1);
        send(1, 10, 1);
        received();
        send(0, 11, 0);
        send(0, 11, 1);
        send(0, 12, 0);
        CHECK_EQ(received(), 0);
        decoder.forgetInterface(1);
        decoder.process(Clock::now());
        CHECK_EQ(received(), 3);
    }
}

//===================================================================================
//===================================================================================
// Simulate the USB drive with a directory inside the running GS fixture.
std::future<gs::openipc::WfbKeyInput> gs::openipc::pickWfbKey()
{
    return std::async(std::launch::async, readUsbKey, "usb");
}

TEST(ModeSwitch, OpenIpcWfbKeyChangesKeepTheAdapter)
{
    RunningGs gs(TransportKind::OpenIpcWfb);
    REQUIRE(gs.openAdapter() >= 0);
    std::filesystem::create_directory("usb");
    const auto import = []()
    {
        {
            std::lock_guard<std::mutex> lock(s_transport_mutex);
            s_openipcControl->importWfbKey();
        }
        for (int i = 0; i < 200; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::lock_guard<std::mutex> lock(s_transport_mutex);
            const auto result = s_openipcControl->wfbKeyMessage();
            if (result != "Looking for gs.key...")
            {
                return result;
            }
        }
        return std::string();
    };
    std::ofstream("usb/gs.key") << std::string(64, 'x');
    CHECK_EQ(import(), "Custom key saved");
    CHECK(std::filesystem::exists("gs.key"));
    std::ofstream("usb/gs.key") << "invalid";
    CHECK_EQ(import(), "Invalid or unreadable gs.key");
    {
        std::lock_guard<std::mutex> lock(s_transport_mutex);
        CHECK(s_openipcControl->usesCustomWfbKey());
        s_openipcControl->restoreWfbKey();
        CHECK(!s_openipcControl->usesCustomWfbKey());
        CHECK_EQ(s_openipcControl->wfbKeyMessage(), "Default key active");
    }
    CHECK(!std::filesystem::exists("gs.key"));
    CHECK_EQ(fakeusb::liveRadios(), 1);
    CHECK_EQ(fakeusb::counters().radios_created, 1);
    checkNoViolations("WFB key change");
}

TEST(ModeSwitch, ChoosingTheActiveModeKeepsItsAdapter)
{
    RunningGs gs(TransportKind::OpenIpcWfb);
    REQUIRE(gs.openAdapter() >= 0);
    CHECK(gs.chooseMode(TransportKind::OpenIpcWfb));
    CHECK_EQ(fakeusb::liveRadios(), 1);
    CHECK_EQ(fakeusb::counters().radios_created, 1);
    checkNoViolations("same mode");
}

// Each adapter has its own value, the same in all modes and from its start on. The ESP32 RAW mode used that of the
// driver until the menu was opened.
TEST(ModeSwitch, EachAdapterHasItsTxPowerInAllModes)
{
    RunningGs gs(TransportKind::WifiChannelScan);
    gs::core::TxPowers powers = {20, 40};
    int fd = 0;
    const auto check = [&](TransportKind kind, bool both, const char* when)
    {
        const auto matches = [&]()
        {
            return fakeusb::txPower(fd) == powers.adapter1 && (!both || fakeusb::txPower(fd + 1) == powers.adapter2);
        };
        if (!waitUntil(matches))
        {
            test::reportFailure(__FILE__, __LINE__, modeName(kind) + " " + when + ": power " + std::to_string(fakeusb::txPower(fd)) + ", " + std::to_string(fakeusb::txPower(fd + 1)));
        }
    };
    for (TransportKind kind : {TransportKind::RawBroadcast, TransportKind::OpenIpcWfb, TransportKind::OpenIpcApfpv, TransportKind::RawBroadcast})
    {
        // As changed in a mode before this one.
        powers = {powers.adapter1 + 1, powers.adapter2 + 1};
        s_groundstation_config.txPower = powers;
        REQUIRE(gs.chooseMode(kind));
        fd = gs.openAdapter();
        REQUIRE(fd >= 0);
        // The station runs on one adapter only.
        const bool both = kind != TransportKind::OpenIpcApfpv;
        REQUIRE(!both || gs.openSecondAdapter());
        check(kind, both, "at its start");
        powers = {powers.adapter1 + 1, powers.adapter2 + 1};
        s_groundstation_config.txPower = powers;
        applyGSTxPowerToTransport(*s_transport);
        check(kind, both, "after a change");
    }
    checkNoViolations("TX power");
}

// A file of an older version has one value for both adapters.
TEST(ModeSwitch, TxPowersAreSaved)
{
    RunningGs gs(TransportKind::WifiChannelScan);
    const gs::core::TxPowers before = s_groundstation_config.txPower;
    s_groundstation_config.txPower = {12, 50};
    s_settingsStorage.saveGroundStationConfig();
    s_groundstation_config.txPower = {};
    s_settingsStorage.clear();
    s_settingsStorage.read();
    s_settingsStorage.loadGroundStationConfig();
    CHECK_EQ(s_groundstation_config.txPower.adapter1, 12);
    CHECK_EQ(s_groundstation_config.txPower.adapter2, 50);
    s_settingsStorage["gs"].remove("tx_power_2");
    s_settingsStorage.loadGroundStationConfig();
    CHECK_EQ(s_groundstation_config.txPower.adapter2, 12);
    s_groundstation_config.txPower = before;
    s_settingsStorage.saveGroundStationConfig();
}

// The second adapter may open first, for example when the first one was reset. "auto" still transmits on the first.
TEST(ModeSwitch, AdapterOneTransmitsWhenItOpensLast)
{
    RunningGs gs(TransportKind::RawBroadcast);
    s_groundstation_config.txInterface = "auto";
    REQUIRE(gs.openSecondAdapter());
    AndroidRawBroadcastTransport& raw = gs.manager().rawBroadcastTransport();
    REQUIRE(raw.startUsbAdapter(150, true, 1) == AndroidRawBroadcastTransport::UsbAdapterStartResult::Started);
    const bool first_sends = waitUntil([&raw]()
    {
        const auto lines = raw.copyInterfaceStatusLines();
        return std::find(lines.begin(), lines.end(), "Wifi Adapter 1: available (TX)") != lines.end();
    });
    CHECK(first_sends);
    checkNoViolations("order");
}

// The menu offers two adapters, and whoever opens one asks for the choice.
TEST(ModeSwitch, AvatarAndAnalogUseTheChosenAdapter)
{
    for (TransportKind kind : {TransportKind::Avatar, TransportKind::Analog})
    {
        RunningGs gs(TransportKind::WifiChannelScan);
        const auto choice = [&gs]() { return gs.manager().activeMeasurementTransport()->chosenAdapter(); };
        CHECK_EQ(choice(), 0);
        s_groundstation_config.txInterface = "RTL USB Adapter 2";
        REQUIRE(gs.chooseMode(kind));
        CHECK_EQ(choice(), 2);
        const std::vector<std::string> names = {"RTL USB Adapter 1", "RTL USB Adapter 2"};
        CHECK(waitUntil([&names]() { return copyCurrentTransportInterfaces() == names; }));
        for (const auto& [setting, number] : {std::pair{names[0], 1}, std::pair{names[1], 2}, std::pair{std::string("auto"), 0}})
        {
            s_groundstation_config.txInterface = setting;
            applySelectedTxInterfaceToTransport();
            CHECK_EQ(choice(), number);
        }
        // The menu shows both as in the ESP32 RAW mode, also the one that this mode does not open.
        CHECK(s_transport->copyInterfaceModels() == (std::vector<std::string>{"", ""}));
        CHECK(s_transport->copyInterfaceStatusLines().empty());
        const std::vector<std::string> models = {"RTL8822BU 2357:0138", "RTL8812AU 0bda:8812"};
        gs.manager().activeMeasurementTransport()->setConnectedAdapters(models);
        CHECK(s_transport->copyInterfaceModels() == models);
        CHECK(s_transport->canUseInterface("auto"));
        CHECK(s_transport->canUseInterface(names[0]));
        CHECK(!s_transport->canUseInterface(names[1]));
        fakeusb::setChip(fakeusb::Chip::Rtl8822B);
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(s_transport->copyInterfaceStatusLines() ==
              (std::vector<std::string>{"Wifi Adapter 1: available (TX)", "Wifi Adapter 2: available"}));
    }
    checkNoViolations("chosen adapter");
}

// The TX Adapter menu lists copyCurrentTransportInterfaces(). In OpenIPC WFB-ng mode
// that list was empty, so the menu offered only "auto".
TEST(ModeSwitch, TxAdapterCanBeChosenInTheModesThatTransmitRaw)
{
    const std::vector<std::string> names = {"RTL USB Adapter 1", "RTL USB Adapter 2"};
    for (TransportKind kind : {TransportKind::RawBroadcast, TransportKind::OpenIpcWfb})
    {
        RunningGs gs(TransportKind::WifiChannelScan);
        REQUIRE(gs.chooseMode(kind));
        // The menu shows the model beside each name. Fake adapters: fd 100, then 101.
        REQUIRE(gs.openAdapter() >= 0);
        CHECK(s_transport->copyInterfaceModels() == (std::vector<std::string>{"RTL8812AU 0bda:8864", ""}));
        REQUIRE(gs.openSecondAdapter());
        CHECK(s_transport->copyInterfaceModels() ==
              (std::vector<std::string>{"RTL8812AU 0bda:8864", "RTL8812AU 0bda:8865"}));
        // The menu takes the list from a cache while the runtime thread holds the transport.
        if (!waitUntil([&names]() { return copyCurrentTransportInterfaces() == names; }))
        {
            test::reportFailure(__FILE__, __LINE__, modeName(kind) + ": the adapters are not offered");
        }
        // The adapter marked (TX) is the one that transmits.
        const auto transmits = [&gs](const std::string& name)
        {
            const auto lines = gs.manager().rawBroadcastTransport().copyInterfaceStatusLines();
            return std::find(lines.begin(), lines.end(), adapterDisplayName(name) + ": available (TX)") != lines.end();
        };
        for (const auto& [setting, adapter] : {std::pair{names[1], names[1]}, std::pair{names[0], names[0]},
                                               std::pair{names[1], names[1]}, std::pair{std::string("auto"), names[0]}})
        {
            s_groundstation_config.txInterface = setting;
            applySelectedTxInterfaceToTransport();
            if (!waitUntil([&]() { return transmits(adapter); }))
            {
                test::reportFailure(__FILE__, __LINE__, modeName(kind) + ": " + setting + " does not transmit on " + adapter);
            }
        }
    }
    checkNoViolations("choosing the TX adapter");
}
