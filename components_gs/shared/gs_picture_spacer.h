#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace gs::render
{

//===================================================================================
//===================================================================================
// Decides when a decoded live picture goes to a compositor that takes only the newest picture at each display refresh.
//
// Two pictures that arrive within one refresh are one picture on the display, even when the video has fewer pictures than
// the display has refreshes. The Avatar video leaves the air evenly (14 to 20 ms from picture to picture, at 60 per
// second), but a busy Oculus Go decodes some pictures later than others: 42 to 57 of 60 were shown at 72 Hz. A picture
// that comes too soon after the one before is therefore held until a refresh has passed. The time to hold gets shorter
// with every picture, as the display is faster than the video. All times are microseconds of one steady clock.
class PictureSpacer
{
public:
    // When to hand over a picture whose decoding began at started_us and is finished now: now_us or later.
    // refresh_us is 0 when it is not known.
    int64_t releaseTime(int64_t started_us, int64_t now_us, int64_t refresh_us);
    void onReleased(int64_t now_us);

private:
    static constexpr size_t kRemembered = 32;

    std::array<int64_t, kRemembered> m_finished_us = {};
    std::array<int64_t, kRemembered> m_decoding_us = {};
    size_t m_pictures = 0;
    int64_t m_last_release_us = 0;
};

}
