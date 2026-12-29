#pragma once

#include <cstdint>

#include "gs_lens_correction_shared.h"
#include "gs_video_stabilization_shared.h"
#include "gs_video_layout_shared.h"

namespace gs::render
{
constexpr float kJpegQualityBest = 8.0f;
constexpr float kJpegQualityWorst = 63.0f;
constexpr uint8_t kJpegQualityUnknownFallback = 40;

//===================================================================================
//===================================================================================
// What the user wants changed in the picture of an analog camera. The defaults change nothing.
struct PictureAdjustment
{
    // Enlarge along the edges instead of evenly.
    bool follow_edges = false;
    // How much of the fine detail is added, or taken away when negative.
    float sharpness = 0.0f;
    // Added to a picture that goes from 0 to 1.
    float brightness = 0.0f;
    // Multiples of the difference to a middle grey, and of the colour.
    float contrast = 1.0f;
    float saturation = 1.0f;
    // Noise of the brightness, root mean square of a picture that goes from 0 to 1. It is not
    // sharpened, as far as it can be told from detail.
    float noise = 0.0f;

    bool changesDetail() const;
    bool changesPicture() const;
};

// The settings of the Analog mode and the noise of its present picture.
PictureAdjustment buildAnalogPictureAdjustment();

//===================================================================================
//===================================================================================
// Packs shader postprocessing strengths derived from GS toggles and JPEG quality.
struct VideoPostprocessingParams
{
    float deblocking_strength = 0.0f;
    float deblocking_alpha = 0.0f;
    float deblocking_beta = 0.0f;
    float deblocking_tc = 0.0f; // maximum boundary smoothing weight
    float dithering_strength = 0.0f;
    float dithering_flat_threshold = 0.0f;
    PictureAdjustment picture = {};
};

float postprocessingLevelScale(uint8_t level);
VideoPostprocessingParams buildVideoPostprocessingParams(uint8_t current_quality);

//===================================================================================
//===================================================================================
// Draws video textures with source-resolution artifact and display shader stages. JPEG
// video gets deblocking / dithering (artifact stage); decoder video (OpenIPC H.264/H.265,
// deblocked in-loop) gets only the display stage: lens correction and stabilization. The
// display stage also enlarges and adjusts the picture of analog cameras (PictureAdjustment).
class VideoShaderRenderer
{
public:
    VideoShaderRenderer() = default;
    ~VideoShaderRenderer();

    void release();
    bool draw(unsigned int texture,
              const VideoQuad& quad,
              float clip_x,
              float clip_y,
              float clip_width,
              float clip_height,
              float surface_width,
              float surface_height,
              int frame_width,
              int frame_height,
              const LensCorrectionParams& lens_params,
              const gs::stabilization::StabilizationTransform& stabilization_transform,
              const VideoPostprocessingParams& postprocessing_params,
              float image_brightness);
    // Draws a GL_TEXTURE_EXTERNAL_OES texture (a decoder buffer imported through EGL) in
    // one display pass; the GPU converts YUV to RGB while sampling.
    bool drawExternal(unsigned int texture,
                      const VideoQuad& quad,
                      float clip_x,
                      float clip_y,
                      float clip_width,
                      float clip_height,
                      float surface_width,
                      float surface_height,
                      int frame_width,
                      int frame_height,
                      const LensCorrectionParams& lens_params,
                      const gs::stabilization::StabilizationTransform& stabilization_transform,
                      float image_brightness);

private:
    static constexpr unsigned int kArtifactShaderProgramCount = 4;
    static constexpr unsigned int kDisplayShaderProgramCount = 4;

    bool drawTexture(unsigned int texture,
                     bool external_texture,
                     const VideoQuad& quad,
                     float clip_x,
                     float clip_y,
                     float clip_width,
                     float clip_height,
                     float surface_width,
                     float surface_height,
                     int frame_width,
                     int frame_height,
                     const LensCorrectionParams& lens_params,
                     const gs::stabilization::StabilizationTransform& stabilization_transform,
                     const VideoPostprocessingParams& postprocessing_params,
                     float image_brightness);
    bool ensureArtifactTarget(int frame_width, int frame_height);
    void releaseArtifactTarget();

    unsigned int m_artifact_programs[kArtifactShaderProgramCount] = {};
    unsigned int m_display_programs[kDisplayShaderProgramCount] = {};
    // Both variants scale and adjust colour in the display pass. Only the second computes sharpness.
    unsigned int m_picture_programs[2][kDisplayShaderProgramCount] = {};
    // Display programs sampling samplerExternalOES, compiled on the first external draw.
    unsigned int m_external_display_programs[kDisplayShaderProgramCount] = {};
    bool m_programs_ready = false;
    bool m_picture_programs_checked[2] = {};
    bool m_picture_programs_ready[2] = {};
    bool m_external_programs_checked = false;
    bool m_external_programs_ready = false;
    unsigned int m_artifact_framebuffer = 0;
    unsigned int m_artifact_texture = 0;
    int m_artifact_width = 0;
    int m_artifact_height = 0;
};
}
