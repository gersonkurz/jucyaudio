#include <Database/Includes/Constants.h>
#include <Database/Includes/MixTrackUtils.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteMixManager.h>
#include <Database/Sqlite/SqliteMixSummary.h>
#include <Database/Sqlite/SqliteMixTrackCodec.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteTransaction.h>
#include <Database/BackgroundTasks/EnergyAnalyzer.h>
#include <Database/BackgroundTasks/TransitionCalculator.h>
#include <Database/TrackLibrary.h>
#include <UI/Settings.h>
#include <Utils/AssortedUtils.h>
#include <Utils/StringWriter.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <chrono>
#include <algorithm>
#include <limits>
#include <map>
#include <format>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <Database/UndoManager.h>

using json = nlohmann::json;

namespace
{
    using namespace jucyaudio;
    using namespace jucyaudio::database;

    bool finalizeMixForExportTransaction(SqliteDatabase& db, SqliteTransaction& transaction, MixId mixId)
    {
        SqliteStatement stmt_info{db, "SELECT status, source_ws_id FROM Mixes WHERE mix_id = ?;"};
        stmt_info.addParam(mixId);
        if (!stmt_info.getNextResult())
        {
            spdlog::error("FinalizeMix: Could not find mix with ID {}", mixId);
            return false;
        }

        std::string status = stmt_info.getText(0);
        std::optional<WorkingSetId> source_ws_id;
        if (!stmt_info.isNull(1))
        {
            source_ws_id = stmt_info.getInt64(1);
        }

        if (status != "New" || !source_ws_id.has_value())
        {
            return true;
        }

        SqliteStatement stmt_prune{db,
            "SELECT track_id FROM MixTracks WHERE mix_id = ? AND order_in_mix <= "
            "(SELECT MAX(order_in_mix) FROM MixTracks WHERE mix_id = ?)"};
        stmt_prune.addParam(mixId);
        stmt_prune.addParam(mixId);

        std::vector<TrackId> tracksToPrune;
        while (stmt_prune.getNextResult())
        {
            tracksToPrune.push_back(stmt_prune.getInt64(0));
        }

        if (!tracksToPrune.empty())
        {
            StringWriter delete_query;
            delete_query.append("DELETE FROM WorkingSetTracks WHERE ws_id = ? AND track_id IN (");
            for (size_t i = 0; i < tracksToPrune.size(); ++i)
            {
                delete_query.append(std::to_string(tracksToPrune[i]));
                if (i < tracksToPrune.size() - 1)
                    delete_query.append(",");
            }
            delete_query.append(");");

            SqliteStatement stmt_delete{db, delete_query.asString()};
            stmt_delete.addParam(source_ws_id.value());
            if (!stmt_delete.execute())
            {
                spdlog::error("FinalizeMix: Failed to prune tracks from working set {}", source_ws_id.value());
                return false;
            }
        }

        if (!transaction.execute("UPDATE Mixes SET status = 'Finalized', source_ws_id = NULL WHERE mix_id = ?;", mixId))
        {
            spdlog::error("FinalizeMix: Failed to update mix status for mix ID {}", mixId);
            return false;
        }

        return true;
    }

    MixInfo mixInfoFromStatement(const SqliteStatement &stmt)
    {
        MixInfo info{};
        size_t col = 0;
        info.mixId = stmt.getInt64(col++);
        info.name = stmt.getText(col++);
        info.timestamp = timestampFromInt64(stmt.getInt64(col++));
        info.numberOfTracks = stmt.getInt64(col++);
        info.totalDuration = durationFromInt64(stmt.getInt64(col++));
        if (!stmt.isNull(col))
            info.source_ws_id = stmt.getInt64(col);
        col++;
        if (!stmt.isNull(col))
            info.status = stmt.getText(col);
        col++;

        // Check if we have the export fields (they might not be present in all queries)
        if (stmt.getNumberOfColumns() > col)
        {
            if (!stmt.isNull(col))
                info.exportedAt = timestampFromInt64(stmt.getInt64(col));
            col++;
        }
        if (stmt.getNumberOfColumns() > col)
        {
            if (!stmt.isNull(col))
                info.exportFolder = stmt.getText(col);
            col++;
        }

        return info;
    }

    /// @brief What a mix held before it is changed, or a reason why that is not known.
    ///
    /// Callers compare this against the mix afterwards to work out which transitions to
    /// recalculate. An empty vector is a legitimate answer for an empty mix, so a failed read must
    /// not look like one: "no old tracks" makes the comparison conclude nothing changed and skip
    /// the recalculation entirely, on a mix that was then modified anyway.
    DbResult loadMixTracksForMix(database::SqliteDatabase &db, MixId mixId, std::vector<MixTrack> &tracksOut, std::vector<int64_t> &rowIdsOut)
    {
        return database::readMixTracksChecked(db, mixId, tracksOut, &rowIdsOut);
    }

    /// @param oldRowIds The rowid of each of @p oldTracks, read with them. Rows keep their rowid through the
    ///        removal's renumbering, which is what lets a remaining row be found where it was.
    bool recalculateNewAdjacenciesAfterTrackRemoval(
        database::SqliteDatabase &db, MixId mixId, const std::vector<MixTrack> &oldTracks, const std::vector<int64_t> &oldRowIds)
    {
        using namespace jucyaudio::database::background_tasks;

        if (!config::theSettings.mixEditingSettings.useSmartAutomix.get())
        {
            return true;
        }

        std::vector<MixTrack> newTracks;
        std::vector<int64_t> newRowIds;
        if (const auto read = loadMixTracksForMix(db, mixId, newTracks, newRowIds); !read.isOk())
        {
            // Not "nothing to do". Returning true here would let the caller commit a mix whose
            // transitions were never recalculated, with nothing to say so.
            spdlog::error("Could not re-read mix {} to recalculate transitions: {}", mixId, read.errorMessage);
            return false;
        }

        if (newTracks.size() < 2 || oldTracks.empty())
        {
            return true;
        }

        // A boundary is new when its two rows were not next to each other before the removal - found by row, not
        // by track ids. Matching pairs of track ids let a new A -> B boundary take the place of an old A -> B
        // elsewhere in a mix that repeats the pair, and the wrong one was recalculated (#120).
        std::unordered_map<int64_t, size_t> oldIndexOfRow;
        for (size_t i = 0; i < oldRowIds.size(); ++i)
        {
            oldIndexOfRow.emplace(oldRowIds[i], i);
        }
        const auto oldIndexOf = [&oldIndexOfRow](int64_t rowId) -> std::optional<size_t>
        {
            const auto it = oldIndexOfRow.find(rowId);
            return it == oldIndexOfRow.end() ? std::nullopt : std::optional<size_t>{it->second};
        };
        std::vector<size_t> newBoundaryIndices;
        for (size_t i = 0; i + 1 < newTracks.size(); ++i)
        {
            const auto before = oldIndexOf(newRowIds[i]);
            const auto after = oldIndexOf(newRowIds[i + 1]);
            if (!before || !after || *after != *before + 1)
            {
                newBoundaryIndices.push_back(i);
            }
        }

        if (newBoundaryIndices.empty())
        {
            return true;
        }

        std::unordered_map<TrackId, TrackInfo> trackInfoCache;
        auto getTrackInfo = [&trackInfoCache](TrackId trackId) -> std::optional<TrackInfo>
        {
            if (const auto it = trackInfoCache.find(trackId); it != trackInfoCache.end())
            {
                return it->second;
            }

            const auto trackOpt = theTrackLibrary.getTrackById(trackId);
            if (!trackOpt)
            {
                return std::nullopt;
            }

            trackInfoCache.emplace(trackId, *trackOpt);
            return trackOpt;
        };

        const bool linkEnvelopePoints = config::theSettings.mixEditingSettings.linkEnvelopePointsToAttachPoints.get();
        std::set<size_t> changedTrackIndices;

        for (const auto boundaryIndex : newBoundaryIndices)
        {
            auto &trackA = newTracks[boundaryIndex];
            auto &trackB = newTracks[boundaryIndex + 1];

            const auto trackAInfoOpt = getTrackInfo(trackA.trackId);
            const auto trackBInfoOpt = getTrackInfo(trackB.trackId);
            if (!trackAInfoOpt || !trackBInfoOpt)
            {
                spdlog::warn("Smart recalculation skipped for pair {} -> {}: track info missing",
                    trackA.trackId, trackB.trackId);
                continue;
            }

            const auto energyA = EnergyAnalyzer::getCachedData(*trackAInfoOpt);
            const auto energyB = EnergyAnalyzer::getCachedData(*trackBInfoOpt);
            if (!(energyA && energyA->isValid && energyB && energyB->isValid))
            {
                // User-requested behavior: no fallback; leave unchanged.
                spdlog::info("Smart recalculation skipped for pair {} -> {}: cached energy missing/invalid",
                    trackA.trackId, trackB.trackId);
                continue;
            }

            // An analysis that no longer matches its track gets the fixed fallback, 5 s as a new automix defaults
            // to (#178). That is not the missing-analysis case above: there the saved points are left alone, here
            // they may lie past the end of a file that has become shorter.
            const auto transition = TransitionCalculator::calculate(*energyA, trackAInfoOpt->duration, *energyB, trackBInfoOpt->duration, Duration_t{5000});

            const auto oldAttachToA = trackA.attachTo;
            const auto oldAttachFromB = trackB.attachFrom;

            auto newAttachToA = transition.attachToA;
            auto newAttachFromB = transition.attachFromB;

            newAttachToA = std::max(Duration_t{0}, std::min(newAttachToA, trackAInfoOpt->duration));
            newAttachFromB = std::max(Duration_t{0}, std::min(newAttachFromB, trackBInfoOpt->duration));

            if (newAttachToA <= trackA.attachFrom)
            {
                newAttachToA = trackAInfoOpt->duration;
            }
            if (newAttachFromB >= trackB.attachTo)
            {
                newAttachFromB = Duration_t{0};
            }

            if (newAttachToA != oldAttachToA)
            {
                if (linkEnvelopePoints)
                {
                    trackA.scaleEnvelopePointsForAttachChange(
                        trackA.attachFrom,
                        trackA.attachFrom,
                        oldAttachToA,
                        newAttachToA,
                        trackAInfoOpt->duration);
                }
                trackA.attachTo = newAttachToA;
                changedTrackIndices.insert(boundaryIndex);
            }

            if (newAttachFromB != oldAttachFromB)
            {
                if (linkEnvelopePoints)
                {
                    trackB.scaleEnvelopePointsForAttachChange(
                        oldAttachFromB,
                        newAttachFromB,
                        trackB.attachTo,
                        trackB.attachTo,
                        trackBInfoOpt->duration);
                }
                trackB.attachFrom = newAttachFromB;
                changedTrackIndices.insert(boundaryIndex + 1);
            }

            if (newAttachToA != oldAttachToA || newAttachFromB != oldAttachFromB)
            {
                spdlog::info("Smart recalculation {} -> {}: attachTo {}ms -> {}ms, attachFrom {}ms -> {}ms",
                    trackA.trackId, trackB.trackId,
                    oldAttachToA.count(), newAttachToA.count(),
                    oldAttachFromB.count(), newAttachFromB.count());
            }
        }

        if (changedTrackIndices.empty())
        {
            return true;
        }

        // By rowid: a damaged mix can hold two rows at one position, and writing by position gave both the settings
        // of the one that was recalculated (#109).
        SqliteStatement updateStmt{db, "UPDATE MixTracks SET mix_data=? WHERE mix_id=? AND rowid=?;"};
        for (const auto trackIndex : changedTrackIndices)
        {
            const auto &track = newTracks[trackIndex];
            json mixDataJson = track;

            updateStmt.addParam(mixDataJson.dump());
            updateStmt.addParam(mixId);
            updateStmt.addParam(newRowIds[trackIndex]);
            if (!updateStmt.execute() || db.getChangesCount() != 1)
            {
                spdlog::error("Failed to persist recalculated transition data for mix {}, order {}", mixId, track.orderInMix);
                return false;
            }
            updateStmt.reset();
        }

        return true;
    }
} // namespace

