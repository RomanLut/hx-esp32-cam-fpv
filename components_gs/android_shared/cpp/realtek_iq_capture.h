#pragma once

#include <cstdint>
#include <vector>

#include "gs_spectrum_dsp.h"

struct libusb_context;
struct libusb_device_handle;

//===================================================================================
//===================================================================================
// Takes snapshots of the baseband samples of an RTL8822B (RTL8812BU, RTL8822BU).
//
// The chip has a logic analyzer that records its receiver's samples into 128 KB of its packet
// memory: 16384 samples, 0.8 ms at 20 MS/s. They are read back over USB, which takes about
// a hundred times longer than recording them, so this gives snapshots, not a stream.
// Packets are still received meanwhile. Every method throws std::runtime_error when the
// adapter does not answer. Use it on the thread that tunes the radio.
class RealtekIqCapture
{
public:
    // Samples per second of a capture.
    enum class Rate
    {
        Mhz40 = 1,
        Mhz20 = 2,
    };

    static constexpr int kCapacity = 16384;

    RealtekIqCapture(libusb_context* context, libusb_device_handle* handle) : m_context(context), m_handle(handle) {}

    // Sets the logic analyzer up. Needed again after every full channel or bandwidth change,
    // which resets it.
    void arm(Rate rate);

    // Initial gain of both receiver paths, 0x1c (most sensitive) to 0x7f, about 1 dB per step.
    void setGain(uint8_t gain_index);

    // Fills the packet memory with samples, which takes under a millisecond. Returns false
    // when the chip did not finish.
    bool record();
    // The chip's microsecond clock at the start of the last record(); wraps every 71 minutes.
    uint32_t recordTimeUs() const { return m_time_us; }
    // Time between the two reads of the clock around the start: twice the largest error.
    uint32_t recordTimeSpanUs() const { return m_time_span_us; }

    // Reads all samples, oldest first.
    void readAll(std::vector<gs::spectrum::IqSample>& samples);
    // Reads `count` pieces of kPiece samples spread evenly over the recorded time.
    void readPieces(int count, std::vector<gs::spectrum::IqSample>& samples);
    static constexpr int kPiece = 256;

    // Gives the packet memory back to the chip.
    void release();

private:
    uint32_t read32(uint16_t reg);
    void write32(uint16_t reg, uint32_t value);
    void write16(uint16_t reg, uint16_t value);
    void write8(uint16_t reg, uint8_t value);
    // Writes a register between two reads of the clock.
    void writeBetweenClocks(uint16_t reg, uint32_t value, uint32_t& before, uint32_t& after);
    void update32(uint16_t reg, uint32_t mask, uint32_t value);
    // Appends the samples at a byte offset in the ring.
    void readRing(uint32_t offset, uint32_t bytes, std::vector<gs::spectrum::IqSample>& samples);

    libusb_context* m_context;
    libusb_device_handle* m_handle;
    uint32_t m_control = 0;
    uint32_t m_time_us = 0;
    uint32_t m_time_span_us = 0;
    // Valid part of the ring in bytes; the start may lie anywhere in it.
    uint32_t m_start = 0;
    uint32_t m_length = 0;
    std::vector<uint8_t> m_buffer;
};
