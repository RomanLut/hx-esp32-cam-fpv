#include "gs_spectrum_model.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <utility>

#include "gs_analog_radio.h"
#include "wifi_channels.h"

namespace gs::spectrum
{
namespace
{

// A transmission stands out this much from the noise.
constexpr float kSignalDb = 9.0f;
// The carrier of analog video with a dark, still picture is hardly wider.
constexpr float kMinSignalWidthMhz = 1.5f;
constexpr size_t kMaxSignals = 10;
// Edges of a signal: this much below its highest level.
constexpr float kEdgeDb = 12.0f;
// The held level sinks from a strong signal to the noise in about 10 s.
constexpr float kHoldSinkDbPerSecond = 2.5f;
constexpr double kForgetSeconds = 4.0;
// The passes may miss the bursts of a camera for a while. It is looked at again within this time,
// which finds its packets if it is still on.
constexpr double kForgetCameraSeconds = 30.0;
// Anything narrower without a known sender is no video transmitter: Bluetooth, remote controls.
constexpr float kMinUnknownWidthMhz = 8.0f;
// FM video swings over this width around its carrier, though most of its power is close to it.
constexpr float kAnalogWidthMhz = 12.0f;
constexpr float kPacketWidthMhz = 18.0f;
// HDZero is 27 MHz wide, or 17 in its narrow mode.
constexpr float kHdZeroWidthMhz = 17.0f;
// DJI has modes of 10, 20, 40 and 60 MHz; the smallest one fills this.
constexpr float kDjiWidthMhz = 9.0f;
// The measured middle of a wide signal may be this far from its channel.
constexpr float kHdZeroOffsetMhz = 6.0f;
// Parts of a signal of a known system that look like signals of their own lie within this.
constexpr float kPartsReachMhz = 9.0f;
// A camera nearby is strong enough to be seen beside its channel, up to the next channel. The
// Avatar is up to 30 MHz wide, often with one strong peak that makes the rest look separate.
constexpr float kCameraReachMhz = 16.0f;
// The amplifier of a video transmitter also spreads some power beside its signal. A nearby
// Avatar at 5770 MHz showed it at 5744 and 5797 MHz, 5 to 30 dB weaker than the signal.
constexpr float kSpreadReachMhz = 30.0f;
constexpr float kSpreadDb = 4.0f;
// Analog video has weak side lines: one at 5835 MHz, 31 dB below the carrier at 5825 MHz, even
// showed the rhythm of the TV lines and was taken for a second transmitter.
constexpr float kAnalogSpreadReachMhz = 15.0f;
constexpr float kAnalogSpreadDb = 15.0f;
// Pause before the next closer look at a signal, by whether it was recognized.
constexpr double kLookAgainKnown = 20.0;
constexpr double kLookAgainUnknown = 6.0;
constexpr int kCurveRows = 12;

constexpr std::array<BandInfo, 3> kBands = {{
    {"2.4 GHz", 2402.0f, 2485.0f},
    {"5.2 GHz", 5170.0f, 5650.0f},
    {"5.8 GHz", 5640.0f, 5950.0f},
}};

//===================================================================================
//===================================================================================
// Lists the Wi-Fi channels and the analog bands with channels in a band.
std::vector<ChannelRow> makeRows(Band band)
{
    const BandInfo& info = bandInfo(band);
    std::vector<ChannelRow> rows = {{"Wi-Fi", true, {}}};
    if (band == Band::Ghz24)
    {
        for (int channel = 1; channel <= MAX_WIFI_2D4GHZ_CHANNEL; channel++)
        {
            rows[0].channels.push_back({std::to_string(channel), 2407.0f + 5.0f * static_cast<float>(channel)});
        }
        return rows;
    }
    const int last = band == Band::Ghz52 ? 128 : 177;
    for (int channel = band == Band::Ghz52 ? 36 : 132; channel <= last; channel += channel == 64 ? 36 : channel == 144 ? 5 : 4)
    {
        rows[0].channels.push_back({std::to_string(channel), 5000.0f + 5.0f * static_cast<float>(channel)});
    }
    for (const gs::analog::Band& analog : gs::analog::bands())
    {
        ChannelRow row = {std::string(1, analog.letter), false, {}};
        for (size_t n = 0; n < analog.mhz.size(); n++)
        {
            const float mhz = static_cast<float>(analog.mhz[n]);
            // The bands overlap by 10 MHz; E4 belongs to the 5.8 GHz one.
            if (mhz >= info.from_mhz && mhz <= info.to_mhz && (analog.letter == 'L') == (band == Band::Ghz52))
            {
                row.channels.push_back({row.name + std::to_string(n + 1), mhz});
            }
        }
        if (!row.channels.empty())
        {
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

//===================================================================================
//===================================================================================
// Whether HDZero can use an analog channel.
bool hdZeroUses(const std::string& channel)
{
    return channel[0] == 'R' || channel[0] == 'L' || channel == "E1" || channel == "F1" || channel == "F2" ||
           channel == "F4";
}

//===================================================================================
//===================================================================================
// Name of the channel a signal uses.
std::string channelName(Band band, const Signal& signal)
{
    const auto nearest = [&](bool wifi)
    {
        const ChannelRow::Channel* best = nullptr;
        for (const ChannelRow& row : channelRows(band))
        {
            for (const ChannelRow::Channel& channel : row.channels)
            {
                if (row.wifi == wifi && (signal.kind != SignalKind::HdZero || hdZeroUses(channel.name)) &&
                    (best == nullptr || std::abs(channel.mhz - signal.mhz) < std::abs(best->mhz - signal.mhz)))
                {
                    best = &channel;
                }
            }
        }
        return best;
    };

    const ChannelRow::Channel* analog = nearest(false);
    if (signal.kind == SignalKind::Analog || signal.kind == SignalKind::HdZero)
    {
        if (analog == nullptr)
        {
            return {};
        }
        return std::abs(analog->mhz - signal.mhz) <= 3.0f ? analog->name : "near " + analog->name;
    }
    // A wide Wi-Fi signal covers several channels.
    std::string first;
    std::string last;
    for (const ChannelRow::Channel& channel : channelRows(band)[0].channels)
    {
        if (std::abs(channel.mhz - signal.mhz) <= std::max(3.0f, signal.width_mhz * 0.5f - 7.0f))
        {
            first = first.empty() ? channel.name : first;
            last = channel.name;
        }
    }
    if (!first.empty() && (band != Band::Ghz24 || signal.width_mhz > 30.0f))
    {
        return "Wi-Fi " + (first == last ? first : first + "-" + last);
    }
    const ChannelRow::Channel* wifi = nearest(true);
    if (wifi != nullptr && std::abs(wifi->mhz - signal.mhz) <= 3.0f)
    {
        return "Wi-Fi " + wifi->name;
    }
    const bool analog_closer = analog != nullptr && std::abs(analog->mhz - signal.mhz) < std::abs(wifi->mhz - signal.mhz);
    return "near " + (analog_closer ? analog->name : "Wi-Fi " + wifi->name);
}

//===================================================================================
//===================================================================================
// Whether a closer look told the system of a signal.
bool recognized(SignalKind kind)
{
    return kind != SignalKind::Unknown && kind != SignalKind::Digital;
}

//===================================================================================
//===================================================================================
// Whether it is digital video that is up to 30 MHz wide and more.
bool isWideVideo(SignalKind kind)
{
    return kind == SignalKind::Avatar || kind == SignalKind::Dji || kind == SignalKind::HdZero;
}

//===================================================================================
//===================================================================================
// The width shown at least for a known system: a signal is not always seen in full width.
float leastWidth(SignalKind kind)
{
    switch (kind)
    {
    case SignalKind::Analog:
        return kAnalogWidthMhz;
    case SignalKind::Dji:
        return kDjiWidthMhz;
    case SignalKind::HdZero:
        return kHdZeroWidthMhz;
    default:
        return kPacketWidthMhz;
    }
}

//===================================================================================
//===================================================================================
// Whether it is a camera that sends packets.
bool isCamera(SignalKind kind)
{
    return kind == SignalKind::Esp32 || kind == SignalKind::OpenIpc;
}

std::mutex s_mutex;
std::shared_ptr<const SpectrumSnapshot> s_snapshot = std::make_shared<SpectrumSnapshot>();
uint32_t s_revision = 0;
SpectrumControl s_control;

} // namespace

//===================================================================================
//===================================================================================
// Returns the name and the edges of a band.
const BandInfo& bandInfo(Band band)
{
    return kBands[static_cast<size_t>(band)];
}

//===================================================================================
//===================================================================================
// The 5.8 GHz setting covers everything above 5 GHz, as for the Wi-Fi channels.
std::vector<Band> availableBands(uint8_t wifi_band)
{
    if (wifi_band == GS_WIFI_BAND_2_4_GHZ)
    {
        return {Band::Ghz24};
    }
    if (wifi_band == GS_WIFI_BAND_5_8_GHZ)
    {
        return {Band::Ghz52, Band::Ghz58};
    }
    return {Band::Ghz24, Band::Ghz52, Band::Ghz58};
}

//===================================================================================
//===================================================================================
// Returns the band shown first.
Band defaultBand(uint8_t wifi_band)
{
    return availableBands(wifi_band).back();
}

//===================================================================================
//===================================================================================
// Rows of channel names below the waterfall of a band.
const std::vector<ChannelRow>& channelRows(Band band)
{
    static const std::array<std::vector<ChannelRow>, 3> s_rows = {
        makeRows(Band::Ghz24), makeRows(Band::Ghz52), makeRows(Band::Ghz58)};
    return s_rows[static_cast<size_t>(band)];
}

//===================================================================================
//===================================================================================
// Returns the name shown for a kind of signal.
const char* signalKindName(SignalKind kind)
{
    switch (kind)
    {
    case SignalKind::Analog:
        return "Analog";
    case SignalKind::Avatar:
        return "Avatar";
    case SignalKind::Dji:
        return "DJI";
    case SignalKind::HdZero:
        return "HDZero";
    case SignalKind::Esp32:
        return "ESP32-CAM";
    case SignalKind::OpenIpc:
        return "OpenIPC";
    case SignalKind::Wifi:
        return "Wi-Fi";
    case SignalKind::Digital:
        return "Digital";
    case SignalKind::Unknown:
        break;
    }
    return "Signal";
}

//===================================================================================
//===================================================================================
// HDZero has names for its channels only; none of them is in the 2.4 GHz band.
bool isHdZeroChannel(float mhz)
{
    for (const gs::analog::Channel& channel : gs::analog::channels())
    {
        if (hdZeroUses(channel.name) && std::abs(static_cast<float>(channel.mhz) - mhz) <= kHdZeroOffsetMhz)
        {
            return true;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// A Wi-Fi channel needs 10 MHz on either side of its middle, an analog one about 6.
ChannelState channelState(float mhz, bool wifi, const std::vector<Signal>& signals)
{
    float gap = 1e6f;
    for (const Signal& signal : signals)
    {
        gap = std::min(gap, std::abs(signal.mhz - mhz) - signal.width_mhz * 0.5f);
    }
    if (gap < (wifi ? 9.0f : 6.0f))
    {
        return ChannelState::Taken;
    }
    return gap < (wifi ? 16.0f : 13.0f) ? ChannelState::Near : ChannelState::Free;
}

//===================================================================================
//===================================================================================
// Starts with an empty history.
SpectrumModel::SpectrumModel(Band band)
    : m_band(band), m_rows(static_cast<size_t>(kColumns) * kRows, 0), m_hold(kColumns, 0.0f)
{
}

//===================================================================================
//===================================================================================
// Frequency of a place in the columns; whole numbers are the left edges.
float SpectrumModel::columnMhz(float column) const
{
    const BandInfo& info = bandInfo(m_band);
    return info.from_mhz + (info.to_mhz - info.from_mhz) * column / kColumns;
}

//===================================================================================
//===================================================================================
// Every row stands for the same time. With several passes in it, it keeps the highest level;
// rows between two passes far apart (a picture was taken meanwhile) repeat the later one.
void SpectrumModel::addSweep(const std::vector<float>& levels, double now)
{
    if (levels.size() != static_cast<size_t>(kColumns))
    {
        return;
    }
    constexpr double kRowSeconds = kHistorySeconds / kRows;
    int new_rows = 0;
    if (m_filled == 0)
    {
        m_row_start = now;
        new_rows = 1;
    }
    else if (now - m_row_start >= kRowSeconds)
    {
        const double passed = std::floor((now - m_row_start) / kRowSeconds);
        m_row_start += passed * kRowSeconds;
        new_rows = static_cast<int>(std::min<double>(passed, kRows));
    }
    for (int n = 0; n < new_rows; n++)
    {
        m_head = (m_head + kRows - 1) % kRows;
        m_filled = std::min(kRows, m_filled + 1);
        std::fill_n(m_rows.begin() + static_cast<size_t>(m_head) * kColumns, kColumns, 0);
    }
    const float sink = m_last_sweep < 0.0 ? 1e6f : static_cast<float>(now - m_last_sweep) * kHoldSinkDbPerSecond;
    m_last_sweep = now;
    uint8_t* row = m_rows.data() + static_cast<size_t>(m_head) * kColumns;
    for (int column = 0; column < kColumns; column++)
    {
        const float level = std::clamp(levels[column], 0.0f, 255.0f / kLevelsPerDb);
        row[column] = std::max(row[column], static_cast<uint8_t>(level * kLevelsPerDb));
        m_hold[column] = std::max(level, m_hold[column] - sink);
    }
    for (int n = 1; n < new_rows; n++)
    {
        std::copy_n(row, kColumns, m_rows.begin() + static_cast<size_t>((m_head + n) % kRows) * kColumns);
    }
    follow(findSignals(), now);
    updatePresence(levels);
}

//===================================================================================
//===================================================================================
// Takes the highest place left in the band as a signal and everything beside it that is
// not much lower as its width, until only noise is left.
std::vector<Signal> SpectrumModel::findSignals() const
{
    constexpr int kSmooth = 2;
    std::vector<float> level(kColumns);
    for (int column = 0; column < kColumns; column++)
    {
        const int from = std::max(0, column - kSmooth);
        const int to = std::min(kColumns - 1, column + kSmooth);
        float sum = 0.0f;
        for (int n = from; n <= to; n++)
        {
            sum += m_hold[n];
        }
        level[column] = sum / static_cast<float>(to - from + 1);
    }

    const float column_mhz = columnMhz(1.0f) - columnMhz(0.0f);
    // A signal may have notches this wide.
    const int bridge = std::max(1, static_cast<int>(1.5f / column_mhz));
    std::vector<bool> used(kColumns, false);
    std::vector<Signal> signals;
    while (signals.size() < kMaxSignals)
    {
        int top = -1;
        for (int column = 0; column < kColumns; column++)
        {
            if (!used[column] && level[column] >= kSignalDb && (top < 0 || level[column] > level[top]))
            {
                top = column;
            }
        }
        if (top < 0)
        {
            break;
        }
        const float edge = std::max(kSignalDb - 1.0f, level[top] - kEdgeDb);
        const auto grow = [&](int step)
        {
            int last = top;
            for (int column = top + step, gap = 0; column >= 0 && column < kColumns && !used[column]; column += step)
            {
                gap = level[column] >= edge ? 0 : gap + 1;
                if (gap > bridge)
                {
                    break;
                }
                last = gap == 0 ? column : last;
            }
            return last;
        };
        const int left = grow(-1);
        const int right = grow(1);
        // The slopes below the edges belong to the signal, not to a neighbor.
        const auto slope = [&](int from, int step)
        {
            int column = from;
            while (column + step >= 0 && column + step < kColumns && !used[column + step] &&
                   level[column + step] >= kSignalDb - 3.0f && level[column + step] <= level[column] + 0.5f)
            {
                column += step;
            }
            return column;
        };
        std::fill(used.begin() + slope(left, -1), used.begin() + slope(right, 1) + 1, true);

        const float width = static_cast<float>(right - left + 1) * column_mhz;
        if (width >= kMinSignalWidthMhz)
        {
            Signal signal;
            signal.mhz = columnMhz(0.5f * static_cast<float>(left + right + 1));
            signal.width_mhz = width;
            signal.level_db = level[top];
            signals.push_back(signal);
        }
    }
    return signals;
}

//===================================================================================
//===================================================================================
// A video system keeps its neighbors for itself, an unknown signal does not.
float SpectrumModel::Track::reach() const
{
    return isCamera(signal.kind) || isWideVideo(signal.kind) ? kCameraReachMhz
           : recognized(signal.kind)                         ? kPartsReachMhz
                                                             : 0.0f;
}

//===================================================================================
//===================================================================================
// Whether a signal is only power that a stronger video transmitter spreads beside its channel.
// A closer look at it may even recognize that transmitter. Another system stays a signal of its
// own, and so does digital video of an unknown system. DJI has channels 20 MHz apart, so a second
// one in full width is another pilot.
bool SpectrumModel::isSpread(const Track& track, SignalKind kind) const
{
    if ((kind == SignalKind::Digital || kind == SignalKind::Dji) && track.signal.width_mhz >= kPacketWidthMhz)
    {
        return false;
    }
    return std::any_of(m_tracks.begin(),
                       m_tracks.end(),
                       [&](const Track& strong)
                       {
                           const SignalKind source = strong.signal.kind;
                           const bool analog = source == SignalKind::Analog;
                           return &strong != &track && (analog || isCamera(source) || isWideVideo(source)) &&
                                  (!recognized(kind) || kind == source) &&
                                  std::abs(strong.middle() - track.middle()) <
                                      (analog ? kAnalogSpreadReachMhz : kSpreadReachMhz) &&
                                  strong.signal.level_db >=
                                      track.signal.level_db + (analog ? kAnalogSpreadDb : kSpreadDb);
                       });
}

//===================================================================================
//===================================================================================
// Matches the signals of this pass with the known ones, strongest first, so that their
// names and places do not jump.
void SpectrumModel::follow(const std::vector<Signal>& found, double now)
{
    for (const Signal& signal : found)
    {
        Track* match = nullptr;
        float best = 0.0f;
        for (Track& track : m_tracks)
        {
            const float distance = std::abs(track.middle() - signal.mhz);
            if (distance < std::max({5.0f, signal.width_mhz * 0.3f, track.reach()}) &&
                (match == nullptr || distance < best))
            {
                best = distance;
                match = &track;
            }
        }
        if (match != nullptr && match->seen == now)
        {
            // Already found in this pass, so this is another part of it or another signal.
            if (best < match->reach())
            {
                continue;
            }
            match = nullptr;
        }
        if (match == nullptr)
        {
            m_tracks.push_back({});
            match = &m_tracks.back();
            match->signal = signal;
            match->signal.presence = 0.5f;
        }
        constexpr float kFollow = 0.25f;
        match->signal.mhz += (signal.mhz - match->signal.mhz) * kFollow;
        match->signal.width_mhz += (signal.width_mhz - match->signal.width_mhz) * kFollow;
        match->signal.level_db += (signal.level_db - match->signal.level_db) * kFollow;
        match->seen = now;
    }
    m_tracks.erase(std::remove_if(m_tracks.begin(),
                                  m_tracks.end(),
                                  [now](const Track& track)
                                  {
                                      return now - track.seen >
                                             (isCamera(track.signal.kind) ? kForgetCameraSeconds : kForgetSeconds);
                                  }),
                   m_tracks.end());
}

//===================================================================================
//===================================================================================
// Looks whether each known signal was on the air in this pass.
void SpectrumModel::updatePresence(const std::vector<float>& levels)
{
    constexpr float kFollow = 0.15f;
    const BandInfo& info = bandInfo(m_band);
    const float columns_per_mhz = kColumns / (info.to_mhz - info.from_mhz);
    for (Track& track : m_tracks)
    {
        const float middle = (track.middle() - info.from_mhz) * columns_per_mhz;
        const float half = track.signal.width_mhz * 0.25f * columns_per_mhz;
        const int from = std::clamp(static_cast<int>(middle - half), 0, kColumns - 1);
        const int to = std::clamp(static_cast<int>(middle + half), from, kColumns - 1);
        float sum = 0.0f;
        for (int column = from; column <= to; column++)
        {
            sum += levels[column];
        }
        const bool present = sum / static_cast<float>(to - from + 1) >= kSignalDb - 3.0f;
        track.signal.presence += ((present ? 1.0f : 0.0f) - track.signal.presence) * kFollow;
    }
}

//===================================================================================
//===================================================================================
// One look may miss a signal that pauses, so a known kind is dropped only after the third
// contradiction. The same goes for the channel of an Avatar.
void SpectrumModel::identify(float mhz, SignalKind kind, bool pal, std::optional<float> center_mhz, double now, Reception reception)
{
    Track* match = nullptr;
    for (Track& track : m_tracks)
    {
        if (std::abs(track.middle() - mhz) < 6.0f &&
            (match == nullptr || std::abs(track.middle() - mhz) < std::abs(match->middle() - mhz)))
        {
            match = &track;
        }
    }
    if (match == nullptr)
    {
        return;
    }
    match->looked = now;
    if (recognized(kind) && isSpread(*match, kind))
    {
        return;
    }
    const bool lost_channel = kind == SignalKind::Avatar && match->signal.kind == kind && match->center && !center_mhz;
    if (((recognized(match->signal.kind) && !recognized(kind)) || lost_channel) && ++match->misses < 3)
    {
        return;
    }
    match->misses = 0;
    match->seen = recognized(kind) ? now : match->seen;
    match->signal.kind = kind;
    match->signal.pal = pal;
    match->signal.reception = reception;
    match->center = center_mhz;
    // Parts of it found before are no signals of their own any more.
    const Track known = *match;
    m_tracks.erase(std::remove_if(m_tracks.begin(),
                                  m_tracks.end(),
                                  [&known](const Track& track)
                                  {
                                      const float distance = std::abs(track.signal.mhz - known.middle());
                                      // Analog video may be close to the channel of a camera.
                                      const bool other = distance >= kPartsReachMhz && recognized(track.signal.kind) &&
                                                         track.signal.kind != known.signal.kind;
                                      return track.signal.mhz != known.signal.mhz && distance < known.reach() && !other;
                                  }),
                   m_tracks.end());
}

//===================================================================================
//===================================================================================
// Signals without a name come first, then the one looked at longest ago.
std::optional<Signal> SpectrumModel::nextToIdentify(double now) const
{
    const Track* next = nullptr;
    for (const Track& track : m_tracks)
    {
        const bool known = recognized(track.signal.kind);
        if (now - track.looked < (known ? kLookAgainKnown : kLookAgainUnknown))
        {
            continue;
        }
        if (next == nullptr || track.looked < next->looked ||
            (track.looked == next->looked && track.signal.level_db > next->signal.level_db))
        {
            next = &track;
        }
    }
    if (next == nullptr)
    {
        return std::nullopt;
    }
    Signal signal = next->signal;
    signal.mhz = next->middle();
    return signal;
}

//===================================================================================
//===================================================================================
// Signals from left to right, without the narrow ones nobody would take for video and what
// strong transmitters spread beside their channels.
std::vector<Signal> SpectrumModel::signals() const
{
    std::vector<Signal> signals;
    for (const Track& track : m_tracks)
    {
        Signal signal = track.signal;
        if ((!recognized(signal.kind) && signal.width_mhz < kMinUnknownWidthMhz) || isSpread(track, signal.kind))
        {
            continue;
        }
        if (recognized(signal.kind))
        {
            signal.width_mhz = std::max(signal.width_mhz, leastWidth(signal.kind));
        }
        signal.mhz = track.middle();
        signal.channel = channelName(m_band, signal);
        signals.push_back(std::move(signal));
    }
    std::sort(signals.begin(),
              signals.end(),
              [](const Signal& a, const Signal& b)
              {
                  return a.mhz < b.mhz;
              });
    return signals;
}

//===================================================================================
//===================================================================================
// Mean level of the newest rows.
std::vector<float> SpectrumModel::average() const
{
    std::vector<float> result(kColumns, 0.0f);
    const int count = std::min(kCurveRows, m_filled);
    for (int n = 0; n < count; n++)
    {
        const uint8_t* row = m_rows.data() + static_cast<size_t>((m_head + n) % kRows) * kColumns;
        for (int column = 0; column < kColumns; column++)
        {
            result[column] += static_cast<float>(row[column]) / (kLevelsPerDb * static_cast<float>(count));
        }
    }
    return result;
}

//===================================================================================
//===================================================================================
// Returns the highest recent levels.
std::vector<float> SpectrumModel::peak() const
{
    return m_hold;
}

//===================================================================================
//===================================================================================
// Unrolls the ring of rows.
std::vector<uint8_t> SpectrumModel::waterfall() const
{
    std::vector<uint8_t> result(m_rows.size());
    const auto middle = m_rows.begin() + static_cast<size_t>(m_head) * kColumns;
    std::copy(m_rows.begin(), middle, std::copy(middle, m_rows.end(), result.begin()));
    return result;
}

//===================================================================================
//===================================================================================
// Replaces the state the renderer draws.
void publishSpectrum(SpectrumSnapshot snapshot)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    snapshot.revision = ++s_revision;
    s_snapshot = std::make_shared<const SpectrumSnapshot>(std::move(snapshot));
}

//===================================================================================
//===================================================================================
// Returns the state published last.
std::shared_ptr<const SpectrumSnapshot> currentSpectrum()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

//===================================================================================
//===================================================================================
// Starts with the default band and no target.
void resetSpectrumControl(uint8_t wifi_band)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_control = {defaultBand(wifi_band), wifi_band, 0.0f};
}

//===================================================================================
//===================================================================================
// The band setting can change in the menu while the mode runs.
void allowSpectrumBands(uint8_t wifi_band)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (wifi_band == s_control.wifi_band)
    {
        return;
    }
    s_control.wifi_band = wifi_band;
    const std::vector<Band> bands = availableBands(wifi_band);
    if (std::find(bands.begin(), bands.end(), s_control.band) == bands.end())
    {
        s_control.band = defaultBand(wifi_band);
        s_control.target_mhz = 0.0f;
    }
}

//===================================================================================
//===================================================================================
// Returns the current choice.
SpectrumControl spectrumControl()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_control;
}

//===================================================================================
//===================================================================================
// Leaves a target alone that is not the one meant.
void dropSpectrumTarget(Band band, float mhz)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_control.band == band && s_control.target_mhz == mhz)
    {
        s_control.target_mhz = 0.0f;
    }
}

//===================================================================================
//===================================================================================
// Goes round at the ends, so one key reaches every band.
void stepSpectrumBand(int direction)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const std::vector<Band> bands = availableBands(s_control.wifi_band);
    const auto current = std::find(bands.begin(), bands.end(), s_control.band);
    const int count = static_cast<int>(bands.size());
    const int index = current == bands.end() ? count - 1 : static_cast<int>(current - bands.begin());
    const Band next = bands[static_cast<size_t>((index + direction + count) % count)];
    if (next != s_control.band)
    {
        s_control.band = next;
        s_control.target_mhz = 0.0f;
    }
}

//===================================================================================
//===================================================================================
// Moves the target to the neighboring signal. The screen follows at once.
void stepSpectrumTarget(int direction)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const int count = static_cast<int>(s_snapshot->signals.size());
    if (count == 0 || s_snapshot->band != s_control.band)
    {
        return;
    }
    const int target = s_snapshot->target < 0 ? (direction > 0 ? -1 : 0) : s_snapshot->target;
    SpectrumSnapshot next = *s_snapshot;
    next.target = (target + direction + count) % count;
    next.still.clear();
    next.still_progress = 0.0f;
    next.revision = ++s_revision;
    s_control.target_mhz = next.signals[static_cast<size_t>(next.target)].mhz;
    s_snapshot = std::make_shared<const SpectrumSnapshot>(std::move(next));
}

} // namespace gs::spectrum
