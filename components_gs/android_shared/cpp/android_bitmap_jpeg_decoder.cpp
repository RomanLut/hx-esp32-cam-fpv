#include "android_bitmap_jpeg_decoder.h"
#include "../../../../../components/common/Clock.h"

#include <jni.h>
#include <android/asset_manager.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstring>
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
// Largest JPEG a stream slot holds. Air-unit frames are below ~120 KB even at 1280x720;
// a larger frame is abandoned (counted as broken) instead of reallocating the slot,
// because the worker reads the slot while the receive thread appends to it.
constexpr size_t kStreamSlotCapacity = 512 * 1024;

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
// libjpeg data source over a stream slot that may still be growing. libjpeg runs in its
// suspending-source mode: when the decoder needs bytes that have not arrived yet,
// fill_input_buffer() returns FALSE and libjpeg backs up to the last fully decoded MCU,
// leaving next_input_byte at that restart point. fill_input_buffer() must not hand out
// new bytes itself: it is called mid-MCU from libjpeg's local copy of the read position,
// and moving the source there would desynchronise a later suspension in the same MCU.
// New data is published only between libjpeg calls by extending bytes_in_buffer from
// next_input_byte (JpegTurboDecoder::provide), which is valid because a slot is
// append-only. Once the frame is complete, running out of data inserts a fake EOI, as
// jpeg_mem_src does for a truncated frame.
struct StreamSource
{
    jpeg_source_mgr pub;
    const uint8_t* base;
    size_t capacity;
    bool complete;
};

const JOCTET kFakeEoi[2] = { 0xFF, JPEG_EOI };

//===================================================================================
//===================================================================================
// init_source / term_source hooks: nothing to set up or release.
void streamInitSource(j_decompress_ptr /* cinfo */)
{
}

//===================================================================================
//===================================================================================
// term_source hook: nothing to release; the slot owns the data.
void streamTermSource(j_decompress_ptr /* cinfo */)
{
}

//===================================================================================
//===================================================================================
// fill_input_buffer hook: suspends while the frame is arriving; at the end of a complete
// frame supplies a fake EOI so a truncated frame still finishes decoding.
boolean streamFillInputBuffer(j_decompress_ptr cinfo)
{
    StreamSource* source = reinterpret_cast<StreamSource*>(cinfo->src);
    if (!source->complete)
    {
        return FALSE;
    }
    source->pub.next_input_byte = kFakeEoi;
    source->pub.bytes_in_buffer = sizeof(kFakeEoi);
    return TRUE;
}

//===================================================================================
//===================================================================================
// skip_input_data hook: skips marker payload. A skip past the published data moves the
// read position anyway (bytes_in_buffer becomes 0); provide() resumes from there.
void streamSkipInputData(j_decompress_ptr cinfo, long num_bytes)
{
    if (num_bytes <= 0)
    {
        return;
    }
    StreamSource* source = reinterpret_cast<StreamSource*>(cinfo->src);
    const size_t skip = static_cast<size_t>(num_bytes);
    if (skip <= source->pub.bytes_in_buffer)
    {
        source->pub.next_input_byte += skip;
        source->pub.bytes_in_buffer -= skip;
        return;
    }
    if (source->pub.next_input_byte >= source->base &&
        source->pub.next_input_byte <= source->base + source->capacity)
    {
        const size_t position = static_cast<size_t>(source->pub.next_input_byte - source->base);
        source->pub.next_input_byte = source->base + std::min(source->capacity, position + skip);
    }
    source->pub.bytes_in_buffer = 0;
}

} // namespace

//===================================================================================
//===================================================================================
// One reusable libjpeg-turbo decompressor that decodes a frame while it is still arriving
// (see StreamSource). Every entry point returns NeedData when libjpeg suspended for lack
// of data and can simply be called again after provide(). The entry points use setjmp
// error recovery, so they keep only trivially destructible locals: a longjmp skips C++
// destructors.
// Default libjpeg settings (ISLOW IDCT, fancy upsampling) are kept: they are what
// Android's BitmapFactory used before, so the picture is unchanged.
class AndroidBitmapJpegDecoder::JpegTurboDecoder
{
public:
    enum class Step
    {
        NeedData,
        Done,
        Failed
    };

