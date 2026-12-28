#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace gs::render
{

//===================================================================================
//===================================================================================
// The refreshes of a display, in microseconds of the steady clock.
struct DisplayRefresh
{
    // From one refresh to the next, 0 when it is not known.
    int64_t period_us = 0;
    // One of the moments at which the compositor takes a picture. 0 when it is not known, or when no picture is to wait for
    // a refresh of its own.
    int64_t taken_us = 0;
};

//===================================================================================
//===================================================================================
// Decides when a decoded live picture goes to a compositor that takes only the newest picture at each display refresh.
//
// Two pictures that arrive within one refresh are one picture on the display, even when the video has fewer pictures than
// the display has refreshes. The Avatar video leaves the air evenly (14 to 20 ms from picture to picture, at 60 per
// second), but a busy Oculus Go decodes some pictures later than others: 42 to 57 of 60 were shown at 72 Hz.
//
// On a display that is faster than the video, a picture that comes too soon after the one before is held until a refresh
// has passed. The time to hold gets shorter with every picture.
//
// On a display as fast as the video it would never get shorter. With Auto / Even motion every picture gets a refresh of its own and is
// handed over shortly before the compositor takes it. A late picture moves all later ones by a refresh. When none of them
// needs that any more, one picture is given up to be faster again. Without this 44 to 58 of 60 were shown at 60 Hz.
class PictureSpacer
{
public:
    // When to hand over a picture whose decoding began at started_us and is finished now: now_us or later, and never before
    // the last one. Of two pictures with the same time only the second one is seen. To be asked as soon as a picture is
    // finished, also while others are held.
    int64_t releaseTime(int64_t started_us, int64_t now_us, const DisplayRefresh& refresh);

private:
    static constexpr size_t kRemembered = 32;
    static constexpr size_t kHolds = 64;

    int64_t inOwnRefresh(int64_t now_us, const DisplayRefresh& refresh);

    std::array<int64_t, kRemembered> m_finished_us = {};
    std::array<int64_t, kRemembered> m_decoding_us = {};
    size_t m_pictures = 0;
    int64_t m_last_release_us = 0;
    std::array<int64_t, kHolds> m_holds_us = {};
    size_t m_held = 0;
};

}
