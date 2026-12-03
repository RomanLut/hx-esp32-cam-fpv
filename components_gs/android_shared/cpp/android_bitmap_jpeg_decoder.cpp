#include "android_bitmap_jpeg_decoder.h"
#include "../../../../../components/common/Clock.h"

#include <jni.h>
#include <android/asset_manager.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

extern "C"
{
#include <jpeglib.h>
}

#include "Log.h"
#include "gs_jpeg_dct_postprocessing.h"
#include "gs_shared_state.h"
#include "gs_image_histogram.h"
#include "gs_latency_trace.h"
#include "gs_video_stabilization_shared.h"

namespace
{

constexpr uint32_t kDefaultMinDecodeMs = 99;
constexpr size_t kMaxPooledPixelBuffers = 4;
constexpr int kScanlineBatch = 16;

JavaVM* g_java_vm = nullptr;
AAssetManager* g_asset_manager = nullptr;

//===================================================================================
//===================================================================================
// Constructs a DecodeStats value from the given raw counter values.
AndroidBitmapJpegDecoder::DecodeStats makeStats(uint32_t broken_frames,
                                          uint32_t input_submitted_count,
                                          uint32_t dropped_input_count,
                                          uint32_t decoded_count,
                                          uint32_t decoded_total_ms,
                                          uint32_t decoded_min_ms,
                                          uint32_t decoded_max_ms)
{
    AndroidBitmapJpegDecoder::DecodeStats stats;
    stats.broken_frames = broken_frames;
    stats.input_submitted_count = input_submitted_count;
    stats.overwritten_pending_count = dropped_input_count;
    stats.decoded_count = decoded_count;
    stats.decoded_total_ms = decoded_total_ms;
    stats.decoded_min_ms = decoded_min_ms;
    stats.decoded_max_ms = decoded_max_ms;
    return stats;
}

//===================================================================================
//===================================================================================
// libjpeg error manager whose error_exit longjmps back into JpegTurboDecoder instead of
// the library default, which calls exit() and would kill the whole GS process on one
// corrupt frame.
struct JpegErrorManager
{
    jpeg_error_mgr pub;
    jmp_buf jump;
};

//===================================================================================
//===================================================================================
// error_exit hook: abandons the current libjpeg call via longjmp.
void jpegErrorExit(j_common_ptr cinfo)
{
    longjmp(reinterpret_cast<JpegErrorManager*>(cinfo->err)->jump, 1);
}

//===================================================================================
//===================================================================================
// output_message hook: corrupt-data warnings are expected on a lossy radio link and are
// already counted by the decoder stats, so libjpeg's stderr messages are dropped.
void jpegOutputMessage(j_common_ptr /* cinfo */)
{
}

//===================================================================================
//===================================================================================
// One reusable libjpeg-turbo decompressor. Decoding is split into start() (header and
// output size) and finish() (pixels into a caller buffer) so the caller can pick the
// output buffer in between. Both use setjmp error recovery, so they keep only trivially
// destructible locals: a longjmp skips C++ destructors.
// Default libjpeg settings (ISLOW IDCT, fancy upsampling) are kept: they are what
// Android's BitmapFactory used before, so the picture is unchanged.
class JpegTurboDecoder
{
public:
    JpegTurboDecoder()
    {
        m_cinfo.err = jpeg_std_error(&m_error.pub);
        m_error.pub.error_exit = jpegErrorExit;
        m_error.pub.output_message = jpegOutputMessage;
        jpeg_create_decompress(&m_cinfo);
    }

    ~JpegTurboDecoder()
    {
        jpeg_destroy_decompress(&m_cinfo);
    }

    JpegTurboDecoder(const JpegTurboDecoder&) = delete;
    JpegTurboDecoder& operator=(const JpegTurboDecoder&) = delete;

