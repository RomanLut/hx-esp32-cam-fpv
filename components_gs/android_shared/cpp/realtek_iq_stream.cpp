#include "realtek_iq_stream.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <thread>

#include <libusb.h>

#include "hal8822b_fw.h"

namespace
{

constexpr uint8_t kStreamProgram[] = {
#include "realtek_stream_8822b.inc"
};

// The vendor's start-up code: it sets the stack up and runs into whatever follows.
constexpr uint32_t kStartupSize = 0x230;
constexpr uint32_t kFirmwareHeaderSize = 64;
constexpr uint32_t kFirmwareSectionTrailer = 8;

// Addresses in the packet memory. The processor sees it at kProcessorView.
constexpr uint32_t kStaging = 0x1000;
constexpr uint32_t kReadback = 0x4000;
constexpr uint32_t kParameters = 0x5000;
constexpr uint32_t kProcessorView = 0x18780000;

// Realtek's register access: vendor request 5 with the register address as its value.
constexpr uint8_t kRegisterRequest = 5;
constexpr unsigned kTransferTimeoutMs = 500;

constexpr uint32_t kHeaderSize = 24;
constexpr uint32_t kPacketSize = 16352;
constexpr int kPackets = 5;
constexpr int kLargePackets = kPackets - 1;
constexpr uint32_t kReportSize = 16;
constexpr uint32_t kKeptSize = kLargePackets * kHeaderSize;
// Samples behind the last large packet.
constexpr uint32_t kTailSize = RealtekIqStream::kBankSize - kLargePackets * kPacketSize - kHeaderSize;
constexpr uint32_t kLastSize = kReportSize + kKeptSize + kTailSize;

constexpr uint8_t kEndpoint = 0x84;
constexpr int kTransferSize = 16384;
// 80 ms, so that a thread that is late does not stop the chip from sending.
constexpr int kTransfers = 256;

constexpr uint32_t kProgramEnded = 0xd04e;

// The parameter block of realtek_stream_8822b.S.
struct StreamParameters
{
    uint32_t period_us;
    uint32_t period_fifths;
    uint32_t banks;
    uint32_t arm;
    uint32_t alive;
    uint32_t reserved[3];
    uint32_t requests[2][kPackets];
};

//===================================================================================
//===================================================================================
// Throws unless a USB call returned what it should.
void checkUsb(int result, int expected, const char* what)
{
    if (result != expected)
    {
        throw std::runtime_error(std::string("IQ stream: ") + what + " failed, " + (result < 0 ? libusb_error_name(result) : "short transfer"));
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Reserves the memory.
RealtekIqStream::RealtekIqStream(libusb_context* context, libusb_device_handle* handle, uint32_t slots)
    : m_context(context), m_handle(handle), m_slots(slots), m_data(static_cast<size_t>(slots) * kBankSize), m_reports(slots), m_arrivals(slots),
      m_buffers(static_cast<size_t>(kTransfers) * kTransferSize)
{
}

//===================================================================================
//===================================================================================
// The transfers write into this object, so none may be left.
RealtekIqStream::~RealtekIqStream()
{
    cancelTransfers();
}

//===================================================================================
//===================================================================================
// Reads registers of the chip; throws when the adapter does not answer.
void RealtekIqStream::read(uint16_t reg, void* data, int size)
{
    checkUsb(libusb_control_transfer(m_handle, 0xC0, kRegisterRequest, reg, 0, static_cast<uint8_t*>(data), static_cast<uint16_t>(size), kTransferTimeoutMs), size,
             "register read");
}

//===================================================================================
//===================================================================================
// Writes registers of the chip; throws when the adapter does not answer.
void RealtekIqStream::write(uint16_t reg, const void* data, int size)
{
    checkUsb(libusb_control_transfer(m_handle, 0x40, kRegisterRequest, reg, 0, static_cast<uint8_t*>(const_cast<void*>(data)), static_cast<uint16_t>(size),
                                     kTransferTimeoutMs),
             size, "register write");
}

//===================================================================================
//===================================================================================
// Writes the packet memory through a window of 4 KB among the registers.
void RealtekIqStream::writeMemory(uint32_t address, const void* data, uint32_t size)
{
    set<uint8_t>(0x0106, 0x69);
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    while (size > 0)
    {
        const uint32_t offset = address & 0xfff;
        const uint32_t part = std::min({size, 256u, 0x1000 - offset});
        set<uint16_t>(0x0140, static_cast<uint16_t>(0x780 + (address >> 12)));
        write(static_cast<uint16_t>(0x8000 + offset), bytes, static_cast<int>(part));
        address += part;
        bytes += part;
        size -= part;
    }
}

//===================================================================================
//===================================================================================
// Reads the packet memory through the same window.
void RealtekIqStream::readMemory(uint32_t address, void* data, uint32_t size)
{
    set<uint8_t>(0x0106, 0x69);
    uint8_t* bytes = static_cast<uint8_t*>(data);
    while (size > 0)
    {
        const uint32_t offset = address & 0xfff;
        const uint32_t part = std::min({size, 256u, 0x1000 - offset});
        set<uint16_t>(0x0140, static_cast<uint16_t>(0x780 + (address >> 12)));
        read(static_cast<uint16_t>(0x8000 + offset), bytes, static_cast<int>(part));
        address += part;
        bytes += part;
        size -= part;
    }
}

//===================================================================================
//===================================================================================
// Copies between the chip's memories with its own copy engine.
void RealtekIqStream::copyInChip(uint32_t source, uint32_t target, uint32_t size)
{
    set<uint32_t>(0x1200, source);
    set<uint32_t>(0x1204, target);
    set<uint32_t>(0x1208, 0x80000000u | size);
    for (int n = 0; (get<uint32_t>(0x1208) >> 31) != 0; n++)
    {
        if (n == 1000)
        {
            throw std::runtime_error("IQ stream: memory copy does not end");
        }
    }
}

//===================================================================================
//===================================================================================
// Stops the chip's processor, and with it the program it runs.
void RealtekIqStream::haltProcessor()
{
    update<uint8_t>(0x0003, 0x04, 0);
    update<uint8_t>(0x001d, 0x01, 0);
}

//===================================================================================
//===================================================================================
// Loads the vendor's start-up code and the streaming program, and compares them in the chip.
void RealtekIqStream::loadProgram()
{
    const uint8_t* firmware = array_mp_8822b_fw_nic;
    uint32_t dmem_size = 0;
    std::memcpy(&dmem_size, firmware + 0x24, 4);
    const uint8_t* startup = firmware + kFirmwareHeaderSize + dmem_size + kFirmwareSectionTrailer;
    std::vector<uint8_t> image(startup, startup + kStartupSize);
    image.insert(image.end(), std::begin(kStreamProgram), std::end(kStreamProgram));
    image.resize((image.size() + 7) / 8 * 8);
    const uint32_t size = static_cast<uint32_t>(image.size());

    haltProcessor();
    update<uint8_t>(0x1082, 0x01, 0);
    update<uint8_t>(0x0009, 0x40, 0);
    update<uint8_t>(0x1082, 0x01, 0x01);
    update<uint8_t>(0x0009, 0x40, 0x40);
    update<uint32_t>(0x1080, 0x10100, 0x10100);
    set<uint16_t>(0x0080, static_cast<uint16_t>((get<uint16_t>(0x0080) & 0x3800) | 1));

    writeMemory(kStaging, image.data(), size);
    copyInChip(kProcessorView + kStaging, 0, size);
    std::vector<uint8_t> loaded(size);
    copyInChip(0, kProcessorView + kReadback, size);
    readMemory(kReadback, loaded.data(), size);
    if (loaded != image)
    {
        throw std::runtime_error("IQ stream: the program in the adapter differs from what was loaded");
    }
}

//===================================================================================
//===================================================================================
// Sets the receiver up for the recording of its samples: filters, rate, fixed gain.
void RealtekIqStream::prepareRadio(int gain_index, int rate, int source)
{
    set<uint32_t>(0x07c0, 0);
    update<uint32_t>(0x0838, 0x2, 0x2);          // no packet detection: it would change the gain
    update<uint32_t>(0x0808, 1u << 28, 0);       // 802.11b receiver off: it stops the samples
    setGain(0, gain_index);
    setGain(1, gain_index);

    update<uint16_t>(0x0100, 0x8a, 0x8a);        // the packet receiver must run, or the samples freeze
    update<uint32_t>(0x0608, 0x8ffff, 0x80000);  // but passes no packets
    set<uint16_t>(0x06a0, 0);
    set<uint16_t>(0x06a2, 0);
    set<uint16_t>(0x06a4, 0);
    set<uint8_t>(0x0290, 14);
    update<uint8_t>(0x010c, 0x04, 0);            // every packet is a USB transfer of its own

    update<uint32_t>(0x08f8, 0x03c00000, 0);
    update<uint32_t>(0x08b4, 0x80, 0x80);
    update<uint32_t>(0x095c, 0x80000fff, static_cast<uint32_t>(source << 8 | rate << 5 | 3));
    set<uint32_t>(0x08fc, 0x880);
    update<uint32_t>(0x198c, 7, 7);
    if (source == 4)
    {
        // Antenna A through the narrow receive filter, B through the wide one. The narrow filter
        // delays the signal 175 ns more. With equal filters both antennas are sampled at the same
        // moment, and nothing tells which multiple of the sample rate the FM signal is at.
        update<uint32_t>(0x0c20, 0x80000000, 0x80000000);
        update<uint32_t>(0x0e20, 0x80000000, 0);
        update<uint32_t>(0x0948, 0x30000000, 0);
        update<uint32_t>(0x094c, 0x30000000, 0x10000000);
    }
}

//===================================================================================
//===================================================================================
// Sets the gain of one antenna. A higher index is a lower gain.
void RealtekIqStream::setGain(int antenna, int index)
{
    update<uint32_t>(antenna == 0 ? 0x0c50 : 0x0e50, 0x7f, static_cast<uint32_t>(index));
}

//===================================================================================
//===================================================================================
// Loads the program into the chip, starts it and begins to receive.
void RealtekIqStream::start(const Settings& settings)
{
    cancelTransfers();
    m_banks = 0;
    m_stray_packets = 0;
    m_packet = 0;
    m_transfer_error = 0;

    StreamParameters parameters = {};
    parameters.period_us = settings.period_us;
    parameters.period_fifths = settings.period_fifths;
    parameters.banks = settings.banks;
    parameters.arm = settings.arm;
    for (uint32_t bank = 0; bank < 2; bank++)
    {
        for (uint32_t n = 0; n < kPackets; n++)
        {
            // The USB side sees the packet memory at other addresses than the processor.
            const uint32_t address = n < kLargePackets ? (bank == 0 ? 0x16000 : 0x6000) + n * kPacketSize : 0x1000 + bank * 0x400;
            parameters.requests[bank][n] = (address & 0xffff) | (address >> 16) << 24 | 0x10000;
        }
    }
    loadProgram();
    writeMemory(kParameters, &parameters, sizeof(parameters));
    submitTransfers();

    set<uint16_t>(0x0080, static_cast<uint16_t>((get<uint16_t>(0x0080) & 0x3800) | 0x4078));
    update<uint8_t>(0x001d, 0x01, 0x01);
    update<uint8_t>(0x0003, 0x04, 0x04);
    // The program can hang at its first register access until the host reads a register of the
    // same block.
    for (int n = 0; n < 20; n++)
    {
        get<uint32_t>(0x07c0);
    }
}

//===================================================================================
//===================================================================================
// Ends the program and waits until no USB transfer is left.
void RealtekIqStream::stop()
{
    // The program ends by itself after a whole bank. Halting the processor in the middle of a
    // packet could leave half of it in the chip's USB buffer.
    StreamParameters parameters = {};
    writeMemory(kParameters + offsetof(StreamParameters, banks), &parameters.banks, sizeof(parameters.banks));
    for (int n = 0; parameters.alive != kProgramEnded; n++)
    {
        if (n == 100)
        {
            throw std::runtime_error("IQ stream: the program in the adapter does not end");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        readMemory(kParameters + offsetof(StreamParameters, alive), &parameters.alive, sizeof(parameters.alive));
    }
    haltProcessor();
    cancelTransfers();
}

//===================================================================================
//===================================================================================
// Throws the error that ended the stream, if one did.
void RealtekIqStream::check() const
{
    const int error = m_transfer_error;
    if (error != 0)
    {
        throw std::runtime_error(std::string("IQ stream: ") + libusb_error_name(error));
    }
}

//===================================================================================
//===================================================================================
// Hands all bulk transfers to libusb.
void RealtekIqStream::submitTransfers()
{
#if defined(_WIN32) && LIBUSB_API_VERSION >= 0x0100010B
    // Without this Windows leaves gaps between the transfers and 5 MS/s do not fit into USB 2.
    checkUsb(libusb_endpoint_set_raw_io(m_handle, kEndpoint, 1), 0, "raw transfer mode");
#endif
    for (int n = 0; n < kTransfers; n++)
    {
        libusb_transfer* transfer = libusb_alloc_transfer(0);
        if (transfer == nullptr)
        {
            throw std::runtime_error("IQ stream: no memory for the transfers");
        }
        m_transfers.push_back(transfer);
        libusb_fill_bulk_transfer(transfer, m_handle, kEndpoint, &m_buffers[static_cast<size_t>(n) * kTransferSize], kTransferSize,
                                  [](libusb_transfer* done) { onTransfer(done); }, this, 0);
        m_active++;
        const int result = libusb_submit_transfer(transfer);
        if (result != 0)
        {
            m_active--;
            checkUsb(result, 0, "transfer");
        }
    }
}

//===================================================================================
//===================================================================================
// Ends the transfers. Handles the USB events meanwhile, as the thread that does may have ended.
void RealtekIqStream::cancelTransfers()
{
    m_cancelling = true;
    for (libusb_transfer* transfer : m_transfers)
    {
        libusb_cancel_transfer(transfer);
    }
    while (m_active > 0)
    {
        timeval timeout = {0, 20000};
        libusb_handle_events_timeout_completed(m_context, &timeout, nullptr);
    }
    for (libusb_transfer* transfer : m_transfers)
    {
        libusb_free_transfer(transfer);
    }
    m_transfers.clear();
    m_cancelling = false;
}

//===================================================================================
//===================================================================================
// Called by libusb when a transfer is over. Submits it again.
void RealtekIqStream::onTransfer(libusb_transfer* transfer)
{
    RealtekIqStream& self = *static_cast<RealtekIqStream*>(transfer->user_data);
    int error = 0;
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED)
    {
        self.onPacket(transfer->buffer, transfer->actual_length);
    }
    else if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE)
    {
        error = LIBUSB_ERROR_NO_DEVICE;
    }
    else if (transfer->status != LIBUSB_TRANSFER_CANCELLED)
    {
        error = LIBUSB_ERROR_IO;
    }
    if (error == 0 && !self.m_cancelling)
    {
        error = libusb_submit_transfer(transfer);
        if (error == 0)
        {
            return;
        }
    }
    if (error != 0 && !self.m_cancelling)
    {
        int none = 0;
        self.m_transfer_error.compare_exchange_strong(none, error);
    }
    // The last access to the object: cancelTransfers() may return right after it.
    self.m_active--;
}

//===================================================================================
//===================================================================================
// Puts the packets of a bank together. The packets do not say which one they are, only the last of
// a bank carries its number, so a bank counts when exactly the right number came before its last.
void RealtekIqStream::onPacket(const uint8_t* data, int size)
{
    const uint32_t length = size >= static_cast<int>(kHeaderSize) ? data[0] | (data[1] & 0x3fu) << 8 : 0;
    const bool whole = (length == kPacketSize || length == kLastSize) && (data[11] & 0x10) != 0 && size == static_cast<int>(length + kHeaderSize);
    if (!whole)
    {
        // The first packet of the program is a short one that is there to get lost.
        m_stray_packets++;
        m_packet = size > 1000 ? kLargePackets + 1 : m_packet;
        return;
    }
    const uint32_t number = m_banks;
    const uint8_t* payload = data + kHeaderSize;
    uint8_t* bank = &m_data[static_cast<size_t>(number % m_slots) * kBankSize];
    if (length == kPacketSize)
    {
        if (m_packet == kLargePackets)
        {
            // The last packet of the bank before is missing.
            m_stray_packets++;
            m_packet = 0;
        }
        if (m_packet < kLargePackets)
        {
            std::memcpy(bank + kHeaderSize + static_cast<size_t>(m_packet) * kPacketSize, payload, kPacketSize);
            m_packet++;
        }
        return;
    }
    const bool complete = m_packet == kLargePackets;
    m_packet = 0;
    if (!complete)
    {
        m_stray_packets++;
        return;
    }
    for (size_t n = 0; n < kLargePackets; n++)
    {
        std::memcpy(bank + n * kPacketSize, payload + kReportSize + n * kHeaderSize, kHeaderSize);
    }
    std::memcpy(bank + kBankSize - kTailSize, payload + kReportSize + kKeptSize, kTailSize);
    std::memcpy(&m_reports[number % m_slots], payload, sizeof(Report));
    m_arrivals[number % m_slots] = std::chrono::steady_clock::now();
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_banks = number + 1;
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Waits until more banks than this number have arrived, or a short time has passed.
void RealtekIqStream::waitForMore(uint32_t banks)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_more.wait_for(lock, std::chrono::milliseconds(100), [this, banks] { return m_banks > banks; });
}
