#pragma once

#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

#include <jpeglib.h>

namespace gs
{

//===================================================================================
//===================================================================================
// libjpeg would end the process on an error. This one returns to JpegWriter::compress().
struct JpegError
{
    jpeg_error_mgr manager;
    jmp_buf jump;
};

//===================================================================================
//===================================================================================
// Leaves libjpeg.
inline void leaveJpeg(j_common_ptr info)
{
    longjmp(reinterpret_cast<JpegError*>(info->err)->jump, 1);
}

//===================================================================================
//===================================================================================
// Reuses the compressor and output buffer across RGBA pictures.
class JpegWriter
{
public:
    JpegWriter();
    ~JpegWriter();
    JpegWriter(const JpegWriter&) = delete;
    JpegWriter& operator=(const JpegWriter&) = delete;

    bool compress(const uint8_t* rgba, int width, int height, int quality);
    const uint8_t* data() const { return m_buffer.data(); }
    size_t size() const { return m_size; }

private:
    jpeg_compress_struct m_info = {};
    JpegError m_error = {};
    std::vector<uint8_t> m_buffer;
    unsigned long m_size = 0;
};

//===================================================================================
//===================================================================================
// Prepares libjpeg.
inline JpegWriter::JpegWriter()
{
    m_info.err = jpeg_std_error(&m_error.manager);
    m_error.manager.error_exit = leaveJpeg;
    jpeg_create_compress(&m_info);
}

//===================================================================================
//===================================================================================
// Frees libjpeg's memory.
inline JpegWriter::~JpegWriter()
{
    jpeg_destroy_compress(&m_info);
}

//===================================================================================
//===================================================================================
// Compresses one picture; data() and size() are valid until the next one. No object with a
// destructor may be created here after setjmp(): an error jumps out of libjpeg.
inline bool JpegWriter::compress(const uint8_t* rgba, int width, int height, int quality)
{
    // libjpeg takes another buffer when this one is too small. It never is: TurboJPEG gives 3 bytes
    // per pixel of whole 16 x 16 blocks and 2048 more as the largest size of such a picture.
    m_buffer.resize(3 * static_cast<size_t>((width + 15) & ~15) * static_cast<size_t>((height + 15) & ~15) + 2048);
    uint8_t* out = m_buffer.data();
    m_size = static_cast<unsigned long>(m_buffer.size());
    if (setjmp(m_error.jump) != 0)
    {
        jpeg_abort_compress(&m_info);
        return false;
    }
    jpeg_mem_dest(&m_info, &out, &m_size);
    m_info.image_width = static_cast<JDIMENSION>(width);
    m_info.image_height = static_cast<JDIMENSION>(height);
    m_info.input_components = 4;
    m_info.in_color_space = JCS_EXT_RGBA;
    jpeg_set_defaults(&m_info);
    jpeg_set_quality(&m_info, quality, TRUE);
    jpeg_start_compress(&m_info, TRUE);
    while (m_info.next_scanline < m_info.image_height)
    {
        // libjpeg does not write to the row.
        JSAMPROW row = const_cast<uint8_t*>(rgba) + static_cast<size_t>(4 * width) * m_info.next_scanline;
        jpeg_write_scanlines(&m_info, &row, 1);
    }
    jpeg_finish_compress(&m_info);
    return true;
}

} // namespace gs
