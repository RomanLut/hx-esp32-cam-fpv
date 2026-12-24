#include "test_framework.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "gs_analog_radio.h"
#include "gs_analog_search.h"

using gs::analog::FoundCamera;
using gs::analog::SearchLook;
using gs::analog::SearchResult;

namespace
{

//===================================================================================
//===================================================================================
// A transmitter in the band.
struct Transmitter
{
    float mhz;
    float level_db;
    bool video = true;
    // Of its recordings, every one with this number does not show the lines. 0 = all do.
    int miss = 0;
};

//===================================================================================
//===================================================================================
// A receiver that hears transmitters as the RTL8812BU did: 2 MHz of noise have 0 to 3 dB, a camera
// fills 6 MHz, and near the edge of the range its middle comes out up to 10 MHz wrong.
class Band final : public gs::analog::SearchReceiver
{
public:
    explicit Band(std::vector<Transmitter> transmitters) : m_transmitters(std::move(transmitters)) {}

    SearchLook look(int mhz, bool whole) override
    {
        m_looks++;
        if (on_look)
        {
            on_look(mhz);
        }
        lowest = std::min(lowest, mhz);
        highest = std::max(highest, mhz);
        SearchLook result;
        const Transmitter* loudest = nullptr;
        float loudest_db = 0.0f;
        for (size_t place = 0; place < result.levels.size(); place++)
        {
            const float place_mhz = static_cast<float>(mhz) - 7.0f + 2.0f * static_cast<float>(place);
            float level = static_cast<float>((mhz + 3 * static_cast<int>(place)) % 4);
            for (const Transmitter& transmitter : m_transmitters)
            {
                const float heard = transmitter.level_db - 4.0f * std::max(std::fabs(place_mhz - transmitter.mhz) - 1.0f, 0.0f);
                level = std::max(level, heard);
                if (heard > loudest_db)
                {
                    loudest_db = heard;
                    loudest = &transmitter;
                }
            }
            result.levels[place] = level;
        }
        if (whole && loudest != nullptr && loudest->video && (loudest->miss == 0 || m_looks % loudest->miss != 0))
        {
            const float offset = loudest->mhz - static_cast<float>(mhz);
            result.video.found = true;
            result.video.pal = true;
            result.video.center_mhz = std::fabs(offset) > 6.0f ? 0.0f : offset + 0.4f * static_cast<float>(m_looks % 3 - 1);
        }
        return result;
    }

    bool wanted() const override { return true; }

    int lowest = 10000;
    int highest = 0;
    std::function<void(int mhz)> on_look;

private:
    std::vector<Transmitter> m_transmitters;
    int m_looks = 0;
};

//===================================================================================
//===================================================================================
// Frequency of the channel that a search from start ends on, 0 for none.
int next(std::vector<Transmitter> transmitters, int start_mhz)
{
    Band band(std::move(transmitters));
    const SearchResult result = gs::analog::findNextCamera(band, start_mhz, [](int, const SearchLook&) {}, [](const FoundCamera&) {});
    CHECK(band.lowest >= 5345);
    CHECK(band.highest <= 5960);
    return result.camera ? gs::analog::channels()[static_cast<size_t>(gs::analog::closestChannel(result.camera->mhz))].mhz : 0;
}

//===================================================================================
//===================================================================================
// Runs a search as the transport does.
void search(Band& band, const char* channel)
{
    gs::analog::selectChannel(gs::analog::channelIndex(channel));
    gs::analog::startSearch();
    gs::analog::runSearch(band);
}

} // namespace

TEST(AnalogSearch, StepsCoverAllChannelsFromTheStart)
{
    const std::vector<int> steps = gs::analog::searchSteps(5825);
    CHECK(std::abs(steps.front() - 5825) <= 5);
    CHECK_EQ(steps[1], steps[0] + 10);
    for (const gs::analog::Channel& channel : gs::analog::channels())
    {
        CHECK(std::any_of(steps.begin(), steps.end(), [&](int mhz) { return std::abs(mhz - channel.mhz) <= 5; }));
        CHECK(std::abs(gs::analog::searchSteps(channel.mhz).front() - channel.mhz) <= 5);
    }
    CHECK_EQ(std::set<int>(steps.begin(), steps.end()).size(), steps.size());
}

