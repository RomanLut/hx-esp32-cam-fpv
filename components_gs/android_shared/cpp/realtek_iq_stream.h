#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct libusb_context;
struct libusb_device_handle;
struct libusb_transfer;

//===================================================================================
//===================================================================================
// Streams the baseband samples of an RTL8822B (RTL8812BU, RTL8822BU) without gaps, 5 MS/s from both
// antennas, over USB 2.
//
// The chip's logic analyzer records into 128 KB of its packet memory. A program of our own
// (realtek_stream_8822b.S), loaded into the RAM of the chip's processor in place of the vendor
// firmware, sends each half while the other one is recorded. So no packets can be received or sent
// meanwhile, and the driver has to bring the chip up again before it is used for Wi-Fi.
//
// Use it on the thread that tunes the radio. Every method that talks to the chip throws
// std::runtime_error when it does not answer. The samples arrive on whichever thread handles the
// events of the USB context; one has to do that all the time.
class RealtekIqStream
{
public:
    // The samples come in banks. 8 bytes each: antenna A in bits 0-23, B in 24-47, I and Q of 12 bits.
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
        // Value that starts the logic analyzer.
        uint32_t arm = 0xcb;
    };

    // Keeps the newest `slots` banks.
    RealtekIqStream(libusb_context* context, libusb_device_handle* handle, uint32_t slots);
    // Ends the transfers, but does not touch the chip.
    ~RealtekIqStream();
    RealtekIqStream(const RealtekIqStream&) = delete;
    RealtekIqStream& operator=(const RealtekIqStream&) = delete;

    // Fixes the gain, keeps packets away from USB and selects the samples. Needed before each
    // start(), as tuning resets the logic analyzer. `rate` divides 80 MS/s by its power of two;
    // source 4 are both antennas, 0 only the first.
    void prepareRadio(int gain_index, int rate = 4, int source = 4);
    // Gain of antenna A (0) or B (1): 1 dB less per step.
    void setGain(int antenna, int index);

    // Loads the program and starts it. The banks count from 0 again.
    void start(const Settings& settings);
    // Lets the program end after the bank it is at, and takes in what it has sent.
    void stop();
    // Throws if the USB transfers broke off (adapter unplugged).
    void check() const;

    // Banks received since the start.
    uint32_t banks() const { return m_banks; }
    // Waits until there are more banks than given, but not longer than 100 ms.
    void waitForMore(uint32_t banks);
    // Valid for the banks not older than the number of slots.
    const uint8_t* bank(uint32_t number) const { return &m_data[static_cast<size_t>(number % m_slots) * kBankSize]; }
    const Report& report(uint32_t number) const { return m_reports[number % m_slots]; }
    std::chrono::steady_clock::time_point arrival(uint32_t number) const { return m_arrivals[number % m_slots]; }
    // Packets that did not fit into a bank.
    uint32_t strayPackets() const { return m_stray_packets; }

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
    static void onTransfer(libusb_transfer* transfer);
    void onPacket(const uint8_t* data, int size);

    void read(uint16_t reg, void* data, int size);
    void write(uint16_t reg, const void* data, int size);
    // Lets the chip copy between its memories.
    void copyInChip(uint32_t source, uint32_t target, uint32_t size);
    void loadProgram();
    void haltProcessor();
    void submitTransfers();
    void cancelTransfers();

    libusb_context* m_context;
    libusb_device_handle* m_handle;
    const uint32_t m_slots;

    std::vector<uint8_t> m_data;
    std::vector<Report> m_reports;
    std::vector<std::chrono::steady_clock::time_point> m_arrivals;
    std::vector<uint8_t> m_buffers;
    std::vector<libusb_transfer*> m_transfers;
    std::atomic<int> m_active = {0};
    std::atomic<bool> m_cancelling = {false};
    // First error of a transfer, 0 = none.
    std::atomic<int> m_transfer_error = {0};

    std::mutex m_mutex;
    std::condition_variable m_more;
    std::atomic<uint32_t> m_banks = {0};
    std::atomic<uint32_t> m_stray_packets = {0};
    // Large packets of the current bank so far; more than a bank has: wait for its end.
    int m_packet = 0;
};
