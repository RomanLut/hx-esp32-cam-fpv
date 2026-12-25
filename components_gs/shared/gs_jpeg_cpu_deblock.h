#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "gs_video_shader_renderer.h"

namespace gs::jpeg
{

//===================================================================================
//===================================================================================
// CPU implementation of the video artifact pass JPEG deblocking filter (the shader's
// deblockAxis in gs_video_shader_renderer.cpp, same filter and parameters), applied in
// place to an RGB888 / RGBA8888 frame while the streaming decoder produces its rows.
//
// Why: on the Radxa ZERO 3 the GPU pass with deblocking takes 18.9 ms per 1280x720 frame,
// more than one 60 Hz refresh, so every frame needed two vblanks. The decoder thread is
// idle most of the ~31 ms a frame takes to arrive, so filtering rows as they are decoded
// adds almost nothing to latency, and the GPU only has to dither.
//
// Each pixel next to an 8x8 block edge is blended toward a filtered value computed from
// the SOURCE pixels p1 p0 | q0 q1 across that edge: first along x, then the x result is
// blended along y. Rows are finalized in order: rows 2..5 of a block need only their own
// source row; rows 6, 7 of a block and rows 0, 1 of the next block (the four rows around a
// horizontal edge) are finalized together once all four are decoded.
//
// Speed: the Cortex-A55 is in-order, and a straightforward float version took ~50 ms per
// 1280x720 frame there. This version evaluates 8 edges per NEON step (vertical edges are
// gathered from 64-pixel chunks with table lookups), uses integer lumas for the weight test
// and fixed-point blends; only the weight's smoothstep is float. Output differs from the
// GPU filter by at most ~1 LSB. The scalar path (frame edges, CPUs without NEON) computes
// the same integers.
class CpuDeblocker
{
public:
    // Per-frame filter weights (shader parameters plus integer early-out limits).
    struct EdgeWeights
    {
        float strength;
        float alpha_edge0;
        float alpha_inv_range;
        float beta_edge0;
        float beta_inv_range;
        float max_weight;
        int alpha_limit;  // integer luma step from which the weight is 0
        int beta_limit;   // integer luma flatness from which the weight is 0
    };

    // Starts a frame. bytes_per_pixel is 3 (RGB) or 4 (RGBA, alpha untouched).
    void begin(uint8_t* pixels,
               int width,
               int height,
               int stride,
               int bytes_per_pixel,
               const gs::render::VideoPostprocessingParams& params);
    // Filters every row whose inputs are within the first rows_available decoded rows.
    void process(int rows_available);
    // Rows finalized so far (they are not changed again).
    int finalizedRows() const
    {
        return m_next_row;
    }

private:
    // Combined x + y result of the two edge-row pixels at a column on a vertical edge.
    struct Fixup
    {
        int x;
        uint8_t p[3];
        uint8_t q[3];
    };

    void filterRowX(int row);
    void filterRowsY(int edge_row);
    void filterHorizontalEdgeGroup(int edge_row);
    int evaluateEdge(const uint8_t* p1,
                     const uint8_t* p0,
                     const uint8_t* q0,
                     const uint8_t* q1,
                     int* target_p,
                     int* target_q) const;
    int weight80(int edge, int flatness) const;

