#include "fake_usb_radio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <ios>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include <libusb.h>

#include "devourer/src/IRadio.h"
#include "devourer/src/RxPacket.h"
#include "devourer/src/UsbDeviceLock.h"
#include "devourer/src/UsbOpen.h"
#include "devourer/src/WiFiDriver.h"

//===================================================================================
//===================================================================================
// One libusb context. Kept allocated until the process ends, so a use after
// libusb_exit() is recorded as a violation instead of reading freed memory.
struct libusb_context
{
    std::atomic<bool> exited = {false};
    // Submitted transfers. Whoever handles events next completes them, as in libusb: the
    // event thread or the thread that waits for them.
    std::mutex event_mutex;
    std::mutex queue_mutex;
    std::deque<libusb_transfer*> queue;
};

//===================================================================================
//===================================================================================
// One opened adapter; owned like its context.
struct libusb_device_handle
{
    libusb_context* context = nullptr;
    int fd = -1;
    std::atomic<bool> claimed = {false};
    // Channel number the radio is on.
    std::atomic<int> channel = {0};
    // The same at the last recording: the radio may go on before its samples are read.
    std::atomic<int> recorded_channel = {0};
};

namespace
{

std::mutex s_mutex;
std::vector<std::unique_ptr<libusb_context>> s_contexts;
std::vector<std::unique_ptr<libusb_device_handle>> s_handles;
std::vector<std::string> s_violations;
std::set<int> s_unplugged;
fakeusb::Counters s_counters;
int s_live_contexts = 0;
std::atomic<int> s_bring_up_ms = {0};
std::atomic<fakeusb::Chip> s_chip = {fakeusb::Chip::Rtl8812A};
std::atomic<int> s_noise_channel = {0};

//===================================================================================
//===================================================================================
// Records one misuse of the USB stack.
void violation(const std::string& text)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_violations.push_back(text);
}

//===================================================================================
//===================================================================================
// Radio with the lifetime rules of Devourer's: bring-up, retunes, Stop() and the
// destructor (rtw_hal_deinit) write chip registers over USB, so its handle must still be
// claimed and its libusb context alive. On a real adapter a register write on a context
// that libusb_exit() freed never returns.
class FakeRadio final : public IRadio
{
public:
    FakeRadio(libusb_device_handle* handle, libusb_context* context, std::shared_ptr<devourer::UsbDeviceLock> lock)
        : m_handle(handle), m_context(context), m_usb_lock(std::move(lock))
    {
        std::lock_guard<std::mutex> guard(s_mutex);
        s_counters.radios_created++;
    }

    ~FakeRadio() override
    {
        if (m_loops.load() != 0)
        {
            violation("radio destroyed while its RX loop runs");
        }
        powerDown("radio destructor");
        std::lock_guard<std::mutex> guard(s_mutex);
        s_counters.radios_destroyed++;
    }

    void Init(Action_ParsedRadioPacket on_packet, SelectedChannel channel) override
    {
        InitWrite(channel);
        StartRxLoop(std::move(on_packet));
    }

