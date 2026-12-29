#pragma once

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

namespace gs
{

//===================================================================================
//===================================================================================
// For the threads that encode and write recordings. A new thread takes the priority of the one that starts it, here often
// one that draws. These get the lowest real-time priority: they give way to all threads of the reception and the display,
// but the kernel moves them at once to a core that those leave free. A thread of normal priority stays where it is. On the
// Raspberry Pi 4 it waited for the core of the USB thread then, and half of the pictures of 1024x576 were lost while other
// cores had time.
inline void setRecorderThreadPriority()
{
    sched_param parameters = {};
    parameters.sched_priority = sched_get_priority_min(SCHED_FIFO);
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameters) != 0)
    {
        parameters.sched_priority = 0;
        pthread_setschedparam(pthread_self(), SCHED_OTHER, &parameters);
        setpriority(PRIO_PROCESS, 0, 0);
    }
}

}
