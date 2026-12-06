#include <Database/Includes/AlbumInfo.h>
#include <Database/Includes/ILibraryRootManager.h>
#include <Database/Sqlite/SqliteFolderDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteTransaction.h>
#include <Utils/AssortedUtils.h> // For pathToString etc.
#include <algorithm>
#include <cassert>
#include <format>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace database
    {
        SqliteFolderDatabase::SqliteFolderDatabase(SqliteDatabase &db)
            : m_db{db}
        {
        }

        bool SqliteFolderDatabase::buildCacheIfNeeded() const
        {
            bool built{false};
            std::ignore = lockBuiltCache(built);
            return built;
        }

        std::unique_lock<std::mutex> SqliteFolderDatabase::lockBuiltCache(bool &built) const
        {
            // The common case first, and under the cache mutex alone: every accessor comes through
            // here, so a valid cache must not wait for the database mutex. Navigation is meant to be
            // answered from the cache without touching the connection, and a long statement elsewhere
            // would otherwise stall the message thread walking the folder tree.
            //
            // The lock that saw the cache valid is the one handed back, so the caller reads under it. The
            // accessors used to build, release, and take the cache mutex again for the read, and an
            // invalidation landing in between emptied the maps they then read from (#36).
            std::unique_lock cacheLock{m_cacheMutex};
            if (m_isCacheValid)
            {
                built = true;
                return cacheLock;
            }
            cacheLock.unlock();

            // Building is the other case, and it needs both, in this order. This function fills the
            // cache from the database, so it holds the cache mutex across statements that each take the
            // database mutex - and it used to take them in that order only, while
            // findOrCreateFolderByPath took them the other way round. Taking the database mutex first
            // here is what makes one order out of the two. It is recursive, so the caller that already
            // holds it - findOrCreateFolderByPath - is unaffected.
            //
            // The database mutex is released when this returns and the cache mutex is not. Releasing out of
            // order acquires nothing, so the lock order still holds.
            std::lock_guard dbLock{m_db.getMutex()};
            cacheLock.lock();

            // Rechecked, because the fast path above released the cache mutex: another thread may have
            // built the whole cache while this one waited for the connection.
            built = m_isCacheValid || buildCacheLocked();
            return cacheLock;
        }

        bool SqliteFolderDatabase::buildCacheLocked() const
        {
            spdlog::debug("Building all folder caches...");

            m_folderInfoFromId.clear();
            m_idFromFolderPath.clear();
            m_childrenFromParents.clear();
            m_parentsFromChildren.clear();

            // One count for every map sized by the number of folders. It used to be read four times.
            size_t folderCount = 0;
            {
                SqliteStatement countStmt{m_db, "SELECT COUNT(*) FROM Folders"};
                if (countStmt.isValid() && countStmt.getNextResult())
                {
                    folderCount = static_cast<size_t>(std::max<int64_t>(countStmt.getInt64(0), 0));
                }
            }
            m_folderInfoFromId.reserve(folderCount);
            m_idFromFolderPath.reserve(folderCount);
            m_childrenFromParents.reserve(folderCount);
            m_parentsFromChildren.reserve(folderCount);

            SqliteStatement stmt{m_db,
                                 "SELECT folder_id, COALESCE(parent_id, -1), name, "
                                 "COALESCE(root_path, ''), COALESCE(actual_path, '') FROM Folders;"};
            if (!stmt.isValid())
            {
                spdlog::error("buildCacheIfNeeded: Failed to prepare statement. DB error: {}", m_db.getLastError());
                return false;
            }

            spdlog::info("buildCacheIfNeeded: Fetching all folders from the database...");

            std::vector<FolderId> roots;
            FolderInfo info{};
            while (stmt.getNextResult())
            {
                info.folderId = stmt.getInt64(0);
                info.parentId = stmt.getInt64(1);
                const char *nameRaw = stmt.getTextRaw(2);
                const char *pathRaw = stmt.getTextRaw(3);
                const char *actualPathRaw = stmt.getTextRaw(4);
                info.name = nameRaw ? nameRaw : "";
                info.path = pathRaw ? pathRaw : "";
                info.actualPath = actualPathRaw ? actualPathRaw : "";
                info.trackCount = 0;

                m_folderInfoFromId[info.folderId] = info;
                if (info.parentId > 0)
                {
                    registerAsParent(info.parentId, info.folderId);
                }
                else
                {
                    roots.push_back(info.folderId);
                }
            }

            // The loop above ends the same way on "no more rows" and on "the step failed", and a read
            // that stopped part way leaves a cache holding some of the folders while claiming to hold
            // them all. Everything below decides what a folder contains from what this loop collected,
            // so there is nothing worth continuing to.
            if (stmt.hasError())
            {
                spdlog::error("buildCacheIfNeeded: the read of Folders stopped early after {} folder(s): {}. The cache stays invalid.",
                    m_folderInfoFromId.size(),
                    m_db.getLastError());
                return false;
            }

            // lookup list for updates of the root_path value
            std::unordered_map<FolderId, std::string> pathUpdates;

            std::vector<FolderId> currentLevel = std::move(roots);
            std::vector<FolderId> nextLevel;

            for (const auto rootId : currentLevel)
            {
                m_parentsFromChildren[rootId] = {rootId};
            }

            size_t visitedCount = 0;
            while (!currentLevel.empty())
            {
                nextLevel.clear();

                for (const auto folderId : currentLevel)
                {
                    auto it = m_folderInfoFromId.find(folderId);
                    if (it == m_folderInfoFromId.end())
                        continue;
                    ++visitedCount;

                    auto &folderInfo = it->second;
                    if (folderInfo.path.empty())
                    {
                        if (folderInfo.parentId <= 0)
                        {
                            folderInfo.path = normalizeForCache(folderInfo.name);
                        }
                        else
                        {
                            auto parentIt = m_folderInfoFromId.find(folderInfo.parentId);
                            if (parentIt != m_folderInfoFromId.end())
                            {
                                folderInfo.path = normalizeForCache(parentIt->second.path + "\\" + folderInfo.name);
                            }
                            else
                            {
                                spdlog::error("buildCacheIfNeeded: Missing parent {} for folder {}", folderInfo.parentId, folderId);
                                return false;
                            }
                        }
                        pathUpdates[folderId] = folderInfo.path;
                    }

                    const auto pf{m_idFromFolderPath.find(folderInfo.path)};
                    if (pf != m_idFromFolderPath.end())
                    {
                        spdlog::error("Found duplicate: Folder {} already exists in m_folderInfoFromId", folderInfo.path);
                        spdlog::error("New ID is {}", folderInfo.folderId);
                        spdlog::error("Existing ID is {}", pf->second);
                        return false;
                    }
                    m_idFromFolderPath[folderInfo.path] = folderInfo.folderId;

                    if (folderInfo.parentId > 0 && !m_parentsFromChildren.contains(folderId))
                    {
                        auto parentChainIt = m_parentsFromChildren.find(folderInfo.parentId);
                        if (parentChainIt == m_parentsFromChildren.end())
                        {
                            spdlog::error("buildCacheIfNeeded: Missing parent chain for {} (parent {})", folderId, folderInfo.parentId);
                            return false;
                        }
                        std::vector<FolderId> chain;
                        chain.reserve(parentChainIt->second.size() + 1);
                        chain.push_back(folderId);
                        chain.insert(chain.end(), parentChainIt->second.begin(), parentChainIt->second.end());
                        m_parentsFromChildren[folderId] = std::move(chain);
                    }

                    auto childrenIt = m_childrenFromParents.find(folderId);
                    if (childrenIt != m_childrenFromParents.end())
                    {
                        for (const auto childId : childrenIt->second)
                        {
                            nextLevel.push_back(childId);
                        }
                    }
                }

                std::swap(currentLevel, nextLevel);
            }
            if (visitedCount != m_folderInfoFromId.size())
            {
                spdlog::error("buildCacheIfNeeded: visited {} folders, expected {}. Orphaned folders likely exist.",
                              visitedCount, m_folderInfoFromId.size());
                return false;
            }

            spdlog::info("buildCacheIfNeeded: complete with {} folders loaded.", m_folderInfoFromId.size());

            if (!pathUpdates.empty())
            {
                updateRootPathValuesInDatabase(pathUpdates);
            }
            // Counted by GROUP BY, which SQLite answers from idx_tracks_parent_filename without reading
            // the rows: about 0.2 s for 1.5 million tracks, where the pass that also read every artist
            // and album title took about 1 s, all of it before the main window showed (#73). That pass
            // is discoverAlbums now.
            SqliteStatement countStmt{m_db, "SELECT folder_id, COUNT(*) FROM Tracks GROUP BY folder_id"};
            if (!countStmt.isValid())
            {
                spdlog::error("buildCacheIfNeeded: could not count the tracks: {}. The cache stays invalid.", m_db.getLastError());
                return false;
            }

            while (countStmt.getNextResult())
            {
                const FolderId folderId = countStmt.getInt64(0);
                const int64_t tracks = countStmt.getInt64(1);

                // Recursive: a folder counts the tracks of every folder below it.
                const auto chain = m_parentsFromChildren.find(folderId);
                if (chain != m_parentsFromChildren.end())
                {
                    for (const auto ancestorId : chain->second)
                    {
                        const auto it = m_folderInfoFromId.find(ancestorId);
                        if (it != m_folderInfoFromId.end())
                        {
                            it->second.trackCount += tracks;
                        }
                    }
                }
            }

            // A count that stopped part way leaves folders short, and a cache marked valid would keep
            // them short until the next invalidation.
            if (countStmt.hasError())
            {
                spdlog::error("buildCacheIfNeeded: the track count stopped early: {}. The cache stays invalid.", m_db.getLastError());
                return false;
            }
            spdlog::info("buildCacheIfNeeded: tracks counted for {:L} folders", m_folderInfoFromId.size());

            m_isCacheValid = true;
            return true;
        }

        bool SqliteFolderDatabase::discoverAlbums() const
        {
            // The database mutex for the whole pass, so the albums it reads, the tracks it reads and the
            // albums it writes are one view of the database. Not the cache mutex: nothing here reads the
            // cache, and the folder tree is read under that one alone.
            //
            // ponytail: one lock for the whole pass, about 1 s on 1.5 million tracks; a statement another
            // thread runs meanwhile waits for it. Read in folder ranges, releasing in between, if that wait shows.
            std::lock_guard dbLock{m_db.getMutex()};
            spdlog::info("discoverAlbums: BEGIN");

            // A wait for another connection's lock of a second at most, for this pass only: it holds the
            // connection's mutex throughout, so the connection's minute would be a minute in which no other
            // thread, the message thread included, can use the database. The transaction below makes the
            // wait moot in WAL mode; this is for a connection that could not switch to WAL (connect() goes on
            // without it), where COMMIT waits for every other connection's readers to finish.
            constexpr int kAlbumPassBusyTimeoutMs{1000};
            m_db.setBusyTimeout(kAlbumPassBusyTimeoutMs);
            struct RestoreBusyTimeout
            {
                SqliteDatabase &db;
                ~RestoreBusyTimeout()
                {
                    db.setBusyTimeout(SqliteDatabase::kBusyTimeoutMs);
                }
            } restoreBusyTimeout{m_db};

            // One deferred transaction around the reads and the writes, so the albums written are decided
            // from one snapshot of the library. If another connection commits in between - a restore from
            // backup writes the library through its own - the first insert fails with SQLITE_BUSY_SNAPSHOT
            // and nothing is written, rather than an album of the old library against a folder id of the
            // new one. It also bounds the wait for another process's write lock: in WAL mode a read
            // transaction that cannot get the write lock fails at once, without the busy handler, so the
            // busy timeout above does not apply to it either. Declared after the guard, so it ends - rolling
            // back if it has to - before the connection's timeout is put back.
            SqliteTransaction snapshot{m_db, SqliteTransaction::Begin::Deferred};
            if (!snapshot)
            {
                spdlog::error("discoverAlbums: could not begin the transaction: {}", snapshot.beginError());
                return false;
            }

            struct ExistingAlbumInfo
            {
                AlbumId albumId{0};
                std::string albumArtist;
                std::string title;
            };

            struct NewAlbumInfo
            {
                std::string albumArtist;
                std::string title;
                FolderId folderId{0};
            };

            // All the albums a folder holds, not one of them. The schema says a folder may hold several -
            // the index is UNIQUE(title, folder_id), and findOrCreateAlbum happily makes a second album
            // in a folder that already has one under another title - so keeping a single entry per
            // folder meant an arbitrary one won, and the assert that used to stand here fired on a
            // layout the database is entitled to hold. Two ways to reach it: an album per disc in one
            // directory, and the v31 folder merge, which moves a loser folder's albums onto the keeper.
            std::unordered_map<FolderId, std::vector<ExistingAlbumInfo>> albumsByFolder;

            SqliteStatement albumQuery{m_db, "SELECT album_id, album_artist, title, folder_id FROM Albums"};
            if (!albumQuery.isValid())
            {
                spdlog::error("discoverAlbums: could not read the albums: {}", m_db.getLastError());
                return false;
            }

            while (albumQuery.getNextResult())
            {
                ExistingAlbumInfo albumInfo;
                albumInfo.albumId = albumQuery.getInt64(0);
                albumInfo.albumArtist = albumQuery.getText(1);
                albumInfo.title = albumQuery.getText(2);
                const FolderId folderId = albumQuery.getInt64(3);
                assert(albumInfo.albumId >= 0 && "Album ID should be non-negative");

                albumsByFolder[folderId].push_back(std::move(albumInfo));
            }

            // What is already there decides what the pass below may add. A short read of this one looks
            // exactly like a folder that has no album yet, and the answer to that is to create one - so
            // a failure here does not merely lose information, it invents an Albums row.
            if (albumQuery.hasError())
            {
                spdlog::error("discoverAlbums: the read of Albums stopped early after {} folder(s): {}. No album is written.",
                    albumsByFolder.size(),
                    m_db.getLastError());
                return false;
            }

            FolderId lastKnownFolderId = -1;
            std::string lastKnownArtistName;
            std::string lastKnownAlbumName;
            bool useThisFolder = true;
            bool folderAlreadyHasAlbum = false;
            // A folder of one track gets no album (the owner's rule). Counted, because every track of a folder,
            // its first one included, is checked against the others (#215).
            int64_t tracksInFolder = 0;

            std::vector<NewAlbumInfo> albums;
            std::unordered_set<FolderId> albumFolders;

            SqliteStatement trackStmt{m_db, "SELECT folder_id, COALESCE(artist_name, ''), COALESCE(album_title, '') FROM Tracks ORDER BY folder_ID ASC"};
            if (!trackStmt.isValid())
            {
                spdlog::error("discoverAlbums: could not read the tracks: {}", m_db.getLastError());
                return false;
            }

            while (trackStmt.getNextResult())
            {
                const FolderId folderId = trackStmt.getInt64(0);
                const char *artistRaw = trackStmt.getTextRaw(1);
                const char *albumRaw = trackStmt.getTextRaw(2);
                const std::string_view artistName{artistRaw ? artistRaw : ""};
                const std::string_view albumName{albumRaw ? albumRaw : ""};

                if (folderId != lastKnownFolderId)
                {
                    if (useThisFolder)
                    {
                        if (!folderAlreadyHasAlbum && (lastKnownFolderId > 0) && tracksInFolder >= 2)
                        {
                            if (albumFolders.contains(lastKnownFolderId))
                            {
                                spdlog::warn("Folder {} already has an album, skipping for folder ID {}", lastKnownFolderId, lastKnownFolderId);
                            }
                            else if (!lastKnownArtistName.empty())
                            {
                                albumFolders.insert(lastKnownFolderId);

                                NewAlbumInfo nai;
                                nai.albumArtist = lastKnownArtistName;
                                nai.title = lastKnownAlbumName;
                                nai.folderId = lastKnownFolderId;
                                albums.push_back(nai);
                            }
                        }
                    }
                    lastKnownArtistName.clear();
                    lastKnownAlbumName.clear();
                    useThisFolder = true;
                    folderAlreadyHasAlbum = false;
                    tracksInFolder = 0;
                    lastKnownFolderId = folderId;
                }
                // The row that starts a folder is checked like every other: it used to only reset the state above,
                // so a folder's album was decided without its first track (#215).
                ++tracksInFolder;
                if (useThisFolder)
                {
                    if (artistName.empty())
                    {
                        useThisFolder = false; // Skip this folder for album creation
                    }
                    else if (albumName.empty())
                    {
                        useThisFolder = false; // Skip this folder for album creation
                    }
                    else if (lastKnownArtistName.empty())
                    {
                        // Does any album this folder holds describe what these tracks say? Asking about
                        // one of them was wrong for a folder holding several: the album that happened
                        // to be read last decided the answer for all of them.
                        const auto item = albumsByFolder.find(folderId);
                        if (item != albumsByFolder.end())
                        {
                            const auto describesTheseTracks = [&](const ExistingAlbumInfo &album)
                            {
                                return album.albumArtist == artistName && album.title == albumName;
                            };

                            if (std::ranges::any_of(item->second, describesTheseTracks))
                            {
                                folderAlreadyHasAlbum = true; // This folder already has this album
                            }
                            else
                            {
                                useThisFolder = false; // Skip this folder for album creation
                            }
                        }
                        if (useThisFolder)
                        {
                            lastKnownArtistName = artistName;
                            lastKnownAlbumName = albumName;
                        }
                    }
                    else if (lastKnownArtistName != artistName || lastKnownAlbumName != albumName)
                    {
                        lastKnownArtistName.clear();
                        lastKnownAlbumName.clear();
                        useThisFolder = false; // Skip this folder for album creation
                    }
                }
            }
            // Checked before the tail block below, not after it, and this is the half that matters.
            //
            // The pass decides a folder's album from the tracks it has seen so far, and it only knows a
            // folder is finished when a row for the next one arrives. A read that stopped early has seen
            // a prefix: the last folder is still pending, so the tail block would add it and the
            // transaction would write it - neither of them having asked whether the read finished. The
            // track that would have disqualified that folder, a second artist or an empty album title,
            // was simply never reached.
            //
            // A wrong Albums row is not corrected by a later pass: that pass finds an album already
            // there and leaves it alone, so it outlives every later one. That is why this returns rather
            // than writing what it has.
            if (trackStmt.hasError())
            {
                spdlog::error(
                    "discoverAlbums: the read of Tracks stopped early: {}. No albums are written from a pass that did not finish.", m_db.getLastError());
                return false;
            }

            if (useThisFolder && !folderAlreadyHasAlbum && lastKnownFolderId > 0 && tracksInFolder >= 2)
            {
                if (!albumFolders.contains(lastKnownFolderId) &&
                    !lastKnownArtistName.empty() && !lastKnownAlbumName.empty())
                {
                    NewAlbumInfo nai;
                    nai.albumArtist = lastKnownArtistName;
                    nai.title = lastKnownAlbumName;
                    nai.folderId = lastKnownFolderId;
                    albums.push_back(nai);
                }
            }
            spdlog::info("discoverAlbums: FINISHED with {:L} new albums", albums.size());

            if (m_afterAlbumReadsForTest)
            {
                m_afterAlbumReadsForTest();
            }

            if (!albums.empty())
            {
                SqliteStatement stmt{m_db, "INSERT INTO Albums (album_artist, title, folder_id) VALUES (?, ?, ?)"};
                for (const auto &item : albums)
                {
                    stmt.addParam(item.albumArtist);
                    stmt.addParam(item.title);
                    stmt.addParam(item.folderId);
                    if (!stmt.execute())
                    {
                        // Also the way out when another connection committed since the reads (SQLITE_BUSY_SNAPSHOT)
                        // or holds the write lock (SQLITE_BUSY). The transaction rolls back as it goes.
                        spdlog::error("discoverAlbums: could not write the album for folder {}: {}", item.folderId, m_db.getLastError());
                        return false;
                    }
                    stmt.reset();
                }
            }
            if (!snapshot.commit())
            {
                spdlog::error("discoverAlbums: the albums could not be committed: {}", m_db.getLastError());
                return false;
            }

            return true;
        }

        void SqliteFolderDatabase::getChildFoldersRecursive(std::unordered_set<FolderId> &allChildIds, FolderId folderId) const
        {
            allChildIds.insert(folderId);

            // Check if we have children for this folder in our cache
            const auto it = m_childrenFromParents.find(folderId);
            if (it != m_childrenFromParents.end())
            {
                // and now, add their children recursively
                for (const auto childId : it->second)
                {
                    getChildFoldersRecursive(allChildIds, childId);
                }
            }
        }

        std::unordered_set<FolderId> SqliteFolderDatabase::getAllChildFolders(const std::vector<FolderId> &folderIdsToScan) const
        {
            // Deliberately unchanged, status and all. Callers of this form cannot be told anything -
            // there is nowhere to put it - so it keeps answering exactly as it always did, out of
            // whatever the cache holds. The overload below is where a caller goes to find out.
            std::unordered_set<FolderId> allChildIds;
            std::ignore = getAllChildFolders(folderIdsToScan, allChildIds);
            return allChildIds;
        }

        DbResult SqliteFolderDatabase::getAllChildFolders(const std::vector<FolderId> &folderIdsToScan, std::unordered_set<FolderId> &results) const
        {
            results.clear();

            // The build happens first and its answer is kept, but the walk runs either way: a caller
            // that wants to show what could be read still can, and the one that must not act on a
            // partial tree has the status to refuse on. Same shape as ITrackDatabase::getTracks.
            bool built{false};
            {
                const auto cacheLock = lockBuiltCache(built);
                for (const auto &folderId : folderIdsToScan)
                {
                    getChildFoldersRecursive(results, folderId);
                }
            }

            if (!built)
            {
                return DbResult::failure(DbResultStatus::ErrorDB,
                    std::format("the folder cache could not be built, so the {} folder(s) below are a partial tree rather than the whole one", results.size()));
            }
            return DbResult::success();
        }

        bool SqliteFolderDatabase::updateRootPathValuesInDatabase(const std::unordered_map<FolderId, std::string> &pathUpdates) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                SqliteStatement stmt{m_db, "UPDATE Folders SET root_path=? WHERE folder_id = ?"};

                for (const auto &item : pathUpdates)
                {
                    stmt.addParam(item.second);
                    stmt.addParam(item.first);
                    if (!stmt.execute())
                    {
                        spdlog::error("Failed to update folder with ID: {}", item.first);
                        return transaction.rollback();
                    }
                    stmt.reset();
                }

                return transaction.commit();
            }
            spdlog::error("updateRootPathValuesInDatabase: Failed to start transaction.");
            return false;
        }

        void SqliteFolderDatabase::invalidateCache() const
        {
            // The database mutex too, in the order this class uses everywhere, and not only for
            // form: findOrCreateFolderByPath holds it from the cache build through the lookup to the
            // insert, and an invalidation landing between the build and the lookup emptied the map it
            // was about to read. The path then looked absent and a second row was inserted for it.
            //
            // The damage did not stay small: buildCacheIfNeeded refuses to finish a cache holding two
            // rows for one path, so from the first duplicate onwards the cache could never be rebuilt,
            // every lookup missed, and every folder touched after that got another row. Schema v31 adds
            // a unique index on the path so the insert is refused rather than accepted, and addFolder
            // treats that refusal as the stale cache it is - but the lock order is still what stops the
            // window from opening in the first place.
            std::lock_guard dbLock{m_db.getMutex()};
            std::lock_guard cacheLock{m_cacheMutex};
            m_isCacheValid = false;
            m_folderInfoFromId.clear();
            m_idFromFolderPath.clear();
            m_childrenFromParents.clear();
            spdlog::debug("Folder cache invalidated.");
        }

        std::optional<FolderInfo> SqliteFolderDatabase::getFolderById(FolderId folderId) const
        {
            bool built{false};
            const auto lock = lockBuiltCache(built);

            const auto it = m_folderInfoFromId.find(folderId);
            if (it != m_folderInfoFromId.end())
            {
                return it->second;
            }
            return std::nullopt;
        }

        bool SqliteFolderDatabase::hasChildren(FolderId parentId) const
        {
            bool built{false};
            const auto lock = lockBuiltCache(built);

            // Check if parent has any children in the map
            auto it = m_childrenFromParents.find(parentId);
            if (it == m_childrenFromParents.end())
                return false;

            // Check if any of the children have valid (non-empty) names
            for (const auto childId : it->second)
            {
                auto folderIt = m_folderInfoFromId.find(childId);
                if (folderIt != m_folderInfoFromId.end() && !folderIt->second.name.empty())
                {
                    return true;  // Found at least one valid child
                }
            }

            return false;  // No valid children found
        }


        std::unordered_set<FolderId> SqliteFolderDatabase::getParentSet(FolderId folderId) const
        {
            bool built{false};
            const auto lock = lockBuiltCache(built);

            // Each folder once. Nothing in the schema keeps two rows of a damaged database from naming each other
            // as parent, and this holds the cache mutex while it walks (#190).
            std::unordered_set<FolderId> parents;
            while (folderId > 0 && parents.insert(folderId).second)
            {
                auto it = m_folderInfoFromId.find(folderId);
                if (it == m_folderInfoFromId.end())
                    break;
                folderId = it->second.parentId;
            }
            return parents;
        }

        std::vector<FolderInfo> SqliteFolderDatabase::getChildFolders(FolderId parentId) const
        {
            bool built{false};
            const auto lock = lockBuiltCache(built);

            std::vector<FolderInfo> children;

            // 1. Perform a fast lookup in our child index cache.
            auto it = m_childrenFromParents.find(parentId);
            if (it != m_childrenFromParents.end())
            {
                const auto &childIds = it->second;
                children.reserve(childIds.size());

                // 2. For each child ID, get the full FolderInfo from the main cache.
                for (const auto childId : childIds)
                {
                    auto folderIt = m_folderInfoFromId.find(childId);
                    if (folderIt != m_folderInfoFromId.end())
                    {
                        // Skip folders with empty names (data corruption or scanning issue)
                        if (!folderIt->second.name.empty())
                        {
                            children.push_back(folderIt->second);
                        }
                        else
                        {
                            spdlog::warn("Skipping folder ID {} with empty name (parent ID: {})", childId, parentId);
                        }
                    }
                }
            }

            // 3. Sort the final list for consistent UI presentation.
            std::sort(children.begin(),
                children.end(),
                [](const FolderInfo &a, const FolderInfo &b)
                {
                    auto normA = normalizeForCache(a.name);
                    auto normB = normalizeForCache(b.name);
                    return normA < normB;
                });

            return children;
        }

        bool SqliteFolderDatabase::addFolder(FolderInfo &folder)
        {
            assert(folder.folderId == -1 && "Folder ID must be -1 for addFolder");
            if (folder.path.empty())
            {
                spdlog::error("addFolder: Folder path cannot be empty.");
                return false;
            }
            if (folder.name.empty())
            {
                spdlog::error("addFolder: Folder name cannot be empty.");
                return false;
            }

            const char *sql = "INSERT INTO Folders (parent_id, name, root_path, actual_path) VALUES (?, ?, ?, ?);";
            SqliteStatement stmt{m_db, sql};
            if (!stmt.isValid())
            {
                spdlog::error("addFolder: Failed to prepare statement. DB error: {}", m_db.getLastError());
                return false;
            }

            (folder.parentId > 0) ? stmt.addParam(folder.parentId) : stmt.addNullParam();
            stmt.addParam(folder.name);
            stmt.addParam(folder.path);
            stmt.addParam(folder.actualPath.empty() ? folder.path : folder.actualPath); // If no actual path, use normalized

            if (!stmt.execute())
            {
                // A path is unique in Folders since schema v31, so this insert can now fail because the
                // row already exists - which says the cache the caller looked in is stale, not that the
                // folder could not be created. Reporting that as a failure would leave a scan unable to
                // place any track in the folder, for as long as the cache stayed stale, while the row it
                // needed sat in the table. So: find it, hand it back, and throw the cache away.
                FolderId existingId{-1};
                {
                    SqliteStatement lookup{m_db, "SELECT folder_id FROM Folders WHERE root_path = ?;"};
                    if (lookup.isValid() && lookup.addParam(folder.path) && lookup.getNextResult())
                    {
                        existingId = lookup.getInt64(0);
                    }
                }

                if (existingId > 0)
                {
                    spdlog::warn("addFolder: '{}' is already folder {}; the cache did not have it. Rebuilding the cache.", folder.path, existingId);
                    folder.folderId = existingId;
                    invalidateCache();
                    return true;
                }

                spdlog::error("addFolder: Failed to execute INSERT. DB error: {}", m_db.getLastError());
                return false;
            }

            folder.folderId = m_db.getLastInsertRowId();

            std::lock_guard lock{m_cacheMutex};
            if (m_isCacheValid)
            {
                m_folderInfoFromId[folder.folderId] = folder;
                m_idFromFolderPath[folder.path] = folder.folderId;
                registerAsParent(folder.parentId, folder.folderId);

                spdlog::trace("Surgically added new folder {} to caches.", folder.folderId);
            }
            // No longer calling invalidateCache() here.
            return true;
        }

        void SqliteFolderDatabase::insertParentsRecursive(FolderId folderId, std::unordered_set<FolderId> &foldersInUse) const
        {
            // This function recursively adds all parent folders to the set
            if (folderId <= 0 || foldersInUse.contains(folderId))
                return;

            foldersInUse.insert(folderId);
            const auto info = m_folderInfoFromId.find(folderId);
            if (info != m_folderInfoFromId.end())
            {
                // If the parent is not already in the set, recurse
                insertParentsRecursive(info->second.parentId, foldersInUse);
            }
        }

        bool SqliteFolderDatabase::removeEmptyFolders() const
        {
            // The connection, for all of it - including the cache rebuild after the commit, which the
            // transaction below does not cover. What is deleted is decided by comparing a set read from
            // Tracks against the folders the cache knows, and a folder created between those two reads
            // is in the second and not the first - so it would be deleted moments after another thread
            // was handed its id. And a lookup landing between the commit and the rebuild would be
            // answered from a cache that still lists the deleted rows.
            //
            // Database mutex first, then the cache mutex inside, as everywhere else in this class.
            std::lock_guard dbLock{m_db.getMutex()};

            if (SqliteTransaction transaction{m_db})
            {
                // first, we check all folders that have files in them
                //
                // Both ends of this read are checked, because everything below is decided by what is
                // absent from it. A read that fails, or stops partway, holds fewer folders than the
                // library really uses and is otherwise indistinguishable from a library that uses
                // none - so the folders it did not get to would be deleted, and Folders cascades on
                // parent_id while Tracks cascades on folder_id. A failed read here would take library
                // content with it rather than decline to run.
                std::unordered_set<FolderId> foldersWithTracks;
                {
                    SqliteStatement selectStmt{m_db, "SELECT DISTINCT folder_id FROM Tracks"};
                    if (!selectStmt.isValid())
                    {
                        spdlog::error("removeEmptyFolders: could not read the folders in use: {}. Deleting nothing.",
                            m_db.getLastError());
                        return transaction.rollback();
                    }

                    while (selectStmt.getNextResult())
                    {
                        const auto folderId{selectStmt.getInt64(0)};
                        if (folderId > 0)
                        {
                            foldersWithTracks.insert(folderId);
                        }
                    }

                    // The loop above ends the same way on "no more rows" and on "the step failed".
                    if (selectStmt.hasError())
                    {
                        spdlog::error("removeEmptyFolders: the read of the folders in use stopped early after {} folder(s): {}. "
                                      "Deleting nothing.",
                            foldersWithTracks.size(),
                            m_db.getLastError());
                        return transaction.rollback();
                    }
                }

                // The cache is read here and nowhere below: the parent chains and the list of
                // candidates are taken under the cache mutex, and the deletions then run without it.
                // Iterating the cache while deleting would mean holding this mutex across statements
                // that take the database mutex, which is the lock order this class had to give up.
                std::unordered_set<FolderId> foldersInUse;
                std::vector<FolderId> knownFolderIds;
                {
                    std::lock_guard cacheLock{m_cacheMutex};
                    for (const auto folderId : foldersWithTracks)
                    {
                        // if this folder is new, also add all its parents
                        insertParentsRecursive(folderId, foldersInUse);
                    }

                    knownFolderIds.reserve(m_folderInfoFromId.size());
                    for (const auto &item : m_folderInfoFromId)
                    {
                        knownFolderIds.push_back(item.first);
                    }
                }

                // Now, we need all folders that are not in use anywhere - that are not in the above list. We should be able to safely delete those.
                SqliteStatement deleteStmt{m_db, "DELETE FROM Folders WHERE folder_id=?"};
                for (const auto folderId : knownFolderIds)
                {
                    if (!foldersInUse.contains(folderId))
                    {
                        // This folder is not in use, we can delete it
                        deleteStmt.addParam(folderId);
                        if (!deleteStmt.execute())
                        {
                            spdlog::error("removeEmptyFolders: Failed to delete folder with ID: {}", folderId);
                            return transaction.rollback();
                        }
                        spdlog::debug("Removed empty folder with ID: {}", folderId);
                        deleteStmt.reset();
                    }
                    else
                    {
                        spdlog::trace("Folder {} is still in use, skipping deletion.", folderId);
                    }
                }

                // No VACUUM here. SQLite refuses it inside a transaction, so it never ran and only
                // logged an error on every scan that got this far (#90).
                std::ignore = SqliteStatement{m_db, "PRAGMA optimize;"}.execute();
                if (transaction.commit())
                {
                    invalidateCache();
                    buildCacheIfNeeded();
                    return true;
                }
            }
            return false;
        }

        bool SqliteFolderDatabase::updateFolder(const FolderInfo &folder)
        {
            assert(folder.isValid() && "FolderInfo must be valid for updateFolder");

            const char *sql = "UPDATE Folders SET parent_id = ?, name = ?, root_path = ?, actual_path = ? WHERE folder_id = ?;";
            SqliteStatement stmt{m_db, sql};
            if (!stmt.isValid())
            {
                spdlog::error("updateFolder: Failed to prepare statement. DB error: {}", m_db.getLastError());
                return false;
            }

            (folder.parentId != -1) ? stmt.addParam(folder.parentId) : stmt.addNullParam();
            stmt.addParam(folder.name);
            stmt.addParam(folder.path);
            stmt.addParam(folder.actualPath.empty() ? folder.path : folder.actualPath);
            stmt.addParam(folder.folderId);

            if (!stmt.execute())
            {
                spdlog::error("updateFolder: Failed to execute UPDATE. DB error: {}", m_db.getLastError());
                return false;
            }

            invalidateCache();
            return true;
        }

        FolderId SqliteFolderDatabase::findOrCreateFolderByPath(const std::filesystem::path &path)
        {
            std::lock_guard dbLock{m_db.getMutex()};
            buildCacheIfNeeded();

            const auto key{normalizeForCache(pathToString(path))};
            if (key.empty())
            {
                return -1; // Cannot process an empty path
            }

            // Scoped, and not held past the end of the lookup: addFolder below takes this mutex
            // itself, and the recursion into the parent path comes back through here. The database
            // mutex above is what makes the whole find-or-create atomic; this one is what keeps the
            // maps consistent for the readers, which hold nothing else.
            {
                std::lock_guard cacheLock{m_cacheMutex};
                const auto item{m_idFromFolderPath.find(key)};
                if (item != m_idFromFolderPath.end())
                {
                    // Found existing folder - check if we need to update actual_path
                    FolderId existingId = item->second;
                    auto folderIt = m_folderInfoFromId.find(existingId);
                    if (folderIt != m_folderInfoFromId.end() && folderIt->second.actualPath.empty())
                    {
                        // Update the actual_path for this folder
                        std::string actualPath = pathToString(path);
                        spdlog::debug("Updating actual_path for folder {} to '{}'", existingId, actualPath);

                        SqliteStatement stmt{m_db, "UPDATE Folders SET actual_path = ? WHERE folder_id = ?;"};
                        if (stmt.isValid())
                        {
                            stmt.addParam(actualPath);
                            stmt.addParam(existingId);
                            if (stmt.execute())
                            {
                                // Update the cache
                                folderIt->second.actualPath = actualPath;
                            }
                        }
                    }
                    return existingId;
                }
            }

            // --- RECURSION BASE CASE ---
            // If the path has no parent (e.g., "C:\") or its parent is itself,
            // it's a root. We create it with no parent.
            FolderId parentId = -1;
            if (path.has_parent_path())
            {
                const auto parentDirectory = path.parent_path();
                if (parentDirectory != path) // Stop recursion if parent is same as current
                {
                    parentId = findOrCreateFolderByPath(parentDirectory);
                    if (parentId <= 0)
                    {
                        spdlog::error("findOrCreateFolderByPath: Failed to find or create parent folder for path '{}'", pathToString(parentDirectory));
                        return -1; // Indicate failure
                    }
                }
            }

            FolderInfo newFolder{};
            newFolder.parentId = parentId;
            newFolder.name = pathToString(path.filename());
            // For root paths like "C:\", filename() might be empty. Use the whole path.
            if (newFolder.name.empty())
            {
                newFolder.name = key;
            }
            newFolder.path = key;
            newFolder.actualPath = pathToString(path); // Store the actual case-preserving path
            assert(newFolder.trackCount == -1); // not yet known - will be calculated later
            if (addFolder(newFolder))
            {
                return newFolder.folderId;
            }
            return -1; // Indicate failure to create folder
        }

        void SqliteFolderDatabase::rebuildOfflineFoldersTable(ILibraryRootManager& rootManager)
        {
            spdlog::info("Rebuilding offline folders table...");
            
            // Create the temp table (don't drop it first to avoid race conditions)
            SqliteStatement createStmt{m_db};
            createStmt.bindStatement("CREATE TEMP TABLE IF NOT EXISTS OfflineFolders (folder_id INTEGER PRIMARY KEY);");
            if (!createStmt.execute())
            {
                spdlog::error("Failed to create OfflineFolders temp table");
                return;
            }
            
            // Clear existing contents
            SqliteStatement clearStmt{m_db};
            clearStmt.bindStatement("DELETE FROM temp.OfflineFolders;");
            std::ignore = clearStmt.execute();
            
            // Get all library roots and their status
            const auto roots = rootManager.getAllRoots();
            
            // Collect all offline folder IDs
            std::unordered_set<FolderId> offlineFolderIds;
            
            for (const auto &root : roots)
            {
                if (!root.isOnline)
                {
                    // This root is offline - find its folder ID and all children
                    const auto rootFolderId = findOrCreateFolderByPath(libraryRootFolderPath(root.path));
                    if (rootFolderId > 0)
                    {
                        // Add the root folder itself
                        offlineFolderIds.insert(rootFolderId);

                        // Add all child folders recursively. Under the cache mutex, and taken here
                        // rather than around the loop: findOrCreateFolderByPath above takes it too.
                        std::lock_guard cacheLock{m_cacheMutex};
                        getChildFoldersRecursive(offlineFolderIds, rootFolderId);
                    }
                }
            }
            
            // Insert all offline folder IDs into the temp table
            if (!offlineFolderIds.empty())
            {
                SqliteTransaction transaction{m_db};
                if (!transaction)
                {
                    // Same outcome as any other failure in here: the temp tables stay as the clear above
                    // left them. The inserts below go straight to the connection and would otherwise run
                    // outside a transaction that never began.
                    spdlog::error("rebuildOfflineFoldersTable: could not begin a transaction: {}", m_db.getLastError());
                    return;
                }
                // Prepared once. It used to be bound again inside the loop, which leaked a prepared
                // statement per folder after the first - and an unfinalized statement makes
                // sqlite3_close refuse, so the connection was never closed (#90).
                SqliteStatement insertStmt{m_db, "INSERT INTO temp.OfflineFolders (folder_id) VALUES (?);"};
                for (const auto folderId : offlineFolderIds)
                {
                    insertStmt.reset();
                    insertStmt.addParam(folderId);
                    std::ignore = insertStmt.execute();
                }
                
                transaction.commit();
                spdlog::info("Added {} offline folders to temp table", offlineFolderIds.size());
                
                // Now create and populate OfflineWorkingSets table
                // This contains working sets that have at least one track from an offline folder
                spdlog::info("Building offline working sets table...");
                
                SqliteStatement createWsStmt{m_db};
                createWsStmt.bindStatement("CREATE TEMP TABLE IF NOT EXISTS OfflineWorkingSets (ws_id INTEGER PRIMARY KEY);");
                if (!createWsStmt.execute())
                {
                    spdlog::error("Failed to create OfflineWorkingSets temp table");
                }
                else
                {
                    // Clear and populate
                    SqliteStatement clearWsStmt{m_db};
                    clearWsStmt.bindStatement("DELETE FROM temp.OfflineWorkingSets;");
                    std::ignore = clearWsStmt.execute();
                    
                    // Find working sets with offline tracks
                    SqliteStatement findOfflineWs{m_db};
                    findOfflineWs.bindStatement(R"SQL(
                        INSERT INTO temp.OfflineWorkingSets (ws_id)
                        SELECT DISTINCT wst.ws_id 
                        FROM WorkingSetTracks wst
                        JOIN Tracks t ON wst.track_id = t.track_id
                        WHERE t.folder_id IN (SELECT folder_id FROM temp.OfflineFolders);
                    )SQL");
                    
                    if (findOfflineWs.execute())
                    {
                        const auto affectedRows = m_db.getChangesCount();
                        spdlog::info("Marked {} working sets as offline", affectedRows);
                    }
                }
                
                // Now create and populate OfflineMixes table
                // This contains mixes that have at least one track from an offline folder
                spdlog::info("Building offline mixes table...");
                
                SqliteStatement createMixStmt{m_db};
                createMixStmt.bindStatement("CREATE TEMP TABLE IF NOT EXISTS OfflineMixes (mix_id INTEGER PRIMARY KEY);");
                if (!createMixStmt.execute())
                {
                    spdlog::error("Failed to create OfflineMixes temp table");
                }
                else
                {
                    // Clear and populate
                    SqliteStatement clearMixStmt{m_db};
                    clearMixStmt.bindStatement("DELETE FROM temp.OfflineMixes;");
                    std::ignore = clearMixStmt.execute();
                    
                    // Find mixes with offline tracks
                    SqliteStatement findOfflineMix{m_db};
                    findOfflineMix.bindStatement(R"SQL(
                        INSERT INTO temp.OfflineMixes (mix_id)
                        SELECT DISTINCT mt.mix_id 
                        FROM MixTracks mt
                        JOIN Tracks t ON mt.track_id = t.track_id
                        WHERE t.folder_id IN (SELECT folder_id FROM temp.OfflineFolders);
                    )SQL");
                    
                    if (findOfflineMix.execute())
                    {
                        const auto affectedRows = m_db.getChangesCount();
                        spdlog::info("Marked {} mixes as offline", affectedRows);
                    }
                }
            }
            else
            {
                spdlog::info("No offline folders found");
                
                // Drop the temp tables if they exist (all roots are online)
                SqliteStatement dropWsTable{m_db};
                dropWsTable.bindStatement("DROP TABLE IF EXISTS temp.OfflineWorkingSets;");
                std::ignore = dropWsTable.execute();
                
                SqliteStatement dropMixTable{m_db};
                dropMixTable.bindStatement("DROP TABLE IF EXISTS temp.OfflineMixes;");
                std::ignore = dropMixTable.execute();
            }
        }

    } // namespace database
} // namespace jucyaudio
