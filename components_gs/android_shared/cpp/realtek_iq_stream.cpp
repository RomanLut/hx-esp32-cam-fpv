#include "realtek_iq_stream.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <thread>

#include <libusb.h>

#include "hal8822b_fw.h"
#include "hal8822e_fw.h"
#include "realtek_iq_format.h"
#include "realtek_iq_repair.h"

namespace
{

constexpr uint8_t kProgram8822b[] = {
#include "realtek_stream_8822b.inc"
};
constexpr uint8_t kProgram8822e[] = {
#include "realtek_stream_8822e.inc"
};
constexpr uint8_t kScheduleProgram8822b[] = {
#include "realtek_schedule_8822b.inc"
};
constexpr uint8_t kScheduleProgram8822e[] = {
#include "realtek_schedule_8822e.inc"
};
constexpr uint8_t kPiecesProgram8822b[] = {
#include "realtek_pieces_8822b.inc"
};
constexpr uint8_t kPiecesProgram8822e[] = {
#include "realtek_pieces_8822e.inc"
};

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
// Samples in a large packet, without those that the RTL8822B has in place of the header.
constexpr uint32_t kPacketSize = 16352;
constexpr int kPackets = 5;
constexpr int kLargePackets = kPackets - 1;
constexpr uint32_t kReportSize = 16;
// The two banks as the USB side sees them.
constexpr std::array<uint32_t, 2> kUsbBanks = {0x16000, 0x6000};
// With the RTL8822B, realtek_pieces.S sends so many bytes of the second piece not with its last large packet, but from a
// copy in the last packet, which is at this address then.
constexpr uint32_t kCopied = 5760;
constexpr uint32_t kUsbCopy = 0x32000;
// With the RTL8822E, the last packet of the third piece ends with so many bytes of the other antenna.
constexpr uint32_t kProbeSize = RealtekIqStream::kProbeWords * 8;

constexpr uint8_t kEndpoint = 0x84;
constexpr int kTransferSize = 16384;
// 80 ms, so that a thread that is late does not stop the chip from sending.
constexpr int kTransfers = 256;

constexpr uint32_t kProgramEnded = 0xd04e;

// Steers the program with the schedule, see realtek_schedule.S. The vendor's firmware uses it, which does not run then.
constexpr uint16_t kSteeringRegister = 0x01f0;
// The next one of the same kind. Nobody reads it.
constexpr uint16_t kSpareRegister = 0x01f4;
// RTL8822E: the program with the pieces takes the values for the gain and the input of the logic analyzer from here at each
// frame. The vendor's firmware uses these two as well.
constexpr uint16_t kWantedGainRegister = 0x01f8;
constexpr uint16_t kWantedInputRegister = 0x01fc;
constexpr uint16_t kGainRegister8822e = 0x1d70;
constexpr uint16_t kInputRegister8822e = 0x1ce4;
constexpr uint16_t kInputRegister8822b = 0x095c;
// Holds packets back that are to be sent, while bit 4 is set.
constexpr uint16_t kSendingRegister = 0x0522;
constexpr uint8_t kSendingClosed = 0x10;
//===================================================================================
//===================================================================================
// While this bit is not set, the logic analyzer is paused. When it is set again, it goes on at the next word.
struct RunBit
{
    uint16_t address;
    uint32_t bit;
};
constexpr RunBit kRun8822b = {0x0808, 1u << 29};
// The one that lets the samples out. Unlike that of the RTL8822B it leaves the receiver alone.
constexpr RunBit kRun8822e = {0x1cf4, 1u << 23};

// Banks that the USB thread may be late, and more: 105 ms, while the transfers hold 80 ms.
constexpr uint32_t kSettledBanks = 64;

// Until when the thread that handled the last packet of a bank has nothing to do.
thread_local std::chrono::steady_clock::time_point t_rest_until = {};
// After the last packet of a piece. The next piece needs at least 1.64 ms for its way over USB 2, so its last packet is not
// handled later. Measured on the Oculus Go: 284 instead of 474 MHz for the thread.
constexpr std::chrono::microseconds kPieceRest(1400);

// The parameter block of realtek_stream.S.
struct StreamParameters
{
    uint32_t period_us;
    uint32_t period_fifths;
    uint32_t banks;
    uint32_t arm;
    uint32_t alive;
    uint32_t latest_us;
    uint32_t reserved[2];
    uint32_t requests[2][kPackets];
};

// The parameter block of realtek_schedule.S.
struct ScheduleParameters
{
    uint32_t arm;
    uint32_t first;
    uint32_t intervals[4];
    uint32_t half;
    uint32_t stop;
    uint32_t gate_first;
    uint32_t gate_open;
    uint32_t gate_shut;
    uint32_t requests[2][kPackets];
};

// The parameter block of realtek_pieces.S.
struct PieceParameters
{
    uint32_t arm;
    uint32_t first;
    uint32_t intervals[4];
    // When, and the value for the register of RunBit.
    uint32_t events[7][2];
    uint32_t gate_first;
    uint32_t gate_open;
    uint32_t gate_shut;
    uint32_t requests[4][kPackets];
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

//===================================================================================
//===================================================================================
// What makes the chip send the packet at an address of its USB side.
uint32_t requestFor(uint32_t usb_address)
{
    return (usb_address & 0xffff) | (usb_address >> 16) << 24 | 0x10000;
}

} // namespace

//===================================================================================
//===================================================================================
// What one of the programs was assembled with for a chip, and where the chip has its program and data.
struct RealtekIqStream::Layout
{
    // The byte of a bank that the USB side sees first. Behind the last byte of the bank it goes on with
    // byte 0.
    uint32_t usb_start;
    // The packet that is sent first, counted from there. The one with byte 0 of the bank must go first: the
    // analyzer refills the bank from byte 0 on.
    int first_packet;

