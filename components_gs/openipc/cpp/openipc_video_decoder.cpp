#include "openipc_video_decoder.h"

#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>

#include "Log.h"
#include "flight_osd.h"
#include "gs_camera_rate.h"
#include "gs_latency_trace.h"
#include "gs_picture_spacer.h"
#include "mcp/gs_mcp_server.h"
#include "openipc_sps.h"

namespace gs::openipc
{

namespace
{

// Live input waits this long for a free codec input buffer before dropping the access
// unit: long enough to ride out a decoder hiccup, short enough that the wfb-ng worker
// never stalls the radio receive queue.
constexpr int64_t kLiveInputTimeoutUs = 30000;
constexpr int64_t kOutputPollUs = 10000;
constexpr int64_t kConfigureRetryUs = 1000000;

//===================================================================================
//===================================================================================
// Monotonic time in microseconds (used as presentation time of live input).
int64_t nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

//===================================================================================
//===================================================================================
// Decoder tuning that trades pipeline depth for latency (PixelPilot's
// writeAndroidPerformanceParams). Unknown keys are ignored by MediaCodec.
void writeLowLatencyParams(AMediaFormat* format)
{
    AMediaFormat_setInt32(format, "low-latency", 1);
    AMediaFormat_setInt32(format, "vendor.low-latency.enable", 1);
    AMediaFormat_setInt32(format, "vendor.qti-ext-dec-low-latency.enable", 1);
    AMediaFormat_setInt32(format, "vendor.hisi-ext-low-latency-video-dec.video-scene-for-low-latency-req", 1);
    AMediaFormat_setInt32(format, "vendor.rtc-ext-dec-low-latency.enable", 1);
    AMediaFormat_setInt32(format, "priority", 0);
    // More pictures per second than any camera sends: otherwise the decoder's clock follows the usual rate of a video, and
    // with 1080p60 the Oculus Go needed 21 ms for a picture instead of 9 ms, was too slow at times and lost pictures.
    AMediaFormat_setInt32(format, "operating-rate", 240);
}

}

//===================================================================================
//===================================================================================
// Creates an idle decoder; attach() connects it to the renderer.
OpenIpcVideoDecoder::OpenIpcVideoDecoder() = default;

//===================================================================================
//===================================================================================
// Detaches from the renderer, which stops the codec and joins the output thread.
OpenIpcVideoDecoder::~OpenIpcVideoDecoder()
{
    detach();
    std::lock_guard<std::mutex> lock(m_mutex);
    stopCodecLocked();
    if (m_window != nullptr)
    {
        ANativeWindow_release(m_window);
        m_window = nullptr;
    }
}

//===================================================================================
//===================================================================================
// Asks the renderer for its external video surface.
void OpenIpcVideoDecoder::attach()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_attached)
        {
            return;
        }
        m_attached = true;
    }
    gs::video::attachExternalVideoConsumer(this);
}

//===================================================================================
//===================================================================================
// Gives the external video surface back (synchronous).
void OpenIpcVideoDecoder::detach()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_attached)
        {
            return;
        }
        m_attached = false;
    }
    gs::video::detachExternalVideoConsumer(this);
}

//===================================================================================
//===================================================================================
// Renderer: a new output window, or nullptr when the current one goes away.
void OpenIpcVideoDecoder::onExternalVideoWindow(ANativeWindow* window)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    stopCodecLocked();
    if (m_window != nullptr)
    {
        // The last picture goes with its window. It stays when only the codec is replaced, as after a restart of the
        // camera with other settings.
        gs::video::setExternalVideoFrameSize(0, 0);
        ANativeWindow_release(m_window);
        m_window = nullptr;
        if (isLiveVideo())
        {
            // Without the picture its flight OSD goes too, until the camera sends a new one.
            s_flightOSD.clear();
        }
    }
    if (window != nullptr)
    {
        ANativeWindow_acquire(window);
        m_window = window;
    }
    m_retry_after_us = 0;
}

