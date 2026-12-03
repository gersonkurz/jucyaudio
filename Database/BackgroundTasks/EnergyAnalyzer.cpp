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

#include <Database/BackgroundTasks/EnergyAnalyzer.h>
#include <UI/Settings.h>
#include <Utils/AssortedUtils.h>
#include <Utils/UiUtils.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <optional>
#include <spdlog/spdlog.h>

namespace jucyaudio::database::background_tasks
{
    // How much of a file is decoded at a time. A multiple of the 512 samples one waveform point covers, so
    // the waveform does not depend on where the blocks fall.
    constexpr int STREAM_BLOCK_SAMPLES = 32768;

    // What a file may say about itself and still be analyzed. Sample rate, channel count and length come
    // from the file's header, and each of them sizes something here before a sample has been read: the
    // window, the block, the contour and the waveform. A header is not evidence that the audio exists - an
    // RF64 file states its length in a chunk of its own - so each is checked before it is used.
    constexpr double MIN_SAMPLE_RATE = 1000.0;
    constexpr double MAX_SAMPLE_RATE = 400'000.0;
    constexpr unsigned int MAX_CHANNELS = 16;
    // The contour has one value per second, so this bounds it at 28800 values.
    constexpr int64_t MAX_ANALYSIS_SECONDS = 8 * 3600;
    // The waveform has two bytes per channel for every 512 samples: about 10 MB for eight hours of stereo
    // at 44.1 kHz. While it is serialized it exists three times over.
    constexpr int64_t MAX_WAVEFORM_BYTES = 64 * 1024 * 1024;
    constexpr int WAVEFORM_SAMPLES_PER_POINT = 512;

    // --- EnergyAnalysisResult JSON serialization ---

    nlohmann::json EnergyAnalysisResult::toJson() const
    {
        nlohmann::json j;
        j["version"] = version;
        j["energy_contour"] = energyContour;

        // Convert phrase boundaries to milliseconds for JSON storage
        std::vector<int64_t> phraseBoundariesMs;
        phraseBoundariesMs.reserve(phraseBoundaries.size());
        for (const auto& pb : phraseBoundaries)
        {
            phraseBoundariesMs.push_back(pb.count());
        }
        j["phrase_boundaries"] = phraseBoundariesMs;
        j["analysis_timestamp"] = analysisTimestamp;

        return j;
    }

    EnergyAnalysisResult EnergyAnalysisResult::fromJson(const nlohmann::json& j)
    {
        EnergyAnalysisResult result;

        // Version is required
        if (!j.contains("version"))
            return result;
        result.version = j["version"].get<int>();

        // Energy contour is required and must be non-empty
        if (!j.contains("energy_contour"))
            return result;
        result.energyContour = j["energy_contour"].get<std::vector<float>>();
        if (result.energyContour.empty())
            return result;

        if (j.contains("phrase_boundaries"))
        {
            auto boundariesMs = j["phrase_boundaries"].get<std::vector<int64_t>>();
            result.phraseBoundaries.reserve(boundariesMs.size());
            for (auto ms : boundariesMs)
            {
                result.phraseBoundaries.emplace_back(ms);
            }
        }

        if (j.contains("analysis_timestamp"))
            result.analysisTimestamp = j["analysis_timestamp"].get<int64_t>();

        // Only mark as valid if we have the required data
        result.isValid = (result.version == ENERGY_ANALYSIS_VERSION && !result.energyContour.empty());
        return result;
    }

    std::optional<EnergyAnalysisResult> EnergyAnalysisResult::fromJsonString(const std::string& jsonStr)
    {
        if (jsonStr.empty())
            return std::nullopt;

        try
        {
            auto j = nlohmann::json::parse(jsonStr);
            auto result = fromJson(j);
            if (!result.isValid)
                return std::nullopt;
            return result;
        }
        catch (const nlohmann::json::exception& e)
        {
            spdlog::warn("Failed to parse energy analysis JSON: {}", e.what());
            return std::nullopt;
        }
    }

