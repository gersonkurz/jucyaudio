#include "LoggingUtils.h"
#include <spdlog/spdlog.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace jucyaudio
{
    void setLogLevelFromString(const std::string& levelStr)
    {
        auto level = spdlog::level::from_str(levelStr);

        // spdlog::level::from_str returns 'off' for unrecognized strings.
        // We'll default to 'info' in that case, unless the string was actually "off".
        if (level == spdlog::level::off && levelStr != "off")
        {
            level = spdlog::level::info;
            spdlog::warn("Unrecognized log level '{}', defaulting to 'info'.", levelStr);
        }

        spdlog::set_level(level);

        // Errors are flushed as they are written; everything else by the periodic flush Main starts. Tying
        // this to the log level made every record an fflush at debug, which is the level chosen to investigate
        // something - and the one where that cost distorts what is being measured (#60).
        spdlog::default_logger()->flush_on(spdlog::level::err);

        spdlog::info("Log level dynamically set to \"{}\"", spdlog::level::to_string_view(level));
    }

    std::optional<int64_t> millisecondsSinceProcessStart()
    {
#if defined(_WIN32)
        FILETIME creation{};
        FILETIME exitTime{};
        FILETIME kernel{};
        FILETIME user{};
        if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user))
        {
            return std::nullopt;
        }
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        const auto ticks = [](const FILETIME &time)
        {
            return (static_cast<int64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        };
        return (ticks(now) - ticks(creation)) / 10000; // 100 ns units
#else
        return std::nullopt;
#endif
    }
}

