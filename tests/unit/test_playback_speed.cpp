#include "test_framework.h"

#include <string>

#include "gs_playback_manager.h"

namespace
{

//===================================================================================
//===================================================================================
// Playback manager without a worker: exposes the speed bounds that a platform manager
// sets for a format that cannot play backwards or has reached its end.
class FakePlaybackManager final : public PlaybackManager
{
public:
    int min_index = 0;
    int max_index = static_cast<int>(kPlaybackSpeeds.size()) - 1;

    bool startPlayback(const RecordingEntry& /* entry */) override
    {
        PlaybackStatus status = {};
        status.active = true;
        status.speed_multiplier = speedMultiplier();
        setStatus(status);
        return true;
    }

    void stopPlayback() override
    {
        setStatus(PlaybackStatus{});
    }

    int speed() const
    {
        return speedMultiplier();
    }

    // The worker reached the end: like AndroidPlaybackManager after an MP4, nothing can
    // play forward any more.
    void workerEnded()
    {
        max_index = kPlaybackStoppedSpeedIndex;
        holdLastPicture();
    }

    void workerFailed(const std::string& message)
    {
        max_index = kPlaybackStoppedSpeedIndex;
        markBroken(message);
    }

private:
    int minSpeedIndex() const override
    {
        return min_index;
    }

    int maxSpeedIndex() const override
    {
        return max_index;
    }

    void submitPlaybackFrame(const std::vector<uint8_t>& /* jpeg_frame */, uint32_t /* current_frame */) override
    {
    }
};

}

TEST(PlaybackSpeed, ReverseAndForwardSpeedsWithinTheTable)
{
    FakePlaybackManager playback;
    playback.startPlayback(RecordingEntry{});
    CHECK_EQ(playback.speed(), 1);
    for (int i = 0; i < 10; i++)
    {
        playback.increaseSpeed();
    }
    CHECK_EQ(playback.speed(), 8);
    for (int i = 0; i < 10; i++)
    {
        playback.decreaseSpeed();
    }
    CHECK_EQ(playback.speed(), -8);
}

TEST(PlaybackSpeed, EndedPlaybackStaysPaused)
{
    // An MP4 (no reverse speeds) played at 2x to its end.
    FakePlaybackManager playback;
    playback.min_index = 4;
    playback.startPlayback(RecordingEntry{});
    playback.increaseSpeed();
    CHECK_EQ(playback.speed(), 2);
    playback.workerEnded();
    CHECK_EQ(playback.speed(), 0);
    CHECK_EQ(playback.status().speed_multiplier, 0);
    CHECK_EQ(playback.status().message.rfind("0x ", 0), 0u);
    playback.increaseSpeed();
    CHECK_EQ(playback.speed(), 0);
    CHECK_EQ(playback.status().speed_multiplier, 0);
    playback.togglePaused();
    CHECK_EQ(playback.speed(), 0);
    playback.decreaseSpeed();
    CHECK_EQ(playback.speed(), 0);
}

TEST(PlaybackSpeed, BrokenPlaybackKeepsItsErrorAtZeroSpeed)
{
    FakePlaybackManager playback;
    playback.min_index = 4;
    playback.startPlayback(RecordingEntry{});
    CHECK_EQ(playback.speed(), 1);
    playback.workerFailed("decoder_failed");
    CHECK(playback.status().broken);
    CHECK_EQ(playback.status().speed_multiplier, 0);
    // Speed keys neither start anything nor replace the error text.
    playback.increaseSpeed();
    playback.togglePaused();
    CHECK_EQ(playback.speed(), 0);
    CHECK_EQ(playback.status().message, std::string("decoder_failed"));
}