    uint8_t* m_pixels = nullptr;
    int m_width = 0;
    int m_height = 0;
    int m_stride = 0;
    int m_bpp = 3;
    int m_next_row = 0;
    EdgeWeights m_weights = {};
    std::vector<Fixup> m_fixups;
};

//===================================================================================
//===================================================================================
// CPU implementation of the artifact pass adaptive dithering (the shader's
// applyDithering), applied in place to a deblocked RGB888 / RGBA8888 frame: noise of
// amplitude dithering_strength is added where the local luma gradient is below
// dithering_flat_threshold. Differences from the shader, chosen for speed on the A55:
// - the gradient is max(|L(x+1) - L|, |L(y+1) - L|) of integer lumas (the shader's form
//   for GPUs without derivatives) instead of dFdx / dFdy;
// - the noise comes from a 64x64 table indexed by position and luma instead of a sin()
//   hash: also uniform white noise in [-0.5, 0.5), not the identical pattern.
// A row needs the row below, so rows are dithered one row behind the final (deblocked) rows.
class CpuDitherer
{
public:
    // Starts a frame. bytes_per_pixel is 3 (RGB) or 4 (RGBA, alpha untouched).
    void begin(uint8_t* pixels,
               int width,
               int height,
               int stride,
               int bytes_per_pixel,
               const gs::render::VideoPostprocessingParams& params);
    // Dithers every row whose inputs are within the first rows_final final rows.
    void process(int rows_final);

private:
    void computeLuma(int row, uint16_t* out) const;
    void ditherRow(int row, const uint16_t* luma, const uint16_t* luma_below);

    uint8_t* m_pixels = nullptr;
    int m_width = 0;
    int m_height = 0;
    int m_stride = 0;
    int m_bpp = 3;
    int m_next_row = 0;
    // Flat-area weight: 1 - smoothstep(e0, e0 + range, gradient) in integer luma units,
    // evaluated as t = min(gradient - e0, range) * slope / 256 (Q7).
    int m_e0 = 0;
    int m_range = 1;
    int m_slope = 0;
    // Noise amplitude in LSB, Q4.
    int m_amplitude = 0;
    // Lumas of the row being dithered and of the row below (width + 8 entries, the
    // entry after the last pixel repeats it like CLAMP_TO_EDGE).
    std::vector<uint16_t> m_luma;
    std::vector<uint16_t> m_luma_below;
    int m_luma_row = -1;
};

//===================================================================================
//===================================================================================
// Runs CPU deblocking and dithering of a frame on two worker threads that follow the
// decoder: the decoder publishes how many rows libjpeg has written, the deblock thread
// filters behind it and publishes its final rows, and the dither thread follows one row
// behind those. On the Radxa ZERO 3 (Cortex-A55) deblocking a 1280x720 frame costs ~20 ms
// of CPU time and dithering several more, too much to share the decoder's core within a
// frame period, so each stage has its own core. libjpeg never reads back its output rows,
// so the stages can rewrite finished rows while the decoder writes the following ones.
class CpuPostprocessThreads
{
public:
    ~CpuPostprocessThreads();

    // Starts a frame (the threads must be idle: after finish() or cancel()). Stages whose
    // strength in params is 0 are skipped. rows_final is called by the last stage's thread with
    // the number of rows that will not change again, always before finish() / cancel() return.
    void begin(uint8_t* pixels,
               int width,
               int height,
               int stride,
               int bytes_per_pixel,
               const gs::render::VideoPostprocessingParams& params,
               std::function<void(int)> rows_final);
    // The first `rows` rows of the frame are decoded.
    void rowsDecoded(int rows);
    // All rows are decoded: waits until the whole frame is postprocessed.
    void finish();
    // Stops postprocessing the current frame and waits until no thread touches it.
    void cancel();

private:
    void deblockThreadProc();
    void ditherThreadProc();
    int ditherSourceRowsLocked() const;

    CpuDeblocker m_deblocker;
    CpuDitherer m_ditherer;
    // Set in begin() while the threads are idle.
    std::function<void(int)> m_rows_final;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::thread m_deblock_thread;
    std::thread m_dither_thread;
    // Guarded by m_mutex.
    bool m_exit = false;
    bool m_cancel = false;
    bool m_deblock_active = false;
    bool m_dither_active = false;
    bool m_deblock_enabled = false;
    bool m_dither_enabled = false;
    int m_height = 0;
    int m_rows_decoded = 0;
    int m_deblock_input = 0;  // decoded rows the deblock stage has processed
    int m_rows_deblocked = 0;
    int m_rows_dithered = 0;
};

}
