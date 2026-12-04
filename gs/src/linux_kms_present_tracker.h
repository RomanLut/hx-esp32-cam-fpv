#pragma once

#include <cstdint>

#include "../../components/common/Clock.h"

// Latency trace helper for the Linux KMSDRM GS: estimates when a swapped video frame
// reaches the screen and reports it with gs::latency::markDisplayed().
//
// SDL 2.0.14 KMSDRM commits the page flip in SDL_GL_SwapWindow and handles the flip
// event internally, so the GS never sees the real flip time. It blocks until the flip
// unless the EGL display has EGL_ANDROID_native_fence_sync (Mali on the Radxa ZERO 3 has
// not), in which case the flip is queued with fences. The tracker reads DRM vblank times
// of the active CRTC on its own thread: in blocking mode the display time is the vblank
// the swap returned after; in fenced mode it is the first vblank after both the swap and
// the GPU work (EGL fence placed before the swap) are done. Without DRM vblank access it
// falls back to the swap end as the display time.
namespace gs::linux_present
{

// Render thread, GL context current, right before SDL_GL_SwapWindow of a frame that shows
// a new video frame. Returns an opaque fence handle (nullptr when unavailable).
void* createGpuFence();

// Render thread, after SDL_GL_SwapWindow. Takes ownership of fence.
void trackSwap(uint32_t frame_id, TimePoint swap_end, void* fence);

}
