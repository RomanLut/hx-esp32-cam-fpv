#include "android_wifi_scan_transport.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <thread>
#include <utility>

#include <libusb.h>

#include "Log.h"
#include "gs_runtime_config.h"
#include "gs_shared_state.h"
#include "android_raw_broadcast_transport.h"
#include "realtek_iq_chip.h"
#include "devourer/src/SelectedChannel.h"
#include "devourer/src/UsbOpen.h"

namespace
{

//===================================================================================
//===================================================================================
// Converts a GS channel number into the RTL driver channel selection descriptor.
SelectedChannel makeSelectedChannel(int channel)
{
    SelectedChannel sc = {};
    sc.Channel      = static_cast<uint8_t>(std::clamp(channel, 1, 165));
    sc.ChannelOffset = 0;
    sc.ChannelWidth  = CHANNEL_WIDTH_20;
    return sc;
}

} // namespace

//===================================================================================
//===================================================================================
AndroidWifiScanTransport::~AndroidWifiScanTransport()
{
    stopUsbAdapter();
}

//===================================================================================
//===================================================================================
// Initialises the devourer WiFi driver wrapper, then calls the shared base init.
bool AndroidWifiScanTransport::init(const gs::core::RXDescriptor& rx_descriptor,
                                    const gs::core::TXDescriptor& tx_descriptor)
{
    m_devourer_logger = std::make_shared<Logger>();
    // Devourer's logger defaults to Debug, which floods logcat from the RX/DIG threads.
    m_devourer_logger->set_level(Logger::Level::Info);
    m_wifi_driver     = std::make_unique<WiFiDriver>(m_devourer_logger);

    const bool ok = GSWifiScanTransport::init(rx_descriptor, tx_descriptor);
    if (followsAdapterChoice())
    {
        // The adapters are offered in the menu by their numbers.
        m_rx_descriptor.interfaces = {adapterName(1), adapterName(2)};
    }
    return ok;
}

//===================================================================================
//===================================================================================
// Whoever opens the adapters asks for the choice again and again, and changes the adapter then. The setting itself counts:
// "auto" comes here as the first adapter, which may not be able to receive a VTX.
void AndroidWifiScanTransport::setTxInterface(const std::string& /* interface */)
{
    m_chosen_adapter = adapterNumber(s_groundstation_config.txInterface);
}

//===================================================================================
//===================================================================================
// The same lines as in the ESP32 RAW mode. The adapter in use may be another one than the chosen one.
std::vector<std::string> AndroidWifiScanTransport::copyInterfaceStatusLines() const
{
    std::vector<std::string> lines;
    if (!followsAdapterChoice())
    {
        return lines;
    }
    const bool open = openRadio() != nullptr;
    const std::vector<std::string> models = copyInterfaceModels();
    for (int number = 1; number <= static_cast<int>(models.size()); number++)
    {
        const bool in_use = open && adapterSlot() == number;
        if (in_use || !models[number - 1].empty())
        {
            lines.push_back(adapterStatusLine(adapterDisplayName(adapterName(number)), in_use));
        }
    }
    if (open && adapterSlot() == 0)
    {
        lines.push_back(adapterStatusLine("Third Wifi adapter", true));
    }
    return lines;
}

//===================================================================================
//===================================================================================
// One that is not connected is no wrong choice: the menu says so beside its name.
bool AndroidWifiScanTransport::canUseInterface(const std::string& interface) const
{
    const size_t number = static_cast<size_t>(adapterNumber(interface));
    const std::vector<std::string> models = copyInterfaceModels();
    return !followsAdapterChoice() || number == 0 || number > models.size() || models[number - 1].empty() ||
           modelGivesSamples(models[number - 1]);
}

//===================================================================================
//===================================================================================
void AndroidWifiScanTransport::activate()
{
    setTxInterface(s_groundstation_config.txInterface);
    m_activate_time = Clock::now();
    m_active = true;
}

//===================================================================================
//===================================================================================
void AndroidWifiScanTransport::deactivate()
{
    m_active = false;
    stopUsbAdapter();
    GSWifiScanTransport::deactivate();
}