    JpegTurboDecoder()
    {
        m_cinfo.err = jpeg_std_error(&m_error.pub);
        m_error.pub.error_exit = jpegErrorExit;
        m_error.pub.output_message = jpegOutputMessage;
        jpeg_create_decompress(&m_cinfo);
        m_source.pub.init_source = streamInitSource;
        m_source.pub.fill_input_buffer = streamFillInputBuffer;
        m_source.pub.skip_input_data = streamSkipInputData;
        m_source.pub.resync_to_restart = jpeg_resync_to_restart;
        m_source.pub.term_source = streamTermSource;
    }

    ~JpegTurboDecoder()
    {
        jpeg_destroy_decompress(&m_cinfo);
    }

    JpegTurboDecoder(const JpegTurboDecoder&) = delete;
    JpegTurboDecoder& operator=(const JpegTurboDecoder&) = delete;

    void beginStream(const uint8_t* base, size_t capacity);
    void provide(size_t available, bool complete);
    Step readHeader(bool rgb565, int& width, int& height);
    Step readRows(uint8_t* pixels, int stride);
    void abort();

private:
    jpeg_decompress_struct m_cinfo = {};
    JpegErrorManager m_error = {};
    StreamSource m_source = {};
    bool m_header_read = false;
};

//===================================================================================
//===================================================================================
// Starts a new frame whose data is (or will be) at base; nothing is available yet.
void AndroidBitmapJpegDecoder::JpegTurboDecoder::beginStream(const uint8_t* base, size_t capacity)
{
    jpeg_abort_decompress(&m_cinfo);
    m_header_read = false;
    m_source.base = base;
    m_source.capacity = capacity;
    m_source.complete = false;
    m_source.pub.next_input_byte = base;
    m_source.pub.bytes_in_buffer = 0;
    m_cinfo.src = &m_source.pub;
}

//===================================================================================
//===================================================================================
// Publishes the first `available` bytes of the frame (and whether it is complete) to
// libjpeg. Called only between libjpeg calls, from libjpeg's committed read position.
void AndroidBitmapJpegDecoder::JpegTurboDecoder::provide(size_t available, bool complete)
{
    m_source.complete = complete;
    const JOCTET* position = m_source.pub.next_input_byte;
    if (position < m_source.base || position > m_source.base + m_source.capacity)
    {
        return;  // already reading the fake EOI
    }
    const size_t consumed = static_cast<size_t>(position - m_source.base);
    m_source.pub.bytes_in_buffer = available > consumed ? available - consumed : 0;
}

//===================================================================================
//===================================================================================
// Reads the header and starts decompression to RGBA8888 or RGB565, returning the output
// size on Done. Failed (decompressor reset) if the data is not a decodable JPEG.
AndroidBitmapJpegDecoder::JpegTurboDecoder::Step
AndroidBitmapJpegDecoder::JpegTurboDecoder::readHeader(bool rgb565, int& width, int& height)
{
    if (setjmp(m_error.jump) != 0)
    {
        jpeg_abort_decompress(&m_cinfo);
        m_header_read = false;
        return Step::Failed;
    }

    if (!m_header_read)
    {
        const int header = jpeg_read_header(&m_cinfo, TRUE);
        if (header == JPEG_SUSPENDED)
        {
            return Step::NeedData;
        }
        if (header != JPEG_HEADER_OK)
        {
            jpeg_abort_decompress(&m_cinfo);
            return Step::Failed;
        }
        m_header_read = true;
        m_cinfo.out_color_space = rgb565 ? JCS_RGB565 : JCS_EXT_RGBA;
        m_cinfo.dither_mode = JDITHER_NONE;
    }
    if (!jpeg_start_decompress(&m_cinfo))
    {
        return Step::NeedData;
    }

    width = static_cast<int>(m_cinfo.output_width);
    height = static_cast<int>(m_cinfo.output_height);
    if (width <= 0 || height <= 0)
    {
        jpeg_abort_decompress(&m_cinfo);
        m_header_read = false;
        return Step::Failed;
    }
    return Step::Done;
}

//===================================================================================
//===================================================================================
// Decodes as many scanlines into pixels (rows stride bytes apart) as the published data
// allows. Done once every row is decoded; the decompressor is then reset without waiting
// for the EOI marker, which adds nothing to the picture.
// A truncated frame is not an error here: libjpeg pads the missing part and warns.
AndroidBitmapJpegDecoder::JpegTurboDecoder::Step
AndroidBitmapJpegDecoder::JpegTurboDecoder::readRows(uint8_t* pixels, int stride)
{
    if (setjmp(m_error.jump) != 0)
    {
        jpeg_abort_decompress(&m_cinfo);
        m_header_read = false;
        return Step::Failed;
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
        if (jpeg_read_scanlines(&m_cinfo, rows, row_count) == 0)
        {
            return Step::NeedData;
        }
    }
    jpeg_abort_decompress(&m_cinfo);
    m_header_read = false;
    return Step::Done;
}

