#pragma once

#include "avi.h"

//===================================================================================
//===================================================================================
// Allocates the AVI index buffer for the tests that record.
inline void prepareAviBuffersOnce()
{
    static const bool prepared = []()
    {
        prepAviBuffers();
        return true;
    }();
    static_cast<void>(prepared);
}
