#pragma once

#include <cstddef>
#include <cstdint>

namespace gs::render
{

//===================================================================================
//===================================================================================
// Copies a GL_TEXTURE_EXTERNAL_OES image (MediaCodec output latched by a SurfaceTexture)
// into a regular RGBA 2D texture, top row first like the CPU-uploaded video frames, so
// the unchanged VideoShaderRenderer passes (lens correction, stabilization, dithering,
// brightness, VR) can sample it. Must be used on the GL thread that owns the context.
class OesBlitter
{
public:
    // Allocates the target texture storage when allocate is set or the size changes
    // (the renderer reallocates the same texture for CPU frames); returns false on GL
    // errors (missing GL_OES_EGL_image_external, incomplete framebuffer).
    bool blit(unsigned int oes_texture,
              const float st_transform[16],
              unsigned int target_texture,
              int width,
              int height,
              bool allocate);
    // Reads the last blit target back as RGBA rows, top row first (the CPU frame
    // layout); size must hold width * height * 4 bytes. Stalls until the GPU finished.
    bool readPixels(uint8_t* out, size_t size) const;
    void release();

private:
    bool ensureProgram();

    unsigned int m_program = 0;
    unsigned int m_fbo = 0;
    int m_attr_pos = -1;
    int m_uniform_transform = -1;
    int m_uniform_texture = -1;
    unsigned int m_target_texture = 0;
    int m_target_width = 0;
    int m_target_height = 0;
};

}
