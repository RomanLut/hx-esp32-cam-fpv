#pragma once

#include "android_jni_shared.h"
#include "gs_jpeg_stream_decoder.h"
#include "gs_video_renderer.h"
#include "core/video_frame_assembler.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "../../../components/common/Clock.h"

//===================================================================================
//===================================================================================
// Android output side of the shared streaming JPEG decoder (gs::jpeg::StreamingJpegDecoder:
// libjpeg-turbo with Neon, decodes live frames while they arrive). Decodes to the pixel
// format selected from GS postprocessing settings (RGBA8888 or RGB565), runs stabilization
// and submits the pixels to the video renderer. Pixel buffers are recycled through a small
// pool shared with the renderer's frame references.
class AndroidBitmapJpegDecoder : public gs::jpeg::FrameSink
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
    ~AndroidBitmapJpegDecoder() override;

    void submitJpeg(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id);
    void appendStreamPart(uint32_t frame_id, uint8_t part_index, const uint8_t* data, size_t size, bool last_part);
    void clearPending();
    uint64_t submittedFrameCount() const;
    DecodeStats statsSnapshot() const;
    DecodeStats consumeStats();

    gs::jpeg::DecodeOptions decodeOptions() override;
    gs::jpeg::OutputFormat outputFormat() override;
    uint8_t* beginFrame(uint32_t frame_id, int width, int height, int stride) override;
    void abortFrame() override;
    void finishFrame(const gs::jpeg::DecodedFrame& frame) override;

private:
    class PixelBufferPool;

    GsVideoRenderer& m_renderer;
    std::shared_ptr<PixelBufferPool> m_pixel_pool;
    // Buffer of the frame being decoded (decoder worker thread only).
    std::shared_ptr<std::vector<uint8_t>> m_frame_buffer;
    std::atomic<uint64_t> m_submitted_frames = 0;
    // Created last and destroyed first: its worker thread calls the FrameSink methods.
    std::unique_ptr<gs::jpeg::StreamingJpegDecoder> m_decoder;
};
