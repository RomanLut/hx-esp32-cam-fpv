#include "gs_linux_video_decoder.h"
#include "Log.h"

#include <algorithm>
#include <cstring>
#include <vector>
#include <deque>
#include <mutex>
#include <optional>
#include <memory>
#include <condition_variable>
#include "fmt/format.h"
#include "../../components/common/Clock.h"
#include "Pool.h"
#include "gs_gl_debug.h"
#include "gs_analog_painter.h"
#include "gs_nv12_picture.h"
#include "gs_stats.h"
#include "gs_camera_calibration_shared.h"
#include "gs_jpeg_stream_decoder.h"
#include "gs_video_rate.h"
#include "gs_video_stabilization_shared.h"
#include "gs_shared_state.h"
#include "gs_latency_trace.h"
#include "IHAL.h"
#include "linux_kms_video_layer.h"
#include <SDL2/SDL.h>

extern "C"
{
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
}

// DMA buffer import needs only the EGL headers' types and constants: the functions are
// resolved through SDL_GL_GetProcAddress, so they come from the same EGL library SDL
// created the context with (a Radxa image has both Mali's libEGL and libglvnd's).
#if defined(__has_include)
#if __has_include(<EGL/egl.h>) && __has_include(<EGL/eglext.h>)
#define GS_LINUX_DMABUF_IMPORT 1
#endif
#endif
#ifndef GS_LINUX_DMABUF_IMPORT
#define GS_LINUX_DMABUF_IMPORT 0
#endif
#if GS_LINUX_DMABUF_IMPORT
#define EGL_NO_X11
#define MESA_EGL_NO_X11_HEADERS
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif
#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#endif

//===================================================================================
//===================================================================================
// One decoded frame and the GL texture it is shown with. JPEG and RGB frames carry
// RGB888 pixels uploaded to the output's own texture; a hardware decoder's frame carries
// its DMA buffer (dmabuf), imported by the render thread instead; analog frames carry RGB888
// pixels too. Outputs are recycled
// through a pool, so a texture is created once per pooled output.
struct Output
{
    bool external = false;
    bool analog = false;
    // What the shader still has to do to an analog frame, as the settings were when it began.
    gs::render::PictureAdjustment adjustment = {};
    uint32_t pbo = 0;
    size_t pbo_size = 0;
    uint32_t texture=0;
    uint32_t texture_width = 0;
    uint32_t texture_height = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    // The pixels are 4:3 and the picture is to be shown as 16:9.
    bool squeezed = false;
    uint32_t frame_id = 0;
    std::vector<uint8_t> rgb_data;
    // Holds the decoder's buffer while the output is queued or on screen; released when
    // the output returns to the pool (Impl's on_release), so the decoder gets it back.
    std::shared_ptr<const LinuxDmabufFrame> dmabuf;
    // A picture in planes that went to the KMS video layer, and the change it got there. RGB is made of it only if the
    // layer does not show it after all.
    std::optional<gs::YuvPicture> yuv;
    gs::YuvChange yuv_change;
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
// render thread, the outputs the render thread holds (current texture and a few
// previous ones for the debug previous-frame toggle), and the imported decoder buffers.
struct gs_linux_video_decoder::Impl
{
    //===================================================================================
    //===================================================================================
    // One decoder buffer imported as an EGL image and bound to its own external texture.
    // A decoder cycles through a fixed set of buffers, so each is imported once and the
    // per-frame work is only picking its texture.
    struct DmabufImport
    {
        uint64_t buffer_id = 0;
        int fd = -1;
        int width = 0;
        int height = 0;
        void* image = nullptr;
        GLuint texture = 0;
        uint64_t last_used = 0;
    };

    //===================================================================================
    //===================================================================================
    // Takes the painted pictures of an analog camera: their rows go to the KMS video layer while the others are
    // still being received, and the complete ones to the render thread too.
    class AnalogTarget final : public gs::analog::PicturePainter::Target
    {
    public:
        explicit AnalogTarget(Impl& impl) : m_impl(impl) {}
        gs::analog::PicturePainter::Look look() override;
        uint8_t* beginPicture(int width, int height) override;
        void rowsPainted(int rows) override;
        void finishPicture(uint32_t number) override;
        void abandonPicture() override;
        bool beginPlanes(const gs::YuvPicture& picture, const gs::analog::PictureColours& colours) override;
        void planeRowsReady(int rows) override;

    private:
        void beginOutput(int width, int height);

        Impl& m_impl;
        Output_ptr m_output;
        // What is left for the shader. The KMS video layer cannot show such a picture.
        gs::render::PictureAdjustment m_left = {};
    };

    Impl();
    ~Impl();
    bool ensureDmabufFunctions();
    void releaseDmabufImport(DmabufImport& import);
    void sweepDmabufImports();

    SDL_Window* window = nullptr;

    Pool<Output> output_pool;
    // Output being filled by the decoder worker (FrameSink calls, worker thread only).
    Output_ptr decoding_output;
    // Worker thread only: the frame being decoded also goes to the KMS video layer.
    bool decoding_to_layer = false;

