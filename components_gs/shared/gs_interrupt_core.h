#pragma once

#include <pthread.h>
#include <sched.h>

namespace gs
{

//===================================================================================
//===================================================================================
// Keeps the calling thread, and those that it starts, off the first core. All interrupts of the Radxa and of the
// Raspberry Pi go there, and those of USB take up to 0.5 ms each. A real-time thread does not leave a core by itself
// when interrupts slow it down there: on a Radxa ZERO 3, commits of 0.6 ms to the display took up to 2.8 ms
// and missed the refresh, and analog pictures were finished up to 5 ms late. False if it is not possible.
inline bool avoidInterruptCore()
{
    cpu_set_t cores;
    CPU_ZERO(&cores);
    if (sched_getaffinity(0, sizeof(cores), &cores) != 0)
    {
        return false;
    }
    CPU_CLR(0, &cores);
    return CPU_COUNT(&cores) > 0 && sched_setaffinity(0, sizeof(cores), &cores) == 0;
}

//===================================================================================
//===================================================================================
// Puts a thread on the first core as long as others fill all the cores that avoidInterruptCore() leaves them. The
// kernel does not do that by itself: a real-time thread stays on a core until one of a higher priority comes. On the
// Raspberry Pi 4 the thread of USB sat for minutes on one of the three cores of the analog decoder. With the
// load of a recording the last of its threads got too little time then, and the display showed 38 of 50 pictures
// a second while the first core was idle for a quarter of the time.
class InterruptCoreStay
{
public:
    // To be called by the thread, always the same one, as often as it likes.
    void set(bool wanted)
    {
        if (wanted == m_wanted)
        {
            return;
        }
        m_wanted = wanted;
        cpu_set_t first;
        CPU_ZERO(&first);
        CPU_SET(0, &first);
        if (wanted)
        {
            m_moved = sched_getaffinity(0, sizeof(m_before), &m_before) == 0 && sched_setaffinity(0, sizeof(first), &first) == 0;
        }
        else if (m_moved)
        {
            sched_setaffinity(0, sizeof(m_before), &m_before);
            m_moved = false;
        }
    }

private:
    bool m_wanted = false;
    bool m_moved = false;
    cpu_set_t m_before = {};
};

}
