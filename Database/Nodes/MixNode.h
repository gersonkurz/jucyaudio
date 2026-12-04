#pragma once

// Database/Nodes/MixNode.h
#include <Audio/MixProjectLoader.h>
#include <Database/Nodes/LibraryNode.h>
#include <filesystem>

namespace jucyaudio
{
    namespace database
    {
        extern const DataActions MixNodeActions;

        class MixNode final : public LibraryNode
        {
        public:
            explicit MixNode(INavigationNode *parent, const MixInfo &mixInfo);
            ~MixNode() override = default;

            const MixInfo &getMixInfo() const
            {
                return m_mixInfo;
            }

            ObjectId getUniqueId() const override
            {
                return m_mixInfo.mixId;
            }

            bool removeObjects(const std::vector<ObjectId> &objectIds) const override;
            bool deleteThisObject() override;
            void rename(std::string_view newName) override;
            const TrackInfo *getTrackInfoForRow(RowIndex_t rowIndex) const override;
            /// A mix's rows are its tracks in mix order, held in memory, not the rows of LibraryNode's query.
            std::optional<RowIndex_t> getRowForTrackId(TrackId trackId) const override
            {
                return BaseNode::getRowForTrackId(trackId);
            }
            /// For the same reason: all of a mix's tracks are its rows, in mix order.
            TrackInfosForOperationResult getAllTrackInfosForOperation() const override
            {
                return BaseNode::getAllTrackInfosForOperation();
            }
            bool getNumberOfRows(int64_t &outCount) const override;
            bool getAggregateStats(AggregateStats &outStats) const override;
            void refreshCache(bool flushCache) const override;
            /// A mix is loaded whole and is small; it is read again, as before.
            bool refreshAfterTrackPlayed([[maybe_unused]] TrackId trackId) const override
            {
                refreshCache(true);
                return true;
            }

            /// @brief Whether the last refreshCache actually got the mix out of the database.
            ///
            /// False means the loader holds no tracks because the read failed, not because the mix is
            /// empty. Anything that might write the mix back has to tell those apart: saving what the
            /// loader holds after a failed read replaces the mix with nothing.
            bool isCacheLoaded() const
            {
                // Asked of the loader rather than remembered here, so there is one answer rather
                // than two that can drift apart.
                return m_mixProjectLoader.isLoaded();
            }
            void refreshMixInfo();
            void updateSummaryMetadata(int trackCount, Duration_t totalDuration);
            static void createChildren(INavigationNode *parent, std::vector<INavigationNode *> &children);
            const DataActions &getRowActions(RowIndex_t rowIndex) const override;

            audio::MixProjectLoader &getMixProjectLoader() const
            {
                return m_mixProjectLoader;
            }
            
            // Node-Centric Command Architecture overrides
            DeletionAnalysisResult analyzeDeletionRequest(const std::vector<RowIndex_t>& selectedRows) const override;
            TrackInfosForOperationResult getTrackInfosForOperation(const std::vector<RowIndex_t>& selectedRows) const override;

        private:
            const DataActions &getNodeActions() const override;
            void buildDynamicActions();
            
            MixInfo m_mixInfo;
            mutable audio::MixProjectLoader m_mixProjectLoader;
            mutable DataActions m_dynamicActions;
            // The rows the last analyzeDeletionRequest offered for removal, by position, as they were then.
            // removeObjects removes exactly these, or nothing (#110).
            mutable std::unordered_map<int, MixTrack> m_rowsSelectedForRemoval;
        };
    } // namespace database
} // namespace jucyaudio
