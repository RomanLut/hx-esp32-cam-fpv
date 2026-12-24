#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Fake USB Wi-Fi adapters for the mode switch tests: libusb and Devourer's radio factory
// without hardware. Only what the transports call exists; every misuse that would hang or
// crash a real adapter is recorded as a violation instead.
namespace fakeusb
{

//===================================================================================
//===================================================================================
// What happened since reset().
struct Counters
{
    int radios_created = 0;
    int radios_destroyed = 0;
    int frames_delivered = 0;
    int channel_changes = 0;
    int control_transfers = 0;
};

// Forgets the violations, counters and unplugged adapters of the previous test.
void reset();
Counters counters();
// Radios and libusb contexts that exist now. 0 of both once every adapter is stopped.
int liveRadios();
int liveContexts();
// Misuse in the order it happened, for example a register write after libusb_exit().
std::vector<std::string> violations();
// How long the bring-up of a radio takes, as in Devourer's blocking Init(); 0 after reset().
void setBringUpTime(int milliseconds);
// Chip of the radios from now on, an RTL8812A after reset(). The samples of the others can be
// captured. They are all zero except on the channel of setNoiseSource().
enum class Chip
{
    Rtl8812A,
    Rtl8822B,
    Rtl8822E,
};
void setChip(Chip chip);
// Channel on which the captured samples are noise, 0 = none and after reset().
void setNoiseSource(int channel);
// Gives the samples of a recording made on a channel, in the format of the logic analyzer. Without a
// source they are zero, or noise as above. Antenna B is only recorded when the analyzer is set to both.
using RecordingSource = std::function<void(int channel, uint64_t* samples, size_t count)>;
void setRecordingSource(RecordingSource source);
// Gain of antenna A (0) or B (1) on an RTL8822B: 1 dB less per step.
int gainIndex(int antenna);
// Where the bulk transfers of the sample stream get their data. Called for each while the chip's
// program runs, by turns on the threads that handle USB events, with the channel number and the
// buffer; returns the size. Without a source the transfers wait until they are cancelled.
using BulkSource = std::function<int(int channel, uint8_t* buffer, int size)>;
void setBulkSource(BulkSource source);
// Times that the chip's program was started and ended.
int programStarts();
int programEnds();
// The adapter behind fd disappears: its register I/O throws from now on, as Devourer's
// does, and its RX loop ends with an exception.
void unplug(int fd);

}