    const uint8_t* program;
    size_t program_size;
    // The vendor's firmware. The start of its code sets the stack up and runs into whatever follows.
    const uint8_t* firmware;
    uint32_t startup_size;
    // Where the processor has its code, as the copy engine sees it.
    uint32_t code_address;
    // The copy engine can read the code back.
    bool code_readable;

    // Distance of the large packets, and the bytes at the start of each that the program overwrites and sends
    // with the last packet.
    uint32_t pitch;
    uint32_t kept;
    // In some banks the last large packet is shorter by this, and the last packet longer.
    uint32_t copied;

    // The requests that make the chip send the packets of both banks.
    void fillRequests(uint32_t (&requests)[2][kPackets]) const;

    // Samples behind the last large packet.
    uint32_t tail() const { return kBankSize - (kLargePackets - 1) * pitch - kHeaderSize - kPacketSize; }
    uint32_t lastSize() const { return kReportSize + kLargePackets * kept + tail(); }
    // Distance of the n-th packet sent from the start of the bank on the USB side.
    uint32_t usbOffset(int n) const { return static_cast<uint32_t>((first_packet + n) % kLargePackets) * pitch; }
    // The byte of the bank at a distance on the USB side.
    uint32_t place(uint32_t usb_offset) const { return (usb_start + usb_offset) % kBankSize; }
};

//===================================================================================
//===================================================================================
// The same addresses on the USB side give another part of the bank on the RTL8822E: its USB side has the
// first 0x6000 bytes of a bank behind the rest.
const RealtekIqStream::Layout& RealtekIqStream::layoutOf(RealtekIqChip chip, Program program)
{
    static const Layout s_8822b = {0, 0, kProgram8822b, sizeof(kProgram8822b), array_mp_8822b_fw_nic, 0x230, 0, true, kHeaderSize + kPacketSize, 4, 0};
    static const Layout s_8822e = {0x6000, 2, kProgram8822e, sizeof(kProgram8822e), array_mp_8822e_fw_nic, 0x3c, 0x30000, false, kPacketSize, kHeaderSize, 0};
    static const Layout s_schedule_8822b = {0, 0, kScheduleProgram8822b, sizeof(kScheduleProgram8822b), array_mp_8822b_fw_nic, 0x230, 0, true, kPacketSize, kHeaderSize, 0};
    static const Layout s_schedule_8822e = {0x6000, 2, kScheduleProgram8822e, sizeof(kScheduleProgram8822e), array_mp_8822e_fw_nic, 0x3c, 0x30000, false, kPacketSize, kHeaderSize, 0};
    static const Layout s_pieces_8822b = {0, 0, kPiecesProgram8822b, sizeof(kPiecesProgram8822b), array_mp_8822b_fw_nic, 0x230, 0, true, kPacketSize, kHeaderSize, kCopied};
    static const Layout s_pieces_8822e = {0x6000, 2, kPiecesProgram8822e, sizeof(kPiecesProgram8822e), array_mp_8822e_fw_nic, 0x3c, 0x30000, false, kPacketSize, kHeaderSize, 0};
    if (chip == RealtekIqChip::Rtl8822E)
    {
        return program == Program::Stream ? s_8822e : program == Program::Schedule ? s_schedule_8822e : s_pieces_8822e;
    }
    return program == Program::Stream ? s_8822b : program == Program::Schedule ? s_schedule_8822b : s_pieces_8822b;
}

//===================================================================================
//===================================================================================
void RealtekIqStream::Layout::fillRequests(uint32_t (&requests)[2][kPackets]) const
{
    for (uint32_t bank = 0; bank < 2; bank++)
    {
        for (int n = 0; n < kLargePackets; n++)
        {
            requests[bank][n] = requestFor(kUsbBanks[bank] + usbOffset(n));
        }
        requests[bank][kLargePackets] = requestFor(0x1000 + bank * 0x400);
    }
}

//===================================================================================
//===================================================================================
// Reserve the USB buffers. The layout of the sample banks depends on the program selected at start.
RealtekIqStream::RealtekIqStream(libusb_context* context, libusb_device_handle* handle, RealtekIqChip chip, uint32_t slots)
    : m_context(context), m_handle(handle), m_chip(chip), m_layout(&layoutOf(chip, Program::Stream)), m_slots(slots), m_reports(slots), m_probes(slots), m_arrivals(slots),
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
// Tells the places of the USB headers.
bool RealtekIqStream::isOverwritten(uint32_t byte) const
{
    const uint32_t usb_offset = (byte + kBankSize - m_layout->usb_start) % kBankSize;
    return usb_offset < kLargePackets * m_layout->pitch && usb_offset % m_layout->pitch < m_layout->kept;
}

//===================================================================================
//===================================================================================
// Reads registers of the chip; throws when the adapter does not answer.
void RealtekIqStream::read(uint16_t reg, void* data, int size)
{
    const std::lock_guard<std::mutex> lock(m_register_mutex);
    checkUsb(libusb_control_transfer(m_handle, 0xC0, kRegisterRequest, reg, 0, static_cast<uint8_t*>(data), static_cast<uint16_t>(size), kTransferTimeoutMs), size,
             "register read");
}

//===================================================================================
//===================================================================================
// Writes registers of the chip; throws when the adapter does not answer.
//
// While the chip sends samples it may do a write before its data has come, and without an error it takes what is left in
// its buffer of the register access before. With USB 3 that was every fifth write at 10 MS/s and every tenth at 5 MS/s:
// all those in the 170 us that a bank is sent in. A lost gain is corrected some time later, but the end of the program
// was asked for only once, and it then went on. So the value goes to a spare register first: what is left in the buffer
// is the right value then, too.
void RealtekIqStream::write(uint16_t reg, const void* data, int size)
{
    const std::lock_guard<std::mutex> lock(m_register_mutex);
    const auto send = [&](uint16_t to)
    {
        checkUsb(libusb_control_transfer(m_handle, 0x40, kRegisterRequest, to, 0, static_cast<uint8_t*>(const_cast<void*>(data)), static_cast<uint16_t>(size),
                                         kTransferTimeoutMs),
                 size, "register write");
    };
    // Nothing longer is written while the transfers run.
    if (!m_transfers.empty() && size <= static_cast<int>(sizeof(uint32_t)))
    {
        send(kSpareRegister);
    }
    send(reg);
}

//===================================================================================
//===================================================================================
// Writes the packet memory through a window of 4 KB among the registers.
void RealtekIqStream::writeMemory(uint32_t address, const void* data, uint32_t size)
{
    // An RTL8822E that got 256 bytes at a time did not answer any more until it lost its power.
    const uint32_t longest = m_chip == RealtekIqChip::Rtl8822E ? 4 : 256;
    set<uint8_t>(0x0106, 0x69);
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    while (size > 0)
    {
        const uint32_t offset = address & 0xfff;
        const uint32_t part = std::min({size, longest, 0x1000 - offset});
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
// Loads the vendor's start-up code and a program of ours, and compares them in the chip.
void RealtekIqStream::loadProgram()
{
    uint32_t dmem_size = 0;
    std::memcpy(&dmem_size, m_layout->firmware + 0x24, 4);
    const uint8_t* startup = m_layout->firmware + kFirmwareHeaderSize + dmem_size + kFirmwareSectionTrailer;
    std::vector<uint8_t> image(startup, startup + m_layout->startup_size);
    image.insert(image.end(), m_layout->program, m_layout->program + m_layout->program_size);
    image.resize((image.size() + 7) / 8 * 8);
    const uint32_t size = static_cast<uint32_t>(image.size());

    haltProcessor();
    update<uint8_t>(0x1082, 0x01, 0);
    if (m_chip == RealtekIqChip::Rtl8822B)
    {
        update<uint8_t>(0x0009, 0x40, 0);
    }
    update<uint8_t>(0x1082, 0x01, 0x01);
    if (m_chip == RealtekIqChip::Rtl8822B)
    {
        update<uint8_t>(0x0009, 0x40, 0x40);
    }
    update<uint32_t>(0x1080, 0x10100, 0x10100);
    set<uint16_t>(0x0080, static_cast<uint16_t>((get<uint16_t>(0x0080) & 0x3800) | 1));

    writeMemory(kStaging, image.data(), size);
    copyInChip(kProcessorView + kStaging, m_layout->code_address, size);
    std::vector<uint8_t> loaded(size);
    // The RTL8822E gives something else when its code is read: only the way to the packet memory is
    // compared there.
    if (m_layout->code_readable)
    {
        copyInChip(m_layout->code_address, kProcessorView + kReadback, size);
    }
    readMemory(m_layout->code_readable ? kReadback : kStaging, loaded.data(), size);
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
    const bool is_8822e = m_chip == RealtekIqChip::Rtl8822E;
    // Until the next start nothing else sets the gain.
    m_program = Program::Stream;
    m_pairs_wanted = is_8822e && source == 11;
    set<uint32_t>(0x07c0, 0);
    if (is_8822e)
    {
        update<uint32_t>(0x1d58, 0xff8, 0xff8);  // no packet detection: it would change the gain
        update<uint32_t>(0x1a14, 0x300, 0x300);  // also not of 802.11b
    }
    else
    {
        update<uint32_t>(0x0838, 0x2, 0x2);      // the same
        update<uint32_t>(0x0808, 1u << 28, 0);   // 802.11b receiver off: it stops the samples
    }
    m_gain_registers = is_8822e ? std::array<uint32_t, 2>{get<uint32_t>(kGainRegister8822e), 0} : std::array<uint32_t, 2>{get<uint32_t>(0x0c50), get<uint32_t>(0x0e50)};
    setGain(0, gain_index);
    setGain(1, gain_index);

    update<uint16_t>(0x0100, 0x8a, 0x8a);        // the packet receiver must run, or the samples freeze
    update<uint32_t>(0x0608, 0x8ffff, 0x80000);  // but passes no packets
    set<uint16_t>(0x06a0, 0);
    set<uint16_t>(0x06a2, 0);
    set<uint16_t>(0x06a4, 0);
    set<uint8_t>(0x0290, 14);
    update<uint8_t>(0x010c, 0x04, 0);            // every packet is a USB transfer of its own

    if (is_8822e)
    {
        // Antenna A comes 375 ns later than the debug port, a sample and 175 ns: no need for different
        // filters.
        update<uint32_t>(0x1eb4, 1u << 23, 1u << 23);
        m_source_register = (get<uint32_t>(kInputRegister8822e) & ~0xfc03e7ffu) | 3u << 13 | static_cast<uint32_t>(rate) << 8;
        set<uint32_t>(kInputRegister8822e, m_source_register);
        update<uint32_t>(0x1ce8, 0x060f83e0, 0);
        set<uint32_t>(0x1cf0, 0);
        useAntennaB(source == 4);
        if (source == 11)
        {
            useConverter(0);
        }
        update<uint32_t>(0x1cf4, 1u << 23, 1u << 23);
        update<uint32_t>(0x07cc, 1u << 30, 0);   // or it records into the memory of the program's packets too
        return;
    }
    update<uint32_t>(0x08f8, 0x03c00000, 0);
    update<uint32_t>(0x08b4, 0x80, 0x80);
    m_source_register = (get<uint32_t>(kInputRegister8822b) & ~0x80000fffu) | static_cast<uint32_t>(source << 8 | rate << 5 | 3);
    set<uint32_t>(kInputRegister8822b, m_source_register);
    set<uint32_t>(0x08fc, 0x880);
    update<uint32_t>(0x198c, 7, 7);
    if (source == 4 && rate <= 2)
    {
        // Both through the wide filter of a 40 MHz channel. The narrow one would cut a signal off that is beside the
        // centre.
        update<uint32_t>(0x0c20, 0x80000000, 0);
        update<uint32_t>(0x0e20, 0x80000000, 0);
        update<uint32_t>(0x0948, 0x30000000, 0x10000000);
        update<uint32_t>(0x094c, 0x30000000, 0);
    }
    else if (source == 4)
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
// The upper half of a sample is the debug port of the chip.
void RealtekIqStream::useAntennaB(bool use)
{
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        update<uint32_t>(0x1c3c, 0x000fff00, (use ? 0xa80u : 0x880u) << 8);
    }
}

//===================================================================================
//===================================================================================
// Only the input changes. The filters of both antennas stay as they are for the normal samples: the converters come before them.
//
// The words of an RTL8822E are all right at 5 MS/s and at levels up to 440 of 512. At 10 MS/s some were wrong, see useConverter()
// in the Avatar mode.
void RealtekIqStream::usePairs(bool use)
{
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        // First, so that no bank with the new words is taken for one of the old kind.
        m_pairs_wanted = use;
        m_changes++;
        m_source_register = (m_source_register & ~0x3fu) | (use ? 16u : 0u);
        set<uint32_t>(kInputRegister8822e, m_source_register);
    }
    else
    {
        m_source_register = (m_source_register & ~0xf00u) | (use ? 11u : 4u) << 8;
        set<uint32_t>(kInputRegister8822b, m_source_register);
    }
}

//===================================================================================
//===================================================================================
// Inputs 16 and 17 of the logic analyzer are the converters of antenna A and B, 10 bits each for I and Q. There is no input
// with both.
void RealtekIqStream::useConverter(int antenna)
{
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        m_source_register = (m_source_register & ~0x3fu) | (antenna == 0 ? 16u : 17u);
        set<uint32_t>(m_program == Program::Pieces ? kWantedInputRegister : kInputRegister8822e, m_source_register);
    }
}

//===================================================================================
//===================================================================================
// Sets the gain of one antenna. A higher index is a lower gain. Nothing is read: that takes 0.4 ms on a busy Oculus Go, and
// only this changes these registers while the samples come. (realtek_pieces.S writes the same value once more in each frame.)
void RealtekIqStream::setGain(int antenna, int index)
{
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        const int shift = antenna == 0 ? 0 : 8;
        m_gain_registers[0] = (m_gain_registers[0] & ~(0x7fu << shift)) | static_cast<uint32_t>(index) << shift;
        set<uint32_t>(m_program == Program::Pieces ? kWantedGainRegister : kGainRegister8822e, m_gain_registers[0]);
        return;
    }
    uint32_t& value = m_gain_registers[antenna == 0 ? 0 : 1];
    value = (value & ~0x7fu) | static_cast<uint32_t>(index);
    set<uint32_t>(antenna == 0 ? 0x0c50 : 0x0e50, value);
}