    std::mutex output_queue_mutex;
    std::condition_variable output_ready_cv;
    std::deque<Output_ptr> pending_outputs;
    // The picture shall go from the screen, unless a newer one is waiting. The render thread does
    // it, as it owns the texture.
    bool clear_wanted = false;

    std::deque<Output_ptr> locked_outputs;

    // Render thread only: see keepExternalPicture().
    struct KeptPicture
    {
        std::shared_ptr<const LinuxDmabufFrame> dmabuf;
        std::optional<gs::YuvPicture> yuv;
        std::vector<uint8_t> rgb;
        int width = 0;
        int height = 0;
        bool squeezed = false;
        uint32_t frame_id = 0;
        gs::stabilization::StabilizationTransform stabilization_transform = {};
    };
    std::optional<KeptPicture> kept_picture;
    // Render thread only: see convertDmabufOutput().
    std::unique_ptr<gs::RowWorkers> convert_workers;

    gs::render::VideoPostprocessingParams current_postprocessing_params = {};
    gs::stabilization::StabilizationTransform current_stabilization_transform = {};

    // Render thread only: imported decoder buffers and the EGL entry points, resolved on
    // the first DMA buffer frame (dmabuf_functions_checked).
    std::vector<DmabufImport> dmabuf_imports;
    uint64_t dmabuf_lock_counter = 0;
    bool dmabuf_functions_checked = false;
    bool dmabuf_functions_ready = false;
    void* egl_display = nullptr;
    void* egl_create_image = nullptr;
    void* egl_destroy_image = nullptr;
    void* egl_get_error = nullptr;
    void* gl_image_target_texture = nullptr;

    // Analog video. The painter calls the target on its thread, so it is destroyed first.
    std::unique_ptr<AnalogTarget> analog_target;
    std::unique_ptr<gs::analog::PicturePainter> analog_painter;

