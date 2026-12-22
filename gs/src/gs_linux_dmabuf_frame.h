#pragma once

#include <cstdint>
#include <memory>

// DRM fourcc of the decoder's 8-bit 4:2:0 output: a full-size Y plane followed by an
// interleaved half-size UV plane ('NV12', as drm_fourcc.h defines it).
constexpr uint32_t kDrmFormatNv12 = 0x3231564Eu;

//===================================================================================
//===================================================================================
// A decoded YUV picture in a hardware decoder's DMA buffer, sampled by the GPU in place
// (EGL dma-buf import as a GL_TEXTURE_EXTERNAL_OES texture) instead of being converted
// to RGB and uploaded. owner keeps the decoder's buffer alive: the decoder must not
// reuse it while any frame copy exists, and the renderer holds a frame until the GPU
// has finished the draws that read it.
struct LinuxDmabufFrame
{
    //===================================================================================
    //===================================================================================
    // YUV to RGB matrix the encoder used (the stream's colour description).
    enum class ColorSpace : uint8_t
    {
        Bt601,
        Bt709,
        Bt2020,
    };

    int fd = -1;
    // Identifies the DMA buffer behind fd (its inode). The renderer caches one import per
    // buffer: a decoder reuses a fixed set of buffers, while an fd number can later name
    // a different buffer once the decoder frees its pool.
    uint64_t buffer_id = 0;
    uint32_t drm_format = kDrmFormatNv12;
    int width = 0;
    int height = 0;
    uint32_t plane_offsets[2] = {};
    uint32_t plane_pitches[2] = {};
    ColorSpace color_space = ColorSpace::Bt709;
    bool full_range = false;
    std::shared_ptr<void> owner;
};
