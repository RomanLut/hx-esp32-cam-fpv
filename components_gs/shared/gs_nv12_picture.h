#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "gs_lens_correction_shared.h"

// Work of the CPU on the NV12 pictures of a hardware video decoder or encoder: a full plane of brightness (luma) and one
// of half the width and height with pairs of colour values (chroma). For the Raspberry Pi 4, whose GPU driver cannot
// read the buffers of the H.265 decoder.
namespace gs
{

//===================================================================================
//===================================================================================
// Divides work on the rows of a picture between a few threads. They wait between the pictures.
class RowWorkers
{
public:
    // The thread that calls run() works too.
    explicit RowWorkers(int threads);
    ~RowWorkers();
    RowWorkers(const RowWorkers&) = delete;
    RowWorkers& operator=(const RowWorkers&) = delete;

    // Calls work(0) to work(parts - 1) in any order and returns when all are done. One caller at a time.
    void run(int parts, const std::function<void(int part)>& work);

private:
    void workLocked(std::unique_lock<std::mutex>& lock);
    void threadProc();

    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_work_cv;
    std::condition_variable m_done_cv;
    // Guarded by m_mutex.
    bool m_exit = false;
    const std::function<void(int part)>* m_work = nullptr;
    int m_next_part = 0;
    int m_parts = 0;
    int m_working = 0;
};

//===================================================================================
//===================================================================================
// A picture as the decoder of the Raspberry Pi 4 writes it ("SAND128"): columns 128 bytes wide, each with its rows of
// luma and chroma one after the other. Width and height are even.
struct Nv12Columns
{
    static constexpr int kColumnWidth = 128;

    const uint8_t* luma = nullptr;
    const uint8_t* chroma = nullptr;
    // From a column to the next one, in bytes.
    size_t column_step = 0;
    int width = 0;
    int height = 0;
};

// Copies rows of one of the planes, "width" bytes each, to a picture with whole rows.
void copyColumnRows(const uint8_t* plane, size_t column_step, int width, int first_row, int rows, uint8_t* output, size_t stride);

//===================================================================================
//===================================================================================
// How the camera made YUV of RGB.
enum class YuvMatrix : uint8_t
{
    Bt601,
    Bt709,
    Bt2020,
};

// Converts one row to RGB888. "width" is even; two pixels share a pair of colour values.
void convertNv12Row(const uint8_t* luma, const uint8_t* chroma, int width, YuvMatrix matrix, bool full_range, uint8_t* rgb);

// Converts a picture to RGB888 without gaps between the rows.
void convertToRgb(const Nv12Columns& picture, YuvMatrix matrix, bool full_range, RowWorkers& workers, std::vector<uint8_t>& rgb);

// Converts an RGBA picture for a video encoder: BT.601, limited range. Width and height are even. The planes have
// "stride" bytes from a row to the next one; they are only written, each row from its start to its end: they may be
// memory of the encoder.
void convertRgbaToNv12(const uint8_t* rgba, int width, int height, uint8_t* luma, uint8_t* chroma, size_t stride);

//===================================================================================
//===================================================================================
// Lens correction of whole NV12 pictures, with the result of the display shader's. The output may be smaller than the
// picture: then 1920x1080 costs a 1280x720 display hardly more than a picture of its own size.
//
// CpuLensCorrector does the same for the RGB rows of the JPEG decoder while they arrive. YUV has half the data, and the
// display converts it.
class Nv12LensCorrector
{
public:
    // Output rows a thread makes at a time, of luma.
    static constexpr int kPartRows = 16;

    // Prepares the table for a size and lens; quick when nothing changed. False when there is nothing to correct or the
    // picture is too large.
    bool prepare(int width, int height, int output_width, int output_height, const render::LensCorrectionParams& params, RowWorkers& workers);

    // Writes the corrected picture as NV12. The output is written from the start of a row to its end and never read: it
    // may be memory of the display.
    void correct(const Nv12Columns& picture, bool full_range, uint8_t* luma, uint8_t* chroma, size_t output_stride, RowWorkers& workers);

private:
    // The place of the first of 2x2 source pixels in the copy of the plane (upper 22 bits), and how far the output pixel
    // is from it to the second row and column, in 1/32 (5 bits each). A pixel from outside of the picture points
    // to black rows below it. One number for a pixel, because the table is read for every picture: at 60 pictures a
    // second it takes more of the memory's bandwidth than the picture itself.
    using SamplePoint = uint32_t;

    //===================================================================================
    //===================================================================================
    // A plane of the picture with whole rows, and the table for it.
    struct Plane
    {
        int channels = 1;
        int width = 0;   // in pixels, like the ones below
        int height = 0;
        int output_width = 0;
        int output_height = 0;
        size_t stride = 0;
        std::vector<uint8_t> pixels;
        std::vector<SamplePoint> points;
    };

    void buildRow(Plane& plane, int row) const;

    int m_width = 0;
    int m_height = 0;
    render::LensCorrectionParams m_params;
    Plane m_luma;
    Plane m_chroma;
};

}
