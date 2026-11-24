#pragma once

#include <Database/Includes/ITrackDatabase.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteTagManager.h>
#include <Database/Sqlite/SqliteAlbumManager.h>
#include <Database/Sqlite/SqliteMixManager.h>
#include <Database/Sqlite/SqliteLibraryRootManager.h>
#include <Database/Sqlite/SqliteFolderDatabase.h>
#include <Database/Sqlite/SqliteWorkingSetManager.h>
#include <Database/Sqlite/SqliteMarkerManager.h>
#include <Database/Sqlite/SqliteMixMarkerManager.h>
#include <Database/Sqlite/SqliteEQPresetManager.h>
#include <Database/Sqlite/SqliteReverbPresetManager.h>
#include <Database/Sqlite/SqliteMasterPluginChainManager.h>
#include <Database/Sqlite/sqlite3.h>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace jucyaudio
{
    namespace database
    {

        struct SqliteDatabaseTestAccess;

        class SqliteTrackDatabase : public ITrackDatabase
        {
            // The self test counts the statements run on this connection.
            friend struct SqliteDatabaseTestAccess;

        public:
            SqliteTrackDatabase();
            ~SqliteTrackDatabase() override; // Important to override virtual destructor

            // Non-copyable, non-movable because of the raw sqlite3* handle
            SqliteTrackDatabase(const SqliteTrackDatabase &) = delete;
            SqliteTrackDatabase &operator=(const SqliteTrackDatabase &) = delete;
            SqliteTrackDatabase(SqliteTrackDatabase &&) = delete;
            SqliteTrackDatabase &operator=(SqliteTrackDatabase &&) = delete;

            // --- ITrackDatabase Interface Implementation ---
            DbResult connect(const std::filesystem::path &databaseFilePath) override;
            void close() override final;
            bool isOpen() const override;
            std::string getLastError() const override; // Gets from lastErrorMessage
            bool runMaintenanceTasks(std::atomic<bool> &shouldCancel) override;
            bool runMaintenanceTasks(std::atomic<bool> &shouldCancel, MaintenanceProgressCallback progressCb) override;
            DbResult createTablesIfNeeded() override;
            // int getCurrentSchemaVersion() override; // Implementation for schema versioning
            // DbResult upgradeSchemaTo(int targetVersion) override;
            
            // WAV metadata enrichment (called during maintenance)
            bool enrichWavMetadata(std::atomic<bool> &shouldCancel);

            // Path Reconstruction (NEW)
            std::filesystem::path reconstructFullPath(const TrackInfo &trackInfo) const override;
            std::filesystem::path reconstructFullPath(FolderId folderId) const override;

            // Track CRUD
            DbResult saveTrackInfo(TrackInfo &trackInfo) override;
            DbResult updateScannedTrackData(const TrackInfo &trackInfo, ScannedFields fields) override;
            std::optional<TrackInfo> getTrackById(TrackId trackId) const override;

            std::vector<TrackInfo> getTracks(const TrackQueryArgs &args) const override;
            DbResult getTracks(const TrackQueryArgs &args, std::vector<TrackInfo> &results) const override;
            std::vector<TrackId> getTrackIds(const TrackQueryArgs &args) const override;
            int getTotalTrackCount(const TrackQueryArgs &baseFilters) const override;
            bool getAggregateStats(const TrackQueryArgs &args, AggregateStats &outStats) const override;
            int getTotalTrackCount() const // Without filters, but with cache
            {
                if (!m_cachedTotalTrackCountValid)
                {
                    m_cachedTotalTrackCount = getTotalTrackCount(TrackQueryArgs{});
                    m_cachedTotalTrackCountValid = true;
                }
                return m_cachedTotalTrackCount;
            }

            DbResult updateTrackRating(TrackId trackId, int rating) override;
            DbResult updateTrackLikedStatus(TrackId trackId, int likedStatus) override;
            DbResult incrementTrackPlayCount(TrackId trackId) override;
            DbResult updateTrackUserNotes(TrackId trackId, const std::string &notes) override;
            DbResult updateTrackStatus(TrackId trackId, TrackStatus status) override;
            DbResult updateTrackFilesystemInfo(TrackId trackId, Timestamp_t lastModified, std::uintmax_t filesize) override;
            DbResult setTrackPathMissing(TrackId trackId, bool isMissing) override;
            DbResult removeTracks(const std::vector<TrackId> &trackIds) override;
            DbResult deleteTracksFromLibrary(const std::vector<TrackId> &trackIds) override;

            IFolderDatabase &getFolderDatabase() const override;

            DbResult updateTrackBpm(TrackId trackId, const AudioMetadata& am) override;
            DbResult updateTrackBpm(const std::vector<std::pair<TrackId, AudioMetadata>>& results) override;

            DbResult updateTrackEnergyData(TrackId trackId, Duration_t introEnd,
                                           Duration_t outroStart, const std::string& json) override;
            DbResult updateTrackEnergyData(
                const std::vector<std::tuple<TrackId, Duration_t, Duration_t, std::string>>& results) override;

            ITagManager &getTagManager() override;
            const ITagManager &getTagManager() const override;

            IMixManager &getMixManager() override;
            const IMixManager &getMixManager() const override;

            IWorkingSetManager &getWorkingSetManager() override;
            const IWorkingSetManager &getWorkingSetManager() const override;
            
            IMarkerManager &getMarkerManager() override;
            const IMarkerManager &getMarkerManager() const override;
            
            IMixMarkerManager &getMixMarkerManager() override;
            const IMixMarkerManager &getMixMarkerManager() const override;
            
            ILibraryRootManager &getLibraryRootManager() override;
            const ILibraryRootManager &getLibraryRootManager() const override;

            IAlbumManager &getAlbumManager() override;
            const IAlbumManager &getAlbumManager() const override;
            
            // EQ Preset Manager (not in interface, specific to SqliteTrackDatabase)
            database::SqliteEQPresetManager& getEQPresetManager() { return m_eqPresetManager; }
            const database::SqliteEQPresetManager& getEQPresetManager() const { return m_eqPresetManager; }
            
            // Reverb Preset Manager (not in interface, specific to SqliteTrackDatabase)
            database::SqliteReverbPresetManager& getReverbPresetManager() { return m_reverbPresetManager; }
            const database::SqliteReverbPresetManager& getReverbPresetManager() const { return m_reverbPresetManager; }

            database::SqliteMasterPluginChainManager& getMasterPluginChainManager() { return m_masterPluginChainManager; }
            const database::SqliteMasterPluginChainManager& getMasterPluginChainManager() const { return m_masterPluginChainManager; }

            DbResult updateTrackTags(TrackId trackId, const std::vector<TagId>& tagIds) override;
            std::vector<TagId> getTrackTags(TrackId trackId) const override;
            std::vector<TagId> getAllTags() const override;


            bool getTotalTrackCountForFolders(const std::unordered_set<FolderId> &folderIds, int64_t &outCount) const override;

            // Get all folders (including ancestors) that contain tracks matching the search terms
            std::unordered_set<FolderId> getFoldersContainingMatchingTracks(const std::vector<std::string> &searchTerms) const override;
            
            // Waveform Cache
            DbResult saveWaveform(TrackId trackId, const std::vector<unsigned char>& blob) override;
            DbResult loadWaveform(TrackId trackId, std::vector<unsigned char>& blob) override;

        private:
            template <typename T>
            DbResult updateSingleTrackField(TrackId trackId, const std::string &columnName, T value,
                                            std::function<bool(database::SqliteStatement &, T)> binder);
            /// @brief Fills in each track's tag ids, and says whether it managed to.
            ///
            /// Its answer matters to a caller that is reporting status of its own: a tag read that
            /// failed leaves tracks carrying some of their tags, which reads as a track with fewer
            /// tags rather than as a failure.
            DbResult readAllTagTracks(std::vector<TrackInfo> &tracks) const;
            bool updateTrackTagsFromInsideTransaction(TrackId trackId, const std::vector<TagId>& tagIds);
        private:
            mutable database::SqliteDatabase m_db;
            mutable SqliteTagManager m_tagManager;
            mutable SqliteMixManager m_mixManager;
            mutable SqliteLibraryRootManager m_libraryRoootManager;
            mutable SqliteWorkingSetManager m_workingSetManager; // Working set manager instance
            mutable SqliteFolderDatabase m_folderDatabase; // Folder database instance
            mutable SqliteMarkerManager m_markerManager; // Marker manager instance
            mutable SqliteMixMarkerManager m_mixMarkerManager; // Mix marker manager instance
            mutable SqliteAlbumManager m_albumManager; // Album manager instance
            mutable SqliteEQPresetManager m_eqPresetManager; // EQ preset manager instance
            mutable SqliteReverbPresetManager m_reverbPresetManager; // Reverb preset manager instance
            mutable SqliteMasterPluginChainManager m_masterPluginChainManager; // Master plugin chain persistence
            std::filesystem::path m_databaseFilePath; // Store the path
            /// Written and read only through setLastError/lastError, under m_lastErrorMutex (#115).
            mutable std::string m_lastErrorMessage;
            mutable std::mutex m_lastErrorMutex;
            /// @return The message, for the failure result the caller builds. That result must be built from this
            ///         copy, not by reading lastError() back: another thread can set its own message in between, and
            ///         the result then reported the wrong failure, or none (#159).
            std::string setLastError(std::string message) const;
            std::string lastError() const;

            mutable int m_cachedTotalTrackCount{0}; // Cache for total track count
            mutable bool m_cachedTotalTrackCountValid{false}; // Flag to check if cache is valid

            mutable FolderId m_lastKnownFolderId{-1};            // Cache for last known folder ID
            mutable std::filesystem::path m_lastKnownFolderPath; // Cache for last known folder path

            // Schema versioning helpers
            int getDBSchemaVersion() const;
            DbResult setDBSchemaVersion(int version);

            DbResult runMigrations(); // Calls specific migration steps

            /// @brief Fills in the root_path of every Folders row that never had one, the way
            ///        buildCacheIfNeeded does. Part of the v31 rung; call it inside that transaction.
            DbResult reconstructMissingFolderPaths();

            /// @brief Drops the v6 PRIMARY KEY(mix_id, track_id) from MixTracks, preserving its rows.
            ///        A no-op unless the old shape is actually there. Part of the v32 rung; call it
            ///        inside that transaction, and before the MixTracks indexes are recreated.
            DbResult rebuildMixTracksWithoutPrimaryKey();

            /// @brief Writes the factory EQ / reverb presets, skipping any already there by name.
            ///        Called from the new-database path, from the v17 / v18 rungs that first added
            ///        them, and from the v32 repair - one definition of what the factory rows are.
            DbResult seedDefaultEQPresets();
            DbResult seedDefaultReverbPresets();
            DbResult seedDefaultGenres(); // INSERT OR IGNORE the default genre vocabulary
        };

    } // namespace database
} // namespace jucyaudio
