#pragma once

#include <Database/Includes/ILongRunningTask.h>
#include <Database/TrackLibrary.h>
#include <Utils/AssortedUtils.h>
#include <filesystem>
#include <functional>
#include <juce_events/juce_events.h>
#include <spdlog/spdlog.h>
#include <string>

namespace jucyaudio
{
    namespace ui
    {
        /// @brief Restores a library from a backup, as a task for TaskDialog.
        ///
        /// The worker thread does only the half of the restore that leaves the library object alone
        /// (TrackLibrary::writeBackupIntoLibrary). Closing and reopening the library belongs to the message
        /// thread (#158), and that is what @p afterWrite is for: it is posted to the message thread after every
        /// write that committed. Posted by the task itself and not left to TaskDialog's completion callback,
        /// which is discarded when the dialog is closed with its title-bar button while the task runs - the
        /// write would still commit, and nothing would reopen the library on what was written (#113).
        class DatabaseRestoreTask final : public database::ILongRunningTask
        {
        public:
            /// @param afterWrite Runs on the message thread once the backup is in the database. It must not
            ///        assume the dialog, or anything else that may be gone by then, still exists.
            DatabaseRestoreTask(database::TrackLibrary &library, const std::filesystem::path &backup, std::function<void()> afterWrite)
                : ILongRunningTask{"Restoring Database from Backup", false},
                  m_library{library},
                  m_backupPath{backup},
                  m_afterWrite{std::move(afterWrite)}
            {
            }

            void run(database::ProgressCallback progressCb, database::CompletionCallback completionCb, std::atomic<bool> & /*shouldCancel*/) override
            {
                spdlog::info("Restoring database from backup: {}", pathToString(m_backupPath));
                progressCb(10, "Restoring database...");

                // On failure the database is unchanged and the library was never closed (#113).
                std::string error;
                if (std::as_const(m_library).writeBackupIntoLibrary(m_backupPath, error))
                {
                    juce::MessageManager::callAsync(m_afterWrite);
                    progressCb(100, "Restore complete.");
                    completionCb(true, "Database restored successfully.");
                }
                else
                {
                    completionCb(false, "Restore failed: " + error);
                }
            }

        private:
            database::TrackLibrary &m_library;
            std::filesystem::path m_backupPath;
            std::function<void()> m_afterWrite;
        };
    } // namespace ui
} // namespace jucyaudio
