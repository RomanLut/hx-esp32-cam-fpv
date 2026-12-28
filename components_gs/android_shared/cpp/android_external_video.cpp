#include "android_external_video.h"

#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <atomic>
#include <condition_variable>
#include <algorithm>
#include <mutex>
#include <vector>

#include "Log.h"
#include "android_gs_jni_names.h"
#include "android_jni_shared.h"

namespace
{

jclass s_surfaceClass = nullptr;
jmethodID s_surfaceCtor = nullptr;
jmethodID s_surfaceGetSurface = nullptr;
jmethodID s_surfaceLatch = nullptr;
jmethodID s_surfaceRelease = nullptr;

std::mutex s_registry_mutex;
gs::video::IExternalVideoConsumer* s_consumer = nullptr;
// Consumers displaced by a later attach, oldest first (live video under MP4 playback).
// When the attached consumer detaches, the newest displaced one gets the window back, so
// live video returns after playback however quickly the playback came and went.
std::vector<gs::video::IExternalVideoConsumer*> s_displaced;
// The window handed to the attached consumer: one of the two below or nullptr.
ANativeWindow* s_window = nullptr;
ANativeWindow* s_renderer_window = nullptr;
ANativeWindow* s_direct_window = nullptr;
bool s_direct_allowed = false;
// Atomics: read by the compositor thread every display frame, which must not wait for
// s_registry_mutex while a decoder is being stopped under it.
std::atomic<bool> s_direct_wanted = {false};
std::atomic<bool> s_direct_active = {false};
// The same for frames the renderer draws into the direct window itself, and the window
// while it holds it (guarded by s_registry_mutex; s_renderer_returned signals its return).
std::atomic<bool> s_renderer_direct_wanted = {false};
std::atomic<bool> s_renderer_direct_active = {false};
ANativeWindow* s_renderer_direct_window = nullptr;
std::condition_variable s_renderer_returned;
std::atomic<float> s_direct_brightness = {1.0f};
std::atomic<int64_t> s_direct_refresh_us = {0};
std::atomic<int64_t> s_direct_taken_us = {0};
std::function<void()> s_renderer_wake;
// Atomics, not s_registry_mutex: the decoder output thread reports the size, and a
// consumer detach joins that thread while holding s_registry_mutex.
std::atomic<int> s_frame_width = {0};
std::atomic<int> s_frame_height = {0};
std::atomic<int> s_buffer_width = {0};
std::atomic<int> s_buffer_height = {0};

std::mutex s_listener_mutex;
uint64_t s_listener_generation = 0;
std::function<void()> s_listener;

// Callbacks copied out of a registry and still running (see waitForExternalVideoCallbacks).
std::mutex s_inflight_mutex;
std::condition_variable s_inflight_idle;
int s_inflight_callbacks = 0;

//===================================================================================
//===================================================================================
// Marks the start of a callback copied out of a registry; taken with that registry's
// mutex held, so unregistering and counting cannot interleave.
void beginCallback()
{
    std::lock_guard<std::mutex> lock(s_inflight_mutex);
    s_inflight_callbacks++;
}

//===================================================================================
//===================================================================================
// Marks the end of a callback started with beginCallback().
void endCallback()
{
    std::lock_guard<std::mutex> lock(s_inflight_mutex);
    s_inflight_callbacks--;
    if (s_inflight_callbacks == 0)
    {
        s_inflight_idle.notify_all();
    }
}

//===================================================================================
//===================================================================================
// Runs a copied callback, if any, and ends its in-flight count.
void runCallback(const std::function<void()>& callback)
{
    if (callback)
    {
        callback();
        endCallback();
    }
}

//===================================================================================
//===================================================================================
// Picks the window for the attached consumer and publishes the direct video state.
// The renderer's window is required for direct video too: without it the renderer has no
// GL context and draws no OSD. While the renderer still holds the direct window for its
// own frames the decoder does not get it; returnRendererDirectWindow() chooses again.
ANativeWindow* chooseWindowLocked()
{
    const bool wanted = s_direct_allowed && s_renderer_window != nullptr &&
                        s_consumer != nullptr && s_consumer->isLiveVideo();
    const bool direct = wanted && s_direct_window != nullptr && s_renderer_direct_window == nullptr;
    s_direct_wanted.store(wanted);
    s_direct_active.store(direct);
    return direct ? s_direct_window : s_renderer_window;
}

//===================================================================================
//===================================================================================
// Hands the chosen window to a consumer that has none (just attached, or its window was
// taken away).
void giveWindowLocked()
{
    s_window = chooseWindowLocked();
    if (s_consumer != nullptr && s_window != nullptr)
    {
        s_consumer->onExternalVideoWindow(s_window);
    }
}

//===================================================================================
//===================================================================================
// Moves the attached consumer to another window if the choice changed. When this returns
// the consumer has released the old window.
void updateWindowLocked()
{
    if (chooseWindowLocked() == s_window)
    {
        return;
    }
    if (s_consumer != nullptr && s_window != nullptr)
    {
        s_consumer->onExternalVideoWindow(nullptr);
    }
    giveWindowLocked();
}

//===================================================================================
//===================================================================================
// Returns a JNIEnv for the calling thread, attaching it to the VM for good when needed.
// Only the renderer thread calls this; it stays attached until the process exits,
// because attaching per frame would cost a JNI attach on every decoded image.
JNIEnv* currentJniEnv()
{
    JavaVM* vm = androidGetJavaVm();
    if (vm == nullptr)
    {
        return nullptr;
    }
    JNIEnv* env = nullptr;
    const jint result = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (result == JNI_OK)
    {
        return env;
    }
    if (result == JNI_EDETACHED && vm->AttachCurrentThread(&env, nullptr) == JNI_OK)
    {
        return env;
    }
    return nullptr;
}

//===================================================================================
//===================================================================================
// Logs and clears a pending Java exception; returns true if there was one.
bool clearJavaException(JNIEnv* env, const char* what)
{
    if (!env->ExceptionCheck())
    {
        return false;
    }
    env->ExceptionDescribe();
    env->ExceptionClear();
    LOGW("ExternalVideoSurface.{} threw", what);
    return true;
}

}

