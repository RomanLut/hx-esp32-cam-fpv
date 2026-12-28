#include "test_framework.h"

#include <algorithm>
#include <random>
#include <utility>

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
    int64_t before = 0;
    int64_t last_refresh = -1;
    int64_t last_release = 0;
    double held_ms = 0;
    for (int i = 0; i < kPictures; i++)
    {
        const int64_t started = 1'000'000 + i * period_us;
        int64_t finished = started + kDecodingUs + extra(random);
        if (stall_every > 0 && i % stall_every == stall_every - 1)
        {
            finished += stall_us;
        }
        finished = std::max(finished, before);
        before = finished;
        const int64_t release = space ? spacer.releaseTime(started, finished, {refresh_us, 0}) : finished;
        CHECK(release >= last_release);
        CHECK(release >= finished);
        last_release = release;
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

namespace
{

//===================================================================================
//===================================================================================
// Percent of the pictures that a compositor shows which takes the newest one at fixed moments of a display with the same
// rate, and their mean time from the start of the decoding until then. Every late_every-th picture is up to 12 ms late.
std::pair<double, double> runAtTheSameRate(double fps, int64_t refresh_us, int late_every, bool space)
{
    constexpr int kPictures = 20000;
    PictureSpacer spacer;
    std::mt19937 random(1);
    std::uniform_int_distribution<int64_t> usual(0, 3'000);
    std::uniform_int_distribution<int64_t> late(0, 12'000);
    // The way to the compositor.
    std::uniform_int_distribution<int64_t> way(300, 2'500);
    constexpr int64_t kTaken = 1'003'000;
    int64_t before = 0;
    int64_t last_release = 0;
    double waited_ms = 0;
    int shown = 0;
    int64_t last_refresh = 0;
    int64_t last_started = 0;
    for (int i = 0; i < kPictures; i++)
    {
        const auto started = 1'000'000 + static_cast<int64_t>(i * 1e6 / fps);
        const int64_t extra = usual(random) + (late_every > 0 && i % late_every == 0 ? late(random) : 0);
        const int64_t finished = std::max(before, started + kDecodingUs + extra);
        before = finished;
        // The runtime tells a moment of a refresh that is still to come.
        const int64_t told = kTaken + ((finished - kTaken) / refresh_us + 2) * refresh_us;
        const int64_t release = space ? spacer.releaseTime(started, finished, {refresh_us, told}) : finished;
        CHECK(release >= last_release);
        CHECK(release >= finished);
        CHECK(release - finished < 2 * refresh_us);
        last_release = release;
        const int64_t refresh = (release + way(random) - kTaken + refresh_us - 1) / refresh_us;
        if (i > 0 && refresh != last_refresh)
        {
            shown++;
            waited_ms += static_cast<double>(kTaken + last_refresh * refresh_us - last_started) / 1000.0;
        }
        last_refresh = refresh;
        last_started = started;
    }
    return {100.0 * shown / kPictures, waited_ms / shown};
}

}

// The clocks of the camera and of the display are never quite equal. The 60 Hz of an Oculus Go are 59.86.
TEST(PictureSpacer, ShowsAllPicturesAtTheSameRate)
{
    for (const auto& [fps, refresh_us] : {std::pair{60.0, 16'706}, std::pair{60.0, 16'667}, std::pair{60.0 / 1.001, 16'667}, std::pair{60.0, 16'600}})
    {
        for (const int late_every : {0, 20})
        {
            const auto [before, before_ms] = runAtTheSameRate(fps, refresh_us, late_every, false);
            const auto [after, after_ms] = runAtTheSameRate(fps, refresh_us, late_every, true);
            printf("%.2f/s, refresh %d us, late every %d: %.1f %% shown after %.1f ms, spaced %.1f %% after %.1f ms\n", fps, refresh_us, late_every, before, before_ms, after, after_ms);
            CHECK(after > (late_every > 0 ? 98.5 : 99.6));
            // With equal clocks the pictures may happen to come at the best moment by themselves.
            CHECK(after > before - 0.5);
            CHECK(after_ms < before_ms + 17.0);
        }
    }
}