    // Created last and destroyed first: its worker thread calls the FrameSink methods.
    std::unique_ptr<gs::jpeg::StreamingJpegDecoder> stream_decoder;
};

namespace
{
// An import not used for this many rendered frames belongs to a decoder pool that is gone
// (stream reconfigured, mode switched): its EGL image still pins the buffer's memory, so
// it is released. A live decoder reuses each of its ~20 buffers every few frames.
constexpr uint64_t kDmabufImportIdleFrames = 120;
// Upper bound on imports kept at once, whatever the age; well above one decoder pool.
constexpr size_t kMaxDmabufImports = 48;

#if GS_LINUX_DMABUF_IMPORT
typedef EGLDisplay (EGLAPIENTRYP EglGetCurrentDisplayFn)(void);
typedef const char* (EGLAPIENTRYP EglQueryStringFn)(EGLDisplay display, EGLint name);
typedef EGLImageKHR (EGLAPIENTRYP EglCreateImageKhrFn)(EGLDisplay display,
                                                      EGLContext context,
                                                      EGLenum target,
                                                      EGLClientBuffer buffer,
                                                      const EGLint* attributes);
typedef EGLBoolean (EGLAPIENTRYP EglDestroyImageKhrFn)(EGLDisplay display, EGLImageKHR image);
typedef EGLint (EGLAPIENTRYP EglGetErrorFn)(void);
typedef void (GL_APIENTRYP GlEglImageTargetTexture2DFn)(GLenum target, void* image);
#endif

//===================================================================================
//===================================================================================
// Checks one exact extension name in a space-delimited extension list.
bool hasExtension(const char* extensions, const char* name)
{
    if (extensions == nullptr)
    {
        return false;
    }
    const size_t length = std::strlen(name);
    for (const char* position = std::strstr(extensions, name);
         position != nullptr;
         position = std::strstr(position + length, name))
    {
        const bool starts = position == extensions || position[-1] == ' ';
        const bool ends = position[length] == '\0' || position[length] == ' ';
        if (starts && ends)
        {
            return true;
        }
    }
    return false;
}
}

//===================================================================================
//===================================================================================
// A pooled output gives its decoder buffer, or the planes, back as soon as it returns to the pool, not
// when it is next reused.
gs_linux_video_decoder::Impl::Impl()
    : analog_target(std::make_unique<AnalogTarget>(*this)), analog_painter(std::make_unique<gs::analog::PicturePainter>(*analog_target))
{
    output_pool.on_release = [](Output& output)
    {
        output.dmabuf.reset();
        output.yuv.reset();
    };
}

//===================================================================================
//===================================================================================
// Releases the imported decoder buffers (render thread, at shutdown).
gs_linux_video_decoder::Impl::~Impl()
{
    for (DmabufImport& import : dmabuf_imports)
    {
        releaseDmabufImport(import);
    }
    dmabuf_imports.clear();
}

//===================================================================================
//===================================================================================
// Resolves the EGL image entry points once and checks that the context can import DMA
// buffers (EGL_EXT_image_dma_buf_import) and sample them (GL_OES_EGL_image_external).
bool gs_linux_video_decoder::Impl::ensureDmabufFunctions()
{
#if GS_LINUX_DMABUF_IMPORT
    if (dmabuf_functions_checked)
    {
        return dmabuf_functions_ready;
    }
    dmabuf_functions_checked = true;
    const auto get_display = reinterpret_cast<EglGetCurrentDisplayFn>(SDL_GL_GetProcAddress("eglGetCurrentDisplay"));
    const auto query_string = reinterpret_cast<EglQueryStringFn>(SDL_GL_GetProcAddress("eglQueryString"));
    egl_create_image = SDL_GL_GetProcAddress("eglCreateImageKHR");
    egl_destroy_image = SDL_GL_GetProcAddress("eglDestroyImageKHR");
    egl_get_error = SDL_GL_GetProcAddress("eglGetError");
    gl_image_target_texture = SDL_GL_GetProcAddress("glEGLImageTargetTexture2DOES");
    EGLDisplay display = get_display != nullptr ? get_display() : EGL_NO_DISPLAY;
    const char* egl_extensions = (query_string != nullptr && display != EGL_NO_DISPLAY)
        ? query_string(display, EGL_EXTENSIONS)
        : nullptr;
    const char* gl_extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const bool egl_import = hasExtension(egl_extensions, "EGL_EXT_image_dma_buf_import");
    const bool gl_external = hasExtension(gl_extensions, "GL_OES_EGL_image_external");
    dmabuf_functions_ready = display != EGL_NO_DISPLAY && egl_import && gl_external &&
                             egl_create_image != nullptr && egl_destroy_image != nullptr &&
                             gl_image_target_texture != nullptr;
    egl_display = display;
    if (dmabuf_functions_ready)
    {
        LOGI("Video: decoder buffers are sampled in place (EGL dma-buf import, external texture)");
    }
    else
    {
        LOGE("Video: cannot import decoder buffers (EGL_EXT_image_dma_buf_import={}, "
             "GL_OES_EGL_image_external={}, entry points={}); falling back to RGB upload",
             egl_import ? 1 : 0,
             gl_external ? 1 : 0,
             (egl_create_image && egl_destroy_image && gl_image_target_texture) ? 1 : 0);
    }
    return dmabuf_functions_ready;
#else
    if (!dmabuf_functions_checked)
    {
        dmabuf_functions_checked = true;
        LOGE("Video: built without EGL headers, cannot import decoder buffers; falling back to RGB upload");
    }
    return false;
#endif
}

//===================================================================================
//===================================================================================
// Deletes one import's texture and EGL image; the image held a reference to the buffer.
void gs_linux_video_decoder::Impl::releaseDmabufImport(DmabufImport& import)
{
    if (import.texture != 0)
    {
        glDeleteTextures(1, &import.texture);
        import.texture = 0;
    }
#if GS_LINUX_DMABUF_IMPORT
    if (import.image != nullptr && egl_destroy_image != nullptr)
    {
        reinterpret_cast<EglDestroyImageKhrFn>(egl_destroy_image)(static_cast<EGLDisplay>(egl_display),
                                                                  static_cast<EGLImageKHR>(import.image));
    }
#endif
    import.image = nullptr;
}

//===================================================================================
//===================================================================================
// Called once per rendered frame: releases imports no frame has used for a while.
void gs_linux_video_decoder::Impl::sweepDmabufImports()
{
    dmabuf_lock_counter++;
    for (auto it = dmabuf_imports.begin(); it != dmabuf_imports.end();)
    {
        if (dmabuf_lock_counter - it->last_used > kDmabufImportIdleFrames)
        {
            releaseDmabufImport(*it);
            it = dmabuf_imports.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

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
// Publishes a live OpenIPC picture without touching the JPEG worker's in-flight output.
// OpenIPC video gets lens correction and stabilization only, never JPEG postprocessing.
void gs_linux_video_decoder::publishRgb(std::vector<uint8_t>& pixels,
                                        int width,
                                        int height,
                                        bool squeezed,
                                        uint32_t frame_id,
                                        const gs::stabilization::StabilizationTransform& stabilization_transform)
{
    Output_ptr output = m_impl->output_pool.acquire();
    output->external = true;
    output->analog = false;
    output->adjustment = {};
    output->rgb_data.swap(pixels);
    output->squeezed = squeezed;
    output->width = width;
    output->height = height;
    output->frame_id = frame_id;
    output->postprocessing_params = {};
    output->stabilization_transform = stabilization_transform;
    {
        std::lock_guard<std::mutex> lock(m_impl->output_queue_mutex);
        m_impl->pending_outputs.clear();
        m_impl->pending_outputs.push_back(std::move(output));
    }
    m_impl->output_ready_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Shows a picture of FFmpeg's software decoder, which keeps it: the KMS video layer copies it, without making RGB of it and
// without the GPU. On the Raspberry Pi 4 the GPU draws into the plane of the OSD, which gets a refresh only in turns with
// the video, so that 50 pictures a second became 25.
void gs_linux_video_decoder::publishYuv(const gs::YuvPicture& picture, uint32_t frame_id)
{
    Output_ptr output = m_impl->output_pool.acquire();
    output->external = true;
    output->analog = false;
    output->adjustment = {};
    output->width = static_cast<uint32_t>(picture.width);
    output->height = static_cast<uint32_t>(picture.height);
    output->squeezed = picture.squeezed;
    output->frame_id = frame_id;
    output->postprocessing_params = {};
    output->stabilization_transform = {};
    output->yuv = picture;
    output->yuv_change = {};
    // Marked before the layer can show the frame, as in finishFrame().
    gs::latency::markDecodeEnd(frame_id, Clock::now());
    gs::kms::videoLayer().showYuv(picture, frame_id);
    {
        std::lock_guard<std::mutex> lock(m_impl->output_queue_mutex);
        m_impl->pending_outputs.clear();
        m_impl->pending_outputs.push_back(std::move(output));
    }
    m_impl->output_ready_cv.notify_one();
}

//===================================================================================
//===================================================================================
bool gs_linux_video_decoder::prefersYuv(gs::YuvMatrix matrix, bool full_range) const
{
    return !m_gpu_needed && gs::kms::videoLayer().supportsYuv(matrix, full_range);
}

//===================================================================================
//===================================================================================
// Publishes a live OpenIPC picture that stays in the hardware decoder's DMA buffer. Only
// the newest picture waits: replacing an older one returns its buffer to the decoder.
// OpenIPC video gets lens correction and stabilization only, never JPEG postprocessing.
void gs_linux_video_decoder::publishDmabuf(std::shared_ptr<const LinuxDmabufFrame> frame,
                                           uint32_t frame_id,
                                           const gs::stabilization::StabilizationTransform& stabilization_transform)
{
    Output_ptr output = m_impl->output_pool.acquire();
    output->external = true;
    output->analog = false;
    output->adjustment = {};
    output->rgb_data.clear();
    output->width = static_cast<uint32_t>(frame->width);
    output->height = static_cast<uint32_t>(frame->height);
    output->squeezed = frame->squeezed;
    output->frame_id = frame_id;
    output->postprocessing_params = {};
    output->stabilization_transform = stabilization_transform;
    // Marked before the layer can show the frame, as in finishFrame().
    gs::latency::markDecodeEnd(frame_id, Clock::now());
    gs::kms::videoLayer().showDmabuf(frame, frame_id);
    output->dmabuf = std::move(frame);
    {
        std::lock_guard<std::mutex> lock(m_impl->output_queue_mutex);
        m_impl->pending_outputs.clear();
        m_impl->pending_outputs.push_back(std::move(output));
    }
    m_impl->output_ready_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Rows of a picture that is still being received. The painter works on them meanwhile.
void gs_linux_video_decoder::addAnalogRows(const std::shared_ptr<std::vector<uint8_t>>& pixels, int width, int height, int rows, bool planes)
{
    m_impl->analog_painter->addRows(pixels, width, height, rows, planes);
}

//===================================================================================
//===================================================================================
// The complete picture. Image stabilization takes longer than a picture of 60 Hz has, so the render thread does it
// (lock_output).
void gs_linux_video_decoder::publishAnalog(const std::shared_ptr<std::vector<uint8_t>>& pixels, int width, int height, uint32_t frame_id, bool planes)
{
    m_impl->analog_painter->addPicture(pixels, width, height, frame_id, planes);
}

//===================================================================================
//===================================================================================
// The settings of the Analog mode at the start of a picture. All of them are applied here, so that the KMS video layer
// can show the picture. Processors that are too slow for sharp upscaling leave the whole work to the shader then.
gs::analog::PicturePainter::Look gs_linux_video_decoder::Impl::AnalogTarget::look()
{
    const gs::render::PictureAdjustment wanted = gs::render::buildAnalogPictureAdjustment();
    gs::analog::PicturePainter::Look look;
    m_left = wanted;
    if (!wanted.changesDetail() || gs::analog::PictureEnlarger::kFast)
    {
        m_left = {};
        look.colours = {wanted.saturation, wanted.contrast, wanted.brightness};
        look.enlarge = wanted.changesDetail();
        look.detail = {wanted.follow_edges, wanted.sharpness, wanted.noise, wanted.contrast};
    }
    return look;
}

//===================================================================================
//===================================================================================
// Gets an output for a picture.
void gs_linux_video_decoder::Impl::AnalogTarget::beginOutput(int width, int height)
{
    m_output = m_impl.output_pool.acquire();
    m_output->external = false;
    m_output->analog = true;
    m_output->adjustment = m_left;
    m_output->width = static_cast<uint32_t>(width);
    m_output->height = static_cast<uint32_t>(height);
    m_output->postprocessing_params = {};
    m_output->stabilization_transform = {};
    // Pictures that the transport stretched are recognized by their size.
    m_output->squeezed = gs::analog::widePicture();
}

//===================================================================================
//===================================================================================
// Memory for the RGB pixels and, if it shows analog video now, a buffer of the KMS video layer.
uint8_t* gs_linux_video_decoder::Impl::AnalogTarget::beginPicture(int width, int height)
{
    beginOutput(width, height);
    m_output->rgb_data.resize(3 * static_cast<size_t>(width) * static_cast<size_t>(height));
    if (!m_left.changesPicture())
    {
        gs::kms::videoLayer().beginAnalog(width, height, m_output->squeezed);
    }
    return m_output->rgb_data.data();
}

//===================================================================================
//===================================================================================
// The rows are still in the cache now.
void gs_linux_video_decoder::Impl::AnalogTarget::rowsPainted(int rows)
{
    gs::kms::videoLayer().analogRowsReady(m_output->rgb_data.data(), rows);
}

//===================================================================================
//===================================================================================
// The KMS video layer takes the planes as they are.
bool gs_linux_video_decoder::Impl::AnalogTarget::beginPlanes(const gs::YuvPicture& picture, const gs::analog::PictureColours& colours)
{
    gs::YuvPicture shown = picture;
    shown.squeezed = gs::analog::widePicture();
    const gs::YuvChange change = gs::analog::yuvChange(colours);
    if (m_left.changesPicture() || !gs::kms::videoLayer().beginAnalogYuv(shown, change))
    {
        return false;
    }
    beginOutput(picture.width, picture.height);
    m_output->squeezed = shown.squeezed;
    m_output->yuv = std::move(shown);
    m_output->yuv_change = change;
    return true;
}

//===================================================================================
//===================================================================================
void gs_linux_video_decoder::Impl::AnalogTarget::planeRowsReady(int rows)
{
    gs::kms::videoLayer().analogYuvRowsReady(rows);
}

//===================================================================================
//===================================================================================
// Shows the picture at the next vblank, or lets the render thread draw it.
void gs_linux_video_decoder::Impl::AnalogTarget::finishPicture(uint32_t number)
{
    m_output->frame_id = number;
    gs::display::liveVideoRate().analogPicture(
        std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count(), static_cast<int>(m_output->height));
    gs::kms::videoLayer().showAnalog(number);
    {
        std::lock_guard<std::mutex> lock(m_impl.output_queue_mutex);
        m_impl.pending_outputs.clear();
        m_impl.pending_outputs.push_back(std::move(m_output));
    }
    m_impl.output_ready_cv.notify_one();
}

//===================================================================================
//===================================================================================
// The camera or its signal went away in the middle of a picture.
void gs_linux_video_decoder::Impl::AnalogTarget::abandonPicture()
{
    gs::kms::videoLayer().abortAnalog();
    m_output.reset();
}

//===================================================================================
//===================================================================================
// Lets the render thread take the last picture from the screen.
void gs_linux_video_decoder::publishNoPicture()
{
    m_impl->analog_painter->clear();
    {
        std::lock_guard<std::mutex> lock(m_impl->output_queue_mutex);
        m_impl->pending_outputs.clear();
        m_impl->clear_wanted = true;
    }
    m_impl->output_ready_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Afterwards no analog picture comes to the render thread or the KMS video layer until the pause ends.
void gs_linux_video_decoder::pauseAnalog(bool paused)
{
    m_impl->analog_painter->pause(paused);
}

//===================================================================================
//===================================================================================
// FrameSink: takes a pooled output for the frame and returns its pixel memory.
uint8_t* gs_linux_video_decoder::beginFrame(uint32_t frame_id, int width, int height, int stride)
{
    Output_ptr output = m_impl->output_pool.acquire();
    output->external = false;
    output->analog = false;
    output->adjustment = {};
    output->rgb_data.resize(static_cast<size_t>(stride) * static_cast<size_t>(height));
    output->width = static_cast<uint32_t>(width);
    output->height = static_cast<uint32_t>(height);
    output->squeezed = false;
    output->frame_id = frame_id;
    m_impl->decoding_output = std::move(output);

    m_impl->decoding_to_layer = gs::kms::videoLayer().beginFrame(frame_id, width, height, stride);
    return m_impl->decoding_output->rgb_data.data();
}

//===================================================================================
//===================================================================================
// FrameSink: passes finished rows to the KMS video layer while the frame still arrives.
void gs_linux_video_decoder::rowsReady(int rows)
{
    if (m_impl->decoding_to_layer)
    {
        gs::kms::videoLayer().rowsReady(m_impl->decoding_output->rgb_data.data(), rows);
    }
}

//===================================================================================
//===================================================================================
// FrameSink: returns the frame's output to the pool.
void gs_linux_video_decoder::abortFrame()
{
    if (m_impl->decoding_to_layer)
    {
        gs::kms::videoLayer().abortFrame();
        m_impl->decoding_to_layer = false;
    }
    m_impl->decoding_output.reset();
}

//===================================================================================
//===================================================================================
// Estimates the stabilization warp of an output from its RGB888 pixels. The estimate depends on the
// frame before, so every frame goes through here once.
void gs_linux_video_decoder::stabilizeRgbOutput(Output& output)
{
    if (!gs::stabilization::isEnabled())
    {
        output.stabilization_transform = {};
        gs::stabilization::resetRenderTrajectoryState();
        return;
    }
    gs::stabilization::estimateFrame(output.rgb_data.data(),
                                     output.rgb_data.size(),
                                     output.width,
                                     output.height,
                                     output.width * 3,
                                     GS_VISION_IMAGE_FORMAT_RGB8,
                                     true,
                                     output.frame_id);
    output.stabilization_transform =
        gs::stabilization::updateRenderTrajectoryStateForFrame(output.frame_id, output.width, output.height);
}

//===================================================================================
//===================================================================================
// Extracts the features the estimate of the next frame starts from.
void gs_linux_video_decoder::prepareNextStabilization(const Output& output)
{
    gs::stabilization::prepareFrameFeatures(output.rgb_data.data(),
                                            output.rgb_data.size(),
                                            output.width,
                                            output.height,
                                            output.width * 3,
                                            GS_VISION_IMAGE_FORMAT_RGB8);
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

    if (m_impl->decoding_to_layer)
    {
        // Marked before the layer can show the frame: the trace ignores later stages of a
        // frame whose decode has not ended.
        gs::latency::markDecodeEnd(output->frame_id, Clock::now());
        gs::kms::videoLayer().finishFrame();
        m_impl->decoding_to_layer = false;
    }

    // Linux `gs` estimates stabilization here on the decoded RGB buffer before upload. Android uses
    // GsVideoRenderer::submitFrame instead; never run both on the same frame (stateful OpenCV path).
    const bool stabilization_enabled = gs::stabilization::isEnabled();
    stabilizeRgbOutput(*output);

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
        prepareNextStabilization(*published);
    }
}

//===================================================================================
//===================================================================================
size_t gs_linux_video_decoder::lock_output()
{
    size_t count = 0;
    bool clear = false;
    {
        std::lock_guard<std::mutex> lg(m_impl->output_queue_mutex);
        clear = m_impl->clear_wanted && m_impl->pending_outputs.empty();
        m_impl->clear_wanted = false;
    }
    if (clear)
    {
        invalidate_displayed_frame();
        return 0;
    }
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
    m_external = output.external;
    m_analog = output.analog;
    m_adjustment = output.adjustment;
    m_video_layer_frame = (!output.external && !output.adjustment.changesPicture()) ||
        (output.dmabuf && gs::kms::videoLayer().supportsDmabuf(*output.dmabuf)) ||
        (output.external && output.yuv && gs::kms::videoLayer().supportsYuv(output.yuv->matrix, output.yuv->full_range));
    m_yuv = output.yuv.has_value();
    m_impl->sweepDmabufImports();

    // The KMS video layer already has the pixels; the render thread only draws the OSD.
    const bool shown_by_layer = m_video_layer_frame && gs::kms::videoLayer().active();
    const Clock::time_point upload_t1 = Clock::now();
    if (!shown_by_layer)
    {
        gs::latency::markRenderStart(output.frame_id, upload_t1);
    }
    bool uploaded = false;
    if (shown_by_layer)
    {
        // The texture is stale from here on; the GPU path uploads the next frame again.
        m_texture = 0;
        m_texture_external = false;
        uploaded = true;
    }
    else if (output.dmabuf && output.dmabuf->pixels == nullptr)
    {
        // Calibration capture of these frames runs on the decoder thread (no RGB here).
        uploaded = importDmabufOutput(output);
    }
    else
    {
        if (output.dmabuf)
        {
            convertDmabufOutput(output);
        }
        else if (output.yuv)
        {
            convertYuvOutput(output);
        }
        gs::calibration::captureReadyRgbFrame(output.rgb_data.data(),
                                              output.rgb_data.size(),
                                              output.width,
                                              output.height,
                                              output.width * 3);
        if (output.analog)
        {
            stabilizeRgbOutput(output);
            if (gs::stabilization::isEnabled())
            {
                prepareNextStabilization(output);
            }
        }
        uploaded = uploadRgbOutput(output);
    }
    const Clock::time_point upload_t2 = Clock::now();
    if (!uploaded)
    {
        // The previous texture stays on screen.
        return 0;
    }

    int upload_duration = std::chrono::duration_cast<std::chrono::milliseconds>(upload_t2 - upload_t1).count();
    {
        std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
        s_gs_stats.textureUploadCount++;
        s_gs_stats.textureUploadTimeTotalMS += upload_duration;
        s_gs_stats.textureUploadTimeMinMS = std::min(s_gs_stats.textureUploadTimeMinMS, upload_duration);
        s_gs_stats.textureUploadTimeMaxMS = std::max(s_gs_stats.textureUploadTimeMaxMS, upload_duration);
    }

    m_uploaded_frame_id = output.frame_id;
    m_has_uploaded_frame = true;
    m_resolution = ImVec2((float)output.width, (float)output.height);
    m_squeezed = output.squeezed;
    m_impl->current_postprocessing_params = output.postprocessing_params;
    m_impl->current_stabilization_transform = output.stabilization_transform;

    return count;
}

//===================================================================================
//===================================================================================
// Uploads an output's RGB888 pixels to its own texture and makes it the video texture.
bool gs_linux_video_decoder::uploadRgbOutput(Output& output)
{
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
#else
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
#endif

    m_texture = output.texture;
    m_texture_external = false;
    return true;
}

//===================================================================================
//===================================================================================
// Makes RGB of a decoder buffer of the Raspberry Pi 4, for everything the display cannot do itself (VR mode, stabilization,
// calibration). The GPU driver of its system (Mesa 19) cannot read a picture in columns, as the H.265 decoder makes it.
void gs_linux_video_decoder::convertDmabufOutput(Output& output)
{
    const LinuxDmabufFrame& frame = *output.dmabuf;
    if (m_impl->convert_workers == nullptr)
    {
        m_impl->convert_workers = std::make_unique<gs::RowWorkers>(2);
    }
    frame.beginCpuRead();
    gs::convertToRgb(frame.picture(), static_cast<gs::YuvMatrix>(frame.color_space), frame.full_range, *m_impl->convert_workers, output.rgb_data);
    frame.endCpuRead();
}

//===================================================================================
//===================================================================================
// Makes RGB of a picture in planes that the KMS video layer does not show after all: it was just switched on or off.
void gs_linux_video_decoder::convertYuvOutput(Output& output)
{
    output.rgb_data.resize(3 * static_cast<size_t>(output.width) * static_cast<size_t>(output.height));
    gs::convertYuvRows(*output.yuv, 0, output.yuv->height, output.yuv_change, false, output.rgb_data.data());
}

//===================================================================================
//===================================================================================
// Makes a decoder buffer the video texture: imports it as an EGL image bound to an
// external texture the first time it is seen, and reuses that import afterwards. The
// GPU converts YUV to RGB while sampling, with the stream's matrix and range. A failed
// import stops DMA buffer publishing for the session (dmabufImportAvailable).
bool gs_linux_video_decoder::importDmabufOutput(Output& output)
{
    const LinuxDmabufFrame& frame = *output.dmabuf;
    Impl& impl = *m_impl;
    for (Impl::DmabufImport& import : impl.dmabuf_imports)
    {
        if (import.buffer_id == frame.buffer_id && import.fd == frame.fd &&
            import.width == frame.width && import.height == frame.height)
        {
            import.last_used = impl.dmabuf_lock_counter;
            m_texture = import.texture;
            m_texture_external = true;
            return true;
        }
    }
#if GS_LINUX_DMABUF_IMPORT
    if (!impl.ensureDmabufFunctions())
    {
        m_dmabuf_import_failed.store(true);
        return false;
    }
    if (impl.dmabuf_imports.size() >= kMaxDmabufImports)
    {
        auto oldest = std::min_element(impl.dmabuf_imports.begin(),
                                       impl.dmabuf_imports.end(),
                                       [](const Impl::DmabufImport& a, const Impl::DmabufImport& b)
                                       {
                                           return a.last_used < b.last_used;
                                       });
        impl.releaseDmabufImport(*oldest);
        impl.dmabuf_imports.erase(oldest);
    }

    EGLint color_space = EGL_ITU_REC709_EXT;
    switch (frame.color_space)
    {
    case LinuxDmabufFrame::ColorSpace::Bt601: color_space = EGL_ITU_REC601_EXT; break;
    case LinuxDmabufFrame::ColorSpace::Bt2020: color_space = EGL_ITU_REC2020_EXT; break;
    case LinuxDmabufFrame::ColorSpace::Bt709: color_space = EGL_ITU_REC709_EXT; break;
    }
    // H.264/H.265 4:2:0 chroma defaults to left-sited (co-sited with the first luma
    // column) and vertically centred between two luma rows.
    const EGLint attributes[] = {
        EGL_WIDTH, frame.width,
        EGL_HEIGHT, frame.height,
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(frame.drm_format),
        EGL_DMA_BUF_PLANE0_FD_EXT, frame.fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(frame.plane_offsets[0]),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(frame.plane_pitches[0]),
        EGL_DMA_BUF_PLANE1_FD_EXT, frame.fd,
        EGL_DMA_BUF_PLANE1_OFFSET_EXT, static_cast<EGLint>(frame.plane_offsets[1]),
        EGL_DMA_BUF_PLANE1_PITCH_EXT, static_cast<EGLint>(frame.plane_pitches[1]),
        EGL_YUV_COLOR_SPACE_HINT_EXT, color_space,
        EGL_SAMPLE_RANGE_HINT_EXT, frame.full_range ? EGL_YUV_FULL_RANGE_EXT : EGL_YUV_NARROW_RANGE_EXT,
        EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT, EGL_YUV_CHROMA_SITING_0_EXT,
        EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT, EGL_YUV_CHROMA_SITING_0_5_EXT,
        EGL_NONE,
    };
    const EGLImageKHR image = reinterpret_cast<EglCreateImageKhrFn>(impl.egl_create_image)(
        static_cast<EGLDisplay>(impl.egl_display), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes);
    if (image == EGL_NO_IMAGE_KHR)
    {
        const EGLint error = impl.egl_get_error != nullptr
            ? reinterpret_cast<EglGetErrorFn>(impl.egl_get_error)()
            : 0;
        LOGE("Video: eglCreateImageKHR failed for a {}x{} decoder buffer (pitch {}, UV offset {}): EGL error {:#x}; "
             "falling back to RGB upload",
             frame.width, frame.height, frame.plane_pitches[0], frame.plane_offsets[1], static_cast<unsigned>(error));
        m_dmabuf_import_failed.store(true);
        return false;
    }

    Impl::DmabufImport import;
    import.buffer_id = frame.buffer_id;
    import.fd = frame.fd;
    import.width = frame.width;
    import.height = frame.height;
    import.image = image;
    import.last_used = impl.dmabuf_lock_counter;
    glGetError();
    glGenTextures(1, &import.texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, import.texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    reinterpret_cast<GlEglImageTargetTexture2DFn>(impl.gl_image_target_texture)(GL_TEXTURE_EXTERNAL_OES, image);
    const GLenum gl_error = glGetError();
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    if (gl_error != GL_NO_ERROR)
    {
        LOGE("Video: binding a decoder buffer to an external texture failed: GL error {:#x}; falling back to RGB upload",
             static_cast<unsigned>(gl_error));
        impl.releaseDmabufImport(import);
        m_dmabuf_import_failed.store(true);
        return false;
    }
    if (impl.dmabuf_imports.empty())
    {
        LOGI("Video: imported decoder buffer {}x{} pitch {} UV offset {} ({}, {} range)",
             frame.width, frame.height, frame.plane_pitches[0], frame.plane_offsets[1],
             frame.color_space == LinuxDmabufFrame::ColorSpace::Bt601 ? "BT.601"
                 : frame.color_space == LinuxDmabufFrame::ColorSpace::Bt2020 ? "BT.2020" : "BT.709",
             frame.full_range ? "full" : "limited");
    }
    impl.dmabuf_imports.push_back(import);
    m_texture = import.texture;
    m_texture_external = true;
    return true;
#else
    impl.ensureDmabufFunctions();
    m_dmabuf_import_failed.store(true);
    return false;
#endif
}

//===================================================================================
//===================================================================================
void gs_linux_video_decoder::wait_for_output(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lg(m_impl->output_queue_mutex);
    if (!m_impl->pending_outputs.empty() || m_impl->clear_wanted || m_exit)
    {
        return;
    }

    m_impl->output_ready_cv.wait_for(
        lg,
        timeout,
        [this]
        {
            return !m_impl->pending_outputs.empty() || m_impl->clear_wanted || m_exit;
        });
}


//===================================================================================
//===================================================================================
// Trims the outputs the render thread keeps after drawing (current and a few previous).
bool gs_linux_video_decoder::unlock_output()
{
    if (m_impl->locked_outputs.empty())
        return false;

    // Keeping the last few outputs also keeps their decoder buffers (Output::dmabuf) away
    // from the decoder until the GPU is surely done sampling them: draws are queued, and
    // only a later swap guarantees an earlier frame's reads completed. Do not trim to 1.
    while (m_impl->locked_outputs.size() > 4)
        m_impl->locked_outputs.pop_front();

    return true;
}

//===================================================================================
//===================================================================================
// The playback uses the outputs again, so the pixels are copied. A picture that is still the decoder's outlives it.
void gs_linux_video_decoder::keepExternalPicture()
{
    m_impl->kept_picture.reset();
    if (!m_has_uploaded_frame || !m_external || m_impl->locked_outputs.empty())
    {
        return;
    }
    const Output& output = *m_impl->locked_outputs.back();
    Impl::KeptPicture kept;
    kept.dmabuf = output.dmabuf;
    kept.yuv = output.yuv;
    if (!kept.dmabuf && !kept.yuv)
    {
        kept.rgb = output.rgb_data;
    }
    kept.width = static_cast<int>(output.width);
    kept.height = static_cast<int>(output.height);
    kept.squeezed = output.squeezed;
    kept.frame_id = output.frame_id;
    kept.stabilization_transform = output.stabilization_transform;
    m_impl->kept_picture = std::move(kept);
}

//===================================================================================
//===================================================================================
// Shows the kept picture until the decoder has a new one.
bool gs_linux_video_decoder::showKeptPicture()
{
    if (!m_impl->kept_picture)
    {
        return false;
    }
    Impl::KeptPicture kept = std::move(*m_impl->kept_picture);
    m_impl->kept_picture.reset();
    if (kept.dmabuf)
    {
        publishDmabuf(std::move(kept.dmabuf), kept.frame_id, kept.stabilization_transform);
    }
    else if (kept.yuv)
    {
        publishYuv(*kept.yuv, kept.frame_id);
    }
    else
    {
        publishRgb(kept.rgb, kept.width, kept.height, kept.squeezed, kept.frame_id, kept.stabilization_transform);
    }
    return true;
}

//===================================================================================
//===================================================================================
// Another mode begins.
void gs_linux_video_decoder::forgetKeptPicture()
{
    m_impl->kept_picture.reset();
}

//===================================================================================
//===================================================================================
// The newest output is the picture on the screen, or a newer one follows and there is nothing to do.
void gs_linux_video_decoder::renewLayerPicture()
{
    if (!m_has_uploaded_frame || m_impl->locked_outputs.empty())
    {
        return;
    }
    const Output& output = *m_impl->locked_outputs.back();
    gs::kms::VideoLayer& layer = gs::kms::videoLayer();
    if (!layer.needsNewCopy(output.frame_id))
    {
        return;
    }
    if (output.dmabuf)
    {
        layer.showDmabuf(output.dmabuf, output.frame_id);
    }
    else if (output.yuv)
    {
        layer.copyYuvAgain(*output.yuv, output.yuv_change, output.analog, output.frame_id);
    }
    else if (!output.adjustment.changesPicture() && !output.external)
    {
        layer.copyRgbAgain(output.rgb_data.data(), static_cast<int>(output.width), static_cast<int>(output.height), output.squeezed, output.analog, output.frame_id);
    }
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
        m_impl->clear_wanted = false;
    }
    gs::kms::videoLayer().hideVideo();

    m_texture = 0;
    m_texture_external = false;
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
   return aspect > 1.4f || m_squeezed;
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
