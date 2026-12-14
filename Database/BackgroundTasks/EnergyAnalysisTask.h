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

#include <Database/BackgroundTasks/EnergyAnalyzer.h>
#include <Database/Includes/ILongRunningTask.h>
#include <Database/Includes/TrackInfo.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <vector>

namespace jucyaudio::database::background_tasks
{
    struct EnergyAnalysisTaskTestAccess;

    /**
     * @brief Long-running task that prepares track analysis caches before mix creation.
     *
     * This task ensures energy analysis data exists and opportunistically populates
     * waveform cache data so the mix editor avoids a second decode pass later.
     * It shows progress to the user and can be cancelled.
     *
     * Several tracks are analyzed at once, on up to sixteen worker threads (#195, #251). The database writes and
     * the progress reports stay on the thread that runs the task, in the order of the tracks.
     */
    class EnergyAnalysisTask final : public database::ILongRunningTask
    {
        // The self test replaces the analysis, sets the worker count, and makes a worker start fail.
        friend struct EnergyAnalysisTaskTestAccess;

    public:
        /**
         * @brief Construct a task to prepare caches for the given tracks.
         * @param tracks The tracks to potentially process (only missing data is processed)
         */
        explicit EnergyAnalysisTask(const std::vector<database::TrackInfo>& tracks);

        /**
         * @brief Run the analysis task.
         * @param progressCb Callback to report progress (0-100)
         * @param completionCb Callback when task completes
         * @param shouldCancel Atomic flag to check for cancellation
         */
        void run(database::ProgressCallback progressCb,
                 database::CompletionCallback completionCb,
                 std::atomic<bool>& shouldCancel) override;

        /**
         * @brief Get the number of tracks that needed analysis.
         */
        int getTracksAnalyzedCount() const { return m_tracksAnalyzedCount; }

        /**
         * @brief Check if the task completed successfully (not cancelled/failed).
         */
        bool wasSuccessful() const { return m_wasSuccessful; }

    private:
        void runInternal(database::ProgressCallback progressCb, database::CompletionCallback completionCb, std::atomic<bool> &shouldCancel);

        std::vector<database::TrackInfo> m_tracks;
        int m_tracksAnalyzedCount = 0;
        bool m_wasSuccessful = false;

        // What a worker calls for one track. Only the self test replaces it.
        std::function<EnergyAnalysisResult(const std::filesystem::path &, std::vector<unsigned char> *, const std::atomic<bool> *)> m_analyze{
            &EnergyAnalyzer::analyzeFile};
        // Overrides the default worker count when non-zero. Only the self test sets it.
        unsigned int m_workerCount{0};
        // Called before each worker thread is started, with its index. Only the self test sets it, to make a
        // start fail the way std::thread's constructor can.
        std::function<void(size_t)> m_beforeWorkerStart{[](size_t) {}};
    };

} // namespace jucyaudio::database::background_tasks
