#include "test_framework.h"

#include <deque>
#include <random>
#include <utility>

#include "gs_compositor_pacer.h"

using gs::render::CompositorPacer;

namespace
{

constexpr int64_t kMs = 1'000'000;
constexpr int64_t kInterval = 8'333'333;

//===================================================================================
//===================================================================================
// What the simulated video run ended with.
struct SimResult
{
    int skipped = 0;
    double mean_wait_ms = 0;
};

//===================================================================================
//===================================================================================
// A FIFO compositor that takes one frame per interval and reports it report_delay later,
// fed with video of the given period, phase and jitter. backlog frames are queued first.
SimResult simulate(int64_t period, int64_t phase, int64_t jitter, int backlog, bool pace)
{
    constexpr int64_t kReportDelay = 3 * kMs;
    constexpr int kFrames = 1200;
    CompositorPacer pacer;
    pacer.setInterval(kInterval);
    std::mt19937 random(1);
    std::uniform_int_distribution<int64_t> noise(-jitter, jitter);
    std::deque<std::pair<uint64_t, int64_t>> queue;
    std::deque<std::pair<uint64_t, int64_t>> reports;
    uint64_t id = 0;
    int64_t tick = 1000 * kMs;
    SimResult result;
    int64_t wait_sum = 0;
    int waits = 0;
    const int64_t start = tick + phase;
    const auto submit = [&](int64_t now)
    {
        queue.push_back({++id, now});
        pacer.onSubmitted(id, now);
    };
    for (int i = 0; i < backlog; i++)
    {
        submit(tick - kInterval / 2);
    }
    for (int n = 0; n < kFrames; n++)
    {
        const int64_t now = start + n * period + (jitter > 0 ? noise(random) : 0);
        for (; tick <= now; tick += kInterval)
        {
            if (!queue.empty() && queue.front().second + kMs <= tick)
            {
                wait_sum += tick - queue.front().second;
                waits++;
                reports.push_back({queue.front().first, tick});
                queue.pop_front();
            }
        }
        while (!reports.empty() && reports.front().second + kReportDelay <= now)
        {
            pacer.onLatched(reports.front().first, reports.front().second);
            reports.pop_front();
        }
        if (pace && pacer.wouldQueue(now))
        {
            result.skipped++;
            continue;
        }
        submit(now);
    }
    result.mean_wait_ms = static_cast<double>(wait_sum) / waits / kMs;
    return result;
}

}

//===================================================================================
//===================================================================================
// 60 fps video never fills the queue: nothing may be skipped at any phase.
TEST(CompositorPacer, KeepsEvery60FpsFrame)
{
    for (int64_t phase = 0; phase < kInterval; phase += kMs / 2)
    {
        CHECK_EQ(simulate(2 * kInterval, phase, kMs, 0, true).skipped, 0);
    }
}

//===================================================================================
//===================================================================================
// 120 fps without a backlog: a frame that was taken but not yet reported (phases right
// after a latch) must not count as queued, or every second frame would be skipped.
TEST(CompositorPacer, KeepsSteady120FpsAtEveryPhase)
{
    for (int64_t phase = 0; phase < kInterval; phase += kMs / 2)
    {
        CHECK(simulate(kInterval, phase, 0, 0, true).skipped <= 2);
    }
}

//===================================================================================
//===================================================================================
// A backlog at 120 fps stays forever without skipping and costs only as many frames as it
// holds with it.
TEST(CompositorPacer, DrainsBacklogOnce)
{
    const SimResult plain = simulate(kInterval, 3 * kMs, 0, 3, false);
    const SimResult paced = simulate(kInterval, 3 * kMs, 0, 3, true);
    CHECK(plain.mean_wait_ms > 16.0);
    CHECK(paced.mean_wait_ms < 8.5);
    CHECK(paced.skipped >= 1 && paced.skipped <= 3);
}

//===================================================================================
//===================================================================================
// Wi-Fi jitter: the queue stays short and most frames are still shown.
TEST(CompositorPacer, JitterKeepsQueueShort)
{
    for (int64_t phase = 0; phase < kInterval; phase += kMs)
    {
        const SimResult paced = simulate(kInterval, phase, 3 * kMs, 2, true);
        CHECK(paced.mean_wait_ms < 9.5);
        CHECK(paced.skipped < 1200 / 3);
    }
}

//===================================================================================
//===================================================================================
// Without timing data, or with only old data, nothing is skipped.
TEST(CompositorPacer, NoSkipWithoutTiming)
{
    CompositorPacer pacer;
    pacer.onSubmitted(1, 1000 * kMs);
    CHECK(!pacer.wouldQueue(1000 * kMs));
    pacer.setInterval(kInterval);
    pacer.onSubmitted(2, 1000 * kMs);
    CHECK(!pacer.wouldQueue(1000 * kMs));
    pacer.onLatched(1, 1002 * kMs);
    CHECK(pacer.wouldQueue(1003 * kMs));
    CHECK(!pacer.wouldQueue(1200 * kMs));
    pacer.setInterval(0);
    CHECK(!pacer.wouldQueue(1003 * kMs));
}
