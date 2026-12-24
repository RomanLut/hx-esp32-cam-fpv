// Switching the GS mode from the menu, without a camera, a USB adapter or a headset: the
// production switchActiveTransport(), Android transport manager and transports on fake
// radios (fake_usb_radio.h). The test plays the app's other parts: the USB controller
// that reopens the adapter in the new mode and the runtime thread.

#include "test_framework.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "android_transport_manager.h"
#include "fake_usb_radio.h"
#include "gs_openipc_config.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_shared_runtime.h"
#include "gs_spectrum_model.h"
#include "gs_spectrum_sweep.h"
#include "gs_wifi_scan_model.h"
#include "settings_storage.h"

using gs::core::TransportKind;

namespace
{

constexpr std::array<TransportKind, 7> kModes = {TransportKind::RawBroadcast, TransportKind::APFPV,
                                                 TransportKind::TestTransport, TransportKind::WifiChannelScan,
                                                 TransportKind::OpenIpcWfb, TransportKind::OpenIpcApfpv,
                                                 TransportKind::Spectrum};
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
bool waitUntil(const std::function<bool()>& condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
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
        gs::openipc::OpenIpcWfbTransport::setKeyPath((m_directory / "gs.key").string());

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
            if (gs::core::isMeasurementTransportKind(kind))
            {
                opened = m_manager->activeMeasurementTransport()->startUsbAdapter(fd);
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
    return kind == TransportKind::RawBroadcast || gs::core::isMeasurementTransportKind(kind) ||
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
            if (!waitUntil([]() { return fakeusb::counters().frames_delivered >= 3; }))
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
            if (!waitUntil([before]() { return fakeusb::counters().frames_delivered >= before + 3; }))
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
            std::thread start([transport, round]() { transport->startUsbAdapter(100 + round); });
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

TEST(ModeSwitch, ChoosingTheActiveModeKeepsItsAdapter)
{
    RunningGs gs(TransportKind::OpenIpcWfb);
    REQUIRE(gs.openAdapter() >= 0);
    CHECK(gs.chooseMode(TransportKind::OpenIpcWfb));
    CHECK_EQ(fakeusb::liveRadios(), 1);
    CHECK_EQ(fakeusb::counters().radios_created, 1);
    checkNoViolations("same mode");
}

// The RAW TX Interface menu lists copyCurrentTransportInterfaces(). In OpenIPC WFB-ng mode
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
