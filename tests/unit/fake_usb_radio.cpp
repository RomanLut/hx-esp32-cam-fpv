#include "fake_usb_radio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <ios>
#include <map>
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
    std::vector<libusb_transfer*> cancelled;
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
    // The memories behind the register window and the copy engine: packet memory and code.
    std::vector<uint8_t> packet_memory = std::vector<uint8_t>(0x40000);
    std::vector<uint8_t> code_memory = std::vector<uint8_t>(0x40000);
    uint32_t window = 0;
    uint32_t copy_source = 0;
    uint32_t copy_target = 0;
    // Sends received packets.
    std::atomic<bool> receives = {false};
    // The processor with the streaming program (realtek_iq_stream.cpp).
    std::atomic<bool> program_runs = {false};
    // The data of the last register access, in the chip.
    std::mutex control_mutex;
    std::array<unsigned char, 4> control_buffer = {};
    // Of the RTL8822B: the register that decides between Wi-Fi and Bluetooth, and the value for it.
    uint32_t radio_grant = 0x7700;
    uint32_t radio_grant_next = 0;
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
std::map<int, int> s_tx_powers;
fakeusb::BulkSource s_bulk_source;
std::atomic<int> s_bulk_submit_ms = {0};
fakeusb::RecordingSource s_recording_source;
std::array<std::atomic<int>, 2> s_gain_index = {};
std::atomic<int> s_debug_port = {0};
std::atomic<int> s_analyzer_rate = {0};
std::atomic<bool> s_usb3_port = {false};
std::atomic<bool> s_usb3 = {false};
// Register 0xc4 as after the start: the speed can be changed.
constexpr uint32_t kFirstPadControl = 1u << 20;
uint32_t s_pad_control = kFirstPadControl;
std::vector<fakeusb::ReceiverState> s_receiver_states;
std::atomic<bool> s_fail_gain_write = {false};
std::atomic<bool> s_receive_loops_end = {false};
std::atomic<int> s_analyzer_source = {0};
int s_program_starts = 0;
int s_program_ends = 0;
bool s_program_can_send = false;
std::vector<uint8_t> s_parameters;
uint32_t s_steering = 0;
// What was written for the program with the pieces: the values for the registers 0x1d70 and 0x1ce4 of an RTL8822E.
std::array<uint32_t, 2> s_wanted_receiver = {};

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
        m_handle->receives = true;
        std::vector<uint8_t> frame(64, 0xff);
        frame[0] = 0x08;
        Packet packet = {};
        packet.RxAtrib.pkt_len = static_cast<uint16_t>(frame.size());
        packet.RxAtrib.data_rate = 0x04;
        packet.RxAtrib.rssi[0] = 60;
        packet.Data = frame;
        while (!m_stop.load() && !s_receive_loops_end.load())
        {
            registerWrite("RX loop");
            on_packet(packet);
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_counters.frames_delivered++;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        m_handle->receives = false;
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

    void SetTxPower(uint8_t power) override
    {
        registerWrite("SetTxPower");
        std::lock_guard<std::mutex> lock(s_mutex);
        s_tx_powers[m_handle->fd] = power;
    }

    bool SetAckResponder(const devourer::MacAddr&) override
    {
        registerWrite("SetAckResponder");
        return true;
    }

    // A bulk transfer: unlike register access, Devourer reports its failure as false.
    bool send_packet(const uint8_t*, size_t) override
    {
        const bool sent = reachable("send_packet");
        std::lock_guard<std::mutex> lock(s_mutex);
        s_counters.packets_sent += sent ? 1 : 0;
        return sent;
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
    s_receive_loops_end = false;
    s_counters = {};
    s_bring_up_ms = 0;
    s_chip = Chip::Rtl8812A;
    s_noise_channel = 0;
    s_tx_powers.clear();
    s_bulk_source = nullptr;
    s_bulk_submit_ms = 0;
    s_recording_source = nullptr;
    s_program_starts = 0;
    s_program_ends = 0;
    s_program_can_send = false;
    s_parameters.clear();
    s_steering = 0;
    s_wanted_receiver = {};
    s_gain_index[0] = 0;
    s_gain_index[1] = 0;
    s_debug_port = 0;
    s_analyzer_rate = 0;
    s_usb3_port = false;
    s_usb3 = false;
    s_pad_control = kFirstPadControl;
    s_receiver_states.clear();
    s_fail_gain_write = false;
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
// The chip of the radios. Without the lock: the recording source asks while it is held.
Chip chip()
{
    return s_chip;
}

//===================================================================================
//===================================================================================
// Q of antenna B comes before I, and both 8 bits higher than on the RTL8822B.
uint64_t rtl8822eSample(uint64_t a, uint64_t b)
{
    const uint64_t i = b >> 24 & 0xfff;
    const uint64_t q = b >> 36 & 0xfff;
    return (a & 0xffffff) | q << 32 | i << 44;
}

//===================================================================================
//===================================================================================
// The earlier sample is in the lower half, with 10 bits each for I and Q. Bit 61 is always set, and some between are anything.
uint64_t rtl8822ePair(uint64_t pair)
{
    const auto part = [pair](int at) { return static_cast<uint64_t>(2 * static_cast<int8_t>(pair >> at)) & 0x3ff; };
    return part(16) | part(24) << 10 | part(0) << 32 | part(8) << 42 | (pair & 0xf) << 52 | 1ull << 61;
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
// Sets the samples of the recordings.
void setRecordingSource(RecordingSource source)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_recording_source = std::move(source);
}

//===================================================================================
//===================================================================================
int txPower(int fd)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto it = s_tx_powers.find(fd);
    return it != s_tx_powers.end() ? it->second : -1;
}

//===================================================================================
//===================================================================================
// The gain that was set last.
int gainIndex(int antenna)
{
    return s_gain_index[static_cast<size_t>(antenna)];
}

//===================================================================================
//===================================================================================
// The input that was chosen last.
int debugPort()
{
    return s_debug_port;
}

//===================================================================================
//===================================================================================
// All changes of the receiver since reset().
std::vector<ReceiverState> receiverStates()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_receiver_states;
}

