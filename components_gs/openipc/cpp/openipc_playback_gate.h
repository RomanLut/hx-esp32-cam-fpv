#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "gs_mp4_playback.h"
#include "openipc_playback_pacing.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Holds the pictures of an MP4 playback back until it is their time at the selected speed, and while it is paused.
// Only one thread at a time.
class PlaybackGate
{
public:
    PlaybackGate(const Mp4PlaybackControl& control, uint32_t total_ms)
        : m_control(control), m_total_ms(total_ms)
    {
    }

    // Show a seek target immediately even when paused. Resume timing from this picture.
    void jump(int64_t first_us, int64_t pts_us, uint32_t frame)
    {
        m_first_pts_us = first_us;
        m_base_pts_us = pts_us;
        m_base_wall_us = nowUs();
        m_speed = m_control.speed();
        m_frames = frame - 1;
        show(pts_us, m_speed);
    }

    // Whether a decoded picture is left out at the selected speed because the one before it is still on the display.
    // Showing every picture limited the Oculus Go to 78 per second: "2x" and "4x" of a 60 fps recording were 1.3x.
    bool drop(int64_t pts_us)
    {
        const int speed = m_control.speed();
        if (speed <= 1 || speed != m_speed || m_base_pts_us < 0 || pts_us - m_shown_pts_us >= speed * kLeastShownUs)
        {
            return false;
        }
        m_frames++;
        return true;
    }

    // Whether only the pictures that need no other one are to be decoded: at this speed the decoder was too slow for
    // all of them. Any thread.
    bool keyframesOnly() const
    {
        const int speed = m_control.speed();
        const int slow = m_slow_speed.load();
        return slow != 0 && speed >= slow;
    }

    // A stop or a pending seek interrupts the wait, including a paused single-step wait.
    bool wait(int64_t pts_us, const std::atomic<bool>* output_stop = nullptr)
    {
        for (;;)
        {
            if (m_control.stop->load() || (output_stop != nullptr && output_stop->load()) ||
                (m_control.seek_ms && m_control.seek_ms->load() != 0))
            {
                return false;
            }
            const int speed = m_control.speed();
            if (m_first_pts_us < 0)
            {
                m_first_pts_us = pts_us;
            }
            if (speed == 0)
            {
                // Paused: each step request shows one more picture.
                m_base_pts_us = -1;
                if (m_control.take_steps() > 0)
                {
                    show(pts_us, 0);
                    return true;
                }
                std::this_thread::sleep_for(kPollSlice);
                continue;
            }
            const int64_t now = nowUs();
            if (m_base_pts_us < 0 || speed != m_speed)
            {
                // Start, resume or speed change: this picture becomes the new time base.
                m_base_pts_us = pts_us;
                m_base_wall_us = now;
                m_speed = speed;
            }
            const int64_t delay_us = playbackPacingDelayUs(pts_us, m_base_pts_us, m_base_wall_us, now, speed);
            if (delay_us > 0)
            {
                // Sleep in slices so pause, speed changes and stop apply immediately.
                std::this_thread::sleep_for(std::min<std::chrono::microseconds>(std::chrono::microseconds(delay_us), kPollSlice));
                continue;
            }
            if (speed > 1 && !keyframesOnly() && now - m_base_wall_us >= kSpeedCheckUs &&
                (pts_us - m_base_pts_us) * 4 < (now - m_base_wall_us) * speed * 3)
            {
                // Less than three quarters of the selected speed. The time goes on from the next picture.
                m_slow_speed.store(speed);
                m_base_pts_us = -1;
            }
            show(pts_us, speed);
            return true;
        }
    }

private:
    static constexpr auto kPollSlice = std::chrono::milliseconds(10);
    // A little less than a refresh at 60 Hz, as the times in the file are not perfectly even.
    static constexpr int64_t kLeastShownUs = 15000;
    // The pictures that the decoder had finished before a change of the speed are used up by then.
    static constexpr int64_t kSpeedCheckUs = 500000;

    static int64_t nowUs()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void show(int64_t pts_us, int speed)
    {
        m_frames++;
        m_shown_pts_us = pts_us;
        m_control.progress(static_cast<uint32_t>((pts_us - m_first_pts_us) / 1000), m_total_ms, m_frames, speed);
    }

    const Mp4PlaybackControl& m_control;
    const uint32_t m_total_ms;
    int64_t m_first_pts_us = -1;
    int64_t m_base_pts_us = -1;
    int64_t m_base_wall_us = 0;
    int64_t m_shown_pts_us = 0;
    int m_speed = 1;
    // The lowest speed at which the decoder was too slow, 0 = none so far. Kept for the whole file.
    std::atomic<int> m_slow_speed = {0};
    uint32_t m_frames = 0;
};

}
