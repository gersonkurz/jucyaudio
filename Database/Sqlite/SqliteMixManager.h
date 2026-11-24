#pragma once

#include <Database/Includes/IMixManager.h>
#include <Database/Includes/ITrackDatabase.h>
#include <Database/Sqlite/SqliteDatabase.h>

namespace jucyaudio
{
    namespace database
    {
        class SqliteMixManager : public IMixManager
        {
        public:
            SqliteMixManager(database::SqliteDatabase &db)
                : m_db{db}
            {
            }
            ~SqliteMixManager() override = default;

        private:
            std::vector<MixInfo> getMixes(const TrackQueryArgs &args) const override;
            DbResult getAllMixes(std::vector<MixInfo> &mixes) const override;
            MixInfo getMix(MixId mixId) const override;
            std::vector<MixTrack> getMixTracks(MixId mixId) const override;
            DbResult getRecoveryData(MixId mixId, std::vector<MixRecoveryEntry> &entries) const override;
            DbResult captureRecoveryData(MixId mixId,
                MixRecoveryCapture &result,
                const std::vector<MixTrack> *renderedTracks = nullptr,
                RecoveryCaptureMode mode = RecoveryCaptureMode::IntactOnly) const override;
            DbResult restoreReturnedTracks(int &restored) const override;
            int getTrackCountForMix(MixId mixId) const override;
            bool createOrUpdateMix(MixInfo &mixInfo, std::vector<MixTrack> &tracks) const override;
            bool removeMix(MixId mixId) const override;
            bool removeMixes(const std::vector<MixId> &mixIds) const override;
            bool renameMix(MixId mixId, std::string_view name) const override;
            bool createAndSaveAutoMix(const std::vector<TrackInfo> &trackInfos,
                /*in/out*/ MixInfo &mixInfo,
                /*out*/ std::vector<MixTrack> &resultingTracks,
                WorkingSetId source_ws_id,
                const Duration_t defaultCrossfadeDuration = Duration_t{5000}) const override;
            bool removeTrackFromMix(MixId mixId, TrackId trackId) const override;
            bool removeTrackFromMixAtOrder(MixId mixId, int orderInMix) const override;
            bool removeTracksFromMix(MixId mixId, const std::vector<TrackId> &trackIds) const override;
            bool removeTracksFromMixAtOrders(MixId mixId, const std::vector<MixTrack> &expectedRows) const override;
            DbResult recomputeMixDuration(MixId mixId, MixDurationCheck &result) const override;
            DbResult readMixTracks(MixId mixId, std::vector<MixTrack> &tracksOut) const override;
            bool reorderTrackInMix(MixId mixId, int currentOrderInMix, int newOrderInMix) const override;
            bool finalizeMix(MixId mixId) const override;
            bool clearMixWorkingSetId(MixId mixId) const override;
            bool updateMixTrack(MixId mixId, const MixTrack& updatedTrack) const override;
            bool setMixStatus(MixId mixId, std::string_view status) const override;

            // Export Organization System methods
            bool setMixExported(MixId mixId, std::string_view exportFolder) const override;
            bool moveBackToMixes(MixId mixId) const override;
            bool isExported(MixId mixId) const override;
            std::vector<ExportFolderInfo> getExportFolders() const override;
            bool createExportFolder(std::string_view name, std::string_view description = "") const override;
            std::vector<MixInfo> getMixesByLocation(std::optional<std::string_view> exportFolder = std::nullopt) const override;

            // Scheduled export methods
            bool setPendingExportSettings(MixId mixId, const audio::ActiveExportSettings& settings) const override;
            bool scheduleMixForExport(MixId mixId, const audio::ActiveExportSettings& settings) const override;
            bool clearPendingExportSettings(MixId mixId) const override;
            std::optional<audio::ActiveExportSettings> getPendingExportSettings(MixId mixId) const override;
            std::vector<ScheduledExport> getMixesScheduledForExport() const override;

        private:
            /// @brief The shared body of the two batch removals: reads the mix, lets @p resolve pick the
            ///        positions to delete from that snapshot (false refuses), deletes exactly one row at each,
            ///        renumbers, recalculates transitions and the summary, all in one transaction.
            bool removeRowsFromMix(MixId mixId, const std::function<bool(const std::vector<MixTrack> &, std::vector<int> &)> &resolve) const;

            database::SqliteDatabase &m_db;
        };

    } // namespace database
} // namespace jucyaudio
