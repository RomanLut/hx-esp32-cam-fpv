#include "gs_linux_video_decoder.h"
#include "Log.h"

#include <algorithm>
#include <cstring>
#include <vector>
#include <deque>
#include <mutex>
#include <memory>
#include <thread>
#include <condition_variable>
#include "fmt/format.h"
#include "../../components/common/Clock.h"
#include "Pool.h"
#include "gs_gl_debug.h"
#include "gs_stats.h"
#include "gs_camera_calibration_shared.h"
#include "gs_jpeg_dct_postprocessing.h"
#include "gs_video_stabilization_shared.h"
#include "gs_shared_state.h"
#include "gs_image_histogram.h"
#include "IHAL.h"
#include <SDL2/SDL.h>

#if defined(GS_ENABLE_DCT_CALIBRATION)
#include "gs_runtime_state.h"
#include "dct_calibration.h"
#endif

extern "C"
{
#include <turbojpeg.h>
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
}

//===================================================================================
//===================================================================================
struct Input
{
    gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer;
    uint32_t frame_id = 0;
};
using Input_ptr = Pool<Input>::Ptr;

//===================================================================================
//===================================================================================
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
struct gs_linux_video_decoder::Impl
{
    SDL_Window* window = nullptr;
    std::vector<SDL_GLContext> contexts;
    std::vector<std::thread> threads;

    Pool<Input> input_pool;

    std::mutex input_queue_mutex;
    std::deque<Input_ptr> input_queue;
    std::condition_variable input_queue_cv;

    Pool<Output> output_pool;

    std::mutex output_queue_mutex;
    std::condition_variable output_ready_cv;
    std::deque<Output_ptr> pending_outputs;

    std::deque<Output_ptr> locked_outputs;
    gs::render::VideoPostprocessingParams current_postprocessing_params = {};
    gs::stabilization::StabilizationTransform current_stabilization_transform = {};
};

//===================================================================================
//===================================================================================
static bool shouldReplaceDecodedFrame(uint32_t new_frame_id, uint32_t old_frame_id)
{
    return new_frame_id > old_frame_id ||
           (old_frame_id >= 10u && new_frame_id < old_frame_id - 10u);
}

//===================================================================================
//===================================================================================
gs_linux_video_decoder::gs_linux_video_decoder()
    : m_texture(0), m_impl(new Impl)
{
}

//===================================================================================
//===================================================================================
gs_linux_video_decoder::~gs_linux_video_decoder()
{
    {
        std::unique_lock<std::mutex> lg(m_impl->input_queue_mutex);
        m_exit = true;
    }
    m_impl->input_queue_cv.notify_all();

    for (auto& t: m_impl->threads)
        if (t.joinable())
            t.join();
}

