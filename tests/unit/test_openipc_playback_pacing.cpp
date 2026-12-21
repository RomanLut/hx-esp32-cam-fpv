#include "test_framework.h"

#include "openipc_playback_pacing.h"

using gs::openipc::playbackPacingDelayUs;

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