//===================================================================================
//===================================================================================
// Drops the frame being decoded and resets the decompressor.
void AndroidBitmapJpegDecoder::JpegTurboDecoder::abort()
{
    jpeg_abort_decompress(&m_cinfo);
    m_header_read = false;
}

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
// Constructor. Allocates the stream slots once (they are never resized, see
// kStreamSlotCapacity) and starts the decode worker thread.
AndroidBitmapJpegDecoder::AndroidBitmapJpegDecoder(GsVideoRenderer& renderer)
    : m_renderer(renderer),
      m_pixel_pool(std::make_shared<PixelBufferPool>())
{
    for (StreamSlot& slot : m_slots)
    {
        slot.data.resize(kStreamSlotCapacity);
    }
    m_thread = std::thread(&AndroidBitmapJpegDecoder::workerThreadProc, this);
}

//===================================================================================
//===================================================================================
// Destructor. Signals the worker thread to exit and waits for it to finish.
AndroidBitmapJpegDecoder::~AndroidBitmapJpegDecoder()
{
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        m_exit.store(true);
    }
    m_input_cv.notify_all();

    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Starts a stream slot for a new frame. A frame still being filled was given up by the
// assembler (a part went missing), so it is abandoned. The slot the worker is decoding is
// never reused; when no other slot is free, the oldest completed frame the worker has not
// started yet is dropped.
AndroidBitmapJpegDecoder::StreamSlot* AndroidBitmapJpegDecoder::beginStreamLocked(uint32_t frame_id)
{
    if (m_filling_slot != nullptr)
    {
        const bool owned = m_worker_slot >= 0 && &m_slots[static_cast<size_t>(m_worker_slot)] == m_filling_slot;
        m_filling_slot->state = owned ? SlotState::Abandoned : SlotState::Free;
        m_filling_slot = nullptr;
    }

    StreamSlot* target = nullptr;
    for (size_t index = 0; index < m_slots.size(); index++)
    {
        StreamSlot& slot = m_slots[index];
        if (static_cast<int>(index) != m_worker_slot &&
            (slot.state == SlotState::Free || slot.state == SlotState::Abandoned))
        {
            target = &slot;
            break;
        }
    }
    if (target == nullptr)
    {
        for (size_t index = 0; index < m_slots.size(); index++)
        {
            StreamSlot& slot = m_slots[index];
            if (static_cast<int>(index) != m_worker_slot && slot.state == SlotState::Complete &&
                (target == nullptr || slot.sequence < target->sequence))
            {
                target = &slot;
            }
        }
        if (target == nullptr)
        {
            return nullptr;
        }
        m_dropped_input_count.fetch_add(1);
    }

    target->frame_id = frame_id;
    target->size.store(0, std::memory_order_relaxed);
    target->state = SlotState::Filling;
    target->sequence = ++m_stream_sequence;
    m_filling_slot = target;
    m_input_submitted_count.fetch_add(1);
    return target;
}

