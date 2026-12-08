#include <Database/Nodes/VirtualFolderNode.h>
#include <Database/TrackLibrary.h>
#include <Utils/AssortedUtils.h>
#include <spdlog/spdlog.h>
#include <unordered_map>
#include <unordered_set>

namespace jucyaudio
{
    namespace database
    {
        VirtualFolderNode::VirtualFolderNode(INavigationNode *parent, const FolderInfo &folderInfo)
            : LibraryNode{parent, folderInfo.name, "Folder", "Folders"},
              m_folderId{folderInfo.folderId},
              m_hasParent{folderInfo.parentId >= 0}
        {
            // Set the query args to filter tracks by this folder only (not recursive).
            m_queryArgs.folderIds.push_back(m_folderId);
            m_queryArgs.recursive = false;
            spdlog::debug("VirtualFolderNode created for folder '{}' (ID: {}) with recursive={}", folderInfo.name, m_folderId, m_queryArgs.recursive);
            if (parent)
            {
                parent->retain(REFCOUNT_DEBUG_ARGS);
            }
        }

        VirtualFolderNode::~VirtualFolderNode()
        {
            if (auto *parent = getParent())
            {
                parent->release(REFCOUNT_DEBUG_ARGS);
            }
        }

        bool VirtualFolderNode::canExpand()
        {
            // Don't allow expansion if the folder is offline
            if (!isOnline())
            {
                spdlog::debug("VirtualFolderNode::canExpand - folder '{}' is offline, preventing expansion", getName());
                return false;
            }
            
            return theTrackLibrary.getFolderDatabase().hasChildren(m_folderId);
        }

        ObjectId VirtualFolderNode::getUniqueId() const
        {
            return m_folderId;
        }

        bool VirtualFolderNode::getTotalTrackCount(int64_t &outCount) const
        {
            const auto &folderDb = theTrackLibrary.getFolderDatabase();
            const auto folderInfo = folderDb.getFolderById(m_folderId);
            if (folderInfo)
            {
                outCount = folderInfo->trackCount;
                spdlog::debug("Total track count for folder ID {}: {}", m_folderId, outCount);
                return true;
            }
            else
            {
                spdlog::error("Failed to get total track count for folder ID {}", m_folderId);
                outCount = 0;
                return false;
            }
        }

        bool VirtualFolderNode::expand(std::vector<INavigationNode *> &outChildren)
        {
            spdlog::debug("Expanding VirtualFolderNode '{}' (ID: {})", this->getName(), m_folderId);
            
            // Don't expand if offline
            if (!isOnline())
            {
                spdlog::info("Cannot expand offline folder '{}' (ID: {})", this->getName(), m_folderId);
                return false;
            }
            
            auto &folderDb = theTrackLibrary.getFolderDatabase();
            auto folderChildren = folderDb.getChildFolders(m_folderId);

            spdlog::debug("Found {} children for folder ID {}", folderChildren.size(), m_folderId);

            for (const auto &childInfo : folderChildren)
            {
                spdlog::debug("  -> Creating child node for '{}' (ID: {})", childInfo.name, childInfo.folderId);
                outChildren.push_back(new VirtualFolderNode{this, childInfo});
            }

            return !folderChildren.empty();
        }

