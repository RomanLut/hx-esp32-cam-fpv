#include "gs_compositor_pacer.h"

#include <algorithm>

namespace gs::render
{

namespace
{
// GPU work left after the swap: the compositor takes a frame only once it is rendered.
constexpr int64_t kRenderFinishNs = 1'000'000;
// Older reports do not predict the current latch phase (the display was idle).
constexpr int64_t kLatchValidNs = 100'000'000;
// Frames whose time never arrives (surface hidden) must not accumulate.
constexpr size_t kMaxUnreported = 8;
}

//===================================================================================
//===================================================================================
// Forgets all frames and timing (new surface).
void CompositorPacer::reset()
{
    m_frame_ids.clear();
    m_submit_ns.clear();
    m_interval_ns = 0;
    m_last_latch_ns = 0;
}

//===================================================================================
//===================================================================================
// Sets the compositor period; implausible values (outside 20..500 Hz) disable skipping.
void CompositorPacer::setInterval(int64_t interval_ns)
{
    m_interval_ns = (interval_ns >= 2'000'000 && interval_ns <= 50'000'000) ? interval_ns : 0;
}

//===================================================================================
//===================================================================================
// Remembers a swapped frame until its latch time is reported.
void CompositorPacer::onSubmitted(uint64_t frame_id, int64_t now_ns)
{
    m_frame_ids.push_back(frame_id);
    m_submit_ns.push_back(now_ns);
    if (m_frame_ids.size() > kMaxUnreported)
    {
        m_frame_ids.pop_front();
        m_submit_ns.pop_front();
    }
}

//===================================================================================
//===================================================================================
// Takes a reported latch time as the new phase reference and drops the frames it settles.
void CompositorPacer::onLatched(uint64_t frame_id, int64_t latch_ns)
{
    m_last_latch_ns = std::max(m_last_latch_ns, latch_ns);
    while (!m_frame_ids.empty() && m_frame_ids.front() <= frame_id)
    {
        m_frame_ids.pop_front();
        m_submit_ns.pop_front();
    }
}

//===================================================================================
//===================================================================================
// Assigns every unreported frame the first free latch after it is ready, starting from the
// last reported latch. A frame swapped now queues if the latch it could make on its own is
// already assigned. "The last frame is not taken yet" alone is not enough: a frame swapped
// just before that latch cannot make it anyway, and would be skipped for nothing (every
// second one at that phase).
bool CompositorPacer::wouldQueue(int64_t now_ns) const
{
    if (m_interval_ns == 0 || m_last_latch_ns == 0 || m_frame_ids.empty() ||
        now_ns - m_last_latch_ns > kLatchValidNs)
    {
        return false;
    }
    // Latches are numbered in intervals from the last reported one.
    const auto first_possible_latch = [this](int64_t submit_ns)
    {
        const int64_t ready_after_ns = std::max<int64_t>(0, submit_ns + kRenderFinishNs - m_last_latch_ns);
        return (ready_after_ns + m_interval_ns - 1) / m_interval_ns;
    };
    int64_t latch = 0;
    for (const int64_t submit_ns : m_submit_ns)
    {
        latch = std::max(latch + 1, first_possible_latch(submit_ns));
    }
    return latch >= first_possible_latch(now_ns);
}

}