// Every camera from every other one, at all channels a camera can have beside them.
TEST(AnalogSearch, FindsEveryChannelFromEveryOther)
{
    for (const gs::analog::Channel& from : gs::analog::channels())
    {
        for (const gs::analog::Channel& to : gs::analog::channels())
        {
            if (std::abs(from.mhz - to.mhz) >= 19)
            {
                const int found = next({{static_cast<float>(from.mhz), 30.0f}, {static_cast<float>(to.mhz), 18.0f}}, from.mhz);
                if (found != to.mhz)
                {
                    test::reportFailure(__FILE__, __LINE__, from.name + " to " + to.name + ": " + std::to_string(found));
                }
            }
        }
    }
}

TEST(AnalogSearch, GoesUpAndFromTheTopToTheBottom)
{
    const std::vector<Transmitter> cameras = {{5658, 20}, {5732, 14}, {5825, 25}, {5917, 18}};
    CHECK_EQ(next(cameras, 5658), 5732);
    CHECK_EQ(next(cameras, 5732), 5825);
    CHECK_EQ(next(cameras, 5825), 5917);
    CHECK_EQ(next(cameras, 5917), 5658);
    // From a channel without a camera, also right beside one.
    CHECK_EQ(next(cameras, 5695), 5732);
    CHECK_EQ(next(cameras, 5945), 5658);
    CHECK_EQ(next(cameras, 5820), 5825);
    CHECK_EQ(next(cameras, 5828), 5917);
}

TEST(AnalogSearch, LeavesOutOnlyTheCameraOfTheChannel)
{
    CHECK_EQ(next({{5825, 25}}, 5825), 0);
    // Measured a bit wrong.
    CHECK_EQ(next({{5826.0f, 25}}, 5825), 0);
    CHECK_EQ(next({{5825, 25}, {5695, 12}}, 5825), 5695);
    // Its picture also comes on these channels, but it belongs on its own.
    for (const int beside : {5806, 5809, 5820, 5828, 5840, 5843})
    {
        CHECK_EQ(next({{5825, 25}}, beside), 5825);
    }
}

// Channels of different bands lie 1 to 3 MHz apart.
TEST(AnalogSearch, TellsCloseChannelsFromEachOther)
{
    CHECK_EQ(next({{5847, 25}}, 5845), 5847);
    CHECK_EQ(next({{5845, 25}}, 5847), 5845);
    CHECK_EQ(next({{5828, 25}}, 5825), 5828);
    // The receiver is tuned differently for these two.
    CHECK_EQ(next({{5733, 25}}, 5732), 5733);
    // These have the same tuning and picture: the search must go on to the next camera.
    CHECK_EQ(next({{5806, 25}}, 5805), 0);
    CHECK_EQ(next({{5806, 25}, {5658, 20}}, 5805), 5658);
}

// Only the first step may hear a camera right below the start: that must not be forgotten.
TEST(AnalogSearch, FindsCamerasRightBelowTheStart)
{
    for (const gs::analog::Channel& from : gs::analog::channels())
    {
        for (const gs::analog::Channel& to : gs::analog::channels())
        {
            const int below = from.mhz - to.mhz;
            if (below >= 2 && below < 19)
            {
                for (const float level : {12.0f, 25.0f})
                {
                    const int found = next({{static_cast<float>(to.mhz), level}}, from.mhz);
                    if (found != to.mhz)
                    {
                        test::reportFailure(__FILE__, __LINE__, from.name + " to " + to.name + ": " + std::to_string(found));
                    }
                }
            }
        }
    }
    // It is still the last one of the round.
    CHECK_EQ(next({{5820, 12}, {5917, 20}}, 5825), 5917);
    CHECK_EQ(next({{5820, 12}, {5658, 20}}, 5825), 5658);
}

