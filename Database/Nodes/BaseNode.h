// Engine/LibraryNode.h
#pragma once

#include <Database/Includes/INavigationNode.h>
#include <Database/Includes/TrackQueryArgs.h>
#include <algorithm> // For std::generate_n
#include <atomic>    // For unique ID generation
#include <random>    // For randomized data
#include <string>
#include <vector>
#ifdef USE_REFCOUNT_DEBUGGING
#include <mutex>
#include <unordered_set>
#endif


namespace jucyaudio
{
    namespace database
    {
        extern const std::vector<DataColumn> NoColumnsPossible;
        extern const DataActions NoActionsPossible;

        class BaseNode : public INavigationNode
        {
        public:
            BaseNode(INavigationNode *parent,
                std::string_view name,
                std::string_view typeNameForSingleObject,
                std::string_view typeNameForMultipleObjects);
            ~BaseNode() override;

            // IRefCounted interface
            void retain(REFCOUNT_DEBUG_SPEC) const override final;
            void release(REFCOUNT_DEBUG_SPEC) const override final;
            void clear() override final;
            const std::string &getName() const override final;

            // Revised INavigationNode interface
            bool canExpand() override;
            bool expand(std::vector<INavigationNode*> &children) override;
            bool collapse() override;

        protected:
            // INavigationNode interface
            INavigationNode *getParent() const override final;
            void refreshChildren() override;

            bool setSortOrder(const std::vector<SortOrderInfo> &sortOrders) override;
            std::vector<SortOrderInfo> getCurrentSortOrder() const override;
            bool setSearchTerms(const std::vector<std::string> &searchTerms) override;
            std::vector<std::string> getCurrentSearchTerms() const override;
            const DataActions &getNodeActions() const override;
            const DataActions &getRowActions(RowIndex_t rowIndex) const override;
            std::string getCellText(RowIndex_t rowIndex, ColumnIndex_t index) const override;
            const TrackInfo *getTrackInfoForRow(RowIndex_t rowIndex) const override;

        public:
            /// Through getTrackInfoForRow, the lookup cell rendering already makes for the row.
            TrackId getTrackIdForRow(RowIndex_t rowIndex) const override final;
            /// Walks the rows. Right for a node that holds its rows in memory; a paged node overrides it.
            std::optional<RowIndex_t> getRowForTrackId(TrackId trackId) const override;

        protected:
            ObjectId getObjectIdForRow(RowIndex_t rowIndex) const override;
            bool getNumberOfRows(int64_t &outCount) const override;
            bool getTotalTrackCount(int64_t &outCount) const override;
            bool getAggregateStats(AggregateStats& outStats) const override;
            bool getAlbumAggregateStats(AlbumAggregateStats& outStats) const override;
            void nodeHasBeenDeleted(INavigationNode *node) override;
            WorkingSetId getWorkingSetId() const override;

            bool prepareToShowData() override;
            void dataNoLongerShowing() override;
            const std::vector<DataColumn> &getColumns() const override;
            const TrackQueryArgs *getQueryArgs() const override;
            void removeObjectAtRow(RowIndex_t rowIndex) override;
            bool deleteThisObject() override;
            ObjectId getUniqueId() const override;
            INavigationNode *get(const std::string &name) const override;
            INavigationNode *get(int64_t uniqueId) const override;
            void refreshCache(bool flushCache = false) const override
            {
            }
            std::vector<TrackId> getAllTrackIds() const override;
            void rename(std::string_view newName) override;
            
            bool removeObjects(const std::vector<ObjectId> &objectIds) const override;
            
            // Node-Centric Command Architecture - Default implementations
            CellRenderInfo getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const override;
            RowActivationResult onRowActivated(RowIndex_t rowIndex) override;
            DeletionAnalysisResult analyzeDeletionRequest(const std::vector<RowIndex_t>& selectedRows) const override;
            TrackInfosForOperationResult getTrackInfosForOperation(const std::vector<RowIndex_t>& selectedRows) const override;
            TrackInfosForOperationResult getAllTrackInfosForOperation() const override;
            
        private:
            INavigationNode *const m_parent;
            // no longer const to support renaming
            std::string m_name;
            mutable std::atomic<int32_t> m_refCount;
            ObjectId m_uniqueId;  // Generated from static atomic counter

         protected:
            friend class RootNode; // Allow RootNode to access m_children
            mutable std::vector<INavigationNode *> m_children;
        };


        struct NodePath : public std::vector<const INavigationNode*>
        {
            ~NodePath()
            {
                for (auto *node : *this)
                {
                    if (node != nullptr)
                    {
                        node->release(REFCOUNT_DEBUG_ARGS);
                    }
                }
            }
        };

        // helper function to get the path of nodes
        NodePath getNodePath(const INavigationNode *targetNode);

#ifdef USE_REFCOUNT_DEBUGGING
        extern std::unordered_set<BaseNode *> theBaseNodes;
#endif
    } // namespace database
} // namespace jucyaudio