//===================================================================================
//===================================================================================
// Feeds one live access unit, configuring the codec at keyframes when needed.
void OpenIpcVideoDecoder::submitAccessUnit(const AccessUnit& unit, const AccessUnitAssembler& assembler)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_access_units.fetch_add(1);
    if (m_window == nullptr)
    {
        return;
    }
    // A keyframe with changed parameter sets (resolution or codec settings changed on the
    // camera) needs a new codec configuration; so does a codec switch.
    // A codec that failed for good is replaced at the next keyframe.
    bool need_configure = m_codec == nullptr || m_codec_failed.load() || unit.h265 != m_h265;
    if (!need_configure && unit.keyframe && assembler.hasParameterSets() &&
        assembler.parameterSets() != m_configured_parameter_sets)
    {
        need_configure = true;
    }
    if (need_configure)
    {
        if (!unit.keyframe || !unit.has_vcl || !assembler.hasParameterSets() || nowUs() < m_retry_after_us)
        {
            m_dropped_waiting_keyframe.fetch_add(1);
            return;
        }
        stopCodecLocked();
        if (!configureLiveLocked(assembler, unit.h265))
        {
            m_retry_after_us = nowUs() + kConfigureRetryUs;
            return;
        }
    }
    // An access unit without a slice (bare parameter sets) is decoder config data;
    // queued as a regular buffer the decoder would emit a phantom frame for it.
    const uint32_t flags = unit.has_vcl ? 0U : static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG);
    const SubmitResult result = queueInputLocked(unit.data.data(), unit.data.size(), nowUs(), flags, kLiveInputTimeoutUs);
    if (result == SubmitResult::NoBuffer)
    {
        m_dropped_no_input_buffer.fetch_add(1);
    }
}

//===================================================================================
//===================================================================================
// Drops the codec; the next keyframe configures a new one.
void OpenIpcVideoDecoder::reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    stopCodecLocked();
    m_retry_after_us = 0;
}

//===================================================================================
//===================================================================================
// Creates and starts a codec for the live stream's parameter sets.
bool OpenIpcVideoDecoder::configureLiveLocked(const AccessUnitAssembler& assembler, bool h265)
{
    const char* mime = h265 ? "video/hevc" : "video/avc";
    AMediaCodec* codec = AMediaCodec_createDecoderByType(mime);
    if (codec == nullptr)
    {
        LOGE("OpenIPC decoder: no {} decoder", mime);
        m_codec_errors.fetch_add(1);
        return false;
    }
    AMediaFormat* format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
    // Nominal size, as PixelPilot: the decoder takes the real size from the SPS and
    // reports it through INFO_OUTPUT_FORMAT_CHANGED.
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, 1280);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, 720);
    if (h265)
    {
        const std::vector<uint8_t> csd = assembler.parameterSets();
        AMediaFormat_setBuffer(format, "csd-0", csd.data(), csd.size());
    }
    else
    {
        AMediaFormat_setBuffer(format, "csd-0", assembler.sps().data(), assembler.sps().size());
        AMediaFormat_setBuffer(format, "csd-1", assembler.pps().data(), assembler.pps().size());
    }
    writeLowLatencyParams(format);
    const bool started = startCodecLocked(codec, format);
    AMediaFormat_delete(format);
    if (!started)
    {
        return false;
    }
    m_h265 = h265;
    m_configured_parameter_sets = assembler.parameterSets();
    const double fps = readSpsFrameRate(assembler.sps().data(), assembler.sps().size(), h265);
    gs::display::setCameraRate(fps);
    LOGI("OpenIPC decoder: {} configured, the camera says {:.2f} pictures/s", mime, fps);
    return true;
}

//===================================================================================
//===================================================================================
// Configures a codec from a container track format (MP4 playback).
bool OpenIpcVideoDecoder::configureFromFormat(AMediaFormat* format)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    stopCodecLocked();
    if (m_window == nullptr || format == nullptr)
    {
        return false;
    }
    const char* mime = nullptr;
    if (!AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &mime) || mime == nullptr)
    {
        return false;
    }
    AMediaCodec* codec = AMediaCodec_createDecoderByType(mime);
    if (codec == nullptr)
    {
        LOGE("Playback decoder: no {} decoder", mime);
        m_codec_errors.fetch_add(1);
        return false;
    }
    m_h265 = std::strcmp(mime, "video/hevc") == 0;
    m_configured_parameter_sets.clear();
    // Without this the chip runs only as fast as the file at 1x: the Oculus Go then decoded 78 pictures per second of
    // 1080p, too few for 2x.
    AMediaFormat_setInt32(format, "priority", 0);
    AMediaFormat_setInt32(format, "operating-rate", 240);
    return startCodecLocked(codec, format);
}

//===================================================================================
//===================================================================================
// Configures codec on the current window, starts it and its output thread. Takes
// ownership of codec (deleted on failure).
bool OpenIpcVideoDecoder::startCodecLocked(AMediaCodec* codec, AMediaFormat* format)
{
    media_status_t status = AMediaCodec_configure(codec, format, m_window, nullptr, 0);
    if (status != AMEDIA_OK)
    {
        LOGE("Decoder configure failed: {}", static_cast<int>(status));
        m_codec_errors.fetch_add(1);
        AMediaCodec_delete(codec);
        return false;
    }
    status = AMediaCodec_start(codec);
    if (status != AMEDIA_OK)
    {
        LOGE("Decoder start failed: {}", static_cast<int>(status));
        m_codec_errors.fetch_add(1);
        AMediaCodec_delete(codec);
        return false;
    }
    m_codec = codec;
    m_configured.store(true);
    m_output_stop.store(false);
    m_end_of_stream.store(false);
    m_codec_failed.store(false);
    // The gate is handed over here: the output thread must not take m_mutex, which
    // stopCodecLocked() holds while it joins the thread.
    m_output_thread = std::thread(&OpenIpcVideoDecoder::runOutput, this, codec, m_render_gate);
    return true;
}