    // --- EnergyAnalyzer implementation ---

    std::vector<Duration_t> EnergyAnalyzer::detectPhraseBoundaries(const std::vector<float>& energyContour,
                                                                   int windowSizeMs)
    {
        std::vector<Duration_t> boundaries;

        if (energyContour.size() < 3)
            return boundaries;

        // Calculate silence threshold in linear scale
        const float silenceThresholdLinear = std::pow(10.0f, SILENCE_THRESHOLD_DB / 20.0f);

        int64_t lastBoundaryMs = -MIN_PHRASE_SPACING_MS; // Allow first boundary at start

        for (size_t i = 1; i < energyContour.size() - 1; ++i)
        {
            const int64_t currentTimeMs = static_cast<int64_t>(i) * windowSizeMs;

            // Skip if too close to last boundary
            if (currentTimeMs - lastBoundaryMs < MIN_PHRASE_SPACING_MS)
                continue;

            const float current = energyContour[i];
            const float previous = energyContour[i - 1];

            // Check for silence
            if (current < silenceThresholdLinear && previous >= silenceThresholdLinear)
            {
                boundaries.emplace_back(currentTimeMs);
                lastBoundaryMs = currentTimeMs;
                continue;
            }

            // Check for significant energy change (>30% delta over 2-3 seconds window)
            // We look at a window of 2-3 values (seconds) around current position
            if (i >= 2 && i < energyContour.size() - 2)
            {
                // Calculate average energy in preceding 2-3 seconds
                float prevAvg = 0.0f;
                int prevCount = 0;
                for (size_t j = i - std::min(size_t(3), i); j < i; ++j)
                {
                    prevAvg += energyContour[j];
                    ++prevCount;
                }
                if (prevCount > 0)
                    prevAvg /= prevCount;

                // Calculate average energy in following 2-3 seconds
                float nextAvg = 0.0f;
                int nextCount = 0;
                for (size_t j = i; j < std::min(i + 3, energyContour.size()); ++j)
                {
                    nextAvg += energyContour[j];
                    ++nextCount;
                }
                if (nextCount > 0)
                    nextAvg /= nextCount;

                // Check for significant change
                const float maxVal = std::max(prevAvg, nextAvg);
                if (maxVal > 0.0f)
                {
                    const float delta = std::abs(nextAvg - prevAvg) / maxVal;
                    if (delta >= PHRASE_DELTA_THRESHOLD)
                    {
                        boundaries.emplace_back(currentTimeMs);
                        lastBoundaryMs = currentTimeMs;
                    }
                }
            }
        }

        return boundaries;
    }

    Duration_t EnergyAnalyzer::calculateIntroEnd(const std::vector<float>& energyContour,
                                                 int windowSizeMs,
                                                 Duration_t trackDuration)
    {
        if (energyContour.empty())
            return Duration_t{static_cast<int64_t>(trackDuration.count() * FALLBACK_PERCENTAGE)};

        // Calculate average energy of the full track
        float avgEnergy = 0.0f;
        for (const float& e : energyContour)
        {
            avgEnergy += e;
        }
        avgEnergy /= static_cast<float>(energyContour.size());

        const float threshold = avgEnergy * ENERGY_THRESHOLD;

        // Search in the first 25% of the track, capped by config
        const int64_t maxSearchMs = static_cast<int64_t>(
            config::theSettings.mixEditingSettings.smartAutomixMaxSearchSeconds.get()) * 1000;
        const int64_t percentSearchMs = static_cast<int64_t>(trackDuration.count() * INTRO_SEARCH_RANGE);
        const int64_t searchRangeMs = std::min(maxSearchMs, percentSearchMs);
        const size_t searchLimit = std::min(
            energyContour.size(),
            static_cast<size_t>(searchRangeMs / windowSizeMs));

        for (size_t i = 0; i < searchLimit && i < energyContour.size(); ++i)
        {
            if (energyContour[i] >= threshold)
            {
                return Duration_t{static_cast<int64_t>(i) * windowSizeMs};
            }
        }

        // Fallback: return 15% of track duration
        return Duration_t{static_cast<int64_t>(trackDuration.count() * FALLBACK_PERCENTAGE)};
    }

