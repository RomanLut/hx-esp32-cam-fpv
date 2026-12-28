#include "realtek_iq_capture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <stdexcept>
#include <string>

#include <libusb.h>

namespace
{

// Realtek's register access: vendor request 5 with the register address as its value.
constexpr uint8_t kRegisterRequest = 5;
constexpr unsigned kTransferTimeoutMs = 500;

constexpr uint16_t kRegPacketMemoryPage = 0x0140;
constexpr uint16_t kRegPacketMemoryDebug = 0x0106;
// Not used by the chip: see RealtekIqCapture::write().
constexpr uint16_t kRegSpare = 0x01f4;
constexpr uint16_t kRegClock = 0x0560;
constexpr uint16_t kRegAnalyzer = 0x07c0;
constexpr uint16_t kPacketMemoryWindow = 0x8000;

constexpr uint32_t kWindowSize = 0x1000;
// The analyzer writes to this part of the packet memory.
constexpr uint32_t kRingAddress = 0x20000;
constexpr uint32_t kRingSize = 0x20000;
constexpr uint32_t kSampleSize = 8;
// Longest control transfer that every USB host accepts at once.
constexpr uint32_t kMaxTransfer = 4096;
// With USB 3 the RTL8822B only answers reads that fit into one packet of 512 bytes and are shorter than it: all
// reads of 512 bytes failed at once and all longer ones timed out, while those of 504 bytes, whole samples, were
// right. With USB 2, where a packet has 64 bytes, it sends as many packets as it is asked for.
constexpr uint32_t kMaxTransferUsb3 = 504;

// Recording goes on this long after the trigger, in units of 8 and 4 us: a bit longer than
// the ring lasts, so that it is always full.
constexpr uint32_t kRecordUnits = 113;

//===================================================================================
//===================================================================================
// Throws unless a USB call returned what it should.
void check(int result, int expected, const char* what)
{
    if (result != expected)
    {
        throw std::runtime_error(std::string("IQ capture: ") + what + " failed, " +
                                 (result < 0 ? libusb_error_name(result) : "short transfer"));
    }
}

//===================================================================================
//===================================================================================
// Sign-extends a 12 bit value at a position of the sample word.
int16_t signed12(uint64_t word, int shift)
{
    const int value = static_cast<int>(word >> shift) & 0xfff;
    return static_cast<int16_t>((value ^ 0x800) - 0x800);
}

//===================================================================================
//===================================================================================
// Register transfers queued together: the USB host runs them one right after the other.
class TransferQueue
{
public:
    explicit TransferQueue(libusb_device_handle* handle) : m_handle(handle) {}

    ~TransferQueue()
    {
        for (Entry& entry : m_entries)
        {
            libusb_free_transfer(entry.transfer);
        }
    }

    // Adds a transfer of 4 bytes.
    void add(uint8_t request_type, uint16_t reg, uint32_t value)
    {
        Entry& entry = m_entries[m_count++];
        entry.transfer = libusb_alloc_transfer(0);
        check(entry.transfer != nullptr ? 0 : LIBUSB_ERROR_NO_MEM, 0, "transfer");
        libusb_fill_control_setup(entry.data.data(), request_type, kRegisterRequest, reg, 0, 4);
        std::memcpy(entry.data.data() + LIBUSB_CONTROL_SETUP_SIZE, &value, 4);
        libusb_fill_control_transfer(entry.transfer, m_handle, entry.data.data(), &onDone, this, kTransferTimeoutMs);
    }

    // Runs the transfers and waits for all of them, also after a failure: the USB host still
    // uses their memory.
    void run(libusb_context* context)
    {
        m_pending = static_cast<int>(m_count);
        int result = 0;
        for (size_t n = 0; n < m_count; n++)
        {
            result = libusb_submit_transfer(m_entries[n].transfer);
            if (result != 0)
            {
                finished(static_cast<int>(m_count - n));
                break;
            }
        }
        // The event thread of the adapter may end at any time, so this handles events too, as
        // libusb's own blocking calls do.
        while (!m_done.load(std::memory_order_acquire))
        {
            timeval timeout = {};
            timeout.tv_usec = 100000;
            libusb_handle_events_timeout_completed(context, &timeout, &m_completed);
        }
        check(result, 0, "submit");
        check(m_failed ? LIBUSB_ERROR_IO : 0, 0, "queued transfer");
    }

