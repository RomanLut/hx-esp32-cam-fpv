#pragma once

#include <cstdint>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Wall-clock delay (microseconds) before showing a picture at pts_us during playback:
// the time since the pacing base advanced by (pts - base_pts) / speed. Speed 0 (paused)
// or below never waits; the caller holds pictures while paused.
inline int64_t playbackPacingDelayUs(int64_t pts_us, int64_t base_pts_us, int64_t base_wall_us, int64_t now_us, int speed)
{
    if (speed <= 0)
    {
        return 0;
    }
    return base_wall_us + (pts_us - base_pts_us) / speed - now_us;
}

}