    void InitWrite(SelectedChannel channel) override
    {
        registerWrite("InitWrite");
        m_bringing_up = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(s_bring_up_ms.load()));
        m_bringing_up = false;
        setSelected(channel);
    }

    // Delivers a broadcast frame about every millisecond until StopRxLoop(). As in
    // Devourer, a stop is sticky: one that came first ends the loop at once.
    void StartRxLoop(Action_ParsedRadioPacket on_packet) override
    {
        m_loops++;
        const LoopGuard guard{m_loops};
        _rx_loop_started = true;
        std::vector<uint8_t> frame(64, 0xff);
        frame[0] = 0x08;
        Packet packet = {};
        packet.RxAtrib.pkt_len = static_cast<uint16_t>(frame.size());
        packet.RxAtrib.data_rate = 0x04;
        packet.RxAtrib.rssi[0] = 60;
        packet.Data = frame;
        while (!m_stop.load())
        {
            registerWrite("RX loop");
            on_packet(packet);
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_counters.frames_delivered++;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void StopRxLoop() override
    {
        m_stop.store(true);
    }

    void Stop() override
    {
        m_stop.store(true);
        powerDown("Stop");
    }

    void SetMonitorChannel(SelectedChannel channel) override
    {
        registerWrite("SetMonitorChannel");
        if (m_bringing_up.load())
        {
            violation("SetMonitorChannel during the bring-up");
        }
        setSelected(channel);
        std::lock_guard<std::mutex> lock(s_mutex);
        s_counters.channel_changes++;
    }

    void SetTxPower(uint8_t) override
    {
        registerWrite("SetTxPower");
    }

    bool SetAckResponder(const devourer::MacAddr&) override
    {
        registerWrite("SetAckResponder");
        return true;
    }

    // A bulk transfer: unlike register access, Devourer reports its failure as false.
    bool send_packet(const uint8_t*, size_t) override
    {
        return reachable("send_packet");
    }

    SelectedChannel GetSelectedChannel() override
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        return m_channel;
    }

    void SetCcaMode(bool) override {}

    devourer::AdapterCaps GetAdapterCaps() override
    {
        devourer::AdapterCaps caps = {};
        caps.supported = true;
        caps.marketing_names = "RTL8812AU/RTL8812AR";
        switch (s_chip.load())
        {
        case fakeusb::Chip::Rtl8812A:
            caps.chip_name = "RTL8812A";
            caps.generation = devourer::ChipGeneration::Jaguar1;
            break;
        case fakeusb::Chip::Rtl8822B:
            caps.chip_name = "RTL8822B";
            caps.generation = devourer::ChipGeneration::Jaguar2;
            break;
        case fakeusb::Chip::Rtl8822E:
            caps.chip_name = "RTL8822E";
            caps.generation = devourer::ChipGeneration::Jaguar3;
            break;
        }
        return caps;
    }

private:
    //===================================================================================
    //===================================================================================
    // Counts one running RX loop, also when it ends with an exception.
    struct LoopGuard
    {
        std::atomic<int>& loops;
        ~LoopGuard()
        {
            loops--;
        }
    };

    // Checks that the USB connection still exists. False once the adapter is unplugged.
    bool reachable(const char* what) const
    {
        if (m_context->exited.load())
        {
            violation(std::string(what) + " after libusb_exit()");
            return false;
        }
        if (!m_handle->claimed.load())
        {
            violation(std::string(what) + " after libusb_release_interface()");
            return false;
        }
        std::lock_guard<std::mutex> lock(s_mutex);
        return s_unplugged.count(m_handle->fd) == 0;
    }

    void setSelected(SelectedChannel channel)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        m_channel = channel;
        m_handle->channel = channel.Channel;
    }

    void registerWrite(const char* what) const
    {
        if (!reachable(what))
        {
            // The type Devourer's rtw_read / rtw_write throw on a USB error.
            throw std::ios_base::failure(std::string(what) + ": no USB device");
        }
    }

    // Devourer's teardown does not throw on a device that is gone.
    void powerDown(const char* what) const
    {
        reachable(what);
    }

    libusb_device_handle* m_handle;
    libusb_context* m_context;
    std::shared_ptr<devourer::UsbDeviceLock> m_usb_lock;
    std::atomic<bool> m_stop = {false};
    std::atomic<bool> m_bringing_up = {false};
    std::atomic<int> m_loops = {0};
    SelectedChannel m_channel = {};
};

}

namespace fakeusb
{

//===================================================================================
//===================================================================================
// Forgets the previous test. Contexts and handles stay allocated (see libusb_context).
void reset()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_violations.clear();
    s_unplugged.clear();
    s_counters = {};
    s_bring_up_ms = 0;
    s_chip = Chip::Rtl8812A;
    s_noise_channel = 0;
}

//===================================================================================
//===================================================================================
// Sets how long InitWrite() takes from now on.
void setBringUpTime(int milliseconds)
{
    s_bring_up_ms = milliseconds;
}

//===================================================================================
//===================================================================================
// Chooses the chip.
void setChip(Chip chip)
{
    s_chip = chip;
}

//===================================================================================
//===================================================================================
// Puts a transmitter on the air.
void setNoiseSource(int channel)
{
    s_noise_channel = channel;
}

//===================================================================================
//===================================================================================
// Returns the counters since reset().
Counters counters()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_counters;
}

