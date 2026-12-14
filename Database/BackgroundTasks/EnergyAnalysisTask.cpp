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

#include <Database/BackgroundTasks/EnergyAnalysisTask.h>
#include <Database/BackgroundTasks/EnergyAnalyzer.h>
#include <Database/TrackLibrary.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <spdlog/spdlog.h>
#include <system_error>
#include <thread>

namespace jucyaudio::database::background_tasks
{
    EnergyAnalysisTask::EnergyAnalysisTask(const std::vector<database::TrackInfo>& tracks)
        : ILongRunningTask{"Analyzing tracks for smart transitions", true},
          m_tracks{tracks}
    {
    }

    void EnergyAnalysisTask::run(database::ProgressCallback progressCb,
                                  database::CompletionCallback completionCb,
                                  std::atomic<bool>& shouldCancel)
    {
        // An exception that left run() would leave the task's thread and end the application. The workers
        // are stopped and joined while it unwinds out of runInternal.
        try
        {
            runInternal(progressCb, completionCb, shouldCancel);
        }
        catch (const std::exception &e)
        {
            spdlog::error("EnergyAnalysisTask: Exception during analysis: {}", e.what());
            m_wasSuccessful = false;
            completionCb(false, std::string{"Analysis failed: "} + e.what());
        }
    }

