#include "headset_compositor_bridge.h"

#include <GLES3/gl3.h>
#include <unistd.h>

#include <atomic>
#include <deque>
#include <mutex>

namespace gs::headset
{
namespace
{
std::mutex g_input_mutex;
std::deque<int> g_pending_imgui_keys;

std::mutex g_share_mutex;
void* g_shared_egl_context = nullptr;

std::mutex g_renderer_tex_mutex;
unsigned int g_renderer_tex = 0;
int g_renderer_tex_w = 0;
int g_renderer_tex_h = 0;
std::atomic<int> g_renderer_thread_id{0};

// Guards g_renderer_fence for the whole duration of the glWaitSync/glDeleteSync calls, so a
// fence can never be deleted out from under a consumer that is about to wait on it. Both
// operations are cheap: glWaitSync only enqueues a server-side wait and does not block the
// CPU, and glFenceSync only inserts a command.
std::mutex g_fence_mutex;
GLsync g_renderer_fence = nullptr;

std::atomic<bool> g_renderer_context_shared{false};
}

//===================================================================================
//===================================================================================
// Queues an ImGui key for the renderer to consume on its next frame.
void publishImGuiKey(int imgui_key)
{
    std::lock_guard<std::mutex> lock(g_input_mutex);
    // Cap the queue at a small bound so a stuck consumer cannot grow it without limit.
    if (g_pending_imgui_keys.size() >= 64)
    {
        g_pending_imgui_keys.pop_front();
    }
    g_pending_imgui_keys.push_back(imgui_key);
}

//===================================================================================
//===================================================================================
// Pops the oldest pending ImGui key. Returns false when the queue is empty.
bool consumeImGuiKey(int& out_imgui_key)
{
    std::lock_guard<std::mutex> lock(g_input_mutex);
    if (g_pending_imgui_keys.empty())
    {
        return false;
    }
    out_imgui_key = g_pending_imgui_keys.front();
    g_pending_imgui_keys.pop_front();
    return true;
}

//===================================================================================
//===================================================================================
// Stores the compositor thread's EGLContext so the renderer's EGL context can be
// created in the same share group (textures visible across threads).
void setSharedEglContext(void* egl_context)
{
    std::lock_guard<std::mutex> lock(g_share_mutex);
    g_shared_egl_context = egl_context;
}

//===================================================================================
//===================================================================================
// Returns the compositor thread's EGLContext, or nullptr until it has been published.
void* getSharedEglContext()
{
    std::lock_guard<std::mutex> lock(g_share_mutex);
    return g_shared_egl_context;
}

//===================================================================================
//===================================================================================
// Renderer publishes its offscreen color texture each time it's reallocated; the
// compositor thread samples this texture into its head-locked layer.
void publishRendererTexture(unsigned int gl_texture, int width, int height)
{
    g_renderer_thread_id.store(gettid());
    std::lock_guard<std::mutex> lock(g_renderer_tex_mutex);
    g_renderer_tex = gl_texture;
    g_renderer_tex_w = width;
    g_renderer_tex_h = height;
}

//===================================================================================
//===================================================================================
// Returns the last published renderer texture; false while none is published.
bool getRendererTexture(unsigned int& gl_texture, int& width, int& height)
{
    std::lock_guard<std::mutex> lock(g_renderer_tex_mutex);
    if (g_renderer_tex == 0 || g_renderer_tex_w <= 0 || g_renderer_tex_h <= 0)
    {
        return false;
    }
    gl_texture = g_renderer_tex;
    width = g_renderer_tex_w;
    height = g_renderer_tex_h;
    return true;
}

//===================================================================================
//===================================================================================
// Returns the renderer thread, 0 until it has published a texture.
int getRendererThreadId()
{
    return g_renderer_thread_id.load();
}

//===================================================================================
//===================================================================================
// Renderer thread: inserts a fence after the frame's draw commands. The compositor
// thread waits on it before sampling the shared texture.
void publishRendererFence()
{
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (fence == nullptr)
    {
        return;
    }
    // Required: a sync object is not guaranteed to be observable by other contexts in the
    // share group until the commands preceding it have been flushed.
    glFlush();

    GLsync previous = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_fence_mutex);
        previous = g_renderer_fence;
        g_renderer_fence = fence;
    }
    if (previous != nullptr)
    {
        glDeleteSync(previous);
    }
}

//===================================================================================
//===================================================================================
// Compositor thread: makes this context's subsequent sampling wait for the renderer's writes.
// Server-side wait — it does not stall the CPU or the frame loop.
void waitForRendererFence()
{
    std::lock_guard<std::mutex> lock(g_fence_mutex);
    if (g_renderer_fence == nullptr)
    {
        return;
    }
    glWaitSync(g_renderer_fence, 0, GL_TIMEOUT_IGNORED);
}

//===================================================================================
//===================================================================================
// True if the renderer's latest fence has signalled, i.e. its GPU work had finished
// (non-blocking). Diagnostic for the headset late latch: the copy waits on that fence.
bool isRendererFenceSignaled()
{
    std::lock_guard<std::mutex> lock(g_fence_mutex);
    if (g_renderer_fence == nullptr)
    {
        return true;
    }
    GLint status = GL_UNSIGNALED;
    glGetSynciv(g_renderer_fence, GL_SYNC_STATUS, 1, nullptr, &status);
    return status == GL_SIGNALED;
}

//===================================================================================
//===================================================================================
// Drops the pending fence. Called on teardown while a context is still current.
void resetRendererFence()
{
    GLsync fence = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_fence_mutex);
        fence = g_renderer_fence;
        g_renderer_fence = nullptr;
    }
    if (fence != nullptr)
    {
        glDeleteSync(fence);
    }
}

//===================================================================================
//===================================================================================
// Records whether the renderer context was created in the compositor's share group.
void setRendererContextShared(bool shared)
{
    g_renderer_context_shared.store(shared);
}

//===================================================================================
//===================================================================================
// True when the published texture id is valid in the compositor thread's context.
bool isRendererContextShared()
{
    return g_renderer_context_shared.load();
}

} // namespace gs::headset

//===================================================================================
//===================================================================================
// Weak hook called by the renderer's surface backend to grab the compositor thread's
// EGLContext for share-group construction. Returns nullptr if not yet set.
extern "C" void* gsGetSharedEglContext()
{
    return gs::headset::getSharedEglContext();
}

//===================================================================================
//===================================================================================
// Weak hook called by the shared renderer to publish its offscreen color texture
// to the compositor thread. Avoids a CPU-side glReadPixels round-trip.
extern "C" void gsPublishRendererTexture(unsigned int gl_texture, int width, int height)
{
    gs::headset::publishRendererTexture(gl_texture, width, height);
}

//===================================================================================
//===================================================================================
// Weak hook called by the shared renderer each frame to drain controller-derived
// keys produced by the compositor thread. Returns 0 (ImGuiKey_None) when empty.
// The "Xr" in the name is historical (Quest/OpenXR was the first user); the hook is
// headset-generic and keeps its name so existing weak references stay valid.
extern "C" int gsTryConsumeXrImGuiKey()
{
    int key = 0;
    return gs::headset::consumeImGuiKey(key) ? key : 0;
}
