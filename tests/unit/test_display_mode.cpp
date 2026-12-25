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
