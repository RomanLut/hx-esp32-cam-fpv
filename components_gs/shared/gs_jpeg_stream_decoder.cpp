#include "gs_jpeg_stream_decoder.h"

#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstring>

extern "C"
{
#include <jpeglib.h>
}

#include "Log.h"
#include "gs_image_histogram.h"
#include "gs_jpeg_dct_postprocessing.h"
#include "gs_latency_trace.h"

namespace gs::jpeg
{
namespace
{

constexpr uint32_t kDefaultMinDecodeMs = 99;
constexpr int kScanlineBatch = 16;
// Largest JPEG a stream slot holds. Air-unit frames are below ~120 KB even at 1280x720;
// a larger frame is abandoned (counted as broken) instead of reallocating the slot,
// because the worker reads the slot while the receive thread appends to it.
constexpr size_t kStreamSlotCapacity = 512 * 1024;

//===================================================================================
//===================================================================================
// libjpeg error manager whose error_exit longjmps back into LibjpegDecoder instead of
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
// next_input_byte (LibjpegDecoder::provide), which is valid because a slot is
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
// init_source hook: nothing to set up.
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

//===================================================================================
//===================================================================================
// libjpeg output color space of an output format.
J_COLOR_SPACE colorSpace(OutputFormat format)
{
    switch (format)
    {
    case OutputFormat::RGB888:
        return JCS_EXT_RGB;
    case OutputFormat::RGB565:
        return JCS_RGB565;
    case OutputFormat::RGBA8888:
    default:
        return JCS_EXT_RGBA;
    }
}

//===================================================================================
//===================================================================================
// Updates the Image Settings histogram from a decoded frame. The helper returns before
// touching the pixels unless the histogram is on screen.
void updateHistogram(const DecodedFrame& frame)
{
    switch (frame.format)
    {
    case OutputFormat::RGB888:
        gs::image_histogram::updateFromRgb888(frame.pixels, frame.width, frame.height, frame.stride);
        break;
    case OutputFormat::RGB565:
        gs::image_histogram::updateFromRgb565(frame.pixels, frame.width, frame.height, frame.stride);
        break;
    case OutputFormat::RGBA8888:
    default:
        gs::image_histogram::updateFromRgba8888(frame.pixels, frame.width, frame.height, frame.stride);
        break;
    }
}

} // namespace

//===================================================================================
//===================================================================================
// Bytes per pixel of an output format.
int bytesPerPixel(OutputFormat format)
{
    switch (format)
    {
    case OutputFormat::RGB888:
        return 3;
    case OutputFormat::RGB565:
        return 2;
    case OutputFormat::RGBA8888:
    default:
        return 4;
    }
}

//===================================================================================
//===================================================================================
// One reusable libjpeg-turbo decompressor that decodes a frame while it is still arriving
// (see StreamSource). Every entry point returns NeedData when libjpeg suspended for lack
// of data and can simply be called again after provide(). The entry points use setjmp
// error recovery, so they keep only trivially destructible locals: a longjmp skips C++
// destructors.
class StreamingJpegDecoder::LibjpegDecoder
{
public:
    enum class Step
    {
        NeedData,
        Done,
        Failed
    };

    LibjpegDecoder()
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

    ~LibjpegDecoder()
    {
        jpeg_destroy_decompress(&m_cinfo);
    }

    LibjpegDecoder(const LibjpegDecoder&) = delete;
    LibjpegDecoder& operator=(const LibjpegDecoder&) = delete;

    void beginStream(const uint8_t* base, size_t capacity);
    void provide(size_t available, bool complete);
    Step readHeader(OutputFormat format, const DecodeOptions& options, int& width, int& height);
    // Called after every scanline batch with the number of rows decoded so far.
    using ProgressFn = void (*)(void* context, int rows_decoded);
    Step readRows(uint8_t* pixels, int stride, ProgressFn progress = nullptr, void* progress_context = nullptr);
    // Rows decoded so far in the current frame (valid while readRows returns NeedData).
    int rowsDecoded() const
    {
        return static_cast<int>(m_cinfo.output_scanline);
    }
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
void StreamingJpegDecoder::LibjpegDecoder::beginStream(const uint8_t* base, size_t capacity)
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
void StreamingJpegDecoder::LibjpegDecoder::provide(size_t available, bool complete)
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
// Reads the header and starts decompression to the given format, returning the output
// size on Done. Failed (decompressor reset) if the data is not a decodable JPEG.
StreamingJpegDecoder::LibjpegDecoder::Step
StreamingJpegDecoder::LibjpegDecoder::readHeader(OutputFormat format,
                                                 const DecodeOptions& options,
                                                 int& width,
                                                 int& height)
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
        m_cinfo.out_color_space = colorSpace(format);
        m_cinfo.dither_mode = JDITHER_NONE;
        if (options.fast_dct)
        {
            m_cinfo.dct_method = JDCT_IFAST;
        }
        if (options.fast_upsample)
        {
            m_cinfo.do_fancy_upsampling = FALSE;
        }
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
StreamingJpegDecoder::LibjpegDecoder::Step
StreamingJpegDecoder::LibjpegDecoder::readRows(uint8_t* pixels,
                                               int stride,
                                               ProgressFn progress,
                                               void* progress_context)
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
        if (progress != nullptr)
        {
            progress(progress_context, static_cast<int>(m_cinfo.output_scanline));
        }
    }
    jpeg_abort_decompress(&m_cinfo);
    m_header_read = false;
    return Step::Done;
}

