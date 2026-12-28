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

TEST(DisplayMode, HeadsetAutoIsEvenForRecordings)
{
    using gs::display::headsetRefreshRate;
    const float go[] = {60.0f, 72.0f};
    const float quest[] = {60.0f, 72.0f, 80.0f, 90.0f, 120.0f};
    const float odd[] = {72.0f, 90.0f};
    CHECK_EQ(headsetRefreshRate(go, 2, 0, false), 72.0f);
    CHECK_EQ(headsetRefreshRate(go, 2, 0, true), 60.0f);
    CHECK_EQ(headsetRefreshRate(quest, 5, 0, false), 120.0f);
    CHECK_EQ(headsetRefreshRate(quest, 5, 0, true), 120.0f);
    // Without an even one the fastest.
    CHECK_EQ(headsetRefreshRate(odd, 2, 0, true), 90.0f);
    // A chosen rate stays, or the nearest one.
    CHECK_EQ(headsetRefreshRate(go, 2, 72, true), 72.0f);
    CHECK_EQ(headsetRefreshRate(go, 2, 60, false), 60.0f);
    CHECK_EQ(headsetRefreshRate(go, 2, 120, true), 72.0f);
    // No headset.
    CHECK_EQ(headsetRefreshRate(nullptr, 0, 0, true), 0.0f);
}
