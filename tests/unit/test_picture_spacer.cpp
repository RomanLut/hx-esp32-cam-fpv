#include "test_framework.h"

#include <algorithm>
#include <random>

#include "gs_picture_spacer.h"

using gs::render::PictureSpacer;

namespace
{

constexpr int64_t kRefreshUs = 13'889;
constexpr int64_t kDecodingUs = 9'000;

//===================================================================================
//===================================================================================
// What the simulated video run ended with.
struct SpacerRun
{
    int shown = 0;
    double mean_held_ms = 0;
    double longest_held_ms = 0;
};

//===================================================================================
//===================================================================================
// A compositor that takes the newest picture at each refresh, fed with video whose decoding takes up to extra_us longer at
// random. The pictures leave the decoder in order. Every stall_every-th picture takes stall_us longer.
SpacerRun run(int64_t period_us, int64_t refresh_us, int64_t extra_us, bool space, int stall_every = 0, int64_t stall_us = 0)
{
    constexpr int kPictures = 6000;
    PictureSpacer spacer;
    std::mt19937 random(1);
    std::uniform_int_distribution<int64_t> extra(0, extra_us);
    SpacerRun result;
    int64_t free_us = 0;
    int64_t last_refresh = -1;
    double held_ms = 0;
    for (int i = 0; i < kPictures; i++)
    {
        const int64_t started = 1'000'000 + i * period_us;
        int64_t finished = started + kDecodingUs + extra(random);
        if (stall_every > 0 && i % stall_every == stall_every - 1)
        {
            finished += stall_us;
        }
        const int64_t now = std::max(finished, free_us);
        const int64_t release = space ? spacer.releaseTime(started, now, refresh_us) : now;
        CHECK(release >= now);
        spacer.onReleased(release);
        free_us = release;
        const double held = static_cast<double>(release - finished) / 1000.0;
        held_ms += held;
        result.longest_held_ms = std::max(result.longest_held_ms, held);
        // A picture is seen unless the next one comes before the refresh.
        const int64_t refresh = release / kRefreshUs;
        result.shown += refresh != last_refresh ? 1 : 0;
        last_refresh = refresh;
    }
    result.shown = result.shown * 100 / kPictures;
    result.mean_held_ms = held_ms / kPictures;
    return result;
}

}

TEST(PictureSpacer, ShowsUnevenPictures)
{
    const SpacerRun before = run(16'667, kRefreshUs, 20'000, false);
    const SpacerRun after = run(16'667, kRefreshUs, 20'000, true);
    printf("uneven by 20 ms: %d %% shown, spaced %d %%, held %.1f ms, at most %.1f ms\n", before.shown, after.shown, after.mean_held_ms, after.longest_held_ms);
    CHECK(before.shown < 90);
    CHECK(after.shown >= 98);
    CHECK(after.mean_held_ms < 5.0);
}

TEST(PictureSpacer, LeavesEvenPicturesAlone)
{
    const SpacerRun after = run(16'667, kRefreshUs, 1'000, true);
    CHECK_EQ(after.shown, 100);
    CHECK(after.mean_held_ms < 0.01);
}

TEST(PictureSpacer, NoLastingDelayAfterAGap)
{
    // Every 2 seconds a picture takes 60 ms longer, and the next ones come with it.
    const SpacerRun after = run(16'667, kRefreshUs, 1'000, true, 120, 60'000);
    printf("gaps of 60 ms: %d %% shown, held %.1f ms, at most %.1f ms\n", after.shown, after.mean_held_ms, after.longest_held_ms);
    CHECK(after.shown >= 97);
    CHECK(after.mean_held_ms < 4.0);
    // Two of them wait for the gap itself.
    CHECK(after.longest_held_ms < 60.0);
}

TEST(PictureSpacer, HoldsNothingWhenTheDisplayIsNotFaster)
{
    // 60 pictures per second on a 60 Hz display, 120 on a 72 Hz display, and an unknown display.
    CHECK_EQ(run(16'667, 16'667, 0, true).longest_held_ms, 0.0);
    const SpacerRun fast = run(8'333, kRefreshUs, 0, true);
    CHECK_EQ(fast.longest_held_ms, 0.0);
    const SpacerRun unknown = run(16'667, 0, 10'000, true);
    const SpacerRun without = run(16'667, 0, 10'000, false);
    CHECK_EQ(unknown.shown, without.shown);
}
