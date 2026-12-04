#pragma once

#include <Database/Includes/IAlbumManager.h>
#include <Database/Includes/ILongRunningTask.h>
#include <Database/Includes/IMarkerManager.h>
#include <Database/Includes/IMixManager.h>
#include <Database/Includes/INavigationNode.h>
#include <Database/Includes/ITrackDatabase.h>
#include <Database/Includes/IWorkingSetManager.h>
#include <Database/Includes/TrackInfo.h>
#include <Database/Includes/TrackQueryArgs.h>
#include <Database/Sqlite/SqliteTrackDatabase.h>
#include <Database/TrackScanner.h>
#include <chrono>
#include <filesystem>
#include <functional> // For std::filesystem::path
#include <map>
#include <memory> // For std::unique_ptr
#include <spdlog/spdlog.h>
#include <string>
#include <thread>
#include <vector>

// Forward declare Juce types if we use them for callbacks to UI,
// but the core engine functions won't take/return them directly.
// For now, let's keep it Juce-free in this header for the engine part.
// Callbacks will be std::function.

namespace jucyaudio
{
    namespace database
    {
        class TrackLibrary final
        {
        public:
            TrackLibrary();
            ~TrackLibrary();

            // Non-copyable
            TrackLibrary(const TrackLibrary &) = delete;
            TrackLibrary &operator=(const TrackLibrary &) = delete;
            // Movable (if needed, though for a central engine, maybe not)
            TrackLibrary(TrackLibrary &&) = delete;
            TrackLibrary &operator=(TrackLibrary &&) = delete;

            // Initialization
            // Takes the path where the SQLite database file should be located/created.
            // Returns true on success, false on failure.
            bool initialise(const std::filesystem::path &databaseFilePath);
            void shutdown(); // Closes DB, cleans up resources

            /// @brief Starts the album pass (IFolderDatabase::discoverAlbums) on a worker thread: at startup, once
            /// the main window is up (#73). shutdown() waits for it first, so a close and reopen - a restore - never
            /// overlaps it. Call on the thread that owns the library, as shutdown() is.
            void startAlbumDiscovery();

            /// @brief Waits for the pass startAlbumDiscovery() started, if any. Part of shutdown(); public for the
            /// application's own shutdown, which runs before this object's static destruction.
            void waitForAlbumDiscovery();

            /// @brief Writes a copy of @p backup into the open database. The first half of a restore, and the half
            /// that may run on a worker thread: it uses connections of its own and leaves this object alone, which
            /// is why it is const. The backup is checked on a copy before the database is touched - it opens as a
            /// library, and after migration holds every table, column, index and trigger a new library has - and
            /// is then written as one SQLite transaction; the database file is never renamed or deleted.
            /// reopenAfterRestore() must follow on success: until then the caches describe the old content.
            /// @param patience How long to wait for another connection's lock on the database.
            /// @return false with @p error set when it did not; the database is then unchanged (#113).
            bool writeBackupIntoLibrary(
                const std::filesystem::path &backup, std::string &error, std::chrono::milliseconds patience = std::chrono::seconds{30}) const;

            /// @brief Closes and reopens the library on its database, rebuilding the caches. The second half of a
            /// restore. On the thread that owns the library - the message thread in the application - because
            /// everything else that uses the library there must not see it closed (#158).
            bool reopenAfterRestore(std::string &error);

            /// @brief Both halves, for a caller that owns the library on the calling thread.
            /// @return false with @p error set; the library is then open on the database it had before, unless
            ///         @p error says it could not be reopened.
            bool restoreFromBackup(const std::filesystem::path &backup, std::string &error, std::chrono::milliseconds patience = std::chrono::seconds{30});
            bool isInitialised() const
            {
                return m_isInitialised;
            }

            /// @brief The database file initialise() was given; empty before that. For a backup taken from the UI.
            const std::filesystem::path &getDatabaseFilePath() const
            {
                return m_databaseFilePath;
            }

            // --- Scanning API exposed by TrackLibrary ---
            /// @param scannedRoots If given, receives the roots that were actually walked - see
            ///        TrackScanner::scan, which states the two conditions on it: pass it empty, and
            ///        read it only when this returns true. A skipped root is not in it, and a scan
            ///        that skipped one still succeeds.
            bool scanLibrary(std::vector<FolderId> &foldersToScan,
                bool forceRescanAllFiles,
                bool removeMissingFiles,
                ProgressCallback progressCb,
                CompletionCallback completionCb,
                std::atomic<bool> *shouldCancel,
                std::unordered_set<FolderId> *scannedRoots = nullptr);

            const auto &getLastError() const
            {
                return m_lastErrorMessage;
            }

            ITrackDatabase& getTrackDatabase() const
            {
                assert(m_isInitialised);
                return m_builtinDatabase;
            }

            ITagManager *getTagManager()
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    return nullptr;
                }
                return &m_builtinDatabase.getTagManager();
            }

