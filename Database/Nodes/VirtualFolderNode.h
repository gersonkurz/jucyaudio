#pragma once

#include <Database/Includes/TrackInfo.h>
#include <Database/Nodes/LibraryNode.h>
#include <string>
#include <vector>

namespace jucyaudio
{
    namespace database
    {
        class VirtualFolderNode : public LibraryNode
        {
        public:
            // Retains `parent` and releases it when destroyed. A folder node is held by whoever shows it - a tree
            // item, the data view - and its ".." row reads its parent, which nothing else may hold by then: the tree
            // items of a branch are deleted when it is rebuilt or closed and opened again (#188).
            VirtualFolderNode(INavigationNode *parent, const FolderInfo &folderInfo);
            ~VirtualFolderNode() override;

            // Override INavigationNode interface
            bool canExpand() override;
            ObjectId getUniqueId() const override;
            bool expand(std::vector<INavigationNode *> &outChildren) override;
            bool getTotalTrackCount(int64_t &outCount) const override;

            int64_t getFolderId() const
            {
                return m_folderId;
            }

            // Override to check if this folder is online
            bool isOnline() const override;

            // Check if this folder should be grayed out due to active filter
            bool shouldBeSubduedInNav() const;

        // Override Node-Centric Command Architecture methods for folder navigation
        CellRenderInfo getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const override;
        RowActivationResult onRowActivated(RowIndex_t rowIndex) override;
        
        // Override to include folders in the row count
        bool getNumberOfRows(int64_t &outCount) const override;
        
        // Override to handle folders recursively
        TrackInfosForOperationResult getTrackInfosForOperation(const std::vector<RowIndex_t>& selectedRows) const override;
        /// The tracks directly in this folder; the parent row and the child folder rows are counted as
        /// not applicable, as they are when the rows are walked.
        TrackInfosForOperationResult getAllTrackInfosForOperation() const override;

        // Override to handle filter changes
        bool setSearchTerms(const std::vector<std::string> &searchTerms) override;
        std::vector<std::string> getCurrentSearchTerms() const override;
        const std::unordered_set<FolderId> *getFoldersMatchingSearch() const override
        {
            return m_visibleFolderIds ? &*m_visibleFolderIds : nullptr;
        }

        /// A flush also asks again whether the folder still exists and has a parent, which folders are below it
        /// and which of them hold a match for the search.
        void refreshCache(bool flushCache = false) const override;

    protected:
        // Override to handle folder rows
        const TrackInfo *getTrackInfoForRow(RowIndex_t rowIndex) const override;
        std::optional<RowIndex_t> getRowForTrackId(TrackId trackId) const override;

    private:
        bool parentHasDifferentType() const;

        FolderId m_folderId;
        mutable bool m_hasParent{false};
        mutable bool m_onlineStatusCached{false};
        mutable bool m_isOnline{true};

        // Cached folder children for hierarchical display
        mutable std::vector<FolderInfo> m_childFolders;
        mutable bool m_childFoldersLoaded{false};

        // Filter state: no value while the last folder search failed.
        mutable std::optional<std::unordered_set<FolderId>> m_visibleFolderIds{std::in_place};
        /// The terms as setSearchTerms was given them, which is what the folder match is asked with;
        /// m_queryArgs holds them with the filter criteria parsed out.
        std::vector<std::string> m_folderSearchTerms;
        void loadVisibleFolders() const;

        // Helper to determine row type
        enum class RowType { ParentFolder, ChildFolder, Track };
        RowType getRowType(RowIndex_t rowIndex) const;
        int64_t getChildFolderCount() const;
        bool hasParent() const;
        };

    } // namespace database
} // namespace jucyaudio