//===================================================================================
//===================================================================================
// Forgets what the program before has sent.
void RealtekIqStream::prepareStart()
{
    cancelTransfers();
    m_banks = 0;
    m_stray_packets = 0;
    m_packet = 0;
    m_transfer_error = 0;
    m_convert = Convert::No;
    m_last_b = 0;
    m_words = Words::Normal;
    m_settled = 0;
    m_seen_changes = m_changes;
    m_repair = false;
    m_repaired = 0;
    m_program = Program::Stream;
    m_due = {};
}

//===================================================================================
//===================================================================================
// Lets the chip's processor run the program that was loaded.
void RealtekIqStream::runProgram()
{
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
// RTL8822B: stopping the processor also resets the part of the chip that decides between Wi-Fi and Bluetooth, and then
// Bluetooth has the radio. The adapter goes on taking packets and receives as before, but no packet ever leaves. So
// Wi-Fi gets the radio back here, as the driver does it at its start. The register is behind a window that works only
// while the processor runs.
void RealtekIqStream::takeRadioFromBluetooth()
{
    if (m_chip != RealtekIqChip::Rtl8822B)
    {
        return;
    }
    constexpr uint32_t kWriteGrant = 0xc00f0038;
    constexpr uint32_t kReadGrant = 0x800f0038;
    // Software decides, for the baseband and the RF part: Wi-Fi yes, Bluetooth no.
    constexpr uint32_t kWifiOnly = 0x7700;
    const auto waitForWindow = [this]
    {
        for (int n = 0; (get<uint8_t>(0x1703) & 0x20) == 0; n++)
        {
            if (n == 1000)
            {
                throw std::runtime_error("IQ stream: the adapter does not let Wi-Fi have the radio");
            }
        }
    };
    waitForWindow();
    set<uint32_t>(0x1704, kWifiOnly);
    set<uint32_t>(0x1700, kWriteGrant);
    waitForWindow();
    set<uint32_t>(0x1700, kReadGrant);
    if ((get<uint32_t>(0x1708) & 0xffff) != kWifiOnly)
    {
        throw std::runtime_error("IQ stream: the adapter keeps the radio from Wi-Fi");
    }
}

//===================================================================================
//===================================================================================
// Loads the program into the chip, starts it and begins to receive.
void RealtekIqStream::start(const Settings& settings)
{
    prepareStart();
    m_layout = &layoutOf(m_chip, m_program);
    m_convert = m_chip == RealtekIqChip::Rtl8822E && !settings.raw ? Convert::From8822E : Convert::No;
    m_words = m_pairs_wanted ? Words::Pairs : Words::Normal;
    m_repair = m_chip == RealtekIqChip::Rtl8822B && !settings.raw;
    m_period_us = static_cast<int32_t>(settings.period_us);
    m_period = std::chrono::nanoseconds(settings.period_us * 1000 + settings.period_fifths * 200);

    StreamParameters parameters = {};
    parameters.period_us = settings.period_us;
    parameters.period_fifths = settings.period_fifths;
    parameters.banks = settings.banks;
    parameters.arm = settings.arm;
    parameters.latest_us = settings.latest_us;
    m_layout->fillRequests(parameters.requests);
    loadProgram();
    writeMemory(kParameters, &parameters, sizeof(parameters));
    submitTransfers();
    runProgram();
}

//===================================================================================
//===================================================================================
// The packets to be sent get the first half of the packet memory, as the recordings are in the second one.
//
// Only once after the driver has started the chip: this puts the list of free pages back to its beginning, but the chip
// goes on from the page it was at. With packets sent in between, it counted wrong after the second time and soon took no
// more packets at all (error in register 0x210, more free pages in 0x240 than there are).
void RealtekIqStream::dividePacketMemory()
{
    if (m_divided)
    {
        return;
    }
    // Pages of 128 bytes. The last 16 before the recordings stay free. With the RTL8822B, where any program may be the next
    // one, only the first bank of 64 KB is used: the copy of realtek_pieces.S is in the second. When a packet arrived
    // over USB there while the copy was made or sent, words of both were lost. That is harmless in most places, but after
    // 100 to 600 such packets the chip lost count of its pages (error in register 0x210), or kept a packet forever and sent
    // nothing more. It showed only on the Oculus Go, where the packets arrive late. With one bank: none in 5000.
    // Each of the three queues that are not used here keeps 64 for itself.
    const uint16_t pages = m_chip == RealtekIqChip::Rtl8822B ? 512 : 1008;
    constexpr uint16_t kReserved = 3 * 64 + 1;
    set<uint16_t>(0x0240, static_cast<uint16_t>(pages - kReserved));
    update<uint32_t>(0x022c, 1u << 31, 1u << 31);
    for (const uint16_t reg : {0x0204, 0x0424, 0x0206, 0x0456})
    {
        set<uint16_t>(reg, pages);
    }
    update<uint8_t>(0x0208, 0x01, 0x01);
    for (int n = 0; (get<uint8_t>(0x0208) & 0x01) != 0; n++)
    {
        if (n == 1000)
        {
            throw std::runtime_error("IQ stream: the packet memory cannot be divided");
        }
    }
    m_divided = true;
}

//===================================================================================
//===================================================================================
// Before the program starts that opens the transmitter at set times.
void RealtekIqStream::prepareSending()
{
    set<uint8_t>(kSendingRegister, kSendingClosed);
    dividePacketMemory();
    // A packet leaves as soon as the gate opens, without a random wait.
    for (const uint16_t reg : {0x0500, 0x0504, 0x0508, 0x050c})
    {
        update<uint32_t>(reg, 0xff00, 0);
    }
    // Or the chip keeps free the time around the beacons of an access point, which it takes to come every 102.4 ms:
    // a packet that is due then leaves 1 ms late.
    update<uint8_t>(0x0550, 0x08, 0);
}

//===================================================================================
//===================================================================================
// Loads and starts such a program.
void RealtekIqStream::startSending(const void* parameters, uint32_t size)
{
    loadProgram();
    writeMemory(kParameters, parameters, size);
    set<uint32_t>(kSteeringRegister, kNoSteering);
    submitTransfers();
    runProgram();
    takeRadioFromBluetooth();
}

//===================================================================================
//===================================================================================
void RealtekIqStream::startSchedule(const Schedule& schedule)
{
    prepareStart();
    m_program = Program::Schedule;
    m_layout = &layoutOf(m_chip, m_program);
    m_convert = m_chip == RealtekIqChip::Rtl8822B ? Convert::From8822B : Convert::No;
    prepareSending();

    ScheduleParameters parameters = {};
    parameters.arm = 0xcb;
    parameters.first = 10000;
    std::copy(schedule.intervals.begin(), schedule.intervals.end(), parameters.intervals);
    // The first half is complete after so many fifths of a microsecond, and 2 us later for sure.
    parameters.half = schedule.length / 2 + 10;
    // The program is up to 2 us late with that, and what comes too much lands on the first samples.
    parameters.stop = schedule.length - 10;
    parameters.gate_first = schedule.gate_first;
    parameters.gate_open = schedule.gate_open;
    parameters.gate_shut = schedule.gate_period - schedule.gate_open;
    m_layout->fillRequests(parameters.requests);
    startSending(&parameters, sizeof(parameters));
}

//===================================================================================
//===================================================================================
// The words come as the chip writes them: a conversion would lose two of the four bytes of antenna B.
void RealtekIqStream::startPieces(const Pieces& pieces)
{
    prepareStart();
    m_program = Program::Pieces;
    m_layout = &layoutOf(m_chip, m_program);
    prepareSending();

    PieceParameters parameters = {};
    parameters.arm = 0xcb;
    parameters.first = 10000;
    std::copy(pieces.intervals.begin(), pieces.intervals.end(), parameters.intervals);
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        set<uint32_t>(kWantedGainRegister, m_gain_registers[0]);
        set<uint32_t>(kWantedInputRegister, m_source_register);
    }
    const RunBit& run = m_chip == RealtekIqChip::Rtl8822B ? kRun8822b : kRun8822e;
    const uint32_t running = get<uint32_t>(run.address) | run.bit;
    for (size_t n = 0; n < pieces.events.size(); n++)
    {
        parameters.events[n][0] = pieces.events[n];
        parameters.events[n][1] = n % 2 == 0 ? running & ~run.bit : running;
    }
    parameters.gate_first = pieces.gate_first;
    parameters.gate_open = pieces.gate_open;
    parameters.gate_shut = pieces.gate_period - pieces.gate_open;
    uint32_t requests[2][kPackets];
    m_layout->fillRequests(requests);
    for (int piece = 0; piece < 4; piece++)
    {
        std::copy_n(requests[piece % 2], kPackets, parameters.requests[piece]);
    }
    if (m_layout->copied > 0)
    {
        parameters.requests[1][kLargePackets] = requestFor(kUsbCopy);
    }
    startSending(&parameters, sizeof(parameters));
}