namespace jucyaudio
{
    namespace database
    {
        MixInfo SqliteMixManager::getMix(MixId mixId) const
        {
            // Direct query without export_folder filtering - need to load any mix regardless of export status
            SqliteStatement stmt{m_db, R"SQL(SELECT
                mix_id, name, timestamp, track_count, total_length, source_ws_id, status, exported_at, export_folder
                FROM Mixes WHERE mix_id = ?;)SQL"};

            stmt.addParam(mixId);

            if (stmt.getNextResult())
            {
                return mixInfoFromStatement(stmt);
            }

            return MixInfo{}; // Return empty if not found
        }

        std::vector<MixInfo> SqliteMixManager::getMixes(const TrackQueryArgs &args) const
        {
            // Check if we need to filter offline mixes
            const bool filterOffline = !config::theSettings.uiSettings.showOfflineTracks;
            
            // Check if the temp table exists (only created when there are offline folders)
            bool tempTableExists = false;
            if (filterOffline)
            {
                SqliteStatement checkStmt{m_db, "SELECT name FROM sqlite_temp_master WHERE type='table' AND name='OfflineMixes';"};
                tempTableExists = checkStmt.getNextResult();
            }
            
            std::string BASE_STMT;
            if (filterOffline && tempTableExists)
            {
                // Filter out offline mixes and exported mixes
                BASE_STMT = R"SQL(SELECT
    m.mix_id,
    m.name,
    m.timestamp as created,
    m.track_count,
    m.total_length,
    m.source_ws_id,
    m.status,
    m.exported_at,
    m.export_folder
FROM Mixes m
WHERE m.mix_id NOT IN (SELECT mix_id FROM temp.OfflineMixes)
AND m.export_folder IS NULL
)SQL";
            }
            else
            {
                // Show all non-exported mixes
                BASE_STMT = R"SQL(SELECT
    m.mix_id,
    m.name,
    m.timestamp as created,
    m.track_count,
    m.total_length,
    m.source_ws_id,
    m.status,
    m.exported_at,
    m.export_folder
FROM Mixes m
WHERE m.export_folder IS NULL
)SQL";
            }

