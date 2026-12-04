#include <Database/Nodes/VirtualFolderNode.h>
#include <Database/Nodes/VirtualFoldersOverview.h>
#include <Database/TrackLibrary.h>
#include <Utils/AssortedUtils.h>
#include <functional>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace database
    {
        namespace
        {
            const DataActions EmptyActions{};

            // Simple folder columns - just show name and info
            const std::vector<DataColumn> FolderColumns = {
                DataColumn{0, "title", "Name", 300, ColumnAlignment::Left, ColumnDataTypeHint::String},
                DataColumn{1, "artist_name", "Info", 150, ColumnAlignment::Left, ColumnDataTypeHint::String},
                DataColumn{2, "album_title", "", 150, ColumnAlignment::Left, ColumnDataTypeHint::String},
            };
        } // namespace

        VirtualFoldersOverview::VirtualFoldersOverview(INavigationNode *parent)
            : BaseNode{parent, "Folders", "Folder", "Folders"}
        {
        }

        bool VirtualFoldersOverview::expand(std::vector<INavigationNode *> &outChildren)
        {
            // Ensure root folders are loaded
            loadRootFolders();

            // Create navigation nodes for each root folder
            for (const auto &folderInfo : m_rootFolders)
            {
                outChildren.push_back(new VirtualFolderNode{this, folderInfo});
            }

            spdlog::debug("VirtualFoldersOverview expanded {} root folders.", m_rootFolders.size());
            return !m_rootFolders.empty();
        }

        const DataActions &VirtualFoldersOverview::getNodeActions() const
        {
            return EmptyActions;
        }

        const DataActions &VirtualFoldersOverview::getRowActions(RowIndex_t /*rowIndex*/) const
        {
            return EmptyActions;
        }

        const std::vector<DataColumn> &VirtualFoldersOverview::getColumns() const
        {
            return FolderColumns;
        }

        void VirtualFoldersOverview::loadRootFolders() const
        {
            if (m_rootFoldersLoaded)
                return;

            m_rootFolders.clear();

            // Get the library roots and convert to FolderInfo
            auto &rootManager = theTrackLibrary.getLibraryRootManager();
            auto &folderDb = theTrackLibrary.getFolderDatabase();

            const auto libraryRoots = rootManager.getAllRoots();

            for (const auto &rootInfo : libraryRoots)
            {
                const FolderId folderId = folderDb.findOrCreateFolderByPath(libraryRootFolderPath(rootInfo.path));
                if (folderId != -1)
                {
                    if (auto folderInfoOpt = folderDb.getFolderById(folderId))
                    {
                        m_rootFolders.push_back(*folderInfoOpt);
                    }
                }
            }

            m_rootFoldersLoaded = true;
            spdlog::debug("VirtualFoldersOverview::loadRootFolders loaded {} root folders", m_rootFolders.size());
        }

        bool VirtualFoldersOverview::getNumberOfRows(int64_t &outCount) const
        {
            loadRootFolders();
            outCount = static_cast<int64_t>(m_rootFolders.size());
            return true;
        }

        CellRenderInfo VirtualFoldersOverview::getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const
        {
            CellRenderInfo info;

            loadRootFolders();

            if (rowIndex >= static_cast<RowIndex_t>(m_rootFolders.size()))
                return info;

            const auto &folder = m_rootFolders[rowIndex];

            // Check column type by index (matching VirtualFolderNode's approach)
            std::string columnName;
            if (columnIndex == 0)
                columnName = "title";
            else if (columnIndex == 1)
                columnName = "artist_name";
            else if (columnIndex == 2)
                columnName = "album_title";

            if (columnName == "title")
            {
                info.text = "📁 " + folder.name;

                // Check if folder should be grayed out due to filter
                if (!m_searchTerms.empty() && m_visibleFolderIds && !m_visibleFolderIds->contains(folder.folderId))
                {
                    info.state = RenderState::Subdued;
                }
                else
                {
                    info.state = RenderState::Accent;
                }
            }
            else if (columnName == "artist_name")
            {
                info.text = std::to_string(folder.trackCount) + " tracks";
                info.state = RenderState::Subdued;
            }
            // Other columns remain empty

            return info;
        }

        RowActivationResult VirtualFoldersOverview::onRowActivated(RowIndex_t rowIndex)
        {
            RowActivationResult result;

            loadRootFolders();

            if (rowIndex < static_cast<RowIndex_t>(m_rootFolders.size()))
            {
                const auto &folder = m_rootFolders[rowIndex];
                result.type = RowActivationResultType::NavigateToNode;
                result.newNode = new VirtualFolderNode{this, folder};
                result.newNode->retain(REFCOUNT_DEBUG_ARGS); // Caller must release
                spdlog::info("VirtualFoldersOverview::onRowActivated - navigating to folder '{}' (ID: {})", folder.name, folder.folderId);
            }

            return result;
        }

        bool VirtualFoldersOverview::setSearchTerms(const std::vector<std::string> &searchTerms)
        {
            m_searchTerms = searchTerms;

            // The folders that hold a matching track, their ancestors included: getCellRenderInfo shows the
            // roots outside that set subdued. The answer has to be kept. It was asked for and dropped, so the set
            // stayed empty and every root was shown subdued whenever a search was active (#131).
            loadVisibleFolders();
            return true;
        }

        void VirtualFoldersOverview::loadVisibleFolders() const
        {
            m_visibleFolderIds.emplace();
            if (!m_searchTerms.empty())
            {
                m_visibleFolderIds = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks(m_searchTerms);
            }
        }

        void VirtualFoldersOverview::refreshCache(bool flushCache) const
        {
            if (flushCache)
            {
                // The roots are read again when they are next asked for: one may have been added or removed (#186).
                m_rootFoldersLoaded = false;
                loadVisibleFolders();
            }
        }

        std::vector<std::string> VirtualFoldersOverview::getCurrentSearchTerms() const
        {
            return m_searchTerms;
        }

    } // namespace database
} // namespace jucyaudio