        bool VirtualFolderNode::isOnline() const
        {
            if (m_onlineStatusCached)
            {
                return m_isOnline;
            }
            m_onlineStatusCached = true;
            m_isOnline = false;

            // A folder belongs to the nearest folder at or above it that is a library root: decided by the
            // hierarchy, with each root's folder found through libraryRootFolderPath, as everywhere else. It was
            // the first root whose path the folder's path began with, so a folder under 'C:\Music2' took the
            // status of 'C:\Music' (#185).
            //
            // Not the same rule as the track filter's. rebuildOfflineFoldersTable lists everything below every
            // offline root, so with one root inside another the two differ when the outer is offline and the inner
            // is not: this takes the inner root's status, the filter hides the inner root's tracks. On disk the
            // inner folder cannot be there without the outer, so that needs statuses that are out of date.
            //
            // Each root is entered under two readings of its stored path, which are one key unless the process
            // could not set its locale and reads a std::string in another code page. The UTF-8 reading finds the
            // rows a library has from every launch with the locale set; the narrow reading finds rows written in
            // the fallen-back state. All UTF-8 readings go in first: the narrow reading of one root can spell the
            // UTF-8 name of another, and a root's own name has to win over that.
            //
            // A stored path that cannot be read in one of the two encodings has no folder under that reading, and
            // that is all it means: the conversion throws for it (a valid UTF-8 name is not valid in every narrow
            // code page), and one such root must not end the lookup for every folder.
            const auto roots = theTrackLibrary.getLibraryRootManager().getAllRoots();
            std::unordered_map<std::string, bool> onlineFromRootPath;
            const auto enter = [&onlineFromRootPath](const LibraryRootInfo &root, const auto &folderPathOf)
            {
                try
                {
                    onlineFromRootPath.emplace(normalizeForCache(pathToString(folderPathOf(root.path))), root.isOnline);
                }
                catch (const std::system_error &)
                {
                }
            };
            for (const auto &root : roots)
            {
                enter(root,
                    [](const std::string &storedPath)
                    {
                        return withoutTrailingSeparator(pathFromString(storedPath));
                    });
            }
            for (const auto &root : roots)
            {
                enter(root,
                    [](const std::string &storedPath)
                    {
                        return libraryRootFolderPath(storedPath);
                    });
            }

            const auto &folderDb = theTrackLibrary.getFolderDatabase();
            auto folderInfo = folderDb.getFolderById(m_folderId);
            if (!folderInfo)
            {
                spdlog::warn("VirtualFolderNode::isOnline: folder ID {} not found in database", m_folderId);
                return false;
            }
            // Each folder once: nothing in the schema keeps two rows of a damaged database from naming each other
            // as parent, and this runs on the message thread.
            std::unordered_set<FolderId> visited;
            for (; folderInfo && visited.insert(folderInfo->folderId).second; folderInfo = folderDb.getFolderById(folderInfo->parentId))
            {
                if (const auto root = onlineFromRootPath.find(folderInfo->path); root != onlineFromRootPath.end())
                {
                    m_isOnline = root->second;
                    return m_isOnline;
                }
            }

            spdlog::warn("VirtualFolderNode::isOnline: folder ID {} is below no library root, treated as offline", m_folderId);
            return false;
        }

        bool VirtualFolderNode::hasParent() const
        {
            // From the FolderInfo the node was made from, and asked again on a flush. It was looked up in the
            // folder cache on every call, a lock and a copy of three strings, several times per painted row (#131).
            return m_hasParent;
        }

        void VirtualFolderNode::refreshCache(bool flushCache) const
        {
            if (flushCache)
            {
                // A scan that removes missing files can prune this folder while the node is shown, and the view
                // is flushed when the scan ends. A folder that is gone has no ".." row, as before (#131).
                const auto folderInfo = theTrackLibrary.getFolderDatabase().getFolderById(m_folderId);
                m_hasParent = folderInfo && folderInfo->parentId >= 0;

                // The same scan adds and removes folders below this one, and changes which of them hold a match
                // for a search that stays. The child list is read again when it is next asked for (#186), the
                // matches now (#187).
                m_childFoldersLoaded = false;
                loadVisibleFolders();
            }
            LibraryNode::refreshCache(flushCache);
        }

        void VirtualFolderNode::loadVisibleFolders() const
        {
            m_visibleFolderIds.emplace();
            if (!m_folderSearchTerms.empty())
            {
                m_visibleFolderIds = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks(m_folderSearchTerms);
            }
        }

        int64_t VirtualFolderNode::getChildFolderCount() const
        {
            if (!m_childFoldersLoaded)
            {
                auto &folderDb = theTrackLibrary.getFolderDatabase();
                m_childFolders = folderDb.getChildFolders(m_folderId);
                m_childFoldersLoaded = true;
                spdlog::debug("VirtualFolderNode::getChildFolderCount for folder ID {}: {} child folders loaded",
                             m_folderId, m_childFolders.size());
            }
            return static_cast<int64_t>(m_childFolders.size());
        }

        VirtualFolderNode::RowType VirtualFolderNode::getRowType(RowIndex_t rowIndex) const
        {
            RowIndex_t currentRow = 0;
            
            // First row is parent ".." if we have a parent
            if (hasParent())
            {
                if (rowIndex == currentRow)
                {
                    //spdlog::debug("VirtualFolderNode::getRowType - row {} is ParentFolder", rowIndex);
                    return RowType::ParentFolder;
                }
                currentRow++;
            }
            
            // Next rows are child folders
            RowIndex_t childFolderCount = getChildFolderCount();
            if (childFolderCount > 0 && rowIndex < currentRow + childFolderCount)
            {
                // spdlog::debug("VirtualFolderNode::getRowType - row {} is ChildFolder", rowIndex);
                return RowType::ChildFolder;
            }
            
            // Remaining rows are tracks
            // spdlog::debug("VirtualFolderNode::getRowType - row {} is Track", rowIndex);
            return RowType::Track;
        }

