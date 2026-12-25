#include "gs_lens_correction_cpu.h"

#include <algorithm>
#include <cmath>

#include "gs_video_layout_shared.h"

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace gs::render
{

namespace
{

constexpr int kThreads = 2;
// Output rows a thread makes at a time.
constexpr int kPartRows = 8;
constexpr int kWeightBits = 7;
constexpr float kWeightSum = 1 << kWeightBits;
// How many output pixels ahead the source is fetched. The table has as many spare entries at its end.
constexpr int kFetchAhead = 32;

//===================================================================================
//===================================================================================
// Whether two sets of parameters give the same picture.
bool sameLens(const LensCorrectionParams& a, const LensCorrectionParams& b)
{
    return a.enabled == b.enabled && a.has_camera_matrix == b.has_camera_matrix &&
        a.fx_norm == b.fx_norm && a.fy_norm == b.fy_norm && a.cx_norm == b.cx_norm && a.cy_norm == b.cy_norm &&
        a.k1 == b.k1 && a.k2 == b.k2 && a.k3 == b.k3 && a.p1 == b.p1 && a.p2 == b.p2;
}

}

//===================================================================================
//===================================================================================
// Stops the threads.
CpuLensCorrector::~CpuLensCorrector()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_active = false;
        m_exit = true;
    }
    m_work_cv.notify_all();
    for (std::thread& thread : m_threads)
    {
        thread.join();
    }
}