            StringWriter output;
            output.append(BASE_STMT);
            bool first = true;
            if (!args.searchTerms.empty())
            {
                // We now always have a WHERE clause (for export_folder IS NULL)
                output.append(" AND ");
                for (const auto &searchTerm : args.searchTerms)
                {
                    if (first)
                    {
                        first = false;
                    }
                    else
                    {
                        output.append(" AND ");
                    }
                    output.append("m.name LIKE '%");
                    output.append(searchTerm);
                    output.append("%'");
                }
            }
            if (args.mixId)
            {
                // We now always have a WHERE clause (for export_folder IS NULL)
                output.append(" AND ");
                output.append("m.mix_id = ");
                output.append(std::to_string(args.mixId));
            }
            output.append("\nGROUP BY m.mix_id, m.name, m.timestamp\n");
            if (!args.sortBy.empty())
            {
                output.append("ORDER BY ");
                bool first = true;
                for (const auto &sortOrder : args.sortBy)
                {
                    if (first)
                    {
                        first = false;
                    }
                    else
                    {
                        output.append(", ");
                    }
                    output.append(sortOrder.columnName);
                    if (sortOrder.descending)
                        output.append(" DESC");
                    else
                        output.append(" ASC");
                }
            }
            const auto sql_statement = output.asString();
            spdlog::debug("Executing SQL statement to get mixes: {}", sql_statement);
            std::vector<MixInfo> mixes;
            SqliteStatement stmt{m_db};
            stmt.query(
                [&mixes, &stmt]() -> bool
                {
                    mixes.emplace_back(mixInfoFromStatement(stmt));
                    return true;
                },
                sql_statement);
            return mixes;
        }

        namespace
        {
            /// @brief Do these two describe the same audio?
            ///
            /// Compares only what the renderer consumed: identity, position, and the fields that shape
            /// the sound. Everything a MixTrack holds beyond these is either derived or not part of the
            /// mix. Exact float comparison on the gain is deliberate - both sides parsed the same stored
            /// text, so an unchanged mix yields identical values and anything else is a real edit.
            bool describesSameAudio(const MixTrack &a, const MixTrack &b)
            {
                return a.trackId == b.trackId && a.orderInMix == b.orderInMix && a.cueStart == b.cueStart && a.cueEnd == b.cueEnd &&
                       a.attachFrom == b.attachFrom && a.attachTo == b.attachTo && a.gainAdjustment == b.gainAdjustment &&
                       a.envelopePoints == b.envelopePoints;
            }

            /// @brief Parse a MixRecovery row back into the MixTrack the renderer would have seen.
            ///
            /// Used only to answer "did this change?" - the text itself is stored untouched. Mirrors what
            /// mixTrackFromStatement does for the live table, which is why the same from_json runs here.
            ///
            /// @return Nothing if the stored text will not parse. Deliberately not a defaulted MixTrack:
            ///         one of those would carry the ids and default audio fields, and a rendered track
            ///         with no edits has exactly those - so it could compare equal and wave malformed
            ///         data through into the record.
            ///
            /// An empty mix_data is not a failure. The live table treats it as "defaults apply", and so
            /// does this.
            std::optional<MixTrack> parseForComparison(const MixRecoveryEntry &entry)
            {
                MixTrack track{};
                track.trackId = entry.trackId;
                track.orderInMix = entry.orderInMix;
                if (!entry.mixData.empty())
                {
                    // Caught rather than propagated: a mix that will not parse should refuse the capture,
                    // not abort the export that is calling us.
                    try
                    {
                        json::parse(entry.mixData).get_to(track);
                    }
                    catch (const std::exception &e)
                    {
                        spdlog::warn("[MixRecovery] Could not parse mix_data for track {}: {}", entry.trackId, e.what());
                        return std::nullopt;
                    }
                }
                return track;
            }
        } // namespace

        DbResult SqliteMixManager::getAllMixes(std::vector<MixInfo> &mixes) const
        {
            // Accumulated locally and handed over only once the query has finished. query() returns
            // false on a prepare, bind or step failure, and a step failure lands part way through - so
            // assigning as we go would give the caller a partial list that looks like the whole library.
            std::vector<MixInfo> loaded;
            SqliteStatement stmt{m_db};
            // No WHERE at all, and no dependency on any UI setting. The column list matches what
            // mixInfoFromStatement reads, positionally, which is why it is spelled out rather than
            // being a SELECT *.
            const bool queryOk = stmt.query(
                [&loaded, &stmt]() -> bool
                {
                    loaded.emplace_back(mixInfoFromStatement(stmt));
                    return true;
                },
                "SELECT mix_id, name, timestamp, track_count, total_length, source_ws_id, status, exported_at, export_folder "
                "FROM Mixes ORDER BY mix_id ASC");

            if (!queryOk)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to enumerate mixes: " + m_db.getLastError());
            }

            mixes = std::move(loaded);
            return DbResult::success();
        }

        namespace
        {
            /// @brief A file as MixRecovery records it and as the live tables hold it: name, size, folder.
            /// The folder is the normalised path (Folders.root_path), so a record that stored the
            /// case-preserving actual_path compares equal once normalised.
            std::string fileIdentity(const std::string &filename, int64_t filesizeBytes, const std::string &folderKey)
            {
                return std::format("{}\n{}\n{}", filename, filesizeBytes, folderKey);
            }

            /// @brief The file identity of a live track, or empty for a row with no track behind it.
            DbResult liveFileIdentity(SqliteDatabase &db, TrackId trackId, std::string &identity)
            {
                identity.clear();
                SqliteStatement stmt{db,
                    "SELECT t.filename, t.filesize_bytes, COALESCE(f.root_path, '') FROM Tracks t "
                    "LEFT JOIN Folders f ON f.folder_id = t.folder_id WHERE t.track_id = ?"};
                if (!stmt.isValid() || !stmt.addParam(trackId))
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not look up track {}: {}", trackId, db.getLastError()));
                }
                if (stmt.getNextResult())
                {
                    identity = fileIdentity(stmt.getText(0), stmt.getInt64(1), stmt.getText(2));
                }
                else if (stmt.hasError())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not read track {}: {}", trackId, db.getLastError()));
                }
                return DbResult::success();
            }

            /// @brief A track holding the file a record entry describes, added after `since` (milliseconds); 0 if none.
            DbResult trackForEntry(SqliteDatabase &db, const MixRecoveryEntry &entry, int64_t since, TrackId &trackId)
            {
                trackId = 0;
                SqliteStatement stmt{db,
                    "SELECT t.track_id FROM Folders f JOIN Tracks t ON t.folder_id = f.folder_id "
                    "WHERE f.root_path = ? AND t.filename = ? AND t.filesize_bytes = ? AND t.date_added > ?"};
                if (!stmt.isValid() || !stmt.addParam(normalizeForCache(entry.folderPath)) || !stmt.addParam(entry.filename) ||
                    !stmt.addParam(entry.filesizeBytes) || !stmt.addParam(since))
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not look for {} again: {}", entry.filename, db.getLastError()));
                }
                if (stmt.getNextResult())
                {
                    trackId = stmt.getInt64(0);
                }
                else if (stmt.hasError())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not look for {} again: {}", entry.filename, db.getLastError()));
                }
                return DbResult::success();
            }

            /// @brief The track a record entry describes, if it came back after the record was captured and after the
            /// entry was last restored; 0 if not.
            DbResult returnedTrackFor(SqliteDatabase &db, const MixRecoveryEntry &entry, TrackId &trackId)
            {
                const auto since = std::max(timestampToInt64(entry.capturedAt), entry.restoredAt ? timestampToInt64(*entry.restoredAt) : int64_t{0});
                return trackForEntry(db, entry, since, trackId);
            }

            /// @brief A row of a mix as the restore sees it: which file, at which stored position.
            struct LiveRow
            {
                std::string identity;
                int order{0};
            };

            /// @brief The file identities of a mix's rows, with their stored positions, gaps included.
            DbResult liveRows(SqliteDatabase &db, MixId mixId, std::vector<LiveRow> &live)
            {
                live.clear();
                std::vector<MixTrack> rows;
                if (const auto read = readMixTracksChecked(db, mixId, rows); !read.isOk())
                {
                    return read;
                }
                for (const auto &row : rows)
                {
                    std::string identity;
                    if (const auto looked = liveFileIdentity(db, row.trackId, identity); !looked.isOk())
                    {
                        return looked;
                    }
                    live.push_back(LiveRow{std::move(identity), row.orderInMix});
                }
                return DbResult::success();
            }

            /// @brief The stored position of the first row holding this file, if the mix holds it.
            std::optional<int> positionOf(const std::vector<LiveRow> &live, const std::string &identity)
            {
                const auto it = std::find_if(live.begin(),
                    live.end(),
                    [&identity](const LiveRow &row)
                    {
                        return row.identity == identity;
                    });
                return it != live.end() ? std::optional<int>{it->order} : std::nullopt;
            }
        } // namespace

        DbResult SqliteMixManager::captureRecoveryData(MixId mixId,
            MixRecoveryCapture &result,
            const std::vector<MixTrack> *renderedTracks,
            RecoveryCaptureMode mode) const
        {
            // One transaction, owning the connection: this reads, decides something from what it read,
            // and then writes based on that decision. Another thread on this connection - or another
            // process - changing the mix in between would mean the rows written are not the rows that
            // were validated.
            SqliteTransaction transaction{m_db};
            if (!transaction)
            {
                return DbResult::failure(DbResultStatus::ErrorDB,
                    "Could not begin a transaction to capture recovery data for mix " + std::to_string(mixId));
            }

            // --- the mix itself ---

            std::string mixName;
            int64_t expectedTrackCount = -1;
            Duration_t totalDuration{0};
            {
                SqliteStatement stmt{m_db};
                // total_length is read here, in the same transaction as everything else, and handed back
                // in the result. A caller looking it up afterwards would be reading a second moment.
                if (!stmt.query(
                        [&mixName, &expectedTrackCount, &totalDuration, &stmt]() -> bool
                        {
                            mixName = stmt.getText(0);
                            expectedTrackCount = stmt.getInt64(1);
                            totalDuration = Duration_t{stmt.getInt64(2)};
                            return true;
                        },
                        "SELECT name, track_count, total_length FROM Mixes WHERE mix_id=?",
                        mixId))
                {
                    const auto error{m_db.getLastError()};
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to read mix " + std::to_string(mixId) + ": " + error);
                }
            }

            if (expectedTrackCount < 0)
            {
                transaction.rollback();
                return DbResult::failure(DbResultStatus::ErrorNotFound, "No such mix: " + std::to_string(mixId));
            }

            // --- what it contains, in one query ---

            std::vector<MixRecoveryEntry> loaded;
            // Beside loaded, not inside the block below: both are read by the validation that follows it.
            bool sawOrphan = false;
            {
                SqliteStatement stmt{m_db};
                // Folders is joined here rather than asked of SqliteFolderDatabase, and that is not a
                // stylistic preference: its cache accessors take the cache mutex and then reach for the
                // database mutex, while findOrCreateFolderByPath takes them in the opposite order.
                // Calling into it while this transaction holds the database mutex would sit us on one
                // side of that inversion for the whole transaction. Joining avoids the question, and is
                // one query rather than a lookup per track.
                //
                // LEFT JOIN, plus an explicit orphan flag. The foreign key should make an orphaned
                // MixTracks row impossible, but if one exists an inner join would silently drop it and
                // the count check would then report a missing track that is actually present - a
                // misleading diagnosis for an impossible situation. Keeping the row and flagging it means
                // the refusal below can say what is really wrong.
                //
                // Either way it must not be captured: an orphan contributes to the count and to the
                // position sequence while carrying no metadata at all, so a snapshot containing one could
                // pass validation and overwrite a good record with blanks.
                if (!stmt.query(
                        [&loaded, &sawOrphan, &stmt]() -> bool
                        {
                            MixRecoveryEntry entry;
                            int col = 0;
                            sawOrphan = sawOrphan || (stmt.getInt32(col++) != 0);
                            // Into both. sourceOrderInMix is what the mix says and is kept; orderInMix
                            // is overwritten with the record position when the rows are written, but
                            // until then the export comparison below reads it as the mix position.
                            entry.orderInMix = stmt.getInt32(col);
                            entry.sourceOrderInMix = stmt.getInt32(col);
                            ++col;
                            entry.trackId = stmt.getInt64(col++);
                            entry.mixData = stmt.getText(col++);
                            entry.artistName = stmt.getText(col++);
                            entry.albumTitle = stmt.getText(col++);
                            entry.title = stmt.getText(col++);
                            entry.filename = stmt.getText(col++);
                            entry.folderPath = stmt.getText(col++);
                            entry.duration = Duration_t{stmt.getInt64(col++)};
                            entry.filesizeBytes = stmt.getInt64(col++);
                            entry.bpm = stmt.getInt64(col++);
                            loaded.emplace_back(std::move(entry));
                            return true;
                        },
                        "SELECT (t.track_id IS NULL), mt.order_in_mix, mt.track_id, mt.mix_data, "
                        "COALESCE(t.artist_name,''), COALESCE(t.album_title,''), COALESCE(t.title,''), "
                        "COALESCE(t.filename,''), COALESCE(f.actual_path, f.root_path, ''), "
                        "COALESCE(t.duration,0), COALESCE(t.filesize_bytes,0), COALESCE(t.bpm,0) "
                        "FROM MixTracks mt "
                        "LEFT JOIN Tracks t ON t.track_id = mt.track_id "
                        "LEFT JOIN Folders f ON f.folder_id = t.folder_id "
                        // rowid breaks the tie. A damaged mix can hold two rows at the same position,
                        // and SQL does not define the order of ties - harmless while this was only
                        // read, but the index within this result is now the record position and has to
                        // be the same on every run.
                        "WHERE mt.mix_id = ? ORDER BY mt.order_in_mix ASC, mt.rowid ASC",
                        mixId))
                {
                    const auto error{m_db.getLastError()};
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to read tracks of mix " + std::to_string(mixId) + ": " + error);
                }
            }

            // --- is this worth recording? ---

            const auto refuse = [&](std::string reason) -> DbResult
            {
                transaction.rollback();
                spdlog::warn("[MixRecovery] Mix {} ({}) not captured: {}", mixId, mixName, reason);
                result.captured = false;
                result.skipReason = std::move(reason);
                result.entries.clear();
                // Everything a success would have set is cleared, not just the obvious fields: a caller
                // reusing one of these across mixes would otherwise get Ok, captured == false, and a
                // duration or a partial flag left over from the last mix that did succeed - the fields
                // that still look like answers.
                result.totalDuration = Duration_t{0};
                result.incomplete = false;
                return DbResult::success();
            };

            if (loaded.empty() || expectedTrackCount == 0)
            {
                // An exported mix always has tracks, so a mix reporting none has something wrong with it.
                // Writing nothing over a previous record is the one outcome most worth refusing.
                return refuse("the mix reports no tracks");
            }

            if (sawOrphan)
            {
                // Should be unreachable while the MixTracks foreign key is enforced. If it is reached,
                // the mix references a track that no longer exists and no amount of metadata can be
                // recorded for it - so refuse rather than write blanks over whatever is there.
                return refuse("the mix references at least one track that no longer exists");
            }

            // Whether this mix is whole, decided once and used twice: to refuse, or to stamp the
            // rows as partial.
            std::string damage;
            if (static_cast<int64_t>(loaded.size()) != expectedTrackCount)
            {
                damage = std::format("expected {} tracks but found {}", expectedTrackCount, loaded.size());
            }
            for (size_t i = 0; damage.empty() && i < loaded.size(); ++i)
            {
                // A gap can only come from a row vanishing underneath the application:
                // removeTracksFromMix renumbers, so ordinary editing never leaves one. This is the
                // signature of the loss the whole feature exists to survive.
                //
                // Since the duration repair, the count above no longer catches these on its own:
                // recomputing the summary set track_count to the number of rows that survived, so a
                // damaged mix now agrees with itself about how few tracks it has. The gap is what is
                // left of the evidence.
                if (loaded[i].orderInMix != static_cast<int>(i))
                {
                    damage = std::format("track positions are not contiguous - expected {} at index {}, found {}", i, i, loaded[i].orderInMix);
                }
            }
            // The record is evidence too, and the one an edit cannot erase. The two checks above read signs a
            // loss leaves behind - a count that disagrees, a gap - and those go when the mix is edited or its
            // summary refreshed, and never appear at all when the lost track was the last one (#83). A track the
            // record lists, that the mix no longer holds and whose file is nowhere in the library, is still lost:
            // recording the mix as whole now would replace the record that still knows it, and it could never be
            // put back (#35). Nor is one whose file is back but has not been restored yet. A track the user took out
            // of the mix has a file that is still there, in a row older than the record or than its last restore.
            if (damage.empty())
            {
                std::vector<MixRecoveryEntry> previous;
                if (const auto read = getRecoveryData(mixId, previous); !read.isOk())
                {
                    transaction.rollback();
                    return read;
                }
                std::vector<std::string> held;
                for (const auto &entry : loaded)
                {
                    held.push_back(fileIdentity(entry.filename, entry.filesizeBytes, normalizeForCache(entry.folderPath)));
                }
                for (const auto &entry : previous)
                {
                    const auto identity = fileIdentity(entry.filename, entry.filesizeBytes, normalizeForCache(entry.folderPath));
                    if (std::find(held.begin(), held.end(), identity) != held.end())
                    {
                        continue;
                    }
                    TrackId anywhere{0};
                    if (const auto looked = trackForEntry(m_db, entry, std::numeric_limits<int64_t>::min(), anywhere); !looked.isOk())
                    {
                        transaction.rollback();
                        return looked;
                    }
                    if (anywhere == 0)
                    {
                        damage = std::format("the recorded track {} is not in the mix and its file is not in the library", entry.filename);
                        break;
                    }

                    // Its file is back, but the restore has not run yet - a scan cancelled after the insert. Not a
                    // removal either: the same test restoreReturnedTracks puts a track back on, so recording now would
                    // forget the entry the next scan is about to restore.
                    TrackId waiting{0};
                    if (const auto looked = returnedTrackFor(m_db, entry, waiting); !looked.isOk())
                    {
                        transaction.rollback();
                        return looked;
                    }
                    if (waiting > 0)
                    {
                        damage = std::format("the recorded track {} is back in the library but not yet back in the mix", entry.filename);
                        break;
                    }
                }
            }
            const bool intact = damage.empty();

            if (!intact && mode == RecoveryCaptureMode::IntactOnly)
            {
                return refuse(damage);
            }

            if (!intact && renderedTracks != nullptr)
            {
                // Never, whatever the mode says. An export records what it rendered; a partial
                // record beside a finished audio file would claim that file contains these tracks
                // and no others, which is the one thing it must not say.
                return refuse("a mix that is not intact cannot be recorded against a rendered export");
            }

            if (!intact)
            {
                // A partial record must never land on top of a whole one. The whole point of this
                // table is that a damaged mix cannot overwrite a good description of itself, and
                // relaxing the completeness rule must not relax that. Only a mix with no record at
                // all can be described partially.
                SqliteStatement existing{m_db, "SELECT COUNT(*) FROM MixRecovery WHERE mix_id = ?"};
                if (!existing.isValid() || !existing.addParam(mixId) || !existing.getNextResult())
                {
                    const auto error{m_db.getLastError()};
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB,
                        "Failed to check for an existing record of mix " + std::to_string(mixId) + ": " + error);
                }

                if (existing.getInt64(0) > 0)
                {
                    return refuse("the mix is not intact and already has a record, which must not be replaced by a partial one");
                }
            }

            if (renderedTracks != nullptr)
            {
                // The caller rendered something from this mix and needs the record to match it. The
                // renderer read the mix before it started; this reads it now, and minutes of rendering
                // sit in between with another instance free to edit.
                if (renderedTracks->size() != loaded.size())
                {
                    return refuse(std::format("the mix changed while it was being exported - {} track(s) when the export started, {} now",
                        renderedTracks->size(),
                        loaded.size()));
                }

                for (size_t i = 0; i < loaded.size(); ++i)
                {
                    const auto live = parseForComparison(loaded[i]);
                    if (!live.has_value())
                    {
                        // Unreadable, so there is no way to establish it matches what was rendered.
                        // Recording it would put text we cannot make sense of into the one place meant to
                        // explain a mix later.
                        return refuse(std::format("the stored settings for the track at position {} could not be read", i));
                    }

                    if (!describesSameAudio((*renderedTracks)[i], *live))
                    {
                        return refuse(std::format("the mix changed while it was being exported - track at position {} is not the one that was rendered", i));
                    }
                }
            }

            // --- replace ---

            if (!transaction.execute("DELETE FROM MixRecovery WHERE mix_id=?", mixId))
            {
                const auto error{m_db.getLastError()};
                transaction.rollback();
                return DbResult::failure(DbResultStatus::ErrorDB,
                    "Failed to clear previous recovery data for mix " + std::to_string(mixId) + ": " + error);
            }

            // One timestamp for the whole capture: these rows describe a single moment, and stamping them
            // individually would suggest they did not.
            const auto capturedAt = std::chrono::system_clock::now();
            const auto capturedAtMillis = timestampToInt64(capturedAt);

            for (size_t i = 0; i < loaded.size(); ++i)
            {
                auto &entry = loaded[i];
                entry.mixId = mixId;
                entry.mixName = mixName;
                entry.capturedAt = capturedAt;
                entry.mixTotalDuration = totalDuration;
                entry.isComplete = intact;

                // Position within the record, not the position the mix stored. For an intact mix these
                // are the same thing - the contiguity check above has established it. For a damaged mix
                // they are not, and cannot be: this is half the primary key, and MixTracks has only an
                // index on (mix_id, order_in_mix) rather than a unique constraint, so a mix that lost
                // rows may hold two at the same position. Two in this library do.
                //
                // What the mix said is kept in sourceOrderInMix rather than discarded: the jumps in that
                // sequence are the only surviving record of where the losses fell.
                entry.orderInMix = static_cast<int>(i);

                if (!transaction.execute("INSERT INTO MixRecovery (mix_id, order_in_mix, captured_at, mix_name, total_duration, track_id, "
                                         "artist_name, album_title, title, filename, folder_path, duration, filesize_bytes, bpm, mix_data, "
                                         "is_complete, source_order_in_mix) "
                                         "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                        mixId,
                        entry.orderInMix,
                        capturedAtMillis,
                        mixName,
                        static_cast<int64_t>(totalDuration.count()),
                        entry.trackId,
                        entry.artistName,
                        entry.albumTitle,
                        entry.title,
                        entry.filename,
                        entry.folderPath,
                        static_cast<int64_t>(entry.duration.count()),
                        entry.filesizeBytes,
                        entry.bpm,
                        entry.mixData,
                        static_cast<int64_t>(intact ? 1 : 0),
                        entry.sourceOrderInMix.value_or(static_cast<int>(i))))
                {
                    const auto error{m_db.getLastError()};
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to write recovery data for mix " + std::to_string(mixId) + ": " + error);
                }
            }

            if (!transaction.commit())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit recovery data for mix " + std::to_string(mixId));
            }

            spdlog::info("[MixRecovery] Captured {} track(s) for mix {} ({}).", loaded.size(), mixId, mixName);
            result.captured = true;
            result.incomplete = !intact;
            result.skipReason.clear();
            result.entries = std::move(loaded);
            result.totalDuration = totalDuration;
            return DbResult::success();
        }


        DbResult SqliteMixManager::restoreReturnedTracks(int &restored) const
        {
            restored = 0;

            std::vector<MixId> recordedMixes;
            {
                SqliteStatement stmt{m_db};
                const bool read = stmt.query(
                    [&recordedMixes, &stmt]() -> bool
                    {
                        recordedMixes.push_back(stmt.getInt64(0));
                        return true;
                    },
                    "SELECT DISTINCT mix_id FROM MixRecovery ORDER BY mix_id");
                if (!read)
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not list the recorded mixes: {}", m_db.getLastError()));
                }
            }

            for (const auto mixId : recordedMixes)
            {
                // The record, the mix and the writes all inside one transaction, so what is matched is what
                // is written against: a capture landing in between cannot change what a position means.
                SqliteTransaction transaction{m_db};
                if (!transaction)
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not begin restoring mix {}: {}", mixId, m_db.getLastError()));
                }
                const auto fail = [&transaction](DbResult result)
                {
                    transaction.rollback();
                    return result;
                };

                std::vector<MixRecoveryEntry> record;
                if (const auto read = getRecoveryData(mixId, record); !read.isOk())
                {
                    return fail(read);
                }

                std::vector<std::string> recordIdentities;
                for (const auto &entry : record)
                {
                    recordIdentities.push_back(fileIdentity(entry.filename, entry.filesizeBytes, normalizeForCache(entry.folderPath)));
                }

                std::vector<LiveRow> live;
                if (const auto read = liveRows(m_db, mixId, live); !read.isOk())
                {
                    return fail(read);
                }

                // Which entries the mix no longer holds and whose file is back. A set question: positions do
                // not come into it yet.
                std::vector<std::pair<size_t, TrackId>> returning;
                for (size_t i = 0; i < record.size(); ++i)
                {
                    if (positionOf(live, recordIdentities[i]).has_value())
                    {
                        continue; // The mix holds this file, so it did not lose it.
                    }
                    TrackId returned{0};
                    if (const auto looked = returnedTrackFor(m_db, record[i], returned); !looked.isOk())
                    {
                        return fail(looked);
                    }
                    if (returned > 0)
                    {
                        returning.emplace_back(i, returned);
                    }
                }

                if (returning.empty())
                {
                    transaction.rollback(); // Nothing written; nothing to keep.
                    continue;
                }

                // A track goes back into the slot it had when the record was captured, if that is free and still
                // between its neighbours - which, in a mix nobody has edited since the loss, it is: the gap is where it
                // was. Otherwise right after the nearest earlier entry the mix holds, shifting the rows only if that
                // position is taken. The positions are made contiguous afterwards.
                const auto restoredAt = timestampToInt64(std::chrono::system_clock::now());
                int restoredHere = 0;
                for (const auto &[index, trackId] : returning)
                {
                    std::optional<int> before;
                    for (size_t j = index; !before && j-- > 0;)
                    {
                        before = positionOf(live, recordIdentities[j]);
                    }
                    std::optional<int> after;
                    for (size_t j = index + 1; !after && j < record.size(); ++j)
                    {
                        after = positionOf(live, recordIdentities[j]);
                    }
                    const auto occupied = [&live](int position)
                    {
                        return std::any_of(live.begin(),
                            live.end(),
                            [position](const LiveRow &row)
                            {
                                return row.order == position;
                            });
                    };

                    const auto slot = record[index].sourceOrderInMix;
                    int position = before ? *before + 1 : 0;
                    if (slot && *slot >= 0 && !occupied(*slot) && (!before || *before < *slot) && (!after || *slot < *after))
                    {
                        position = *slot;
                    }

                    const bool shift = occupied(position);
                    // The row and the mark in one transaction, so a restore is never made without being remembered.
                    if ((shift && !transaction.execute("UPDATE MixTracks SET order_in_mix = order_in_mix + 1 WHERE mix_id = ? AND order_in_mix >= ?",
                                      mixId,
                                      position)) ||
                        !transaction.execute("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (?, ?, ?, ?)",
                            mixId,
                            trackId,
                            position,
                            record[index].mixData) ||
                        !transaction.execute("UPDATE MixRecovery SET restored_at = ? WHERE mix_id = ? AND order_in_mix = ?",
                            restoredAt,
                            mixId,
                            record[index].orderInMix))
                    {
                        return fail(DbResult::failure(
                            DbResultStatus::ErrorDB, std::format("could not put track {} back into mix {}: {}", trackId, mixId, m_db.getLastError())));
                    }
                    if (shift)
                    {
                        for (auto &row : live)
                        {
                            row.order += row.order >= position ? 1 : 0;
                        }
                    }
                    live.push_back(LiveRow{recordIdentities[index], position});
                    ++restoredHere;
                    spdlog::info("[MixRecovery] {} is back as track {}; restored it to mix {} at position {}.", record[index].filename, trackId, mixId, position);
                }

                // Positions 0, 1, 2 ... in the order the mix now has, and its summary refreshed. A mix that still lacks
                // a recorded track is told apart by captureRecoveryData from the record itself, not from gaps or a
                // stale count, so nothing here has to be kept wrong on its behalf. One statement, so it cannot stop part
                // way.
                if (!transaction.execute("UPDATE MixTracks SET order_in_mix = ranked.n FROM "
                                         "(SELECT rowid AS rid, ROW_NUMBER() OVER (ORDER BY order_in_mix, rowid) - 1 AS n FROM MixTracks WHERE mix_id = ?) "
                                         "AS ranked WHERE MixTracks.rowid = ranked.rid",
                        mixId))
                {
                    return fail(DbResult::failure(DbResultStatus::ErrorDB, std::format("could not renumber mix {}: {}", mixId, m_db.getLastError())));
                }
                if (const auto summary = refreshMixSummary(m_db, transaction, mixId); !summary.isOk())
                {
                    return fail(summary);
                }

                if (!transaction.commit())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not commit the restore of mix {}: {}", mixId, m_db.getLastError()));
                }
                recordMixChange(mixId);
                restored += restoredHere;
            }

            return DbResult::success();
        }

        DbResult SqliteMixManager::getRecoveryData(MixId mixId, std::vector<MixRecoveryEntry> &entries) const
        {
            // Filled locally and handed over only once the query has completed. query() returns false on
            // a prepare, bind or step failure, and a step failure can land part way through - so
            // assigning as we go would leave the caller holding a truncated snapshot that looks complete.
            std::vector<MixRecoveryEntry> loaded;
            SqliteStatement stmt{m_db};
            const bool queryOk = stmt.query(
                [&loaded, &stmt]() -> bool
                {
                    MixRecoveryEntry entry;
                    int col = 0;
                    entry.mixId = stmt.getInt64(col++);
                    entry.orderInMix = stmt.getInt32(col++);
                    entry.capturedAt = timestampFromInt64(stmt.getInt64(col++));
                    entry.mixName = stmt.getText(col++);
                    // Read as nullable, not COALESCEd to zero: a row from before this column existed
                    // has no answer, and zero would be an answer.
                    if (!stmt.isNull(col))
                    {
                        entry.mixTotalDuration = Duration_t{stmt.getInt64(col)};
                    }
                    ++col;
                    entry.trackId = stmt.getInt64(col++);
                    entry.artistName = stmt.getText(col++);
                    entry.albumTitle = stmt.getText(col++);
                    entry.title = stmt.getText(col++);
                    entry.filename = stmt.getText(col++);
                    entry.folderPath = stmt.getText(col++);
                    entry.duration = Duration_t{stmt.getInt64(col++)};
                    entry.filesizeBytes = stmt.getInt64(col++);
                    entry.bpm = stmt.getInt64(col++);
                    entry.mixData = stmt.getText(col++);
                    entry.isComplete = stmt.getInt64(col++) != 0;
                    // Nullable in the schema, though the v30 migration left no row without a value. Read
                    // as optional rather than coalesced, because a zero would read as "this was the
                    // first track" - a claim, not an absence.
                    if (!stmt.isNull(col))
                    {
                        entry.sourceOrderInMix = stmt.getInt32(col);
                    }
                    ++col;
                    if (!stmt.isNull(col))
                    {
                        entry.restoredAt = timestampFromInt64(stmt.getInt64(col));
                    }
                    ++col;
                    loaded.emplace_back(std::move(entry));
                    return true;
                },
                // Columns listed rather than SELECT *, because this reads positionally and a later
                // migration that adds a column would otherwise silently shift every field along by one.
                "SELECT mix_id, order_in_mix, captured_at, mix_name, total_duration, track_id, artist_name, "
                "album_title, title, filename, folder_path, duration, filesize_bytes, bpm, mix_data, is_complete, "
                "source_order_in_mix, restored_at "
                "FROM MixRecovery WHERE mix_id=? ORDER BY order_in_mix ASC",
                mixId);

            if (!queryOk)
            {
                // Deliberately not "no snapshot": the caller must be able to tell a mix that was never
                // captured from one we simply could not read.
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to read recovery data for mix " + std::to_string(mixId) + ": " + m_db.getLastError());
            }

            // No undo bookkeeping here, unlike getMixTracks below: this is a record of the past, not a
            // state anyone can edit or would want restored by an undo.
            entries = std::move(loaded);
            return DbResult::success();
        }

        DbResult SqliteMixManager::readMixTracks(MixId mixId, std::vector<MixTrack> &tracksOut) const
        {
            std::vector<MixTrack> mixTracks;
            if (const auto read = database::readMixTracksChecked(m_db, mixId, mixTracks); !read.isOk())
            {
                return read;
            }

            // The first sight of a mix becomes its undo baseline. Only ever from a complete read: a
            // prefix recorded here would be the state an undo restores the mix to.
            if (!theUndoManager.isMixKnown(mixId) && !mixTracks.empty())
            {
                ExtendedMixInfo extMixInfo;
                extMixInfo.mixInfo = getMix(mixId);
                extMixInfo.tracks = mixTracks;
                theUndoManager.recordMixChange(std::move(extMixInfo));
            }

            tracksOut = std::move(mixTracks);
            return DbResult::success();
        }

        std::vector<MixTrack> SqliteMixManager::getMixTracks(MixId mixId) const
        {
            std::vector<MixTrack> mixTracks;
            if (const auto read = readMixTracks(mixId, mixTracks); !read.isOk())
            {
                // Empty, never a prefix. Callers of this signature have nowhere to put a reason, and
                // an empty mix is at least obviously wrong to anyone looking at it - where a mix
                // missing its last forty tracks is not, until it has been saved that way.
                spdlog::error("Could not read the rows of mix {}: {}", mixId, read.errorMessage);
                return {};
            }
            return mixTracks;
        }

        int SqliteMixManager::getTrackCountForMix(MixId mixId) const
        {
            int count = 0;
            SqliteStatement stmt{m_db};
            stmt.query(
                [&count, &stmt]() -> bool
                {
                    count = stmt.getInt32(0);
                    return true;
                },
                "SELECT COUNT(*) FROM MixTracks WHERE mix_id=?",
                mixId);
            return count;
        }

        bool SqliteMixManager::removeTracksFromMix(MixId mixId, const std::vector<TrackId> &trackIds) const
        {
            return removeRowsFromMix(mixId,
                [mixId, &trackIds](const std::vector<MixTrack> &oldTracks, std::vector<int> &deletedOrders)
                {
                    // Resolve concrete row instances (order_in_mix) from the pre-delete snapshot.
                    // This is critical when the same track_id appears multiple times in one mix.
                    std::unordered_map<TrackId, int> requestedCounts;
                    for (const auto trackId : trackIds)
                    {
                        requestedCounts[trackId]++;
                    }
                    for (const auto &track : oldTracks)
                    {
                        auto it = requestedCounts.find(track.trackId);
                        if (it != requestedCounts.end() && it->second > 0)
                        {
                            deletedOrders.push_back(track.orderInMix);
                            --it->second;
                        }
                    }

                    // All of it or nothing, as the interface promises. A request for an occurrence the mix does
                    // not hold - [A, A] when one A is left - used to remove what it could and report success (#108).
                    for (const auto &[trackId, missing] : requestedCounts)
                    {
                        if (missing > 0)
                        {
                            spdlog::error("Not removing from mix {}: {} requested occurrence(s) of track {} are not in it", mixId, missing, trackId);
                            return false;
                        }
                    }
                    return true;
                });
        }

        bool SqliteMixManager::removeTracksFromMixAtOrders(MixId mixId, const std::vector<MixTrack> &expectedRows) const
        {
            return removeRowsFromMix(mixId,
                [mixId, &expectedRows](const std::vector<MixTrack> &oldTracks, std::vector<int> &deletedOrders)
                {
                    // Each position once, each one the mix holds, and each still holding the row the caller saw:
                    // same track, same stored settings (compared as stored, as JSON). A mix changed in another
                    // window since then is refused rather than losing whatever row now sits there.
                    std::unordered_set<int> requested;
                    for (const auto &expected : expectedRows)
                    {
                        const auto order = expected.orderInMix;
                        if (!requested.insert(order).second)
                        {
                            spdlog::error("Not removing from mix {}: position {} was given twice", mixId, order);
                            return false;
                        }
                        const auto current = std::ranges::find_if(oldTracks,
                            [order](const MixTrack &track)
                            {
                                return track.orderInMix == order;
                            });
                        if (current == oldTracks.end())
                        {
                            spdlog::error("Not removing from mix {}: it has no row at position {}", mixId, order);
                            return false;
                        }
                        if (current->trackId != expected.trackId || json(*current).dump() != json(expected).dump())
                        {
                            spdlog::error("Not removing from mix {}: the row at position {} has changed since it was selected", mixId, order);
                            return false;
                        }
                        deletedOrders.push_back(order);
                    }
                    return true;
                });
        }

        bool SqliteMixManager::removeRowsFromMix(MixId mixId, const std::function<bool(const std::vector<MixTrack> &, std::vector<int> &)> &resolve) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                // Read before anything is touched, and a failure stops the operation. Continuing
                // with an empty "before" would skip the transition recalculation and commit anyway.
                std::vector<MixTrack> oldTracks;
                std::vector<int64_t> oldRowIds;
                if (const auto read = loadMixTracksForMix(m_db, mixId, oldTracks, oldRowIds); !read.isOk())
                {
                    spdlog::error("Refusing to change mix {}: {}", mixId, read.errorMessage);
                    return transaction.rollback();
                }

                std::vector<int> deletedOrders;
                if (!resolve(oldTracks, deletedOrders))
                {
                    return transaction.rollback();
                }

                // Sort the orders so we can calculate the shift correctly
                std::sort(deletedOrders.begin(), deletedOrders.end());

                // Delete each concrete row by order_in_mix to avoid deleting all duplicates - and exactly
                // one row each time: a damaged mix can hold two rows at one position, and a single
                // requested occurrence then took the other one with it (#106). Such a position is
                // refused, as everywhere else that edits a mix by position.
                SqliteStatement stmt{m_db, "DELETE FROM MixTracks WHERE mix_id = ? AND order_in_mix = ?"};
                for (const auto deletedOrder : deletedOrders)
                {
                    stmt.addParam(mixId);
                    stmt.addParam(deletedOrder);
                    if (!stmt.execute())
                    {
                        return transaction.rollback();
                    }
                    if (const auto removed = m_db.getChangesCount(); removed != 1)
                    {
                        spdlog::error("Not removing from mix {}: {} rows at position {}, not exactly one", mixId, removed, deletedOrder);
                        return transaction.rollback();
                    }
                    stmt.reset();
                }
                
                // Re-enumerate remaining tracks
                // For each deleted position, shift down all tracks above it
                for (size_t i = 0; i < deletedOrders.size(); ++i)
                {
                    const int adjustedOrder = deletedOrders[i] - static_cast<int>(i); // Account for previous shifts
                    SqliteStatement updateStmt{m_db, "UPDATE MixTracks SET order_in_mix = order_in_mix - 1 WHERE mix_id = ? AND order_in_mix > ?"};
                    updateStmt.addParam(mixId);
                    updateStmt.addParam(adjustedOrder);
                    if (!updateStmt.execute())
                    {
                        spdlog::error("Failed to re-enumerate orderInMix after batch track deletion");
                        return transaction.rollback();
                    }
                }
                
                if (!deletedOrders.empty())
                {
                    spdlog::info("Re-enumerated orderInMix after deleting {} tracks", deletedOrders.size());
                }

                if (!recalculateNewAdjacenciesAfterTrackRemoval(m_db, mixId, oldTracks, oldRowIds))
                {
                    spdlog::error("Failed to recalculate transitions after batch track deletion");
                    return transaction.rollback();
                }
                
                // Derived from the rows that are about to be committed, inside this transaction.
                // Without it the stored length describes the mix as it was before this change, and
                // reopening the mix reinstates that number over whatever the UI had recalculated.
                if (!refreshMixSummary(m_db, transaction, mixId).isOk())
                {
                    return transaction.rollback();
                }

                if (transaction.commit())
                {
                    recordMixChange(mixId);
                    return true;
                }
                transaction.rollback();
            }
            return false;
        }

        DbResult SqliteMixManager::recomputeMixDuration(MixId mixId, MixDurationCheck &result) const
        {
            result = MixDurationCheck{};

            // One transaction covering the reads as well as the write. The comparison that decides
            // whether to write is only meaningful if nothing can change the mix between making it and
            // acting on it - and another instance of the application may be editing this very mix.
            // Both reported figures are read inside it too, so the before and after in a report
            // describe one moment rather than three.
            SqliteTransaction transaction{m_db};
            if (!transaction)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not begin a transaction for mix {}", mixId));
            }

            {
                SqliteStatement stmt{m_db, "SELECT track_count, total_length FROM Mixes WHERE mix_id = ?;"};
                if (!stmt.isValid() || !stmt.addParam(mixId))
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not read mix {}", mixId));
                }
                if (!stmt.getNextResult())
                {
                    return DbResult::failure(stmt.hasError() ? DbResultStatus::ErrorDB : DbResultStatus::ErrorNotFound,
                        std::format("mix {} could not be read", mixId));
                }
                result.previous.trackCount = stmt.getInt64(0);
                result.previous.totalLength = durationFromInt64(stmt.getInt64(1));
            }

            MixSummary computed;
            if (const auto walked = computeMixSummary(m_db, mixId, computed); !walked.isOk())
            {
                // Forwarded rather than replaced by getLastError(): a malformed mix_data is a JSON
                // parse failure, which SQLite has never heard of and would report as an empty string -
                // in the one file that is the audit record of this run.
                return walked;
            }
            result.current = result.previous;

            if (computed.trackCount == 0)
            {
                // Nothing to walk. Left exactly as it is rather than forced to zero: a mix with no
                // rows is already damaged, and its stored length is the last description of what it
                // held.
                return DbResult::success();
            }

            if (computed.totalLength == result.previous.totalLength && computed.trackCount == result.previous.trackCount)
            {
                return DbResult::success();
            }

            if (!transaction.execute("UPDATE Mixes SET track_count = ?, total_length = ? WHERE mix_id = ?;",
                    computed.trackCount,
                    durationToInt64(computed.totalLength),
                    mixId))
            {
                return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not update mix {}: {}", mixId, m_db.getLastError()));
            }

            if (!transaction.commit())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, std::format("could not commit the update of mix {}", mixId));
            }

            result.current = computed;
            result.changed = true;
            return DbResult::success();
        }

        bool SqliteMixManager::removeTrackFromMix(MixId mixId, TrackId trackId) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                // Read before anything is touched, and a failure stops the operation. Continuing
                // with an empty "before" would skip the transition recalculation and commit anyway.
                std::vector<MixTrack> oldTracks;
                std::vector<int64_t> oldRowIds;
                if (const auto read = loadMixTracksForMix(m_db, mixId, oldTracks, oldRowIds); !read.isOk())
                {
                    spdlog::error("Refusing to change mix {}: {}", mixId, read.errorMessage);
                    return transaction.rollback();
                }

                // Pick one concrete instance (lowest order) when duplicates exist.
                SqliteStatement getOrderStmt{m_db, "SELECT order_in_mix FROM MixTracks WHERE mix_id = ? AND track_id = ? ORDER BY order_in_mix LIMIT 1"};
                getOrderStmt.addParam(mixId);
                getOrderStmt.addParam(trackId);
                
                int deletedTrackOrder = -1;
                if (getOrderStmt.getNextResult())
                {
                    deletedTrackOrder = getOrderStmt.getInt32(0);
                }
                
                if (deletedTrackOrder < 0)
                {
                    spdlog::warn("Track {} not found in mix {}, nothing to delete", trackId, mixId);
                    return transaction.rollback();
                }

                // Delete exactly one row instance, or nothing: a position two rows share is refused (#106).
                SqliteStatement stmt{m_db, "DELETE FROM MixTracks WHERE mix_id = ? AND order_in_mix = ?"};
                stmt.addParam(mixId);
                stmt.addParam(deletedTrackOrder);
                if (!stmt.execute())
                {
                    return transaction.rollback();
                }
                if (const auto removed = m_db.getChangesCount(); removed != 1)
                {
                    spdlog::error("Not removing from mix {}: {} rows at position {}, not exactly one", mixId, removed, deletedTrackOrder);
                    return transaction.rollback();
                }

                // Re-enumerate orderInMix for all tracks after the deleted one
                if (deletedTrackOrder >= 0)
                {
                    SqliteStatement updateStmt{m_db, "UPDATE MixTracks SET order_in_mix = order_in_mix - 1 WHERE mix_id = ? AND order_in_mix > ?"};
                    updateStmt.addParam(mixId);
                    updateStmt.addParam(deletedTrackOrder);
                    if (!updateStmt.execute())
                    {
                        spdlog::error("Failed to re-enumerate orderInMix after track deletion");
                        return transaction.rollback();
                    }
                    spdlog::info("Re-enumerated orderInMix for tracks after position {}", deletedTrackOrder);
                }

                if (!recalculateNewAdjacenciesAfterTrackRemoval(m_db, mixId, oldTracks, oldRowIds))
                {
                    spdlog::error("Failed to recalculate transitions after track deletion");
                    return transaction.rollback();
                }
                
                // Derived from the rows that are about to be committed, inside this transaction.
                // Without it the stored length describes the mix as it was before this change, and
                // reopening the mix reinstates that number over whatever the UI had recalculated.
                if (!refreshMixSummary(m_db, transaction, mixId).isOk())
                {
                    return transaction.rollback();
                }

                if (transaction.commit())
                {
                    recordMixChange(mixId);
                    return true;
                }
                transaction.rollback();
            }
            return false;
        }

        bool SqliteMixManager::removeTrackFromMixAtOrder(MixId mixId, int orderInMix) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                // Read before anything is touched, and a failure stops the operation. Continuing
                // with an empty "before" would skip the transition recalculation and commit anyway.
                std::vector<MixTrack> oldTracks;
                std::vector<int64_t> oldRowIds;
                if (const auto read = loadMixTracksForMix(m_db, mixId, oldTracks, oldRowIds); !read.isOk())
                {
                    spdlog::error("Refusing to change mix {}: {}", mixId, read.errorMessage);
                    return transaction.rollback();
                }

                const auto trackIt = std::find_if(
                    oldTracks.begin(),
                    oldTracks.end(),
                    [orderInMix](const MixTrack &track)
                    {
                        return track.orderInMix == orderInMix;
                    });

                if (trackIt == oldTracks.end())
                {
                    spdlog::warn("Track order {} not found in mix {}, nothing to delete", orderInMix, mixId);
                    return transaction.rollback();
                }

                SqliteStatement stmt{m_db, "DELETE FROM MixTracks WHERE mix_id = ? AND order_in_mix = ?"};
                stmt.addParam(mixId);
                stmt.addParam(orderInMix);
                if (!stmt.execute())
                {
                    return transaction.rollback();
                }
                // One occurrence, not every row at the position. A damaged mix can hold two rows at one
                // position, and this removed them all for one click (#105); it is refused instead, as
                // updateMixTrack and reorderTrackInMix refuse such a position.
                if (const auto removed = m_db.getChangesCount(); removed != 1)
                {
                    spdlog::error("Not removing from mix {}: {} rows at position {}, not exactly one", mixId, removed, orderInMix);
                    return transaction.rollback();
                }

                SqliteStatement updateStmt{m_db, "UPDATE MixTracks SET order_in_mix = order_in_mix - 1 WHERE mix_id = ? AND order_in_mix > ?"};
                updateStmt.addParam(mixId);
                updateStmt.addParam(orderInMix);
                if (!updateStmt.execute())
                {
                    spdlog::error("Failed to re-enumerate orderInMix after track deletion");
                    return transaction.rollback();
                }

                if (!recalculateNewAdjacenciesAfterTrackRemoval(m_db, mixId, oldTracks, oldRowIds))
                {
                    spdlog::error("Failed to recalculate transitions after track deletion");
                    return transaction.rollback();
                }

                // Derived from the rows that are about to be committed, inside this transaction.
                // Without it the stored length describes the mix as it was before this change, and
                // reopening the mix reinstates that number over whatever the UI had recalculated.
                if (!refreshMixSummary(m_db, transaction, mixId).isOk())
                {
                    return transaction.rollback();
                }

                if (transaction.commit())
                {
                    recordMixChange(mixId);
                    return true;
                }
                transaction.rollback();
            }
            return false;
        }

        bool SqliteMixManager::reorderTrackInMix(MixId mixId, int currentOrderInMix, int newOrderInMix) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                // If the position hasn't changed, nothing to do
                if (currentOrderInMix == newOrderInMix)
                {
                    return true;
                }

                // Bounded by the highest position the mix holds, not by how many rows it has. A mix that lost a
                // track to a library deletion keeps a gap where it was - the foreign key deletes the row and
                // renumbers nothing, and captureRecoveryData reads that gap as the evidence of the loss - so
                // its positions can run past its row count (#82). The shifts below work on position values and
                // keep such a gap; only the bound assumed there was none.
                SqliteStatement maxStmt{m_db, "SELECT MAX(order_in_mix) FROM MixTracks WHERE mix_id = ?"};
                if (!maxStmt.isValid() || !maxStmt.addParam(mixId) || !maxStmt.getNextResult() || maxStmt.isNull(0))
                {
                    spdlog::error("Could not read the positions of mix {}: {}", mixId, m_db.getLastError());
                    return transaction.rollback();
                }
                const int highestOrder = maxStmt.getInt32(0);

                if (currentOrderInMix < 0 || currentOrderInMix > highestOrder)
                {
                    spdlog::error("Invalid currentOrderInMix {} for mix {} whose highest position is {}", currentOrderInMix, mixId, highestOrder);
                    return false;
                }

                if (newOrderInMix < 0 || newOrderInMix > highestOrder)
                {
                    spdlog::error("Invalid newOrderInMix {} for mix {} whose highest position is {}", newOrderInMix, mixId, highestOrder);
                    return false;
                }

                // Step 0: Identify the row being moved before shifting its neighbours, since the shift
                // creates an order_in_mix collision. By rowid, not track_id: a mix may hold the same track
                // more than once, and setting the new position by track_id gave every occurrence of the
                // moved track that position (#104). Exactly one row must be there; a damaged mix with two
                // rows at one position is refused rather than moving an arbitrary one. Two rows are enough to
                // know that, so the read stops there.
                SqliteStatement selectStmt{m_db, "SELECT rowid FROM MixTracks WHERE mix_id = ? AND order_in_mix = ? LIMIT 2"};
                selectStmt.addParam(mixId);
                selectStmt.addParam(currentOrderInMix);
                int64_t movedRowId = -1;
                int rowsAtPosition = 0;
                while (selectStmt.getNextResult())
                {
                    movedRowId = selectStmt.getInt64(0);
                    ++rowsAtPosition;
                }
                if (selectStmt.hasError() || rowsAtPosition != 1)
                {
                    spdlog::error("Not reordering mix {}: {} rows at position {}, not exactly one", mixId, rowsAtPosition, currentOrderInMix);
                    return transaction.rollback();
                }

                // Step 1: Shift neighbors to open a gap.
                // If moving UP (newOrderInMix < currentOrder):
                //    - INCREMENT order_in_mix for all tracks in range [newOrderInMix, currentOrder)
                // If moving DOWN (newOrderInMix > currentOrder):
                //    - DECREMENT order_in_mix for all tracks in range (currentOrder, newOrderInMix]
                if (newOrderInMix < currentOrderInMix)
                {
                    // Moving UP - shift tracks down
                    SqliteStatement updateStmt{m_db,
                        "UPDATE MixTracks SET order_in_mix = order_in_mix + 1 "
                        "WHERE mix_id = ? AND order_in_mix >= ? AND order_in_mix < ?"};
                    updateStmt.addParam(mixId);
                    updateStmt.addParam(newOrderInMix);
                    updateStmt.addParam(currentOrderInMix);
                    if (!updateStmt.execute())
                    {
                        spdlog::error("Failed to shift tracks for reorder (moving up)");
                        return transaction.rollback();
                    }
                }
                else // newOrderInMix > currentOrder
                {
                    // Moving DOWN - shift tracks up
                    SqliteStatement updateStmt{m_db,
                        "UPDATE MixTracks SET order_in_mix = order_in_mix - 1 "
                        "WHERE mix_id = ? AND order_in_mix > ? AND order_in_mix <= ?"};
                    updateStmt.addParam(mixId);
                    updateStmt.addParam(currentOrderInMix);
                    updateStmt.addParam(newOrderInMix);
                    if (!updateStmt.execute())
                    {
                        spdlog::error("Failed to shift tracks for reorder (moving down)");
                        return transaction.rollback();
                    }
                }

                // Step 2: Set the moved row's new position by its rowid (order_in_mix is ambiguous after
                // the shift, and track_id is ambiguous in a mix that repeats a track).
                SqliteStatement setOrderStmt{m_db, "UPDATE MixTracks SET order_in_mix = ? WHERE rowid = ?"};
                setOrderStmt.addParam(newOrderInMix);
                setOrderStmt.addParam(movedRowId);
                if (!setOrderStmt.execute())
                {
                    spdlog::error("Failed to set new order_in_mix for mix {} row {}", mixId, movedRowId);
                    return transaction.rollback();
                }

                spdlog::info("Reordered mix {} row from position {} to {}", mixId, currentOrderInMix, newOrderInMix);

                // Derived from the rows that are about to be committed, inside this transaction.
                // Without it the stored length describes the mix as it was before this change, and
                // reopening the mix reinstates that number over whatever the UI had recalculated.
                if (!refreshMixSummary(m_db, transaction, mixId).isOk())
                {
                    return transaction.rollback();
                }

                if (transaction.commit())
                {
                    recordMixChange(mixId);
                    return true;
                }
                transaction.rollback();
            }
            return false;
        }

        bool SqliteMixManager::createOrUpdateMix(MixInfo &mixInfo, std::vector<MixTrack> &tracks) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                mixInfo.timestamp = std::chrono::system_clock::now();
                mixInfo.numberOfTracks = static_cast<int64_t>(tracks.size());

                // The length is not taken from the caller. It is derived below, once the rows are in,
                // by the same refreshMixSummary every other mutation uses.
                //
                // Only two of the eight callers ever computed it. The rest passed the mix's previous
                // total along unchanged, so appending tracks to a mix stored the old length rather
                // than the new one, over and over: one five-hour mix in this library had accumulated
                // a stored length of sixty-six hours. The assertion that used to stand here checked
                // only that the number was non-zero, which every one of those wrong values was.

                // if mixId is not 0, the mix already exists, so we update it - by first removing all existing data
                if (mixInfo.mixId)
                {
                    if (!transaction.execute("DELETE FROM MixTracks WHERE mix_id = ?;", mixInfo.mixId) ||
                        !transaction.execute("UPDATE Mixes SET name=?, timestamp=?, track_count=?, total_length=? WHERE mix_id=?",
                            mixInfo.name,
                            timestampToInt64(mixInfo.timestamp),
                            mixInfo.numberOfTracks,
                            durationToInt64(mixInfo.totalDuration),
                            mixInfo.mixId))
                    {
                        return transaction.rollback();
                    }
                }
                else if (mixInfo.source_ws_id)
                {
                    if (!transaction.execute("INSERT INTO Mixes (name, timestamp, track_count, total_length, source_ws_id) VALUES (?, ?, ?, ?, ?)",
                            mixInfo.name,
                            timestampToInt64(mixInfo.timestamp),
                            mixInfo.numberOfTracks,
                            durationToInt64(mixInfo.totalDuration),
                            mixInfo.source_ws_id))
                    {
                        return transaction.rollback();
                    }
                    mixInfo.mixId = m_db.getLastInsertRowId(); // Get the new mix ID
                }
                else 
                {
                    if (!transaction.execute("INSERT INTO Mixes (name, timestamp, track_count, total_length, source_ws_id) VALUES (?, ?, ?, ?, NULL)",
                            mixInfo.name,
                            timestampToInt64(mixInfo.timestamp),
                            mixInfo.numberOfTracks,
                            durationToInt64(mixInfo.totalDuration)))                            
                    {
                        return transaction.rollback();
                    }
                    mixInfo.mixId = m_db.getLastInsertRowId(); // Get the new mix ID
                }
                assert(mixInfo.mixId != 0 && "Mix ID should be set after insert/update");

                for (auto &track : tracks)
                {
                    track.mixId = mixInfo.mixId;
                    SqliteStatement stmt_insert{m_db,
                        "INSERT INTO MixTracks (mix_id,track_id,order_in_mix,mix_data) "
                        "VALUES (?,?,?,?)"};
                    bindMixTrackToStatement(stmt_insert, track);
                    if (!stmt_insert.execute())
                    {
                        return transaction.rollback();
                    }
                }

                // After the rows, never before: the summary describes what was actually written.
                // The figures come back from the same call that stored them - reading them again
                // afterwards would be a second chance to fail, and a failure there would leave
                // mixInfo holding the caller's wrong number while the database held the right one.
                MixSummary summary;
                if (!refreshMixSummary(m_db, transaction, mixInfo.mixId, &summary).isOk())
                {
                    return transaction.rollback();
                }

                // Handed back because callers display these straight afterwards, and would otherwise
                // show the value they passed in - which is the number that was wrong.
                mixInfo.totalDuration = summary.totalLength;
                mixInfo.numberOfTracks = summary.trackCount;

                if (transaction.commit())
                {
                    recordMixChange(mixInfo.mixId);
                    return true;
                }
                transaction.rollback();
            }
            return false;
        }

        bool SqliteMixManager::removeMix(MixId mixId) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                if (transaction.execute("DELETE FROM MixTracks WHERE mix_id = ?;", mixId))
                {
                    if (transaction.execute("DELETE FROM Mixes WHERE mix_id = ?;", mixId))
                    {
                        return transaction.commit();
                    }
                }
            }
            return false;
        }

        bool SqliteMixManager::removeMixes(const std::vector<MixId> &mixIds) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                for (const auto mixId : mixIds)
                {
                    if (!transaction.execute("DELETE FROM MixTracks WHERE mix_id = ?;", mixId))
                    {
                        return transaction.rollback();
                    }
                    if (!transaction.execute("DELETE FROM Mixes WHERE mix_id = ?;", mixId))
                    {
                        return transaction.rollback();
                    }
                }
                return transaction.commit();
            }
            return false;
        }

        bool SqliteMixManager::finalizeMix(MixId mixId) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                if (!finalizeMixForExportTransaction(m_db, transaction, mixId))
                {
                    return transaction.rollback();
                }

                return transaction.commit();
            }
            return false;
        }
        
        bool SqliteMixManager::clearMixWorkingSetId(MixId mixId) const
        {
            SqliteStatement stmt{m_db, "UPDATE Mixes SET source_ws_id = NULL WHERE mix_id = ?;"};
            stmt.addParam(mixId);
            
            if (!stmt.execute())
            {
                spdlog::error("Failed to clear working_set_id for mix {}", mixId);
                return false;
            }
            spdlog::info("Successfully cleared working_set_id for mix {}", mixId);
            return true;
        }

        bool SqliteMixManager::updateMixTrack(MixId mixId, const MixTrack& updatedTrack) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                // Serialize the entire MixTrack data to JSON
                json mixDataJson = updatedTrack; // This uses the to_json serializer from MixInfo.h

                // The row is the occurrence: its position, not its track. A mix may hold the same track
                // more than once, and selecting by track_id wrote this occurrence's gain, cue points,
                // attach point and envelope over every other occurrence of that track (#103). The
                // track_id stays in the condition as a check that the position still holds this track;
                // a position that has moved since the caller read it updates nothing and fails.
                SqliteStatement stmt{m_db, "UPDATE MixTracks SET mix_data = ? WHERE mix_id = ? AND order_in_mix = ? AND track_id = ?;"};

                stmt.addParam(mixDataJson.dump());
                stmt.addParam(mixId);
                stmt.addParam(updatedTrack.orderInMix);
                stmt.addParam(updatedTrack.trackId);

                if (!stmt.execute())
                {
                    spdlog::error("Failed to update MixTrack for mix {} track {}", mixId, updatedTrack.trackId);
                    return transaction.rollback();
                }
                if (const auto changed = m_db.getChangesCount(); changed != 1)
                {
                    spdlog::error("Not updating mix {}: {} rows hold track {} at position {}, not exactly one",
                        mixId,
                        changed,
                        updatedTrack.trackId,
                        updatedTrack.orderInMix);
                    return transaction.rollback();
                }
                spdlog::info("Successfully updated MixTrack for mix {} track {}", mixId, updatedTrack.trackId);
                // Derived from the rows that are about to be committed, inside this transaction.
                // Without it the stored length describes the mix as it was before this change, and
                // reopening the mix reinstates that number over whatever the UI had recalculated.
                if (!refreshMixSummary(m_db, transaction, mixId).isOk())
                {
                    return transaction.rollback();
                }

                if (transaction.commit())
                {
                    recordMixChange(mixId);
                    return true;
                }
                transaction.rollback();
            }
            return false;
        }
        
        bool SqliteMixManager::setMixStatus(MixId mixId, std::string_view status) const
        {
            SqliteStatement stmt{m_db, "UPDATE Mixes SET status = ? WHERE mix_id = ?;"};
            stmt.addParam(std::string(status));
            stmt.addParam(mixId);
            
            if (!stmt.execute())
            {
                spdlog::error("Failed to set status '{}' for mix {}", status, mixId);
                return false;
            }
            
            spdlog::info("Successfully set status '{}' for mix {}", status, mixId);
            return true;
        }

        bool SqliteMixManager::createAndSaveAutoMix(const std::vector<TrackInfo> &trackInfos,
            /*in/out*/ MixInfo &mixInfo,
            /*out*/ std::vector<MixTrack> &resultingTracks,
            WorkingSetId source_ws_id,
            const Duration_t defaultCrossfadeDuration) const
        {
            using namespace background_tasks;

            assert(resultingTracks.empty() && "resultingTracks should be empty before creating a new mix");
            assert(!trackInfos.empty() && "trackInfos should not be empty when creating a new mix");

            mixInfo.numberOfTracks = static_cast<int64_t>(trackInfos.size());
            mixInfo.source_ws_id = source_ws_id;

            spdlog::info("Creating smart automix with {} tracks, default crossfade: {}",
                        trackInfos.size(), durationToString(defaultCrossfadeDuration));

            // --- Phase 1: Retrieve cached energy data for all tracks ---
            // Energy analysis should have been done by EnergyAnalysisTask before this call.
            // If any track is missing data, we'll use fallback transitions for that pair.
            std::vector<EnergyAnalysisResult> energyData;
            energyData.reserve(trackInfos.size());

            const bool useSmartAutomix = config::theSettings.mixEditingSettings.useSmartAutomix.get();
            if (!useSmartAutomix)
            {
                spdlog::info("Smart automix disabled: using fixed crossfade heuristics");
                energyData.resize(trackInfos.size());
            }
            else
            {
                int cachedCount = 0;
                for (const auto& trackInfo : trackInfos)
                {
                    auto cached = EnergyAnalyzer::getCachedData(trackInfo);
                    if (cached && cached->isValid)
                    {
                        spdlog::debug("Using cached energy data for track {}", trackInfo.trackId);
                        energyData.push_back(*cached);
                        ++cachedCount;
                    }
                    else
                    {
                        // No cached data - push invalid result, will trigger fallback for transitions involving this track
                        spdlog::debug("No cached energy data for track {}, will use fallback", trackInfo.trackId);
                        energyData.push_back(EnergyAnalysisResult{});
                    }
                }

                spdlog::info("Energy data: {}/{} tracks have cached analysis", cachedCount, trackInfos.size());
            }

            // --- Phase 2: Calculate transitions between adjacent track pairs ---
            // Store calculated transitions: transitions[i] is between track[i] and track[i+1]
            std::vector<TransitionResult> transitions;
            transitions.reserve(trackInfos.size() > 0 ? trackInfos.size() - 1 : 0);

            for (size_t i = 0; i + 1 < trackInfos.size(); ++i)
            {
                const auto& trackA = trackInfos[i];
                const auto& trackB = trackInfos[i + 1];
                const auto& energyA = energyData[i];
                const auto& energyB = energyData[i + 1];

                TransitionResult transition;
                if (energyA.isValid && energyB.isValid)
                {
                    transition = TransitionCalculator::calculate(energyA, trackA.duration, energyB, trackB.duration, defaultCrossfadeDuration);
                    spdlog::info("Smart transition {}->{}: attachTo={}ms, attachFrom={}ms, crossfade={}ms, score={:.2f}",
                        trackA.trackId,
                        trackB.trackId,
                        transition.attachToA.count(),
                        transition.attachFromB.count(),
                        transition.crossfadeDuration.count(),
                        transition.score);
                }
                else
                {
                    transition = TransitionCalculator::calculateFallback(
                        trackA.duration, trackB.duration, defaultCrossfadeDuration);
                    spdlog::info("Fallback transition {}->{}: crossfade={}ms",
                                trackA.trackId, trackB.trackId, transition.crossfadeDuration.count());
                }

                transitions.push_back(transition);
            }

            // --- Phase 3: Build MixTracks with calculated attach points ---
            int orderInMix = 0;
            for (size_t i = 0; i < trackInfos.size(); ++i)
            {
                const auto& trackInfo = trackInfos[i];
                assert(trackInfo.trackId != 0 && "Track ID should not be zero when creating a new mix");

                MixTrack mixTrack{};
                mixTrack.mixId = mixInfo.mixId;
                mixTrack.trackId = trackInfo.trackId;
                mixTrack.orderInMix = orderInMix++;

                // CUE points - use full track
                mixTrack.cueStart = Duration_t{0};
                mixTrack.cueEnd = Duration_t{0};

                // Determine attach points from transitions
                Duration_t attachFrom{0};
                Duration_t attachTo = trackInfo.duration;
                Duration_t crossfadeDuration = defaultCrossfadeDuration;

                // attachFrom comes from the transition with the previous track
                if (i > 0)
                {
                    const auto& prevTransition = transitions[i - 1];
                    attachFrom = prevTransition.attachFromB;
                    crossfadeDuration = prevTransition.crossfadeDuration;
                }

                // attachTo comes from the transition with the next track
                if (i + 1 < trackInfos.size())
                {
                    const auto& nextTransition = transitions[i];
                    attachTo = nextTransition.attachToA;
                    // Use the larger crossfade duration for envelope calculation
                    if (nextTransition.crossfadeDuration > crossfadeDuration)
                        crossfadeDuration = nextTransition.crossfadeDuration;
                }

                // Ensure attach points are valid
                if (attachFrom < Duration_t{0})
                    attachFrom = Duration_t{0};
                if (attachTo > trackInfo.duration)
                    attachTo = trackInfo.duration;
                if (attachTo <= attachFrom)
                    attachTo = trackInfo.duration;

                mixTrack.attachFrom = attachFrom;
                mixTrack.attachTo = attachTo;

                // Generate envelope points based on crossfade duration
                const auto effectiveFadeIn = std::min(crossfadeDuration, attachFrom);
                const auto effectiveFadeOut = std::min(crossfadeDuration, trackInfo.duration - attachTo);

                if (effectiveFadeIn == Duration_t{0} && effectiveFadeOut == Duration_t{0})
                {
                    // No crossfade - full volume throughout
                    mixTrack.envelopePoints = {
                        {Duration_t{0}, VOLUME_NORMALIZATION},
                        {trackInfo.duration, VOLUME_NORMALIZATION}
                    };
                }
                else
                {
                    // Calculate envelope with smooth fade curves
                    const auto fadeInMidpoint = std::min(Duration_t{2000}, effectiveFadeIn / 2);
                    const auto fadeOutStart = attachTo;
                    const auto fadeOutMidpoint = trackInfo.duration - std::min(Duration_t{2000}, effectiveFadeOut / 2);

                    mixTrack.envelopePoints = {
                        {Duration_t{0}, Volume_t{200}},                       // Start at 20%
                        {fadeInMidpoint, Volume_t{700}},                      // Midpoint: 70%
                        {attachFrom, VOLUME_NORMALIZATION},                   // Full volume at attachFrom
                        {fadeOutStart, VOLUME_NORMALIZATION},                 // Full volume until attachTo
                        {fadeOutMidpoint, Volume_t{700}},                     // Midpoint: 70%
                        {trackInfo.duration, Volume_t{200}}                   // End at 20%
                    };
                }

                resultingTracks.emplace_back(mixTrack);
            }

            // --- Phase 4: Calculate total mix duration ---
            if (!resultingTracks.empty())
            {
                Duration_t mixEndPosition{0};
                Duration_t previousTrackStart{0};

                for (size_t i = 0; i < resultingTracks.size(); ++i)
                {
                    const auto& track = resultingTracks[i];
                    const auto& trackInfo = trackInfos[i]; // Same order guaranteed

                    Duration_t trackStart{0};
                    if (i == 0)
                    {
                        trackStart = Duration_t{0};
                    }
                    else
                    {
                        const auto& prevTrack = resultingTracks[i - 1];
                        trackStart = previousTrackStart + prevTrack.attachTo - track.attachFrom;
                    }

                    Duration_t trackEnd = trackStart + trackInfo.duration;
                    if (trackEnd > mixEndPosition)
                        mixEndPosition = trackEnd;

                    previousTrackStart = trackStart;
                }

                mixInfo.totalDuration = mixEndPosition;
            }
            else
            {
                mixInfo.totalDuration = Duration_t{0};
            }

            spdlog::info("Smart automix created: {} tracks, total duration: {}",
                        resultingTracks.size(), durationToString(mixInfo.totalDuration));

            // Store in database
            return createOrUpdateMix(mixInfo, resultingTracks);
        }

        bool SqliteMixManager::renameMix(MixId mixId, std::string_view name) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                if (transaction.execute("UPDATE Mixes SET name=? WHERE mix_id=?;", name, mixId))
                {
                    if (transaction.commit())
                    {
                        recordMixChange(mixId);
                        return true;
                    }
                }
                return transaction.rollback();
            }
            return false;
        }

        bool SqliteMixManager::setMixExported(MixId mixId, std::string_view exportFolder) const
        {
            const auto now = std::chrono::system_clock::now();

            SqliteStatement stmt{m_db,
                "UPDATE Mixes SET export_folder = ?, exported_at = ?, status = 'Exported', source_ws_id = NULL WHERE mix_id = ?;"};
            stmt.addParam(std::string{exportFolder});
            stmt.addParam(timestampToInt64(now));
            stmt.addParam(mixId);

            if (!stmt.execute())
            {
                spdlog::error("Failed to set mix {} as exported to folder '{}'", mixId, exportFolder);
                return false;
            }

            spdlog::info("Successfully marked mix {} as exported to folder '{}'", mixId, exportFolder);
            return true;
        }

        bool SqliteMixManager::moveBackToMixes(MixId mixId) const
        {
            SqliteStatement stmt{m_db,
                "UPDATE Mixes SET export_folder = NULL, status = 'Modified' WHERE mix_id = ?;"};
            stmt.addParam(mixId);

            if (!stmt.execute())
            {
                spdlog::error("Failed to move mix {} back to Mixes", mixId);
                return false;
            }

            spdlog::info("Successfully moved mix {} back to Mixes for editing", mixId);
            return true;
        }

        bool SqliteMixManager::isExported(MixId mixId) const
        {
            SqliteStatement stmt{m_db, "SELECT export_folder FROM Mixes WHERE mix_id = ?;"};
            stmt.addParam(mixId);

            if (stmt.getNextResult())
            {
                return !stmt.isNull(0);  // If export_folder is not NULL, mix is exported
            }

            spdlog::warn("Mix {} not found when checking export status", mixId);
            return false;
        }

        std::vector<ExportFolderInfo> SqliteMixManager::getExportFolders() const
        {
            std::vector<ExportFolderInfo> folders;

            SqliteStatement stmt{m_db,
                "SELECT folder_id, name, display_order, created_at, description "
                "FROM ExportFolders ORDER BY display_order, name;"};

            while (stmt.getNextResult())
            {
                ExportFolderInfo info;
                info.folderId = stmt.getInt32(0);
                info.name = stmt.getText(1);
                info.displayOrder = stmt.getInt32(2);
                const auto timestamp = stmt.getInt64(3);
                info.createdAt = std::chrono::system_clock::time_point(
                    std::chrono::system_clock::duration(timestamp));
                if (!stmt.isNull(4))
                    info.description = stmt.getText(4);

                folders.push_back(info);
            }

            return folders;
        }
         
        bool SqliteMixManager::createExportFolder(std::string_view name, std::string_view description) const
        {
            const auto now = std::chrono::system_clock::now().time_since_epoch().count();

            // Get the next display_order value
            SqliteStatement orderStmt{m_db, "SELECT COALESCE(MAX(display_order), 0) + 1 FROM ExportFolders;"};
            int displayOrder = 1;
            if (orderStmt.getNextResult())
            {
                displayOrder = static_cast<int>(orderStmt.getInt64(0));
            }

            SqliteStatement stmt{m_db,
                "INSERT INTO ExportFolders (name, display_order, created_at, description) VALUES (?, ?, ?, ?);"};
            stmt.addParam(name);
            stmt.addParam(displayOrder);
            stmt.addParam(static_cast<int64_t>(now));
            if (description.empty())
                stmt.addNullParam();
            else
                stmt.addParam(description);

            if (!stmt.execute())
            {
                spdlog::error("Failed to create export folder '{}': {}", name, m_db.getLastError());
                return false;
            }

            spdlog::info("Successfully created export folder '{}'", name);
            return true;
        }

        std::vector<MixInfo> SqliteMixManager::getMixesByLocation(std::optional<std::string_view> exportFolder) const
        {
            std::vector<MixInfo> mixes;

            std::string query;
            if (exportFolder.has_value())
            {
                // Get mixes in a specific export folder
                query = "SELECT mix_id, name, timestamp, track_count, total_length, source_ws_id, status, "
                       "exported_at, export_folder FROM Mixes WHERE export_folder = ? ORDER BY exported_at DESC;";
            }
            else
            {
                // Get editable mixes (not exported)
                query = "SELECT mix_id, name, timestamp, track_count, total_length, source_ws_id, status, "
                       "exported_at, export_folder FROM Mixes WHERE export_folder IS NULL ORDER BY timestamp DESC;";
            }

            SqliteStatement stmt{m_db, query};
            if (exportFolder.has_value())
            {
                stmt.addParam(std::string(*exportFolder));
            }

            while (stmt.getNextResult())
            {
                MixInfo mix;
                mix.mixId = stmt.getInt64(0);
                mix.name = stmt.getText(1);
                mix.timestamp = timestampFromInt64(stmt.getInt64(2));
                mix.numberOfTracks = stmt.getInt64(3);
                mix.totalDuration = Duration_t{stmt.getInt64(4)};

                if (!stmt.isNull(5))
                {
                    mix.source_ws_id = stmt.getInt64(5);
                }

                mix.status = stmt.getText(6);

                if (!stmt.isNull(7))
                {
                    mix.exportedAt = timestampFromInt64(stmt.getInt64(7));
                }

                if (!stmt.isNull(8))
                {
                    mix.exportFolder = stmt.getText(8);
                }

                mixes.push_back(mix);
            }

            return mixes;
        }

        bool SqliteMixManager::setPendingExportSettings(MixId mixId, const audio::ActiveExportSettings& settings) const
        {
            const nlohmann::json j = settings;
            SqliteStatement stmt{m_db, "UPDATE Mixes SET pending_export_settings = ? WHERE mix_id = ?;"};
            stmt.addParam(j.dump());
            stmt.addParam(mixId);

            if (!stmt.execute())
            {
                spdlog::error("Failed to set pending export settings for mix {}", mixId);
                return false;
            }
            spdlog::info("Scheduled mix {} for export", mixId);
            return true;
        }

        bool SqliteMixManager::scheduleMixForExport(MixId mixId, const audio::ActiveExportSettings& settings) const
        {
            if (SqliteTransaction transaction{m_db})
            {
                if (!finalizeMixForExportTransaction(m_db, transaction, mixId))
                {
                    return transaction.rollback();
                }

                const nlohmann::json j = settings;
                SqliteStatement stmt{m_db, "UPDATE Mixes SET pending_export_settings = ? WHERE mix_id = ?;"};
                stmt.addParam(j.dump());
                stmt.addParam(mixId);

                if (!stmt.execute())
                {
                    spdlog::error("Failed to schedule mix {} for export", mixId);
                    return transaction.rollback();
                }

                if (!transaction.commit())
                {
                    spdlog::error("Failed to commit scheduled export for mix {}", mixId);
                    return false;
                }

                spdlog::info("Scheduled mix {} for export", mixId);
                return true;
            }

            return false;
        }

        bool SqliteMixManager::clearPendingExportSettings(MixId mixId) const
        {
            SqliteStatement stmt{m_db, "UPDATE Mixes SET pending_export_settings = NULL WHERE mix_id = ?;"};
            stmt.addParam(mixId);

            if (!stmt.execute())
            {
                spdlog::error("Failed to clear pending export settings for mix {}", mixId);
                return false;
            }
            return true;
        }

        std::optional<audio::ActiveExportSettings> SqliteMixManager::getPendingExportSettings(MixId mixId) const
        {
            SqliteStatement stmt{m_db, "SELECT pending_export_settings FROM Mixes WHERE mix_id = ?;"};
            stmt.addParam(mixId);

            if (stmt.getNextResult() && !stmt.isNull(0))
            {
                try
                {
                    const auto j = nlohmann::json::parse(stmt.getText(0));
                    return j.get<audio::ActiveExportSettings>();
                }
                catch (const nlohmann::json::exception& e)
                {
                    spdlog::error("Failed to parse pending export settings for mix {}: {}", mixId, e.what());
                }
            }
            return std::nullopt;
        }

        std::vector<IMixManager::ScheduledExport> SqliteMixManager::getMixesScheduledForExport() const
        {
            std::vector<ScheduledExport> result;

            SqliteStatement stmt{m_db,
                "SELECT mix_id, name, timestamp, track_count, total_length, source_ws_id, status, "
                "exported_at, export_folder, pending_export_settings "
                "FROM Mixes WHERE pending_export_settings IS NOT NULL ORDER BY mix_id ASC;"};

            while (stmt.getNextResult())
            {
                MixInfo mix;
                mix.mixId = stmt.getInt64(0);
                mix.name = stmt.getText(1);
                mix.timestamp = timestampFromInt64(stmt.getInt64(2));
                mix.numberOfTracks = stmt.getInt64(3);
                mix.totalDuration = Duration_t{stmt.getInt64(4)};
                if (!stmt.isNull(5)) mix.source_ws_id = stmt.getInt64(5);
                mix.status = stmt.getText(6);
                if (!stmt.isNull(7)) mix.exportedAt = timestampFromInt64(stmt.getInt64(7));
                if (!stmt.isNull(8)) mix.exportFolder = stmt.getText(8);

                try
                {
                    const auto j = nlohmann::json::parse(stmt.getText(9));
                    auto settings = j.get<audio::ActiveExportSettings>();
                    result.push_back({std::move(mix), std::move(settings)});
                }
                catch (const nlohmann::json::exception& e)
                {
                    spdlog::error("Skipping mix {} with invalid pending export settings: {}", mix.mixId, e.what());
                }
            }

            return result;
        }

    } // namespace database
} // namespace jucyaudio
