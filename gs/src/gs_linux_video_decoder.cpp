#include "gs_linux_video_decoder.h"
#include "Log.h"

#include <algorithm>
#include <cstring>
#include <vector>
#include <deque>
#include <mutex>
#include <memory>
#include <condition_variable>
#include "fmt/format.h"
#include "../../components/common/Clock.h"
#include "Pool.h"
#include "gs_gl_debug.h"
#include "gs_stats.h"
#include "gs_camera_calibration_shared.h"
#include "gs_jpeg_stream_decoder.h"
#include "gs_video_stabilization_shared.h"
#include "gs_shared_state.h"
#include "gs_latency_trace.h"
#include "IHAL.h"
#include <SDL2/SDL.h>

extern "C"
{
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
}

//===================================================================================
//===================================================================================
// One decoded frame (RGB888 pixels) and the GL texture it is uploaded to. Outputs are
// recycled through a pool, so a texture is created once per pooled output.
struct Output
{
    uint32_t pbo;
    size_t pbo_size = 0;
    uint32_t texture=0;
    uint32_t texture_width = 0;
    uint32_t texture_height = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frame_id = 0;
    std::vector<uint8_t> rgb_data;
    gs::render::VideoPostprocessingParams postprocessing_params = {};
    // Stabilization warp computed for this frame; latched with it at upload.
    gs::stabilization::StabilizationTransform stabilization_transform = {};

    ~Output(){
        if(texture != 0)
        {
            glDeleteTextures(1,&texture);
            LOGI("die texture:{}",texture);
        }
        if (pbo != 0)
        {
            glDeleteBuffers(1, &pbo);
        }
    }
};
using Output_ptr = Pool<Output>::Ptr;

//===================================================================================
//===================================================================================
// Decoder state: the shared streaming JPEG decoder, the decoded outputs waiting for the
// render thread, and the outputs the render thread holds (current texture and a few
// previous ones for the debug previous-frame toggle).
struct gs_linux_video_decoder::Impl
{
    SDL_Window* window = nullptr;

    Pool<Output> output_pool;
    // Output being filled by the decoder worker (FrameSink calls, worker thread only).
    Output_ptr decoding_output;

    std::mutex output_queue_mutex;
    std::condition_variable output_ready_cv;
    std::deque<Output_ptr> pending_outputs;

    std::deque<Output_ptr> locked_outputs;
    gs::render::VideoPostprocessingParams current_postprocessing_params = {};
    gs::stabilization::StabilizationTransform current_stabilization_transform = {};

    // Created last and destroyed first: its worker thread calls the FrameSink methods.
    std::unique_ptr<gs::jpeg::StreamingJpegDecoder> stream_decoder;
};

//===================================================================================
//===================================================================================
gs_linux_video_decoder::gs_linux_video_decoder()
    : m_texture(0), m_impl(new Impl)
{
}