//===================================================================================
//===================================================================================
// Caches the Kotlin ExternalVideoSurface class and its methods.
void initExternalVideoJniRefs(JNIEnv* env)
{
    jclass local = env->FindClass(ANDROID_GS_JAVA_PACKAGE_PATH "/ExternalVideoSurface");
    if (local == nullptr)
    {
        env->ExceptionClear();
        return;
    }
    s_surfaceClass = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    s_surfaceCtor = env->GetMethodID(s_surfaceClass, "<init>", "(IJ)V");
    s_surfaceGetSurface = env->GetMethodID(s_surfaceClass, "getSurface", "()Landroid/view/Surface;");
    s_surfaceLatch = env->GetMethodID(s_surfaceClass, "latch", "([FI)J");
    s_surfaceRelease = env->GetMethodID(s_surfaceClass, "release", "()V");
    if (env->ExceptionCheck())
    {
        env->ExceptionClear();
        s_surfaceClass = nullptr;
    }
}

//===================================================================================
//===================================================================================
// Kotlin ExternalVideoSurface.onFrameAvailable -> wakes the renderer for its generation.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_onExternalVideoFrameAvailable(JNIEnv* /* env */,
                                                                       jobject /* thiz */,
                                                                       jlong generation)
{
    std::function<void()> listener;
    {
        std::lock_guard<std::mutex> lock(s_listener_mutex);
        if (static_cast<uint64_t>(generation) != s_listener_generation)
        {
            return;
        }
        listener = s_listener;
        if (listener)
        {
            beginCallback();
        }
    }
    runCallback(listener);
}

