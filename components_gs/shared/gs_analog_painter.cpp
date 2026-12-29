#include "gs_analog_painter.h"

#include <algorithm>
#include <cstring>

#include "gs_analog_neon.h"

#ifndef _WIN32
#include <pthread.h>

#include "gs_interrupt_core.h"
#endif

namespace gs::analog
{
namespace
{

//===================================================================================
//===================================================================================
// The painter inherits the real-time priority of the thread that decodes the samples. It goes one step below it:
// when the processor is too slow for a picture full of detail, that picture is left out, but no samples are lost.
void giveWayToReception()
{
#ifndef _WIN32
    int policy = 0;
    sched_param parameters = {};
    if (pthread_getschedparam(pthread_self(), &policy, &parameters) == 0 && parameters.sched_priority > sched_get_priority_min(policy))
    {
        parameters.sched_priority--;
        pthread_setschedparam(pthread_self(), policy, &parameters);
    }
#endif
}

} // namespace

//===================================================================================
//===================================================================================
// Leaves the rest unpainted.
PicturePainter::~PicturePainter()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }
    m_more.notify_one();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Takes rows of a picture that is still arriving.
void PicturePainter::addRows(const Pixels& pixels, int width, int height, int rows, bool planes)
{
    add(pixels, width, height, planes, rows, false, 0);
}

//===================================================================================
//===================================================================================
// Takes the rest of a picture.
void PicturePainter::addPicture(const Pixels& pixels, int width, int height, uint32_t number, bool planes)
{
    add(pixels, width, height, planes, height, true, number);
}

//===================================================================================
//===================================================================================
// Goes on with the last picture or begins another one. A picture that was not completed is given up then, and one
// that is still waiting behind the one in work is too old.
void PicturePainter::add(const Pixels& pixels, int width, int height, bool planes, int rows, bool complete, uint32_t number)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_paused)
        {
            return;
        }
        const bool same = !m_jobs.empty() && !m_jobs.back().complete && m_jobs.back().pixels == pixels && m_jobs.back().width == width &&
                          m_jobs.back().height == height && rows >= m_jobs.back().rows;
        if (!same)
        {
            constexpr size_t kMostJobs = 2;
            if (!m_jobs.empty() && !m_jobs.back().complete)
            {
                m_jobs.pop_back();
            }
            else if (m_jobs.size() >= kMostJobs)
            {
                m_jobs.pop_back();
                m_left_out++;
            }
            m_jobs.push_back({pixels, width, height, planes, 0, false, 0, ++m_last_id});
        }
        Job& job = m_jobs.back();
        job.rows = std::min(rows, height);
        job.complete = complete;
        job.number = number;
        if (!m_thread.joinable())
        {
            m_thread = std::thread([this]() { run(); });
        }
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
// The thread of the painter gives up the picture in work by itself. Only when it is just handing over a complete one,
// that has to come to its end: it takes microseconds, while painting takes milliseconds, and this may be called by the
// thread that receives.
void PicturePainter::clear()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.clear();
    }
    m_more.notify_one();
    std::lock_guard<std::mutex> handed_over(m_finishing);
}

//===================================================================================
//===================================================================================
// For a time in which something else is on the screen.
void PicturePainter::pause(bool paused)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_paused = paused;
    }
    if (paused)
    {
        clear();
    }
}

//===================================================================================
//===================================================================================
// For the tests: with it they know when to look at the result.
void PicturePainter::finish()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_idle.wait(lock, [this]() { return !m_busy && !hasWork() && !hasLeftover(); });
}

//===================================================================================
//===================================================================================
// Whether there are rows to paint, or a picture to finish. Under the lock.
bool PicturePainter::hasWork() const
{
    return !m_jobs.empty() && (m_jobs.front().id != m_painted_id || m_jobs.front().rows > m_painted_rows || m_jobs.front().complete);
}

//===================================================================================
//===================================================================================
// Whether the picture that was begun will not go on. Under the lock.
bool PicturePainter::hasLeftover() const
{
    return m_painted_id != 0 && (m_jobs.empty() || m_jobs.front().id != m_painted_id);
}

//===================================================================================
//===================================================================================
// The thread: paints what there is and waits for more.
void PicturePainter::run()
{
#ifndef _WIN32
    avoidInterruptCore();
#endif
    giveWayToReception();
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_more.wait(lock, [this]() { return m_stopping || hasWork() || hasLeftover(); });
        if (m_stopping)
        {
            return;
        }
        m_busy = true;
        if (hasLeftover())
        {
            m_painted_id = 0;
            lock.unlock();
            m_target.abandonPicture();
            lock.lock();
            m_busy = false;
            m_idle.notify_all();
            continue;
        }
        const Job job = m_jobs.front();
        const bool begins = job.id != m_painted_id;
        if (begins)
        {
            m_painted_id = job.id;
            m_painted_rows = 0;
        }
        lock.unlock();

        if (begins)
        {
            m_look = m_target.look();
            m_filtered.reset();
            m_look.enlarge = m_look.enlarge && job.height <= kMostRowsToEnlarge;
            if (m_look.sharpness != 0.0f)
            {
                beginFilter(job);
            }
            m_takes_planes = job.planes && !m_look.enlarge &&
                             m_target.beginPlanes(planesPicture(m_filtered ? m_filtered : job.pixels, job.width, job.height), m_look.colours);
            if (!m_takes_planes)
            {
                const int scale = m_look.enlarge ? 2 : 1;
                m_out = m_target.beginPicture(scale * job.width, scale * job.height);
            }
            if (m_look.enlarge)
            {
                m_enlarger.begin(job.width, job.height, m_look.detail, m_out, m_look.sharpness == 0.0f ? nullptr : &m_filter);
            }
        }
        paint(job);
        if (job.complete)
        {
            finishPicture(job);
        }

        lock.lock();
        m_painted_rows = job.rows;
        m_busy = false;
        m_idle.notify_all();
    }
}