//===================================================================================
//===================================================================================
// Joins the output thread first, then stops and deletes the codec.
void OpenIpcVideoDecoder::stopCodecLocked()
{
    if (m_codec == nullptr)
    {
        return;
    }
    m_output_stop.store(true);
    if (m_output_thread.joinable())
    {
        m_output_thread.join();
    }
    AMediaCodec_stop(m_codec);
    AMediaCodec_delete(m_codec);
    m_codec = nullptr;
    m_configured.store(false);
    m_codec_failed.store(false);
    m_configured_parameter_sets.clear();
    m_width.store(0);
    m_height.store(0);
}

//===================================================================================
//===================================================================================
// Copies one buffer into a codec input buffer and queues it.
OpenIpcVideoDecoder::SubmitResult OpenIpcVideoDecoder::queueInputLocked(const uint8_t* data,
                                                                        size_t size,
                                                                        int64_t pts_us,
                                                                        uint32_t flags,
                                                                        int64_t timeout_us)
{
    if (m_codec == nullptr || m_codec_failed.load())
    {
        return SubmitResult::Failed;
    }
    const ssize_t index = AMediaCodec_dequeueInputBuffer(m_codec, timeout_us);
    if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
    {
        return SubmitResult::NoBuffer;
    }
    if (index < 0)
    {
        LOGE("Decoder input failed: {}", static_cast<long>(index));
        m_codec_errors.fetch_add(1);
        m_codec_failed.store(true);
        return SubmitResult::Failed;
    }
    size_t capacity = 0;
    uint8_t* buffer = AMediaCodec_getInputBuffer(m_codec, static_cast<size_t>(index), &capacity);
    if (buffer == nullptr || size > capacity)
    {
        LOGW("Decoder input of {} bytes does not fit {} bytes", size, capacity);
        // Hand the dequeued buffer back empty: an index that is never queued is lost to
        // the codec for good.
        AMediaCodec_queueInputBuffer(m_codec, static_cast<size_t>(index), 0, 0, pts_us, 0);
        m_codec_errors.fetch_add(1);
        return SubmitResult::Rejected;
    }
    if (size > 0)
    {
        std::memcpy(buffer, data, size);
    }
    const media_status_t status =
        AMediaCodec_queueInputBuffer(m_codec, static_cast<size_t>(index), 0, size, static_cast<uint64_t>(pts_us), flags);
    if (status != AMEDIA_OK)
    {
        LOGE("Decoder queue input failed: {}", static_cast<int>(status));
        m_codec_errors.fetch_add(1);
        m_codec_failed.store(true);
        return SubmitResult::Failed;
    }
    return SubmitResult::Queued;
}

//===================================================================================
//===================================================================================
// Queues one container sample (playback).
OpenIpcVideoDecoder::SubmitResult OpenIpcVideoDecoder::submitSample(const uint8_t* data,
                                                                    size_t size,
                                                                    int64_t pts_us,
                                                                    bool end_of_stream,
                                                                    int64_t timeout_us)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint32_t flags = end_of_stream ? static_cast<uint32_t>(AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) : 0U;
    return queueInputLocked(data, size, pts_us, flags, timeout_us);
}

//===================================================================================
//===================================================================================
// Reports whether a codec is running.
bool OpenIpcVideoDecoder::hasCodec() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_codec != nullptr;
}

//===================================================================================
//===================================================================================
// Reports whether the renderer handed over its output window.
bool OpenIpcVideoDecoder::hasWindow() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_window != nullptr;
}

//===================================================================================
//===================================================================================
// Installs the playback pacing gate (applies to codecs started afterwards).
void OpenIpcVideoDecoder::setRenderGate(RenderGate gate)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_has_render_gate.store(static_cast<bool>(gate));
    m_render_gate = std::move(gate);
}

//===================================================================================
//===================================================================================
// Returns a snapshot of the counters.
OpenIpcVideoDecoder::Stats OpenIpcVideoDecoder::stats() const
{
    Stats stats;
    stats.access_units = m_access_units.load();
    stats.decoded_frames = m_decoded_frames.load();
    stats.dropped_waiting_keyframe = m_dropped_waiting_keyframe.load();
    stats.dropped_no_input_buffer = m_dropped_no_input_buffer.load();
    stats.codec_errors = m_codec_errors.load();
    stats.width = m_width.load();
    stats.height = m_height.load();
    // Without m_mutex, which submitAccessUnit() holds for up to 30 ms while the codec has no room. The renderer and the
    // thread that takes the radio signal from USB waited for that.
    stats.configured = m_configured.load();
    stats.h265 = m_h265.load();
    return stats;
}

