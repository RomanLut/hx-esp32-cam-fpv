#include "android_bitmap_jpeg_decoder.h"
#include "../../../../../components/common/Clock.h"

#include <jni.h>
#include <android/asset_manager.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <vector>

#include "Log.h"
#include "gs_shared_state.h"
#include "gs_latency_trace.h"
#include "gs_video_stabilization_shared.h"

namespace
{

constexpr size_t kMaxPooledPixelBuffers = 4;

JavaVM* g_java_vm = nullptr;
AAssetManager* g_asset_manager = nullptr;

//===================================================================================
//===================================================================================
// Converts the shared decoder statistics to the Android bridge's DecodeStats.
AndroidBitmapJpegDecoder::DecodeStats toDecodeStats(const gs::jpeg::StreamingJpegDecoder::Stats& source)
{
    AndroidBitmapJpegDecoder::DecodeStats stats;
    stats.broken_frames = source.broken_frames;
    stats.input_submitted_count = source.input_submitted_count;
    stats.overwritten_pending_count = source.dropped_input_count;
    stats.decoded_count = source.decoded_count;
    stats.decoded_total_ms = source.decoded_total_ms;
    stats.decoded_min_ms = source.decoded_min_ms;
    stats.decoded_max_ms = source.decoded_max_ms;
    return stats;
}

} // namespace

//===================================================================================
//===================================================================================
// Recycles decoded-frame pixel buffers. The renderer keeps a frame's buffer alive through
// the shared_ptr passed to submitFrame and drops it when a newer frame replaces it, so
// only a few buffers circulate; reusing them avoids allocating (and page-zeroing) ~1.4 MB
// per frame. A buffer released after the decoder is gone is simply freed.
class AndroidBitmapJpegDecoder::PixelBufferPool : public std::enable_shared_from_this<PixelBufferPool>
{
public:
    std::shared_ptr<std::vector<uint8_t>> acquire(size_t size);

private:
    std::mutex m_mutex;
    std::vector<std::unique_ptr<std::vector<uint8_t>>> m_free;
};

//===================================================================================
//===================================================================================
// Returns a buffer of exactly size bytes (contents undefined) that goes back to the pool
// when its last reference is released.
std::shared_ptr<std::vector<uint8_t>> AndroidBitmapJpegDecoder::PixelBufferPool::acquire(size_t size)
{
    std::unique_ptr<std::vector<uint8_t>> buffer;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_free.empty())
        {
            buffer = std::move(m_free.back());
            m_free.pop_back();
        }
    }
    if (!buffer)
    {
        buffer = std::make_unique<std::vector<uint8_t>>();
    }
    buffer->resize(size);

    std::weak_ptr<PixelBufferPool> weak_pool = weak_from_this();
    return std::shared_ptr<std::vector<uint8_t>>(
        buffer.release(),
        [weak_pool](std::vector<uint8_t>* released)
        {
            std::unique_ptr<std::vector<uint8_t>> owned(released);
            std::shared_ptr<PixelBufferPool> pool = weak_pool.lock();
            if (!pool)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(pool->m_mutex);
            if (pool->m_free.size() < kMaxPooledPixelBuffers)
            {
                pool->m_free.push_back(std::move(owned));
            }
        });
}

//===================================================================================
//===================================================================================
// Returns the global JavaVM pointer set during JNI_OnLoad.
JavaVM* androidGetJavaVm()
{
    return g_java_vm;
}

//===================================================================================
//===================================================================================
// Returns the global AAssetManager pointer set via androidSetAssetManager.
AAssetManager* androidGetAssetManager()
{
    return g_asset_manager;
}

//===================================================================================
//===================================================================================
// Stores the AAssetManager pointer for use by native code.
void androidSetAssetManager(AAssetManager* asset_manager)
{
    g_asset_manager = asset_manager;
}

//===================================================================================
//===================================================================================
// Defined in native_bridge.cpp — looks up NativeCore.createRecordingFd for MediaStore recording.
void initRecordingJniRefs(JNIEnv* env);

// Defined in android_serial_telemetry.cpp — caches NativeCore.serialTelemetryWrite.
void initSerialTelemetryJniRefs(JNIEnv* env);

// Defined in android_external_video.cpp - caches the ExternalVideoSurface Kotlin class.
void initExternalVideoJniRefs(JNIEnv* env);

//===================================================================================
//===================================================================================
// Called by the JVM when the native library is loaded. Stores the JavaVM pointer and
// caches the JNI references of the recording and serial telemetry bridges.
jint JNI_OnLoad(JavaVM* vm, void* /* reserved */)
{
    g_java_vm = vm;

    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr)
    {
        return JNI_ERR;
    }

    initRecordingJniRefs(env);
    initSerialTelemetryJniRefs(env);
    initExternalVideoJniRefs(env);

    return JNI_VERSION_1_6;
}

//===================================================================================
//===================================================================================
// Constructor. Starts the shared streaming decoder last, once the pixel pool exists.
AndroidBitmapJpegDecoder::AndroidBitmapJpegDecoder(GsVideoRenderer& renderer)
    : m_renderer(renderer),
      m_pixel_pool(std::make_shared<PixelBufferPool>())
{
    m_decoder = std::make_unique<gs::jpeg::StreamingJpegDecoder>(*this);
}

//===================================================================================
//===================================================================================
// Destructor. Stops the decoder worker before the sink state it uses is destroyed.
AndroidBitmapJpegDecoder::~AndroidBitmapJpegDecoder()
{
    m_decoder.reset();
}

