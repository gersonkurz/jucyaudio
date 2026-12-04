// Engine/LibraryNode.h
#pragma once

#include <Database/Includes/INavigationNode.h>
#include <Database/Includes/TrackInfo.h>
#include <Database/TrackLibrary.h>
#include <Database/Nodes/BaseNode.h>
#include <algorithm>         // For std::generate_n
#include <atomic>            // For unique ID generation
#include <random>            // For randomized data
#include <string>
#include <vector>


namespace jucyaudio
{
    namespace database
    {
        class LibraryNode : public BaseNode
        {
        public:
            LibraryNode(INavigationNode *root,
                const std::string &name,
                std::string_view typeNameForSingleObject,
                std::string_view typeNameForMultipleObjects);
            ~LibraryNode() override;

        protected:
            bool prepareToShowData() override;
            bool setSortOrder(const std::vector<SortOrderInfo> &sortOrders) override;
            bool getAggregateStats(AggregateStats& outStats) const override;
            const TrackInfo *getTrackInfoForRow(RowIndex_t rowIndex) const override;
            CellRenderInfo getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const override;
            std::optional<RowIndex_t> getRowForTrackId(TrackId trackId) const override;
            /// One unpaged query for the tracks of this node's view, in its order. The page the node holds
            /// for display is left as it is.
            TrackInfosForOperationResult getAllTrackInfosForOperation() const override;

            /// @brief Where a track stands among the tracks of this node's query, counted from 0.
            ///
            /// From the page the node holds if the track is on it - the usual case, a track played from
            /// the rows on screen or the one after it. Otherwise one unpaged query for the track ids in
            /// view order says which page to load, and the answer is where that page shows the track;
            /// the node then holds that page. Not virtual and not in rows: a derived node that shows
            /// other rows before its tracks adds them itself.
            std::optional<RowIndex_t> trackIndexInQuery(TrackId trackId) const;

            // Made protected so derived classes can call parent implementation
            bool setSearchTerms(const std::vector<std::string> &searchTerms) override;
            std::vector<std::string> getCurrentSearchTerms() const override;
            std::vector<SortOrderInfo> getCurrentSortOrder() const override;

            // Helper method for derived classes to get cell text for a track without virtual dispatch
            std::string getCellTextForTrack(const TrackInfo* track, ColumnIndex_t index) const;

            /// @brief How a track's row should be drawn, wherever it is being drawn.
            ///
            /// Static so a derived node can reach it without virtual dispatch - VirtualFolderNode has to
            /// adjust the row index itself and cannot route through getCellRenderInfo() for that reason.
            /// It previously kept its own copy of this logic, which is how the two came to disagree.
            ///
            /// @param track The track, or nullptr for a row that has none.
            /// @return The state the UI should theme the row with.
            static RenderState renderStateForTrack(const TrackInfo *track);

            /// Protected, not private like the other overrides: VirtualFolderNode adds to a flush and calls this.
            void refreshCache(bool flushCache = false) const override;

        public:
            /// Reads the one track again and copies what playing wrote into its row on the held pages, unless
            /// the view is sorted or filtered by what playing changes. Reading the page again is one statement
            /// over the whole view when the sort column has no index: 0.35 s by duration and 4.8 s by date
            /// added on 1.5 million tracks (#144).
            bool refreshAfterTrackPlayed(TrackId trackId) const override;

        private:

            // INavigationNode interface
            const std::vector<DataColumn> &getColumns() const override;
            bool getNumberOfRows(int64_t &outCount) const override;
            std::string getCellText(RowIndex_t rowIndex, ColumnIndex_t index) const override;

            ObjectId getObjectIdForRow(RowIndex_t rowIndex) const override;
            void dataNoLongerShowing() override;
            const DataActions &getNodeActions() const override;
            const DataActions &getRowActions(RowIndex_t rowIndex) const override;
            const TrackQueryArgs *getQueryArgs() const override;
            std::vector<TrackId> getAllTrackIds() const override;
            bool canExpand() override;
            bool expand(std::vector<INavigationNode *> &outChildren) override;
            bool deleteTracksFromLibrary(const std::vector<TrackId> &trackIds, bool deleteFiles, size_t &filesNotDeleted) override;

        private:
            /// The page of the view that was asked for last, at m_queryArgs.offset.
            mutable std::vector<TrackInfo> m_tracks;
            /// The page held before that one, so that rows on both sides of a page boundary can be shown
            /// without loading either page again. Valid while m_otherPageOffset has a value.
            mutable std::vector<TrackInfo> m_otherPage;
            mutable std::optional<RowIndex_t> m_otherPageOffset;
            /// Whether the read that filled m_tracks succeeded. A page that it did not is not kept as the
            /// other page, so it is read again when it is next asked for.
            mutable bool m_heldPageRead{false};
            void loadHeldPage() const;
            void dropOtherPage() const;

        protected:
            mutable bool m_bCacheInitialized{false};
            mutable TrackQueryArgs m_queryArgs;
            mutable int64_t m_cachedRowCount{-1};
        };

    } // namespace database
} // namespace jucyaudio