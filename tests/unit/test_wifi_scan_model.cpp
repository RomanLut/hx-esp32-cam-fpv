// The measurements behind the Wi-Fi channel scan screen: load, peak, sweep progress and the
// choice of the quietest channels.

#include "test_framework.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "gs_wifi_scan_model.h"

using gs::scan::WifiScanModel;
using gs::scan::WifiScanSnapshot;

namespace
{

constexpr float kDwellUs = 300000.0f;

//===================================================================================
//===================================================================================
// Runs whole sweeps in which every channel is busy for the given share of time (0 if unset).
void sweep(WifiScanModel& model, const std::vector<int>& channels, const std::map<int, float>& loads, int sweeps)
{
    for (int i = 0; i < sweeps * static_cast<int>(channels.size()); ++i)
    {
        const auto it = loads.find(model.currentChannel());
        model.addSample(it == loads.end() ? 0.0f : it->second * kDwellUs, kDwellUs);
    }
}

//===================================================================================
//===================================================================================
// Prints a channel list in failure messages.
std::string list(const std::vector<int>& channels)
{
    std::string text;
    for (int channel : channels)
    {
        text += std::to_string(channel) + " ";
    }
    return text;
}

const std::vector<int> kBand24 = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
const std::vector<int> kBand58 = {36, 40, 44, 48, 52, 56, 60, 64, 100, 144, 149, 153, 157, 161, 165};

} // namespace

TEST(WifiScanModel, MeasuresTheChannelsInTurn)
{
    WifiScanModel model;
    model.reset({1, 6, 11});
    CHECK_EQ(model.currentChannel(), 1);
    model.addSample(kDwellUs * 0.4f, kDwellUs);
    CHECK_EQ(model.currentChannel(), 6);
    CHECK_EQ(model.snapshot().measured_channels, 1);
    CHECK_NEAR(model.snapshot().channels[0].load, 0.2, 0.001);
    CHECK_NEAR(model.snapshot().channels[1].load, 0.0, 0.001);
    model.addSample(0.0f, kDwellUs);
    CHECK(model.snapshot().quietest_24.empty());
    model.addSample(0.0f, kDwellUs);
    CHECK_EQ(model.currentChannel(), 1);
    CHECK_EQ(model.snapshot().measured_channels, 3);
    CHECK(!model.snapshot().quietest_24.empty());
}

TEST(WifiScanModel, LoadStaysWithinTheDwell)
{
    WifiScanModel model;
    model.reset({36});
    sweep(model, {36}, {{36, 5.0f}}, 20);
    CHECK_NEAR(model.snapshot().channels[0].load, 1.0, 0.001);
}

TEST(WifiScanModel, PeakOutlivesTheTraffic)
{
    WifiScanModel model;
    model.reset({36});
    sweep(model, {36}, {{36, 0.8f}}, 10);
    sweep(model, {36}, {}, 5);
    const WifiScanSnapshot scan = model.snapshot();
    CHECK(scan.channels[0].load < 0.03f);
    CHECK(scan.channels[0].peak > 0.5f);
    CHECK(scan.channels[0].peak < 0.8f);
}

TEST(WifiScanModel, QuietestAvoidsBusyNeighboursAndAdjacentChoices)
{
    WifiScanModel model;
    model.reset(kBand24);
    sweep(model, kBand24, {{1, 0.5f}, {6, 0.6f}, {11, 0.4f}}, 3);
    const WifiScanSnapshot scan = model.snapshot();
    CHECK_EQ(static_cast<int>(scan.quietest_24.size()), 3);
    CHECK(scan.quietest_58.empty());
    for (size_t i = 0; i < scan.quietest_24.size(); ++i)
    {
        for (int busy : {1, 6, 11})
        {
            CHECK(std::abs(scan.quietest_24[i] - busy) >= 2);
        }
        for (size_t k = 0; k < i; ++k)
        {
            CHECK(std::abs(scan.quietest_24[i] - scan.quietest_24[k]) >= 2);
        }
    }
    for (const auto& channel : scan.channels)
    {
        const bool listed = std::count(scan.quietest_24.begin(), scan.quietest_24.end(), channel.channel) > 0;
        CHECK_EQ(channel.quiet, listed);
    }
}

TEST(WifiScanModel, QuietestRemembersOccasionalTraffic)
{
    WifiScanModel model;
    model.reset({36, 44, 52, 60});
    sweep(model, {36, 44, 52, 60}, {{36, 0.6f}, {44, 0.02f}, {52, 0.02f}, {60, 0.02f}}, 1);
    // 36 is silent now, but was busy a few sweeps ago.
    sweep(model, {36, 44, 52, 60}, {{44, 0.02f}, {52, 0.02f}, {60, 0.02f}}, 8);
    CHECK_EQ(list(model.snapshot().quietest_58), list({44, 52, 60}));
    // Many sweeps later that is forgotten.
    sweep(model, {36, 44, 52, 60}, {{44, 0.02f}, {52, 0.02f}, {60, 0.02f}}, 20);
    CHECK_EQ(list(model.snapshot().quietest_58), list({36, 44, 52}));
}

TEST(WifiScanModel, QuietestMayBeAnyChannelOfTheBand)
{
    const std::map<int, float> loads = {{36, 0.3f}, {40, 0.3f}, {44, 0.3f}, {48, 0.3f}, {149, 0.3f}, {153, 0.3f}};
    WifiScanModel model;
    model.reset(kBand58);
    sweep(model, kBand58, loads, 2);
    CHECK_EQ(list(model.snapshot().quietest_58), list({56, 60, 64}));
}

TEST(WifiScanModel, NothingToScan)
{
    WifiScanModel model;
    model.reset({});
    model.addSample(1000.0f, kDwellUs);
    CHECK(model.empty());
    CHECK_EQ(model.currentChannel(), 0);
    CHECK(model.snapshot().channels.empty());
}
