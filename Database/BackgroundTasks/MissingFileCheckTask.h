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

#include <Database/Includes/ILongRunningTask.h>
#include <Database/Includes/TrackInfo.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace jucyaudio
{
    namespace database
    {
        namespace background_tasks
        {
            /**
             * @brief Re-checks whether specific tracks' files are on disk, and fixes is_missing.
             *
             * The library scan is the other way to correct this flag, but it walks entire roots. This
             * exists for the case where you already know which tracks you fixed and want to say so -
             * plugged a drive back in, moved a folder back - without a full rescan.
             *
             * Deliberately narrow: it answers "is the file where the database says it is" and nothing
             * more. It does not re-read tags, durations or anything else about the file, because writing
             * those back needs an update that touches only the columns a scan owns, and no such
             * operation exists yet - saveTrackInfo's UPDATE writes every column, so it would flatten
             * BPM, energy analysis, ratings and play history with defaults.
             *
             * A background task rather than an inline loop for the usual reason: a single exists()
             * against a disconnected network path can block for an OS-level timeout, and this is
             * precisely the situation where that is likely.
             */
            class MissingFileCheckTask final : public ILongRunningTask
            {
            public:
                /// @brief One track to check, with everything the worker needs already worked out.
                ///
                /// The path is resolved by the caller rather than in run(), because
                /// TrackInfo::reconstructFullPath() reads the library's folder cache, and that is not for
                /// a worker thread to touch. Everything here is a plain value for the same reason.
                struct WorkItem final
                {
                    TrackId trackId{0};
                    std::filesystem::path path;
                    std::string filename;  ///< For log messages; a bare id sends the reader to SQL.
                    bool wasMissing{false};
                };

                /// @brief Runs when the check finishes, whatever the reason - completed, cancelled, or
                /// the dialog dismissed underneath it. Called on the worker thread, so marshal to the
                /// message thread before touching anything that belongs to it.
                ///
                /// Needed because changes are committed as the check goes, a batch at a time, so even an
                /// abandoned run can leave the database changed. TaskDialog discards its own completion callback when its window
                /// is closed with the title-bar button, which would leave those rows corrected in the
                /// database but stale on screen.
                using OnFinished = std::function<void()>;

                /// @brief Says whether a file exists, or sets `ec` when that could not be found out.
                /// fileIsThere unless the self test supplies another: it cannot make the file system fail on
                /// demand.
                using Lookup = std::function<bool(const std::filesystem::path &, std::error_code &)>;

                /// What a lookup found out about a file.
                enum class Found
                {
                    Present,
                    Absent,  ///< The file, or a folder on the way to it, is not there.
                    Unknown, ///< The lookup failed: nothing is known about the file.
                };

                /// @brief Reads the answer of std::filesystem::status(path, ec).
                ///
                /// Not std::filesystem::exists(path, ec): that answers "not there" for every failure the
                /// library files under "not found" and clears the error, and with MSVC those include a network
                /// name that went away while it was asked (ERROR_NETNAME_DELETED) and a server that cannot be
                /// reached. Absent is only what the error itself says is absent: no such file or directory, or a
                /// path component that is not a directory.
                static Found classify(std::filesystem::file_status status, const std::error_code &ec);

                /// @brief The lookup a check uses. True if the file is there; `ec` is set if and only if that
                /// could not be found out.
                static bool fileIsThere(const std::filesystem::path &path, std::error_code &ec);

                /// @param items The tracks to check. Build these on the message thread.
                /// @param onFinished Optional; see above.
                /// @param lookup Optional; see above.
                explicit MissingFileCheckTask(std::vector<WorkItem> items, OnFinished onFinished = nullptr, Lookup lookup = nullptr);

                void run(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel) override;

                /// @brief Tracks that were flagged missing and whose file has come back.
                int getRecoveredCount() const
                {
                    return m_recoveredCount;
                }

                /// @brief Tracks that were not flagged and whose file is gone.
                int getNewlyMissingCount() const
                {
                    return m_newlyMissingCount;
                }

                /// @brief Tracks that were already flagged and whose file is still gone.
                int getStillMissingCount() const
                {
                    return m_stillMissingCount;
                }

                /// @brief Tracks whose file could not be looked up (no permission, an I/O error). Their flag is
                /// left as it was.
                int getUncheckedCount() const
                {
                    return m_uncheckedCount;
                }

            private:
                std::vector<WorkItem> m_items;
                OnFinished m_onFinished;
                Lookup m_lookup;
                int m_recoveredCount{0};
                int m_newlyMissingCount{0};
                int m_stillMissingCount{0};
                int m_uncheckedCount{0};
            };

        } // namespace background_tasks
    } // namespace database
} // namespace jucyaudio
