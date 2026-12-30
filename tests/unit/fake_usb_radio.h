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
    int packets_sent = 0;
};

// Forgets the violations, counters and unplugged adapters of the previous test.
void reset();
Counters counters();
// What the last SetTxPower() set on the adapter behind fd, -1 = nothing since reset().
int txPower(int fd);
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
Chip chip();
// A sample as the RTL8822E gives it, from antenna A of one and B of another in the format of the RTL8822B.
uint64_t rtl8822eSample(uint64_t a, uint64_t b);
// A pair of the converters as the RTL8822E gives it, from antenna A of one in the format of the RTL8822B.
uint64_t rtl8822ePair(uint64_t pair);
// Channel on which the captured samples are noise, 0 = none and after reset().
void setNoiseSource(int channel);
// Gives the samples of a recording made on a channel, in the format of the logic analyzer. Without a
// source they are zero, or noise as above. Antenna B is only recorded when the analyzer is set to both.
// The format is that of the RTL8822B; for the RTL8822E it is changed to its own.
using RecordingSource = std::function<void(int channel, uint64_t* samples, size_t count)>;
void setRecordingSource(RecordingSource source);
// Gain of antenna A (0) or B (1): 1 dB less per step.
int gainIndex(int antenna);
// What the RTL8822E records as the second half of its samples.
int debugPort();
constexpr int kPortAntennaA = 0x880;
constexpr int kPortAntennaB = 0xa80;
// Input and gains after each write of one of them, RTL8822E only.
struct ReceiverState
{
    int port;
    std::array<int, 2> gain_index;
};
std::vector<ReceiverState> receiverStates();
// Lets the next write of a gain fail once, with the adapter still there.
void failNextGainWrite();
// Where the bulk transfers of the sample stream get their data. Called for each while the chip's
// program runs, by turns on the threads that handle USB events, with the channel number and the
// buffer; returns the size. Without a source the transfers wait until they are cancelled.
using BulkSource = std::function<int(int channel, uint8_t* buffer, int size)>;
void setBulkSource(BulkSource source);
// How long it takes to submit a bulk transfer. A cancel meanwhile does not find it.
void setBulkSubmitTime(int ms);
// Times that the chip's program was started and ended.
int programStarts();
int programEnds();
// Whether the program was started and packets could leave the adapter then. On the RTL8822B, Bluetooth has the radio
// after each stop of the processor, until Wi-Fi gets it back.
bool programCanSend();
// What the program was started with: a number of its parameter block, by its distance from the start in bytes. And the
// register that steers it, see realtek_schedule.S.
uint32_t programParameter(uint32_t offset);
uint32_t steering();
// RTL8822E: the gains and the input that the program with the pieces is to take from the next frame on.
struct WantedReceiver
{
    std::array<int, 2> gain_index;
    int antenna;
};
WantedReceiver wantedReceiver();
// Whether the adapters are in a USB 3 port, not after reset(). The RTL8822B starts with USB 2 there too; when it is told to
// change, it disappears like an unplugged one, and the next one that is opened is connected with USB 3.
// With `changed` they have done that already, as after a mode that uses USB 3: they stay with it until they lose their power.
void setUsb3Port(bool usb3, bool changed = false);
bool isUsb3();
// Rate of the logic analyzer of the RTL8822B: 80 MS/s are divided by its power of two.
int analyzerRate();
// What it records: 4 are normal samples of both antennas, 11 pairs of the converters. RTL8822E: 0 and 16.
int analyzerSource();
// The adapter behind fd disappears: its register I/O throws from now on, as Devourer's
// does, and its RX loop ends with an exception.
void unplug(int fd);
// The RX loops of all adapters return, as Devourer's do when no transfer can be submitted.
void endReceiveLoops();

}
