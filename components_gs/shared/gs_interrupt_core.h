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

}
