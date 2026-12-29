#include "test_framework.h"

#include <string>

#include "gs_mp4_playback.h"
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

namespace
{

//===================================================================================
//===================================================================================
// An MP4 player whose file has three pictures. Notes the speeds that it is asked to play at.
class FakeMp4Backend final : public IMp4PlaybackBackend
{
public:
    std::string error;
    std::vector<int> speeds;
    std::function<void()> press_keys;

    std::string playMp4(const std::string& /* path */, const Mp4PlaybackControl& control) override
    {
        speeds.push_back(control.speed());
        press_keys();
        speeds.push_back(control.speed());
        for (uint32_t frame = 1; frame <= 3; frame++)
        {
            control.progress(frame * 20, 60, frame, control.speed());
        }
        return error;
    }
};

//===================================================================================
//===================================================================================
// The manager of a platform without its thread.
class FakeMp4PlaybackManager final : public Mp4PlaybackManager
{
public:
    bool startPlayback(const RecordingEntry& entry) override
    {
        beginFile(entry.extension == "mp4");
        PlaybackStatus status = {};
        status.active = true;
        setStatus(status);
        runMp4File(entry.path);
        return true;
    }

    void stopPlayback() override
    {
        endFile();
        setStatus(PlaybackStatus{});
    }

    int speed() const
    {
        return speedMultiplier();
    }

private:
    void submitPlaybackFrame(const std::vector<uint8_t>& /* jpeg_frame */, uint32_t /* current_frame */) override
    {
    }

    void logPlaybackFailure(const std::string& /* message */) override
    {
    }
};

}

TEST(PlaybackProgress, UsesMp4TimeAndAviFrames)
{
    PlaybackStatus status;
    status.current_frame = 15;
    status.current_ms = 250;
    CHECK_EQ(status.progress(), 0.0f);
    status.total_ms = 1000;
    CHECK_EQ(status.progress(), 0.25f);
    status.speed_multiplier = 0;
    status.current_ms = 750;
    CHECK_EQ(status.progress(), 0.75f);
    status.current_ms = 1100;
    CHECK_EQ(status.progress(), 1.0f);
    status.total_frames = 30;
    CHECK_EQ(status.progress(), 0.5f);
}

TEST(Mp4Playback, NeverBackwardsAndStillAtTheEnd)
{
    FakeMp4PlaybackManager playback;
    FakeMp4Backend backend;
    playback.setMp4Backend(&backend);
    backend.press_keys = [&playback]()
    {
        for (int n = 0; n < 5; n++)
        {
            playback.decreaseSpeed();
        }
    };
    RecordingEntry entry;
    entry.extension = "mp4";
    playback.startPlayback(entry);
    CHECK((backend.speeds == std::vector<int>{1, 0}));
    // The last picture stays, and no key starts anything.
    CHECK(playback.status().active);
    CHECK(!playback.status().broken);
    CHECK_EQ(playback.status().current_frame, 3u);
    CHECK(playback.status().at_end);
    CHECK_EQ(playback.status().progress(), 1.0f);
    playback.increaseSpeed();
    CHECK_EQ(playback.speed(), 0);
}

TEST(Mp4Playback, TellsWhatIsWrong)
{
    FakeMp4PlaybackManager playback;
    RecordingEntry entry;
    entry.extension = "mp4";
    playback.startPlayback(entry);
    CHECK_EQ(playback.status().message, std::string("mp4_not_supported"));
    FakeMp4Backend backend;
    backend.press_keys = []() {};
    backend.error = "bad_file";
    playback.setMp4Backend(&backend);
    playback.startPlayback(entry);
    CHECK(playback.status().broken);
    CHECK_EQ(playback.status().message, std::string("bad_file"));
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