//===================================================================================
//===================================================================================
// Drops the frame being decoded and resets the decompressor.
void StreamingJpegDecoder::LibjpegDecoder::abort()
{
    jpeg_abort_decompress(&m_cinfo);
    m_header_read = false;
}

//===================================================================================
//===================================================================================
// Constructor. Allocates the stream slots once (they are never resized, see
// kStreamSlotCapacity) and starts the decode worker thread.
StreamingJpegDecoder::StreamingJpegDecoder(FrameSink& sink)
    : m_sink(sink)
{
    for (StreamSlot& slot : m_slots)
    {
        slot.data.resize(kStreamSlotCapacity);
    }
    m_thread = std::thread(&StreamingJpegDecoder::workerThreadProc, this);
}

//===================================================================================
//===================================================================================
// Destructor. Signals the worker thread to exit and waits for it to finish.
StreamingJpegDecoder::~StreamingJpegDecoder()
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
StreamingJpegDecoder::StreamSlot* StreamingJpegDecoder::beginStreamLocked(uint32_t frame_id)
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
bool StreamingJpegDecoder::appendToSlotLocked(StreamSlot& slot, const uint8_t* data, size_t size, bool last_part)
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
void StreamingJpegDecoder::submitJpeg(const uint8_t* data, size_t size, uint32_t frame_id)
{
    if (data == nullptr || size == 0)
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
        appendToSlotLocked(*slot, data, size, true);
    }
    m_input_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Feeds one in-order part of a live frame (as accepted by the video frame assembler) to