//===================================================================================
//===================================================================================
// As when a transfer is lost on the bus.
void failNextGainWrite()
{
    s_fail_gain_write = true;
}

//===================================================================================
//===================================================================================
// Sets how long submitting a bulk transfer takes from now on.
void setBulkSubmitTime(int ms)
{
    s_bulk_submit_ms = ms;
}

//===================================================================================
//===================================================================================
// Sets the data of the sample stream.
void setBulkSource(BulkSource source)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_bulk_source = std::move(source);
}

//===================================================================================
//===================================================================================
// Returns how often the chip's program was started since reset().
int programStarts()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_program_starts;
}

//===================================================================================
//===================================================================================
// Returns how often it was told to end and did.
int programEnds()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_program_ends;
}

//===================================================================================
//===================================================================================
// Whether packets could leave the adapter while the program ran last.
bool programCanSend()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_program_can_send;
}

//===================================================================================
//===================================================================================
// 0 before the first start.
uint32_t programParameter(uint32_t offset)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    uint32_t value = 0;
    if (offset + sizeof(value) <= s_parameters.size())
    {
        std::memcpy(&value, &s_parameters[offset], sizeof(value));
    }
    return value;
}

//===================================================================================
//===================================================================================
// The value written last.
uint32_t steering()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_steering;
}

//===================================================================================
//===================================================================================
// The values written last.
WantedReceiver wantedReceiver()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return {{static_cast<int>(s_wanted_receiver[0] & 0x7f), static_cast<int>(s_wanted_receiver[0] >> 8 & 0x7f)}, static_cast<int>(s_wanted_receiver[1] & 1)};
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

//===================================================================================
//===================================================================================
// Puts the adapters into another port, where they start again.
void setUsb3Port(bool usb3, bool changed)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_usb3_port = usb3;
    s_usb3 = usb3 && changed;
    s_pad_control = kFirstPadControl;
}

//===================================================================================
//===================================================================================
// Whether the adapter has changed to USB 3.
bool isUsb3()
{
    return s_usb3;
}

//===================================================================================
//===================================================================================
// The rate set last.
int analyzerRate()
{
    return s_analyzer_rate;
}

//===================================================================================
//===================================================================================
// The input set last.
int analyzerSource()
{
    return s_analyzer_source;
}