    uint32_t value(size_t index) const
    {
        uint32_t result = 0;
        std::memcpy(&result, m_entries[index].data.data() + LIBUSB_CONTROL_SETUP_SIZE, 4);
        return result;
    }

private:
    struct Entry
    {
        libusb_transfer* transfer = nullptr;
        std::array<uint8_t, LIBUSB_CONTROL_SETUP_SIZE + 4> data = {};
    };

    static void LIBUSB_CALL onDone(libusb_transfer* transfer)
    {
        TransferQueue& queue = *static_cast<TransferQueue*>(transfer->user_data);
        if (transfer->status != LIBUSB_TRANSFER_COMPLETED || transfer->actual_length != 4)
        {
            queue.m_failed = true;
        }
        queue.finished(1);
    }

    void finished(int count)
    {
        if (m_pending.fetch_sub(count) == count)
        {
            m_completed = 1;
            // Last access: run() may return and the queue be gone right after it.
            m_done.store(true, std::memory_order_release);
        }
    }

    libusb_device_handle* m_handle;
    std::array<Entry, 4> m_entries;
    size_t m_count = 0;
    std::atomic<int> m_pending = {0};
    std::atomic<bool> m_failed = {false};
    // An int as libusb wants it, which reads it under its event lock. This thread may not read
    // it outside of that lock and uses m_done instead.
    int m_completed = 0;
    std::atomic<bool> m_done = {false};
};

} // namespace

//===================================================================================
//===================================================================================
// Takes an opened adapter. Its USB speed does not change while it is open.
RealtekIqCapture::RealtekIqCapture(libusb_context* context, libusb_device_handle* handle)
    : m_context(context),
      m_handle(handle),
      m_usb3(libusb_get_device_speed(libusb_get_device(handle)) >= LIBUSB_SPEED_SUPER)
{
}

//===================================================================================
//===================================================================================
// Reads a register.
uint32_t RealtekIqCapture::read32(uint16_t reg)
{
    uint8_t data[4] = {};
    check(libusb_control_transfer(m_handle, 0xC0, kRegisterRequest, reg, 0, data, 4, kTransferTimeoutMs), 4, "read");
    uint32_t value = 0;
    std::memcpy(&value, data, 4);
    return value;
}

//===================================================================================
//===================================================================================
// Writes 1, 2 or 4 bytes of a register.
//
// While the RTL8822B sends received packets over USB 3, it may do a write before its data has come. It then stores what
// the register access before left in its buffer, without an error: 79 of 10875 writes beside an ESP32 camera. So the
// value goes to a spare register first, as in RealtekIqStream::write().
void RealtekIqCapture::write(uint16_t reg, const void* data, uint16_t size)
{
    const auto send = [&](uint16_t to)
    {
        uint8_t bytes[4] = {};
        std::memcpy(bytes, data, size);
        check(libusb_control_transfer(m_handle, 0x40, kRegisterRequest, to, 0, bytes, size, kTransferTimeoutMs), size, "write");
    };
    if (m_usb3)
    {
        send(kRegSpare);
    }
    send(reg);
}

//===================================================================================
//===================================================================================
// Writes a register.
void RealtekIqCapture::write32(uint16_t reg, uint32_t value)
{
    write(reg, &value, sizeof(value));
}

//===================================================================================
//===================================================================================
// Writes half a register.
void RealtekIqCapture::write16(uint16_t reg, uint16_t value)
{
    write(reg, &value, sizeof(value));
}

//===================================================================================
//===================================================================================
// Writes a byte of a register.
void RealtekIqCapture::write8(uint16_t reg, uint8_t value)
{
    write(reg, &value, sizeof(value));
}

//===================================================================================
//===================================================================================
// Changes the masked bits of a register.
void RealtekIqCapture::update32(uint16_t reg, uint32_t mask, uint32_t value)
{
    write32(reg, (read32(reg) & ~mask) | value);
}

//===================================================================================
//===================================================================================
// With three separate calls the thread is sometimes interrupted between them for several
// milliseconds, dozens of TV lines, and the time of the write is lost. The write to the spare register, see
// write(), has to follow the first clock: it is that value which would be written otherwise.
void RealtekIqCapture::writeBetweenClocks(uint16_t reg, uint32_t value, uint32_t& before, uint32_t& after)
{
    TransferQueue queue(m_handle);
    queue.add(0xC0, kRegClock, 0);
    if (m_usb3)
    {
        queue.add(0x40, kRegSpare, value);
    }
    queue.add(0x40, reg, value);
    queue.add(0xC0, kRegClock, 0);
    queue.run(m_context);
    before = queue.value(0);
    after = queue.value(m_usb3 ? 3 : 2);
}

