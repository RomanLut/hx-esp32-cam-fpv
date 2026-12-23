#pragma once

#include <jni.h>

#include <cstdint>
#include <functional>

struct ANativeWindow;

namespace gs::video
{

//===================================================================================
//===================================================================================
// A decoder (live OpenIPC video or MP4 playback) that renders into the renderer's
// external video surface. A Surface accepts one producer at a time, so only one consumer
// is attached; attaching another takes the window from the previous one, which gets it
// back when the newer one detaches (MP4 playback over live video).
class IExternalVideoConsumer
{
public:
    virtual ~IExternalVideoConsumer() = default;
    // window is the renderer's decoder output, or nullptr when it goes away (GL context
    // loss, renderer shutdown, another consumer attached). Before returning from a
    // nullptr call the consumer must stop rendering into the old window and release its
    // reference: the SurfaceTexture behind it is released right after.
    virtual void onExternalVideoWindow(ANativeWindow* window) = 0;
    // True for live video, where the renderer may skip a picture to keep latency low.
    // Playback paces its own pictures and wants all of them. Called with the registry
    // locked, from the renderer thread: must not block.
    virtual bool isLiveVideo() const = 0;
};

//===================================================================================
//===================================================================================
// Attaches a consumer; the renderer creates its SurfaceTexture on demand and hands the
// window over (possibly from the renderer thread, later).
void attachExternalVideoConsumer(IExternalVideoConsumer* consumer);
// Detaches the consumer (synchronously, see above). If it was the attached one, the
// window returns to the consumer it displaced; a displaced one is just forgotten.
void detachExternalVideoConsumer(IExternalVideoConsumer* consumer);
bool hasExternalVideoConsumer();
// True if the attached consumer shows live video (see IExternalVideoConsumer).
bool isExternalVideoLive();

// Renderer side.
void setExternalVideoRendererWake(std::function<void()> wake);
void publishExternalVideoWindow(ANativeWindow* window);

// Coded picture size reported by the attached decoder (the blit target size).
void setExternalVideoFrameSize(int width, int height);
bool getExternalVideoFrameSize(int& width, int& height);

//===================================================================================
//===================================================================================
// Java SurfaceTexture + Surface on a GL_TEXTURE_EXTERNAL_OES texture of the renderer's
// GL context (Kotlin class gscommon.ExternalVideoSurface). API 24/25 has no NDK
// ASurfaceTexture, so the texture is latched through JNI on the renderer thread.
class AndroidExternalVideoSurface
{
public:
    ~AndroidExternalVideoSurface();

    // GL thread, with the context current. generation tags frame-available callbacks.
    bool create(unsigned int oes_texture, uint64_t generation);
    // Latches the newest decoded image into the OES texture (updateTexImage). frames is
    // the number of images that became available since the last latch; all of them are
    // consumed and the last one stays.
    bool latch(uint32_t frames, float transform[16], int64_t& timestamp_ns);
    ANativeWindow* window() const
    {
        return m_window;
    }
    void destroy();

private:
    jobject m_surface_object = nullptr;
    ANativeWindow* m_window = nullptr;
    jfloatArray m_matrix_array = nullptr;
};

// Generation of the newest surface; frame-available callbacks for older ones are ignored.
void setExternalVideoFrameListener(uint64_t generation, std::function<void()> listener);
// Blocks until no frame listener or renderer wake call is running. The renderer calls
// it from its destructor, after unregistering both and without holding its own mutex
// (the callbacks take it), so no callback can reach a destroyed renderer.
void waitForExternalVideoCallbacks();
// Detaches the renderer thread from the VM before it exits.
void detachExternalVideoThread();

}

// Called from JNI_OnLoad (the Kotlin class must be resolved on a Java thread).
void initExternalVideoJniRefs(JNIEnv* env);