            const IMixManager &getMixManager() const
            {
                return m_builtinDatabase.getMixManager();
            }

            IFolderDatabase &getFolderDatabase() const
            {
                // why not check for database? Because if you ever get here, whole application state is broken anyway
                // and references are preferable to avoid repeating null checks.
                return m_builtinDatabase.getFolderDatabase();
            }

            IWorkingSetManager &getWorkingSetManager() const
            {
                return m_builtinDatabase.getWorkingSetManager();
            }
            
            IMarkerManager &getMarkerManager() const
            {
                return m_builtinDatabase.getMarkerManager();
            }

            IAlbumManager &getAlbumManager() const
            {
                return m_builtinDatabase.getAlbumManager();
            }

            ILibraryRootManager& getLibraryRootManager()
            {
                return m_builtinDatabase.getLibraryRootManager();
            }

            const ILibraryRootManager &getLibraryRootManager() const
            {
                return m_builtinDatabase.getLibraryRootManager();
            }

            
            int getTotalTrackCount(const TrackQueryArgs &baseFilters = TrackQueryArgs{}) const
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    return 0;
                }
                return m_builtinDatabase.getTotalTrackCount(baseFilters);
            }

            bool runMaintenanceTasks(std::atomic<bool> &shouldCancel)
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    return false;
                }
                return m_builtinDatabase.runMaintenanceTasks(shouldCancel);
            }
            
            bool runMaintenanceTasks(std::atomic<bool> &shouldCancel, ITrackDatabase::MaintenanceProgressCallback progressCb)
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    return false;
                }
                return m_builtinDatabase.runMaintenanceTasks(shouldCancel, progressCb);
            }

            std::optional<TrackInfo> getTrackById(TrackId trackId) const
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    return std::nullopt;
                }
                return m_builtinDatabase.getTrackById(trackId);
            }

            // Waveform Cache
            DbResult saveWaveform(TrackId trackId, const std::vector<unsigned char>& blob);
            DbResult loadWaveform(TrackId trackId, std::vector<unsigned char> &blob);

            std::vector<TrackInfo> getTracks(const TrackQueryArgs &args) const
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    return std::vector<TrackInfo>{};
                }
                return m_builtinDatabase.getTracks(args);
            }

            /// @brief The same query, reporting whether it worked. See ITrackDatabase::getTracks.
            DbResult getTracks(const TrackQueryArgs &args, std::vector<TrackInfo> &results) const
            {
                if (!m_isInitialised)
                {
                    setLastError("TrackLibrary not initialised.");
                    results.clear();
                    return DbResult::failure(DbResultStatus::ErrorConnection, "TrackLibrary not initialised.");
                }
                return m_builtinDatabase.getTracks(args, results);
            }

            // Shared folder filter state for navigation tree graying-out
            /// The search the Folders view is filtered by, and the folders that hold a match for it (ancestors
            /// included), which the navigation tree reads to show the others subdued. The set comes from the
            /// node that was just given these terms (INavigationNode::getFoldersMatchingSearch): it has already
            /// run the search, and running it here again cost as much again - 65 to 500 ms for a common word
            /// on a library of 1.5 million tracks (#148). Ignored when searchTerms is empty.
            /// Called for whatever node was just given the terms (#200). Without a set - a node outside the Folders
            /// view, or a folder search that failed (#201) - the shading is kept if it was made for these terms and
            /// cleared otherwise, so the tree never dims folders by a filter that is no longer the current one.
            void setFolderFilter(const std::vector<std::string> &searchTerms, const std::unordered_set<FolderId> *foldersMatchingSearch);
            const std::unordered_set<FolderId>& getVisibleFolderIds() const { return m_visibleFolderIds; }
            bool hasFolderFilter() const { return !m_currentSearchTerms.empty(); }

        private:
            bool setLastError(std::string_view errorMessage) const
            {
                m_lastErrorMessage = errorMessage;
                spdlog::error("TrackLibrary Error: {}", errorMessage);
                return false; // For consistency, return false on error
            }

        private:
            std::thread m_albumDiscovery;
            /// @brief Self test only: runs on the album pass's worker before the pass, to delay its arrival.
            std::function<void()> m_beforeAlbumDiscoveryForTest;
            friend struct SqliteDatabaseTestAccess;

            TrackScanner *m_scanner{nullptr};
            bool m_isInitialised{false};
            std::filesystem::path m_databaseFilePath;
            mutable std::string m_lastErrorMessage; // For getLastError()

            // Shared folder filter state
            mutable std::vector<std::string> m_currentSearchTerms;
            mutable std::unordered_set<FolderId> m_visibleFolderIds;

        protected:
            mutable SqliteTrackDatabase m_builtinDatabase;
        };

        extern TrackLibrary theTrackLibrary;
    } // namespace database
} // namespace jucyaudio
