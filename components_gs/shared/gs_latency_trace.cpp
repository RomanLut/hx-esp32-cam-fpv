#include "gs_latency_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "Log.h"
#include "gs_mean_time.h"

namespace gs::latency
{
namespace
{

constexpr size_t kSlotCount = 64;
constexpr auto kSummaryPeriod = std::chrono::seconds(2);

enum Stage : size_t
{
    StageRxSpan,
    StageRxQueue,
    StageDequeueToComplete,
    StageDecodeWait,
    StageDecode,
    StageRenderWait,
    StageRender,
    StageBlitWait,
    StageCompositor,
    StageRenderToDisplay,
    StageTotal,
    StageCount
};

constexpr std::array<const char*, StageCount> kStageNames = {
    "rx_span", "rx_queue", "deq>complete", "dec_wait", "decode", "rnd_wait", "render", "blit_wait", "compositor", "render>display", "TOTAL"
};

//===================================================================================
//===================================================================================
// Timestamps of one frame on its way through the GS. A slot is reused for frame_id + N *
// kSlotCount; `valid` guards against reading a stale frame's timestamps.
struct FrameSlot
{
    bool valid = false;
    uint32_t frame_id = 0;
    bool complete = false;
    bool decode_started = false;
    bool decode_ended = false;
    bool render_started = false;
    bool render_ended = false;
    bool displayed = false;
    TimePoint first_rx{};
    TimePoint last_rx{};
    TimePoint last_dequeue{};
    TimePoint complete_tp{};
    TimePoint decode_start_tp{};
    TimePoint decode_end_tp{};
    TimePoint render_start_tp{};
    TimePoint render_end_tp{};
};

std::mutex g_mutex;
std::array<FrameSlot, kSlotCount> g_slots;
std::array<std::vector<float>, StageCount> g_window;
uint32_t g_window_completed = 0;
uint32_t g_window_displayed = 0;
uint32_t g_window_draws = 0;
TimePoint g_window_start{};
bool g_window_started = false;

std::atomic<bool> g_has_rendered{false};
std::atomic<uint32_t> g_rendered_frame_id{0};

// Frame marked as shown last, or negative, and how many there were.
std::atomic<int64_t> g_last_shown{-1};
std::atomic<uint32_t> g_shown_frames{0};

// When the last frames were received, for the modes without a trace: the frame in the upper half, the time in microseconds in
// the lower one. Zero is a free place. The time wraps, but no frame is that old.
std::array<std::atomic<uint64_t>, kSlotCount> g_received{};
gs::MeanTime g_received_to_display;

//===================================================================================
//===================================================================================
// Returns the slot of frame_id if it currently tracks that frame, otherwise nullptr.
FrameSlot* findSlotLocked(uint32_t frame_id)
{
    FrameSlot& slot = g_slots[frame_id % kSlotCount];
    if (!slot.valid || slot.frame_id != frame_id)
    {
        return nullptr;
    }
    return &slot;
}

//===================================================================================
//===================================================================================
// Milliseconds between two time points as float.
float msBetween(TimePoint from, TimePoint to)
{
    return std::chrono::duration<float, std::milli>(to - from).count();
}

//===================================================================================
//===================================================================================
// The lower half of an entry of g_received.
uint32_t microseconds(TimePoint tp)
{
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count());
}

//===================================================================================
//===================================================================================
// Returns the value at quantile q (0..1) of an already sorted vector.
float quantileSorted(const std::vector<float>& sorted, float q)
{
    if (sorted.empty())
    {
        return 0.0f;
    }
    const size_t index = std::min(sorted.size() - 1, static_cast<size_t>(q * static_cast<float>(sorted.size() - 1) + 0.5f));
    return sorted[index];
}

//===================================================================================
//===================================================================================
// Logs median / p95 / max of every stage collected in the current window and resets it.
void flushSummaryLocked(TimePoint now)
{
    const float window_s = std::chrono::duration<float>(now - g_window_start).count();
    std::string text = fmt::format("LATENCY {:.1f}s complete={} displayed={} draws={} (med/p95/max ms)",
                                   window_s, g_window_completed, g_window_displayed, g_window_draws);
    for (size_t stage = 0; stage < StageCount; stage++)
    {
        std::vector<float>& values = g_window[stage];
        std::sort(values.begin(), values.end());
        text += fmt::format(" | {} {:.1f}/{:.1f}/{:.1f}",
                            kStageNames[stage],
                            quantileSorted(values, 0.5f),
                            quantileSorted(values, 0.95f),
                            values.empty() ? 0.0f : values.back());
        values.clear();
    }
    LOGI("{}", text);
    g_window_completed = 0;
    g_window_displayed = 0;
    g_window_draws = 0;
    g_window_start = now;
}

}