        bool VirtualFolderNode::getNumberOfRows(int64_t &outCount) const
        {
            // Get track count - lazy load if needed
            if (m_cachedRowCount == -1)
            {
                m_cachedRowCount = theTrackLibrary.getTotalTrackCount(m_queryArgs);
                spdlog::info("VirtualFolderNode::getNumberOfRows - loaded track count for folder ID {}: {}",
                            m_folderId, m_cachedRowCount);
            }
            // -1 is the count query's failure, not a number of rows: added to the folder rows it hid the last one,
            // or made the total negative (#119). Not cached - -1 is also "not loaded", so the next call asks again.
            if (m_cachedRowCount < 0)
            {
                spdlog::error("VirtualFolderNode::getNumberOfRows: the track count for folder ID {} failed", m_folderId);
                outCount = 0;
                return false;
            }
            int64_t trackCount = m_cachedRowCount;

            // Add folder rows
            int64_t childFolderCount = getChildFolderCount();
            int64_t folderRows = childFolderCount;
            if (hasParent())
                folderRows++; // Add 1 for parent ".."

            outCount = folderRows + trackCount;

            spdlog::info("VirtualFolderNode::getNumberOfRows for '{}' (ID {}): hasParent={}, childFolders={}, tracks={}, total={}",
                        getName(), m_folderId, hasParent(), childFolderCount, trackCount, outCount);

            return true;
        }

        const TrackInfo *VirtualFolderNode::getTrackInfoForRow(RowIndex_t rowIndex) const
        {
            // Determine what type of row this is
            RowType rowType = getRowType(rowIndex);
            
            if (rowType != RowType::Track)
            {
                // Not a track row
                return nullptr;
            }
            
            // Calculate the adjusted track index
            int64_t trackOffset = 0;
            if (hasParent())
                trackOffset++;
            trackOffset += getChildFolderCount();
            
            // Call base implementation with adjusted index
            int64_t adjustedIndex = rowIndex - trackOffset;
            spdlog::debug("VirtualFolderNode::getTrackInfoForRow - row {} -> adjusted index {}", rowIndex, adjustedIndex);
            const TrackInfo* result = LibraryNode::getTrackInfoForRow(adjustedIndex);
            if (!result) {
                spdlog::warn("VirtualFolderNode::getTrackInfoForRow - LibraryNode returned nullptr for adjusted index {}", adjustedIndex);
            }
            return result;
        }

        TrackInfosForOperationResult VirtualFolderNode::getAllTrackInfosForOperation() const
        {
            auto result = LibraryNode::getAllTrackInfosForOperation();
            result.nonApplicableCount = (hasParent() ? 1 : 0) + static_cast<int>(getChildFolderCount());
            return result;
        }

        std::optional<RowIndex_t> VirtualFolderNode::getRowForTrackId(TrackId trackId) const
        {
            // The track rows come after the parent row and the child folder rows.
            const auto index = LibraryNode::trackIndexInQuery(trackId);
            if (!index)
            {
                return std::nullopt;
            }
            return *index + (hasParent() ? 1 : 0) + static_cast<RowIndex_t>(getChildFolderCount());
        }