//===================================================================================
//===================================================================================
// Stops the decoder worker before the outputs it fills are destroyed.
gs_linux_video_decoder::~gs_linux_video_decoder()
{
    m_exit = true;
    m_impl->stream_decoder.reset();
    m_impl->output_ready_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Starts the streaming JPEG decoder.
bool gs_linux_video_decoder::init(IHAL& hal)
{
    m_hal = &hal;

    m_impl->window = (SDL_Window*)hal.get_window();
    assert(m_impl->window != nullptr);

    m_impl->stream_decoder = std::make_unique<gs::jpeg::StreamingJpegDecoder>(*this);

    return true;
}

//===================================================================================
//===================================================================================
uint32_t gs_linux_video_decoder::get_video_texture_id() const
{
    return m_texture;
}


//===================================================================================
//===================================================================================
ImVec2 gs_linux_video_decoder::get_video_resolution() const
{
    return m_resolution;
}

//===================================================================================
//===================================================================================
// Returns postprocessing params extracted from the currently uploaded JPEG frame.
gs::render::VideoPostprocessingParams gs_linux_video_decoder::get_postprocessing_params() const
{
    return m_impl->current_postprocessing_params;
}

//===================================================================================
//===================================================================================
// Returns the stabilization transform of the currently uploaded frame. Decoded frames
// wait in a small output queue, so the decoder's latest transform can belong to a frame
// that is not on screen yet.
gs::stabilization::StabilizationTransform gs_linux_video_decoder::getRenderStabilizationTransform() const
{
    return m_impl->current_stabilization_transform;
}

//===================================================================================
//===================================================================================
// Decodes a whole JPEG frame (recording playback). Live frames go through
// append_stream_part instead.
bool gs_linux_video_decoder::decode_data(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id)
{
    if (!jpeg_buffer || jpeg_buffer->data.empty() || !m_impl->stream_decoder)
    {
        std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
        s_gs_stats.brokenFrames++;
        return false;
    }
    m_impl->stream_decoder->submitJpeg(jpeg_buffer->data.data(), jpeg_buffer->data.size(), frame_id);
    return true;
}

//===================================================================================
//===================================================================================
// Feeds one in-order part of a live frame, so it is decoded while the rest arrives.
void gs_linux_video_decoder::append_stream_part(uint32_t frame_id,
                                                uint8_t part_index,
                                                const uint8_t* data,
                                                size_t size,
                                                bool last_part)
{
    if (m_impl->stream_decoder)
    {
        m_impl->stream_decoder->appendStreamPart(frame_id, part_index, data, size, last_part);
    }
}

//===================================================================================
//===================================================================================
// Adds the streaming decoder's statistics since the last call to the GS stats window
// (decode time = time from frame completion to pixels ready).
void gs_linux_video_decoder::accumulate_stats()
{
    if (!m_impl->stream_decoder)
    {
        return;
    }
    const gs::jpeg::StreamingJpegDecoder::Stats stats = m_impl->stream_decoder->consumeStats();
    std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
    s_gs_stats.brokenFrames += static_cast<uint8_t>(std::min<uint32_t>(stats.broken_frames, 255));
    s_gs_stats.discardedFramesDecoderInput += static_cast<int>(stats.dropped_input_count);
    s_gs_stats.decodedJpegCount += static_cast<int>(stats.decoded_count);
    s_gs_stats.decodedJpegTimeTotalMS += static_cast<int>(stats.decoded_total_ms);
    if (stats.decoded_count > 0)
    {
        s_gs_stats.decodedJpegTimeMinMS = std::min(s_gs_stats.decodedJpegTimeMinMS, static_cast<int>(stats.decoded_min_ms));
        s_gs_stats.decodedJpegTimeMaxMS = std::max(s_gs_stats.decodedJpegTimeMaxMS, static_cast<int>(stats.decoded_max_ms));
    }
}

//===================================================================================
//===================================================================================
// FrameSink: the fast IDCT and plain upsampling the GS used with TurboJPEG
// (TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE); without them decoding is ~80% slower on the
// Raspberry Pi with no visible difference.
gs::jpeg::DecodeOptions gs_linux_video_decoder::decodeOptions()
{
    gs::jpeg::DecodeOptions options;
    options.fast_dct = true;
    options.fast_upsample = true;
    return options;
}

//===================================================================================
//===================================================================================
// FrameSink: RGB888, uploaded as a GL_RGB texture. RGBA8888 was measured on the Radxa
// ZERO 3 (Mali-G52) with the same GPU time per frame, so the smaller format is kept.
gs::jpeg::OutputFormat gs_linux_video_decoder::outputFormat()
{
    return gs::jpeg::OutputFormat::RGB888;
}

//===================================================================================
//===================================================================================
// FrameSink: where deblocking / dithering run (GS menu "Postprocessing on"). The Radxa ZERO 3
// GPU needs 18.9 ms per 1280x720 frame for the artifact pass with deblocking and dithering,
// more than a 60 Hz refresh; the plain video pass fits in one.
gs::jpeg::PostprocessLocation gs_linux_video_decoder::postprocessLocation()
{
    return s_postprocessingState.postprocessing_location == 0
        ? gs::jpeg::PostprocessLocation::Gpu
        : gs::jpeg::PostprocessLocation::CpuThreads;
}

//===================================================================================
//===================================================================================
// FrameSink: takes a pooled output for the frame and returns its pixel memory.
uint8_t* gs_linux_video_decoder::beginFrame(uint32_t frame_id, int width, int height, int stride)
{
    Output_ptr output = m_impl->output_pool.acquire();
    output->rgb_data.resize(static_cast<size_t>(stride) * static_cast<size_t>(height));
    output->width = static_cast<uint32_t>(width);
    output->height = static_cast<uint32_t>(height);
    output->frame_id = frame_id;
    m_impl->decoding_output = std::move(output);
    return m_impl->decoding_output->rgb_data.data();
}

//===================================================================================
//===================================================================================
// FrameSink: returns the frame's output to the pool.
void gs_linux_video_decoder::abortFrame()
{
    m_impl->decoding_output.reset();
}

//===================================================================================
//===================================================================================
// FrameSink: estimates stabilization on the decoded RGB frame and publishes it to the
// render thread.
void gs_linux_video_decoder::finishFrame(const gs::jpeg::DecodedFrame& frame)
{
    Output_ptr output = std::move(m_impl->decoding_output);
    if (!output)
    {
        return;
    }
    output->postprocessing_params = frame.postprocessing_params;

    // Linux `gs` estimates stabilization here on the decoded RGB buffer before upload. Android uses
    // GsVideoRenderer::submitFrame instead; never run both on the same frame (stateful OpenCV path).
    const bool stabilization_enabled = gs::stabilization::isEnabled();
    if (stabilization_enabled)
    {
        gs::stabilization::estimateFrame(output->rgb_data.data(),
                                         output->rgb_data.size(),
                                         output->width,
                                         output->height,
                                         output->width * 3,
                                         GS_VISION_IMAGE_FORMAT_RGB8,
                                         true,
                                         output->frame_id);
        output->stabilization_transform =
            gs::stabilization::updateRenderTrajectoryStateForFrame(output->frame_id, output->width, output->height);
    }
    else
    {
        output->stabilization_transform = {};
        gs::stabilization::resetRenderTrajectoryState();
    }

    // The pixels stay valid for prepareFrameFeatures below even if the render thread
    // drops the output first.
    Output_ptr published = output;
    {
        std::lock_guard<std::mutex> lg(m_impl->output_queue_mutex);
        // The render thread shows only the newest pending output (lock_output); the bound
        // only matters while the render thread is stalled.
        constexpr size_t kMaxPendingOutputs = 3;
        if (m_impl->pending_outputs.size() >= kMaxPendingOutputs)
        {
            m_impl->pending_outputs.pop_front();
            std::lock_guard<std::mutex> stats_lg(s_gs_stats_mutex);
            s_gs_stats.discardedFramesDecodedOutput++;
        }
        gs::latency::markDecodeEnd(output->frame_id, Clock::now());
        m_impl->pending_outputs.push_back(std::move(output));
    }
    m_impl->output_ready_cv.notify_one();

    if (stabilization_enabled)
    {
        // Keep current-frame estimate on the critical path, but defer next-frame
        // feature extraction until after publish/notify so rendering can start first.
        gs::stabilization::prepareFrameFeatures(published->rgb_data.data(),
                                                published->rgb_data.size(),
                                                published->width,
                                                published->height,
                                                published->width * 3,
                                                GS_VISION_IMAGE_FORMAT_RGB8);
    }
}

//===================================================================================
//===================================================================================
size_t gs_linux_video_decoder::lock_output()
{
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lg(m_impl->output_queue_mutex);
        if (m_impl->pending_outputs.empty())
            return 0;

        // Show the newest decoded frame and drop older pending ones. When rendering takes
        // longer than a camera frame (Radxa ZERO 3: two 60 Hz vblanks per frame with JPEG
        // postprocessing), a FIFO backs up to its full depth and adds up to ~3 frames of
        // latency; measured over 60 s: worst 2 s window p95 90 -> 50 ms, average median
        // 43 -> 37 ms. A frame that is never shown is counted as discarded.
        while (m_impl->pending_outputs.size() > 1)
        {
            m_impl->pending_outputs.pop_front();
            std::lock_guard<std::mutex> stats_lg(s_gs_stats_mutex);
            s_gs_stats.discardedFramesDecodedOutput++;
        }
        Output_ptr pending_output = std::move(m_impl->pending_outputs.front());
        m_impl->pending_outputs.pop_front();

        // Playback pause can repeatedly decode/publish the same frame_id. Keep one latest
        // copy for that id so debug previous-frame toggle can still reach the last distinct frame.
        if(!m_impl->locked_outputs.empty() &&
           m_impl->locked_outputs.back()->frame_id == pending_output->frame_id)
        {
            m_impl->locked_outputs.back() = std::move(pending_output);
        }
        else
        {
            m_impl->locked_outputs.push_back(std::move(pending_output));
        }
        count = 1;
    }

    Output& output = *m_impl->locked_outputs.back();
    gs::calibration::captureReadyRgbFrame(output.rgb_data.data(),
                                          output.rgb_data.size(),
                                          output.width,
                                          output.height,
                                          output.width * 3);

    //LOGI("* Rcv buffer {} at {}", (size_t)&output, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - s_start).count());
    if(output.texture == 0){
        GLCHK(glGenBuffers(1, &output.pbo));
        GLCHK(glGenTextures(1, &output.texture));
        GLCHK(glBindTexture(GL_TEXTURE_2D, output.texture));
        GLCHK(glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
        GLCHK(glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        GLCHK(glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        GLCHK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        GLCHK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        LOGI("Texture: {}", output.texture);
    }

#if defined(IMGUI_IMPL_OPENGL_ES2)
    Clock::time_point upload_t1 = Clock::now();
    gs::latency::markRenderStart(output.frame_id, upload_t1);
    GLCHK(glBindTexture(GL_TEXTURE_2D, output.texture));
    const char* renderer_name = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const bool raspberry_pi_renderer = renderer_name != nullptr &&
        (std::strstr(renderer_name, "V3D") != nullptr ||
         std::strstr(renderer_name, "VideoCore") != nullptr ||
         std::strstr(renderer_name, "Broadcom") != nullptr);
    const bool texture_size_changed = output.texture_width != output.width || output.texture_height != output.height;
    if (raspberry_pi_renderer || texture_size_changed)
    {
        // Raspberry Pi GLES can sample stale storage after glTexSubImage2D, so it
        // must re-specify every frame. Mali does not have that quirk; reallocating
        // there stalls the KMSDRM pipeline enough to miss 50 fps camera frames.
        GLCHK(glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, output.width, output.height, 0, GL_RGB, GL_UNSIGNED_BYTE, output.rgb_data.data()));
        output.texture_width = output.width;
        output.texture_height = output.height;
    }
    else
    {
        GLCHK(glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, output.width, output.height, GL_RGB, GL_UNSIGNED_BYTE, output.rgb_data.data()));
    }
    Clock::time_point upload_t2 = Clock::now();
#else
    Clock::time_point upload_t1 = Clock::now();
    gs::latency::markRenderStart(output.frame_id, upload_t1);
    //calculate total size
    GLCHK(glBindBuffer(GL_PIXEL_UNPACK_BUFFER, output.pbo));
    size_t pbo_size = output.rgb_data.size();

    {
        GLCHK(glBufferData(GL_PIXEL_UNPACK_BUFFER, pbo_size, nullptr, GL_STREAM_DRAW));
        output.pbo_size = pbo_size;
    }

    // map the buffer object into client's memory
    uint8_t* ptr = (uint8_t*)glMapBufferRange(GL_PIXEL_UNPACK_BUFFER,
                                              0,
                                              pbo_size,
                                              GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT |
                                                  GL_MAP_UNSYNCHRONIZED_BIT);
    if(ptr)
    {
        //copy the page into the pbo, aligned to 16 bytes
        memcpy(ptr, output.rgb_data.data(), output.rgb_data.size());
        glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER); // release the mapped buffer
    }

    GLCHK(glBindTexture(GL_TEXTURE_2D, output.texture));
    const bool texture_size_changed = output.texture_width != output.width || output.texture_height != output.height;
    if (texture_size_changed)
    {
        GLCHK(glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, output.width, output.height, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr));
        output.texture_width = output.width;
        output.texture_height = output.height;
    }
    GLCHK(glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, output.width, output.height, GL_RGB, GL_UNSIGNED_BYTE, 0));

    GLCHK(glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0));
    Clock::time_point upload_t2 = Clock::now();
