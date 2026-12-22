#pragma once

// PixelPilot includes Android logging headers even in its portable RTP parser.
#include <cstdarg>
#include "shared/Log.h"

enum android_LogPriority
{
    ANDROID_LOG_VERBOSE = 2,
    ANDROID_LOG_DEBUG,
    ANDROID_LOG_INFO,
    ANDROID_LOG_WARN,
    ANDROID_LOG_ERROR,
    ANDROID_LOG_FATAL
};

//===================================================================================
//===================================================================================
// Forward PixelPilot diagnostics to the shared GS logger.
inline int __android_log_vprint(int priority, const char* tag, const char* format, va_list args)
{
    char message[1024];
    const int size = std::vsnprintf(message, sizeof(message), format, args);
    if (priority >= ANDROID_LOG_ERROR)
    {
        LOGE("{}: {}", tag, message);
    }
    else if (priority == ANDROID_LOG_WARN)
    {
        LOGW("{}: {}", tag, message);
    }
    else if (priority == ANDROID_LOG_INFO)
    {
        LOGI("{}: {}", tag, message);
    }
    else
    {
        LOGD("{}: {}", tag, message);
    }
    return size;
}

//===================================================================================
//===================================================================================
// Adapt the variadic Android logging entry point used by PixelPilot.
inline int __android_log_print(int priority, const char* tag, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    const int size = __android_log_vprint(priority, tag, format, args);
    va_end(args);
    return size;
}
