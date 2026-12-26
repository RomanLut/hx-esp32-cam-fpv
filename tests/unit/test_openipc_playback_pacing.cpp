#include "test_framework.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "openipc_playback_gate.h"
#include "openipc_playback_pacing.h"

using gs::openipc::PlaybackGate;
using gs::openipc::playbackPacingDelayUs;

namespace
{

//===================================================================================
//===================================================================================
// The keys of a playback, and what it reports.
struct FakeControl
{
    std::atomic<bool> stop = {false};
    std::atomic<int> speed = {1};
    std::atomic<int> steps = {0};
    uint32_t shown_ms = 0;
    uint32_t frames = 0;
    Mp4PlaybackControl control;

    FakeControl()
    {
        control.stop = &stop;
        control.speed = [this]() { return speed.load(); };
        control.take_steps = [this]() { return steps.exchange(0); };
        control.progress = [this](uint32_t current_ms, uint32_t, uint32_t frame, int)
        {
            shown_ms = current_ms;
            frames = frame;
        };
    }
};

//===================================================================================
//===================================================================================
// Runs the gate for pictures 100 ms apart and returns the real time in ms.
int64_t timeOf(PlaybackGate& gate, int first, int count)
{
    const auto begin = std::chrono::steady_clock::now();
    for (int n = first; n < first + count; n++)
    {
        gate.wait(5000000 + n * 100000);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
}

}

TEST(OpenIpcPlaybackGate, KeepsTheTimeOfTheFileAtEverySpeed)
{
    FakeControl keys;
    PlaybackGate gate(keys.control, 1000);
    const int64_t normal = timeOf(gate, 0, 4);
    CHECK(normal >= 300 && normal < 400);
    // The time counts from the first picture, whatever its timestamp is.
    CHECK_EQ(keys.shown_ms, 300u);
    keys.speed = 4;
    // The first one at the new speed is shown at once.
    const int64_t fast = timeOf(gate, 4, 5);
    CHECK(fast >= 100 && fast < 200);
    CHECK_EQ(keys.frames, 9u);
}

TEST(OpenIpcPlaybackGate, PauseHoldsUntilAStepOrTheStop)
{
    FakeControl keys;
    keys.speed = 0;
    PlaybackGate gate(keys.control, 1000);
    std::atomic<int> shown = {0};
    std::atomic<bool> ended = {false};
    std::thread player([&]
    {
        for (int n = 0; gate.wait(n * 20000); n++)
        {
            shown++;
        }
        ended = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(shown.load(), 0);
    keys.steps = 1;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(shown.load(), 1);
    CHECK(!ended.load());
    keys.stop = true;
    player.join();
    CHECK_EQ(shown.load(), 1);
}

TEST(OpenIpcPlaybackPacing, RealTime)
{
    // Base: pts 1 s shown at wall 10 s. pts 1.5 s is due at wall 10.5 s.
    CHECK_EQ(playbackPacingDelayUs(1500000, 1000000, 10000000, 10000000, 1), 500000);
    CHECK_EQ(playbackPacingDelayUs(1500000, 1000000, 10000000, 10400000, 1), 100000);
    // Late pictures get a negative delay (shown at once).
    CHECK_EQ(playbackPacingDelayUs(1500000, 1000000, 10000000, 10600000, 1), -100000);
}

TEST(OpenIpcPlaybackPacing, FasterSpeedsShortenTheWait)
{
    CHECK_EQ(playbackPacingDelayUs(2000000, 0, 0, 0, 2), 1000000);
    CHECK_EQ(playbackPacingDelayUs(2000000, 0, 0, 0, 4), 500000);
}

TEST(OpenIpcPlaybackPacing, PausedNeverWaits)
{
    CHECK_EQ(playbackPacingDelayUs(2000000, 0, 0, 0, 0), 0);
    CHECK_EQ(playbackPacingDelayUs(2000000, 0, 0, 0, -1), 0);
}