    bool start(const uint8_t* data, size_t size, bool rgb565, int& width, int& height);
    bool finish(uint8_t* pixels, int stride);

private:
    jpeg_decompress_struct m_cinfo = {};
    JpegErrorManager m_error = {};
};

//===================================================================================
//===================================================================================
// Parses the JPEG header and starts decompression to RGBA8888 or RGB565. Returns the
// output size, or false (decompressor reset) if the data is not a decodable JPEG.
bool JpegTurboDecoder::start(const uint8_t* data, size_t size, bool rgb565, int& width, int& height)
{
    if (setjmp(m_error.jump) != 0)
    {
        jpeg_abort_decompress(&m_cinfo);
        return false;
    }

    jpeg_mem_src(&m_cinfo, data, static_cast<unsigned long>(size));
    if (jpeg_read_header(&m_cinfo, TRUE) != JPEG_HEADER_OK)
    {
        jpeg_abort_decompress(&m_cinfo);
        return false;
    }
    m_cinfo.out_color_space = rgb565 ? JCS_RGB565 : JCS_EXT_RGBA;
    m_cinfo.dither_mode = JDITHER_NONE;
    jpeg_start_decompress(&m_cinfo);

    width = static_cast<int>(m_cinfo.output_width);
    height = static_cast<int>(m_cinfo.output_height);
    if (width <= 0 || height <= 0)
    {
        jpeg_abort_decompress(&m_cinfo);
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Decodes all scanlines of the started image into pixels (rows stride bytes apart).
// A truncated frame is not an error here: libjpeg pads the missing part and warns.
bool JpegTurboDecoder::finish(uint8_t* pixels, int stride)
{
    if (setjmp(m_error.jump) != 0)
    {
        jpeg_abort_decompress(&m_cinfo);
        return false;
    }

    JSAMPROW rows[kScanlineBatch];
    while (m_cinfo.output_scanline < m_cinfo.output_height)
    {
        const JDIMENSION first_row = m_cinfo.output_scanline;
        const JDIMENSION row_count = std::min<JDIMENSION>(kScanlineBatch, m_cinfo.output_height - first_row);
        for (JDIMENSION row = 0; row < row_count; row++)
        {
            rows[row] = pixels + static_cast<size_t>(first_row + row) * static_cast<size_t>(stride);
        }
        jpeg_read_scanlines(&m_cinfo, rows, row_count);
    }
    jpeg_finish_decompress(&m_cinfo);
    return true;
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

    return JNI_VERSION_1_6;
}

//===================================================================================
//===================================================================================
// Constructor. Starts the single decode worker thread that processes the decode queue.
AndroidBitmapJpegDecoder::AndroidBitmapJpegDecoder(GsVideoRenderer& renderer)
    : m_renderer(renderer),
      m_pixel_pool(std::make_shared<PixelBufferPool>())
{
    m_thread = std::thread(&AndroidBitmapJpegDecoder::workerThreadProc, this);
}

//===================================================================================
//===================================================================================
// Destructor. Signals worker threads to exit and waits for them to finish.
AndroidBitmapJpegDecoder::~AndroidBitmapJpegDecoder()
{
    m_exit.store(true);
    m_input_cv.notify_all();

    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Enqueues a JPEG buffer for decoding, replacing any previously pending frame.
// Drops the buffer silently if it is empty.
void AndroidBitmapJpegDecoder::submitJpeg(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id)
{
    if (!jpeg_buffer || jpeg_buffer->data.empty())
    {
        return;
    }

    InputFrame input;
    input.jpeg_buffer = std::move(jpeg_buffer);
    input.frame_id = frame_id;

    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        m_input_submitted_count.fetch_add(1);
        if (!m_input_queue.empty())
        {
            m_dropped_input_count.fetch_add(static_cast<uint32_t>(m_input_queue.size()));
            m_input_queue.clear();
        }
        m_input_queue.push_back(std::move(input));
    }
    m_input_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Drops queued JPEG frames that have not yet reached a decoder worker.
void AndroidBitmapJpegDecoder::clearPending()
{
    std::lock_guard<std::mutex> lock(m_input_mutex);
    m_input_queue.clear();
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
    return makeStats(
        m_broken_frames.load(),
        m_input_submitted_count.load(),
        m_dropped_input_count.load(),
        m_decoded_count.load(),
        m_decoded_total_ms.load(),
        m_decoded_min_ms.load(),
        m_decoded_max_ms.load());
}

//===================================================================================
//===================================================================================
// Returns the current decode statistics and resets all counters to zero.
AndroidBitmapJpegDecoder::DecodeStats AndroidBitmapJpegDecoder::consumeStats()
{
    auto stats = makeStats(
        m_broken_frames.exchange(0),
        m_input_submitted_count.exchange(0),
        m_dropped_input_count.exchange(0),
        m_decoded_count.exchange(0),
        m_decoded_total_ms.exchange(0),
        m_decoded_min_ms.exchange(kDefaultMinDecodeMs),
        m_decoded_max_ms.exchange(0));
    if (stats.decoded_count == 0)
    {
        stats.decoded_min_ms = kDefaultMinDecodeMs;
    }
    return stats;
}

//===================================================================================
//===================================================================================
// Worker thread loop: waits for queued JPEG frames, decodes each one with libjpeg-turbo
// into a pooled buffer, and submits the RGBA8888 / RGB565 pixels to the renderer.
void AndroidBitmapJpegDecoder::workerThreadProc()
{
    // No CPU affinity on purpose. On the Oculus Go, VrApi pins cpu0-1 at 1286-1593 MHz
    // and cpu2-3 at 1056 MHz, and the scheduler runs this thread on cpu2-3 ~85% of the
    // time. Pinning it to the higher-clocked cpu0-1 was measured slower (decode median
    // 14.8 -> 22 ms) and caused VrApi stale frames: those cores also run VrApi threads.
    JpegTurboDecoder jpeg_decoder;

    InputFrame input;
    while (true)
    {
        {
            std::unique_lock<std::mutex> lock(m_input_mutex);
            m_input_cv.wait(lock, [this] { return m_exit.load() || !m_input_queue.empty(); });
            if (m_exit.load())
            {
                break;
            }
            input = std::move(m_input_queue.back());
            m_input_queue.clear();
        }
        gs::latency::markDecodeStart(input.frame_id, Clock::now());

        gs::render::VideoPostprocessingParams postprocessing_params = {};
        gs::render::buildJpegDctPostprocessingParams(input.jpeg_buffer->data.data(),
                                                     input.jpeg_buffer->data.size(),
                                                     postprocessing_params);

        const auto decode_begin = Clock::now();
        const bool use_rgb565 =
            s_postprocessingState.pipeline_mode == PostprocessingState::PipelineMode::RGB565;
        int width = 0;
        int height = 0;
        if (!jpeg_decoder.start(input.jpeg_buffer->data.data(),
                                input.jpeg_buffer->data.size(),
                                use_rgb565,
                                width,
                                height))
        {
            input.jpeg_buffer.reset();
            m_broken_frames.fetch_add(1);
            continue;
        }

        const int stride = use_rgb565 ? width * 2 : width * 4;
        const size_t capacity = static_cast<size_t>(stride) * static_cast<size_t>(height);
        std::shared_ptr<std::vector<uint8_t>> frame_buffer = m_pixel_pool->acquire(capacity);
        uint8_t* pixels = frame_buffer->data();
        const bool decoded = jpeg_decoder.finish(pixels, stride);
        input.jpeg_buffer.reset();
        if (!decoded)
        {
            m_broken_frames.fetch_add(1);
            continue;
        }

        const uint32_t duration_ms = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - decode_begin)
                .count());

        // Decoded pixels are counted only while Image Settings draws the histogram;
        // the shared helper returns before touching the frame in every other menu.
        if (use_rgb565)
        {
            gs::image_histogram::updateFromRgb565(pixels, width, height, stride);
        }
        else
        {
            gs::image_histogram::updateFromRgba8888(pixels, width, height, stride);
        }

        m_decoded_count.fetch_add(1);
        m_decoded_total_ms.fetch_add(duration_ms);

        uint32_t current_min = m_decoded_min_ms.load();
        while (duration_ms < current_min &&
               !m_decoded_min_ms.compare_exchange_weak(current_min, duration_ms))
        {
        }

        uint32_t current_max = m_decoded_max_ms.load();
        while (duration_ms > current_max &&
               !m_decoded_max_ms.compare_exchange_weak(current_max, duration_ms))
        {
        }

        bool run_prepare_after_publish = false;
        gs::stabilization::StabilizationTransform stabilization_transform = {};
        const GsVisionImageFormat vision_format = use_rgb565
            ? GS_VISION_IMAGE_FORMAT_RGB565
            : GS_VISION_IMAGE_FORMAT_RGBA8;
        if (gs::stabilization::isEnabled())
        {
            gs::stabilization::estimateFrame(pixels,
                                             capacity,
                                             static_cast<int>(width),
                                             static_cast<int>(height),
                                             static_cast<int>(stride),
                                             vision_format,
                                             false,
                                             0);
            stabilization_transform = gs::stabilization::updateRenderTrajectoryStateForFrame(
                input.frame_id,
                static_cast<uint32_t>(width),
                static_cast<uint32_t>(height));
            run_prepare_after_publish = true;
        }
        else
        {
            gs::stabilization::resetRenderTrajectoryState();
        }

        gs::latency::markDecodeEnd(input.frame_id, Clock::now());
        // The local frame_buffer reference keeps the pixels valid for
        // prepareFrameFeatures below even if the renderer drops the frame first.
        m_renderer.submitFrame(
            frame_buffer,
            pixels,
            capacity,
            static_cast<int>(width),
            static_cast<int>(height),
            static_cast<int>(stride),
            input.frame_id,
            use_rgb565
                ? GsVideoRenderer::PixelFormat::RGB565
                : GsVideoRenderer::PixelFormat::RGBA8888,
            stabilization_transform,
            postprocessing_params);
        m_submitted_frames.fetch_add(1);

        if (run_prepare_after_publish)
        {
            // Mirror Linux ordering: publish first, then precompute next-frame features.
            gs::stabilization::prepareFrameFeatures(pixels,
                                                    capacity,
                                                    static_cast<int>(width),
                                                    static_cast<int>(height),
                                                    static_cast<int>(stride),
                                                    vision_format);
        }
    }
}
