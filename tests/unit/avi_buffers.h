#pragma once

#include "avi.h"

//===================================================================================
//===================================================================================
// Allocates the AVI index buffer for the tests that record. Once per program, as the app
// does: a second prepAviBuffers() would lose the first buffer.
inline void prepareAviBuffersOnce()
{
    static const bool prepared = []()
    {
        prepAviBuffers();
        return true;
    }();
    static_cast<void>(prepared);
}