// A strong signal that is gone when the receiver is tuned to its middle must not lend its level to a
// weak camera there.
TEST(AnalogSearch, ForgetsTheLevelOfAnotherSignal)
{
    class Changing final : public gs::analog::SearchReceiver
    {
    public:
        SearchLook look(int mhz, bool whole) override
        {
            m_whole += whole ? 1 : 0;
            if (whole && m_whole == 1)
            {
                return m_strong.look(mhz, true);
            }
            return (whole && m_whole == 2 ? m_edge : m_weak).look(mhz, whole);
        }
        bool wanted() const override { return true; }

    private:
        Band m_strong{{{5730, 25}}};
        Band m_edge{{{5735, 25}}};
        Band m_weak{{{5733, 8}}};
        int m_whole = 0;
    };
    Changing receiver;
    const SearchResult result = gs::analog::findNextCamera(receiver, 5658, [](int, const SearchLook&) {}, [](const FoundCamera&) {});
    CHECK(!result.camera);
}

// A signal must have the same power wherever it lies.
TEST(AnalogSearch, HearsEveryFrequencyOfARecording)
{
    float lowest = 1000.0f;
    float highest = -1000.0f;
    for (int bin = -100; bin <= 100; bin++)
    {
        if (std::abs(bin) <= 4)
        {
            // The receiver's own line is taken out there.
            continue;
        }
        std::vector<gs::spectrum::IqSample> samples;
        for (int n = 0; n < 2048; n++)
        {
            const double turns = static_cast<double>(bin) * n / gs::spectrum::kFftSize;
            const auto noise = static_cast<int16_t>(n * 7919 % 13 - 6);
            samples.push_back({static_cast<int16_t>(std::lround(300 * std::cos(6.283185307179586 * turns)) + noise),
                               static_cast<int16_t>(std::lround(300 * std::sin(6.283185307179586 * turns)) - noise)});
        }
        const SearchLook look = gs::analog::searchLevels(samples, 0);
        const float power = look.noise_db + *std::max_element(look.levels.begin(), look.levels.end());
        lowest = std::min(lowest, power);
        highest = std::max(highest, power);
    }
    // The window spreads a frequency over three bins, which may belong to two places.
    CHECK(highest - lowest < 2.0f);
}

TEST(AnalogSearch, SkipsWeakCamerasAndOtherTransmitters)
{
    CHECK_EQ(next({{5732, 8}, {5825, 25}}, 5658), 5825);
    // A Wi-Fi network, 16 MHz wide.
    std::vector<Transmitter> transmitters = {{5825, 15}};
    for (float mhz = 5737; mhz <= 5753; mhz += 2)
    {
        transmitters.push_back({mhz, 30.0f, false});
    }
    CHECK_EQ(next(transmitters, 5658), 5825);
    CHECK_EQ(next({}, 5658), 0);
}

// The channel must be the one the camera sends on, not one where it is only heard.
TEST(AnalogSearch, PassesOverReflections)
{
    const std::vector<Transmitter> near = {{5805, 25}, {5825, 50}, {5845, 22}};
    CHECK_EQ(next(near, 5658), 5825);
    CHECK_EQ(next(near, 5945), 5825);
    CHECK_EQ(next(near, 5785), 5825);
    // From a reflection, and from the camera itself.
    CHECK_EQ(next(near, 5805), 5825);
    CHECK_EQ(next(near, 5845), 5825);
    CHECK_EQ(next(near, 5825), 0);
    // At the ends of the band.
    CHECK_EQ(next({{5362, 50}, {5382, 25}}, 5658), 5362);
    CHECK_EQ(next({{5945, 50}, {5925, 25}}, 5658), 5945);
    // A weak camera is not taken for one because of a camera on another racing channel, nor because of
    // a Wi-Fi network.
    CHECK_EQ(next({{5695, 15}, {5732, 50}}, 5658), 5695);
    CHECK_EQ(next({{5695, 15}, {5715, 50, false}, {5719, 50, false}}, 5658), 5695);
}

// Not every recording of a camera shows its lines: three in a row do not in one of 40 cases.
TEST(AnalogSearch, ForgivesRecordingsWithoutLines)
{
    for (int miss : {2, 3, 4})
    {
        CHECK_EQ(next({{5732, 12, true, miss}}, 5658), 5732);
        CHECK_EQ(next({{5825, 12, true, miss}}, 5880), 5825);
    }
}

