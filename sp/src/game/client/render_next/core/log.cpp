#include "log.h"

#include <cstdarg>
#include <cstdio>

namespace rn
{
namespace
{
LogCallback g_callback = nullptr;
}

void SetLogCallback(LogCallback callback)
{
    g_callback = callback;
}

void Log(LogLevel level, char const* format, ...)
{
    char message[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    if (g_callback)
        g_callback(level, message);
    else
        std::fputs(message, stderr);
}
}