        CellRenderInfo VirtualFolderNode::getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const
        {
            CellRenderInfo info;

            // Check column type by index
            // We know the standard track columns from LibraryNode
            // Column 0 = Title, Column 1 = Artist, Column 2 = Album, etc.
            std::string columnName;
            if (columnIndex == 0) columnName = "title";
            else if (columnIndex == 1) columnName = "artist_name";
            else if (columnIndex == 2) columnName = "album_title";
            // For all other columns, we'll return empty text for folder rows
            RowType rowType = getRowType(rowIndex);
            
            if (rowType == RowType::ParentFolder)
            {
                // Parent folder navigation
                if (columnName == "title")
                {
                    info.text = "📁 ..";
                    info.state = RenderState::Accent;
                }
                else if (columnName == "artist_name")
                {
                    info.text = "(parent folder)";
                    info.state = RenderState::Subdued;
                }
                // All other columns remain empty for parent folder row
            }
            else if (rowType == RowType::ChildFolder)
            {
                // Child folder
                int64_t folderIndex = rowIndex;
                if (hasParent())
                    folderIndex--; // Adjust for parent row
                
                if (folderIndex >= 0 && folderIndex < static_cast<int64_t>(m_childFolders.size()))
                {
                    const auto &childFolder = m_childFolders[folderIndex];

                    if (columnName == "title")
                    {
                        info.text = "📁 " + childFolder.name;

                        // Check if folder should be grayed out due to filter. The terms are read in
                        // place: getCurrentSearchTerms() returns a copy, and this runs per painted cell (#142).
                        // The terms as typed, not the FTS part of them: artist:X alone leaves no FTS terms (#234).
                        if (!m_folderSearchTerms.empty() && m_visibleFolderIds && !m_visibleFolderIds->contains(childFolder.folderId))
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
                        info.text = std::to_string(childFolder.trackCount) + " tracks";
                        info.state = RenderState::Subdued;
                    }
                    // All other columns remain empty for child folder rows
                }
            }
            else
            {
                // Regular track - adjust index and get track directly from base class
                // We can't call LibraryNode::getCellRenderInfo because it uses virtual dispatch
                // on getTrackInfoForRow, which would double-adjust the index
                int64_t trackOffset = 0;
                if (hasParent())
                    trackOffset++;
                trackOffset += getChildFolderCount();
                int64_t adjustedIndex = rowIndex - trackOffset;

                // Call base class getTrackInfoForRow directly (not via virtual dispatch)
                const auto track = LibraryNode::getTrackInfoForRow(adjustedIndex);

                // Both of these avoid virtual dispatch, for the same reason the row index had to be
                // adjusted by hand above. renderStateForTrack is static and shared with LibraryNode, so
                // the two cannot drift apart - this used to be a second copy of the same rules.
                return {.text = LibraryNode::getCellTextForTrack(track, columnIndex), .state = LibraryNode::renderStateForTrack(track)};
            }
            
            return info;
        }
        
        bool VirtualFolderNode::parentHasDifferentType() const
        {
            return getParent()->m_refTypeNameForSingleObject != m_refTypeNameForMultipleObjects;
        }

        RowActivationResult VirtualFolderNode::onRowActivated(RowIndex_t rowIndex)
        {
            RowActivationResult result;
            RowType rowType = getRowType(rowIndex);
            
            spdlog::info("VirtualFolderNode::onRowActivated - row: {}, rowType: {}", 
                        rowIndex, 
                        rowType == RowType::ParentFolder ? "ParentFolder" : 
                        rowType == RowType::ChildFolder ? "ChildFolder" : "Track");
            
            if (rowType == RowType::ParentFolder)
            {
                if (parentHasDifferentType())
                {
                    // move to the real raw root ;)
                    // This is a root folder, navigate back to the Folders overview
                    // The parent of this node should be VirtualFoldersOverview
                    auto *parent = getParent();

                    result.type = RowActivationResultType::NavigateToNode;
                    result.newNode = parent;
                    if (result.newNode)
                    {
                        result.newNode->retain(REFCOUNT_DEBUG_ARGS); // Caller must release
                    }
                }
                else
                {
                    // Navigate to parent folder
                    auto &folderDb = theTrackLibrary.getFolderDatabase();
                    auto folderInfo = folderDb.getFolderById(m_folderId);
                
                    if (folderInfo)
                    {
                        if (folderInfo->parentId >= 0)
                        {
                            // Regular parent folder - create another VirtualFolderNode
                            auto parentInfo = folderDb.getFolderById(folderInfo->parentId);
                            if (parentInfo)
                            {
                                result.type = RowActivationResultType::NavigateToNode;
                                result.newNode = new VirtualFolderNode{getParent(), *parentInfo}; // Its one reference is the caller's
                            }
                        }
                        else
                        {
                            // This is a root folder, navigate back to the Folders overview
                            // The parent of this node should be VirtualFoldersOverview
                            auto *parent = getParent();

                            result.type = RowActivationResultType::NavigateToNode;
                            result.newNode = parent;
                            if (result.newNode)
                            {
                                result.newNode->retain(REFCOUNT_DEBUG_ARGS); // Caller must release
                            }
                        }
                    }
                }
            }
            else if (rowType == RowType::ChildFolder)
            {
                // Navigate to child folder
                // Calculate which child folder this is
                int64_t folderIndex = rowIndex;
                if (hasParent())
                    folderIndex--; // Skip the parent ".." row
                
                spdlog::info("  Child folder row - rowIndex: {}, folderIndex: {}, m_childFolders.size: {}", 
                            rowIndex, folderIndex, m_childFolders.size());
                
                if (folderIndex >= 0 && folderIndex < static_cast<int64_t>(m_childFolders.size()))
                {
                    const auto &childFolder = m_childFolders[folderIndex];
                    spdlog::info("  Creating VirtualFolderNode for child folder '{}' (ID: {})", 
                                childFolder.name, childFolder.folderId);
                    result.type = RowActivationResultType::NavigateToNode;
                    // The parent of the child folder is THIS node, not our parent!
                    result.newNode = new VirtualFolderNode{this, childFolder}; // Its one reference is the caller's
                }
                else
                {
                    spdlog::error("  Invalid folder index: {} (m_childFolders.size: {})", 
                                 folderIndex, m_childFolders.size());
                }
            }
            else
            {
                // Regular track. Delegate with the ORIGINAL row index rather than deciding here: the base
                // looks the track up through the virtual getTrackInfoForRow(), which is this class's
                // override and applies the parent/child-folder offset itself - so the adjustment happens
                // exactly once. Deciding locally is how this branch came to still answer PlayTrack for a
                // track the base had already learned to treat as missing.
                return BaseNode::onRowActivated(rowIndex);
            }

            return result;
        }