#endif

    int upload_duration = std::chrono::duration_cast<std::chrono::milliseconds>(upload_t2 - upload_t1).count();
    {
        std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
        s_gs_stats.textureUploadCount++;
        s_gs_stats.textureUploadTimeTotalMS += upload_duration;
        s_gs_stats.textureUploadTimeMinMS = std::min(s_gs_stats.textureUploadTimeMinMS, upload_duration);
        s_gs_stats.textureUploadTimeMaxMS = std::max(s_gs_stats.textureUploadTimeMaxMS, upload_duration);
    }

    m_texture = output.texture;
    m_uploaded_frame_id = output.frame_id;
    m_has_uploaded_frame = true;
    m_resolution = ImVec2((float)output.width, (float)output.height);
    m_impl->current_postprocessing_params = output.postprocessing_params;
    m_impl->current_stabilization_transform = output.stabilization_transform;

    return count;
}

//===================================================================================
//===================================================================================
void gs_linux_video_decoder::wait_for_output(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lg(m_impl->output_queue_mutex);
    if (!m_impl->pending_outputs.empty() || m_exit)
    {
        return;
    }

    m_impl->output_ready_cv.wait_for(
        lg,
        timeout,
        [this]
        {
            return !m_impl->pending_outputs.empty() || m_exit;
        });
}