//===================================================================================
//===================================================================================
// Decodes a whole JPEG frame (recording playback).
void AndroidBitmapJpegDecoder::submitJpeg(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id)
{
    if (!jpeg_buffer || jpeg_buffer->data.empty())
    {
        return;
    }
    m_decoder->submitJpeg(jpeg_buffer->data.data(), jpeg_buffer->data.size(), frame_id);
}

//===================================================================================
//===================================================================================
// Feeds one in-order part of a live frame to the streaming decoder.
void AndroidBitmapJpegDecoder::appendStreamPart(uint32_t frame_id,
                                                uint8_t part_index,
                                                const uint8_t* data,
                                                size_t size,
                                                bool last_part)
{
    m_decoder->appendStreamPart(frame_id, part_index, data, size, last_part);
}

//===================================================================================
//===================================================================================
// Drops queued and in-progress frames (playback start / stop).
void AndroidBitmapJpegDecoder::clearPending()
{
    m_decoder->clearPending();
}

//===================================================================================
//===================================================================================
// Returns the total number of decoded frames submitted to the renderer since construction.
uint64_t AndroidBitmapJpegDecoder::submittedFrameCount() const
{
    return m_submitted_frames.load();
}

//===================================================================================
//===================================================================================
// Returns a snapshot of the current decode statistics without resetting the counters.
AndroidBitmapJpegDecoder::DecodeStats AndroidBitmapJpegDecoder::statsSnapshot() const
{
    return toDecodeStats(m_decoder->statsSnapshot());
}

//===================================================================================
//===================================================================================
// Returns the current decode statistics and resets all counters to zero.
AndroidBitmapJpegDecoder::DecodeStats AndroidBitmapJpegDecoder::consumeStats()
{
    return toDecodeStats(m_decoder->consumeStats());
}

//===================================================================================
//===================================================================================
// FrameSink: libjpeg defaults (ISLOW IDCT, fancy upsampling), what Android's
// BitmapFactory used before, so the picture is unchanged.
gs::jpeg::DecodeOptions AndroidBitmapJpegDecoder::decodeOptions()
{
    return {};
}

//===================================================================================
//===================================================================================
// FrameSink: RGBA8888 or RGB565 as selected by the GS postprocessing pipeline mode.
gs::jpeg::OutputFormat AndroidBitmapJpegDecoder::outputFormat()
{
    return s_postprocessingState.pipeline_mode == PostprocessingState::PipelineMode::RGB565
        ? gs::jpeg::OutputFormat::RGB565
        : gs::jpeg::OutputFormat::RGBA8888;
}

//===================================================================================
//===================================================================================
// FrameSink: takes a pooled pixel buffer for the frame.
uint8_t* AndroidBitmapJpegDecoder::beginFrame(uint32_t /* frame_id */, int /* width */, int height, int stride)
{
    m_frame_buffer = m_pixel_pool->acquire(static_cast<size_t>(stride) * static_cast<size_t>(height));
    return m_frame_buffer->data();
}

//===================================================================================
//===================================================================================
// FrameSink: returns the frame's buffer to the pool.
void AndroidBitmapJpegDecoder::abortFrame()
{
    m_frame_buffer.reset();
}

//===================================================================================
//===================================================================================
// FrameSink: runs stabilization on the decoded pixels and submits them to the renderer.
void AndroidBitmapJpegDecoder::finishFrame(const gs::jpeg::DecodedFrame& frame)
{
    std::shared_ptr<std::vector<uint8_t>> frame_buffer = std::move(m_frame_buffer);
    const bool rgb565 = frame.format == gs::jpeg::OutputFormat::RGB565;
    const GsVisionImageFormat vision_format = rgb565
        ? GS_VISION_IMAGE_FORMAT_RGB565
        : GS_VISION_IMAGE_FORMAT_RGBA8;

    bool run_prepare_after_publish = false;
    gs::stabilization::StabilizationTransform stabilization_transform = {};
    if (gs::stabilization::isEnabled())
    {
        gs::stabilization::estimateFrame(frame.pixels,
                                         frame.size,
                                         frame.width,
                                         frame.height,
                                         frame.stride,
                                         vision_format,
                                         false,
                                         0);
        stabilization_transform = gs::stabilization::updateRenderTrajectoryStateForFrame(
            frame.frame_id,
            static_cast<uint32_t>(frame.width),
            static_cast<uint32_t>(frame.height));
        run_prepare_after_publish = true;
    }
    else
    {
        gs::stabilization::resetRenderTrajectoryState();
    }

    gs::latency::markDecodeEnd(frame.frame_id, Clock::now());
    // The local frame_buffer reference keeps the pixels valid for
    // prepareFrameFeatures below even if the renderer drops the frame first.
    m_renderer.submitFrame(
        frame_buffer,
        frame.pixels,
        frame.size,
        frame.width,
        frame.height,
        frame.stride,
        frame.frame_id,
        rgb565
            ? GsVideoRenderer::PixelFormat::RGB565
            : GsVideoRenderer::PixelFormat::RGBA8888,
        stabilization_transform,
        frame.postprocessing_params);
    m_submitted_frames.fetch_add(1);

    if (run_prepare_after_publish)
    {
        // Mirror Linux ordering: publish first, then precompute next-frame features.
        gs::stabilization::prepareFrameFeatures(frame.pixels,
                                                frame.size,
                                                frame.width,
                                                frame.height,
                                                frame.stride,
                                                vision_format);
    }
}
