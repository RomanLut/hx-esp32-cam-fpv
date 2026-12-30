#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "realtek_iq_chip.h"

struct libusb_context;
struct libusb_device_handle;
struct libusb_transfer;

//===================================================================================
//===================================================================================
// Streams the baseband samples of an RTL8822B (RTL8812BU, RTL8822BU) or an RTL8822E (RTL8812EU,
// RTL8822EU) without gaps, 5 MS/s from both antennas over USB 2. Over USB 3, which only the RTL8822B has, also 10 MS/s: a
// bank is sent in 0.29 of the 0.82 ms that it lasts. See realtek_usb_speed.h.
//
// The chip's logic analyzer records into 128 KB of its packet memory. A program of our own
// (realtek_stream.S), loaded into the RAM of the chip's processor in place of the vendor
// firmware, sends each half while the other one is recorded. So no packets can be received or sent
// meanwhile, and the driver has to bring the chip up again before it is used for Wi-Fi. The driver must
// not read from the USB endpoint of the packets beside the stream: for the RTL8822E that needs
// tuning.j3_runtime_thread = false.
//
// Both chips can also take recordings at set times, faster than USB could follow all the time, and send packets at
// others in between: startSchedule(). And they can record four pieces in each frame of a radio link, more than
// startSchedule() has time to send: startPieces(). Each piece owns a separate buffer so a decoder can keep it.
//
// Use it on the thread that tunes the radio. Every method that talks to the chip throws
// std::runtime_error when it does not answer. The samples arrive on whichever thread handles the
// events of the USB context; one has to do that all the time.
class RealtekIqStream
{
public:
    // The samples come in banks. 8 bytes each: antenna A in bits 0-23, B in 24-47, I and Q of 12 bits.
    // Antenna B is about 175 ns later in the signal than A, with both chips.
    static constexpr uint32_t kBankSamples = 8192;
    static constexpr uint32_t kBankSize = kBankSamples * 8;

    // What the chip's program sends with every bank. Times on the chip's microsecond clock.
    struct Report
    {
        // Counts the banks from the start, also those lost on the way.
        uint32_t sequence;
        // Start of the sending after the end of the recording.
        int32_t late_us;
        uint32_t due_us;
        uint32_t last_packet_us;
    };

    struct Settings
    {
        // Time to record a bank: whole microseconds and fifths.
        uint32_t period_us = 1638;
        uint32_t period_fifths = 2;
        uint32_t banks = 0x7fffffff;
        // RTL8822B: a bank whose sending would start later than this after its end is left out, as the
        // analyzer would overtake it.
        uint32_t latest_us = 1500;
        // Value that starts the logic analyzer.
        uint32_t arm = 0xcb;
        // The bytes as the chip sends them, for tests. The RTL8822E has another format.
        bool raw = false;

        // For the samples that prepareRadio() was given this rate for.
        // USB 3 pauses for 1 to 4 ms now and then, on a PC every 5 to 15 s and not because of its power saving. With 10 MS/s
        // the analyzer then records over a bank that is being sent, also over the headers in it, and up to four banks are lost.
        static Settings forRate(int rate)
        {
            const uint32_t fifths = (kBankSamples / 16) << rate;  // at 80 MS/s a sample is 1/16 of a fifth
            Settings settings;
            settings.period_us = fifths / 5;
            settings.period_fifths = fifths % 5;
            settings.latest_us = settings.period_us - 138;
            return settings;
        }
    };

    // Recordings at set times, with another program (realtek_schedule.S). Each is two banks long, and with both chips in
    // the format of the RTL8822E. All times are in fifths of a microsecond.
    struct Schedule
    {
        // From each recording to the next one, then again from the first one on.
        std::array<uint32_t, 4> intervals;
        // How long a recording takes.
        uint32_t length;
        // Packets that the driver sends leave the adapter only from `gate_first` after the start of the first
        // recording on, for `gate_open`, and then again after each `gate_period`.
        uint32_t gate_first;
        uint32_t gate_open;
        uint32_t gate_period;
    };
    // Four pieces in each frame, each one bank long, with a third program (realtek_pieces.S) and in the format of the
    // chip itself. All times are in fifths of a microsecond.
    struct Pieces
    {
        // From each frame to the next one, then again from the first one on.
        std::array<uint32_t, 4> intervals;
        // End of the first piece, start of the second one, its end, and so on, after the start of the frame. The first
        // piece starts with the frame. A piece is recorded over the one before the last, which has to be sent by then.
        std::array<uint32_t, 7> events;
        // As in Schedule, after the start of the first frame.
        uint32_t gate_first;
        uint32_t gate_open;
        uint32_t gate_period;
    };
    // What these two programs send with each bank. The time is of the chip's clock, and overflows.
    struct ScheduleReport
    {
        // Twice the number of the recording, plus one for the second half. Those that USB left no time for count too.
        // With startPieces(): four times the number of the frame plus that of the piece, and in the upper 8 bits how late
        // a piece ended or started at most.
        uint32_t half;
        // Of the recording or the frame.
        uint32_t start;
        // The value of steer() that this recording was the first to follow, or a later one. With startPieces() of an RTL8822E only
        // the tag is from that, and the rest is what Used has.
        uint32_t steering;
        // When this was sent.
        uint32_t sent;