//===================================================================================
//===================================================================================
std::string AndroidWifiScanTransport::getTransportMessage() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_active && (m_device == nullptr || m_device_should_stop.load()))
    {
        using namespace std::chrono_literals;
        const Clock::time_point now = Clock::now();
        const Clock::time_point graceStart = std::max({m_last_adapter_transition_time, m_activate_time, receptionResumedAt()});
        if (now - graceStart < 8s)
        {
            return "Initializing USB Wifi adapter...";
        }
        else
        {
            return "Compatible USB Wifi adapter not found!";
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Opens the USB Wi-Fi adapter (any devourer-supported chip) on the given file
// descriptor and starts the receive thread, which accumulates per-frame airtime.
bool AndroidWifiScanTransport::startUsbAdapter(int fd, int slot)
{
    if (fd < 0)
    {
        LOGE("Refusing to start adapter with invalid fd={}", fd);
        return false;
    }

    std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
    if (!m_active)
    {
        // The mode was left after the caller looked at it. Nobody would stop this adapter.
        LOGI("Not starting the adapter: the mode was left");
        return false;
    }
    stopUsbAdapterLocked();
    m_adapter_slot = slot;

    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    if (libusb_init(&m_libusb_context) < 0)
    {
        LOGE("libusb_init failed");
        m_libusb_context = nullptr;
        return false;
    }

    if (libusb_wrap_sys_device(m_libusb_context,
                               static_cast<intptr_t>(fd),
                               &m_usb_handle) < 0)
    {
        LOGE("libusb_wrap_sys_device failed fd={}", fd);
        libusb_exit(m_libusb_context);
        m_libusb_context = nullptr;
        m_usb_handle     = nullptr;
        return false;
    }

    // Devourer's open path without the reset: lock file, kernel-driver detach and claim
    // of the vendor bulk interface (not interface 0, which is Bluetooth on composite
    // adapters such as the RTL8821AU and RTL8822BU).
    const devourer::DeviceConfig device_config = deviceConfig();
    m_usb_interface_number = devourer::find_wifi_interface(m_usb_handle);
    const int claim_result = devourer::claim_interface_then_reset(m_usb_handle,
                                                                  m_usb_interface_number,
                                                                  m_devourer_logger,
                                                                  false,
                                                                  m_usb_lock,
                                                                  device_config.usb.lock_dir,
                                                                  m_libusb_context);
    if (claim_result != 0)
    {
        LOGE("Claiming USB interface {} failed rc={}", m_usb_interface_number, claim_result);
        m_usb_lock.reset();
        libusb_exit(m_libusb_context);
        m_libusb_context = nullptr;
        m_usb_handle     = nullptr;
        return false;
    }

    // Devourer reports USB I/O failures by throwing (rtw_read); this runs on a Kotlin
    // coroutine thread through JNI, where an escaping exception aborts the GS process.
    std::unique_ptr<IRadio> created_device;
    try
    {
        // Same lock directory and MT7612U firmware location as the raw transport;
        // devourer's defaults (/tmp, /lib/firmware) do not exist for an Android app.
        created_device = m_wifi_driver->CreateRadio(m_usb_handle,
                                                    m_libusb_context,
                                                    m_usb_lock,
                                                    device_config);
    }
    catch (const std::exception& e)
    {
        LOGE("CreateRadio threw on fd={}: {}", fd, e.what());
    }
    if (!created_device)
    {
        LOGE("CreateRadio failed");
        libusb_release_interface(m_usb_handle, m_usb_interface_number);
        m_usb_lock.reset();
        libusb_exit(m_libusb_context);
        m_libusb_context = nullptr;
        m_usb_handle     = nullptr;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_device        = std::shared_ptr<IRadio>(created_device.release());
        m_device_should_stop.store(false);
        m_active_usb_fd = fd;
    }

    LOGI("Started RTL adapter fd={}", fd);

    // USB event pump thread.
    // Android can report a USB detach while libusb is still servicing callbacks,
    // so teardown must join this thread before releasing libusb/device state.
    m_usb_event_thread = std::make_unique<std::thread>([this]()
    {
        prepareEventThread();
        while (true)
        {
            std::shared_ptr<IRadio> dev;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                dev = m_device;
            }
            if (!dev || m_device_should_stop.load())
            {
                break;
            }
            timeval timeout = {};
            timeout.tv_usec = 500000;
            const int rc = libusb_handle_events_timeout(m_libusb_context, &timeout);
            if (rc < 0)
            {
                LOGW("libusb_handle_events_timeout rc={}", rc);
            }
            afterEvents();
        }
    });

    // Receive thread: accumulate airtime from every received frame.
    m_rx_thread = std::make_unique<std::thread>([this]()
    {
        const std::shared_ptr<IRadio> dev = receivesPackets() ? openRadio() : nullptr;
        if (!dev)
        {
            return;
        }

        try
        {
            dev->Init(
                [this](const Packet& packet)
                {
                    onFrame(packet);
                },
                initialChannel());
            // Devourer also returns when no USB transfer can be submitted any more.
            if (!m_device_should_stop.load())
            {
                abandonRadio(*dev, "the receive loop ended");
            }
        }
        catch (const std::exception& ex)
        {
            LOGE("wifi-scan RX thread stopped: {}", ex.what());
            m_chSwitchStop.store(true);
            m_device_should_stop.store(true);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_last_adapter_transition_time = Clock::now();
            if (m_device)
            {
                m_device->StopRxLoop();
            }
            m_device = nullptr;
            m_active_usb_fd = -1;
        }
        catch (...)
        {
            LOGE("wifi-scan RX thread stopped with unknown exception");
            m_chSwitchStop.store(true);
            m_device_should_stop.store(true);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_last_adapter_transition_time = Clock::now();
            if (m_device)
            {
                m_device->StopRxLoop();
            }
            m_device = nullptr;
            m_active_usb_fd = -1;
        }
    });

    // Channel-switch thread: applies m_nextChannel requests asynchronously so
    // that setMonitorChannel() never blocks the GS processing / render thread.
    m_chSwitchStop.store(false);
    // The new thread answers the last request again: the channel the scan is waiting for.
    m_chSwitchThread = std::thread(&AndroidWifiScanTransport::controlLoop, this);

    return true;
}

//===================================================================================
//===================================================================================
// Same lock directory and firmware location as the raw transport.
devourer::DeviceConfig AndroidWifiScanTransport::deviceConfig() const
{
    return AndroidRawBroadcastTransport::makeDeviceConfig();
}

//===================================================================================
//===================================================================================
SelectedChannel AndroidWifiScanTransport::initialChannel() const
{
    return makeSelectedChannel(s_groundstation_config.wifi_channel);
}

//===================================================================================
//===================================================================================
// Accumulates the airtime of a received frame.
void AndroidWifiScanTransport::onFrame(const Packet& packet)
{
    const uint32_t frame_bytes = static_cast<uint32_t>(packet.RxAtrib.pkt_len);
    if (frame_bytes == 0 || frame_bytes > 4096)
    {
        return;
    }

    // Decode hardware descriptor rate to 500 kb/s units.
    // CCK  DESC_RATE1M(0x00)..DESC_RATE11M(0x03)
    // OFDM DESC_RATE6M(0x04)..DESC_RATE54M(0x0b)
    // HT   DESC_RATEMCS0(0x0c)..DESC_RATEMCS7(0x13)
    static constexpr uint8_t kLegacy_500kbps[12] = {
        2, 4, 11, 22,               // CCK:  1/2/5.5/11 Mbps
        12, 18, 24, 36, 48, 72, 96, 108  // OFDM: 6/9/12/18/24/36/48/54 Mbps
    };
    static constexpr uint16_t kHT20LGI_500kbps[8] = { 13, 26, 39,  52,  78,  104, 117, 130 };
    static constexpr uint16_t kHT40LGI_500kbps[8] = { 27, 54, 81, 108, 162,  216, 243, 270 };

    const uint8_t dr = packet.RxAtrib.data_rate;
    uint32_t rate_500kbps;
    if (dr < 0x0c)
    {
        rate_500kbps = kLegacy_500kbps[dr];
    }
    else if (dr <= 0x13)
    {
        const uint8_t mcs = dr - 0x0c;
        rate_500kbps = (packet.RxAtrib.bw != 0)
                       ? kHT40LGI_500kbps[mcs]
                       : kHT20LGI_500kbps[mcs];
        if (packet.RxAtrib.sgi)
            rate_500kbps = rate_500kbps * 10 / 9;
    }
    else
    {
        rate_500kbps = 0; // unknown; accumulateAirtime falls back to 6 Mbps
    }

    accumulateAirtime(frame_bytes, rate_500kbps);
}

//===================================================================================
//===================================================================================
// A retune during the driver's bring-up would land in the middle of the chip's calibration,
// so the radio is not handed out before its end.
std::shared_ptr<IRadio> AndroidWifiScanTransport::readyRadio() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_device != nullptr && m_device->RxLoopStarted() && !m_device_should_stop.load() ? m_device : nullptr;
}

