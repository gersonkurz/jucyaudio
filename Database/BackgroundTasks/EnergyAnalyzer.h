/*
 * This file is part of jucyaudio.
 * Copyright (C) 2025 Gerson Kurz <not@p-nand-q.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <Database/Includes/Constants.h>
#include <Database/Includes/TrackInfo.h>
#include <atomic>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <vector>

namespace juce
{
    class AudioFormatReader;
}

namespace jucyaudio::database::background_tasks
{
    constexpr int ENERGY_ANALYSIS_VERSION = 1;

    // Algorithm constants
    constexpr int WINDOW_SIZE_SECONDS = 1;
    constexpr float ENERGY_THRESHOLD = 0.6f;
    constexpr float PHRASE_DELTA_THRESHOLD = 0.3f;
    constexpr float SILENCE_THRESHOLD_DB = -40.0f;
    constexpr int MIN_PHRASE_SPACING_MS = 4000;
    constexpr float INTRO_SEARCH_RANGE = 0.25f;
    constexpr float OUTRO_SEARCH_RANGE = 0.25f;
    constexpr float FALLBACK_PERCENTAGE = 0.15f;

    /// @brief Why analyzeFile or analyzeReader returned a result that is not valid.
    enum class EnergyAnalysisFailure
    {
        None,        ///< The analysis succeeded, or the result did not come from one.
        FileMissing, ///< The path is not a file.
        OpenFailed,  ///< No decoder could open the file.
        Unsupported, ///< The header's sample rate, channel count or length is outside what is analyzed.
        ReadFailed,  ///< The decoder reported a failed read part-way.
        Cancelled    ///< The caller's cancel flag was set.
    };

    struct EnergyAnalysisResult
    {
        int version = ENERGY_ANALYSIS_VERSION;
        std::vector<float> energyContour;         // RMS per second, normalized 0.0-1.0
        std::vector<Duration_t> phraseBoundaries; // Timestamps (ms)
        int64_t analysisTimestamp = 0;
        Duration_t introEnd{0};
        Duration_t outroStart{0};
        bool isValid = false;
        EnergyAnalysisFailure failure{EnergyAnalysisFailure::None}; // not stored with the result

        nlohmann::json toJson() const;
        static EnergyAnalysisResult fromJson(const nlohmann::json& j);
        static std::optional<EnergyAnalysisResult> fromJsonString(const std::string& jsonStr);
    };

    class EnergyAnalyzer
    {
    public:
        /// @brief Analyzes a file, and builds its waveform in the same pass when asked to.
        /// @param waveformBlobOut If not null, receives the serialized waveform; empty unless the result is valid.
        /// @param shouldCancel If not null, read between blocks. Once it is set the analysis stops and the
        ///        result is not valid; the caller, which owns the flag, knows why.
        /// @return A result with isValid false if the file could not be opened or decoded, if what it says
        ///         about itself is outside what is analyzed (see the limits in the .cpp), or on cancel.
        static EnergyAnalysisResult analyzeFile(
            const std::filesystem::path &filepath, std::vector<unsigned char> *waveformBlobOut = nullptr, const std::atomic<bool> *shouldCancel = nullptr);

        /// @brief The same, from an open reader. The file is decoded a block at a time, so the memory
        ///        needed does not depend on its length.
        static EnergyAnalysisResult analyzeReader(
            juce::AudioFormatReader &reader, std::vector<unsigned char> *waveformBlobOut = nullptr, const std::atomic<bool> *shouldCancel = nullptr);
        static bool hasValidCachedData(const TrackInfo &trackInfo);
        static std::optional<EnergyAnalysisResult> getCachedData(const TrackInfo& trackInfo);

    private:
        static std::vector<Duration_t> detectPhraseBoundaries(const std::vector<float> &energyContour, int windowSizeMs);
        static Duration_t calculateIntroEnd(const std::vector<float> &energyContour, int windowSizeMs, Duration_t trackDuration);
        static Duration_t calculateOutroStart(const std::vector<float> &energyContour, int windowSizeMs, Duration_t trackDuration);
    };

} // namespace jucyaudio::database::background_tasks