    Duration_t EnergyAnalyzer::calculateOutroStart(const std::vector<float>& energyContour,
                                                  int windowSizeMs,
                                                  Duration_t trackDuration)
    {
        if (energyContour.empty())
            return Duration_t{static_cast<int64_t>(trackDuration.count() * (1.0f - FALLBACK_PERCENTAGE))};

        // Calculate average energy of the full track
        float avgEnergy = 0.0f;
        for (const float& e : energyContour)
        {
            avgEnergy += e;
        }
        avgEnergy /= static_cast<float>(energyContour.size());

        const float threshold = avgEnergy * ENERGY_THRESHOLD;

        // Search forward from the capped start of the last 25% of the track
        const int64_t maxSearchMs = static_cast<int64_t>(
            config::theSettings.mixEditingSettings.smartAutomixMaxSearchSeconds.get()) * 1000;
        const int64_t percentSearchMs = static_cast<int64_t>(trackDuration.count() * OUTRO_SEARCH_RANGE);
        const int64_t searchRangeMs = std::min(maxSearchMs, percentSearchMs);
        const size_t searchWindows = std::min(
            energyContour.size(),
            static_cast<size_t>(searchRangeMs / windowSizeMs));
        const size_t searchStart = (energyContour.size() > searchWindows)
            ? (energyContour.size() - searchWindows)
            : 0;

        for (size_t i = searchStart; i < energyContour.size(); ++i)
        {
            if (energyContour[i] < threshold)
            {
                return Duration_t{static_cast<int64_t>(i) * windowSizeMs};
            }
        }

        // Fallback: return 85% of track duration
        return Duration_t{static_cast<int64_t>(trackDuration.count() * (1.0f - FALLBACK_PERCENTAGE))};
    }

    namespace
    {
        EnergyAnalysisResult failedWith(EnergyAnalysisFailure failure)
        {
            EnergyAnalysisResult result;
            result.failure = failure;
            return result;
        }
    } // namespace