//===================================================================================
//===================================================================================
bool gs_linux_video_decoder::init(IHAL& hal)
{
    m_hal = &hal;

    m_impl->window = (SDL_Window*)hal.get_window();
    assert(m_impl->window != nullptr);

    // Input objects are recycled by Pool. A frame discarded from input_queue must
    // release its assembler buffer before the object is parked in the pool;
    // otherwise the three-buffer assembler can remain starved under backpressure.
    m_impl->input_pool.on_release = [](Input& input)
    {
        input.jpeg_buffer.reset();
        input.frame_id = 0;
    };

    m_impl->output_pool.on_acquire = [this](Output& output)
    {
    };

    m_impl->threads.push_back(std::thread([this]() { decoder_thread_proc(0); }));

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
bool gs_linux_video_decoder::decode_data(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id)
{
    if (!jpeg_buffer || jpeg_buffer->data.empty())
    {
        std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
        s_gs_stats.brokenFrames++;
        return false;
    }

    Input_ptr input = m_impl->input_pool.acquire();
    input->jpeg_buffer = std::move(jpeg_buffer);
    input->frame_id = frame_id;

    {
        std::unique_lock<std::mutex> lg(m_impl->input_queue_mutex);
        if (!m_impl->input_queue.empty())
        {
            std::lock_guard<std::mutex> stats_lg(s_gs_stats_mutex);
            s_gs_stats.discardedFramesDecoderInput += static_cast<int>(m_impl->input_queue.size());
            m_impl->input_queue.clear();
        }
        m_impl->input_queue.push_back(input);
    }

    m_impl->input_queue_cv.notify_all();

    return true;
}


//===================================================================================
//===================================================================================
void gs_linux_video_decoder::decoder_thread_proc(size_t /* thread_index */)
{
    while (!m_exit)
    {
        Input_ptr input;
        {
            std::unique_lock<std::mutex> lg(m_impl->input_queue_mutex);
            if (m_impl->input_queue.empty())
                m_impl->input_queue_cv.wait(lg, [this] { return m_impl->input_queue.empty() == false || m_exit == true; });

            if (m_exit)
                break;

            if (!m_impl->input_queue.empty())
            {
                input = m_impl->input_queue.back();
                if (m_impl->input_queue.size() > 1)
                {
                    std::lock_guard<std::mutex> stats_lg(s_gs_stats_mutex);
                    s_gs_stats.discardedFramesDecoderInput += static_cast<int>(m_impl->input_queue.size() - 1);
                }
                m_impl->input_queue.clear();
            }
            else
                continue;
        }
        const uint8_t* data = input->jpeg_buffer->data.data();
        size_t size = input->jpeg_buffer->data.size();

        //find the end marker for JPEG. Data after that can be discarded
        const uint8_t* dptr = &data[size - 2];
        while (dptr > data)
        {
            if (dptr[0] == 0xFF && dptr[1] == 0xD9)
            {
                dptr += 2;
                size = dptr - data;
                if ((size & 0x1FF) == 0)
                    size += 1;
                if ((size % 100) == 0)
                    size += 1;
                break;
            }
            dptr--;
        }

        //LOGI("In size = {}, correct size = {}", _size, size);

        //auto start_tp = Clock::now();

        {
            std::lock_guard<std::mutex> lg(m_impl->output_queue_mutex);
            if (!m_impl->pending_outputs.empty() &&
                !shouldReplaceDecodedFrame(input->frame_id, m_impl->pending_outputs.back()->frame_id))
            {
                // The display thread already has this or a newer frame queued, and this JPEG is
                // strictly older than what is already decoded. A full RGB decode would be
                // discarded immediately, so skip it and return the assembler buffer sooner.
                input->jpeg_buffer.reset();
                continue;
            }
        }

        int width, height;
        int inSubsamp, inColorspace;

        tjhandle tjInstance = tjInitDecompress();

        if (tjDecompressHeader3(tjInstance, data, size, &width, &height, &inSubsamp, &inColorspace) < 0)
        {
            input->jpeg_buffer.reset();
            std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
            s_gs_stats.brokenFrames++;
            tjDestroy(tjInstance);
            LOGE("Jpeg header error: {}", tjGetErrorStr());
            continue;
        }

        Output_ptr output = m_impl->output_pool.acquire();

        output->rgb_data.resize(tjBufSize(width,height,inSubsamp));

        output->width = width;
        output->height = height;
        output->frame_id = input->frame_id;
        gs::render::buildJpegDctPostprocessingParams(data, size, output->postprocessing_params);

#if defined(GS_ENABLE_DCT_CALIBRATION)
        gs::ov2640::observeJpegDctTables(data, size, s_curr_quality);
#endif

        Clock::time_point t1 = Clock::now();

        //without flags decoding performance is 80% slower
        //visually there is no impact on image quality
        int flags = TJ_FASTUPSAMPLE | TJFLAG_FASTDCT;

        //if (tjDecompressToYUVPlanes(tjInstance, data, size, planesPtr.data(), 0, nullptr, 0, flags) < 0)
        if(tjDecompress2(tjInstance, data, size,output->rgb_data.data(),width,0,height,TJPF_RGB,flags))
        {
            std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
            s_gs_stats.brokenFrames++;
            //tjDestroy(m_impl->tjInstance);
            LOGE("decompressing JPEG image: {}", tjGetErrorStr());
            //return false;
        }
        else
        {
            // Histogram color counting is intentionally gated inside this call so normal
            // video decoding has no per-pixel histogram cost outside Image Settings.
            gs::image_histogram::updateFromRgb888(output->rgb_data.data(), width, height, width * 3);
        }

        tjDestroy(tjInstance);
        input->jpeg_buffer.reset();

        Clock::time_point t2 = Clock::now();
        int duration = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
        {
            std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
            s_gs_stats.decodedJpegCount++;
            s_gs_stats.decodedJpegTimeTotalMS += duration;
            s_gs_stats.decodedJpegTimeMinMS = std::min( s_gs_stats.decodedJpegTimeMinMS, duration );
            s_gs_stats.decodedJpegTimeMaxMS = std::max( s_gs_stats.decodedJpegTimeMaxMS, duration );
        }

        // Linux `gs` estimates stabilization here on the decoded RGB buffer before upload. Android uses
        // GsVideoRenderer::submitFrame instead; never run both on the same frame (stateful OpenCV path).
        if (gs::stabilization::isEnabled())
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

        const uint8_t* prepared_pixels = nullptr;
        size_t prepared_size = 0;
        int prepared_width = 0;
        int prepared_height = 0;
        int prepared_stride = 0;
        bool run_prepare_after_publish = false;
        if(gs::stabilization::isEnabled())
        {
            prepared_pixels = output->rgb_data.data();
            prepared_size = output->rgb_data.size();
            prepared_width = output->width;
            prepared_height = output->height;
            prepared_stride = output->width * 3;
            run_prepare_after_publish = true;
        }

        {
            std::lock_guard<std::mutex> lg(m_impl->output_queue_mutex);
            if (!m_impl->pending_outputs.empty() &&
                !shouldReplaceDecodedFrame(output->frame_id, m_impl->pending_outputs.back()->frame_id))
            {
                std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
                s_gs_stats.discardedFramesDecodedOutput++;
                // If we skip a stale frame, feature preparation is skipped too. The next
                // stabilization estimate will use the last frame actually presented.
                continue;
            }

            // A small FIFO absorbs the phase difference between a 50 fps camera and
            // 60 Hz KMSDRM page flips. Keep it bounded so real render overload cannot
            // accumulate visible latency indefinitely.
            constexpr size_t kMaxPendingOutputs = 3;
            if (m_impl->pending_outputs.size() >= kMaxPendingOutputs)
            {
                m_impl->pending_outputs.pop_front();
                std::lock_guard<std::mutex> stats_lg(s_gs_stats_mutex);
                s_gs_stats.discardedFramesDecodedOutput++;
            }
            m_impl->pending_outputs.push_back(std::move(output));
        }
        m_impl->output_ready_cv.notify_one();

        if(run_prepare_after_publish)
        {
            // Keep current-frame estimate on the critical path, but defer next-frame
            // feature extraction until after publish/notify so rendering can start first.
            gs::stabilization::prepareFrameFeatures(prepared_pixels,
                                                    prepared_size,
                                                    prepared_width,
                                                    prepared_height,
                                                    prepared_stride,
                                                    GS_VISION_IMAGE_FORMAT_RGB8);
        }

        //LOGI("Decompressed in {}us, {}", std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_tp).count(), input->jpeg_buffer->data.size() - size);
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
    {
        std::lock_guard<std::mutex> input_lock(m_impl->input_queue_mutex);
        m_impl->input_queue.clear();
    }

    {
        std::lock_guard<std::mutex> output_lock(m_impl->output_queue_mutex);
        m_impl->pending_outputs.clear();
    }

    m_texture = 0;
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