        // How an RTL8822E recorded a piece.
        struct Used
        {
            int antenna;
            // Of both antennas.
            std::array<int, 2> gains;
        };
        Used used() const
        {
            return {static_cast<int>(steering >> 16 & 1), {static_cast<int>(steering & 0x7f), static_cast<int>(steering >> 8 & 0x7f)}};
        }
    };

    // Keeps the newest `slots` banks. For startSchedule() and startPieces() there may be only one such object after each
    // start of the chip by the driver.
    RealtekIqStream(libusb_context* context, libusb_device_handle* handle, RealtekIqChip chip, uint32_t slots);
    // Ends the transfers, but does not touch the chip.
    ~RealtekIqStream();
    RealtekIqStream(const RealtekIqStream&) = delete;
    RealtekIqStream& operator=(const RealtekIqStream&) = delete;

    // Whether the chip's program writes over this byte of a bank in the packet memory. It saves the bytes
    // before that and sends them too.
    bool isOverwritten(uint32_t byte) const;

    // Fixes the gain, keeps packets away from USB and selects the samples. Needed before each
    // start(), as tuning resets the logic analyzer. `rate` divides 80 MS/s by its power of two;
    // source 4 are both antennas, 0 only the first; the RTL8822E then gives that one twice.
    // With 20 MS/s or more from both antennas, a channel of 40 MHz comes through whole.
    // Source 11 are the converters, in front of all filters, with two samples 6.25 ns apart in each word. The RTL8822B gives
    // both antennas with 8 bits each for I and Q, the RTL8822E one antenna with 10 bits, see useConverter().
    void prepareRadio(int gain_index, int rate = 4, int source = 4);
    // Gain of antenna A (0) or B (1): 1 dB less per step. After prepareRadio(). With pieces of an RTL8822E it counts from the
    // next frame on, and so does useConverter().
    void setGain(int antenna, int index);
    // RTL8822E only, also while it streams: false gives antenna A in the place of B too, 175 ns later in the
    // signal like B, and with the gain of A.
    void useAntennaB(bool use);
    // With source 4 and rate 4, also while it streams: pairs of the converters, as with source 11, or normal samples again. It
    // changes from one sample to the next, and none is lost. What a pair shows is later in the signal than a normal sample,
    // see gs_analog_pairs.h.
    // The RTL8822E records antenna A only. Its pairs come in the format of the RTL8822B, with antenna A in the place of B too.
    void usePairs(bool use);
    // RTL8822E only, with source 11, also while it streams: the antenna (0 or 1) whose converters are recorded.
    void useConverter(int antenna);

    // Loads the program and starts it. The banks count from 0 again.
    void start(const Settings& settings);
    // The same with a schedule. Afterwards the driver can send packets, but it receives none.
    void startSchedule(const Schedule& schedule);
    // The same with pieces.
    void startPieces(const Pieces& pieces);
    // Moves the recordings after the next one, or the frames, by a time in fifths of a microsecond of 23 bits at most. `tag`, 1 to 255,
    // must differ from the one before; ScheduleReport::steering has it in its upper byte. The first value is kNoSteering.
    void steer(uint8_t tag, int32_t by);
    static constexpr uint32_t kNoSteering = 0x01000000;
    // Lets the program end after the bank it is at, and takes in what it has sent. Also after an error of the
    // transfers: a program that is left alone goes on sending until the chip is started again.
    void stop();
    // For the thread that handles the USB events, after each time: when the last packet of a bank has just come,
    // sleeps through the first packets of the next one. Nobody waits for those, only for the last, and there
    // are 3000 packets in a second. The RTL8822B does so only with pieces.
    static void restBetweenBanks();
    // Throws if the USB transfers broke off (adapter unplugged).
    void check() const;

    // Banks received since the start.
    uint32_t banks() const { return m_banks; }
    // Waits until there are more banks than given, but not longer than 100 ms.
    void waitForMore(uint32_t banks);
    // Valid until the slot is reused or takePiece() takes the samples. Non-piece banks are contiguous.
    const uint8_t* bank(uint32_t number) const
    {
        return m_piece_banks.empty() ? &m_data[static_cast<size_t>(number % m_slots) * kBankSize]
                                     : reinterpret_cast<const uint8_t*>(m_piece_banks[number % m_slots].data());
    }
    // After startPieces(), exchange a completed bank for a spare buffer once. False if USB has caught up.
    bool takePiece(uint32_t number, std::vector<uint64_t>& spare);
    const Report& report(uint32_t number) const { return m_reports[number % m_slots]; }
    ScheduleReport scheduleReport(uint32_t number) const;
    // With pieces of an RTL8822E: some words of the antenna that is not recorded, from between the second piece and the third one,
    // with which they come. Missing when USB was late.
    static constexpr size_t kProbeWords = 16;
    const std::optional<std::array<uint64_t, kProbeWords>>& probe(uint32_t number) const { return m_probes[number % m_slots]; }
    std::chrono::steady_clock::time_point arrival(uint32_t number) const { return m_arrivals[number % m_slots]; }
    // Packets that did not fit into a bank.
    uint32_t strayPackets() const { return m_stray_packets; }
    // RTL8822B: samples that the chip lost because USB was too slow, and that were replaced.
    uint32_t repairedSamples() const { return m_repaired; }