//===================================================================================
//===================================================================================
// Prepares a frame; the threads are created with the first one.
bool CpuLensCorrector::begin(int width, int height, int stride, const LensCorrectionParams& params, RowSink sink)
{
    cancel();
    if (!isLensCorrectionEnabled(params) || width < 3 || height < 2 || stride < width * 3)
    {
        return false;
    }
    if (width != m_width || height != m_height || stride != m_stride || !sameLens(params, m_params))
    {
        m_width = width;
        m_height = height;
        m_stride = stride;
        m_params = params;
        buildTable();
    }
    m_sink = std::move(sink);
    while (m_threads.size() < kThreads)
    {
        m_threads.emplace_back(&CpuLensCorrector::threadProc, this);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pixels = nullptr;
    m_rows_ready = 0;
    m_next_part = 0;
    m_active = true;
    return true;
}

//===================================================================================
//===================================================================================
// Calculates the source of every output pixel, like calculateLensCorrectedSampleCoord(), which is too
// slow to call a million times. As in the shader, the lens belongs to the shown rows of the frame
// (getDisplayFrameWindow), and the texture ends with the frame, not with these rows.
void CpuLensCorrector::buildTable()
{
    const size_t width = static_cast<size_t>(m_width);
    m_points.assign(width * static_cast<size_t>(m_height) + kFetchAhead, SamplePoint{});
    m_rows_needed.assign(static_cast<size_t>((m_height + kPartRows - 1) / kPartRows), 0);

    const DisplayFrameWindow window = getDisplayFrameWindow(m_width, m_height);
    const float window_top = std::round(window.v_top * static_cast<float>(m_height));
    const float window_height = static_cast<float>(window.visible_height);
    const float frame_width = static_cast<float>(m_width);
    const float aspect = frame_width / static_cast<float>(m_height);
    const LensCorrectionParams& lens = m_params;
    const float fx = lens.has_camera_matrix ? std::max(lens.fx_norm, 0.0001f) : 0.5f / aspect;
    const float fy = lens.has_camera_matrix ? std::max(lens.fy_norm, 0.0001f) : 0.5f;
    const float cx = lens.has_camera_matrix ? lens.cx_norm : 0.5f;
    const float cy = lens.has_camera_matrix ? lens.cy_norm : 0.5f;

    std::vector<float> sample_x(width);
    std::vector<float> sample_y(width);
    int rows_needed = 0;
    for (int row = 0; row < m_height; row++)
    {
        const float y = ((static_cast<float>(row) + 0.5f - window_top) / window_height - cy) / fy;
        // Without a branch or a conversion the compiler makes vector code of it.
        for (size_t column = 0; column < width; column++)
        {
            const float x = ((static_cast<float>(static_cast<int>(column)) + 0.5f) / frame_width - cx) / fx;
            const float r2 = x * x + y * y;
            const float radial = 1.0f + r2 * (lens.k1 + r2 * (lens.k2 + r2 * lens.k3));
            const float xy2 = 2.0f * x * y;
            sample_x[column] = (x * radial + lens.p1 * xy2 + lens.p2 * (r2 + 2.0f * x * x)) * fx + cx;
            sample_y[column] = (y * radial + lens.p1 * (r2 + 2.0f * y * y) + lens.p2 * xy2) * fy + cy;
        }
        SamplePoint* points = m_points.data() + static_cast<size_t>(row) * width;
        for (size_t column = 0; column < width; column++)
        {
            const float u = sample_x[column];
            const float v = sample_y[column];
            if (!(u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f))
            {
                continue;
            }
            const float x = std::clamp(u * frame_width - 0.5f, 0.0f, frame_width - 1.0f);
            const float y_pixel = std::clamp(v * window_height + window_top - 0.5f, 0.0f, static_cast<float>(m_height - 1));
            int left = std::min(static_cast<int>(x), m_width - 2);
            const int top = std::min(static_cast<int>(y_pixel), m_height - 2);
            int right_weight = static_cast<int>((x - static_cast<float>(left)) * kWeightSum + 0.5f);
            const int bottom_weight = static_cast<int>((y_pixel - static_cast<float>(top)) * kWeightSum + 0.5f);
            if (left == m_width - 2 && top == m_height - 2)
            {
                // 8 bytes are read for two pixels: at the very end of the frame this would be 2 too many.
                left--;
                right_weight = static_cast<int>(kWeightSum);
            }
            SamplePoint& point = points[column];
            point.offset = static_cast<uint32_t>(top * m_stride + left * 3);
            point.right = static_cast<uint8_t>(right_weight);
            point.left = static_cast<uint8_t>((1 << kWeightBits) - right_weight);
            point.bottom = static_cast<uint8_t>(bottom_weight);
            point.top = static_cast<uint8_t>((1 << kWeightBits) - bottom_weight);
            rows_needed = std::max(rows_needed, top + 2);
        }
        // The parts are made in order, so none may need fewer rows than the ones before it.
        m_rows_needed[static_cast<size_t>(row / kPartRows)] = rows_needed;
    }
}

//===================================================================================
//===================================================================================
// Makes one output row. The vector code and the scalar code give the same values.
void CpuLensCorrector::correctRow(const uint8_t* pixels, const SamplePoint* points, uint8_t* output) const
{
    int column = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    for (; column + 8 <= m_width; column += 8, points += 8, output += 24)
    {
        __builtin_prefetch(points + kFetchAhead);
        __builtin_prefetch(pixels + points[kFetchAhead / 2].offset);
        __builtin_prefetch(pixels + points[kFetchAhead / 2].offset + m_stride);
        // One pixel per register: red, green, blue and 5 bytes that do not matter.
        uint8x8_t made[8];
        for (int n = 0; n < 8; n++)
        {
            const SamplePoint& point = points[n];
            const uint8_t* source = pixels + point.offset;
            const uint16x8_t rows = vmlal_u8(vmull_u8(vld1_u8(source), vld1_dup_u8(&point.top)),
                                             vld1_u8(source + m_stride), vld1_dup_u8(&point.bottom));
            const uint8x8_t both = vrshrn_n_u16(rows, kWeightBits);
            const uint16x8_t sum = vmlal_u8(vmull_u8(both, vld1_dup_u8(&point.left)),
                                            vext_u8(both, both, 3), vld1_dup_u8(&point.right));
            made[n] = vrshrn_n_u16(sum, kWeightBits);
        }
        // Turns 8 pixels of 3 colours into 3 colours of 8 pixels.
        const uint8x8x2_t p04 = vzip_u8(made[0], made[4]);
        const uint8x8x2_t p26 = vzip_u8(made[2], made[6]);
        const uint8x8x2_t p15 = vzip_u8(made[1], made[5]);
        const uint8x8x2_t p37 = vzip_u8(made[3], made[7]);
        const uint8x8x2_t even = vzip_u8(p04.val[0], p26.val[0]);
        const uint8x8x2_t odd = vzip_u8(p15.val[0], p37.val[0]);
        const uint8x8x2_t red_green = vzip_u8(even.val[0], odd.val[0]);
        uint8x8x3_t colours;
        colours.val[0] = red_green.val[0];
        colours.val[1] = red_green.val[1];
        colours.val[2] = vzip_u8(even.val[1], odd.val[1]).val[0];
        vst3_u8(output, colours);
    }
#endif
    for (; column < m_width; column++, points++, output += 3)
    {
        const uint8_t* source = pixels + points->offset;
        constexpr int kHalf = 1 << (kWeightBits - 1);
        for (int colour = 0; colour < 3; colour++)
        {
            const uint8_t* below = source + colour + m_stride;
            const int left = (source[colour] * points->top + below[0] * points->bottom + kHalf) >> kWeightBits;
            const int right = (source[colour + 3] * points->top + below[3] * points->bottom + kHalf) >> kWeightBits;
            output[colour] = static_cast<uint8_t>((left * points->left + right * points->right + kHalf) >> kWeightBits);
        }
    }
}

//===================================================================================
//===================================================================================
// Publishes the rows that are final.
void CpuLensCorrector::rowsReady(const uint8_t* pixels, int rows)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_active || rows <= m_rows_ready)
        {
            return;
        }
        m_pixels = pixels;
        m_rows_ready = std::min(rows, m_height);
        if (!workWaitsLocked())
        {
            return;
        }
    }
    m_work_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Whether the source rows of the next part have arrived.
