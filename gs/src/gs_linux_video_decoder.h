#pragma once

#include <atomic>
#include <memory>
#include <chrono>
#include "imgui.h"
#include "core/video_frame_assembler.h"
#include "gs_jpeg_stream_decoder.h"
#include "gs_linux_dmabuf_frame.h"
#include "gs_video_shader_renderer.h"
#include "gs_yuv_picture.h"

class IHAL;
struct Output;

//===================================================================================
//===================================================================================
// Linux video decoder: decodes JPEG frames with the shared streaming libjpeg-turbo decoder
// (live frames while they arrive) into RGB888 outputs, and uploads the next output to a
// GL texture on the render thread (lock_output). OpenIPC video arrives already decoded,
// either as RGB (publishRgb), as planes of a software decoder for the KMS video layer (publishYuv) or as a
// hardware decoder's YUV DMA buffer (publishDmabuf), which the KMS video layer scans out, or the
// render thread imports as an external texture, without any upload. Analog video arrives as RGBA or in planes
// (addAnalogRows, publishAnalog) and is painted on a thread of its own.
class gs_linux_video_decoder : public gs::jpeg::FrameSink
{
public:
    gs_linux_video_decoder();
    ~gs_linux_video_decoder() override;

    bool decode_data(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id);
    void append_stream_part(uint32_t frame_id, uint8_t part_index, const uint8_t* data, size_t size, bool last_part);
    void accumulate_stats();
    // squeezed: the pixels are 4:3 and the picture is to be shown as 16:9.
    void publishRgb(std::vector<uint8_t>& pixels,
                    int width,
                    int height,
                    bool squeezed,
                    uint32_t frame_id,
                    const gs::stabilization::StabilizationTransform& stabilization_transform);
    void publishYuv(const gs::YuvPicture& picture, uint32_t frame_id);
    void publishDmabuf(std::shared_ptr<const LinuxDmabufFrame> frame,
                       uint32_t frame_id,
                       const gs::stabilization::StabilizationTransform& stabilization_transform);
    // Pictures of an analog camera: rows of one that is still arriving, and the whole one. No picture takes the
    // last one from the screen. Never wait for the render thread, which joins the calling thread when it leaves
    // the mode.
    void addAnalogRows(const std::shared_ptr<std::vector<uint8_t>>& pixels, int width, int height, int rows, bool planes);
    void publishAnalog(const std::shared_ptr<std::vector<uint8_t>>& pixels, int width, int height, uint32_t frame_id, bool planes);
    // Render thread, for every frame: whether something needs the GPU, or RGB, for pictures of any kind.
    void setGpuNeeded(bool needed) { m_gpu_needed = needed; }
    // Any thread: whether pictures in planes with these colours would be shown as they are, by the KMS video layer. They
    // are converted if not, which costs more than making RGB at once.
    bool prefersYuv(gs::YuvMatrix matrix, bool full_range) const;
    void publishNoPicture();
    // Something else has the screen: pictures of the analog camera are ignored, also one in work.
    void pauseAnalog(bool paused);
    // False once the render thread failed to import a DMA buffer (no EGL dma-buf import
    // or external textures on this GPU): decoders then publish RGB instead.
    bool dmabufImportAvailable() const
    {
        return !m_dmabuf_import_failed.load();
    }

    bool init(IHAL& hal);

    size_t lock_output();
    void wait_for_output(std::chrono::milliseconds timeout);
    uint32_t get_video_texture_id() const;
    ImVec2 get_video_resolution() const;
    gs::render::VideoPostprocessingParams get_postprocessing_params() const;
    gs::stabilization::StabilizationTransform getRenderStabilizationTransform() const;
    bool unlock_output();
    void invalidate_displayed_frame();
    // For a playback: remembers the decoded picture (OpenIPC) on the screen, and shows it again. False if there is
    // none. JPEG and analog pictures are kept where they are received.
    void keepExternalPicture();
    bool showKeptPicture();
    void forgetKeptPicture();
    // Render thread: gives the KMS video layer the picture on the screen again if it needs another copy of it, because the
    // settings of the VR mode changed and no new picture comes.
    void renewLayerPicture();

    // Whether the current picture is shown as 16:9 and not as 4:3.
    bool isAspect16x9();
    // Whether it has 4:3 pixels for that.
    bool isSqueezed() const
    {
        return m_squeezed;
    }
    bool isExternalFrame() const
    {
        return m_external;
    }
    // Analog video: like OpenIPC video it gets no JPEG postprocessing.
    bool isAnalogFrame() const
    {
        return m_analog;
    }
    // What the shader still has to do to the current analog frame.
    const gs::render::PictureAdjustment& pictureAdjustment() const
    {
        return m_adjustment;
    }
    // The KMS video layer can show the current frame: JPEG video, analog video with nothing left for the
    // shader, or a hardware decoder's buffer or planes the display controller can read. False for OpenIPC video
    // decoded to RGB.
    bool isVideoLayerFrame() const
    {
        return m_video_layer_frame;
    }
    // The current frame came in planes. Nothing corrects the lens of those.
    bool isYuvFrame() const
    {
        return m_yuv;
    }
    // True while the video texture is a GL_TEXTURE_EXTERNAL_OES import of a decoder
    // buffer, which must be drawn with VideoShaderRenderer::drawExternal.
    bool isVideoTextureExternal() const
    {
        return m_texture_external;
    }
    // Frame id of the texture last uploaded by lock_output(); false before the first upload.
    bool get_uploaded_frame_id(uint32_t& frame_id) const;

    struct Impl;

    gs::jpeg::DecodeOptions decodeOptions() override;
    gs::jpeg::OutputFormat outputFormat() override;
    gs::jpeg::PostprocessLocation postprocessLocation() override;
    uint8_t* beginFrame(uint32_t frame_id, int width, int height, int stride) override;
    void rowsReady(int rows) override;
    void abortFrame() override;
    void finishFrame(const gs::jpeg::DecodedFrame& frame) override;

private:

    static void stabilizeRgbOutput(Output& output);
    static void prepareNextStabilization(const Output& output);
    bool uploadRgbOutput(Output& output);
    bool importDmabufOutput(Output& output);
    void convertDmabufOutput(Output& output);
    static void convertYuvOutput(Output& output);

    bool m_external = false;
    bool m_analog = false;
    bool m_squeezed = false;
    bool m_yuv = false;
    // Until the first frame was drawn nobody knows.
    std::atomic<bool> m_gpu_needed = true;
    gs::render::PictureAdjustment m_adjustment = {};
    bool m_texture_external = false;
    bool m_video_layer_frame = true;
    std::atomic<bool> m_dmabuf_import_failed = false;
    IHAL* m_hal = nullptr;
    std::atomic<bool> m_exit = false;
    ImVec2 m_resolution;
    uint32_t m_texture;
    uint32_t m_uploaded_frame_id = 0;
    bool m_has_uploaded_frame = false;
    uint32_t videoWidth;
    std::unique_ptr<Impl> m_impl;
};