    // Registers and packet memory of the chip.
    template <typename T>
    T get(uint16_t reg)
    {
        T value = 0;
        read(reg, &value, sizeof(value));
        return value;
    }
    template <typename T>
    void set(uint16_t reg, T value)
    {
        write(reg, &value, sizeof(value));
    }
    template <typename T>
    void update(uint16_t reg, T mask, T value)
    {
        set<T>(reg, static_cast<T>((get<T>(reg) & ~mask) | value));
    }
    void writeMemory(uint32_t address, const void* data, uint32_t size);
    void readMemory(uint32_t address, void* data, uint32_t size);

private:
    enum class Program
    {
        Stream,
        Schedule,
        Pieces,
    };
    // What differs between the chips and the programs.
    struct Layout;
    static const Layout& layoutOf(RealtekIqChip chip, Program program);

    static void onTransfer(libusb_transfer* transfer);
    void onPacket(const uint8_t* data, int size);
    void put(uint8_t* bank, uint32_t usb_offset, const uint8_t* bytes, uint32_t size);
    void chooseWords();
    bool convertBank(uint64_t* bank);
    void repairBank(uint32_t number);

    void read(uint16_t reg, void* data, int size);
    void write(uint16_t reg, const void* data, int size);
    // Lets the chip copy between its memories.
    void copyInChip(uint32_t source, uint32_t target, uint32_t size);
    void prepareStart();
    void dividePacketMemory();
    void prepareSending();
    void startSending(const void* parameters, uint32_t size);
    void loadProgram();
    void runProgram();
    void takeRadioFromBluetooth();
    void haltProcessor();
    void submitTransfers();
    void cancelTransfers();

    libusb_context* m_context;
    libusb_device_handle* m_handle;
    const RealtekIqChip m_chip;
    // Of the program that was started last.
    const Layout* m_layout;
    const uint32_t m_slots;

    std::vector<uint8_t> m_data;
    std::vector<std::vector<uint64_t>> m_piece_banks;
    // The slot the consumer has just emptied, protected by m_mutex.
    std::optional<uint32_t> m_spare_slot;
    std::vector<Report> m_reports;
    std::vector<std::optional<std::array<uint64_t, kProbeWords>>> m_probes;
    std::vector<std::chrono::steady_clock::time_point> m_arrivals;
    std::vector<uint8_t> m_buffers;
    std::vector<libusb_transfer*> m_transfers;
    std::atomic<int> m_active = {0};
    std::atomic<bool> m_cancelling = {false};
    // Held while a transfer is submitted again, and to set m_cancelling.
    std::mutex m_submit_mutex;
    // Held for each access to a register, and for both writes of one: the second may use what the first has left.
    std::mutex m_register_mutex;
    // What the registers with the gain hold, since prepareRadio(). The RTL8822E has one for both antennas.
    std::array<uint32_t, 2> m_gain_registers = {};
    // What the register with the input and the rate of the logic analyzer holds, since prepareRadio().
    uint32_t m_source_register = 0;
    // First error of a transfer, 0 = none.
    std::atomic<int> m_transfer_error = {0};

    std::mutex m_mutex;
    std::condition_variable m_more;
    std::atomic<uint32_t> m_banks = {0};
    std::atomic<uint32_t> m_stray_packets = {0};
    // Large packets of the current bank so far; more than a bank has: wait for its end.
    int m_packet = 0;
    // Whether the samples get the format of the other chip. From that of the RTL8822E it also takes the last sample of
    // antenna B of the bank before and of the one being received.
    enum class Convert
    {
        No,
        From8822B,
        From8822E,
    };
    Convert m_convert = Convert::No;
    uint64_t m_last_b = 0;
    uint64_t m_next_b = 0;
    // What the bank being received has from an RTL8822E. After each change of the input the banks may have both kinds for a
    // while: they are first put together in m_raw then.
    enum class Words
    {
        Normal,
        Pairs,
        Any,
    };
    Words m_words = Words::Normal;
    std::vector<uint64_t> m_raw;
    // Banks since the last change with nothing but the kind that is wanted.
    uint32_t m_settled = 0;
    uint32_t m_seen_changes = 0;
    // Counted before the input changes.
    std::atomic<uint32_t> m_changes = {0};
    std::atomic<bool> m_pairs_wanted = {false};
    bool m_repair = false;
    // The one that was started last.
    Program m_program = Program::Stream;
    bool m_divided = false;
    int32_t m_period_us = 0;
    // Time to record a bank, and when the last packet of the latest one was there if nothing delayed it.
    std::chrono::nanoseconds m_period = {};
    std::chrono::steady_clock::time_point m_due = {};
    std::atomic<uint32_t> m_repaired = {0};
};