        TrackInfosForOperationResult VirtualFolderNode::getTrackInfosForOperation(const std::vector<RowIndex_t>& selectedRows) const
        {
            TrackInfosForOperationResult result;
            auto& folderDb = theTrackLibrary.getFolderDatabase();
            
            for (const auto& rowIndex : selectedRows)
            {
                const auto rowType = getRowType(rowIndex);
                
                if (rowType == RowType::ParentFolder)
                {
                    // ".." folder - cannot be added to working set
                    result.nonApplicableCount++;
                }
                else if (rowType == RowType::ChildFolder)
                {
                    // Get the folder index
                    int64_t folderIndex = rowIndex;
                    if (hasParent())
                        folderIndex--; // Adjust for parent ".." row
                    
                    if (folderIndex >= 0 && folderIndex < static_cast<int64_t>(m_childFolders.size()))
                    {
                        const auto& childFolder = m_childFolders[folderIndex];
                        
                        // Get all tracks recursively from this folder
                        const auto allChildFolders = folderDb.getAllChildFolders({childFolder.folderId});
                        
                        // Build query to get all tracks from these folders
                        TrackQueryArgs args;
                        args.folderIds = std::vector<FolderId>{allChildFolders.begin(), allChildFolders.end()};
                        assert(args.recursive == false); // We already have all child folders
                        args.usePaging = false;
                        
                        // Get all tracks from these folders
                        const auto tracks = theTrackLibrary.getTracks(args);
                        result.trackInfos.insert(result.trackInfos.end(), tracks.begin(), tracks.end());
                    }
                    else
                    {
                        result.nonApplicableCount++;
                    }
                }
                else if (rowType == RowType::Track)
                {
                    // Regular track - use base implementation
                    const auto* trackInfo = getTrackInfoForRow(rowIndex);
                    if (trackInfo != nullptr)
                    {
                        result.trackInfos.push_back(*trackInfo);
                    }
                    else
                    {
                        result.nonApplicableCount++;
                    }
                }
            }
            
            return result;
        }

        bool VirtualFolderNode::setSearchTerms(const std::vector<std::string> &searchTerms)
        {
            // First, call parent implementation for track filtering
            if (!LibraryNode::setSearchTerms(searchTerms))
            {
                return false;
            }

            m_folderSearchTerms = searchTerms;
            loadVisibleFolders();

            return true;
        }

        std::vector<std::string> VirtualFolderNode::getCurrentSearchTerms() const
        {
            return LibraryNode::getCurrentSearchTerms();
        }

        bool VirtualFolderNode::shouldBeSubduedInNav() const
        {
            // Use the shared filter state from TrackLibrary
            if (!theTrackLibrary.hasFolderFilter())
            {
                return false;
            }

            // Gray out if this folder is NOT in the visible set. An empty set is a search without a match, so
            // every folder is grayed out; a search that failed never reaches the shared state (#201).
            return !theTrackLibrary.getVisibleFolderIds().contains(m_folderId);
        }

    } // namespace database
} // namespace jucyaudio