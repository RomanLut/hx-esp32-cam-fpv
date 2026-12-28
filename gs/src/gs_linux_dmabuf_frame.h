#pragma once

#include <cstdint>
#include <memory>

#include <linux/dma-buf.h>
#include <sys/ioctl.h>

#include "gs_nv12_picture.h"

// DRM fourcc of the decoder's 8-bit 4:2:0 output: a full-size Y plane followed by an
// interleaved half-size UV plane ('NV12', as drm_fourcc.h defines it).
constexpr uint32_t kDrmFormatNv12 = 0x3231564Eu;

//===================================================================================
//===================================================================================
// A decoded YUV picture in a hardware decoder's DMA buffer, sampled by the GPU in place
// (EGL dma-buf import as a GL_TEXTURE_EXTERNAL_OES texture) instead of being converted
// to RGB and uploaded. One with "pixels" (Raspberry Pi 4) is only for the display and the
// CPU. owner keeps the decoder's buffer alive: the decoder must not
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
    // The pixels are 4:3 and the picture is to be shown as 16:9.
    bool squeezed = false;
    // Live video of a camera that the display can be kept in step with, see LiveVideoRate::Rate.
    bool steady = false;
    uint32_t plane_offsets[2] = {};
    uint32_t plane_pitches[2] = {};
    // 0 for rows with the pitch above. Otherwise the picture is in columns 128 bytes wide and this many rows high, luma
    // and chroma together (DRM_FORMAT_MOD_BROADCOM_SAND128).
    uint32_t column_height = 0;
    // The buffer mapped for the CPU, or null. To be read between beginCpuRead() and endCpuRead().
    const uint8_t* pixels = nullptr;
    ColorSpace color_space = ColorSpace::Bt709;
    bool full_range = false;
    std::shared_ptr<void> owner;

    // The hardware writes past the CPU's cache: drops what is in the cache of an older picture.
    void beginCpuRead() const
    {
        syncCpu(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    }
    void endCpuRead() const
    {
        syncCpu(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }

    // The buffer for the functions of gs_nv12_picture.h. Only with "pixels".
    gs::Nv12Picture picture() const
    {
        gs::Nv12Picture result;
        result.luma = pixels + plane_offsets[0];
        result.chroma = pixels + plane_offsets[1];
        result.stride = column_height != 0 ? static_cast<size_t>(gs::Nv12Picture::kColumnWidth) : plane_pitches[0];
        result.column_step = static_cast<size_t>(column_height) * gs::Nv12Picture::kColumnWidth;
        result.width = width;
        result.height = height;
        return result;
    }

private:
    void syncCpu(uint64_t flags) const
    {
        dma_buf_sync request = {};
        request.flags = flags;
        ioctl(fd, DMA_BUF_IOCTL_SYNC, &request);
    }
};
