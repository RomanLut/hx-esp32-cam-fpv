#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gs::spectrum
{

//===================================================================================
//===================================================================================
// Parts of the spectrum the screen shows one at a time, lowest first.
enum class Band
{
    Ghz24,
    Ghz52,
    Ghz58,
};

//===================================================================================
//===================================================================================
// Name and edges of a band.
struct BandInfo
{
    const char* name;
    float from_mhz;
    float to_mhz;
};

const BandInfo& bandInfo(Band band);

// Bands the GS Wi-Fi band setting (GS_WIFI_BAND_*) allows, lowest first.
std::vector<Band> availableBands(uint8_t wifi_band);
// Band shown when the mode is entered: the first available one of 5.8, 5.2 and 2.4 GHz.
Band defaultBand(uint8_t wifi_band);

//===================================================================================
//===================================================================================
// One row of channel names below the waterfall: Wi-Fi channels or an analog band.
struct ChannelRow
{
    struct Channel
    {
        std::string name;
        float mhz;
    };

    std::string name;
    bool wifi;
    std::vector<Channel> channels;
};

const std::vector<ChannelRow>& channelRows(Band band);

//===================================================================================
//===================================================================================
// What sends a signal, as far as it is known.
enum class SignalKind
{
    // Not looked at closely yet, or too narrow for a video system.
    Unknown,
    // Neither analog video nor packets the adapter can decode, and no known digital system.
    Digital,
    Analog,
    Avatar,
    Dji,
    HdZero,
    Esp32,
    OpenIpc,
    Wifi,
};

const char* signalKindName(SignalKind kind);

//===================================================================================
//===================================================================================
// Whether the video of a signal could be received here, as far as it is known.
enum class Reception
{
    Unknown,
    Weak,
    Good,
};

// Whether a signal with its middle here can be HDZero, which uses R1-R8, E1, F1, F2, F4 and L1-L8.
bool isHdZeroChannel(float mhz);

//===================================================================================
//===================================================================================
// A transmission found in the band.
struct Signal
{
    float mhz = 0.0f;
    // Between the points 12 dB below the highest level; for a known system at least the width
    // it needs.
    float width_mhz = 0.0f;
    // Above the noise.
    float level_db = 0.0f;
    SignalKind kind = SignalKind::Unknown;
    bool pal = false;
    // Only known for Avatar.
    Reception reception = Reception::Unknown;
    // Share of the last passes in which it was on the air. Packets come and go, video
    // transmitters send nearly all the time.
    float presence = 0.0f;
    // Channel it uses, "near A3" when it is off all channels.
    std::string channel;
};

//===================================================================================
//===================================================================================
// Whether a channel can be used beside the signals found.
enum class ChannelState
{
    Free,
    Near,
    Taken,
};

ChannelState channelState(float mhz, bool wifi, const std::vector<Signal>& signals);

// Columns across the band and rows of the waterfall.
constexpr int kColumns = 640;
constexpr int kRows = 96;
constexpr double kHistorySeconds = 60.0;
// Waterfall bytes hold the level above the noise in steps of 0.2 dB.
constexpr float kLevelsPerDb = 5.0f;

//===================================================================================
//===================================================================================
// Measurements of one band: the history of the waterfall and the signals in it. Has no
// radio and no clock.
class SpectrumModel
{
public:
    explicit SpectrumModel(Band band);

    // Adds one pass over the band: kColumns levels in dB above the noise.
    void addSweep(const std::vector<float>& levels, double now);

    // Result of a closer look at a signal. center_mhz is its real middle, if known.
    void identify(float mhz, SignalKind kind, bool pal, std::optional<float> center_mhz, double now, Reception reception = Reception::Unknown);
    // Next signal worth a closer look, if any.
    std::optional<Signal> nextToIdentify(double now) const;

    std::vector<Signal> signals() const;
    std::vector<float> average() const;
    std::vector<float> peak() const;
    // Waterfall, newest row first.
    std::vector<uint8_t> waterfall() const;

private:
    // A signal followed over the sweeps.
    struct Track
    {
        Signal signal;
        double seen = 0.0;
        double looked = -1e9;
        // Middle found by a closer look, from the video or the channel of the packets. The
        // spectrum of FM video is lopsided, and packets are not always seen in full width.
        std::optional<float> center;
        // Closer looks in a row that contradicted the known kind.
        int misses = 0;

        float middle() const { return center.value_or(signal.mhz); }
        // Everything within this distance is a part of the same signal.
        float reach() const;
    };

    float columnMhz(float column) const;
    std::vector<Signal> findSignals() const;
    void follow(const std::vector<Signal>& found, double now);
    void updatePresence(const std::vector<float>& levels);
    // Whether a track, taken for this kind, is a part of a stronger transmitter nearby.
    bool isSpread(const Track& track, SignalKind kind) const;

    Band m_band;
    // Ring of rows, m_head is the newest.
    std::vector<uint8_t> m_rows;
    int m_head = 0;
    int m_filled = 0;
    double m_row_start = 0.0;
    // Highest recent level per column, sinking slowly: short transmissions stay visible.
    std::vector<float> m_hold;
    double m_last_sweep = -1e9;
    std::vector<Track> m_tracks;
};

//===================================================================================
//===================================================================================
// Everything the spectrum screen shows. Never changed after it is published.
struct SpectrumSnapshot
{
    Band band = Band::Ghz58;
    std::vector<Band> bands;
    std::vector<float> average;
    std::vector<float> peak;
    std::vector<uint8_t> waterfall;
    std::vector<Signal> signals;
    // Index of the signal under the target, -1 = none.
    int target = -1;
    // The radio works; otherwise message may say why not.
    bool listening = false;
    std::string message;
    // Picture of the analog signal under the target, red, green and blue of every pixel. Empty
    // before the first lines.
    std::vector<uint8_t> still;
    // Share of the picture's lines received, 0..1.
    float still_progress = 0.0f;
    // Changes with every published state, for textures made from it.
    uint32_t revision = 0;
};

// Hands the state from the transport's thread to the renderer.
void publishSpectrum(SpectrumSnapshot snapshot);
std::shared_ptr<const SpectrumSnapshot> currentSpectrum();

//===================================================================================
//===================================================================================
// What the user chose with the keys and in the settings, read by the transport.
struct SpectrumControl
{
    Band band = Band::Ghz58;
    // Wi-Fi band setting (GS_WIFI_BAND_*). A copy, because the transport's thread may not read
    // the settings while the menu changes them.
    uint8_t wifi_band = 0;
    // Frequency of the target the user chose, 0 = none.
    float target_mhz = 0.0f;
};

// Entering the mode: the default band, no target.
void resetSpectrumControl(uint8_t wifi_band);
// Follows the Wi-Fi band setting. A band it no longer allows is replaced by the default.
void allowSpectrumBands(uint8_t wifi_band);
SpectrumControl spectrumControl();
// Forgets a target that went off the air, unless the user has chosen another one meanwhile.
void dropSpectrumTarget(Band band, float mhz);
// Arrow keys: next higher or lower band, next signal to the right or left.
void stepSpectrumBand(int direction);
void stepSpectrumTarget(int direction);

} // namespace gs::spectrum