    EnergyAnalysisResult EnergyAnalyzer::analyzeReader(
        juce::AudioFormatReader &reader, std::vector<unsigned char> *waveformBlobOut, const std::atomic<bool> *shouldCancel)
    {
        EnergyAnalysisResult result;
        if (waveformBlobOut != nullptr)
        {
            waveformBlobOut->clear();
        }

        // The header's numbers, checked as the types the reader holds them in, before any of them is
        // converted or multiplied. Written so that a rate that is not a number fails the first test.
        const int64_t numSamples = reader.lengthInSamples;
        const double sampleRate = reader.sampleRate;
        if (!(sampleRate >= MIN_SAMPLE_RATE && sampleRate <= MAX_SAMPLE_RATE) || reader.numChannels < 1 || reader.numChannels > MAX_CHANNELS ||
            numSamples <= 0 || static_cast<double>(numSamples) > sampleRate * MAX_ANALYSIS_SECONDS)
        {
            spdlog::warn(
                "EnergyAnalyzer: Not analyzed, outside the supported range ({} samples, {} channels, {} Hz)", numSamples, reader.numChannels, sampleRate);
            return failedWith(EnergyAnalysisFailure::Unsupported);
        }
        const int numChannels = static_cast<int>(reader.numChannels);
        const int samplesPerWindow = static_cast<int>(sampleRate * WINDOW_SIZE_SECONDS);

        const Duration_t trackDuration{static_cast<int64_t>((numSamples * 1000.0) / sampleRate)};

        // The waveform is built from the same blocks the energy is summed from. The thumbnail takes a
        // format manager and a cache because its constructor wants them; fed by addBlock, it uses neither.
        // Only built when a waveform is wanted: the cache starts a thread of its own.
        struct WaveformBuilder
        {
            juce::AudioFormatManager unusedFormats;
            juce::AudioThumbnailCache unusedCache{1};
            juce::AudioThumbnail thumbnail{WAVEFORM_SAMPLES_PER_POINT, unusedFormats, unusedCache};
        };
        std::optional<WaveformBuilder> waveform;
        if (waveformBlobOut != nullptr)
        {
            // reset() allocates the whole waveform at once, from the length the header states.
            const int64_t waveformBytes = (numSamples / WAVEFORM_SAMPLES_PER_POINT + 1) * numChannels * 2;
            if (waveformBytes > MAX_WAVEFORM_BYTES)
            {
                spdlog::warn(
                    "EnergyAnalyzer: Not analyzed, its waveform would take {} bytes ({} samples, {} channels)", waveformBytes, numSamples, numChannels);
                return failedWith(EnergyAnalysisFailure::Unsupported);
            }
            waveform.emplace();
            waveform->thumbnail.reset(numChannels, sampleRate, static_cast<juce::int64>(numSamples));
        }

        // One RMS value per window of WINDOW_SIZE_SECONDS; the last window may be shorter.
        std::vector<float> contour;
        contour.reserve(static_cast<size_t>((numSamples + samplesPerWindow - 1) / samplesPerWindow));
        double windowSumSquared = 0.0;
        int windowFill = 0;
        const auto closeWindow = [&]
        {
            contour.push_back(static_cast<float>(std::sqrt(windowSumSquared / (static_cast<double>(windowFill) * numChannels))));
            windowSumSquared = 0.0;
            windowFill = 0;
        };

        // One block at a time: the memory this needs does not grow with the length of the file.
        juce::AudioBuffer<float> block{numChannels, STREAM_BLOCK_SAMPLES};
        for (int64_t position = 0; position < numSamples; position += STREAM_BLOCK_SAMPLES)
        {
            if (shouldCancel != nullptr && shouldCancel->load())
            {
                return failedWith(EnergyAnalysisFailure::Cancelled);
            }

            const int count = static_cast<int>(std::min<int64_t>(STREAM_BLOCK_SAMPLES, numSamples - position));
            // Cleared first, because the block is reused: a reader that reaches the end of the audio
            // before the length it advertised can report success and leave the rest of the block as it
            // was (JUCE's CoreAudio reader does), and that rest would be the previous block's samples.
            block.clear(0, count);
            // A reader can open a file and still fail to decode it. Summing the block anyway would store
            // an analysis of whatever the buffer held.
            if (!reader.read(&block, 0, count, position, true, true))
            {
                spdlog::warn("EnergyAnalyzer: Decoding failed at sample {} of {}", position, numSamples);
                return failedWith(EnergyAnalysisFailure::ReadFailed);
            }

            if (waveform.has_value())
            {
                waveform->thumbnail.addBlock(static_cast<juce::int64>(position), block, 0, count);
            }

            for (int offset = 0; offset < count;)
            {
                const int take = std::min(count - offset, samplesPerWindow - windowFill);
                for (int ch = 0; ch < numChannels; ++ch)
                {
                    const float *channelData = block.getReadPointer(ch) + offset;
                    for (int i = 0; i < take; ++i)
                    {
                        const float sample = channelData[i];
                        windowSumSquared += sample * sample;
                    }
                }
                windowFill += take;
                offset += take;
                if (windowFill == samplesPerWindow)
                {
                    closeWindow();
                }
            }
        }
        if (windowFill > 0)
        {
            closeWindow();
        }

        // A cancel during the last block's read, which the check at the top of the loop does not see.
        if (shouldCancel != nullptr && shouldCancel->load())
        {
            return failedWith(EnergyAnalysisFailure::Cancelled);
        }

        // Normalize by peak RMS
        const float maxRms = *std::max_element(contour.begin(), contour.end());
        if (maxRms > 0.0f)
        {
            for (float &value : contour)
            {
                value /= maxRms;
            }
        }
        result.energyContour = std::move(contour);

        const int windowSizeMs = WINDOW_SIZE_SECONDS * 1000;
        result.phraseBoundaries = detectPhraseBoundaries(result.energyContour, windowSizeMs);
        result.introEnd = calculateIntroEnd(result.energyContour, windowSizeMs, trackDuration);
        result.outroStart = calculateOutroStart(result.energyContour, windowSizeMs, trackDuration);
        result.analysisTimestamp = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        result.isValid = true;

        spdlog::debug("EnergyAnalyzer: contour size={}, phrases={}, intro_end={}ms, outro_start={}ms",
            result.energyContour.size(),
            result.phraseBoundaries.size(),
            result.introEnd.count(),
            result.outroStart.count());

        if (waveform.has_value())
        {
            juce::MemoryOutputStream stream;
            waveform->thumbnail.saveTo(stream);
            const auto *data = static_cast<const unsigned char *>(stream.getData());
            waveformBlobOut->assign(data, data + stream.getDataSize());
        }

        return result;
    }