TEST(AnalogSearch, ChoosesTheChannelFound)
{
    gs::analog::takeChannelFound();
    Band band({{5658, 20}, {5825, 25}});
    CHECK(!gs::analog::searchView().visible);
    bool running = true;
    band.on_look = [&](int)
    {
        const gs::analog::SearchView view = gs::analog::searchView();
        running = running && view.visible && view.running;
        CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R1"));
    };
    search(band, "R1");
    CHECK(running);
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
    CHECK(!gs::analog::searchWanted());
    CHECK(gs::analog::takeChannelFound());
    CHECK(!gs::analog::takeChannelFound());
    const gs::analog::SearchView view = gs::analog::searchView();
    CHECK(view.visible);
    CHECK(!view.running);
    CHECK(view.message.empty());
    CHECK_EQ(view.channel, gs::analog::channelIndex("A3"));
    // Both have their names, and only what was passed has a level.
    std::set<int> cameras;
    for (const gs::analog::SearchView::Bar& bar : view.bars)
    {
        CHECK_EQ(bar.level_db >= 0.0f, bar.mhz >= 5655 && bar.mhz <= 5825);
        if (bar.camera)
        {
            cameras.insert(bar.mhz);
        }
    }
    CHECK(cameras == (std::set<int>{5658, 5825}));
    gs::analog::stopSearch();
    CHECK(!gs::analog::searchView().visible);
}

TEST(AnalogSearch, SaysThatNothingWasFound)
{
    Band own({{5825, 25}});
    search(own, "A3");
    CHECK(gs::analog::searchView().message == "No other camera found");
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
    Band empty({});
    search(empty, "R7");
    CHECK(gs::analog::searchView().message == "No camera found");
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R7"));
    CHECK_EQ(gs::analog::searchView().channel, gs::analog::channelIndex("R7"));
    CHECK(!gs::analog::takeChannelFound());
    gs::analog::stopSearch();
}

// The adapter was pulled out in the middle of a search: the next one goes on from the same channel.
TEST(AnalogSearch, BeginsAtTheSameChannelAfterAReconnect)
{
    Band band({{5825, 25}, {5917, 20}});
    int looks = 0;
    band.on_look = [&](int)
    {
        if (++looks == 3)
        {
            throw std::runtime_error("unplugged");
        }
    };
    bool thrown = false;
    try
    {
        search(band, "A3");
    }
    catch (const std::runtime_error&)
    {
        thrown = true;
    }
    CHECK(thrown);
    CHECK(gs::analog::searchWanted());
    gs::analog::runSearch(band);
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R8"));
    gs::analog::stopSearch();
    gs::analog::takeChannelFound();
}

TEST(AnalogSearch, AKeyThatComesTooLateStillGoesBack)
{
    gs::analog::takeChannelFound();
    Band band({{5658, 20}, {5825, 25}});
    search(band, "R1");
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
    // The app may have saved the channel before the key.
    CHECK(gs::analog::takeChannelFound());
    gs::analog::cancelSearch();
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R1"));
    CHECK(gs::analog::takeChannelFound());
    CHECK(!gs::analog::searchView().visible);

    // The end of the mode leaves the channel found.
    search(band, "R1");
    gs::analog::stopSearch();
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
    gs::analog::takeChannelFound();
}

TEST(AnalogSearch, StopsWhenTheUserWants)
{
    Band band({{5658, 20}, {5825, 25}});
    int after = 0;
    band.on_look = [&](int mhz)
    {
        after += gs::analog::searchWanted() ? 0 : 1;
        if (mhz >= 5820)
        {
            // Even while it looks at the next camera.
            gs::analog::stopSearch();
        }
    };
    search(band, "R1");
    CHECK(after <= 1);
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R1"));
    CHECK(!gs::analog::searchView().visible);
    CHECK(!gs::analog::takeChannelFound());

    // A new search started at once is not ended by the old one.
    band.on_look = [&](int)
    {
        gs::analog::stopSearch();
        gs::analog::startSearch();
        band.on_look = {};
    };
    search(band, "R1");
    CHECK(gs::analog::searchWanted());
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("R1"));
    gs::analog::runSearch(band);
    CHECK(!gs::analog::searchWanted());
    CHECK_EQ(gs::analog::selectedChannel(), gs::analog::channelIndex("A3"));
    gs::analog::stopSearch();
    gs::analog::takeChannelFound();
}