bool CpuLensCorrector::workWaitsLocked() const
{
    return m_active && m_next_part < m_rows_needed.size() && m_rows_ready > 0 &&
        m_rows_ready >= m_rows_needed[m_next_part];
}

//===================================================================================
//===================================================================================
// Makes the next part, without the lock meanwhile.
void CpuLensCorrector::workLocked(std::unique_lock<std::mutex>& lock, std::vector<uint8_t>& row_pixels)
{
    const int first = static_cast<int>(m_next_part) * kPartRows;
    m_next_part++;
    m_working++;
    const uint8_t* pixels = m_pixels;
    lock.unlock();
    // The sink may write to memory of the display, where only whole rows in order are fast.
    row_pixels.resize(static_cast<size_t>(m_width) * 3);
    for (int row = first; row < std::min(first + kPartRows, m_height); row++)
    {
        correctRow(pixels, m_points.data() + static_cast<size_t>(row) * static_cast<size_t>(m_width), row_pixels.data());
        m_sink(row, row_pixels.data());
    }
    lock.lock();
    m_working--;
    if (m_working == 0)
    {
        m_done_cv.notify_all();
    }
}

//===================================================================================
//===================================================================================
// Makes parts whenever their source rows are there.
void CpuLensCorrector::threadProc()
{
    std::vector<uint8_t> row_pixels;
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_work_cv.wait(lock, [this] { return m_exit || workWaitsLocked(); });
        if (m_exit)
        {
            return;
        }
        workLocked(lock, row_pixels);
    }
}

//===================================================================================
//===================================================================================
// Helps with the parts that are left and waits for the ones the threads are at.
void CpuLensCorrector::finish()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (workWaitsLocked())
    {
        workLocked(lock, m_row_pixels);
    }
    m_done_cv.wait(lock, [this] { return m_working == 0; });
    m_active = false;
}

//===================================================================================
//===================================================================================
// Lets no thread take another part and waits for the ones they are at.
void CpuLensCorrector::cancel()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_active = false;
    m_done_cv.wait(lock, [this] { return m_working == 0; });
}

}