//===================================================================================
//===================================================================================
// Output thread: releases decoded pictures to the surface and tracks the picture size.
// Ends on a fatal codec error; the owner replaces the codec (codecFailed()).
void OpenIpcVideoDecoder::runOutput(AMediaCodec* codec, RenderGate gate)
{
    gs::render::PictureSpacer spacer;
    // Pictures that wait for their time. The next ones are taken from the codec meanwhile: the spacer has to know when
    // they were finished.
    struct Held
    {
        size_t index;
        int64_t release_us;
    };
    std::deque<Held> held;
    // False when the codec is unusable (released surface, codec error); the owner replaces it (codecFailed()).
    const auto handOver = [this, codec](size_t index, bool render)
    {
        const media_status_t released = AMediaCodec_releaseOutputBuffer(codec, index, render);
        if (released != AMEDIA_OK)
        {
            LOGE("Decoder output release failed: {}", static_cast<int>(released));
            m_codec_errors.fetch_add(1);
            m_codec_failed.store(true);
            return false;
        }
        if (render)
        {
            const uint64_t number = m_decoded_frames.fetch_add(1) + 1;
            if (gs::video::isDirectVideo())
            {
                // Shown by the compositor; the renderer counts all other pictures.
                gs::mcp::noteExternalVideoFrameShown();
                // For the pictures per second in the status line. The renderer has no picture meanwhile, so it
                // does not publish a number of its own.
                gs::latency::markRendered(static_cast<uint32_t>(number));
            }
        }
        return true;
    };
    while (!m_output_stop.load())
    {
        const int64_t before = nowUs();
        if (!held.empty() && held.front().release_us <= before)
        {
            const size_t index = held.front().index;
            held.pop_front();
            if (!handOver(index, true))
            {
                return;
            }
            continue;
        }
        const int64_t wait_us = held.empty() ? kOutputPollUs : std::min(kOutputPollUs, held.front().release_us - before);
        AMediaCodecBufferInfo info = {};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, wait_us);
        if (index >= 0)
        {
            bool render = info.size > 0;
            if (render && gate)
            {
                render = gate(info.presentationTimeUs, m_output_stop);
            }
            const gs::render::DisplayRefresh refresh = gs::video::directVideoRefresh();
            // With even motion the pictures of all cameras wait for their refresh.
            if (render && !gate && (m_spaced.load() || refresh.taken_us != 0) && gs::video::isDirectVideo())
            {
                // The time of a live picture is the one when the codec got it.
                const int64_t release = spacer.releaseTime(info.presentationTimeUs, nowUs(), refresh);
                held.push_back({static_cast<size_t>(index), release});
            }
            else if (!handOver(static_cast<size_t>(index), render))
            {
                return;
            }
            if ((info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0)
            {
                m_end_of_stream.store(true);
            }
        }
        else if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
        {
            AMediaFormat* format = AMediaCodec_getOutputFormat(codec);
            int32_t width = 0;
            int32_t height = 0;
            AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &width);
            AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &height);
            // These sizes give the picture its shape on the screen, so the width is the one with square pixels.
            const auto shown_width = [this](int32_t pixels) { return m_squeezed ? pixels * 4 / 3 : pixels; };
            gs::video::setExternalVideoBufferSize(shown_width(width), height);
            int32_t crop_left = 0;
            int32_t crop_top = 0;
            int32_t crop_right = 0;
            int32_t crop_bottom = 0;
            // The SurfaceTexture transform already applies the crop; the displayed
            // picture size is the crop rectangle (e.g. 1920x1080 inside 1920x1088).
            if (AMediaFormat_getInt32(format, "crop-left", &crop_left) &&
                AMediaFormat_getInt32(format, "crop-top", &crop_top) &&
                AMediaFormat_getInt32(format, "crop-right", &crop_right) &&
                AMediaFormat_getInt32(format, "crop-bottom", &crop_bottom))
            {
                width = crop_right - crop_left + 1;
                height = crop_bottom - crop_top + 1;
            }
            AMediaFormat_delete(format);
            if (width > 0 && height > 0)
            {
                m_width.store(width);
                m_height.store(height);
                gs::video::setExternalVideoFrameSize(shown_width(width), height);
                LOGI("Decoder output {}x{}", width, height);
            }
        }
        else if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER && index != AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
        {
            LOGE("Decoder output failed: {}", static_cast<long>(index));
            m_codec_errors.fetch_add(1);
            m_codec_failed.store(true);
            return;
        }
    }
}

}
