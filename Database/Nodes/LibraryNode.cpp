#include <Database/Nodes/LibraryNode.h>
#include <Database/Nodes/RootNode.h>
#include <Utils/AssortedUtils.h>
#include <Utils/FilterParser.h>
#include <cassert>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    // anonymous namespace: defines are only valid in this translation unit
    namespace
    {
        enum class Column : ColumnIndex_t
        {
            Title = 0,
            Artist,
            Album,
            AlbumArtist,
            TrackNumber,
            DiscNumber,
            Year,
            Duration,
            Bitrate,
            Codec,
            SampleRate,
            Channels,
            FileSize,
            BPM,
            Key,
            Intro,
            Outro,
            Rating,
            LikedStatus,
            PlayCount,
            LastPlayed,
            DateAdded,
            LastScanned,
            TrackId,
            Filepath,
            Filename,
            LastModified
        };
    } // namespace

    namespace database
    {
        const DataActions LibraryNodeActions{
            DataAction::CreateWorkingSet, DataAction::CreateMix, DataAction::RunBpmAnalysis, DataAction::Delete};

        const DataActions LibraryRowActions{DataAction::Play,
            DataAction::CreateWorkingSet,
            DataAction::CreateMix,
            DataAction::ShowDetails,
            DataAction::CopyToClipboard,
            DataAction::DeleteTracksFromLibrary,
            DataAction::RunBpmAnalysis,
            DataAction::CheckFilesOnDisk};

        const std::vector<DataColumn> LibraryColumns = {
            DataColumn{(ColumnIndex_t)Column::Title, "title", "Title", 200, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::Artist, "artist_name", "Artist", 150, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::Album, "album_title", "Album", 150, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::AlbumArtist, "album_artist_name", "Album Artist", 150, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::TrackNumber, "track_number", "Track #", 60, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::DiscNumber, "disc_number", "Disc #", 60, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Year, "year", "Year", 60, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Duration, "duration", "Duration", 100, ColumnAlignment::Right, ColumnDataTypeHint::Duration},
            DataColumn{(ColumnIndex_t)Column::Bitrate, "bitrate", "Bitrate", 80, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Codec, "codec_name", "Codec", 60, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::SampleRate, "samplerate", "Sample Rate", 90, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Channels, "channels", "Channels", 70, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::FileSize, "filesize_bytes", "File Size", 90, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::BPM, "bpm", "BPM", 80, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Key, "key_string", "Key", 50, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::Intro, "intro_end", "Intro", 80, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Outro, "outro_start", "Outro", 80, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Rating, "rating", "Rating", 70, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::LikedStatus, "liked_status", "Liked", 60, ColumnAlignment::Center, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::PlayCount, "play_count", "Play Count", 80, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::LastPlayed, "last_played", "Last Played", 120, ColumnAlignment::Left, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::DateAdded, "date_added", "Date Added", 120, ColumnAlignment::Left, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::LastScanned, "last_scanned", "Last Scanned", 120, ColumnAlignment::Left, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::TrackId, "track_id", "Track ID", 80, ColumnAlignment::Right, ColumnDataTypeHint::Integer},
            DataColumn{(ColumnIndex_t)Column::Filepath, "(SELECT COALESCE(actual_path, root_path, '') FROM Folders WHERE Folders.folder_id = Tracks.folder_id) || '/' || filename", "Path", 200, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::Filename, "filename", "Name", 150, ColumnAlignment::Left, ColumnDataTypeHint::String},
            DataColumn{(ColumnIndex_t)Column::LastModified, "last_modified_fs", "Last Modified", 120, ColumnAlignment::Left, ColumnDataTypeHint::Integer},
        };

        const DataActions &LibraryNode::getNodeActions() const
        {
            return LibraryNodeActions;
        }

        const DataActions &LibraryNode::getRowActions([[maybe_unused]] RowIndex_t rowIndex) const
        {
            return LibraryRowActions;
        }

        LibraryNode::~LibraryNode()
        {
            // No dynamic memory to clean up, but we can log if needed
            // spdlog::debug("LibraryNode destructor called, cleaning up resources if any.");
            m_tracks.clear();
        }

        LibraryNode::LibraryNode(INavigationNode *root,
            const std::string &name,
            std::string_view typeNameForSingleObject,
            std::string_view typeNameForMultipleObjects)
            : BaseNode{root, name.empty() ? getLibraryRootNodeName() : name, typeNameForSingleObject, typeNameForMultipleObjects},
              m_bCacheInitialized{false}
        {
        }

        bool LibraryNode::expand([[maybe_unused]] std::vector<INavigationNode *> &outChildren)
        {
            assert(false && "you should first check with canExpand before you call this...");
            return false;
        }

        bool LibraryNode::canExpand()
        {
            return false;
        }

        bool LibraryNode::deleteTracksFromLibrary(const std::vector<TrackId> &trackIds, bool deleteFiles, size_t &filesNotDeleted)
        {
            filesNotDeleted = 0;
            if (trackIds.empty())
            {
                return true;
            }

            if(!theTrackLibrary.isInitialised())
            {
                spdlog::error("[LibraryNode] Cannot delete tracks: TrackLibrary not initialised");
                return false;
            }

            auto& db = theTrackLibrary.getTrackDatabase();

            // The library rows go first and the files after them (#177). The other order deleted the files and then,
            // when the database refused, reported failure with the library still listing files that were gone. This
            // way a failure leaves either everything in place, or a file on disk that the library no longer lists -
            // which the next scan of its folder adds back.
            //
            // Step 1: where the files are, while the rows that say so still exist.
            std::vector<std::filesystem::path> filesToDelete;
            size_t filesWithoutPath = 0;
            if (deleteFiles)
            {
                for (const auto trackId : trackIds)
                {
                    const auto trackInfo = theTrackLibrary.getTrackById(trackId);
                    if (!trackInfo.has_value())
                    {
                        spdlog::warn("[LibraryNode] Track {} not found, skipping file deletion", trackId);
                        continue;
                    }

                    auto fullPath = db.reconstructFullPath(trackInfo.value());
                    if (fullPath.empty())
                    {
                        spdlog::warn("[LibraryNode] Cannot reconstruct path for track {}, skipping file deletion", trackId);
                        ++filesWithoutPath;
                        continue;
                    }
                    filesToDelete.push_back(std::move(fullPath));
                }
            }

            // Step 2: the library rows, in one transaction. Nothing has been deleted yet if this fails.
            const auto result = db.deleteTracksFromLibrary(trackIds);
            if (!result.isOk())
            {
                spdlog::error("[LibraryNode] Failed to delete tracks from database: {}", result.errorMessage);
                return false;
            }

            // Step 3: the files.
            size_t filesDeleted = 0;
            filesNotDeleted = filesWithoutPath;
            for (const auto &fullPath : filesToDelete)
            {
                // exists() follows symbolic links, remove() does not. Asking first leaves a link alone whose target
                // is away - a volume that is offline - rather than deleting the link.
                std::error_code ec;
                const bool present = std::filesystem::exists(fullPath, ec);
                if (ec)
                {
                    spdlog::error("[LibraryNode] Cannot tell whether the file exists: {} - Error: {}", pathToString(fullPath), ec.message());
                    ++filesNotDeleted;
                }
                else if (!present)
                {
                    spdlog::warn("[LibraryNode] File does not exist: {}, skipping", pathToString(fullPath));
                }
                else if (std::filesystem::remove(fullPath, ec))
                {
                    spdlog::info("[LibraryNode] Deleted file: {}", pathToString(fullPath));
                    ++filesDeleted;
                }
                else if (ec)
                {
                    spdlog::error("[LibraryNode] Failed to delete file: {} - Error: {}", pathToString(fullPath), ec.message());
                    ++filesNotDeleted;
                }
                else
                {
                    // remove() returns false without an error when there was nothing to remove: the file went away
                    // between the two calls.
                    spdlog::warn("[LibraryNode] File disappeared before it could be deleted: {}", pathToString(fullPath));
                }
            }

            // Step 4: Refresh cache to update UI
            refreshCache(true); // Force reload

            spdlog::info("[LibraryNode] Deleted {} track(s) from library. Files deleted: {}, not deleted: {}", trackIds.size(), filesDeleted, filesNotDeleted);

            return true;
        }

        const std::vector<DataColumn> &LibraryNode::getColumns() const
        {
            return LibraryColumns;
        }

        bool LibraryNode::getNumberOfRows(int64_t &outCount) const
        {
            const auto start{std::chrono::high_resolution_clock::now()};
            if (m_cachedRowCount == -1)
            {
                m_cachedRowCount = theTrackLibrary.getTotalTrackCount(m_queryArgs);
            }
            // -1 is the count query's failure, not a number of rows (#119); asked again next time.
            if (m_cachedRowCount < 0)
            {
                spdlog::error("LibraryNode::getNumberOfRows: the track count failed");
                outCount = 0;
                return false;
            }
            outCount = m_cachedRowCount;
            const auto end{std::chrono::high_resolution_clock::now()};
            const auto duration{std::chrono::duration_cast<std::chrono::microseconds>(end - start)};
            if (duration.count() > 100)
                spdlog::info("LibraryNode::getNumberOfRows took {} us", duration.count());
            return true;
        }

        bool LibraryNode::getAggregateStats(AggregateStats& outStats) const
        {
            if(!theTrackLibrary.isInitialised())
            {
                outStats.reset();
                return false;
            }
            const auto& trackDb = theTrackLibrary.getTrackDatabase();

            return trackDb.getAggregateStats(m_queryArgs, outStats);
        }

        bool LibraryNode::setSortOrder(const std::vector<SortOrderInfo> &sortOrders)
        {
            m_queryArgs.sortBy = sortOrders;
            m_bCacheInitialized = false;
            m_cachedRowCount = -1;
            return true;
        }

        std::vector<SortOrderInfo> LibraryNode::getCurrentSortOrder() const
        {
            return m_queryArgs.sortBy;
        }

        bool LibraryNode::setSearchTerms(const std::vector<std::string> &searchTerms)
        {
            // Parse the search string to extract filter criteria
            if (!searchTerms.empty() && !searchTerms[0].empty())
            {
                const auto parsed = utils::parseFilterString(searchTerms[0]);

                // Store the parsed filter criteria
                m_queryArgs.filterCriteria = parsed.criteria;

                // Update search terms with only the remaining text (for FTS5)
                if (!parsed.remainingText.empty())
                {
                    m_queryArgs.searchTerms = {parsed.remainingText};
                }
                else
                {
                    m_queryArgs.searchTerms.clear();
                }

                spdlog::info("Filter parsing: {} criteria extracted, remaining text: '{}'",
                    parsed.criteria.size(), parsed.remainingText);
            }
            else
            {
                // Clear both search terms and filters
                m_queryArgs.searchTerms.clear();
                m_queryArgs.filterCriteria.clear();
            }

            m_bCacheInitialized = false;
            m_cachedRowCount = -1;
            return true;
        }

        std::vector<std::string> LibraryNode::getCurrentSearchTerms() const
        {
            return m_queryArgs.searchTerms;
        }

        CellRenderInfo LibraryNode::getCellRenderInfo(RowIndex_t rowIndex, ColumnIndex_t columnIndex) const
        {
            // Called for every cell of every painted row: one lookup of the row's track serves the text
            // and the state, and nothing is logged (#142).
            const auto track = getTrackInfoForRow(rowIndex);

            return {.text = getCellTextForTrack(track, columnIndex), .state = renderStateForTrack(track)};
        }

        RenderState LibraryNode::renderStateForTrack(const TrackInfo *track)
        {
            if (track == nullptr)
            {
                return RenderState::Normal;
            }

            // Missing is checked first, and outranks everything below it. A missing 128 kbps MP3 is a
            // problem because it is missing, not because it is 128 kbps, and Subdued would bury exactly
            // the row the user needs to see. Accent rather than Inactive: Inactive is a hardcoded grey
            // that is all but indistinguishable from Subdued in a dark theme, so a missing low-bitrate
            // MP3 would look no different from a present one.
            if (track->is_missing)
            {
                return RenderState::Accent;
            }

            // Check if this is an MP3 track by looking at the filename extension
            // TODO: codec_name field is empty in database - should be populated during scanning
            const auto& filename = track->filename;
            const bool isMp3 = filename.ends_with(".mp3") || filename.ends_with(".MP3");

            // MP3 tracks below 320 kbps are shown in subdued (gray) color to make high-quality tracks stand out
            if (isMp3 && track->bitrate < 320)
            {
                return RenderState::Subdued;
            }

            return RenderState::Normal;
        }

        std::string LibraryNode::getCellTextForTrack(const TrackInfo* track, ColumnIndex_t index) const
        {
            if (track == nullptr)
            {
                return {};
            }

            switch (static_cast<Column>(index))
            {
            case Column::Title:
                return track->title;
            case Column::Artist:
                return track->artist_name;
            case Column::Album:
                return track->album_title;
            case Column::AlbumArtist:
                return track->album_artist_name;
            case Column::TrackNumber:
                return track->track_number > 0 ? std::to_string(track->track_number) : "";
            case Column::DiscNumber:
                return track->disc_number > 0 ? std::to_string(track->disc_number) : "";
            case Column::Year:
                return track->year > 0 ? std::to_string(track->year) : "";
            case Column::Duration:
                return durationToString(track->duration);
            case Column::Bitrate:
                return track->bitrate > 0 ? std::to_string(track->bitrate) : "";
            case Column::Codec:
                return track->codec_name;
            case Column::SampleRate:
                return track->samplerate > 0 ? std::to_string(track->samplerate) : "";
            case Column::Channels:
                return track->channels > 0 ? std::to_string(track->channels) : "";
            case Column::FileSize:
                if (track->filesize_bytes > 0)
                {
                    // Format file size in human-readable format
                    const auto size = track->filesize_bytes;
                    if (size < 1024)
                        return std::format("{} B", size);
                    else if (size < 1024 * 1024)
                        return std::format("{:.1f} KB", size / 1024.0);
                    else if (size < 1024 * 1024 * 1024)
                        return std::format("{:.1f} MB", size / (1024.0 * 1024.0));
                    else
                        return std::format("{:.2f} GB", size / (1024.0 * 1024.0 * 1024.0));
                }
                return "";
            case Column::BPM:
                if (track->bpm.has_value())
                {
                    return std::format("{:.2f}", static_cast<double>(track->bpm.value()) / BPM_NORMALIZATION);
                }
                return "-";
            case Column::Key:
                return track->key_string;
            case Column::Intro:
                return track->intro_end.has_value() ? durationToString(*track->intro_end) : "-";
            case Column::Outro:
                if (track->outro_start.has_value())
                {
                    using ms = std::chrono::milliseconds;
                    ms remaining = track->duration - *track->outro_start;
                    return durationToString(remaining);
                }
                return "-";
            case Column::Rating:
                return ""; // Rating feature not implemented (column kept for future use)
            case Column::LikedStatus:
                return ""; // Liked status feature not implemented (column kept for future use)
            case Column::PlayCount:
                return track->play_count > 0 ? std::to_string(track->play_count) : "";
            case Column::LastPlayed:
                return track->last_played.time_since_epoch().count() > 0 ? timestampToString(track->last_played) : "";
            case Column::DateAdded:
                return track->date_added.time_since_epoch().count() > 0 ? timestampToString(track->date_added) : "";
            case Column::LastScanned:
                return track->last_scanned.time_since_epoch().count() > 0 ? timestampToString(track->last_scanned) : "";
            case Column::TrackId:
                return std::to_string(track->trackId);
            case Column::Filepath:
                return pathToString(track->reconstructFullPath());
            case Column::Filename:
                return track->filename;
            case Column::LastModified:
                return jucyaudio::timestampToString(track->last_modified_fs);
            default:
                spdlog::warn("Invalid column index {} for LibraryRow", index);
                return "";
            }
        }

        std::string LibraryNode::getCellText(RowIndex_t rowIndex, ColumnIndex_t index) const
        {
            const auto track{getTrackInfoForRow(rowIndex)};  // Use virtual dispatch
            return getCellTextForTrack(track, index);
        }

        ObjectId LibraryNode::getObjectIdForRow(RowIndex_t rowIndex) const
        {
            const auto trackInfo{getTrackInfoForRow(rowIndex)};
            return trackInfo ? trackInfo->trackId : 0;
        }

        const TrackInfo *LibraryNode::getTrackInfoForRow(RowIndex_t rowIndex) const
        {
            // Whatever invalidated the held page - a new sort, a new search, a lookup that wants a fresh
            // read - made the other page as old.
            if (!m_bCacheInitialized)
            {
                dropOtherPage();
            }

            const auto wantedOffset = (rowIndex / QUERY_PAGE_SIZE) * QUERY_PAGE_SIZE;
            if (!m_bCacheInitialized || wantedOffset != m_queryArgs.offset)
            {
                // The page being left is kept as the other page. Rows on both sides of a page boundary are
                // on screen together for as long as the view is scrolled across it, and with one page held
                // every paint loaded both pages again, one evicting the other (#127). Two pages are enough
                // for that: a viewport is far shorter than a page, so it never shows three.
                //
                // Only a page whose read succeeded is kept. One that failed - empty, cut short, or without
                // its tags - is shown for as long as it is the held page, as it always was, and read again
                // the next time it is asked for.
                const bool otherIsWanted = m_bCacheInitialized && m_otherPageOffset == wantedOffset;
                if (m_bCacheInitialized)
                {
                    std::swap(m_tracks, m_otherPage);
                    if (m_heldPageRead)
                    {
                        m_otherPageOffset = m_queryArgs.offset;
                    }
                    else
                    {
                        dropOtherPage();
                    }
                }
                m_queryArgs.offset = wantedOffset;
                if (otherIsWanted)
                {
                    m_heldPageRead = true; // or it would not have been kept
                }
                else
                {
                    loadHeldPage();
                }
                m_bCacheInitialized = true;
            }

            const auto targetIndex = rowIndex - m_queryArgs.offset;
            if (targetIndex >= m_tracks.size())
            {
                spdlog::warn("Target index {} is out of bounds for the current track cache size {} (rowIndex={}, offset={})",
                    targetIndex,
                    m_tracks.size(),
                    rowIndex,
                    m_queryArgs.offset);
                return nullptr;
            }
            return &m_tracks[targetIndex];
        }

        void LibraryNode::loadHeldPage() const
        {
            // The form of getTracks that says whether the read worked. What a failed read did return
            // stays in m_tracks and is shown.
            m_heldPageRead = theTrackLibrary.getTracks(m_queryArgs, m_tracks).isOk();
        }

        void LibraryNode::dropOtherPage() const
        {
            m_otherPage.clear();
            m_otherPageOffset.reset();
        }

        std::optional<RowIndex_t> LibraryNode::getRowForTrackId(TrackId trackId) const
        {
            return trackIndexInQuery(trackId);
        }

        TrackInfosForOperationResult LibraryNode::getAllTrackInfosForOperation() const
        {
            // The same statement a page is loaded with, without the LIMIT, so the tracks come in the
            // order the view shows them. Walking the rows instead, as BaseNode does, loads the view page
            // by page - each page a statement that skips every row before it - and leaves the node
            // holding the last page instead of the one on screen (#128). The tags are still read a page
            // of tracks at a time, by getTracks.
            auto args = m_queryArgs;
            args.usePaging = false;
            args.offset = 0;
            TrackInfosForOperationResult result;
            result.trackInfos = theTrackLibrary.getTracks(args);
            return result;
        }

        std::optional<RowIndex_t> LibraryNode::trackIndexInQuery(TrackId trackId) const
        {
            if (trackId < 0)
            {
                return std::nullopt;
            }
            if (m_bCacheInitialized)
            {
                const auto onPage = std::ranges::find(m_tracks, trackId, &TrackInfo::trackId);
                if (onPage != m_tracks.end())
                {
                    return static_cast<RowIndex_t>(m_queryArgs.offset) + static_cast<RowIndex_t>(onPage - m_tracks.begin());
                }
                // The other held page too. A playlist that moves on to a track there would otherwise rank the track
                // with a statement over the whole view and read a page it already holds (#144).
                if (m_otherPageOffset)
                {
                    const auto onOtherPage = std::ranges::find(m_otherPage, trackId, &TrackInfo::trackId);
                    if (onOtherPage != m_otherPage.end())
                    {
                        return *m_otherPageOffset + static_cast<RowIndex_t>(onOtherPage - m_otherPage.begin());
                    }
                }
            }

            // One statement for the ids of the whole view, in its order. Walking the rows instead loads
            // the view page by page, each page a query that skips everything before it.
            auto args = m_queryArgs;
            args.usePaging = false;
            args.offset = 0;
            // This statement and each page of the view are ordered by the same complete order
            // (SqliteStatementConstruction::addOrderByClause), so the position of the track in the list
            // is its row, as long as nothing changed in between.
            const auto ids = theTrackLibrary.getTrackDatabase().getTrackIds(args);
            const auto found = std::ranges::find(ids, trackId);
            if (found == ids.end())
            {
                return std::nullopt;
            }
            const auto rank = static_cast<RowIndex_t>(found - ids.begin());

            // The rank says which page to look on first, not which row to name. The answer has to be the
            // row this node shows the track on, and two things can make that differ from the rank: a held
            // page that predates a change (playing a track moves it in a view sorted by last played),
            // and rows with equal sort keys, which the id query and a page query may order differently.
            // So the page the rank is on is loaded anew - whatever page was held did not have the track -
            // and the track is looked up on it.
            const auto rowOnHeldPage = [this, trackId]() -> std::optional<RowIndex_t>
            {
                const auto shown = std::ranges::find(m_tracks, trackId, &TrackInfo::trackId);
                if (shown == m_tracks.end())
                {
                    return std::nullopt;
                }
                return static_cast<RowIndex_t>(m_queryArgs.offset) + static_cast<RowIndex_t>(shown - m_tracks.begin());
            };
            m_bCacheInitialized = false;
            if (LibraryNode::getTrackInfoForRow(rank) != nullptr)
            {
                if (const auto row = rowOnHeldPage())
                {
                    return row;
                }
            }

            // The view shows the track, on another page than its rank. That takes rows that moved between
            // the two statements. The pages are read in turn until one has it, which is what finding a
            // row cost before this lookup existed, and is paid only here.
            const auto pageOfRank = rank / QUERY_PAGE_SIZE;
            for (RowIndex_t page = 0; page * QUERY_PAGE_SIZE < ids.size(); ++page)
            {
                if (page == pageOfRank || LibraryNode::getTrackInfoForRow(page * QUERY_PAGE_SIZE) == nullptr)
                {
                    continue;
                }
                if (const auto row = rowOnHeldPage())
                {
                    return row;
                }
            }
            return std::nullopt;
        }

        void LibraryNode::refreshCache(bool flushCache) const
        {
            // if the cache is invalid, or the rowIndex is out of bounds, we need to retrieve the rows
            const auto refreshCache = !m_bCacheInitialized || flushCache;
            if (refreshCache)
            {
                dropOtherPage();
                loadHeldPage();
                m_bCacheInitialized = true;
                if (flushCache)
                {
                    m_cachedRowCount = -1;
                }
            }
        }

        bool LibraryNode::refreshAfterTrackPlayed(TrackId trackId) const
        {
            // Playing writes play_count, last_played and status (incrementTrackPlayCount, playDataRow).
            const auto changedByPlay = [](const std::string &column)
            {
                return column == "last_played" || column == "play_count";
            };
            // Sorted by what playing changes, the track has moved, and other rows with it. Not in a working set:
            // its rows are in their stored positions whatever it was sorted by, because a sort renumbers them
            // once (WorkingSetNode::setSortOrder) and the statement orders by position (addOrderByClause).
            const auto sortedByPlay = m_queryArgs.workingSetId == 0 && std::ranges::any_of(m_queryArgs.sortBy,
                                                                           [&](const SortOrderInfo &sort)
                                                                           {
                                                                               return changedByPlay(sort.columnName);
                                                                           });
            // Filtered by it, the track can have left the view, in a working set too.
            const auto filteredByPlay = std::ranges::any_of(m_queryArgs.filterCriteria,
                [&](const utils::FilterCriterion &criterion)
                {
                    return changedByPlay(utils::mapFieldToColumn(criterion.fieldName));
                });
            const auto viewDependsOnPlay = sortedByPlay || filteredByPlay;
            // A page whose read failed is read again, as refreshCache(true) would.
            const auto current =
                viewDependsOnPlay || !m_bCacheInitialized || !m_heldPageRead ? std::nullopt : theTrackLibrary.getTrackDatabase().getTrackById(trackId);
            if (!current)
            {
                // This class's flush, not an override's: the view keeps its selection by index after this re-read
                // (#186), so only the track rows may move. A folder view's own flush also reads its child folders
                // again, and a folder a running scan has added would then take a row and shift the selected index.
                LibraryNode::refreshCache(true);
                return true;
            }
            // Only what playing wrote. The rest of the row stays as it was read
            // with the page: a field something else has changed since - a BPM analysis, say - could belong on
            // another row of the held order, and a tag read that failed here would drop tags the page has.
            for (auto *page : {&m_tracks, &m_otherPage})
            {
                if (const auto held = std::ranges::find(*page, trackId, &TrackInfo::trackId); held != page->end())
                {
                    held->last_played = current->last_played;
                    held->play_count = current->play_count;
                    held->status = current->status;
                }
            }
            return false;
        }

        const TrackQueryArgs *LibraryNode::getQueryArgs() const
        {
            return &m_queryArgs;
        }

        bool LibraryNode::prepareToShowData()
        {
            return true;
        }

        void LibraryNode::dataNoLongerShowing()
        {
        }

        std::vector<TrackId> LibraryNode::getAllTrackIds() const
        {
            // This will delegate to a new method in the database layer
            return theTrackLibrary.getTrackDatabase().getTrackIds(m_queryArgs);
        }

    } // namespace database
} // namespace jucyaudio
