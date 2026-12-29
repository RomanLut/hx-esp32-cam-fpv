#pragma once

#include <array>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

// The beacon of Avatar goggles, which a video transmitter (VTX) needs in every frame to send its picture, and a WiFi
// packet that contains it. The adapters cannot send any signal, only WiFi packets. But the content of a packet decides
// its signal, and the beacon is so slow (4.7 MHz wide) that a packet of 40 MHz can follow it with 25 of its carriers.
namespace gs::avatar
{

// The beacon's centre lies so far above the channel that the goggles show, in Hz.
constexpr double kBeaconAboveChannelHz = 2.5e6;
constexpr double kBeaconSampleRate = 5.6e6;
constexpr size_t kBeaconSamples = 5247;
constexpr size_t kBeaconMessageBytes = 36;
// A packet without its 4 bytes of checksum, which the adapter adds.
constexpr size_t kBeaconPacketBytes = 17813;

using BeaconMessage = std::array<uint8_t, kBeaconMessageBytes>;

//===================================================================================
//===================================================================================
// What a beacon tells the VTX.
struct BeaconContent
{
    int channel_mhz = 0;
    uint32_t goggles = 0;
    // 0xffffffff: any that is bound to the goggles.
    uint32_t vtx = 0xffffffff;
    // Counts the frames.
    int number = 0;
    // So many beacons were sent before since the goggles count the VTX as connected; negative: they search for it.
    int connected_for = -1;
    // Which modulation the VTX shall use. When all blocks are recorded, it follows at once and without a break in the
    // picture: 4 gives 6 bits per carrier and 23.5 Mbit/s, 3 gives 4 and 15.7, 2 gives 2 and 7.9.
    int modulation = 4;
    // A piece of a message for the VTX, up to 10 bytes. Only when connected.
    std::vector<uint8_t> command;
};

BeaconMessage makeBeaconMessage(const BeaconContent& content);

// The 576 coded bits of a message, as the signal carries them.
std::array<uint8_t, 576> codeBeacon(const BeaconMessage& message);

// The message of received bits, corrected: positive is 0, negative is 1, and the size tells how sure that is. With a strong
// disturbance it can rarely be a wrong one, for example with another digit in an ID.
std::optional<BeaconMessage> decodeBeacon(std::array<float, 576> values);

// Goggles with firmware 39 or later send twice as much while they are connected: a second message, whose meaning is not
// known, after the one that all others send alone. Each coded bit is then on two carriers instead of four. The VTX
// understands both forms, with that firmware too.
enum class BeaconForm
{
    kOneMessage,
    kTwoMessages
};

// The signal itself, kBeaconSamples around 0 Hz with a mean power of 1: some samples to start with, then nine OFDM
// symbols of 512 samples, each with a prefix. The first three are the same in all beacons. With two messages it is only for
// tests: where some of the bits belong is not known, and the second message is the first one again.
std::vector<std::complex<double>> makeBeaconWave(const BeaconMessage& message, BeaconForm form = BeaconForm::kOneMessage);
constexpr size_t kBeaconLead = 63;
constexpr size_t kBeaconFft = 512;
constexpr size_t kBeaconPrefix = 64;
constexpr size_t kBeaconSymbols = 9;
// Carriers -216 to -1 and 1 to 216.
constexpr size_t kBeaconCarriers = 432;

//===================================================================================
//===================================================================================
// What a carrier of the symbols 2 to 8 has: always the same sign, or that of a coded bit. Each symbol is also turned by
// 90 degrees against the one before.
struct BeaconCarrier
{
    bool fixed = false;
    // The sign, or whether the bit is inverted.
    bool minus = false;
    size_t bit = 0;
};
constexpr size_t kFirstBeaconCarriers = 2;
BeaconCarrier beaconCarrier(size_t symbol, size_t carrier);

//===================================================================================
//===================================================================================
// Which coded bit of its message a carrier has in a beacon with two messages. The sign is that of beaconCarrier().
struct SharedBeaconCarrier
{
    bool second_message = false;
    size_t bit = 0;
    // It is not known whether it is this bit or the next one.
    bool or_next = false;
};
// For the carriers of the symbols 3 to 8 that are not fixed.
SharedBeaconCarrier sharedBeaconCarrier(size_t symbol, size_t carrier);

//===================================================================================
//===================================================================================
// Makes the packets. They are for HT40, MCS 7, short guard interval, no LDPC, and the scrambler has to start with
// kScramblerStart. The constructor does the work that is the same for all packets; make() may be called by several
// threads at once.
class BeaconPacketMaker
{
public:
    // So the RTL8812BU and the RTL8812EU start their scrambler when nothing else is asked for.
    static constexpr int kScramblerStart = 71;

    // Centre of the beacon against the centre of the packet. The carriers of the beacon must not touch the packet's
    // pilots (3.4, 7.8 and 16.6 MHz to each side) nor its centre, so about 10 to 14 MHz are possible.
    explicit BeaconPacketMaker(double offset_hz);
    ~BeaconPacketMaker();

    std::vector<uint8_t> make(const BeaconMessage& message) const;

private:
    struct Plan;
    std::unique_ptr<const Plan> m_plan;
};

} // namespace gs::avatar