//===================================================================================
//===================================================================================
bool gs_linux_video_decoder::unlock_output()
{
    if (m_impl->locked_outputs.empty())
        return false;

    while (m_impl->locked_outputs.size() > 4)
        m_impl->locked_outputs.pop_front();

    return true;
}

//===================================================================================
//===================================================================================
// Invalidates the currently displayed decoder output and drops queued stale frames.
void gs_linux_video_decoder::invalidate_displayed_frame()
{
    if (m_impl->stream_decoder)
    {
        m_impl->stream_decoder->clearPending();
    }

    {
        std::lock_guard<std::mutex> output_lock(m_impl->output_queue_mutex);
        m_impl->pending_outputs.clear();
    }

    m_texture = 0;
    m_has_uploaded_frame = false;
    m_resolution = ImVec2(0.0f, 0.0f);
    m_impl->current_postprocessing_params = {};
    m_impl->current_stabilization_transform = {};
    gs::stabilization::resetRenderTrajectoryState();
    gs::stabilization::reset();
}

//===================================================================================
//===================================================================================
bool gs_linux_video_decoder::isAspect16x9()
{
   if ( m_resolution.y == 0 ) return false;
   float aspect =  m_resolution.x / m_resolution.y;
   return aspect > 1.4f;
}

//===================================================================================
//===================================================================================
// Returns the frame id of the texture last uploaded by lock_output() (render thread only).
bool gs_linux_video_decoder::get_uploaded_frame_id(uint32_t& frame_id) const
{
    if (!m_has_uploaded_frame)
    {
        return false;
    }
    frame_id = m_uploaded_frame_id;
    return true;
}
