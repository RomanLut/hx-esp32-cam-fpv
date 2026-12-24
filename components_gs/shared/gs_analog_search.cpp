#include "gs_analog_search.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <utility>

#include "Log.h"
#include "gs_analog_radio.h"

namespace gs::analog
{
namespace
{

using Clock = std::chrono::steady_clock;

constexpr float kLookRateMhz = 20.0f;
// A level that deserves a closer look. Noise alone gets 3 dB.
constexpr float kNoticedDb = 6.0f;
// The middle of a camera's signal is measured within 0.5 MHz, so channels 1 MHz apart cannot be told
// from each other. With the same tuning of the receiver they also show the same picture. Without this,
// the search would go to and fro between them and never reach the next camera.
constexpr float kOwnMhz = 1.5f;
// A strong camera also appears beside its channel, as a reflection that shows the same picture. In
// recordings at 20 MS/s that is 20 MHz away, where the filters let some of it through: 12 dB weaker with
// the wide filter of the receiver, over 27 dB with the narrow one. So a camera with a camera this much
// stronger nearby is taken for a reflection. The channels of a race are 37 MHz apart.
constexpr float kReflectionDb = 20.0f;
constexpr int kReflectionMhz = 30;
// Getting to the middle of a signal takes up to two tunings, and not every recording shows the lines of
// a weak camera.
constexpr int kMostLooks = 8;
constexpr int kMostMisses = 3;
constexpr int kMiddles = 3;
// The scale stays on the screen this long after the search.
constexpr auto kShownAfter = std::chrono::seconds(2);

//===================================================================================
//===================================================================================
// State shared by the render thread and the thread of the receiver.
struct State
{
    std::mutex mutex;
    bool wanted = false;
    // Counts the searches, so that the end of a stopped one does not end the next.
    unsigned number = 0;
    // Where the search began. The one in the view moves with it.
    int start_channel = 0;
    bool channel_found = false;
    Clock::time_point ended;
    SearchView view;
};

State& state()
{
    static State s_state;
    return s_state;
}

//===================================================================================
//===================================================================================
// Lowest and highest frequency of a channel.
std::pair<int, int> frequencyRange()
{
    const auto [lowest, highest] = std::minmax_element(channels().begin(), channels().end(), [](const Channel& a, const Channel& b) { return a.mhz < b.mhz; });
    return {lowest->mhz, highest->mhz};
}

//===================================================================================
//===================================================================================
// Bars without levels for all frequencies.
std::vector<SearchView::Bar> emptyBars()
{
    std::vector<SearchView::Bar> bars;
    for (const Channel& channel : channels())
    {
        bars.push_back({channel.mhz});
    }
    std::sort(bars.begin(), bars.end(), [](const auto& a, const auto& b) { return a.mhz < b.mhz; });
    bars.erase(std::unique(bars.begin(), bars.end(), [](const auto& a, const auto& b) { return a.mhz == b.mhz; }), bars.end());
    return bars;
}

//===================================================================================
//===================================================================================
// Place of the highest level.
size_t strongestPlace(const SearchLook& look)
{
    return static_cast<size_t>(std::max_element(look.levels.begin(), look.levels.end()) - look.levels.begin());
}

//===================================================================================
//===================================================================================
// Middle value.
float median(std::vector<float> values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

//===================================================================================
//===================================================================================
// Tunes to the middle of the signal heard at a frequency and finds out whether it is a camera.
//
// The place of the highest level leads there, not the middle of the video: where the receiver's filter
// cuts the signal, that comes out wrong. A camera at 5825 MHz seemed to be at 5815 when tuned there.
std::optional<FoundCamera> identify(SearchReceiver& receiver, int mhz)
{
    const auto [lowest, highest] = frequencyRange();
    FoundCamera camera;
    std::vector<float> middles;
    int misses = 0;
    for (int n = 0; n < kMostLooks && misses < kMostMisses && middles.size() < kMiddles && receiver.wanted(); n++)
    {
        const SearchLook look = receiver.look(mhz, true);
        const size_t place = strongestPlace(look);
        const float level = look.levels[place];
        if (level < kNoticedDb)
        {
            misses++;
            continue;
        }
        const int side = place < kSearchPlaces / 2 ? -1 : 1;
        const int beside = side < 0 ? static_cast<int>(place) : kSearchPlaces - 1 - static_cast<int>(place);
        if (beside < 2)
        {
            // At the very edge the middle lies beyond what the receiver hears.
            mhz += side * (beside == 0 ? 10 : 5);
            // What was measured before may have been another signal.
            middles.clear();
            camera = {};
            if (mhz < lowest - kSearchStepMhz || mhz > highest + kSearchStepMhz)
            {
                return std::nullopt;
            }
            continue;
        }
        if (!look.video.found)
        {
            misses++;
            continue;
        }
        // The middle moves with the picture, by about 1 MHz, and channels are only 3 MHz apart.
        middles.push_back(static_cast<float>(mhz) + look.video.center_mhz);
        camera.pal = look.video.pal;
        camera.level_db = std::max(camera.level_db, level);
        camera.power_db = std::max(camera.power_db, look.noise_db + level);
    }
    if (middles.empty())
    {
        return std::nullopt;
    }
    camera.mhz = median(middles);
    return camera;
}

//===================================================================================
//===================================================================================
// Whether a camera is only the reflection of a stronger one beside it. That one is found by itself
// when the search comes to its channel.
bool isReflection(SearchReceiver& receiver, const FoundCamera& camera)
{
    const auto [lowest, highest] = frequencyRange();
    const int middle = static_cast<int>(std::lround(camera.mhz / 5.0f)) * 5;
    for (int offset = -kReflectionMhz; offset <= kReflectionMhz && receiver.wanted(); offset += kSearchStepMhz)
    {
        const int mhz = middle + offset;
        if (offset == 0 || mhz < lowest - kSearchStepMhz || mhz > highest + kSearchStepMhz)
        {
            continue;
        }
        const SearchLook look = receiver.look(mhz, false);
        if (look.noise_db + look.levels[strongestPlace(look)] < camera.power_db + kReflectionDb)
        {
            continue;
        }
        // A Wi-Fi network may be stronger too.
        const std::optional<FoundCamera> stronger = identify(receiver, mhz);
        if (stronger && stronger->power_db >= camera.power_db + kReflectionDb && std::fabs(stronger->mhz - camera.mhz) <= kReflectionMhz)
        {
            LOGI("Analog: search takes {:.1f} MHz for a reflection of {:.1f} MHz, {:.0f} dB stronger", camera.mhz, stronger->mhz,
                 stronger->power_db - camera.power_db);
            return true;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// The receiver as long as the user wants this search, and not a later one.
class ThisSearch final : public SearchReceiver
{
public:
    ThisSearch(SearchReceiver& receiver, unsigned number) : m_receiver(receiver), m_number(number) {}

    SearchLook look(int mhz, bool whole) override { return m_receiver.look(mhz, whole); }

    bool wanted() const override
    {
        State& shared = state();
        const std::lock_guard<std::mutex> lock(shared.mutex);
        return shared.wanted && shared.number == m_number && m_receiver.wanted();
    }

private:
    SearchReceiver& m_receiver;
    const unsigned m_number;
};

} // namespace

//===================================================================================
//===================================================================================
// The noise differs by up to 10 dB over the band, so it is taken from the recording itself: a camera
// leaves at least two of the places free.
SearchLook searchLevels(const std::vector<gs::spectrum::IqSample>& samples, size_t piece)
{
    constexpr float kBinsPerMhz = gs::spectrum::kFftSize / kLookRateMhz;
    const gs::spectrum::PowerSpectrum spectrum = gs::spectrum::measurePower(samples, piece);
    // A place is not a whole number of bins wide.
    const auto first_bin = [](int place)
    {
        const float mhz = static_cast<float>((place - kSearchPlaces / 2) * kSearchPlaceMhz);
        return gs::spectrum::kFftSize / 2 + static_cast<int>(std::lround(mhz * kBinsPerMhz));
    };
    SearchLook look;
    std::array<float, kSearchPlaces>& levels = look.levels;
    for (int place = 0; place < kSearchPlaces; place++)
    {
        const int from = first_bin(place);
        const int to = first_bin(place + 1);
        float sum = 0.0f;
        for (int bin = from; bin < to; bin++)
        {
            sum += std::pow(10.0f, 0.1f * spectrum[static_cast<size_t>(bin)]);
        }
        levels[static_cast<size_t>(place)] = 10.0f * std::log10(sum / static_cast<float>(to - from));
    }
    std::array<float, kSearchPlaces> sorted = levels;
    std::sort(sorted.begin(), sorted.end());
    look.noise_db = sorted[1];
    for (float& level : levels)
    {
        level = std::max(level - look.noise_db, 0.0f);
    }
    return look;
}

//===================================================================================
//===================================================================================
// The steps cover all channels, with at most 5 MHz from a channel to the closest one.
std::vector<int> searchSteps(int start_mhz)
{
    const auto [lowest, highest] = frequencyRange();
    std::vector<int> steps;
    for (int mhz = lowest / kSearchStepMhz * kSearchStepMhz; mhz < highest + kSearchStepMhz / 2; mhz += kSearchStepMhz)
    {
        steps.push_back(mhz);
    }
    const auto first = std::min_element(steps.begin(), steps.end(), [start_mhz](int a, int b) { return std::abs(a - start_mhz) < std::abs(b - start_mhz); });
    std::rotate(steps.begin(), first, steps.end());
    return steps;
}

//===================================================================================
//===================================================================================
// Goes through the steps until there is a strong camera.
SearchResult findNextCamera(SearchReceiver& receiver, int start_mhz,
                            const std::function<void(int mhz, const SearchLook& look)>& on_step,
                            const std::function<void(const FoundCamera& camera)>& on_camera)
{
    const std::vector<int> steps = searchSteps(start_mhz);
    SearchResult result;
    // The first steps also hear cameras below the start. They are the last ones of the round, but not all
    // of them are heard again then: the last step can be 15 MHz away.
    std::optional<FoundCamera> below;
    for (size_t n = 0; n < steps.size() && receiver.wanted(); n++)
    {
        const SearchLook look = receiver.look(steps[n], false);
        on_step(steps[n], look);
        if (look.levels[strongestPlace(look)] < kNoticedDb)
        {
            continue;
        }
        const std::optional<FoundCamera> camera = identify(receiver, steps[n]);
        if (!camera)
        {
            continue;
        }
        const float ahead = camera->mhz - static_cast<float>(start_mhz);
        const int channel_mhz = channels()[static_cast<size_t>(closestChannel(camera->mhz))].mhz;
        const bool own = channel_mhz == start_mhz ||
                         (std::fabs(ahead) <= kOwnMhz && tuneChannel(channel_mhz) == tuneChannel(start_mhz));
        const bool behind = ahead < 0.0f && steps[n] >= steps[0];
        const bool strong = camera->level_db >= kStrongDb;
        if (!own && strong && isReflection(receiver, *camera))
        {
            continue;
        }
        LOGI("Analog: search at {} MHz found {:.1f} MHz, {}, {:.0f} dB{}", steps[n], camera->mhz, camera->pal ? "PAL" : "NTSC", camera->level_db,
             own ? ", the camera of the start" : behind ? ", behind the start" : strong ? "" : ", too weak");
        result.own_heard = result.own_heard || own;
        if (strong)
        {
            on_camera(*camera);
        }
        if (own || !strong)
        {
            continue;
        }
        if (!behind)
        {
            result.camera = camera;
            return result;
        }
        if (!below || camera->mhz < below->mhz)
        {
            below = camera;
        }
    }
    result.camera = below;
    return result;
}

//===================================================================================
//===================================================================================
// Of two channels on the same frequency, the first one.
int closestChannel(float mhz)
{
    const std::vector<Channel>& all = channels();
    const auto distance = [mhz](const Channel& channel) { return std::fabs(static_cast<float>(channel.mhz) - mhz); };
    const auto closest = std::min_element(all.begin(), all.end(), [&](const Channel& a, const Channel& b) { return distance(a) < distance(b); });
    return static_cast<int>(closest - all.begin());
}

//===================================================================================
//===================================================================================
// Asks the receiver to search from the chosen channel on.
void startSearch()
{
    State& shared = state();
    const std::lock_guard<std::mutex> lock(shared.mutex);
    shared.wanted = true;
    shared.number++;
    shared.view = {};
    shared.view.running = true;
    shared.start_channel = selectedChannel();
    shared.view.channel = shared.start_channel;
    shared.view.bars = emptyBars();
}

//===================================================================================
//===================================================================================
// The key may have been pressed while the search was running, but come here after it has found a camera
// on the thread of the receiver.
void cancelSearch()
{
    State& shared = state();
    const std::lock_guard<std::mutex> lock(shared.mutex);
    if (selectedChannel() != shared.start_channel)
    {
        selectChannel(shared.start_channel);
        // The other one may have been saved already.
        shared.channel_found = true;
    }
    shared.wanted = false;
    shared.view = {};
}

//===================================================================================
//===================================================================================
// Ends the search and takes the scale from the screen.
void stopSearch()
{
    State& shared = state();
    const std::lock_guard<std::mutex> lock(shared.mutex);
    shared.wanted = false;
    shared.view = {};
}

//===================================================================================
//===================================================================================
// Whether a search was asked for that has not ended yet.
bool searchWanted()
{
    State& shared = state();
    const std::lock_guard<std::mutex> lock(shared.mutex);
    return shared.wanted;
}

//===================================================================================
//===================================================================================
// A copy for one frame of the screen.
SearchView searchView()
{
    State& shared = state();
    const std::lock_guard<std::mutex> lock(shared.mutex);
    if (!shared.view.running && Clock::now() - shared.ended >= kShownAfter)
    {
        return {};
    }
    SearchView view = shared.view;
    view.visible = !view.bars.empty();
    return view;
}

//===================================================================================
//===================================================================================
// Tells whether there is a new channel to save, and forgets it.
bool takeChannelFound()
{
    State& shared = state();
    const std::lock_guard<std::mutex> lock(shared.mutex);
    const bool found = shared.channel_found;
    shared.channel_found = false;
    return found;
}

//===================================================================================
//===================================================================================
// Searches, and shows every step on the scale.
void runSearch(SearchReceiver& receiver)
{
    State& shared = state();
    unsigned number = 0;
    int start_mhz = 0;
    {
        const std::lock_guard<std::mutex> lock(shared.mutex);
        if (!shared.wanted)
        {
            return;
        }
        number = shared.number;
        start_mhz = channels()[static_cast<size_t>(shared.start_channel)].mhz;
    }
    const auto still_the_same = [&shared, number] { return shared.wanted && shared.number == number; };

    ThisSearch search(receiver, number);
    const auto on_step = [&](int mhz, const SearchLook& look)
    {
        const std::lock_guard<std::mutex> lock(shared.mutex);
        if (!still_the_same())
        {
            return;
        }
        shared.view.channel = closestChannel(static_cast<float>(mhz));
        for (SearchView::Bar& bar : shared.view.bars)
        {
            const int offset = bar.mhz - mhz;
            if (2 * std::abs(offset) <= kSearchStepMhz)
            {
                // The channel lies between these two places.
                const int place = (offset + kSearchPlaces / 2 * kSearchPlaceMhz) / kSearchPlaceMhz;
                bar.level_db = std::max(look.levels[static_cast<size_t>(place - 1)], look.levels[static_cast<size_t>(place)]);
            }
        }
    };
    const auto on_camera = [&](const FoundCamera& camera)
    {
        const std::lock_guard<std::mutex> lock(shared.mutex);
        if (!still_the_same())
        {
            return;
        }
        const int mhz = channels()[static_cast<size_t>(closestChannel(camera.mhz))].mhz;
        for (SearchView::Bar& bar : shared.view.bars)
        {
            if (bar.mhz == mhz)
            {
                bar.camera = true;
                bar.level_db = camera.level_db;
            }
        }
    };
    const SearchResult result = findNextCamera(search, start_mhz, on_step, on_camera);

    // Not when the adapter is being stopped: a mode switch ends the search itself, and after a
    // reconnect it begins anew.
    if (!receiver.wanted())
    {
        return;
    }
    const std::lock_guard<std::mutex> lock(shared.mutex);
    if (!still_the_same())
    {
        return;
    }
    if (const std::optional<FoundCamera>& camera = result.camera)
    {
        shared.view.channel = closestChannel(camera->mhz);
        selectChannel(shared.view.channel);
        shared.channel_found = true;
    }
    else
    {
        shared.view.channel = selectedChannel();
        shared.view.message = result.own_heard ? "No other camera found" : "No camera found";
    }
    shared.view.running = false;
    shared.wanted = false;
    shared.ended = Clock::now();
}

} // namespace gs::analog