    EnergyAnalysisResult EnergyAnalyzer::analyzeFile(
        const std::filesystem::path &filepath, std::vector<unsigned char> *waveformBlobOut, const std::atomic<bool> *shouldCancel)
    {
        if (waveformBlobOut != nullptr)
        {
            waveformBlobOut->clear();
        }

        juce::AudioFormatManager formatManager;
        formatManager.registerBasicFormats();

        juce::File audioFile{ui::jucePathFromFs(filepath)};
        if (!audioFile.existsAsFile())
        {
            spdlog::error("EnergyAnalyzer: Audio file does not exist: {}", pathToString(filepath));
            return failedWith(EnergyAnalysisFailure::FileMissing);
        }

        std::unique_ptr<juce::AudioFormatReader> reader(formatManager.createReaderFor(audioFile));
        if (!reader)
        {
            spdlog::error("EnergyAnalyzer: Could not create audio format reader for: {}", pathToString(filepath));
            return failedWith(EnergyAnalysisFailure::OpenFailed);
        }

        spdlog::info("EnergyAnalyzer: Analyzing '{}' ({} samples)", pathToString(filepath.filename()), reader->lengthInSamples);
        return analyzeReader(*reader, waveformBlobOut, shouldCancel);
    }

    bool EnergyAnalyzer::hasValidCachedData(const TrackInfo& trackInfo)
    {
        // Require both JSON data AND intro/outro columns to be populated
        // This catches legacy rows where JSON exists but intro/outro are NULL
        if (trackInfo.beat_locations_json.empty())
            return false;

        if (!trackInfo.intro_end.has_value() || !trackInfo.outro_start.has_value())
            return false;

        auto cached = getCachedData(trackInfo);
        return cached.has_value() && cached->isValid;
    }

    std::optional<EnergyAnalysisResult> EnergyAnalyzer::getCachedData(const TrackInfo& trackInfo)
    {
        if (trackInfo.beat_locations_json.empty())
            return std::nullopt;

        // Require intro/outro to be present for valid cached data
        if (!trackInfo.intro_end.has_value() || !trackInfo.outro_start.has_value())
            return std::nullopt;

        auto result = EnergyAnalysisResult::fromJsonString(trackInfo.beat_locations_json);
        if (result && result->isValid)
        {
            // Populate intro/outro from the authoritative track info columns
            result->introEnd = *trackInfo.intro_end;
            result->outroStart = *trackInfo.outro_start;
        }

        return result;
    }

} // namespace jucyaudio::database::background_tasks
