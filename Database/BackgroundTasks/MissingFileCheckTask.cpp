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

#include <Database/BackgroundTasks/MissingFileCheckTask.h>

#include <Database/TrackLibrary.h>
#include <Utils/AssortedUtils.h>

#include <spdlog/spdlog.h>

#include <format>

namespace jucyaudio
{
    namespace database
    {
        namespace background_tasks
        {
            MissingFileCheckTask::MissingFileCheckTask(std::vector<WorkItem> items, OnFinished onFinished, Lookup lookup)
                : ILongRunningTask{"Checking Files", true}, // cancellable
                  m_items{std::move(items)},
                  m_onFinished{std::move(onFinished)},
                  m_lookup{std::move(lookup)}
            {
                spdlog::info("[MissingFileCheck] Created for {} track(s)", m_items.size());
            }

            MissingFileCheckTask::Found MissingFileCheckTask::classify(std::filesystem::file_status status, const std::error_code &ec)
            {
                if (std::filesystem::exists(status))
                {
                    return Found::Present;
                }
                // not_found without an error is what the standard allows a library to report for a file that is
                // not there; the two conditions are what the libraries report with one.
                const bool absent = !ec || ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory;
                return status.type() == std::filesystem::file_type::not_found && absent ? Found::Absent : Found::Unknown;
            }

            bool MissingFileCheckTask::fileIsThere(const std::filesystem::path &path, std::error_code &ec)
            {
                const auto status = std::filesystem::status(path, ec);
                const auto found = classify(status, ec);
                if (found != Found::Unknown)
                {
                    ec.clear();
                }
                else if (!ec)
                {
                    ec = std::make_error_code(std::errc::io_error);
                }
                return found == Found::Present;
            }

            void MissingFileCheckTask::run(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel)
            {
                // Fires on every way out of this function, including the early returns below. Changes are
                // committed a batch at a time, so an abandoned run still leaves the database changed, and
                // whoever is showing those rows needs to hear about it even when the dialog that started
                // this is already gone.
                struct FinishedNotifier final
                {
                    const OnFinished &callback;
                    ~FinishedNotifier()
                    {
                        if (callback)
                        {
                            callback();
                        }
                    }
                } notifier{m_onFinished};

                if (m_items.empty())
                {
                    completionCb(true, "No tracks to check.");
                    return;
                }

                auto &db = theTrackLibrary.getTrackDatabase();

                // The flags that have to change are written a batch at a time, one transaction each. One
                // transaction per track waited for the disk once per track, about 1 ms: a drive plugged back in
                // with 10,000 flagged tracks took ten seconds of commits (#140). Fifty for the reason the scanner
                // has (#134): little is gained beyond it, and a batch holds the connection for a few milliseconds.
                constexpr size_t writeBatchSize{50};
                std::vector<std::pair<TrackId, bool>> pendingChanges;
                pendingChanges.reserve(writeBatchSize);
                // False when the batch could not be written; the run has then reported its failure and ends.
                const auto writePendingChanges = [&]()
                {
                    const auto result = db.setTrackPathsMissing(pendingChanges);
                    if (!result.isOk())
                    {
                        spdlog::error("[MissingFileCheck] Failed to update {} track(s): {}", pendingChanges.size(), result.errorMessage);
                        completionCb(false, std::format("Could not update {} track(s): {}", pendingChanges.size(), result.errorMessage));
                        return false;
                    }
                    pendingChanges.clear();
                    return true;
                };

                for (size_t i = 0; i < m_items.size(); ++i)
                {
                    if (shouldCancel.load())
                    {
                        // Whatever was found before the cancel is written: each track is its own independent
                        // update, so stopping half way leaves the database consistent, just less complete
                        // than asked for.
                        if (writePendingChanges())
                        {
                            completionCb(false, std::format("Cancelled after {} of {} track(s).", i, m_items.size()));
                        }
                        return;
                    }

                    const auto &item = m_items[i];

                    if (progressCb)
                    {
                        // Named rather than counted: if a lookup hangs, the user needs to see on what.
                        // pathToString, not path::string(): the narrow form of a Windows path is not
                        // UTF-8 and throws on characters the active code page cannot represent.
                        progressCb(static_cast<int>((i * 100) / m_items.size()), std::format("Checking {}", pathToString(item.path.filename())));
                    }

                    std::error_code ec;
                    const bool onDisk = m_lookup ? m_lookup(item.path, ec) : fileIsThere(item.path, ec);
                    if (ec)
                    {
                        // The lookup did not find out. A file that is there but could not be asked about - no
                        // permission on a folder above it, an I/O error, a network connection that dropped - was
                        // flagged missing (#189). A file or a path that is not there is not an error and does not
                        // come this way. The flag stays as it was.
                        ++m_uncheckedCount;
                        spdlog::warn("[MissingFileCheck] Track {} ({}) could not be checked, its flag is left as it is: {} ({})",
                            item.trackId,
                            item.filename,
                            ec.message(),
                            pathToString(item.path));
                        continue;
                    }

                    if (onDisk == !item.wasMissing)
                    {
                        // Already says what the disk says. Nothing to write - and on a selection of a few
                        // thousand tracks, not writing is most of the work avoided.
                        m_stillMissingCount += item.wasMissing ? 1 : 0;
                        continue;
                    }

                    // What was found on disk, logged when it is found. Not "flag cleared": the write comes with
                    // the batch, and a batch that cannot be written ends the run as a failure, which is logged
                    // where it happens. The counts are ahead of the write in the same way and are only read after
                    // a success.
                    if (onDisk)
                    {
                        ++m_recoveredCount;
                        spdlog::info("[MissingFileCheck] Track {} ({}) is back on disk.", item.trackId, item.filename);
                    }
                    else
                    {
                        ++m_newlyMissingCount;
                        spdlog::warn("[MissingFileCheck] Track {} ({}) is gone: {}", item.trackId, item.filename, pathToString(item.path));
                    }
                    pendingChanges.emplace_back(item.trackId, !onDisk);
                    if (pendingChanges.size() >= writeBatchSize && !writePendingChanges())
                    {
                        return;
                    }
                }

                if (!writePendingChanges())
                {
                    return;
                }

                auto summary = std::format("{} {} track(s): {} recovered, {} newly missing, {} still missing.",
                    m_uncheckedCount > 0 ? "Attempted to check" : "Checked",
                    m_items.size(),
                    m_recoveredCount,
                    m_newlyMissingCount,
                    m_stillMissingCount);
                if (m_uncheckedCount > 0)
                {
                    summary += std::format(" {} could not be checked.", m_uncheckedCount);
                }
                spdlog::info("[MissingFileCheck] {}", summary);
                completionCb(true, summary);
            }

        } // namespace background_tasks
    } // namespace database
} // namespace jucyaudio