//===================================================================================
//===================================================================================
// Selects the receiver's samples as the analyzer's input and their rate. The RTL8822E always
// records both antennas.
void RealtekIqCapture::arm(Rate rate)
{
    const uint32_t unit = rate == Rate::Mhz20 ? 3 : 2;
    m_control = kRecordUnits << 8;
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        update32(0x1eb4, 1u << 23, 1u << 23);
        update32(0x1ce4, 0xfc03e7ff, static_cast<uint32_t>(rate) << 8);
        update32(0x1ce8, 0x060f83e0, 0);
        write32(0x1cf0, 0);
        update32(0x1c3c, 0x000fff00, 0xa80u << 8);  // antenna B; 0x880 would be A once more
        update32(0x1cf4, 1u << 23, 1u << 23);
        // Bit 30 would double the memory used and take it from the received packets.
        update32(0x07cc, (1u << 30) | (7u << 16), unit << 16);
        return;
    }
    update32(0x08f8, 0x03c00000, 0);
    update32(0x08b4, 1u << 7, 1u << 7);
    update32(0x095c, 0x80000fe0, static_cast<uint32_t>(rate) << 5);
    write32(0x08fc, 0x880);
    update32(0x198c, 7, 7);
    update32(0x07cc, 7u << 18, unit << 18);
}

//===================================================================================
//===================================================================================
// Input 4 of the RTL8822B's analyzer has the samples of antenna B behind those of antenna A. The RTL8822E
// always records both.
void RealtekIqCapture::armBoth(Rate rate)
{
    arm(rate);
    if (m_chip == RealtekIqChip::Rtl8822B)
    {
        update32(0x095c, 0xf00, 4u << 8);
    }
}

//===================================================================================
//===================================================================================
// Writes the initial gain index of both receiver paths, about 1 dB per step, a higher number is
// a lower gain. The same registers the driver sets it with. Valid for the next recording.
//
// RTL8812EU cards have a strong preamplifier: with the RTL8812BU's 0x20 an analog transmitter
// in the same room drove the converter to its limits and lifted the noise beside it by 15 dB.
// At 0x30 the noise of the receiver is still 12 dB above that of the converter, so weak
// signals are not lost.
void RealtekIqCapture::setGain(Gain gain)
{
    setGainIndex(gainIndex(gain));
}

//===================================================================================
//===================================================================================
// Place of the two gains in the chip's table.
int RealtekIqCapture::gainIndex(Gain gain) const
{
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        return gain == Gain::Normal ? 0x30 : 0x48;
    }
    return gain == Gain::Normal ? 0x20 : 0x40;
}

//===================================================================================
//===================================================================================
// Sets the same gain for both antennas.
void RealtekIqCapture::setGainIndex(int index)
{
    const uint32_t value = static_cast<uint32_t>(index) & 0x7f;
    if (m_chip == RealtekIqChip::Rtl8822E)
    {
        update32(0x1d70, 0x7f7f, value << 8 | value);
        return;
    }
    update32(0x0c50, 0x7f, value);
    update32(0x0e50, 0x7f, value);
}

//===================================================================================
//===================================================================================
// Triggers the analyzer by hand and waits for its end.
bool RealtekIqCapture::record()
{
    write32(kRegAnalyzer, m_control);
    write32(kRegAnalyzer, m_control | 0x01);
    write32(kRegAnalyzer, m_control | 0xc9);
    write32(kRegAnalyzer, m_control | 0xcb);
    uint32_t before = 0;
    uint32_t after = 0;
    writeBetweenClocks(kRegAnalyzer, m_control | 0xeb, before, after);
    m_time_span_us = after - before;
    m_time_us = before + m_time_span_us / 2;

    // Every read takes at least one USB microframe, so this ends long after the recording.
    constexpr int kPolls = 200;
    uint32_t state = read32(kRegAnalyzer);
    for (int n = 0; (state & 2) != 0; n++)
    {
        if (n == kPolls)
        {
            return false;
        }
        state = read32(kRegAnalyzer);
    }
    // The end is given as an address in the packet memory, in samples.
    const uint32_t finish = ((state & 0x7fff0000) >> 16) * kSampleSize;
    if ((state >> 31) != 0)
    {
        // The ring went round: the oldest sample follows the newest.
        m_start = (finish + 2 * kSampleSize - kRingAddress) % kRingSize;
        m_length = kRingSize;
    }
    else
    {
        m_start = 0;
        m_length = finish > kRingAddress ? std::min(finish - kRingAddress, kRingSize) : 0;
    }
    write8(kRegPacketMemoryDebug, 0x69);
    return m_length != 0;
}

