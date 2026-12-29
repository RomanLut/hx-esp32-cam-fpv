#include "test_framework.h"

#include "gs_display_mode.h"

namespace
{

const std::vector<DisplayVideoMode> kModes = {
    {1920, 1080, 60}, {1920, 1080, 50}, {1280, 720, 60}, {1280, 720, 120}, {1280, 720, 50},
};

}

TEST(DisplayMode, HighestRateWithoutAWantedOne)
{
    CHECK_EQ(gs::display::pickDisplayMode(kModes, 1280, 720, 0), 3);
    CHECK_EQ(gs::display::pickDisplayMode(kModes, 1920, 1080, 0), 0);
}

TEST(DisplayMode, WantedRateOrTheNearest)
{
    CHECK_EQ(gs::display::pickDisplayMode(kModes, 1280, 720, 50), 4);
    // Chosen at 1280x720, not offered at 1920x1080.
    CHECK_EQ(gs::display::pickDisplayMode(kModes, 1920, 1080, 120), 0);
    // 55 is as far from 50 as from 60.
    CHECK_EQ(gs::display::pickDisplayMode(kModes, 1920, 1080, 55), 0);
}

TEST(DisplayMode, UnknownSize)
{
    CHECK_EQ(gs::display::pickDisplayMode(kModes, 1024, 768, 0), -1);
    CHECK_EQ(gs::display::pickDisplayMode({}, 1280, 720, 0), -1);
}

TEST(DisplayMode, ClockForTheRateOfTheCamera)
{
    constexpr double kNtsc = 60.0 / 1.001;
    CHECK(std::fabs(gs::display::ppmToShowEvenly(60.0, 60.0)) < 0.01);
    CHECK(std::fabs(gs::display::ppmToShowEvenly(kNtsc, 60.0) - 1000.0) < 0.01);
    CHECK(std::fabs(gs::display::ppmToShowEvenly(60.0, kNtsc) + 999.0) < 0.01);
    CHECK(std::fabs(gs::display::ppmToShowEvenly(kNtsc, 30.0) - 1000.0) < 0.01);
    CHECK(std::fabs(gs::display::ppmToShowEvenly(50.0, 100.0)) < 0.01);
    // Not possible with any clock, and not known.
    CHECK(gs::display::ppmToShowEvenly(60.0, 50.0) < -100000.0);
    CHECK_EQ(gs::display::ppmToShowEvenly(60.0, 0.0), 0.0);
}

TEST(DisplayMode, AutoShowsPicturesEvenly)
{
    const std::vector<DisplayVideoMode> modes = {
        {1280, 720, 24}, {1280, 720, 30}, {1280, 720, 50}, {1280, 720, 60}, {1280, 720, 75}, {1920, 1080, 60}, {1920, 1080, 120},
    };
    const auto rate = [&modes](int width, int height, double fps)
    {
        const int index = gs::display::pickModeForVideo(modes, width, height, fps);
        return index < 0 ? 0 : modes[static_cast<size_t>(index)].refresh_hz;
    };
    CHECK_EQ(rate(1280, 720, 30.0), 60);
    CHECK_EQ(rate(1280, 720, 29.5), 60);
    CHECK_EQ(rate(1280, 720, 25.0), 75);
    CHECK_EQ(rate(1280, 720, 50.0), 50);
    CHECK_EQ(rate(1280, 720, 49.2), 50);
    CHECK_EQ(rate(1280, 720, 59.94), 60);
    CHECK_EQ(rate(1280, 720, 120.0), 60);
    CHECK_EQ(rate(1920, 1080, 30.0), 120);
    CHECK_EQ(rate(1920, 1080, 60.0), 120);
    // Nothing fits, or not known: the display stays as it is.
    CHECK_EQ(rate(1280, 720, 40.0), 0);
    CHECK_EQ(rate(1920, 1080, 50.0), 0);
    CHECK_EQ(rate(1280, 720, 0.0), 0);
    CHECK_EQ(rate(1280, 720, 7.0), 0);
}

// The fastest rate that is a multiple of the camera's.
TEST(DisplayMode, HeadsetEvenMotionFitsTheCamera)
{
    const float go[] = {60.0f, 72.0f};
    const float quest[] = {60.0f, 72.0f, 80.0f, 90.0f, 120.0f};
    const auto onGo = [&](double fps) { return gs::display::headsetRefreshRate(go, 2, gs::display::kRefreshAutoEvenMotion, fps, false); };
    const auto onQuest = [&](double fps) { return gs::display::headsetRefreshRate(quest, 5, gs::display::kRefreshAutoEvenMotion, fps, false); };
    for (const double fps : {29.0, 30.0, 60.0 / 1.001, 60.0, 120.0})
    {
        CHECK_EQ(onGo(fps), 60.0f);
        CHECK_EQ(onQuest(fps), 120.0f);
    }
    CHECK_EQ(onGo(24.0), 72.0f);
    CHECK_EQ(onGo(12.0), 72.0f);
    CHECK_EQ(onQuest(40.0), 120.0f);
    CHECK_EQ(onQuest(90.0), 90.0f);
    // The fastest when none fits, and as long as the camera has not told.
    for (const double fps : {0.0, 40.0, 50.0, 90.0})
    {
        CHECK_EQ(onGo(fps), 72.0f);
    }
    CHECK_EQ(onQuest(50.0), 120.0f);
    CHECK_EQ(onQuest(0.0), 120.0f);
}

TEST(DisplayMode, HeadsetMinLatencyAndChosenRates)
{
    using gs::display::headsetRefreshRate;
    const float go[] = {60.0f, 72.0f};
    // The fastest for every camera.
    for (const double fps : {0.0, 30.0, 50.0, 60.0})
    {
        CHECK_EQ(headsetRefreshRate(go, 2, gs::display::kRefreshAutoMinLatency, fps, false), 72.0f);
    }
    // Both Autos suit recordings, whatever the camera sent before.
    CHECK_EQ(headsetRefreshRate(go, 2, gs::display::kRefreshAutoMinLatency, 50.0, true), 60.0f);
    CHECK_EQ(headsetRefreshRate(go, 2, gs::display::kRefreshAutoEvenMotion, 50.0, true), 60.0f);
    // A chosen rate stays, or the nearest one.
    CHECK_EQ(headsetRefreshRate(go, 2, 72, 60.0, true), 72.0f);
    CHECK_EQ(headsetRefreshRate(go, 2, 60, 0.0, false), 60.0f);
    CHECK_EQ(headsetRefreshRate(go, 2, 120, 60.0, false), 72.0f);
    // No headset.
    CHECK_EQ(headsetRefreshRate(nullptr, 0, gs::display::kRefreshAutoMinLatency, 60.0, true), 0.0f);
}
