#pragma once

// Per-frame GS latency trace (measurement only, no effect on the video path).
//
// Each live video frame is followed by its air frame index through the GS pipeline:
//
//   first_rx / last_rx   first / last video packet of the frame handed over by the radio
//                        (libusb completion callback for RAW, processing time otherwise)
//   last_dequeue         the runtime thread took that last packet from the RX queue
//   complete             frame assembled from its last part (after FEC and session parsing)
//   decode_start / _end  JPEG decoder worker picked the frame up / produced pixels. The
//                        Android decoder decodes while the frame arrives and reports
//                        decode_start as the frame's completion, so "decode" is the decode
//                        time left after the last part (plus stabilization when enabled)
//   render_start / _end  renderer started uploading the frame / finished drawing it
//   blit                 headset compositor sampled the renderer texture holding the frame
//   display              predicted display time of that compositor frame (VrApi on the Go,
//                        OpenXR on the Quest), or the EGL present time on non-headset builds
//
// "render>display" (render_end -> display) isolates the display path from CPU-speed
// dependent stages such as decode, whose time follows the clock VrApi picks per run.
// A summary (median / p95 / max of every stage, frame counts and the number of renderer
// draws) is logged with the "LATENCY" prefix every kSummaryPeriod. Frames replaced by newer ones before they
// were displayed (decoder or renderer keeps only the latest frame) count as dropped.
//
// shownFrames() counts the frames that reached the display, also in the modes without a trace.
// The status line of the Analog mode shows their rate, and its statistics how long the pictures needed to the display:
// markReceived() before a frame is given away, takeReceivedToDisplay() for the mean.

#include <cstdint>
#include <optional>

#include "../../components/common/Clock.h"

namespace gs::latency
{

void markVideoPart(uint32_t frame_id, TimePoint rx_tp, TimePoint dequeue_tp);
void markFrameComplete(uint32_t frame_id, TimePoint tp);
void markDecodeStart(uint32_t frame_id, TimePoint tp);
void markDecodeEnd(uint32_t frame_id, TimePoint tp);
void markRenderStart(uint32_t frame_id, TimePoint tp);
void markRenderEnd(uint32_t frame_id, TimePoint tp);
void markRendered(uint32_t frame_id);
bool renderedFrameId(uint32_t& frame_id);
void markDisplayed(uint32_t frame_id, TimePoint blit_tp, TimePoint display_tp);
void markShown(uint32_t frame_id);
uint32_t shownFrames();
void markReceived(uint32_t frame_id, TimePoint tp);
std::optional<float> takeReceivedToDisplay();

}