//===================================================================================
//===================================================================================
// Appends samples from the ring. Offset and size are multiples of a sample.
void RealtekIqCapture::readRing(uint32_t offset, uint32_t bytes, std::vector<gs::spectrum::IqSample>& samples, std::vector<gs::spectrum::IqSample>* samples_b)
{
    // On the RTL8822E antenna B starts at bit 32 with Q first: read like antenna A, its spectrum is
    // mirrored.
    const int shift_i = m_chip == RealtekIqChip::Rtl8822E ? 44 : 24;
    const int shift_q = m_chip == RealtekIqChip::Rtl8822E ? 32 : 36;
    const uint32_t longest = m_usb3 ? kMaxTransferUsb3 : kMaxTransfer;
    uint32_t page = ~0u;
    while (bytes > 0)
    {
        const uint32_t address = kRingAddress + offset % kRingSize;
        if (address / kWindowSize != page)
        {
            page = address / kWindowSize;
            write16(kRegPacketMemoryPage, static_cast<uint16_t>(0x780 + page));
        }
        const uint32_t in_window = address % kWindowSize;
        const uint32_t size = std::min({bytes, kWindowSize - in_window, longest});
        m_buffer.resize(size);
        check(libusb_control_transfer(m_handle,
                                      0xC0,
                                      kRegisterRequest,
                                      static_cast<uint16_t>(kPacketMemoryWindow + in_window),
                                      0,
                                      m_buffer.data(),
                                      static_cast<uint16_t>(size),
                                      kTransferTimeoutMs),
              static_cast<int>(size),
              "memory read");
        for (uint32_t n = 0; n < size; n += kSampleSize)
        {
            uint64_t word = 0;
            std::memcpy(&word, m_buffer.data() + n, kSampleSize);
            samples.push_back({signed12(word, 0), signed12(word, 12)});
            if (samples_b != nullptr)
            {
                samples_b->push_back({signed12(word, shift_i), signed12(word, shift_q)});
            }
        }
        offset += size;
        bytes -= size;
    }
}

//===================================================================================
//===================================================================================
// Reads the whole recording.
void RealtekIqCapture::readWhole(std::vector<gs::spectrum::IqSample>& samples, std::vector<gs::spectrum::IqSample>* samples_b)
{
    samples.clear();
    samples.reserve(m_length / kSampleSize);
    if (samples_b != nullptr)
    {
        samples_b->clear();
        samples_b->reserve(m_length / kSampleSize);
    }
    readRing(m_start, m_length, samples, samples_b);
}

void RealtekIqCapture::readAll(std::vector<gs::spectrum::IqSample>& samples)
{
    readWhole(samples, nullptr);
}

void RealtekIqCapture::readAll(BothAntennas& samples)
{
    readWhole(samples[0], &samples[1]);
}

//===================================================================================
//===================================================================================
// Packets come in bursts: pieces spread over the recording catch more of them than the same
// amount of samples in a row, for the same time on USB.
void RealtekIqCapture::readSpread(int count, std::vector<gs::spectrum::IqSample>& samples, std::vector<gs::spectrum::IqSample>* samples_b)
{
    constexpr uint32_t kPieceBytes = kPiece * kSampleSize;
    const uint32_t step = m_length / kSampleSize / static_cast<uint32_t>(count) * kSampleSize;
    samples.clear();
    if (samples_b != nullptr)
    {
        samples_b->clear();
    }
    for (int n = 0; n < count; n++)
    {
        const uint32_t offset = step * static_cast<uint32_t>(n);
        if (offset + kPieceBytes > m_length)
        {
            return;
        }
        // Moved to a multiple of the piece in memory, so that no piece spans two windows,
        // which would cost another transfer. The step back at the start would leave the
        // recorded part.
        uint32_t place = (m_start + offset + kPieceBytes - 1) / kPieceBytes * kPieceBytes;
        if (place + kPieceBytes > m_start + m_length)
        {
            place = m_start + offset;
        }
        readRing(place, kPieceBytes, samples, samples_b);
    }
}

void RealtekIqCapture::readPieces(int count, std::vector<gs::spectrum::IqSample>& samples)
{
    readSpread(count, samples, nullptr);
}

void RealtekIqCapture::readPieces(int count, BothAntennas& samples)
{
    readSpread(count, samples[0], &samples[1]);
}

//===================================================================================
//===================================================================================
// Stops the analyzer.
void RealtekIqCapture::release()
{
    write32(kRegAnalyzer, 0);
}
