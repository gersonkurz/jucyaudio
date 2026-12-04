#pragma once

#include <Database/Nodes/BaseNode.h>

namespace jucyaudio
{
    namespace database
    {
        // Shows root-level virtual folders (depth = 0)
        class VirtualFoldersOverview : public BaseNode
        {
        public:
            VirtualFoldersOverview(INavigationNode *parent);
            ~VirtualFoldersOverview() override = default;

            // Navigation
            bool canExpand() override
            {
                return true;
            }
            bool expand(std::vector<INavigationNode *> &outChildren) override;
            
            // No actions on the overview node itself
            const DataActions &getNodeActions() const override;
            const DataActions &getRowActions(RowIndex_t /*rowIndex*/) const override;

            // Data view methods to show folders as rows
            const std::vector<DataColumn> &getColumns() const override;
            bool getNumberOfRows(int64_t &outCount) const override;
            CellRenderInfo getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const override;
            RowActivationResult onRowActivated(RowIndex_t rowIndex) override;

            // Override to handle filter changes
            bool setSearchTerms(const std::vector<std::string> &searchTerms) override;
            std::vector<std::string> getCurrentSearchTerms() const override;
            const std::unordered_set<FolderId> *getFoldersMatchingSearch() const override
            {
                return m_visibleFolderIds ? &*m_visibleFolderIds : nullptr;
            }

            /// A flush asks again which roots there are, and which folders hold a match: a scan or an edit
            /// changes that under a search whose terms stay the same.
            void refreshCache(bool flushCache = false) const override;

        private:
            // Cache for root folders
            mutable std::vector<FolderInfo> m_rootFolders;
            mutable bool m_rootFoldersLoaded = false;

            // Filter state
            mutable std::vector<std::string> m_searchTerms;
            mutable std::optional<std::unordered_set<FolderId>> m_visibleFolderIds{std::in_place}; // No value while the search failed.

            void loadRootFolders() const;
            void loadVisibleFolders() const;
        };
    } // namespace database
} // namespace jucyaudio