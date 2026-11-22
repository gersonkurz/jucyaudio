#pragma once
#include <cstdint>
#include <optional>
#include <string>

namespace jucyaudio
{
    /**
     * @brief Sets the global spdlog level from a string.
     * 
     * This function parses a string (e.g., "info", "debug", "warn") and applies
     * the corresponding level to the default spdlog logger.
     * 
     * @param levelStr The desired log level as a string.
     */
    void setLogLevelFromString(const std::string& levelStr);

    /**
     * @brief How long ago the operating system started this process, in milliseconds (#73).
     *
     * For startup measurements: the log's own timestamps begin when logging does, after the executable and its
     * DLLs have loaded and static initialisation has run, and that part is otherwise invisible. Empty where it is
     * not implemented - Windows only, through GetProcessTimes.
     */
    std::optional<int64_t> millisecondsSinceProcessStart();
}