    void EnergyAnalysisTask::runInternal(database::ProgressCallback progressCb,
                                          database::CompletionCallback completionCb,
                                          std::atomic<bool>& shouldCancel)
    {
        struct WorkItem
        {
            const database::TrackInfo* track{nullptr};
            bool needsEnergy{false};
            bool needsWaveform{false};
        };

        // First, identify which tracks need processing
        std::vector<WorkItem> tracksToProcess;
        auto& db = theTrackLibrary;
        for (const auto& track : m_tracks)
        {
            const bool needsEnergy = !EnergyAnalyzer::hasValidCachedData(track);

            std::vector<unsigned char> cachedWaveform;
            const bool hasWaveform = db.loadWaveform(track.trackId, cachedWaveform).isOk() && !cachedWaveform.empty();
            const bool needsWaveform = !hasWaveform;

            if (needsEnergy || needsWaveform)
            {
                tracksToProcess.push_back(WorkItem{&track, needsEnergy, needsWaveform});
            }
        }

        if (tracksToProcess.empty())
        {
            spdlog::info("EnergyAnalysisTask: All {} tracks already have cached energy + waveform data", m_tracks.size());
            progressCb(100, "All tracks already processed");
            m_wasSuccessful = true;
            completionCb(true, "Ready to create mix");
            return;
        }

        m_tracksAnalyzedCount = 0;
        int waveformsCachedCount = 0;
        const int totalToProcess = static_cast<int>(tracksToProcess.size());

        // Measured in #251 on 32 MP3s (290 MB, 32 logical cores, warm cache): 4 workers = 4.46 s, 8 = 3.12 s,
        // 12 = 2.82 s, 16 = 2.49 s, 24 = 2.35 s, 32 = 2.08 s. Cap at 16 (and leave at least one logical thread
        // free when hardware_concurrency > 1) so UI progress/cancel stays responsive and in-flight waveforms stay bounded.
        const unsigned int hw = std::thread::hardware_concurrency();
        const unsigned int defaultWorkers = std::clamp(hw > 1u ? hw - 1u : 1u, 1u, 16u);
        const unsigned int workersWanted = m_workerCount > 0 ? m_workerCount : defaultWorkers;
        const size_t workerCount = std::min<size_t>(workersWanted, tracksToProcess.size());
        spdlog::info("EnergyAnalysisTask: Need to process {} of {} tracks, on {} worker thread(s)",
                     tracksToProcess.size(), m_tracks.size(), workerCount);

        // A worker fills the slot of the track it analyzed; this thread empties the slots in track order.
        // A worker claims a track only while fewer than workerCount tracks are claimed and not yet stored,
        // so a slow track holds back the others instead of letting every waveform of the selection pile
        // up behind it: an eight-hour file has a waveform of about 10 MB.
        struct Outcome
        {
            EnergyAnalysisResult result;
            std::vector<unsigned char> waveform;
        };
        std::vector<std::optional<Outcome>> outcomes(tracksToProcess.size());
        std::mutex outcomesMutex;
        std::condition_variable changed; // a slot filled, a slot stored, or the workers told to stop
        size_t nextTrack{0};             // the next track to claim; under outcomesMutex
        size_t storedTracks{0};          // the slots this thread has taken; under outcomesMutex

        // Reserved, so adding a worker never reallocates: a thread that started is in the vector before the
        // next one is attempted.
        std::vector<std::thread> workers;
        workers.reserve(workerCount);

        // The workers stop after their current track, which a cancel ends early, and are joined. Every
        // report of the end calls this first: once the task says it is done, the dialog can be closed,
        // and closing it joins the task's thread on the message thread, which must not then wait for a
        // decode. The guard does the same for whatever else leaves this function - an exception - so that
        // no joinable thread is destroyed, which calls std::terminate (#160).
        std::atomic<bool> stopWorkers{false};
        const auto stopAndJoinWorkers = [&]
        {
            stopWorkers = true;
            changed.notify_all();
            for (auto &thread : workers)
            {
                if (thread.joinable())
                {
                    thread.join();
                }
            }
        };
        struct JoinWorkersOnExit
        {
            const std::function<void()> stopAndJoin;
            ~JoinWorkersOnExit()
            {
                stopAndJoin();
            }
        } joinWorkersOnExit{stopAndJoinWorkers};

        for (size_t i = 0; i < workerCount; ++i)
        {
            try
            {
                m_beforeWorkerStart(i);
                workers.emplace_back(
                    [&]
                    {
                        while (true)
                        {
                            size_t index{0};
                            {
                                // The cancel flag is set without a notification, so the wait looks at it every 50 ms.
                                std::unique_lock lock{outcomesMutex};
                                while (nextTrack < tracksToProcess.size() && nextTrack >= storedTracks + workerCount && !shouldCancel && !stopWorkers)
                                {
                                    changed.wait_for(lock, std::chrono::milliseconds{50});
                                }
                                if (nextTrack >= tracksToProcess.size() || shouldCancel || stopWorkers)
                                {
                                    break;
                                }
                                index = nextTrack++;
                            }
                            const auto &item = tracksToProcess[index];

                            // One pass over the file gives both the energy and the waveform. An exception
                            // leaving a worker thread would end the application: it is a failed analysis.
                            Outcome outcome;
                            try
                            {
                                const auto filepath = item.track->reconstructFullPath();
                                outcome.result = m_analyze(filepath, item.needsWaveform ? &outcome.waveform : nullptr, &shouldCancel);
                            }
                            catch (const std::exception &e)
                            {
                                spdlog::warn("EnergyAnalysisTask: Exception analyzing track {}: {}", item.track->trackId, e.what());
                                outcome = Outcome{};
                            }
                            catch (...)
                            {
                                spdlog::warn("EnergyAnalysisTask: Unknown exception analyzing track {}", item.track->trackId);
                                outcome = Outcome{};
                            }

                            {
                                std::lock_guard lock{outcomesMutex};
                                outcomes[index] = std::move(outcome);
                            }
                            changed.notify_all();
                        }
                    });
            }
            catch (const std::system_error &e)
            {
                // The workers share one list, so the ones that started still analyze every track.
                spdlog::warn("EnergyAnalysisTask: started {} of {} worker threads: {}", workers.size(), workerCount, e.what());
                break;
            }
        }
        if (workers.empty())
        {
            m_wasSuccessful = false;
            completionCb(false, "Energy analysis could not start a worker thread.");
            return;
        }

        const auto reportCancelled = [&]
        {
            stopAndJoinWorkers();
            spdlog::info("EnergyAnalysisTask: Cancelled by user after {} tracks", m_tracksAnalyzedCount);
            m_wasSuccessful = false;
            completionCb(false, "Analysis cancelled");
        };

        for (size_t i = 0; i < tracksToProcess.size(); ++i)
        {
            if (shouldCancel.load())
            {
                reportCancelled();
                return;
            }

            const auto& item = tracksToProcess[i];
            const auto& trackInfo = *item.track;
            const int progressPercent = static_cast<int>((i * 100) / totalToProcess);

            progressCb(progressPercent, "Processing: " + trackInfo.filename);

            // The cancel flag is set without a notification, so the wait looks at it every 50 ms.
            std::optional<Outcome> outcome;
            {
                std::unique_lock lock{outcomesMutex};
                while (!outcomes[i].has_value() && !shouldCancel.load())
                {
                    changed.wait_for(lock, std::chrono::milliseconds{50});
                }
                outcome = std::move(outcomes[i]);
                outcomes[i].reset();
                storedTracks = i + 1;
            }
            changed.notify_all();

            // A cancel during this track: the analyzer stopped part-way, so what it returned is not a
            // failed analysis and nothing of it is stored.
            if (shouldCancel.load())
            {
                reportCancelled();
                return;
            }

            const auto &result = outcome->result;
            const auto &waveformBlob = outcome->waveform;

            if (item.needsEnergy)
            {
                if (result.isValid)
                {
                    // Store the analysis results in the database
                    const auto jsonStr = result.toJson().dump();
                    auto dbResult = db.getTrackDatabase().updateTrackEnergyData(
                        trackInfo.trackId, result.introEnd, result.outroStart, jsonStr);

                    if (dbResult.isOk())
                    {
                        spdlog::debug("EnergyAnalysisTask: Stored energy data for track {} (intro={}ms, outro={}ms)",
                                      trackInfo.trackId, result.introEnd.count(), result.outroStart.count());
                        ++m_tracksAnalyzedCount;
                    }
                    else
                    {
                        spdlog::warn("EnergyAnalysisTask: Failed to store energy data for track {}: {}",
                                     trackInfo.trackId, dbResult.errorMessage);
                    }
                }
                else
                {
                    spdlog::warn("EnergyAnalysisTask: Failed to analyze track {} ({})",
                                 trackInfo.trackId, trackInfo.filename);
                    // Continue with other tracks - mix creation will use fallback for this one
                }
            }

            if (item.needsWaveform)
            {
                if (!waveformBlob.empty())
                {
                    auto waveformSaveResult = db.saveWaveform(trackInfo.trackId, waveformBlob);
                    if (waveformSaveResult.isOk())
                    {
                        ++waveformsCachedCount;
                        spdlog::debug("EnergyAnalysisTask: Cached waveform for track {} ({} bytes)",
                                      trackInfo.trackId, waveformBlob.size());
                    }
                    else
                    {
                        spdlog::warn("EnergyAnalysisTask: Failed to cache waveform for track {}: {}",
                                     trackInfo.trackId, waveformSaveResult.errorMessage);
                    }
                }
                else
                {
                    spdlog::warn("EnergyAnalysisTask: Waveform blob generation failed for track {} ({})",
                                 trackInfo.trackId, trackInfo.filename);
                }
            }
        }

        stopAndJoinWorkers(); // all tracks are stored, so the workers have nothing left to claim
        progressCb(100, "Processing complete");

        const std::string resultMsg =
            "Analyzed " + std::to_string(m_tracksAnalyzedCount) + " tracks, cached " +
            std::to_string(waveformsCachedCount) + " waveforms";
        spdlog::info("EnergyAnalysisTask: {}", resultMsg);
        m_wasSuccessful = true;
        completionCb(true, resultMsg);
    }

} // namespace jucyaudio::database::background_tasks
