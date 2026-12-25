#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "gs_lens_correction_shared.h"

namespace gs::render
{

//===================================================================================
//===================================================================================
// Lens correction of RGB888 frames on the CPU, with the result of the display shader's
// (gs_video_shader_renderer.cpp), but in the pixels of the camera frame.
//
// Why: with the correction on the GPU the video cannot go to the display without it (see
// VideoLayer). On the Raspberry Pi 4 this path added 38 ms to 1280x720 at 30 fps; the CPU adds 2-3 ms.
//
// Two threads follow the rows of the frame while it arrives: an output row is made as soon as
// the source rows it reads are there. Barrel distortion bends rows towards the middle, so the
// upper half waits for rows further down (~76 at 1280x720 with a wide lens), but the lower half does not, and
// only a few rows are left when the last ones arrive. A frame of 1280x720 costs 16 ms of a
// Cortex-A72 at 1000 MHz.
class CpuLensCorrector
{
public:
    // Takes a finished output row; called from several threads, each with other rows.
    using RowSink = std::function<void(int row, const uint8_t* pixels)>;

    CpuLensCorrector() = default;
    ~CpuLensCorrector();
    CpuLensCorrector(const CpuLensCorrector&) = delete;
    CpuLensCorrector& operator=(const CpuLensCorrector&) = delete;

    // Starts a frame and gives up one that was not finished. False when there is nothing to correct.
    // Another size or lens takes longer once, for a new table: 68 ms at 1280x720 on the Raspberry Pi 4 at 1000 MHz.
    bool begin(int width, int height, int stride, const LensCorrectionParams& params, RowSink sink);
    // The first `rows` rows of the frame are final. The pixels have to stay until finish() or cancel().
    void rowsReady(const uint8_t* pixels, int rows);
    // After rowsReady() with all rows: works too and returns when the sink has every row.
    void finish();
    // Gives the frame up; afterwards no thread touches it.
    void cancel();

private:
    // Where an output pixel comes from: the first of 2x2 source pixels and their weights (sum 128 each way).
    // All weights are 0 for a pixel outside of the frame, which is black.
    struct SamplePoint
    {
        uint32_t offset = 0;
        uint8_t left = 0;
        uint8_t right = 0;
        uint8_t top = 0;
        uint8_t bottom = 0;
    };

    void buildTable();
    void correctRow(const uint8_t* pixels, const SamplePoint* points, uint8_t* output) const;
    bool workWaitsLocked() const;
    void workLocked(std::unique_lock<std::mutex>& lock, std::vector<uint8_t>& row_pixels);
    void threadProc();

    // Only changed while no thread works.
    int m_width = 0;
    int m_height = 0;
    int m_stride = 0;
    LensCorrectionParams m_params;
    std::vector<SamplePoint> m_points;
    std::vector<int> m_rows_needed;  // per part of kPartRows output rows
    RowSink m_sink;
    std::vector<uint8_t> m_row_pixels;  // for finish()

    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_work_cv;
    std::condition_variable m_done_cv;
    // Guarded by m_mutex.
    bool m_exit = false;
    bool m_active = false;
    const uint8_t* m_pixels = nullptr;
    int m_rows_ready = 0;
    size_t m_next_part = 0;
    int m_working = 0;
};

}