//===================================================================================
//===================================================================================
// Records the arrival of one video packet of frame_id. The first call for a frame starts
// its slot; later calls move last_rx forward. rx_tp is when the radio layer handed the
// packet over (for FEC-restored or reordered parts: when the packet that released them
// arrived, which is when the data became usable); dequeue_tp is when the runtime thread
// took that packet from its RX queue.
void markVideoPart(uint32_t frame_id, TimePoint rx_tp, TimePoint dequeue_tp)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    FrameSlot& slot = g_slots[frame_id % kSlotCount];
    if (!slot.valid || slot.frame_id != frame_id)
    {
        slot = FrameSlot{};
        slot.valid = true;
        slot.frame_id = frame_id;
        slot.first_rx = rx_tp;
    }
    slot.last_rx = rx_tp;
    slot.last_dequeue = dequeue_tp;
}

//===================================================================================
//===================================================================================
// Records that the frame was assembled from its last part.
void markFrameComplete(uint32_t frame_id, TimePoint tp)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    FrameSlot* slot = findSlotLocked(frame_id);
    if (slot == nullptr || slot->complete)
    {
        return;
    }
    slot->complete = true;
    slot->complete_tp = tp;
    g_window_completed++;
}

//===================================================================================
//===================================================================================
// Records that the JPEG decoder worker took the frame from its input queue.
void markDecodeStart(uint32_t frame_id, TimePoint tp)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    FrameSlot* slot = findSlotLocked(frame_id);
    if (slot == nullptr || !slot->complete || slot->decode_started)
    {
        return;
    }
    slot->decode_started = true;
    slot->decode_start_tp = tp;
}

//===================================================================================
//===================================================================================
// Records that decoded pixels are ready and about to be handed to the renderer.
void markDecodeEnd(uint32_t frame_id, TimePoint tp)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    FrameSlot* slot = findSlotLocked(frame_id);
    if (slot == nullptr || !slot->decode_started || slot->decode_ended)
    {
        return;
    }
    slot->decode_ended = true;
    slot->decode_end_tp = tp;
}

//===================================================================================
//===================================================================================
// Records that the render thread started uploading the frame's pixels.
void markRenderStart(uint32_t frame_id, TimePoint tp)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    FrameSlot* slot = findSlotLocked(frame_id);
    if (slot == nullptr || !slot->decode_ended || slot->render_started)
    {
        return;
    }
    slot->render_started = true;
    slot->render_start_tp = tp;
}

//===================================================================================
//===================================================================================
// Records that the frame was drawn into the output (CPU side: commands issued and
// flushed; the GPU may still be executing them). Also publishes the frame as the one
// the renderer texture now holds, for the headset compositor. Every renderer draw
// calls this (redraws of the same frame too), which gives the logged draws count.
void markRenderEnd(uint32_t frame_id, TimePoint tp)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_window_draws++;
        FrameSlot* slot = findSlotLocked(frame_id);
        if (slot != nullptr && slot->render_started && !slot->render_ended)
        {
            slot->render_ended = true;
            slot->render_end_tp = tp;
        }
    }
    markRendered(frame_id);
}

//===================================================================================
//===================================================================================
// Publishes the newest frame that the headset compositor can take. Direct video has its own surface: a frame
// is there before the text over it is drawn, so waiting for markRenderEnd() would count frames as lost that
// were on the display.
void markRendered(uint32_t frame_id)
{
    g_rendered_frame_id.store(frame_id);
    g_has_rendered.store(true);
}

