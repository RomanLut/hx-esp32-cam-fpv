#pragma once

#include "android_jni_shared.h"
#include "gs_video_renderer.h"
#include "core/video_frame_assembler.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../../../components/common/Clock.h"

//===================================================================================
//===================================================================================
// Decodes JPEG frames with libjpeg-turbo (Neon) on a single worker thread and submits the
// pixels to the video renderer in the pipeline format selected from GS postprocessing
// settings (RGBA8888 or RGB565). Pixel buffers are recycled through a small pool shared
// with the renderer's frame references.
//
// Live video is decoded while it arrives: the frame's data trickles in over most of a
// camera frame period, so the worker decodes MCU rows as parts are appended and only the
// last rows remain when the frame completes. Frames are held in a few append-only stream
// slots; the worker reads a slot without a lock below its published size while the
// receive thread appends above it. A frame the assembler gives up on (missing part) is
// abandoned when the next frame starts.
class AndroidBitmapJpegDecoder
{
public:
    struct DecodeStats
    {
        uint32_t broken_frames = 0;
        uint32_t input_submitted_count = 0;
        uint32_t overwritten_pending_count = 0;
        uint32_t decoded_count = 0;
        uint32_t decoded_total_ms = 0;
        uint32_t decoded_min_ms = 99;
        uint32_t decoded_max_ms = 0;
    };

    explicit AndroidBitmapJpegDecoder(GsVideoRenderer& renderer);
    ~AndroidBitmapJpegDecoder();

    void submitJpeg(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id);
    void appendStreamPart(uint32_t frame_id, uint8_t part_index, const uint8_t* data, size_t size, bool last_part);
    void clearPending();
    uint64_t submittedFrameCount() const;
    DecodeStats statsSnapshot() const;
    DecodeStats consumeStats();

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

    class PixelBufferPool;
    class JpegTurboDecoder;

    void workerThreadProc();
    StreamSlot* beginStreamLocked(uint32_t frame_id);
    bool appendToSlotLocked(StreamSlot& slot, const uint8_t* data, size_t size, bool last_part);
    int pickSlotLocked();
    void decodeSlot(StreamSlot& slot, JpegTurboDecoder& jpeg_decoder);

    GsVideoRenderer& m_renderer;
    std::shared_ptr<PixelBufferPool> m_pixel_pool;
    std::mutex m_input_mutex;
    std::condition_variable m_input_cv;
    std::array<StreamSlot, kStreamSlotCount> m_slots;
    StreamSlot* m_filling_slot = nullptr;  // guarded by m_input_mutex
    int m_worker_slot = -1;                // guarded by m_input_mutex
    uint64_t m_stream_sequence = 0;        // guarded by m_input_mutex
    std::thread m_thread;
    std::atomic<bool> m_exit = false;
    std::atomic<uint64_t> m_submitted_frames = 0;
    std::atomic<uint32_t> m_broken_frames = 0;
    std::atomic<uint32_t> m_input_submitted_count = 0;
    std::atomic<uint32_t> m_dropped_input_count = 0;
    std::atomic<uint32_t> m_decoded_count = 0;
    std::atomic<uint32_t> m_decoded_total_ms = 0;
    std::atomic<uint32_t> m_decoded_min_ms = 99;
    std::atomic<uint32_t> m_decoded_max_ms = 0;
};