//===================================================================================
//===================================================================================
// Returns how many radios created since reset() still exist.
int liveRadios()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_counters.radios_created - s_counters.radios_destroyed;
}

//===================================================================================
//===================================================================================
// Returns how many libusb contexts are initialized and not exited.
int liveContexts()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_live_contexts;
}

//===================================================================================
//===================================================================================
// Returns the misuse recorded since reset().
std::vector<std::string> violations()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_violations;
}

//===================================================================================
//===================================================================================
// Makes the adapter behind fd disappear from the bus.
void unplug(int fd)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_unplugged.insert(fd);
}

}

// libusb, as far as the Android transports use it.
extern "C"
{

int LIBUSB_CALL libusb_set_option(libusb_context*, enum libusb_option, ...)
{
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_init(libusb_context** context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_contexts.push_back(std::make_unique<libusb_context>());
    *context = s_contexts.back().get();
    s_live_contexts++;
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_exit(libusb_context* context)
{
    if (context->exited.exchange(true))
    {
        violation("libusb_exit() twice");
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_live_contexts--;
}

int LIBUSB_CALL libusb_wrap_sys_device(libusb_context* context, intptr_t fd, libusb_device_handle** handle)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_handles.push_back(std::make_unique<libusb_device_handle>());
    *handle = s_handles.back().get();
    (*handle)->context = context;
    (*handle)->fd = static_cast<int>(fd);
    return LIBUSB_SUCCESS;
}

libusb_device* LIBUSB_CALL libusb_get_device(libusb_device_handle* handle)
{
    // The fake device is its handle.
    return reinterpret_cast<libusb_device*>(handle);
}

int LIBUSB_CALL libusb_get_device_descriptor(libusb_device* device, struct libusb_device_descriptor* descriptor)
{
    *descriptor = {};
    descriptor->idVendor = 0x0bda;
    // The product id tells the adapters of a test apart, as with two real RTL8812AU.
    descriptor->idProduct = static_cast<uint16_t>(0x8800 + reinterpret_cast<libusb_device_handle*>(device)->fd);
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_release_interface(libusb_device_handle* handle, int)
{
    if (handle->context->exited.load())
    {
        violation("libusb_release_interface() after libusb_exit()");
    }
    if (!handle->claimed.exchange(false))
    {
        violation("libusb_release_interface() without a claim");
    }
    return LIBUSB_SUCCESS;
}

// Register access of the sample capture. The capture is always finished with a full ring;
// everything else reads as zero.
int LIBUSB_CALL libusb_control_transfer(libusb_device_handle* handle, uint8_t request_type, uint8_t, uint16_t value,
                                        uint16_t, unsigned char* data, uint16_t length, unsigned int)
{
    if (handle->context->exited.load())
    {
        violation("libusb_control_transfer() after libusb_exit()");
        return LIBUSB_ERROR_NO_DEVICE;
    }
    if (!handle->claimed.load())
    {
        violation("libusb_control_transfer() after libusb_release_interface()");
        return LIBUSB_ERROR_NO_DEVICE;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_unplugged.count(handle->fd) != 0)
    {
        return LIBUSB_ERROR_NO_DEVICE;
    }
    s_counters.control_transfers++;
    // Input, sample rate and gain of the logic analyzer have other registers on each chip.
    const bool of_8822b = value == 0x08fc || value == 0x095c || value == 0x0c50 || value == 0x0e50;
    const bool of_8822e = value == 0x1c3c || value == 0x1ce4 || value == 0x1cf4 || value == 0x1d70;
    if ((of_8822b && s_chip != fakeusb::Chip::Rtl8822B) || (of_8822e && s_chip != fakeusb::Chip::Rtl8822E))
    {
        s_violations.push_back("register of another chip: " + std::to_string(value));
    }
    if ((request_type & 0x80) != 0)
    {
        std::fill_n(data, length, static_cast<unsigned char>(0));
        if (value == 0x07c0)
        {
            handle->recorded_channel = handle->channel.load();
            data[3] = 0x80;
            data[2] = 0x40;
        }
        // The window into the packet memory with the samples.
        if (value >= 0x8000 && handle->recorded_channel == s_noise_channel)
        {
            uint32_t state = value * 2654435761u + 1u;
            for (int n = 0; n < length; n++)
            {
                state = state * 1664525u + 1013904223u;
                // The two numbers of a sample have 12 bits each.
                data[n] = n % 8 < 3 ? static_cast<unsigned char>(state >> 24) : 0;
            }
        }
    }
    return length;
}

struct libusb_transfer* LIBUSB_CALL libusb_alloc_transfer(int)
{
    return new libusb_transfer();
}

void LIBUSB_CALL libusb_free_transfer(struct libusb_transfer* transfer)
{
    delete transfer;
}

// Control transfers only.
int LIBUSB_CALL libusb_submit_transfer(struct libusb_transfer* transfer)
{
    libusb_context* context = transfer->dev_handle->context;
    std::lock_guard<std::mutex> lock(context->queue_mutex);
    context->queue.push_back(transfer);
    return LIBUSB_SUCCESS;
}

// Completes the oldest transfer and calls its callback, on the calling thread. False when
// there was none. The caller holds event_mutex.
static bool completeOneTransfer(libusb_context* context)
{
    libusb_transfer* transfer = nullptr;
    {
        std::lock_guard<std::mutex> lock(context->queue_mutex);
        if (context->queue.empty())
        {
            return false;
        }
        transfer = context->queue.front();
        context->queue.pop_front();
    }
    const libusb_control_setup* setup = libusb_control_transfer_get_setup(transfer);
    const int result = libusb_control_transfer(transfer->dev_handle, setup->bmRequestType, setup->bRequest,
                                               setup->wValue, setup->wIndex, libusb_control_transfer_get_data(transfer),
                                               setup->wLength, transfer->timeout);
    transfer->status = result < 0 ? LIBUSB_TRANSFER_NO_DEVICE : LIBUSB_TRANSFER_COMPLETED;
    transfer->actual_length = std::max(result, 0);
    transfer->callback(transfer);
    return true;
}

int LIBUSB_CALL libusb_handle_events_timeout_completed(libusb_context* context, struct timeval*, int* completed)
{
    {
        std::lock_guard<std::mutex> lock(context->event_mutex);
        if (*completed != 0 || completeOneTransfer(context))
        {
            return LIBUSB_SUCCESS;
        }
    }
    std::this_thread::yield();
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_handle_events_timeout(libusb_context* context, struct timeval*)
{
    if (context->exited.load())
    {
        violation("libusb_handle_events_timeout() after libusb_exit()");
        return LIBUSB_ERROR_OTHER;
    }
    {
        std::lock_guard<std::mutex> lock(context->event_mutex);
        if (completeOneTransfer(context))
        {
            return LIBUSB_SUCCESS;
        }
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    return LIBUSB_SUCCESS;
}

}

// Devourer's open path and radio factory. These definitions take the place of the ones in
// libdevourer.a: the linker does not load an archive member whose symbols all exist.
namespace devourer
{

UsbDeviceLock::~UsbDeviceLock() = default;

//===================================================================================
//===================================================================================
// The fake adapter has only the Wi-Fi interface.
int find_wifi_interface(libusb_device_handle*)
{
    return 0;
}

//===================================================================================
//===================================================================================
// Claims the interface; the fake adapter keeps its node on a reset.
int claim_interface_then_reset(libusb_device_handle* handle,
                               int,
                               const Logger_t&,
                               bool,
                               std::shared_ptr<UsbDeviceLock>& out_lock,
                               const std::string&,
                               libusb_context*)
{
    handle->claimed.store(true);
    out_lock = std::make_shared<UsbDeviceLock>();
    return LIBUSB_SUCCESS;
}

}

//===================================================================================
//===================================================================================
// Keeps the logger like the real factory.
WiFiDriver::WiFiDriver(Logger_t logger) : _logger(std::move(logger)) {}

//===================================================================================
//===================================================================================
// Creates a fake radio for any adapter.
std::unique_ptr<IRadio> WiFiDriver::CreateRadio(libusb_device_handle* handle,
                                                libusb_context* context,
                                                std::shared_ptr<devourer::UsbDeviceLock> lock,
                                                const devourer::DeviceConfig&)
{
    return std::make_unique<FakeRadio>(handle, context, std::move(lock));
}
