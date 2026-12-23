#pragma once

#include <cstdint>
#include <deque>

namespace gs::render
{

//===================================================================================
//===================================================================================
// Predicts when the Android compositor takes (latches) each swapped frame, so the renderer
// can skip a live video frame that would only wait behind an earlier one.
//
// The compositor takes one frame per display refresh. When video arrives at the refresh
// rate (120 fps on a 120 Hz screen) no refresh is ever free, so one late frame leaves a
// backlog that never drains: on a Galaxy S20 FE 2.3 frames were queued on average (19 ms),
// against 0.4 frames for 60 fps video. Skipping one frame empties the queue.
//
// Latch times are reported a few ms after the latch. Counting unreported frames instead of
// predicting would treat an already taken frame as queued and skip every second frame at
// some phases between video and display. All times are CLOCK_MONOTONIC nanoseconds.
class CompositorPacer
{
public:
    void reset();
    // Time between two compositor latches (one display refresh).
    void setInterval(int64_t interval_ns);
    // A frame was swapped (ids increase).
    void onSubmitted(uint64_t frame_id, int64_t now_ns);
    // The compositor reported the latch time of a frame. Earlier frames are done too:
    // taken before it, or replaced by it (vsync off).
    void onLatched(uint64_t frame_id, int64_t latch_ns);
    // Oldest..newest frames without a reported latch time.
    const std::deque<uint64_t>& unreportedFrames() const
    {
        return m_frame_ids;
    }
    // True if a frame swapped now would queue behind the last swapped one. False without
    // recent latch reports (nothing to predict from).
    bool wouldQueue(int64_t now_ns) const;

private:
    std::deque<uint64_t> m_frame_ids;
    std::deque<int64_t> m_submit_ns;
    int64_t m_interval_ns = 0;
    int64_t m_last_latch_ns = 0;
};

}
