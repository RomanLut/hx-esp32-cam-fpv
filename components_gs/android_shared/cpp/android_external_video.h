#pragma once

#include <jni.h>

#include <cstdint>
#include <functional>

#include "gs_picture_spacer.h"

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
    // True for live video, where the renderer may skip a picture to keep latency low and
    // which may be shown as direct video (below). Playback paces its own pictures and
    // wants all of them. Fixed while attached. Called with the registry locked: must not
    // block.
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
// Size of the decoder's buffers, which can have rows below the picture (1920x1088 for
// 1920x1080). Only direct video needs it: a SurfaceTexture's transform hides those rows.
void setExternalVideoBufferSize(int width, int height);
void getExternalVideoBufferSize(int& width, int& height);

// Direct video: the decoder of live video renders into a window of the headset compositor
// instead of the renderer's SurfaceTexture. The compositor shows it on a layer of its own
// below the renderer's picture, which then holds only the OSD on a transparent
// background. This saves the renderer's pass (~8 ms on the Oculus Go). Only the Go's
// compositor offers a window; elsewhere direct video is never used.
//
// Every switch gives the decoder another window, so it restarts at the next keyframe.
//
// ESP32 video has no such decoder: its JPEG frames are decoded on the CPU and uploaded by
// the renderer. The renderer then draws them into the compositor's window itself (last
// group below), which saves the same wait. The window has one producer at a time, and an
// attached decoder goes first: it gets the window only after the renderer returned it.

// Compositor side. The window is offered once isDirectVideoWanted() asks for it, and
// withdrawn (nullptr) before the compositor stops showing it. Withdrawing returns after
// the decoder or the renderer has released the window.
void setDirectVideoWindow(ANativeWindow* window);
bool isDirectVideoWanted();
// Renderer side: false while the picture needs the renderer (stabilization, lens
// correction, calibration).
void setDirectVideoAllowed(bool allowed);
// Whether the video is in the compositor's window. Never blocks.
bool isDirectVideo();
// The display refreshes, as measured by the compositor side.
void setDirectVideoRefresh(const gs::render::DisplayRefresh& refresh);
gs::render::DisplayRefresh directVideoRefresh();
// Brightness of the direct video (the menu darkens the video), set by the renderer.
void setDirectVideoBrightness(float brightness);
float getDirectVideoBrightness();

// Renderer side, for frames the renderer draws itself (renderer thread only).
// Tells whether the renderer has such frames to show directly. Returns true while it may
// take or keep the window; on false it must return a window it holds.
bool wantRendererDirectVideo(bool wanted);
// Takes the window, or returns nullptr if it is not available.
ANativeWindow* takeRendererDirectWindow();
// The window holds its first picture: direct video is on.
void showRendererDirectVideo();
// The renderer no longer uses the window.
void returnRendererDirectWindow();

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