// the decoder, so decoding runs while the rest of the frame is still arriving. Part 0
// starts a new frame; a part for any frame other than the one being filled is ignored.
void StreamingJpegDecoder::appendStreamPart(uint32_t frame_id,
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
void StreamingJpegDecoder::clearPending()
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
// Returns a snapshot of the current decode statistics without resetting the counters.
StreamingJpegDecoder::Stats StreamingJpegDecoder::statsSnapshot() const
{
    Stats stats;
    stats.broken_frames = m_broken_frames.load();
    stats.input_submitted_count = m_input_submitted_count.load();
    stats.dropped_input_count = m_dropped_input_count.load();
    stats.decoded_count = m_decoded_count.load();
    stats.decoded_total_ms = m_decoded_total_ms.load();
    stats.decoded_min_ms = m_decoded_min_ms.load();
    stats.decoded_max_ms = m_decoded_max_ms.load();
    return stats;
}

//===================================================================================
//===================================================================================
// Returns the current decode statistics and resets all counters to zero.
StreamingJpegDecoder::Stats StreamingJpegDecoder::consumeStats()
{
    Stats stats;
    stats.broken_frames = m_broken_frames.exchange(0);
    stats.input_submitted_count = m_input_submitted_count.exchange(0);
    stats.dropped_input_count = m_dropped_input_count.exchange(0);
    stats.decoded_count = m_decoded_count.exchange(0);
    stats.decoded_total_ms = m_decoded_total_ms.exchange(0);
    stats.decoded_min_ms = m_decoded_min_ms.exchange(kDefaultMinDecodeMs);
    stats.decoded_max_ms = m_decoded_max_ms.exchange(0);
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
int StreamingJpegDecoder::pickSlotLocked()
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
void StreamingJpegDecoder::workerThreadProc()
{
    // No CPU affinity on purpose. On the Oculus Go, VrApi pins cpu0-1 at 1286-1593 MHz
    // and cpu2-3 at 1056 MHz, and the scheduler runs this thread on cpu2-3 ~85% of the
    // time. Pinning it to the higher-clocked cpu0-1 was measured slower (decode median
    // 14.8 -> 22 ms) and caused VrApi stale frames: those cores also run VrApi threads.
    LibjpegDecoder jpeg_decoder;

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
// suspends, stops if the frame is abandoned, and once all rows are decoded updates the
// statistics and the histogram and hands the frame to the sink. When the sink asks for CPU
// postprocessing, the postprocess threads deblock and dither decoded rows as they come, so
// only the last block row is filtered after the frame completes.
void StreamingJpegDecoder::decodeSlot(StreamSlot& slot, LibjpegDecoder& jpeg_decoder)
{
    uint32_t frame_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        frame_id = slot.frame_id;
    }
    jpeg_decoder.beginStream(slot.data.data(), slot.data.size());

    const OutputFormat format = m_sink.outputFormat();
    const DecodeOptions options = m_sink.decodeOptions();
    DecodedFrame frame;
    frame.frame_id = frame_id;
    frame.format = format;
    bool header_done = false;
    bool cpu_postprocess = false;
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
                if (header_done)
                {
                    if (cpu_postprocess)
                    {
                        m_postprocess_threads.cancel();
                    }
                    m_sink.abortFrame();
                }
                return;
            }
            state = slot.state;
            available = slot.size.load(std::memory_order_acquire);
            complete_tp = slot.complete_tp;
        }
        if (state == SlotState::Abandoned || state == SlotState::Free)
        {
            jpeg_decoder.abort();
            if (header_done)
            {
                if (cpu_postprocess)
                {
                    m_postprocess_threads.cancel();
                }
                m_sink.abortFrame();
            }
            return;
        }
        complete = state == SlotState::Complete;
        seen = available;
        jpeg_decoder.provide(available, complete);

        if (!header_done)
        {
            const LibjpegDecoder::Step step = jpeg_decoder.readHeader(format, options, frame.width, frame.height);
            if (step == LibjpegDecoder::Step::NeedData && !complete)
            {
                continue;
            }
            if (step != LibjpegDecoder::Step::Done)
            {
                jpeg_decoder.abort();
                m_broken_frames.fetch_add(1);
                return;
            }
            frame.stride = frame.width * bytesPerPixel(format);
            frame.size = static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height);
            frame.pixels = m_sink.beginFrame(frame_id, frame.width, frame.height, frame.stride);
            if (frame.pixels == nullptr)
            {
                jpeg_decoder.abort();
                return;
            }
            header_done = true;
            // The DQT tables are in the header, which libjpeg has read completely.
            gs::render::buildJpegDctPostprocessingParams(slot.data.data(), available, frame.postprocessing_params);
            const PostprocessLocation location = m_sink.postprocessLocation();
            const bool cpu_capable = format != OutputFormat::RGB565;
            const bool deblock = frame.postprocessing_params.deblocking_strength > 0.0f;
            const bool dither = frame.postprocessing_params.dithering_strength > 0.0f;
            cpu_postprocess = (deblock || dither) && cpu_capable && location == PostprocessLocation::CpuThreads;
            if (cpu_postprocess)
            {
                m_postprocess_threads.begin(frame.pixels, frame.width, frame.height, frame.stride,
                                            bytesPerPixel(format), frame.postprocessing_params,
                                            [this](int rows) { m_sink.rowsReady(rows); });
            }
        }

        // Report progress after every scanline batch, not only when libjpeg runs out of
        // data: the end of a frame often arrives in a burst that libjpeg decodes without
        // suspending, and the postprocess threads would otherwise get those rows only after
        // the whole frame is decoded (that wait was most of the time between frame
        // completion and pixels ready with CPU postprocessing).
        const LibjpegDecoder::ProgressFn postprocess_progress = [](void* context, int rows)
        {
            static_cast<StreamingJpegDecoder*>(context)->m_postprocess_threads.rowsDecoded(rows);
        };
        const LibjpegDecoder::ProgressFn sink_progress = [](void* context, int rows)
        {
            static_cast<StreamingJpegDecoder*>(context)->m_sink.rowsReady(rows);
        };
        const LibjpegDecoder::Step step = jpeg_decoder.readRows(frame.pixels,
                                                                frame.stride,
                                                                cpu_postprocess ? postprocess_progress : sink_progress,
                                                                this);
        if (step == LibjpegDecoder::Step::Done)
        {
            if (cpu_postprocess)
            {
                m_postprocess_threads.finish();
                frame.postprocessing_params.deblocking_strength = 0.0f;
                frame.postprocessing_params.dithering_strength = 0.0f;
            }
            break;
        }
        if (cpu_postprocess && step == LibjpegDecoder::Step::NeedData)
        {
            m_postprocess_threads.rowsDecoded(jpeg_decoder.rowsDecoded());
        }
        if (step == LibjpegDecoder::Step::Failed || complete)
        {
            jpeg_decoder.abort();
            if (cpu_postprocess)
            {
                m_postprocess_threads.cancel();
            }
            m_sink.abortFrame();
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

    updateHistogram(frame);
    m_sink.finishFrame(frame);
}

}
