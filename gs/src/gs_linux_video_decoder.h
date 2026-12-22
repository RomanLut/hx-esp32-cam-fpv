#pragma once

#include <atomic>
#include <memory>
#include <chrono>
#include "imgui.h"
#include "core/video_frame_assembler.h"
#include "gs_jpeg_stream_decoder.h"
#include "gs_linux_dmabuf_frame.h"
#include "gs_video_shader_renderer.h"

class IHAL;
struct Output;

//===================================================================================
//===================================================================================
// Linux video decoder: decodes JPEG frames with the shared streaming libjpeg-turbo decoder
// (live frames while they arrive) into RGB888 outputs, and uploads the next output to a
// GL texture on the render thread (lock_output). OpenIPC video arrives already decoded,
// either as RGB (publishRgb) or as a hardware decoder's YUV DMA buffer (publishDmabuf),
// which the KMS video layer scans out, or the render thread imports as an external texture,
// without any upload.
class gs_linux_video_decoder : public gs::jpeg::FrameSink
{
public:
    gs_linux_video_decoder();
    ~gs_linux_video_decoder() override;

    bool decode_data(gs::core::VideoFrameAssembler::FrameBufferPtr jpeg_buffer, uint32_t frame_id);
    void append_stream_part(uint32_t frame_id, uint8_t part_index, const uint8_t* data, size_t size, bool last_part);
    void accumulate_stats();
    void publishRgb(std::vector<uint8_t>& pixels,
                    int width,
                    int height,
                    uint32_t frame_id,
                    const gs::stabilization::StabilizationTransform& stabilization_transform);
    void publishDmabuf(std::shared_ptr<const LinuxDmabufFrame> frame,
                       uint32_t frame_id,
                       const gs::stabilization::StabilizationTransform& stabilization_transform);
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

    bool isAspect16x9();
    bool isExternalFrame() const
    {
        return m_external;
    }
    // The KMS video layer can show the current frame: JPEG video, or a hardware decoder's
    // buffer the display controller can read. False for OpenIPC video decoded to RGB.
    bool isVideoLayerFrame() const
    {
        return m_video_layer_frame;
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

    bool uploadRgbOutput(Output& output);
    bool importDmabufOutput(Output& output);

    bool m_external = false;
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
