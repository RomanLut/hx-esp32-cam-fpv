#pragma once

// Thread-safe glue between the shared GS renderer and a headset compositor thread.
//
// Used by headset builds (GS_HEADSET) that pair android_surface_backend_offscreen.cpp
// with a headset runtime (e.g. the Quest OpenXR runtime). The renderer draws into an
// offscreen texture in the compositor thread's EGL share group; the compositor thread
// samples that texture into its own head-locked layer. This file contains no headset
// API calls (no OpenXR / VrApi): only the shared EGL context, the published texture,
// the cross-context GL fence, and the controller ImGui key queue.
//
// The weak extern "C" hooks the shared renderer looks for (gsGetSharedEglContext,
// gsPublishRendererTexture, gsTryConsumeXrImGuiKey) are defined in the .cpp; their
// presence is what switches the renderer into offscreen/headset mode at runtime.
namespace gs::headset
{

// Pushes an ImGui key (cast to int) into a small thread-safe queue. Used by the
// headset compositor thread to forward controller-button rising edges to the renderer.
void publishImGuiKey(int imgui_key);

// Pops the oldest pending ImGui key. Returns false when the queue is empty.
bool consumeImGuiKey(int& out_imgui_key);

// Stores the compositor thread's EGLContext (passed as opaque void*). The renderer's
// surface backend reads this and creates its own context as a share-group sibling
// so GL textures can be sampled directly across threads — no glReadPixels copy.
void setSharedEglContext(void* egl_context);
void* getSharedEglContext();

// Publishes the renderer's offscreen color texture (id + dimensions) so the
// compositor thread can sample it directly into its head-locked layer.
void publishRendererTexture(unsigned int gl_texture, int width, int height);
bool getRendererTexture(unsigned int& gl_texture, int& width, int& height);
// Kernel id of the thread that publishes the texture, 0 before the first time. The headset
// runtime gives it the scheduling priority of a render thread.
int getRendererThreadId();

// Cross-context GPU synchronisation for the shared texture above. The renderer thread and
// the compositor thread own separate GL contexts in one share group, so the producer's
// writes are not ordered against the consumer's sampling by a glFlush alone: a fence is
// required. publishRendererFence() is called by the renderer at the end of each frame;
// waitForRendererFence() is called by the compositor thread before it samples the texture.
// Both are no-ops until the first fence exists.
void publishRendererFence();
void waitForRendererFence();
// True if the renderer's latest fence has signalled (non-blocking; diagnostics only).
bool isRendererFenceSignaled();
void resetRendererFence();

// True once the renderer has confirmed its GL context was created in the compositor
// thread's share group. When false the published texture id is meaningless in the
// compositor context and must not be sampled.
void setRendererContextShared(bool shared);
bool isRendererContextShared();

} // namespace gs::headset