//===================================================================================
//===================================================================================
// Hands a complete picture over, unless it was cleared while it was painted.
void PicturePainter::finishPicture(const Job& job)
{
    std::lock_guard<std::mutex> finishing(m_finishing);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_jobs.empty() || m_jobs.front().id != job.id)
        {
            return;
        }
        m_jobs.pop_front();
        m_painted_id = 0;
    }
    m_target.finishPicture(job.number);
}

//===================================================================================
//===================================================================================
// High already has the desired resolution. Keep three padded luma rows to share brightness calculations.
template <int Channels>
void PicturePainter::filterRows(const uint8_t* source, uint8_t* output, int width, int height, int from, int to)
{
    if (from >= to)
    {
        return;
    }
    const int stride = width * Channels;
    m_luma.resize(static_cast<size_t>(3 * (width + 2)));
    const auto read = [&](int y)
    {
        const uint8_t* row = source + y * stride;
        uint8_t* luma = m_luma.data() + (y % 3) * (width + 2) + 1;
        if constexpr (Channels == 1)
        {
            std::memcpy(luma, row, static_cast<size_t>(width));
        }
        else
        {
            int x = 0;
#if defined(__aarch64__)
            x = neon::lumaRow<Channels>(row, luma, width);
#endif
            for (; x < width; x++)
            {
                const uint8_t* p = row + x * Channels;
                luma[x] = static_cast<uint8_t>((77 * p[0] + 150 * p[1] + 29 * p[2] + 128) >> 8);
            }
        }
        luma[-1] = luma[0];
        luma[width] = luma[width - 1];
        return luma;
    };
    const uint8_t* middle = read(from);
    const uint8_t* above = from > 0 ? read(from - 1) : middle;
    for (int y = from; y < to; y++)
    {
        const uint8_t* below = y + 1 < height ? read(y + 1) : middle;
        const uint8_t* row = source + y * stride;
        uint8_t* out = output + y * stride;
        m_filter.apply<Channels>(above, middle, below, row, out, width);
        above = middle;
        middle = below;
    }
}

//===================================================================================
//===================================================================================
// The scaler applies colour contrast before sharpening, while native High pixels get colours afterwards.
void PicturePainter::beginFilter(const Job& job)
{
    m_filter.prepare(m_look.sharpness, m_look.detail.noise, m_look.enlarge ? m_look.detail.contrast : 1.0f);
    if (m_look.enlarge)
    {
        return;
    }
    // A native plane can still be on screen when the next frame arrives.
    for (const Pixels& buffer : m_filter_buffers)
    {
        if (buffer.use_count() == 1)
        {
            std::atomic_thread_fence(std::memory_order_acquire);
            m_filtered = buffer;
            break;
        }
    }
    if (!m_filtered)
    {
        m_filtered = std::make_shared<std::vector<uint8_t>>();
        m_filter_buffers.push_back(m_filtered);
    }
    m_filtered->resize(job.pixels->size());
}

//===================================================================================
//===================================================================================
// Paints the rows of a picture that came since the last call.
void PicturePainter::paint(const Job& job)
{
    // The native filter needs one row below. Publish complete chroma pairs for NV12 and flush the last row
    // at the bottom edge. The worker tracks received rows separately from these ready rows.
    const auto ready = [&](int received)
    {
        if (!m_filtered || received == job.height)
        {
            return received;
        }
        const int rows = std::max(0, received - 1);
        return job.planes ? rows & ~1 : rows;
    };
    const int from_row = ready(m_painted_rows);
    const int to_row = ready(job.rows);
    const int rows = to_row - from_row;
    if (rows <= 0)
    {
        return;
    }
    const size_t first = static_cast<size_t>(from_row) * static_cast<size_t>(job.width);
    const size_t pixels = static_cast<size_t>(rows) * static_cast<size_t>(job.width);
    if (m_filtered)
    {
        if (job.planes)
        {
            filterRows<1>(job.pixels->data(), m_filtered->data(), job.width, job.height, from_row, to_row);
            const size_t chroma = static_cast<size_t>(job.width) * static_cast<size_t>(job.height) + first / 2;
            std::memcpy(m_filtered->data() + chroma, job.pixels->data() + chroma, pixels / 2);
        }
        else
        {
            filterRows<4>(job.pixels->data(), m_filtered->data(), job.width, job.height, from_row, to_row);
        }
    }
    if (m_takes_planes)
    {
        m_target.planeRowsReady(to_row);
        return;
    }
    const Pixels& source = m_filtered ? m_filtered : job.pixels;
    const uint8_t* from = nullptr;
    if (job.planes)
    {
        m_rgba.resize(std::max(m_rgba.size(), 4 * pixels));
        convertYuvRows(planesPicture(source, job.width, job.height), from_row, to_row, {}, true, m_rgba.data());
        from = m_rgba.data();
    }
    else
    {
        from = source->data() + 4 * first;
    }
    if (!m_look.enlarge)
    {
        copyPicture(from, m_out + 3 * first, pixels, m_look.colours);
        m_target.rowsPainted(to_row);
        return;
    }
    m_small.resize(std::max(m_small.size(), 3 * pixels));
    copyPicture(from, m_small.data(), pixels, m_look.colours);
    m_target.rowsPainted(m_enlarger.add(m_small.data(), rows));
}

} // namespace gs::analog