//===================================================================================
//===================================================================================
// Returns the frame id the renderer last drew, for the compositor's displayed mark.
bool renderedFrameId(uint32_t& frame_id)
{
    if (!g_has_rendered.load())
    {
        return false;
    }
    frame_id = g_rendered_frame_id.load();
    return true;
}

//===================================================================================
//===================================================================================
// Counts a frame that is on the display. Repeated calls for the same frame count once. For display paths that
// cannot give the times markDisplayed() needs; that one calls this itself.
void markShown(uint32_t frame_id)
{
    if (g_last_shown.exchange(frame_id) != static_cast<int64_t>(frame_id))
    {
        g_shown_frames.fetch_add(1);
    }
}

//===================================================================================
//===================================================================================
// Number of frames shown since the start. It wraps, so only differences are of use.
uint32_t shownFrames()
{
    return g_shown_frames.load();
}

//===================================================================================
//===================================================================================
// Notes when the last data of a frame came. For the modes without a trace, and without a lock: the Analog mode calls it
// on the thread that must not be late.
void markReceived(uint32_t frame_id, TimePoint tp)
{
    g_received[frame_id % kSlotCount] = (static_cast<uint64_t>(frame_id) << 32) | microseconds(tp);
}

//===================================================================================
//===================================================================================
// Mean time in milliseconds from markReceived() to the display, of the frames shown since the last call. Empty when
// there was none, or when the way to the display does not tell its time (markShown() only).
std::optional<float> takeReceivedToDisplay()
{
    return g_received_to_display.take();
}

//===================================================================================
//===================================================================================
// Records the first time the frame was sampled for display (later samples of the same
// frame are ignored), adds its stage durations to the window and logs the summary once
// per kSummaryPeriod. Only frames that went through every stage are counted.
void markDisplayed(uint32_t frame_id, TimePoint blit_tp, TimePoint display_tp)
{
    markShown(frame_id);
    uint64_t received = g_received[frame_id % kSlotCount];
    // Only the first time counts, a frame may be on the display for several refreshes.
    if (received != 0 && received >> 32 == frame_id && g_received[frame_id % kSlotCount].compare_exchange_strong(received, 0))
    {
        const auto passed = static_cast<int32_t>(microseconds(display_tp) - static_cast<uint32_t>(received));
        g_received_to_display.add(std::chrono::microseconds(passed));
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_window_started)
    {
        g_window_started = true;
        g_window_start = blit_tp;
    }

    FrameSlot* slot = findSlotLocked(frame_id);
    if (slot != nullptr && slot->render_ended && !slot->displayed)
    {
        slot->displayed = true;
        g_window_displayed++;
        g_window[StageRxSpan].push_back(msBetween(slot->first_rx, slot->last_rx));
        g_window[StageRxQueue].push_back(msBetween(slot->last_rx, slot->last_dequeue));
        g_window[StageDequeueToComplete].push_back(msBetween(slot->last_dequeue, slot->complete_tp));
        g_window[StageDecodeWait].push_back(msBetween(slot->complete_tp, slot->decode_start_tp));
        g_window[StageDecode].push_back(msBetween(slot->decode_start_tp, slot->decode_end_tp));
        g_window[StageRenderWait].push_back(msBetween(slot->decode_end_tp, slot->render_start_tp));
        g_window[StageRender].push_back(msBetween(slot->render_start_tp, slot->render_end_tp));
        g_window[StageBlitWait].push_back(msBetween(slot->render_end_tp, blit_tp));
        g_window[StageCompositor].push_back(msBetween(blit_tp, display_tp));
        g_window[StageRenderToDisplay].push_back(msBetween(slot->render_end_tp, display_tp));
        g_window[StageTotal].push_back(msBetween(slot->last_rx, display_tp));
    }

    if (blit_tp - g_window_start >= kSummaryPeriod)
    {
        flushSummaryLocked(blit_tp);
    }
}

}
