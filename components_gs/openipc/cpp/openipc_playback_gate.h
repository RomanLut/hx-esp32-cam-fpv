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

    // Returns true when the picture is to be shown now, false when the playback ends. The second flag ends it too.
    bool wait(int64_t pts_us, const std::atomic<bool>* output_stop = nullptr)
    {
        for (;;)
        {
            if (m_control.stop->load() || (output_stop != nullptr && output_stop->load()))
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
            show(pts_us, speed);
            return true;
        }
    }

private:
    static constexpr auto kPollSlice = std::chrono::milliseconds(10);

    static int64_t nowUs()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void show(int64_t pts_us, int speed)
    {
        m_frames++;
        m_control.progress(static_cast<uint32_t>((pts_us - m_first_pts_us) / 1000), m_total_ms, m_frames, speed);
    }

    const Mp4PlaybackControl& m_control;
    const uint32_t m_total_ms;
    int64_t m_first_pts_us = -1;
    int64_t m_base_pts_us = -1;
    int64_t m_base_wall_us = 0;
    int m_speed = 1;
    uint32_t m_frames = 0;
};

}
