#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../../components/common/Clock.h"
#include "gs_jpeg_cpu_deblock.h"
#include "gs_video_shader_renderer.h"

namespace gs::jpeg
{

// Pixel layout the decoder writes.
enum class OutputFormat : uint8_t
{
    RGB888,
    RGBA8888,
    RGB565
};

// Where JPEG deblocking / dithering run (GS menu "Postprocessing on").
enum class PostprocessLocation : uint8_t
{
    Gpu,         // artifact pass shader
    CpuThreads   // CpuDeblocker / CpuDitherer threads following the decoder
};

// Bytes per pixel of an output format.
int bytesPerPixel(OutputFormat format);

// libjpeg speed/quality options. The defaults (ISLOW IDCT, fancy upsampling) are libjpeg's.
struct DecodeOptions
{
    bool fast_dct = false;
    bool fast_upsample = false;
};

// One decoded frame handed to the FrameSink.
struct DecodedFrame
{
    uint32_t frame_id = 0;
    uint8_t* pixels = nullptr;
    size_t size = 0;
    int width = 0;
    int height = 0;
    int stride = 0;
    OutputFormat format = OutputFormat::RGBA8888;
    gs::render::VideoPostprocessingParams postprocessing_params = {};
};

//===================================================================================
//===================================================================================
// Platform side of StreamingJpegDecoder: provides the pixel memory of a frame and takes
// the decoded result. All calls come from the decoder's worker thread, one frame at a time.
class FrameSink
{
public:
    virtual ~FrameSink() = default;

    // Decode options and output format of the next frame.
    virtual DecodeOptions decodeOptions() = 0;
    virtual OutputFormat outputFormat() = 0;
    // Where this frame is deblocked / dithered. Work done on the CPU is removed from the
    // frame's postprocessing params (strength 0) before finishFrame, so the GPU skips it.
    virtual PostprocessLocation postprocessLocation() { return PostprocessLocation::Gpu; }
    // Returns memory for height rows of stride bytes, valid until finishFrame/abortFrame.
    virtual uint8_t* beginFrame(uint32_t frame_id, int width, int height, int stride) = 0;
    // The first rows of the frame begun last are final (decoded, and deblocked / dithered when
    // that runs on the CPU). Called in order while the frame arrives, and with all rows before
    // finishFrame; from the worker or a postprocessing thread, never from two at a time.
    virtual void rowsReady(int rows) { (void)rows; }
    // The frame begun last failed or was dropped.
    virtual void abortFrame() = 0;
    // The frame begun last is decoded (all rows written).
    virtual void finishFrame(const DecodedFrame& frame) = 0;
};

//===================================================================================
//===================================================================================
// Decodes JPEG frames with libjpeg-turbo on a single worker thread while they arrive.
//
// The frame's data trickles in over most of a camera frame period, so the worker decodes
// MCU rows as parts are appended and only the last rows remain when the frame completes.
// Frames are held in a few append-only stream slots; the worker reads a slot without a
// lock below its published size while the receive thread appends above it. A frame the
// assembler gives up on (missing part) is abandoned when the next frame starts. When
// several frames are complete, only the newest is decoded.
//
// The latency trace's decode stage and the decode statistics measure from frame
// completion to pixels ready, i.e. the decode time that still adds to latency.
class StreamingJpegDecoder
{
public:
    struct Stats
    {
        uint32_t broken_frames = 0;
        uint32_t input_submitted_count = 0;
        uint32_t dropped_input_count = 0;
        uint32_t decoded_count = 0;
        uint32_t decoded_total_ms = 0;
        uint32_t decoded_min_ms = 99;
        uint32_t decoded_max_ms = 0;
    };

    explicit StreamingJpegDecoder(FrameSink& sink);
    ~StreamingJpegDecoder();

    StreamingJpegDecoder(const StreamingJpegDecoder&) = delete;
    StreamingJpegDecoder& operator=(const StreamingJpegDecoder&) = delete;

    // Whole frame (recording playback); goes through the same slots, already complete.
    void submitJpeg(const uint8_t* data, size_t size, uint32_t frame_id);
    // One in-order part of a live frame as accepted by the video frame assembler.
    void appendStreamPart(uint32_t frame_id, uint8_t part_index, const uint8_t* data, size_t size, bool last_part);
    // Drops queued and in-progress frames.
    void clearPending();
    Stats statsSnapshot() const;
    Stats consumeStats();

private:
    enum class SlotState : uint8_t
    {
        Free,
        Filling,
        Complete,
        Abandoned
    };

    // One frame's JPEG data. data is allocated once and never resized, so the worker can
    // keep reading it while the receive thread appends; size is the published length.
    struct StreamSlot
    {
        std::vector<uint8_t> data;
        std::atomic<size_t> size = 0;
        SlotState state = SlotState::Free;  // guarded by m_input_mutex
        uint32_t frame_id = 0;
        uint64_t sequence = 0;
        Clock::time_point complete_tp = {};
    };

    static constexpr size_t kStreamSlotCount = 3;

    class LibjpegDecoder;

    void workerThreadProc();
    StreamSlot* beginStreamLocked(uint32_t frame_id);
    bool appendToSlotLocked(StreamSlot& slot, const uint8_t* data, size_t size, bool last_part);
    int pickSlotLocked();
    void decodeSlot(StreamSlot& slot, LibjpegDecoder& jpeg_decoder);

    FrameSink& m_sink;
    std::mutex m_input_mutex;
    std::condition_variable m_input_cv;
    std::array<StreamSlot, kStreamSlotCount> m_slots;
    StreamSlot* m_filling_slot = nullptr;  // guarded by m_input_mutex
    int m_worker_slot = -1;                // guarded by m_input_mutex
    uint64_t m_stream_sequence = 0;        // guarded by m_input_mutex
    std::atomic<bool> m_exit = false;
    std::atomic<uint32_t> m_broken_frames = 0;
    std::atomic<uint32_t> m_input_submitted_count = 0;
    std::atomic<uint32_t> m_dropped_input_count = 0;
    std::atomic<uint32_t> m_decoded_count = 0;
    std::atomic<uint32_t> m_decoded_total_ms = 0;
    std::atomic<uint32_t> m_decoded_min_ms = 99;
    std::atomic<uint32_t> m_decoded_max_ms = 0;
    // Used by the worker thread only; destroyed after it is joined (member order).
    CpuPostprocessThreads m_postprocess_threads;
    // Last member: started after everything above is constructed, joined first.
    std::thread m_thread;
};

}