//===================================================================================
//===================================================================================
// Makes the RX loops return without an exception.
void endReceiveLoops()
{
    s_receive_loops_end = true;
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

int LIBUSB_CALL libusb_get_device_speed(libusb_device*)
{
    return s_usb3 ? LIBUSB_SPEED_SUPER : LIBUSB_SPEED_HIGH;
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

// The registers behind which the chip's memories and its processor are. The caller holds s_mutex.
static void accessMemories(libusb_device_handle* handle, bool read, uint16_t reg, unsigned char* data, uint16_t length)
{
    constexpr uint32_t kPacketMemory = 0x18780000;
    // Of the parameters of the streaming program: the banks to send, and its state.
    constexpr uint32_t kBanks = 0x5008;
    constexpr uint32_t kAlive = 0x5010;
    uint32_t value = 0;
    std::memcpy(&value, data, std::min<size_t>(length, sizeof(value)));
    if (reg >= 0x8000 && reg < 0x9000)
    {
        uint8_t* memory = &handle->packet_memory[(handle->window + (reg - 0x8000u)) % (handle->packet_memory.size() - length + 1)];
        if (read)
        {
            std::memcpy(data, memory, length);
            return;
        }
        std::memcpy(memory, data, length);
        if (handle->window + (reg - 0x8000u) == kBanks && value == 0 && handle->program_runs.exchange(false))
        {
            const uint32_t ended = 0xd04e;
            std::memcpy(&handle->packet_memory[kAlive], &ended, sizeof(ended));
            s_program_ends++;
        }
    }
    else if (!read && reg == 0x0140)
    {
        handle->window = (value - 0x780u) << 12;
    }
    else if (!read && reg == 0x1200)
    {
        handle->copy_source = value;
    }
    else if (!read && reg == 0x1204)
    {
        handle->copy_target = value;
    }
    else if (!read && reg == 0x1208)
    {
        const auto address = [handle](uint32_t place)
        {
            return place >= kPacketMemory ? &handle->packet_memory[place - kPacketMemory] : &handle->code_memory[place];
        };
        std::memcpy(address(handle->copy_target), address(handle->copy_source), value & 0xffff);
    }
    else if (!read && reg == 0x0003 && (value & 4) != 0)
    {
        handle->program_runs = true;
        s_program_starts++;
        constexpr ptrdiff_t kParameters = 0x5000;
        constexpr ptrdiff_t kParametersSize = 256;
        s_parameters.assign(handle->packet_memory.begin() + kParameters, handle->packet_memory.begin() + kParameters + kParametersSize);
        s_program_can_send = s_chip != fakeusb::Chip::Rtl8822B;
    }
    else if (!read && reg == 0x0003)
    {
        handle->program_runs = false;
        handle->radio_grant = 0xdd03;
    }
    // The programs that send packets end when this becomes 0, and say so in the same register.
    else if (reg == 0x01f0 && read)
    {
        std::memcpy(data, &s_steering, std::min<size_t>(length, sizeof(s_steering)));
    }
    else if (reg == 0x01f0)
    {
        s_steering = value;
        if (value == 0 && handle->program_runs.exchange(false))
        {
            s_steering = 0xd04e;
            s_program_ends++;
        }
    }
    else if (!read && (reg == 0x01f8 || reg == 0x01fc))
    {
        s_wanted_receiver[reg == 0x01f8 ? 0 : 1] = value;
    }
    // The window to the register for Wi-Fi and Bluetooth works only while the processor runs.
    else if (read && reg == 0x1703)
    {
        data[0] = handle->program_runs ? 0x20 : 0;
    }
    else if (read && reg == 0x1708)
    {
        std::memcpy(data, &handle->radio_grant, std::min<size_t>(length, sizeof(handle->radio_grant)));
    }
    else if (!read && reg == 0x1704)
    {
        handle->radio_grant_next = value;
    }
    else if (!read && reg == 0x1700 && value == 0xc00f0038 && handle->program_runs)
    {
        handle->radio_grant = handle->radio_grant_next;
        s_program_can_send = handle->radio_grant == 0x7700;
    }
}

// Register access of the sample capture. The capture is always finished with a full ring;
// everything but the memories reads as zero.
static int accessRegister(libusb_device_handle* handle, uint8_t request_type, uint16_t value, unsigned char* data, uint16_t length)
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
    const bool read = (request_type & 0x80) != 0;
    if (read)
    {
        std::fill_n(data, length, static_cast<unsigned char>(0));
    }
    if (!read && (value == 0x0c50 || value == 0x0e50 || value == 0x1d70) && s_fail_gain_write.exchange(false))
    {
        return LIBUSB_ERROR_TIMEOUT;
    }
    if (!read && value >= 0x8000 && value < 0x9000 && length > 4 && s_chip == fakeusb::Chip::Rtl8822E)
    {
        s_violations.push_back("the RTL8822E hangs after a long write into its packet memory");
    }
    if (!read && length == 4 && (value == 0x0c50 || value == 0x0e50))
    {
        s_gain_index[value == 0x0c50 ? 0 : 1] = data[0] & 0x7f;
    }
    if (!read && value == 0x1c3c && length == 4)
    {
        s_debug_port = (data[1] | data[2] << 8) & 0xfff;
    }
    if (value == 0x1d70 && length == 4)
    {
        // One register for both antennas.
        for (size_t antenna = 0; antenna < 2; antenna++)
        {
            if (read)
            {
                data[antenna] = static_cast<unsigned char>(s_gain_index[antenna]);
            }
            else
            {
                s_gain_index[antenna] = data[antenna] & 0x7f;
            }
        }
    }
    if (!read && (value == 0x1c3c || value == 0x1d70) && length == 4)
    {
        s_receiver_states.push_back({s_debug_port, {s_gain_index[0], s_gain_index[1]}});
    }
    if (!read && length == 4 && value == 0x095c)
    {
        s_analyzer_source = data[1] & 0xf;
        s_analyzer_rate = data[0] >> 5;
    }
    if (!read && length == 4 && value == 0x1ce4)
    {
        s_analyzer_source = data[0] & 0x3f;
    }
    if (s_chip == fakeusb::Chip::Rtl8822B && value == 0x00c4 && length == 4)
    {
        if (read)
        {
            std::memcpy(data, &s_pad_control, sizeof(s_pad_control));
        }
        else
        {
            std::memcpy(&s_pad_control, data, sizeof(s_pad_control));
        }
    }
    if (!read && value == 0x0004 && length == 2 && (data[1] & 2) != 0)
    {
        // The Wi-Fi part is turned off: it leaves the bus with the speed that was asked for.
        s_usb3 = s_usb3_port && (s_pad_control >> 18 & 3) == 2;
        s_unplugged.insert(handle->fd);
        return length;
    }
    accessMemories(handle, read, value, data, length);
    if (read)
    {
        if (value == 0x00fc && s_chip == fakeusb::Chip::Rtl8822B)
        {
            data[0] = 0x0a;
        }
        if (value == 0x07c0)
        {
            handle->recorded_channel = handle->channel.load();
            data[3] = 0x80;
            data[2] = 0x40;
            if (s_recording_source)
            {
                // The ring in the packet memory, and its oldest sample for the end reported above.
                constexpr size_t kRing = 0x20000;
                constexpr size_t kCount = kRing / sizeof(uint64_t);
                constexpr size_t kOldest = 0x40 + 2;
                std::vector<uint64_t> samples(kCount);
                s_recording_source(handle->channel, samples.data(), samples.size());
                constexpr int kBothAntennas = 4;
                if (s_chip == fakeusb::Chip::Rtl8822E)
                {
                    // It always records both, and has Q of antenna B before I.
                    std::for_each(samples.begin(), samples.end(), [](uint64_t& sample) { sample = fakeusb::rtl8822eSample(sample, sample); });
                }
                else if (s_analyzer_source != kBothAntennas)
                {
                    std::for_each(samples.begin(), samples.end(), [](uint64_t& sample) { sample &= 0xffffff; });
                }
                std::rotate(samples.begin(), samples.end() - kOldest, samples.end());
                std::memcpy(&handle->packet_memory[kRing], samples.data(), kRing);
            }
        }
        // The window into the packet memory with the samples. Channel 0 means that nothing
        // transmits: then the window shows what the program has written there.
        if (value >= 0x8000 && s_noise_channel != 0 && handle->recorded_channel == s_noise_channel)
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

// With USB 3 a chip that sends samples or packets may do a write before its data has come: it takes what the access before
// has left in its buffer. The real one does that only now and then, this one always. An RTL8822B also only answers reads
// that are shorter than a packet of USB 3.
int LIBUSB_CALL libusb_control_transfer(libusb_device_handle* handle, uint8_t request_type, uint8_t, uint16_t value,
                                        uint16_t, unsigned char* data, uint16_t length, unsigned int)
{
    const bool read = (request_type & 0x80) != 0;
    const size_t kept = std::min<size_t>(length, handle->control_buffer.size());
    const std::lock_guard<std::mutex> lock(handle->control_mutex);
    std::vector<unsigned char> written(data, data + (read ? 0 : length));
    if (read && fakeusb::isUsb3() && length >= 512)
    {
        return LIBUSB_ERROR_TIMEOUT;
    }
    if (!read && fakeusb::isUsb3() && (handle->program_runs || handle->receives))
    {
        std::copy_n(handle->control_buffer.begin(), kept, written.begin());
    }
    const int result = accessRegister(handle, request_type, value, read ? data : written.data(), length);
    std::copy_n(data, kept, handle->control_buffer.begin());
    return result;
}

struct libusb_transfer* LIBUSB_CALL libusb_alloc_transfer(int)
{
    return new libusb_transfer();
}

void LIBUSB_CALL libusb_free_transfer(struct libusb_transfer* transfer)
{
    delete transfer;
}

int LIBUSB_CALL libusb_cancel_transfer(struct libusb_transfer* transfer)
{
    libusb_context* context = transfer->dev_handle->context;
    std::lock_guard<std::mutex> lock(context->queue_mutex);
    const auto it = std::find(context->queue.begin(), context->queue.end(), transfer);
    if (it == context->queue.end())
    {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    context->queue.erase(it);
    context->cancelled.push_back(transfer);
    return LIBUSB_SUCCESS;
}

const char* LIBUSB_CALL libusb_error_name(int error)
{
    return error == LIBUSB_ERROR_NO_DEVICE ? "LIBUSB_ERROR_NO_DEVICE" : "LIBUSB_ERROR";
}

// Control transfers, and bulk transfers of the sample stream.
int LIBUSB_CALL libusb_submit_transfer(struct libusb_transfer* transfer)
{
    libusb_context* context = transfer->dev_handle->context;
    transfer->status = LIBUSB_TRANSFER_COMPLETED;
    if (transfer->type == LIBUSB_TRANSFER_TYPE_BULK)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(s_bulk_submit_ms.load()));
    }
    std::lock_guard<std::mutex> lock(context->queue_mutex);
    context->queue.push_back(transfer);
    return LIBUSB_SUCCESS;
}

// Completes the oldest transfer and calls its callback, on the calling thread. False when
// there was none. The caller holds event_mutex.
static bool completeOneTransfer(libusb_context* context)
{
    libusb_transfer* transfer = nullptr;
    fakeusb::BulkSource source;
    {
        std::lock_guard<std::mutex> lock(context->queue_mutex);
        if (!context->cancelled.empty())
        {
            transfer = context->cancelled.back();
            context->cancelled.pop_back();
            transfer->status = LIBUSB_TRANSFER_CANCELLED;
            transfer->actual_length = 0;
        }
        else if (context->queue.empty())
        {
            return false;
        }
        else
        {
            transfer = context->queue.front();
            context->queue.pop_front();
            if (transfer->type == LIBUSB_TRANSFER_TYPE_BULK)
            {
                libusb_device_handle* handle = transfer->dev_handle;
                std::lock_guard<std::mutex> state_lock(s_mutex);
                source = handle->program_runs ? s_bulk_source : nullptr;
                if (s_unplugged.count(handle->fd) != 0)
                {
                    transfer->status = LIBUSB_TRANSFER_NO_DEVICE;
                }
                else if (!source)
                {
                    // Waits on. A control transfer may be behind it. The lock is still held: a cancel
                    // finds a waiting transfer at any time, as in libusb.
                    context->queue.push_back(transfer);
                    return false;
                }
            }
        }
    }
    if (transfer->status == LIBUSB_TRANSFER_CANCELLED)
    {
        transfer->callback(transfer);
        return true;
    }
    if (transfer->type == LIBUSB_TRANSFER_TYPE_BULK)
    {
        const bool unplugged = transfer->status == LIBUSB_TRANSFER_NO_DEVICE;
        transfer->actual_length = unplugged ? 0 : source(transfer->dev_handle->channel, transfer->buffer, transfer->length);
        transfer->callback(transfer);
        return true;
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
        if ((completed != nullptr && *completed != 0) || completeOneTransfer(context))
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