namespace gs::video
{

//===================================================================================
//===================================================================================
// Attaches a decoder to the external video surface; the previous one loses the window
// and is remembered, to get it back when this one detaches.
void attachExternalVideoConsumer(IExternalVideoConsumer* consumer)
{
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lock(s_registry_mutex);
        if (s_consumer == consumer || consumer == nullptr)
        {
            return;
        }
        s_displaced.erase(std::remove(s_displaced.begin(), s_displaced.end(), consumer), s_displaced.end());
        if (s_consumer != nullptr)
        {
            s_consumer->onExternalVideoWindow(nullptr);
            s_displaced.push_back(s_consumer);
        }
        s_consumer = consumer;
        s_frame_width = 0;
        s_frame_height = 0;
        giveWindowLocked();
        wake = s_renderer_wake;
        if (wake)
        {
            beginCallback();
        }
    }
    runCallback(wake);
}

//===================================================================================
//===================================================================================
// Detaches the consumer. The attached one releases the window, which goes back to the
// newest displaced consumer; a displaced one (already without a window) is forgotten.
void detachExternalVideoConsumer(IExternalVideoConsumer* consumer)
{
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lock(s_registry_mutex);
        if (consumer == nullptr)
        {
            return;
        }
        if (s_consumer != consumer)
        {
            s_displaced.erase(std::remove(s_displaced.begin(), s_displaced.end(), consumer), s_displaced.end());
            return;
        }
        s_consumer->onExternalVideoWindow(nullptr);
        s_consumer = nullptr;
        if (!s_displaced.empty())
        {
            s_consumer = s_displaced.back();
            s_displaced.pop_back();
            s_frame_width = 0;
            s_frame_height = 0;
        }
        giveWindowLocked();
        wake = s_renderer_wake;
        if (wake)
        {
            beginCallback();
        }
    }
    runCallback(wake);
}

//===================================================================================
//===================================================================================
// Reports whether a decoder wants the external video surface.
bool hasExternalVideoConsumer()
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    return s_consumer != nullptr;
}

//===================================================================================
//===================================================================================
// Reports whether the attached decoder shows live video.
bool isExternalVideoLive()
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    return s_consumer != nullptr && s_consumer->isLiveVideo();
}

//===================================================================================
//===================================================================================
// Installs the renderer's wake-up used when the consumer set changes.
void setExternalVideoRendererWake(std::function<void()> wake)
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    s_renderer_wake = std::move(wake);
}

//===================================================================================
//===================================================================================
// Hands the renderer's new window (or nullptr) to the attached consumer.
void publishExternalVideoWindow(ANativeWindow* window)
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    s_renderer_window = window;
    updateWindowLocked();
}

//===================================================================================
//===================================================================================
// Offers the compositor's window for direct video, or withdraws it (nullptr). A decoder
// releases it inside updateWindowLocked(). The renderer releases it on its own thread, so
// this waits for that: it wakes at least every 50 ms, and every path that ends its GL
// context returns the window first. It never waits for the compositor thread itself.
void setDirectVideoWindow(ANativeWindow* window)
{
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lock(s_registry_mutex);
        s_direct_window = window;
        updateWindowLocked();
        wake = s_renderer_wake;
        if (wake)
        {
            beginCallback();
        }
    }
    runCallback(wake);
    if (window == nullptr)
    {
        std::unique_lock<std::mutex> lock(s_registry_mutex);
        s_renderer_returned.wait(lock, []
        {
            return s_renderer_direct_window == nullptr;
        });
    }
}

//===================================================================================
//===================================================================================
// Reports whether direct video would be used if the compositor offered a window.
bool isDirectVideoWanted()
{
    return s_direct_wanted.load() || s_renderer_direct_wanted.load();
}

//===================================================================================
//===================================================================================
// Tells whether the picture can be shown without the renderer.
void setDirectVideoAllowed(bool allowed)
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    if (s_direct_allowed == allowed)
    {
        return;
    }
    s_direct_allowed = allowed;
    updateWindowLocked();
}