//===================================================================================
//===================================================================================
// Appends data to a filling slot and publishes the new size (release: the worker reads
// the bytes below the size it loads with acquire). last_part completes the frame. A
// frame larger than the slot is abandoned and counted as broken.
bool AndroidBitmapJpegDecoder::appendToSlotLocked(StreamSlot& slot, const uint8_t* data, size_t size, bool last_part)
{
    const size_t offset = slot.size.load(std::memory_order_relaxed);
    if (size > slot.data.size() - offset)
    {
        const bool owned = m_worker_slot >= 0 && &m_slots[static_cast<size_t>(m_worker_slot)] == &slot;
        slot.state = owned ? SlotState::Abandoned : SlotState::Free;
        if (m_filling_slot == &slot)
        {
            m_filling_slot = nullptr;
        }
        m_broken_frames.fetch_add(1);
        return false;
    }
    if (size > 0)
    {
        memcpy(slot.data.data() + offset, data, size);
        slot.size.store(offset + size, std::memory_order_release);
    }
    if (last_part)
    {
        slot.state = SlotState::Complete;
        slot.complete_tp = Clock::now();
        if (m_filling_slot == &slot)
        {
            m_filling_slot = nullptr;
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
// Decodes a whole JPEG frame (recording playback). The frame goes through the same
// stream slots as live video, already complete.
void AndroidBitmapJpegDecoder::submitJpeg(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id)
{
    if (!jpeg_buffer || jpeg_buffer->data.empty())
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        StreamSlot* slot = beginStreamLocked(frame_id);
        if (slot == nullptr)
        {
            return;
        }
        appendToSlotLocked(*slot, jpeg_buffer->data.data(), jpeg_buffer->data.size(), true);
    }
    m_input_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Feeds one in-order part of a live frame (as accepted by the video frame assembler) to
// the decoder, so decoding runs while the rest of the frame is still arriving. Part 0
// starts a new frame; a part for any frame other than the one being filled is ignored.
void AndroidBitmapJpegDecoder::appendStreamPart(uint32_t frame_id,
                                                uint8_t part_index,
                                                const uint8_t* data,
                                                size_t size,
                                                bool last_part)
{
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        StreamSlot* slot = nullptr;
        if (part_index == 0)
        {
            slot = beginStreamLocked(frame_id);
        }
        else if (m_filling_slot != nullptr && m_filling_slot->frame_id == frame_id)
        {
            slot = m_filling_slot;
        }
        if (slot == nullptr)
        {
            return;
        }
        appendToSlotLocked(*slot, data, size, last_part);
    }
    m_input_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Drops queued and in-progress frames (playback start / stop). A frame the worker is
// decoding is abandoned; the worker notices and drops it.
void AndroidBitmapJpegDecoder::clearPending()
{
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        for (size_t index = 0; index < m_slots.size(); index++)
        {
            StreamSlot& slot = m_slots[index];
            if (slot.state == SlotState::Filling || slot.state == SlotState::Complete)
            {
                slot.state = static_cast<int>(index) == m_worker_slot ? SlotState::Abandoned : SlotState::Free;
            }
        }
        m_filling_slot = nullptr;
    }
    m_input_cv.notify_all();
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
// Chooses the next slot for the worker: the newest completed frame (older completed ones
// that were never started are dropped), otherwise the frame still being filled. Frees
// abandoned slots the worker does not own. Returns -1 when there is nothing to decode.
int AndroidBitmapJpegDecoder::pickSlotLocked()
{
    int newest_complete = -1;
    int filling = -1;
    for (size_t index = 0; index < m_slots.size(); index++)
    {
        StreamSlot& slot = m_slots[index];
        if (slot.state == SlotState::Abandoned)
        {
            slot.state = SlotState::Free;
        }
        else if (slot.state == SlotState::Complete)
        {
            if (newest_complete < 0 || slot.sequence > m_slots[static_cast<size_t>(newest_complete)].sequence)
            {
                newest_complete = static_cast<int>(index);
            }
        }
        else if (slot.state == SlotState::Filling)
        {
            filling = static_cast<int>(index);
        }
    }

    if (newest_complete >= 0)
    {
        for (size_t index = 0; index < m_slots.size(); index++)
        {
            StreamSlot& slot = m_slots[index];
            if (static_cast<int>(index) != newest_complete && slot.state == SlotState::Complete)
            {
                slot.state = SlotState::Free;
                m_dropped_input_count.fetch_add(1);
            }
        }
        m_worker_slot = newest_complete;
        return newest_complete;
    }
    m_worker_slot = filling;
    return filling;
}

//===================================================================================
//===================================================================================
// Worker thread loop: takes the next frame and decodes it with decodeSlot(), then frees
// its slot.
void AndroidBitmapJpegDecoder::workerThreadProc()
{
    // No CPU affinity on purpose. On the Oculus Go, VrApi pins cpu0-1 at 1286-1593 MHz
    // and cpu2-3 at 1056 MHz, and the scheduler runs this thread on cpu2-3 ~85% of the
    // time. Pinning it to the higher-clocked cpu0-1 was measured slower (decode median
    // 14.8 -> 22 ms) and caused VrApi stale frames: those cores also run VrApi threads.
    JpegTurboDecoder jpeg_decoder;

    while (true)
    {
        int index = -1;
        {
            std::unique_lock<std::mutex> lock(m_input_mutex);
            m_input_cv.wait(lock, [this, &index]
            {
                if (m_exit.load())
                {
                    return true;
                }
                index = pickSlotLocked();
                return index >= 0;
            });
            if (m_exit.load())
            {
                m_worker_slot = -1;
                break;
            }
        }

        StreamSlot& slot = m_slots[static_cast<size_t>(index)];
        decodeSlot(slot, jpeg_decoder);

        std::lock_guard<std::mutex> lock(m_input_mutex);
        if (m_filling_slot == &slot)
        {
            // Decoding failed before the frame finished arriving: stop filling it.
            m_filling_slot = nullptr;
        }
        slot.state = SlotState::Free;
        m_worker_slot = -1;
    }
}

//===================================================================================
//===================================================================================
// Decodes one frame while its data arrives: waits for more data whenever libjpeg
// suspends, stops if the frame is abandoned, and once all rows are decoded runs the same
// post-decode steps as before (histogram, stabilization) and submits the pixels.
// The decode statistics and the latency trace's decode stage measure from frame
// completion to pixels ready, i.e. the decode time that still adds to latency.
void AndroidBitmapJpegDecoder::decodeSlot(StreamSlot& slot, JpegTurboDecoder& jpeg_decoder)
{
    uint32_t frame_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        frame_id = slot.frame_id;
    }
    jpeg_decoder.beginStream(slot.data.data(), slot.data.size());

    const bool use_rgb565 =
        s_postprocessingState.pipeline_mode == PostprocessingState::PipelineMode::RGB565;
    gs::render::VideoPostprocessingParams postprocessing_params = {};
    std::shared_ptr<std::vector<uint8_t>> frame_buffer;
    uint8_t* pixels = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;
    size_t capacity = 0;
    bool header_done = false;
    size_t seen = 0;
    bool complete = false;
    Clock::time_point complete_tp = {};

    while (true)
    {
        size_t available = 0;
        SlotState state = SlotState::Filling;
        {
            std::unique_lock<std::mutex> lock(m_input_mutex);
            m_input_cv.wait(lock, [this, &slot, seen]
            {
                return m_exit.load() || slot.state != SlotState::Filling ||
                    slot.size.load(std::memory_order_acquire) > seen;
            });
            if (m_exit.load())
            {
                jpeg_decoder.abort();
                return;
            }
            state = slot.state;
            available = slot.size.load(std::memory_order_acquire);
            complete_tp = slot.complete_tp;
        }
        if (state == SlotState::Abandoned || state == SlotState::Free)
        {
            jpeg_decoder.abort();
            return;
        }
        complete = state == SlotState::Complete;
        seen = available;
        jpeg_decoder.provide(available, complete);

        if (!header_done)
        {
            const JpegTurboDecoder::Step step = jpeg_decoder.readHeader(use_rgb565, width, height);
            if (step == JpegTurboDecoder::Step::NeedData && !complete)
            {
                continue;
            }
            if (step != JpegTurboDecoder::Step::Done)
            {
                jpeg_decoder.abort();
                m_broken_frames.fetch_add(1);
                return;
            }
            header_done = true;
            stride = use_rgb565 ? width * 2 : width * 4;
            capacity = static_cast<size_t>(stride) * static_cast<size_t>(height);
            frame_buffer = m_pixel_pool->acquire(capacity);
            pixels = frame_buffer->data();
            // The DQT tables are in the header, which libjpeg has read completely.
            gs::render::buildJpegDctPostprocessingParams(slot.data.data(), available, postprocessing_params);
        }

        const JpegTurboDecoder::Step step = jpeg_decoder.readRows(pixels, stride);
        if (step == JpegTurboDecoder::Step::Done)
        {
            break;
        }
        if (step == JpegTurboDecoder::Step::Failed || complete)
        {
            jpeg_decoder.abort();
            m_broken_frames.fetch_add(1);
            return;
        }
    }

    // All rows need the frame's last entropy bytes, which arrive with its last part, so
    // the frame is normally complete here; otherwise time it from now.
    const Clock::time_point decode_end = Clock::now();
    if (!complete)
    {
        complete_tp = decode_end;
    }
    gs::latency::markDecodeStart(frame_id, complete_tp);

    const uint32_t duration_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(decode_end - complete_tp).count());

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
            frame_id,
            static_cast<uint32_t>(width),
            static_cast<uint32_t>(height));
        run_prepare_after_publish = true;
    }
    else
    {
        gs::stabilization::resetRenderTrajectoryState();
    }

    gs::latency::markDecodeEnd(frame_id, Clock::now());
    // The local frame_buffer reference keeps the pixels valid for
    // prepareFrameFeatures below even if the renderer drops the frame first.
    m_renderer.submitFrame(
        frame_buffer,
        pixels,
        capacity,
        static_cast<int>(width),
        static_cast<int>(height),
        static_cast<int>(stride),
        frame_id,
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