//===================================================================================
//===================================================================================
std::shared_ptr<IRadio> AndroidWifiScanTransport::openRadio() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_device != nullptr && !m_device_should_stop.load() ? m_device : nullptr;
}

//===================================================================================
//===================================================================================
void AndroidWifiScanTransport::abandonRadio(IRadio& radio, const char* reason)
{
    LOGW("Adapter stopped answering: {}", reason);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_last_adapter_transition_time = Clock::now();
    }
    m_device_should_stop.store(true);
    radio.StopRxLoop();
}

//===================================================================================
//===================================================================================
// Applies the requested channels.
void AndroidWifiScanTransport::controlLoop()
{
    uint32_t appliedRequest = 0;

    while (!controlStopRequested())
    {
        // The request is read before its channel and written after it, so a channel stored
        // in between is applied now and once more, never missed.
        const uint32_t request = m_channelRequest.load();
        const int wanted = m_nextChannel.load();
        const std::shared_ptr<IRadio> dev = request != appliedRequest ? readyRadio() : nullptr;
        if (dev)
        {
            try
            {
                // Hot-unplug can race a pending retune request. Devourer throws
                // std::ios_base::failure when register reads fail on the dead
                // USB handle, so stop scanning instead of aborting the process.
                dev->SetMonitorChannel(makeSelectedChannel(wanted));
                appliedRequest = request;
                channelTuned(wanted);
            }
            catch (const std::exception& ex)
            {
                abandonRadio(*dev, ex.what());
                break;
            }
            catch (...)
            {
                abandonRadio(*dev, "unknown exception");
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

//===================================================================================
//===================================================================================
// Waits for a start in progress, so that no adapter stays open afterwards.
void AndroidWifiScanTransport::stopUsbAdapter()
{
    std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
    stopUsbAdapterLocked();
}

//===================================================================================
//===================================================================================
// Stops the worker threads, destroys the radio, then releases its USB/libusb resources.
void AndroidWifiScanTransport::stopUsbAdapterLocked()
{
    const std::thread::id currentThreadId = std::this_thread::get_id();

    // Stop the channel-switch thread first (it doesn't hold the mutex long).
    m_chSwitchStop.store(true);
    if (m_chSwitchThread.joinable())
    {
        if (m_chSwitchThread.get_id() != currentThreadId)
        {
            m_chSwitchThread.join();
        }
        else
        {
            LOGW("Skipping self-join of channel switch thread during stop");
        }
    }
    channelLost();

    std::shared_ptr<IRadio> dev;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dev = m_device;
        if (dev)
        {
            m_last_adapter_transition_time = Clock::now();
            m_device_should_stop.store(true);
            dev->StopRxLoop();
        }
    }

    if (m_rx_thread && m_rx_thread->joinable())
    {
        if (m_rx_thread->get_id() != currentThreadId)
        {
            m_rx_thread->join();
        }
        else
        {
            LOGW("Skipping self-join of RX thread during stop");
        }
    }
    if (m_usb_event_thread && m_usb_event_thread->joinable())
    {
        if (m_usb_event_thread->get_id() != currentThreadId)
        {
            m_usb_event_thread->join();
        }
        else
        {
            LOGW("Skipping self-join of USB event thread during stop");
        }
    }
    m_rx_thread.reset();
    m_usb_event_thread.reset();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_device)
        {
            m_device->Stop();
        }
        m_device        = nullptr;
        m_active_usb_fd = -1;
    }
    // Destroy the radio here, before its USB handle and libusb context are released: its
    // destructor powers the chip down with register writes. When this local reference kept
    // it alive until the end of the function, those writes ran on the context libusb_exit()
    // had already freed and never returned. The menu switches modes on the render thread, so
    // leaving Wi-Fi scan mode froze the whole GS.
    dev.reset();

    if (m_usb_handle != nullptr)
    {
        libusb_release_interface(m_usb_handle, m_usb_interface_number);
        m_usb_handle = nullptr;
    }
    m_usb_lock.reset();
    if (m_libusb_context != nullptr)
    {
        libusb_exit(m_libusb_context);
        m_libusb_context = nullptr;
    }

    LOGI("Stopped RTL adapter");
}

//===================================================================================
//===================================================================================
// False too for an adapter that stopped answering but is still open: the USB controller then
// starts it again. While it counted as running, it stayed dead until it was unplugged.
bool AndroidWifiScanTransport::isUsbAdapterRunning() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_device != nullptr && !m_device_should_stop.load();
}

//===================================================================================
//===================================================================================
void AndroidWifiScanTransport::setConnectedAdapters(std::vector<std::string> models)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_adapter_models = std::move(models);
}

//===================================================================================
//===================================================================================
std::vector<std::string> AndroidWifiScanTransport::copyInterfaceModels() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_adapter_models;
}

//===================================================================================
//===================================================================================
int AndroidWifiScanTransport::activeUsbFd() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_active_usb_fd;
}

//===================================================================================
//===================================================================================
// Non-blocking: just store the target channel; controlLoop() applies it.
void AndroidWifiScanTransport::setMonitorChannel(int channel)
{
    m_nextChannel.store(channel);
    m_channelRequest++;
}

//===================================================================================
//===================================================================================
// True from the end of the adapter's bring-up until it is stopped or unplugged. Channels
// "measured" during the bring-up would look free.
bool AndroidWifiScanTransport::isListening() const
{
    return readyRadio() != nullptr;
}