//===================================================================================
//===================================================================================
// Reports whether the decoder or the renderer draws the video into the compositor's window.
bool isDirectVideo()
{
    return s_direct_active.load() || s_renderer_direct_active.load();
}

//===================================================================================
//===================================================================================
// Stores when the display takes pictures. The two numbers may be of different refreshes, that makes no difference.
void setDirectVideoRefresh(const gs::render::DisplayRefresh& refresh)
{
    s_direct_refresh_us.store(refresh.period_us);
    s_direct_taken_us.store(refresh.taken_us);
}

//===================================================================================
//===================================================================================
// Returns when the display takes pictures.
gs::render::DisplayRefresh directVideoRefresh()
{
    return {s_direct_refresh_us.load(), s_direct_taken_us.load()};
}

//===================================================================================
//===================================================================================
// Stores whether the renderer has frames of its own to show directly and tells whether it
// may use the compositor's window for them.
bool wantRendererDirectVideo(bool wanted)
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    wanted = wanted && s_consumer == nullptr;
    s_renderer_direct_wanted.store(wanted);
    return wanted && s_direct_window != nullptr &&
           (s_renderer_direct_window == nullptr || s_renderer_direct_window == s_direct_window);
}

//===================================================================================
//===================================================================================
// Gives the compositor's window to the renderer. It is marked as taken under the same lock
// that withdraws it, so a withdrawal either prevents this or waits for the return.
ANativeWindow* takeRendererDirectWindow()
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    if (s_consumer != nullptr || s_renderer_direct_window != nullptr)
    {
        return nullptr;
    }
    s_renderer_direct_window = s_direct_window;
    return s_renderer_direct_window;
}

//===================================================================================
//===================================================================================
// Turns direct video on once the renderer's first picture is in the window.
void showRendererDirectVideo()
{
    s_renderer_direct_active.store(true);
}

//===================================================================================
//===================================================================================
// Takes the window back from the renderer; a decoder waiting for it gets it here.
void returnRendererDirectWindow()
{
    std::lock_guard<std::mutex> lock(s_registry_mutex);
    s_renderer_direct_active.store(false);
    s_renderer_direct_window = nullptr;
    updateWindowLocked();
    s_renderer_returned.notify_all();
}

//===================================================================================
//===================================================================================
// Stores the brightness of the direct video.
void setDirectVideoBrightness(float brightness)
{
    s_direct_brightness.store(brightness);
}

//===================================================================================
//===================================================================================
// Returns the brightness of the direct video.
float getDirectVideoBrightness()
{
    return s_direct_brightness.load();
}

//===================================================================================
//===================================================================================
// Stores the size of the decoder's buffers.
void setExternalVideoBufferSize(int width, int height)
{
    s_buffer_width.store(width);
    s_buffer_height.store(height);
}

//===================================================================================
//===================================================================================
// Returns the size of the decoder's buffers (0 while unknown).
void getExternalVideoBufferSize(int& width, int& height)
{
    width = s_buffer_width.load();
    height = s_buffer_height.load();
}

//===================================================================================
//===================================================================================
// Stores the decoder's picture size.
void setExternalVideoFrameSize(int width, int height)
{
    s_frame_width.store(width);
    s_frame_height.store(height);
}

//===================================================================================
//===================================================================================
// Returns the decoder's picture size, false while unknown.
bool getExternalVideoFrameSize(int& width, int& height)
{
    width = s_frame_width.load();
    height = s_frame_height.load();
    return width > 0 && height > 0;
}

//===================================================================================
//===================================================================================
// Routes frame-available callbacks of one surface generation to the renderer.
void setExternalVideoFrameListener(uint64_t generation, std::function<void()> listener)
{
    std::lock_guard<std::mutex> lock(s_listener_mutex);
    s_listener_generation = generation;
    s_listener = std::move(listener);
}

