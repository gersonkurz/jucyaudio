#include <Database/Scanners/Id3TagScanner.h>
#include <Database/TrackScanner.h>
#include <Utils/AssortedUtils.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <exception>
#include <optional>
#include <spdlog/spdlog.h>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace jucyaudio
{
    namespace database
    {
        TrackScanner::TrackScanner(ITrackDatabase &database)
            : m_db{database},
              m_tagScanner{m_db.getTagManager()}
        {
        }

        bool TrackScanner::scan(const std::vector<FolderId> &folderIdsToScan,
            bool forceRescanAllFiles,
            bool removeMissingFiles,
            ProgressCallback progressCb,
            CompletionCallback completionCb,
            std::atomic<bool> *shouldCancel,
            std::unordered_set<FolderId> *scannedRoots)
        {
            m_progressCb = progressCb;
            m_scanStartTime = std::chrono::steady_clock::now();
            m_completionCb = completionCb;
            m_pShouldCancel = shouldCancel;
            m_forceRescanAll = forceRescanAllFiles;
            m_removeMissingFiles = removeMissingFiles;

            const auto success = scanLoop(folderIdsToScan, scannedRoots);

            // Whatever happened in there, the folder cache can no longer be trusted.
            //
            // A folder's trackCount is an aggregate over its descendants, worked out once while the
            // cache is built by walking every track's ancestor chain. scanLoop writes tracks straight
            // past that cache, and a folder it discovers is added surgically with the -1 that
            // FolderInfo starts life with. m_isCacheValid stays true throughout, so nothing rebuilds.
            //
            // Here rather than at the end of scanLoop, because scanLoop has a dozen ways out - a
            // cancellation between files, a failed write, a root whose folders could not be
            // determined - and every one of them can happen after rows have already changed. An
            // invalidation on the fallthrough path only would leave exactly those runs stale, which is
            // the shape of bug this is meant to remove rather than relocate.
            //
            // Unconditional for the same reason. Tracking whether anything was written would mean a
            // flag maintained at each of the half-dozen sites that change folder membership - two
            // insert paths, the move, the delete - and a seventh added later would reintroduce this
            // silently. The cost is one rebuild after a scan that has just walked the whole disk, and
            // it is lazy: the next access pays for it, not this thread.
            m_db.getFolderDatabase().invalidateCache();

            // The tracks this scan added may make a folder an album. The rebuild above used to find them
            // as part of building the cache; that pass left the cache build to shorten startup (#73), so
            // it runs here, on the scan's thread, for the same reasons the invalidation is unconditional.
            std::ignore = m_db.getFolderDatabase().discoverAlbums();

            if (m_completionCb)
            {
                m_completionCb(success, success ? "Scan completed successfully." : "Scan failed or was cancelled.");
            }

            m_progressCb = nullptr;
            m_completionCb = nullptr;
            m_pShouldCancel = nullptr;
            return success;
        }

        bool TrackScanner::scanLoop(const std::vector<FolderId> &folderIdsToScan, std::unordered_set<FolderId> *scannedRoots)
        {
            spdlog::info("Hierarchical scan loop started. Force rescan: {}", m_forceRescanAll);
            if (m_progressCb)
                m_progressCb(-1.0f, "Initializing scan...");

            // this is a lookup of existing folders and their tracks by name.
            std::unordered_map<FolderId, std::unordered_map<std::string, TrackId>> existingTrackCache;

            // Tracks that were already flagged is_missing when this scan started. The cache above maps a
            // name to a bare TrackId and carries no other fields, so the flag has to be remembered here
            // rather than read back from it later. Used twice below: to clear the flag on a track whose
            // file has come back, and to avoid rewriting the flag onto rows that already carry it.
            std::unordered_set<TrackId> previouslyMissing;

            // Every track in scope by (normalized filename, size), for recognising a file that moved.
            //
            // A file dragged from one folder to another is a new file in one place and a vanished one in
            // the other, and the scanner used to treat it as exactly that: insert a fresh row, mark the
            // old one missing. The new row has a new track id, so every mix, working set and album entry
            // stays pointing at the row that is now missing - the file is right there on disk and the
            // mixes that use it are broken anyway.
            //
            // Name and size together, because the name alone matches every copy of a track and the size
            // alone matches nothing in particular. Neither is proof, so a name and size that more than
            // one track in scope answers to is treated as no match at all - see below.
            std::unordered_map<std::string, std::vector<TrackId>> byNameAndSize;

            /// @brief Real filenames by track id, for confirming where a candidate used to be.
            std::unordered_map<TrackId, std::string> filenameById;

            // Folders that a root actually reached this run.
            //
            // A track row missing from the walk means its file is gone only if somebody actually looked.
            // A root whose path cannot be reconstructed is skipped outright, and a root on a drive that
            // is not plugged in cannot be walked at all - and every row underneath then sits in the
            // leftovers looking exactly like a deleted file. Reassigning identity on that evidence hands
            // a track, and every mix that uses it, to a copy elsewhere while the original is still there
            // on a disconnected disk.
            //
            // So eligibility is recorded positively: a folder gets in here only when the root covering it
            // was resolved and found on disk. Individual folders inside it may well have been deleted -
            // that is what moving a folder looks like - and that is the case this is meant to allow.
            std::unordered_set<FolderId> inspectedFolders;

            spdlog::debug("Building cache of existing tracks for scan scope...");

            const auto &folderDatabase{m_db.getFolderDatabase()};

            // The scan scope. A partial answer here does not destroy anything - existingTrackCache
            // holds what this set selects, every file found on disk is erased from it, and what is
            // left is treated as gone, so a short scope means fewer leftovers and LESS deletion. What
            // it does mean is a scan that examines a subset of the library and returns true anyway:
            // tracks under the folders it never selected are neither checked nor reported, and the
            // caller is told the scan succeeded. Refusing is the difference between doing less than
            // claimed and saying so.
            //
            // The destructive version of this is a root that could not be walked, whose tracks DO
            // reach the leftovers because the scope came from the database and does not know the disk
            // is unplugged. That is issue #42, and it is not this guard.
            std::unordered_set<FolderId> folderSet;
            if (const auto scopeResult = folderDatabase.getAllChildFolders(folderIdsToScan, folderSet); !scopeResult.isOk())
            {
                spdlog::error("Scan refused: the scan scope could not be determined - {}", scopeResult.errorMessage);
                return false;
            }

            // What the library already holds in those folders: the five fields used below, not whole rows with
            // their tags (#136). And refused when it cannot be read. A track this does not list looks like a new
            // file further down, so going on from a short answer inserts rows the library already has - each
            // refused by the unique index, after its file has been read for nothing.
            //
            // In a block of its own: the list is only needed to fill the maps, and the walk that follows can take
            // hours.
            spdlog::info("Determining tracks in scope for the scan...");
            {
                std::vector<ScanIndexEntry> tracksInScope;
                if (const auto scopeRead = m_db.getTracksForScan(std::vector<FolderId>{folderSet.begin(), folderSet.end()}, tracksInScope); !scopeRead.isOk())
                {
                    spdlog::error("Scan refused: the tracks in scope could not be read - {}", scopeRead.errorMessage);
                    return false;
                }
                spdlog::info("Found {} tracks in the database for the scan scope.", tracksInScope.size());
                // uint64_t index = 0;
                for (const auto &track : tracksInScope)
                {
                    // Every track in scope goes into the cache, missing ones included. They are needed here
                    // for two different reasons: so they can be collected for removal when the user asked
                    // for that, and so that a file which has come back is recognised as the track it always
                    // was instead of looking like a new one - which is how a missing track used to become
                    // permanently missing.
                    if (track.is_missing)
                    {
                        previouslyMissing.insert(track.trackId);
                    }

                    // register this folder as existing
                    auto item = existingTrackCache.find(track.folderId);
                    if (item == existingTrackCache.end())
                    {
                        existingTrackCache[track.folderId] = {};
                        item = existingTrackCache.find(track.folderId);
                    }
                    assert(item != existingTrackCache.end() && "Track folder ID should exist in the cache now.");
                    const auto key{normalizeForCache(track.filename)};
                    item->second[key] = track.trackId;
                    byNameAndSize[std::format("{}|{}", key, track.filesize_bytes)].push_back(track.trackId);

                    // The name as it is actually spelled on disk, which the cache key is not. Needed to go
                    // back and look at where a candidate used to be before believing it moved.
                    filenameById[track.trackId] = track.filename;
                    //++index;
                }

                spdlog::debug("Cache built with {} folders and {} tracks.", existingTrackCache.size(), tracksInScope.size());
            }

            // Files already handled in THIS scan run, keyed by (folderId, normalized filename).
            // Overlapping roots (e.g. D:\MP3 and D:\MP3\DARKGAZE) reach the same physical folder
            // twice; without this guard the destructive existingTrackCache erase makes the second
            // encounter look new and insert a duplicate. The UNIQUE(folder_id, filename) index is
            // the hard backstop; this just avoids the wasted insert + failure log.
            std::set<std::pair<FolderId, std::string>> processedThisRun;

            // Files that look new but match a track in scope by name and size, held back until the walk
            // is over.
            //
            // Deciding a move on the spot would be wrong, because "the old file is gone" is not known
            // until every folder has been visited. Re-identify eagerly and a file that had merely been
            // copied - the original still sitting where it always was - moves the row to the copy, and
            // the original is then inserted as a new track. The row and the file swap places, and every
            // mix that used the original now plays the copy.
            //
            // So the walk ends first, the leftovers say which files are genuinely gone, and only then is
            // a match acted on. Only files with a candidate wait; everything else is inserted as it is
            // found, which is the whole of a first scan.
            struct PossibleMove final
            {
                TrackInfo info;                        ///< The file as scanned, with no track id yet.
                std::string groupKey;                  ///< Its (normalized name, size) group in byNameAndSize.
                ScannedFields read{ScannedFields::None}; ///< What the scanners actually established.
            };
            std::vector<PossibleMove> possiblyMoved;

            // Writes that did not happen, for any reason.
            //
            // These used to be logged and stepped over, and the scan then said it had succeeded. That is
            // how a forced rescan could collide with the unique index on every single file it was asked
            // to refresh and still report success - the one thing that would have made the bug visible
            // was the report, and the report was not looking.
            int writeFailures = 0;

            // One file's row, written on its own: a new row, or the scan's columns over the row it already has.
            const auto writeOne = [this, &writeFailures](ScannedTrack &track)
            {
                if (track.info.trackId > 0)
                {
                    // A forced rescan of a row that is already there. saveTrackInfo would take the
                    // INSERT branch, because it decides on the track id and this TrackInfo was built
                    // from the file rather than read from the database - and the insert then collides
                    // with UNIQUE(folder_id, filename), which is how a forced rescan came to fail on
                    // every file it was supposed to refresh. Setting the id instead is not enough
                    // either: that UPDATE writes every column, and the columns a file cannot answer
                    // for would go back to defaults.
                    const auto result{m_db.updateScannedTrackData(track.info, track.fields)};
                    if (!result.isOk())
                    {
                        spdlog::error("Failed to refresh track {} ({}): {}", track.info.trackId, track.info.filename, result.errorMessage);
                        ++writeFailures;
                    }
                    return;
                }

                if (!m_db.saveTrackInfo(track.info).isOk())
                {
                    spdlog::error("Failed to save track info for {}", track.info.filename);
                    ++writeFailures;
                }
            };

            // What the walk has read and not yet written (#134).
            //
            // Each write used to be its own transaction, and a commit waits for the disk: about a millisecond a
            // track, 27 minutes of a first scan of 1.5 million. The rows wait here instead and go to the database
            // a batch at a time, in one transaction each. The files are read before that, never inside it, so the
            // connection is held only for as long as writing rows from memory takes.
            //
            // A batch is all or nothing. When one fails - one row colliding is enough - its tracks are written
            // one at a time, as they all used to be, and the track that cannot be written is the one that is
            // reported and counted.
            //
            // Flushed when it is full, when the walk ends, and on every way out of the walk before that - a
            // cancellation, a root whose folders cannot be determined, a missing flag that cannot be cleared. So
            // everything that was read is in the database before anything below looks there, and a scan that
            // stops early has written what it read, as it did when each track was written on the spot. The files
            // the walk has found and not yet read (toRead, below) are read first on each of those ways out.
            //
            // Fifty, from two measurements: per track, a commit costs 1.06 ms alone and 0.03 ms shared among
            // fifty, and little less beyond that; and with the schema's triggers a batch holds the connection
            // for about 0.17 ms per track with three genres, so fifty keep everyone else waiting about 9 ms.
            constexpr size_t writeBatchSize{50};
            std::vector<ScannedTrack> pendingWrites;
            const auto flushPendingWrites = [this, &pendingWrites, &writeOne]()
            {
                if (pendingWrites.empty())
                {
                    return;
                }
                if (const auto batch{m_db.saveScannedTracks(pendingWrites)}; !batch.isOk())
                {
                    spdlog::warn("Could not write {} scanned track(s) together ({}); writing them one at a time.", pendingWrites.size(), batch.errorMessage);
                    for (auto &track : pendingWrites)
                    {
                        writeOne(track);
                    }
                }
                pendingWrites.clear();
            };

            // Files the walk has found and whose tags are not read yet (#135).
            //
            // Reading a file's tags is most of a first scan: on a hard disk 17 to 21 ms a file, one after
            // another. Several reads at once are served faster, because the disk can order them, so the walk
            // collects files and a few threads read them together. Everything else stays on this thread, in the
            // order the walk found the files: the genres become tag ids here, through a tag manager whose cache
            // is not locked, and so do the move detection and the batched writes.
            //
            // Read in chunks of 128 files: the walk stops while a chunk is read. A chunk walked is a chunk read,
            // a cancelled or failed scan included, so that a scan that stops early has written every file it
            // walked, as when each file was read on the spot. That makes a cancel wait for up to one chunk of
            // reads: about 128 x 10 ms on eight threads, a sixth of a second.
            // ponytail: walk and read take turns; a walk running alongside the reads would be the upgrade if
            // walking ever costs as much as reading.
            struct FileToRead final
            {
                TrackInfo info; ///< What the walk knows; the read adds the tags.
                std::filesystem::path path;
                std::string normalizedFilename;
                std::vector<std::string> genreNames;     ///< Read from the file, resolved on this thread.
                ScannedFields read{ScannedFields::None}; ///< What the read established.
                std::exception_ptr failure;              ///< What the read threw, logged on this thread.
            };
            constexpr size_t readChunkSize{128};
            std::vector<FileToRead> toRead;
            toRead.reserve(readChunkSize);

            // Reads every file in toRead, on up to m_readThreads threads with this one among them, so that a
            // reader that cannot be started only makes it slower. Each file is read by one thread, and the vector
            // does not change size until they are all joined.
            const auto readTags = [this, &toRead]()
            {
                std::atomic<size_t> next{0};
                const auto readSome = [this, &toRead, &next]()
                {
                    for (size_t i = next++; i < toRead.size(); i = next++)
                    {
                        auto &file = toRead[i];
                        // Read into copies, taken on only when the read returns: a read that throws halfway has
                        // filled in some fields, and the file is then left as the walk found it. The handler must
                        // not throw - an exception leaving a reader thread ends the application - so it keeps the
                        // exception for the scan's thread to log.
                        try
                        {
                            auto info{file.info};
                            std::vector<std::string> genreNames;
                            file.read = m_readFile(info, file.path, genreNames);
                            file.info = std::move(info);
                            file.genreNames = std::move(genreNames);
                        }
                        catch (...)
                        {
                            file.failure = std::current_exception();
                        }
                    }
                };

                std::vector<std::thread> readers;
                // Joined on every way out, an exception from a reader start included: destroying a joinable thread
                // calls std::terminate (#160).
                struct JoinOnExit final
                {
                    std::vector<std::thread> &threads;
                    ~JoinOnExit()
                    {
                        for (auto &thread : threads)
                        {
                            if (thread.joinable())
                            {
                                thread.join();
                            }
                        }
                    }
                } joinOnExit{readers};
                const size_t readerCount = std::min<size_t>(std::max(m_readThreads, 1u), toRead.size());
                readers.reserve(readerCount);
                for (size_t i = 1; i < readerCount; ++i)
                {
                    try
                    {
                        m_beforeReaderStart(i);
                        readers.emplace_back(readSome);
                    }
                    catch (const std::system_error &e)
                    {
                        spdlog::warn("Started {} of {} tag reader threads: {}", readers.size(), readerCount - 1, e.what());
                        break;
                    }
                }
                readSome();
            };

            // Reads what the walk has collected and takes each file on as the walk used to right after reading it.
            const auto readWalkedFiles = [this, &toRead, &readTags, &byNameAndSize, &possiblyMoved, &pendingWrites, &flushPendingWrites]()
            {
                if (toRead.empty())
                {
                    return;
                }
                readTags();
                for (auto &file : toRead)
                {
                    if (file.failure)
                    {
                        try
                        {
                            std::rethrow_exception(file.failure);
                        }
                        catch (const std::exception &e)
                        {
                            spdlog::warn("Reading {} failed: {}", pathToString(file.path), e.what());
                        }
                        catch (...)
                        {
                            spdlog::warn("Reading {} failed with an unknown exception", pathToString(file.path));
                        }
                    }
                    m_tagScanner.resolveGenres(file.info, file.genreNames, file.path);

                    // What the scanner actually established, field group by field group.
                    //
                    // Not a yes-or-no: a file can give up its tags and defeat the audio property reader,
                    // and the duration, samplerate, channels and bitrate are then zeroes that say
                    // nothing about the file. Written over an existing row, those zeroes are not a scan
                    // result - they are the erasure of one - so the write below is told exactly which
                    // fields to believe.
                    if (file.read == ScannedFields::None)
                    {
                        spdlog::warn("Nothing could be read from {}; its stored metadata is left as it is.", pathToString(file.path));
                    }

                    // Nothing under this name in this folder. Before inserting: is this a file that moved
                    // here from somewhere else in scope? Decided after the walk - see possiblyMoved.
                    if (file.info.trackId <= 0)
                    {
                        auto groupKey{std::format("{}|{}", file.normalizedFilename, file.info.filesize_bytes)};
                        if (byNameAndSize.contains(groupKey))
                        {
                            // The key is carried along rather than rebuilt later. Two places composing the
                            // same key is two places to get it wrong.
                            possiblyMoved.push_back({std::move(file.info), std::move(groupKey), file.read});
                            continue;
                        }
                    }

                    // A new row, or - on a forced rescan - the row this file already has. Written with the batch.
                    pendingWrites.push_back({std::move(file.info), file.read});
                    if (pendingWrites.size() >= writeBatchSize)
                    {
                        flushPendingWrites();
                    }
                }
                toRead.clear();
            };

            // On every way out of the walk: what it walked is read and written.
            const auto finishWalked = [&readWalkedFiles, &flushPendingWrites]()
            {
                readWalkedFiles();
                flushPendingWrites();
            };

            // Every library root, to find the ones that lie below a root this scan walks. Refused without the
            // whole list: a root that is not in it is not protected below.
            std::vector<std::string> libraryRootPaths;
            if (const auto rootsRead = m_db.getLibraryRootManager().getRootPaths(libraryRootPaths); !rootsRead.isOk())
            {
                spdlog::error("Scan refused: {}", rootsRead.errorMessage);
                return false;
            }

            int filesProcessedThisSession = 0;
            for (const auto &rootFolderId : folderIdsToScan)
            {
                if (m_pShouldCancel && *m_pShouldCancel)
                {
                    finishWalked();
                    return false;
                }

                auto rootFolderPath = m_db.reconstructFullPath(rootFolderId);
                if (rootFolderPath.empty())
                {
                    spdlog::warn("Could not work out where folder {} is; skipping it.", rootFolderId);
                    continue;
                }

                // Enumerable, not merely present, before anything under it counts as inspected.
                //
                // is_directory was not enough, and the difference is the whole hazard: it answers what
                // the path IS, not whether its contents can be listed. A root whose permissions deny
                // listing is still a directory, so it passed - and then the walk below yielded nothing,
                // which from the outside is indistinguishable from an empty root. Every row underneath
                // landed in the leftovers and was deleted or marked.
                //
                // So eligibility comes from doing the thing the walk is about to do: open the directory
                // for enumeration and see whether that is allowed. One error_code covers all three ways
                // a root can be unusable - gone, not a directory, or not listable.
                //
                // The root only. A subdirectory that cannot be listed part-way down is a different and
                // narrower case, and this does not claim to cover it.
                std::error_code rootEc;
                const std::filesystem::directory_iterator rootProbe{rootFolderPath, rootEc};
                if (rootEc)
                {
                    spdlog::warn("Root {} is not there or cannot be listed ({}); skipping it, and nothing under it counts as looked at.",
                        pathToString(rootFolderPath),
                        rootEc.message());
                    continue;
                }

                // Same again, from the other side. inspectedFolders is what says a folder was really
                // looked at, so a partial answer here under-reports what was inspected and hands the
                // difference to the leftovers.
                std::unordered_set<FolderId> foldersInRoot;
                if (const auto rootResult = folderDatabase.getAllChildFolders({rootFolderId}, foldersInRoot); !rootResult.isOk())
                {
                    spdlog::error(
                        "Scan refused: the folders under root {} could not be determined - {}", pathToString(rootFolderPath), rootResult.errorMessage);
                    finishWalked();
                    return false;
                }

                // A library root of its own below this one that is not there or cannot be listed: a second drive
                // mounted inside the first and now unplugged. The walk of this root yields nothing for it, as it
                // does for a folder that was deleted, and the difference is that the user said this folder is a
                // root: its absence is a drive that is away, and what is under it has not been looked at. Without
                // this its tracks reach the leftovers and are marked missing, or removed from the library and
                // from every mix (#184). The same probe as for the root above.
                for (const auto &libraryRootPath : libraryRootPaths)
                {
                    // Two paths from one string. For the folder row, libraryRootFolderPath, which is what
                    // rebuildOfflineFoldersTable and the library-folders dialog use and reads the string the way
                    // the walk below does, so that this finds the folder the root's tracks are filed under. For
                    // the disk, the string as the
                    // UTF-8 it is, which is the directory the user registered. The two are the same path unless the
                    // process's narrow code page is not UTF-8.
                    const auto nestedId = m_db.getFolderDatabase().findOrCreateFolderByPath(libraryRootFolderPath(libraryRootPath));
                    if (nestedId <= 0 || nestedId == rootFolderId || !foldersInRoot.contains(nestedId))
                    {
                        continue;
                    }
                    std::error_code nestedEc;
                    const std::filesystem::directory_iterator nestedProbe{pathFromString(libraryRootPath), nestedEc};
                    if (!nestedEc)
                    {
                        continue;
                    }
                    std::unordered_set<FolderId> foldersInNested;
                    if (const auto nestedResult = folderDatabase.getAllChildFolders({nestedId}, foldersInNested); !nestedResult.isOk())
                    {
                        spdlog::error("Scan refused: the folders under root {} could not be determined - {}", libraryRootPath, nestedResult.errorMessage);
                        finishWalked();
                        return false;
                    }
                    spdlog::warn("Root {}, which is below {}, is not there or cannot be listed ({}); nothing under it counts as looked at.",
                        libraryRootPath,
                        pathToString(rootFolderPath),
                        nestedEc.message());
                    foldersInRoot.erase(nestedId);
                    for (const auto folderId : foldersInNested)
                    {
                        foldersInRoot.erase(folderId);
                    }
                }
                inspectedFolders.insert(foldersInRoot.begin(), foldersInRoot.end());

                // Past both of the ways a root is skipped above, so this root is one the walk really
                // reached. Recorded here rather than after the walk because a failure further down
                // fails the whole scan, and the caller is told not to record anything at all then.
                if (scannedRoots != nullptr)
                {
                    scannedRoots->insert(rootFolderId);
                }

                spdlog::info("Scanning folder: {}", pathToString(rootFolderPath));
                juce::RangedDirectoryIterator iter{juce::File(pathToString(rootFolderPath)), true, "*.mp3;*.wav;*.flac;*.ogg", juce::File::findFiles};

                for (const auto &entry : iter)
                {
                    if (m_pShouldCancel && *m_pShouldCancel)
                    {
                        finishWalked();
                        return false;
                    }

                    const juce::File &file = entry.getFile();
                    const auto fullPathStr = file.getFullPathName().toStdString();

                    filesProcessedThisSession++;
                    if (m_progressCb && (filesProcessedThisSession % 100 == 0))
                    {
                        const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_scanStartTime).count();
                        if (elapsedSec >= 0.25)
                        {
                            const double songsPerSec = static_cast<double>(filesProcessedThisSession) / elapsedSec;
                            const auto songsPerMin = static_cast<int64_t>(std::llround(songsPerSec * 60.0));
                            if (songsPerSec >= 10.0)
                            {
                                m_progressCb(-1.0f,
                                    std::format("Scanned {:L} files ({:.0f} songs/s, {:L} songs/min)...",
                                        filesProcessedThisSession,
                                        songsPerSec,
                                        songsPerMin));
                            }
                            else
                            {
                                m_progressCb(-1.0f,
                                    std::format("Scanned {:L} files ({:.1f} songs/s, {:L} songs/min)...",
                                        filesProcessedThisSession,
                                        songsPerSec,
                                        songsPerMin));
                            }
                        }
                        else
                        {
                            m_progressCb(-1.0f, std::format("Scanned {:L} files...", filesProcessedThisSession));
                        }
                    }

                    // we're getting filenames, not folders
                    const std::filesystem::path fullPath{fullPathStr};
                    const std::string filename{file.getFileName().toStdString()};

                    // we identify the folder by its parent path
                    FolderId parentFolderId = m_db.getFolderDatabase().findOrCreateFolderByPath(fullPath.parent_path());
                    if (parentFolderId <= 0)
                        continue;

                    const auto normalizedFilename = normalizeForCache(filename);

                    // Skip if this physical file was already processed this run via another root.
                    if (!processedThisRun.insert({parentFolderId, normalizedFilename}).second)
                    {
                        continue;
                    }

                    // The row this file already has, if it has one. -1 means it looked new here.
                    TrackId existingTrackId{-1};

                    // let's check if the folder existed before:
                    auto item = existingTrackCache.find(parentFolderId);
                    if (item == existingTrackCache.end())
                    {
                        // debug, not info: on a first scan this is every file.
                        spdlog::debug("File {} is new in {}, processing.", filename, pathToString(fullPath.parent_path()));
                    }
                    else
                    {
                        // check if this file already exists in the folder
                        const auto known{item->second.find(normalizedFilename)};
                        if (known != item->second.end())
                        {
                            existingTrackId = known->second;
                            item->second.erase(known);

                            // The file is back. Clear the flag here, before the early-out below: the
                            // ordinary scan is the un-forced one, so clearing after that continue would
                            // mean it effectively never ran. Nothing else about the track is touched -
                            // the row keeps its id, and with it every mix reference and working set
                            // membership that points at it.
                            if (previouslyMissing.contains(existingTrackId))
                            {
                                const auto result{m_db.setTrackPathMissing(existingTrackId, false)};
                                if (!result.isOk())
                                {
                                    spdlog::error("Failed to clear missing flag for track {} ({}): {}", existingTrackId, filename, result.errorMessage);
                                    finishWalked();
                                    return false;
                                }
                                spdlog::info("Track {} ({}) is back on disk; cleared its missing flag.", existingTrackId, filename);
                            }

                            //spdlog::debug("Track {} already exists in folder {}.", filename, pathToString(fullPath.parent_path()));
                            if (!m_forceRescanAll)
                            {
                                // If we're not forcing a rescan, skip this file
                                continue;
                            }
                        }
                        else
                        {
                            spdlog::debug("Track {} is new in folder {}, processing.", filename, pathToString(fullPath.parent_path()));
                        }
                    }

                    FileToRead walked;
                    walked.info.trackId = existingTrackId;
                    walked.info.filename = filename;
                    walked.info.folderId = parentFolderId;
                    walked.info.date_added = std::chrono::system_clock::now();
                    walked.info.last_modified_fs = timestampFromInt64(file.getLastModificationTime().toMilliseconds());
                    walked.info.filesize_bytes = file.getSize();
                    assert(walked.info.is_missing == false);
                    walked.info.last_scanned = std::chrono::system_clock::now();
                    walked.path = fullPath;
                    walked.normalizedFilename = normalizedFilename;
                    toRead.push_back(std::move(walked));
                    if (toRead.size() >= readChunkSize)
                    {
                        readWalkedFiles();
                    }
                }
            }

            // Before the leftovers are looked at: the phases below read the database and write to it themselves.
            finishWalked();

            // The last chunk's reads take a moment, and a cancel that came in meanwhile has to stop the scan
            // before the leftovers are marked missing or removed.
            if (m_pShouldCancel && *m_pShouldCancel)
            {
                return false;
            }

            // The walk is over, so the leftovers in existingTrackCache are exactly the tracks whose files
            // were not found. A held-back file matching one of those is a file that moved.
            if (!possiblyMoved.empty())
            {
                // The leftovers by id, so a match can be recognised and then removed from the cache - a
                // track that has been re-identified must not also be marked missing or deleted.
                std::unordered_map<TrackId, std::pair<FolderId, std::string>> leftovers;
                for (const auto &folderEntry : existingTrackCache)
                {
                    for (const auto &track : folderEntry.second)
                    {
                        leftovers[track.second] = {folderEntry.first, track.first};
                    }
                }

                // Is the file this row names really not there any more?
                //
                // Two things, and the first is the one that is easy to leave out: somebody has to have
                // looked. A row is only eligible if the root covering its folder was resolved and found
                // on disk this run - see inspectedFolders. Then, and only then, the file's own absence
                // means what it looks like.
                //
                // Note it is the file that is checked, not its folder. Moving a whole folder somewhere
                // else leaves the old folder deleted, and that is the ordinary case this exists to
                // support - so a missing folder is fine, and a missing root is not.
                const auto sourceConfirmedGone = [this, &filenameById, &leftovers, &inspectedFolders](TrackId candidate) -> bool
                {
                    const auto name{filenameById.find(candidate)};
                    const auto where{leftovers.find(candidate)};
                    if (name == filenameById.end() || where == leftovers.end())
                    {
                        return false;
                    }

                    if (!inspectedFolders.contains(where->second.first))
                    {
                        return false;
                    }

                    const auto folder{m_db.reconstructFullPath(where->second.first)};
                    if (folder.empty())
                    {
                        return false;
                    }

                    // Decided on the status type, not on the error code. An absent file is reported
                    // through both on this platform - not_found in the status and an errno in the code -
                    // so treating any error as "cannot tell" would make every genuinely moved file
                    // unrecognisable, while treating a clear code as proof would do the opposite. A
                    // folder that cannot be read at all answers with neither, and is refused.
                    std::error_code fileEc;
                    const auto fileStatus = std::filesystem::symlink_status(folder / pathFromString(name->second), fileEc);
                    return fileStatus.type() == std::filesystem::file_type::not_found;
                };

                // How many newly found files fell into each group.
                std::unordered_map<std::string, int> newFilesPerGroup;
                for (const auto &moved : possiblyMoved)
                {
                    ++newFilesPerGroup[moved.groupKey];
                }

                for (auto &moved : possiblyMoved)
                {
                    auto &trackInfo{moved.info};
                    const auto &candidates{byNameAndSize[moved.groupKey]};
                    const auto newFiles{newFilesPerGroup[moved.groupKey]};

                    // One file, one row, that row's file confirmed gone. All three, or it is not a move.
                    //
                    //  - One row in the group. Not "one gone row": a second row of the same name and
                    //    size that is still on disk means this name and size does not identify anything,
                    //    and the fact that one of them vanished does not make the other one's twin this
                    //    file.
                    //  - One new file in the group. Two identical new files competing for one vanished
                    //    row would otherwise hand the identity to whichever the directory walk returned
                    //    first, which is not a decision, it is an accident.
                    //  - The old file is confirmed absent, by going and looking. Being a leftover is not
                    //    that: a root whose path could not be reconstructed is skipped outright, and the
                    //    directory walk reports nothing about a subtree it could not enter, so every row
                    //    under an unreadable or disconnected folder lands in the leftovers looking
                    //    exactly like a file that was deleted. Acting on that reassigns a track, and
                    //    every mix that uses it, to a copy somewhere else while the original is still
                    //    sitting on a drive that happened to be unplugged.
                    //
                    // Anything else is inserted as a new track. That loses the history, which can be put
                    // back by hand; the alternative attaches a mix to the wrong file and never says so.
                    const bool oneMatch{candidates.size() == 1 && newFiles == 1 && leftovers.contains(candidates.front())};
                    const bool confirmedGone{oneMatch && sourceConfirmedGone(candidates.front())};
                    if (!confirmedGone)
                    {
                        spdlog::info("{} is not unambiguously a moved file ({} matching row(s), {} matching new file(s), old file confirmed gone: {}); "
                                     "inserting it as new.",
                            trackInfo.filename,
                            candidates.size(),
                            newFiles,
                            confirmedGone);

                        if (!m_db.saveTrackInfo(trackInfo).isOk())
                        {
                            spdlog::error("Failed to save track info for {}", trackInfo.filename);
                            ++writeFailures;
                        }
                        continue;
                    }

                    trackInfo.trackId = candidates.front();
                    const auto result{m_db.updateScannedTrackData(trackInfo, moved.read)};
                    if (!result.isOk())
                    {
                        // Reported, then inserted anyway: a file on disk that the library does not list
                        // is the worse outcome of the two. Counted either way - the move did not happen,
                        // and the mixes that used the old row are still pointing at a missing track.
                        spdlog::error("Could not move track {} to its new folder ({}): {}", trackInfo.trackId, trackInfo.filename, result.errorMessage);
                        ++writeFailures;
                        trackInfo.trackId = -1;
                        if (!m_db.saveTrackInfo(trackInfo).isOk())
                        {
                            spdlog::error("Failed to save track info for {}", trackInfo.filename);
                        }
                        continue;
                    }

                    spdlog::info("Track {} ({}) moved; kept its id, and every mix that uses it.", trackInfo.trackId, trackInfo.filename);

                    // Out of the cache, or the loop below would mark a track missing whose file is on
                    // disk under a name this scan has just written down. The flag itself is already
                    // clear: updateScannedTrackData wrote is_missing = 0.
                    //
                    // Nothing is taken out of the leftovers map, because nothing else can reach this
                    // track: a track belongs to one group, and a group that gets here has exactly one
                    // file in it.
                    const auto &where{leftovers[trackInfo.trackId]};
                    existingTrackCache[where.first].erase(where.second);
                }
            }

            // What is left in existingTrackCache is every track whose file was not found - but "not
            // found" only means "gone" where somebody actually looked.
            //
            // A root that could not be resolved, or that lives on a drive nobody plugged in, is skipped
            // without walking anything beneath it. Its folders never reach inspectedFolders, and its
            // tracks were never erased from this cache, because no file under it was visited. They look
            // identical to a deleted file from here and they are not one.
            //
            // The eligibility rule is already written down twice in this file - once above
            // inspectedFolders itself, once above sourceConfirmedGone, which consults it before
            // reassigning a track's identity. This is the third place that needed it and the only one
            // where getting it wrong deletes rows: below, m_removeMissingFiles hands these ids to
            // removeTracks, and the delete cascades into mix membership.
            //
            // Folder by folder rather than track by track, because the set is keyed by folder and a
            // root is missing or present as a whole.
            size_t missingTrackCount = 0;
            size_t strandedTrackCount = 0;
            for (const auto &item : existingTrackCache)
            {
                if (inspectedFolders.contains(item.first))
                {
                    missingTrackCount += item.second.size();
                }
                else
                {
                    strandedTrackCount += item.second.size();
                }
            }

            if (strandedTrackCount > 0)
            {
                // Warn, not fail. A scan of a library whose external drive is unplugged is an ordinary
                // thing to do and should still scan everything else; what it must not do is quietly
                // conclude that the unreachable half was deleted.
                spdlog::warn("{} track(s) sit in folders no root reached this run - left alone rather than treated as missing.", strandedTrackCount);
            }

            if (missingTrackCount > 0)
            {
                spdlog::info("Found {} tracks in the database that are missing from the filesystem.", missingTrackCount);

                if (m_removeMissingFiles)
                {
                    spdlog::info("User opted to remove missing files. Collecting IDs for deletion...");

                    std::vector<TrackId> idsToDelete;
                    for (const auto &item : existingTrackCache)
                    {
                        if (!inspectedFolders.contains(item.first))
                        {
                            continue;
                        }

                        for (const auto &track : item.second)
                        {
                            idsToDelete.push_back(track.second);
                        }
                    }
                    spdlog::info("Removing {} missing tracks from the database...", idsToDelete.size());

                    const auto removeTrackSuccess = m_db.removeTracks(idsToDelete);
                    if (removeTrackSuccess.isOk())
                    {
                        spdlog::info("Successfully removed {} missing tracks from the database.", idsToDelete.size());
                    }
                    else
                    {
                        // Counted, like every other write that did not happen. The user asked for these
                        // rows to be gone; a scan that leaves them and says it succeeded is the same
                        // failure as the forced rescan that wrote nothing and said it succeeded.
                        spdlog::error("Failed to remove missing tracks from the database: {}", removeTrackSuccess.errorMessage);
                        ++writeFailures;
                    }

                    // the database needs to check if the folders are empty. so:
                    const auto removeFoldersSuccess = folderDatabase.removeEmptyFolders();
                    if (removeFoldersSuccess)
                    {
                        spdlog::info("Successfully removed empty folders from the database.");
                    }
                    else
                    {
                        spdlog::error("Failed to remove empty folders from the database");
                        ++writeFailures;
                    }
                }
                else
                {
                    // Only the ones that are newly missing: the leftovers now include tracks that were
                    // already flagged when the scan started, and rewriting a 1 over a 1 is thousands of
                    // pointless updates on a library this size.
                    size_t newlyMarked = 0;
                    for (const auto &item : existingTrackCache)
                    {
                        if (!inspectedFolders.contains(item.first))
                        {
                            continue;
                        }

                        for (const auto &track : item.second)
                        {
                            if (previouslyMissing.contains(track.second))
                            {
                                continue;
                            }

                            const auto result{m_db.setTrackPathMissing(track.second, true)};
                            if (!result.isOk())
                            {
                                // Same reasoning as clearing the flag above: a scan that reports success
                                // while a track it knows is gone still says otherwise is worse than a
                                // scan that admits it failed. track.first is the normalized cache key,
                                // which is enough to identify the file.
                                spdlog::error("Failed to mark track {} ({}) as missing: {}", track.second, track.first, result.errorMessage);
                                return false;
                            }
                            ++newlyMarked;
                        }
                    }
                    spdlog::info("Marked {} newly missing files in the database ({} were already flagged).",
                                 newlyMarked, missingTrackCount - newlyMarked);
                }
            }

            // Tracks that came back go back into the mixes they were recorded in (#35). After the deletions
            // above, so a mix that lost a track in this very scan is seen as having lost it; and on every scan,
            // not only one that inserted something, so a scan that was cancelled is made good by the next.
            {
                int restoredRows = 0;
                if (const auto restore = m_db.getMixManager().restoreReturnedTracks(restoredRows); !restore.isOk())
                {
                    spdlog::error("Could not put returned tracks back into their recorded mixes: {}", restore.errorMessage);
                    ++writeFailures;
                }
                else if (restoredRows > 0)
                {
                    spdlog::info("Put {} returned track(s) back into the mixes they were recorded in.", restoredRows);
                }
            }

            if (m_progressCb)
                m_progressCb(1.0f, "Scan complete.");

            if (writeFailures > 0)
            {
                spdlog::error("Scan loop finished, but {} write(s) failed. See the errors above.", writeFailures);
                return false;
            }

            spdlog::info("Scan loop finished.");
            return true;
        }
    } // namespace database
} // namespace jucyaudio
