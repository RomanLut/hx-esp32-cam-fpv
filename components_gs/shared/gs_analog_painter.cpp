#include "gs_analog_painter.h"

#include <algorithm>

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
            m_look.enlarge = m_look.enlarge && job.height <= kMostRowsToEnlarge;
            m_takes_planes = job.planes && !m_look.enlarge &&
                             m_target.beginPlanes(planesPicture(job.pixels, job.width, job.height), m_look.colours);
            if (!m_takes_planes)
            {
                const int scale = m_look.enlarge ? 2 : 1;
                m_out = m_target.beginPicture(scale * job.width, scale * job.height);
            }
            if (m_look.enlarge)
            {
                m_enlarger.begin(job.width, job.height, m_look.detail, m_out);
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
// Paints the rows of a picture that came since the last call.
void PicturePainter::paint(const Job& job)
{
    const int rows = job.rows - m_painted_rows;
    if (rows <= 0)
    {
        return;
    }
    if (m_takes_planes)
    {
        m_target.planeRowsReady(job.rows);
        return;
    }
    const size_t first = static_cast<size_t>(m_painted_rows) * static_cast<size_t>(job.width);
    const size_t pixels = static_cast<size_t>(rows) * static_cast<size_t>(job.width);
    const uint8_t* from = nullptr;
    if (job.planes)
    {
        m_rgba.resize(std::max(m_rgba.size(), 4 * pixels));
        convertYuvRows(planesPicture(job.pixels, job.width, job.height), m_painted_rows, job.rows, {}, true, m_rgba.data());
        from = m_rgba.data();
    }
    else
    {
        from = job.pixels->data() + 4 * first;
    }
    if (!m_look.enlarge)
    {
        copyPicture(from, m_out + 3 * first, pixels, m_look.colours);
        m_target.rowsPainted(job.rows);
        return;
    }
    m_small.resize(std::max(m_small.size(), 3 * pixels));
    copyPicture(from, m_small.data(), pixels, m_look.colours);
    m_target.rowsPainted(m_enlarger.add(m_small.data(), rows));
}

} // namespace gs::analog