//===================================================================================
//===================================================================================
// Blocks until no frame listener or renderer wake call is running.
void waitForExternalVideoCallbacks()
{
    std::unique_lock<std::mutex> lock(s_inflight_mutex);
    s_inflight_idle.wait(lock, []()
    {
        return s_inflight_callbacks == 0;
    });
}

//===================================================================================
//===================================================================================
// Detaches the calling thread from the VM if currentJniEnv() attached it. ART aborts the
// process when an attached native thread exits, so the renderer calls this on exit.
void detachExternalVideoThread()
{
    JavaVM* vm = androidGetJavaVm();
    JNIEnv* env = nullptr;
    if (vm != nullptr && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK)
    {
        vm->DetachCurrentThread();
    }
}

//===================================================================================
//===================================================================================
// Releases the Java objects if destroy() was not called.
AndroidExternalVideoSurface::~AndroidExternalVideoSurface()
{
    destroy();
}

//===================================================================================
//===================================================================================
// Creates the SurfaceTexture on the OES texture and takes its ANativeWindow.
bool AndroidExternalVideoSurface::create(unsigned int oes_texture, uint64_t generation)
{
    destroy();
    JNIEnv* env = currentJniEnv();
    if (env == nullptr || s_surfaceClass == nullptr)
    {
        LOGE("External video surface: JNI not available");
        return false;
    }
    jobject local = env->NewObject(s_surfaceClass,
                                   s_surfaceCtor,
                                   static_cast<jint>(oes_texture),
                                   static_cast<jlong>(generation));
    if (clearJavaException(env, "<init>") || local == nullptr)
    {
        return false;
    }
    m_surface_object = env->NewGlobalRef(local);
    env->DeleteLocalRef(local);

    jobject surface = env->CallObjectMethod(m_surface_object, s_surfaceGetSurface);
    if (clearJavaException(env, "getSurface") || surface == nullptr)
    {
        destroy();
        return false;
    }
    m_window = ANativeWindow_fromSurface(env, surface);
    env->DeleteLocalRef(surface);
    jfloatArray matrix = env->NewFloatArray(16);
    m_matrix_array = static_cast<jfloatArray>(env->NewGlobalRef(matrix));
    env->DeleteLocalRef(matrix);
    if (m_window == nullptr)
    {
        destroy();
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Latches the newest of the frames pending images; false when nothing could be latched.
bool AndroidExternalVideoSurface::latch(uint32_t frames, float transform[16], int64_t& timestamp_ns)
{
    if (m_surface_object == nullptr)
    {
        return false;
    }
    JNIEnv* env = currentJniEnv();
    if (env == nullptr)
    {
        return false;
    }
    timestamp_ns = env->CallLongMethod(m_surface_object, s_surfaceLatch, m_matrix_array, static_cast<jint>(frames));
    if (clearJavaException(env, "latch"))
    {
        return false;
    }
    env->GetFloatArrayRegion(m_matrix_array, 0, 16, transform);
    return true;
}

//===================================================================================
//===================================================================================
// Releases the window reference, Surface and SurfaceTexture.
void AndroidExternalVideoSurface::destroy()
{
    if (m_window != nullptr)
    {
        ANativeWindow_release(m_window);
        m_window = nullptr;
    }
    if (m_surface_object == nullptr && m_matrix_array == nullptr)
    {
        return;
    }
    JNIEnv* env = currentJniEnv();
    if (env == nullptr)
    {
        return;
    }
    if (m_surface_object != nullptr)
    {
        env->CallVoidMethod(m_surface_object, s_surfaceRelease);
        clearJavaException(env, "release");
        env->DeleteGlobalRef(m_surface_object);
        m_surface_object = nullptr;
    }
    if (m_matrix_array != nullptr)
    {
        env->DeleteGlobalRef(m_matrix_array);
        m_matrix_array = nullptr;
    }
}

}
