#pragma once

#if defined(_MSC_VER)
#include <sal.h>
#endif

// Renderer log. The host routes the messages to its console (Source: Msg, DevMsg, Warning).
namespace rn
{
enum class LogLevel
{
    kInfo,
    kDeveloper, // shown only in developer mode
    kWarning,
};

using LogCallback = void (*)(LogLevel level, char const* message);

// Without a callback, messages go to stderr.
void SetLogCallback(LogCallback callback);

#if defined(_MSC_VER)
void Log(LogLevel level, _Printf_format_string_ char const* format, ...);
#else
void Log(LogLevel level, char const* format, ...) __attribute__((format(printf, 2, 3)));
#endif
}
