#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gs_analog_enlarger.h"
#include "gs_analog_radio.h"
#include "gs_yuv_picture.h"

namespace gs::analog
{

//===================================================================================
//===================================================================================
// Paints analog pictures without the GPU. Smooth and Normal double the picture, with edge filtering only
// for Normal. High already has that size. All three apply sharpness on the same grid before display scaling.
//
// It has a thread of its own, as enlarging a picture full of detail takes most of the time until the next one. The
// thread starts with the first rows of a picture, while the others are still being received, so the last ones are
// painted soon after they came. When it cannot keep up it leaves out whole pictures.
class PicturePainter
{
public:
    using Pixels = std::shared_ptr<std::vector<uint8_t>>;

    // Pictures with more rows, those of the high detail, are as large already as the others get. Four times the work would
    // take longer than there is time for.
    static constexpr int kMostRowsToEnlarge = 288;

    // How a picture shall look.
    struct Look
    {
        PictureColours colours;
        // Twice as large, as "detail" says.
        bool enlarge = false;
        PictureEnlarger::Detail detail;
        float sharpness = 0.0f;
    };

    // Takes the painted pictures, on the thread of the painter.
    class Target
    {
    public:
        virtual ~Target() = default;
        // How the picture that begins shall look.
        virtual Look look() = 0;
        // Memory for a picture of RGB pixels without gaps between the rows.
        virtual uint8_t* beginPicture(int width, int height) = 0;
        // The first "rows" rows will not change any more.
        virtual void rowsPainted(int rows) = 0;
        // Instead of these two, a picture in planes: true if the target takes it as it is and changes its colours by
        // itself. The first "rows" rows are ready with the second one.
        virtual bool beginPlanes(const YuvPicture&, const PictureColours&) { return false; }
        virtual void planeRowsReady(int) {}
        // The picture is complete. It is not the next one if some were left out.
        virtual void finishPicture(uint32_t number) = 0;
        // The picture will not be finished: its rest does not come, or nobody wants it any more.
        virtual void abandonPicture() = 0;
    };

    explicit PicturePainter(Target& target) : m_target(target) {}
    ~PicturePainter();
    PicturePainter(const PicturePainter&) = delete;
    PicturePainter& operator=(const PicturePainter&) = delete;

    // The first "rows" rows of an RGBA picture, or of one in planes, see planesPicture(), are ready. They must not change
    // any more. Other pixels, or fewer rows, than in the last call begin another picture. Does not wait for the painting.
    void addRows(const Pixels& pixels, int width, int height, int rows, bool planes = false);
    // The same for the whole picture, whose number is known now.
    void addPicture(const Pixels& pixels, int width, int height, uint32_t number, bool planes = false);
    // Forgets what is not painted yet. Afterwards no picture is finished before the next rows come. Does not wait for
    // the painting.
    void clear();
    // The same, and while it is paused all rows are ignored.
    void pause(bool paused);
    // Waits until everything so far is painted.
    void finish();
    // Pictures left out so far because there was no time for them.
    uint32_t leftOut() const { return m_left_out; }

private:
    struct Job
    {
        Pixels pixels;
        int width = 0;
        int height = 0;
        bool planes = false;
        int rows = 0;
        bool complete = false;
        uint32_t number = 0;
        uint64_t id = 0;
    };

    void add(const Pixels& pixels, int width, int height, bool planes, int rows, bool complete, uint32_t number);
    bool hasWork() const;
    bool hasLeftover() const;
    void run();
    void beginFilter(const Job& job);
    template <int Channels>
    void filterRows(const uint8_t* source, uint8_t* output, int width, int height, int from, int to);
    void paint(const Job& job);
    void finishPicture(const Job& job);

    Target& m_target;

    mutable std::mutex m_mutex;
    std::condition_variable m_more;
    std::condition_variable m_idle;
    // The picture in work and the one after it.
    std::deque<Job> m_jobs;
    uint64_t m_last_id = 0;
    bool m_busy = false;
    bool m_stopping = false;
    bool m_paused = false;
    // Held while the target gets a complete picture. Never taken with m_mutex held.
    std::mutex m_finishing;
    std::thread m_thread;
    std::atomic<uint32_t> m_left_out = {0};

    // By the thread of the painter, under the lock where others look at them: the picture it works on, 0 for none, and
    // how many rows of it are painted.
    uint64_t m_painted_id = 0;
    int m_painted_rows = 0;
    // Only by that thread.
    Look m_look;
    // The recorder and the last-frame preview share the original pixels. Filter only the display copy.
    Pixels m_filtered;
    std::vector<Pixels> m_filter_buffers;
    std::vector<uint8_t> m_luma;
    PictureSharpness m_filter;
    // The target takes the planes of the picture.
    bool m_takes_planes = false;
    uint8_t* m_out = nullptr;
    // Rows of a picture in planes for a target that does not take them.
    std::vector<uint8_t> m_rgba;
    std::vector<uint8_t> m_small;
    PictureEnlarger m_enlarger;
};

} // namespace gs::analog