//===================================================================================
//===================================================================================
void RealtekIqStream::steer(uint8_t tag, int32_t by)
{
    set<uint32_t>(kSteeringRegister, static_cast<uint32_t>(tag) << 24 | (static_cast<uint32_t>(by) & 0xffffff));
}

//===================================================================================
//===================================================================================
RealtekIqStream::ScheduleReport RealtekIqStream::scheduleReport(uint32_t number) const
{
    static_assert(sizeof(ScheduleReport) == sizeof(Report));
    ScheduleReport report;
    std::memcpy(&report, &m_reports[number % m_slots], sizeof(report));
    return report;
}

//===================================================================================
//===================================================================================
// Ends the program and waits until no USB transfer is left.
void RealtekIqStream::stop()
{
    if (m_program != Program::Stream)
    {
        set<uint32_t>(kSteeringRegister, 0);
        for (int n = 0; get<uint32_t>(kSteeringRegister) != kProgramEnded; n++)
        {
            if (n == 100)
            {
                haltProcessor();
                set<uint8_t>(kSendingRegister, kSendingClosed);
                throw std::runtime_error("IQ stream: the program in the adapter does not end");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        haltProcessor();
        cancelTransfers();
        return;
    }
    // The program ends by itself after a whole bank. Halting the processor in the middle of a
    // packet could leave half of it in the chip's USB buffer.
    StreamParameters parameters = {};
    writeMemory(kParameters + offsetof(StreamParameters, banks), &parameters.banks, sizeof(parameters.banks));
    for (int n = 0; parameters.alive != kProgramEnded; n++)
    {
        if (n == 100)
        {
            haltProcessor();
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
// Prepare the sample banks and submit the USB transfers. Keep ordinary buffers here. Reading the
// libusb DMA mappings on the Radxa ZERO 3 more than doubled CPU time in the USB event thread.
void RealtekIqStream::submitTransfers()
{
    m_spare_slot.reset();
    if (m_program == Program::Pieces)
    {
        std::vector<uint8_t>().swap(m_data);
        m_piece_banks.resize(m_slots);
        for (auto& piece : m_piece_banks)
        {
            piece.resize(kBankSamples);
        }
    }
    else
    {
        m_piece_banks.clear();
        m_data.resize(static_cast<size_t>(m_slots) * kBankSize);
    }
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
    {
        // libusb does not find a transfer whose callback is just submitting it again. It would stay for good,
        // as the chip sends nothing more: the submitting ends before this, and none starts after it.
        const std::lock_guard<std::mutex> lock(m_submit_mutex);
        m_cancelling = true;
    }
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
    if (error == 0)
    {
        const std::lock_guard<std::mutex> lock(self.m_submit_mutex);
        if (!self.m_cancelling)
        {
            error = libusb_submit_transfer(transfer);
            if (error == 0)
            {
                return;
            }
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
// Puts bytes from the USB side to their place in a bank, and changes their format on the way: they are read from the
// packet only once, which is not in the cache.
void RealtekIqStream::put(uint8_t* bank, uint32_t usb_offset, const uint8_t* bytes, uint32_t size)
{
    const uint32_t to = m_layout->place(usb_offset);
    const uint32_t until_end = std::min(size, kBankSize - to);
    if (m_convert == Convert::No)
    {
        std::memcpy(bank + to, bytes, until_end);
        std::memcpy(bank, bytes + until_end, size - until_end);
        return;
    }
    if (m_convert == Convert::From8822E && m_words == Words::Any)
    {
        uint8_t* raw = reinterpret_cast<uint8_t*>(m_raw.data());
        std::memcpy(raw + to, bytes, until_end);
        std::memcpy(raw, bytes + until_end, size - until_end);
        return;
    }
    const uint64_t* in = reinterpret_cast<const uint64_t*>(bytes);
    uint64_t* out = reinterpret_cast<uint64_t*>(bank);
    const size_t first = until_end / sizeof(uint64_t);
    if (m_convert == Convert::From8822B)
    {
        gs::iq::convert8822b(in, out + to / sizeof(uint64_t), first);
        gs::iq::convert8822b(in + first, out, (size - until_end) / sizeof(uint64_t));
        return;
    }
    if (m_words == Words::Pairs)
    {
        gs::iq::convertPairs8822e(in, out + to / sizeof(uint64_t), first);
        gs::iq::convertPairs8822e(in + first, out, (size - until_end) / sizeof(uint64_t));
        return;
    }
    if (to + until_end == kBankSize)
    {
        // Antenna B of the last sample belongs into the next bank.
        gs::iq::convert8822e(in, out + to / sizeof(uint64_t), first - 1);
        uint64_t& last = out[kBankSamples - 1];
        last = (last & ~gs::iq::kAntennaA) | (in[first - 1] & gs::iq::kAntennaA);
        m_next_b = gs::iq::antennaB8822e(in[first - 1]);
    }
    else
    {
        gs::iq::convert8822e(in, out + to / sizeof(uint64_t), first);
    }
    gs::iq::convert8822e(in + first, out, (size - until_end) / sizeof(uint64_t));
}

//===================================================================================
//===================================================================================
// Before the first packet of a bank of an RTL8822E: what it has. It was recorded before that, so a change of the input that is not
// counted yet cannot be in it.
void RealtekIqStream::chooseWords()
{
    if (const uint32_t changes = m_changes; changes != m_seen_changes)
    {
        m_seen_changes = changes;
        m_settled = 0;
        m_words = Words::Any;
        m_raw.resize(kBankSamples);
    }
    else if (m_words == Words::Any && m_settled >= kSettledBanks)
    {
        m_words = m_pairs_wanted ? Words::Pairs : Words::Normal;
    }
}

//===================================================================================
//===================================================================================
// Changes the format of a whole bank with words of any kind. Returns whether the first one is a normal sample.
bool RealtekIqStream::convertBank(uint64_t* bank)
{
    const gs::iq::PairStretch pairs = gs::iq::pairStretch8822e(m_raw.data(), kBankSamples);
    const bool only_pairs = pairs.to - pairs.from == kBankSamples;
    const bool only_normal = pairs.to == pairs.from;
    m_settled = (m_pairs_wanted ? only_pairs : only_normal) ? m_settled + 1 : 0;
    m_next_b = 0;
    const auto normal = [&](uint32_t from, uint32_t to)
    {
        if (from == to)
        {
            return;
        }
        // Antenna B of the last one belongs to the next sample, which may be in the next bank.
        gs::iq::convert8822e(&m_raw[from], bank + from, to - from - 1);
        bank[to - 1] = (from + 1 < to ? bank[to - 1] & ~gs::iq::kAntennaA : 0) | (m_raw[to - 1] & gs::iq::kAntennaA);
        if (from > 0)
        {
            // The one before is a pair.
            bank[from] = (bank[from] & gs::iq::kAntennaA) | gs::iq::antennaB8822e(m_raw[from]);
        }
        if (to == kBankSamples)
        {
            m_next_b = gs::iq::antennaB8822e(m_raw[to - 1]);
        }
    };
    normal(0, static_cast<uint32_t>(pairs.from));
    gs::iq::convertPairs8822e(&m_raw[pairs.from], bank + pairs.from, pairs.to - pairs.from);
    normal(static_cast<uint32_t>(pairs.to), kBankSamples);
    return pairs.from > 0 || pairs.to == 0;
}

//===================================================================================
//===================================================================================
// Puts the packets of a bank together. The packets do not say which one they are, only the last of
// a bank carries its number, so a bank counts when exactly the right ones came before its last.
void RealtekIqStream::onPacket(const uint8_t* data, int size)
{
    const uint32_t length = size >= static_cast<int>(kHeaderSize) ? data[0] | (data[1] & 0x3fu) << 8 : 0;
    const bool large = length == kPacketSize || length == kPacketSize - m_layout->copied;
    const bool with_probe = m_program == Program::Pieces && m_chip == RealtekIqChip::Rtl8822E && length == m_layout->lastSize() + kProbeSize;
    const bool last = with_probe || length == m_layout->lastSize() || length == m_layout->lastSize() + m_layout->copied;
    const bool whole = (large || last) && size == static_cast<int>(length + kHeaderSize);
    if (!whole)
    {
        // The first packet of the program is a short one that is there to get lost.
        m_stray_packets++;
        m_packet = size > 1000 ? kLargePackets + 1 : m_packet;
        return;
    }
    const uint32_t number = m_banks;
    const uint8_t* payload = data + kHeaderSize;
    uint8_t* bank = m_program == Program::Pieces ? reinterpret_cast<uint8_t*>(m_piece_banks[number % m_slots].data())
                                                 : &m_data[static_cast<size_t>(number % m_slots) * kBankSize];
    if (large)
    {
        if (m_packet == kLargePackets)
        {
            // The last packet of the bank before is missing.
            m_stray_packets++;
            m_packet = 0;
        }
        if (m_packet == 0 && m_convert == Convert::From8822E)
        {
            chooseWords();
        }
        if (m_packet < kLargePackets)
        {
            put(bank, m_layout->usbOffset(m_packet) + m_layout->kept, data + m_layout->kept, kHeaderSize - m_layout->kept + length);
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
    for (int n = 0; n < kLargePackets; n++)
    {
        put(bank, m_layout->usbOffset(n), payload + kReportSize + static_cast<uint32_t>(n) * m_layout->kept, m_layout->kept);
    }
    put(bank, kBankSize - m_layout->tail(), payload + kReportSize + kLargePackets * m_layout->kept, m_layout->tail());
    m_probes[number % m_slots].reset();
    if (with_probe)
    {
        std::memcpy(m_probes[number % m_slots].emplace().data(), payload + m_layout->lastSize(), kProbeSize);
    }
    else if (length > m_layout->lastSize())
    {
        put(bank, kBankSize - m_layout->tail() - m_layout->copied, payload + m_layout->lastSize(), m_layout->copied);
    }
    if (m_convert == Convert::From8822E)
    {
        uint64_t& first = *reinterpret_cast<uint64_t*>(bank);
        bool normal = m_words == Words::Normal;
        if (m_words == Words::Any)
        {
            normal = convertBank(&first);
        }
        if (normal)
        {
            first = (first & gs::iq::kAntennaA) | m_last_b;
        }
        m_last_b = m_words == Words::Pairs ? 0 : m_next_b;
    }
    std::memcpy(&m_reports[number % m_slots], payload, sizeof(Report));
    if (m_repair)
    {
        repairBank(number);
    }
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    m_arrivals[number % m_slots] = now;
    // A bank that was handled late must not make the next one late too. The microsecond is for the clocks, which are
    // not equally fast.
    const uint32_t steps = number > 0 ? m_reports[number % m_slots].sequence - m_reports[(number - 1) % m_slots].sequence : 0;
    const bool follows = steps > 0 && steps < 100 && m_program == Program::Stream;
    m_due = follows ? std::min(now, m_due + steps * (m_period + std::chrono::microseconds(1))) : now;
    // The first one may itself be late, and tells nothing about the next. The RTL8822B is only just fast enough where
    // the USB is slow, and with the rest it was late more often: on a Raspberry Pi 4 1.5 to 3 times as many samples had
    // to be repaired.
    t_rest_until = m_program == Program::Pieces ? now + kPieceRest
                   : follows && !m_repair       ? m_due + m_period * 2 / 3
                                                : std::chrono::steady_clock::time_point{};
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        // The next USB write will invalidate this slot anyway. Reuse the most recently returned
        // buffer while it is still warm instead of cycling through the whole 8 MiB ring on the A55.
        if (m_spare_slot)
        {
            m_piece_banks[(number + 1) % m_slots].swap(m_piece_banks[*m_spare_slot]);
            m_spare_slot.reset();
        }
        m_banks = number + 1;
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// Only the current slot can be written outside m_mutex. Publishing m_banks under that lock also
// prevents the writer from advancing into the slot being exchanged, even if the reader was preempted.
bool RealtekIqStream::takePiece(uint32_t number, std::vector<uint64_t>& spare)
{
    spare.resize(kBankSamples);
    const std::lock_guard<std::mutex> lock(m_mutex);
    const uint32_t age = m_banks - number;
    if (age == 0 || age >= m_slots || m_piece_banks.empty())
    {
        return false;
    }
    spare.swap(m_piece_banks[number % m_slots]);
    m_spare_slot = number % m_slots;
    return true;
}

//===================================================================================
//===================================================================================
// Replaces the samples that a bank has lost because its sending, or that of the one before it in the same half
// of the memory, was not over in time. That is a matter of a few hundred samples.
void RealtekIqStream::repairBank(uint32_t number)
{
    constexpr uint32_t kReach = kBankSamples / 2;
    // The clock is read some microseconds after the last sample was.
    const auto was_late = [this](const Report& report) { return static_cast<int32_t>(report.last_packet_us - report.due_us) > m_period_us - 5; };
    const Report& report = m_reports[number % m_slots];
    const uint64_t* older = nullptr;
    if (number >= 2 && m_slots > 2 && m_reports[(number - 2) % m_slots].sequence + 2 == report.sequence && was_late(m_reports[(number - 2) % m_slots]))
    {
        older = reinterpret_cast<const uint64_t*>(bank(number - 2));
    }
    const bool late = was_late(report);
    if (older != nullptr || late)
    {
        uint64_t* samples = reinterpret_cast<uint64_t*>(&m_data[static_cast<size_t>(number % m_slots) * kBankSize]);
        m_repaired += gs::iq::repairSamples(samples, kBankSamples, older, kReach, late ? kReach : 0);
    }
}

//===================================================================================
//===================================================================================
// Two thirds of a bank: by then most of its packets have come, and there is time left to wake up before the last one.
// Measured on the Oculus Go: the last packets are handled as early as without the rest, with a fifth less work for the
// thread. With 80 % they were later.
void RealtekIqStream::restBetweenBanks()
{
    if (t_rest_until > std::chrono::steady_clock::now())
    {
        std::this_thread::sleep_until(t_rest_until);
    }
    t_rest_until = {};
}

//===================================================================================
//===================================================================================
// Waits until more banks than this number have arrived, or a short time has passed.
void RealtekIqStream::waitForMore(uint32_t banks)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_more.wait_for(lock, std::chrono::milliseconds(100), [this, banks] { return m_banks > banks; });
}
