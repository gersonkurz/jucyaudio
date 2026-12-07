#include <Database/Includes/Constants.h>
#include <Database/Sqlite/SqliteStatementConstruction.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/TrackLibrary.h>
#include <UI/Settings.h>
#include <Utils/AssortedUtils.h>
#include <Utils/FilterParser.h>
#include <spdlog/spdlog.h>
#include <string>
#include <vector>

namespace jucyaudio
{
    namespace database
    {
        SqliteStatementConstruction::SqliteStatementConstruction(SqliteStatement &stmt)
            : m_stmt(stmt),
              m_paramIndex(1)
        {
        }

        bool SqliteStatementConstruction::populateQueryScopeFoldersTable(const std::vector<FolderId> &folderIds)
        {
            // Get database from statement
            auto& db = m_stmt.getDatabase();

            // Create temp table if it doesn't exist
            SqliteStatement createStmt{db};
            createStmt.bindStatement("CREATE TEMP TABLE IF NOT EXISTS QueryScopeFolders (folder_id INTEGER PRIMARY KEY);");
            if (!createStmt.execute())
            {
                spdlog::error("populateQueryScopeFoldersTable: Failed to create temp table");
                return false;
            }

            // Clear existing contents
            SqliteStatement clearStmt{db};
            clearStmt.bindStatement("DELETE FROM temp.QueryScopeFolders;");
            if (!clearStmt.execute())
            {
                spdlog::error("populateQueryScopeFoldersTable: Failed to clear temp table");
                return false;
            }

            // Insert folder IDs in batches
            if (!folderIds.empty())
            {
                SqliteStatement insertStmt{db};
                insertStmt.bindStatement("INSERT INTO temp.QueryScopeFolders (folder_id) VALUES (?);");

                for (const auto folderId : folderIds)
                {
                    insertStmt.reset();
                    insertStmt.addParam(folderId);
                    if (!insertStmt.execute())
                    {
                        spdlog::error("populateQueryScopeFoldersTable: Failed to insert folder_id {}", folderId);
                        return false;
                    }
                }

                spdlog::debug("populateQueryScopeFoldersTable: Populated temp table with {} folder IDs", folderIds.size());
            }

            return true;
        }

        void SqliteStatementConstruction::addWhereClause(StringWriter &writer, const TrackQueryArgs &args)
        {
            bool whereAdded = false;

            auto addCondition = [&](const std::string &condition)
            {
                if (!whereAdded)
                {
                    writer.append(" WHERE ");
                    whereAdded = true;
                }
                else
                {
                    writer.append(" AND ");
                }
                writer.append(condition);
            };

            // Note: Search terms are now handled via FTS5 in createSelectStatement/createCountStatement
            // so we don't add them to the WHERE clause here
            
            // Add offline filtering if enabled in settings
            if (!args.includeOffline && !config::theSettings.uiSettings.showOfflineTracks)
            {
                // Filter out tracks from offline folders
                addCondition("folder_id NOT IN (SELECT folder_id FROM temp.OfflineFolders)");
            }

            if (args.workingSetId > 0)
            {
                m_workingSetParamIndex = m_paramIndex++;
                addCondition(std::format("track_id IN (SELECT track_id FROM WorkingSetTracks WHERE ws_id = ?{})", m_workingSetParamIndex));
            }
            if (args.mixId > 0)
            {
                addCondition(std::format("track_id IN (SELECT track_id FROM MixTracks WHERE mix_id = ?{})", m_paramIndex++));
            }
            if (!args.folderIds.empty())
            {
                // Populate temp table with folder IDs (handles both recursive and non-recursive)
                std::vector<FolderId> folderIdsToUse;

                if (args.recursive)
                {
                    // When recursive, get all child folders
                    const auto& folderDb = theTrackLibrary.getFolderDatabase();
                    auto allFolderIds = folderDb.getAllChildFolders(args.folderIds);
                    folderIdsToUse = std::vector<FolderId>{allFolderIds.begin(), allFolderIds.end()};
                }
                else
                {
                    // Non-recursive: just use the provided folder IDs
                    folderIdsToUse = args.folderIds;
                }

                // Populate the temp table with all folder IDs
                if (populateQueryScopeFoldersTable(folderIdsToUse))
                {
                    // Use the temp table in the WHERE clause
                    addCondition("folder_id IN (SELECT folder_id FROM temp.QueryScopeFolders)");
                }
                else
                {
                    // Not a statement without the folder condition: that would return tracks from every
                    // folder as if they were in these. finalizeStatement refuses it instead (#117).
                    spdlog::error("addWhereClause: Failed to populate QueryScopeFolders temp table");
                    m_scopeFailed = true;
                }
            }

            // Here rather than at each caller, so no statement built on this clause can leave them out (#75).
            addFilterCriteria(writer, args, whereAdded);
        }

        void SqliteStatementConstruction::addOrderByClause(StringWriter &writer, const TrackQueryArgs &args)
        {
            // A working set has an order of its own; a column sort is applied to it by renumbering
            // (SqliteWorkingSetManager::applySortOrder), not here. Same ?N as the ws_id condition, so
            // nothing more is bound. A subquery rather than a join, because a join would make the
            // unqualified column names in the filter criteria ambiguous. A row without a position is
            // shown last, by track_id - the order the repair in numberUnpositionedTracks' callers keeps.
            if (args.workingSetId > 0 && m_workingSetParamIndex > 0)
            {
                writer.appendFormatted(" ORDER BY (SELECT position FROM WorkingSetTracks WHERE ws_id = ?{} AND track_id = Tracks.track_id) "
                                       "NULLS LAST, Tracks.track_id",
                    m_workingSetParamIndex);
                return;
            }

            // Every statement built here has a complete order - no two rows compare equal - so that the
            // pages of a view and the list of its track ids, which LibraryNode ranks a track in, put the
            // rows in one order (#143, #183). Left without one, SQLite orders each statement by whatever
            // it reads the rows through, and that differs between a statement that needs whole rows and
            // one that an index covers.
            //
            // A view with no sort keeps the order it was already shown in, spelled out, which is the
            // order SQLite reads its rows in, so that nothing is sorted. A search is driven by the
            // full-text index, whose matches come by rowid, and that holds with a folder scope too. An
            // order by a column of Tracks there would sort every match for each page. Without a search,
            // scoped to folders, it is folder, then filename: the unique index
            // idx_tracks_parent_filename, which such a statement is read through. Otherwise it is
            // track_id, the order of the table itself.
            if (args.sortBy.empty())
            {
                // The same condition createSelectStatement joins TracksSearchFTS on.
                if (!args.searchTerms.empty() && !args.searchTerms[0].empty())
                {
                    writer.append(" ORDER BY TracksSearchFTS.rowid ASC");
                }
                else
                {
                    writer.append(args.folderIds.empty() ? " ORDER BY Tracks.track_id ASC" : " ORDER BY Tracks.folder_id ASC, Tracks.filename ASC");
                }
                return;
            }

            // NOCASE only where it can matter. On an INTEGER column it changes no order - the values compare
            // as numbers whatever the collation - but it does stop SQLite from walking that column's index,
            // which is BINARY, so sorting the library by BPM built a temporary B-tree of the whole result
            // instead (#87). The same holds for any integer column that has, or is given, an index; columns
            // without one are sorted the same way either way. Text columns, and anything not known to be an
            // integer column of Tracks (an expression, say), keep NOCASE as before.
            static const std::unordered_set<std::string_view> integerColumns{"track_id",
                "folder_id",
                "last_modified_fs",
                "filesize_bytes",
                "date_added",
                "last_scanned",
                "track_number",
                "disc_number",
                "year",
                "duration",
                "samplerate",
                "channels",
                "bitrate",
                "bpm",
                "intro_end",
                "outro_start",
                "rating",
                "liked_status",
                "play_count",
                "last_played",
                "is_missing",
                "album_id"};
            writer.append(" ORDER BY ");
            for (size_t i = 0; i < args.sortBy.size(); ++i)
            {
                const auto &column = args.sortBy[i].columnName;
                writer.append(i == 0 ? "" : ", ");
                writer.append(column);
                if (!integerColumns.contains(column))
                {
                    writer.append(" COLLATE NOCASE");
                }
                writer.append(args.sortBy[i].descending ? " DESC" : " ASC");
            }

            // A last key that no two rows share, for rows with equal sort keys. Descending only where the sort is
            // exactly the columns of an index on Tracks (initialSqlStatements), all descending: an index ends in
            // the rowid, so walked backwards its ties come by falling track_id and the key is satisfied by the
            // walk. Everywhere else SQLite sorts, and there falling track_id made a page of a descending sort by a
            // column where most rows are equal - play count, last played - ten times as slow: 4.3 s against
            // 0.4 s on 1.5 million tracks (#202). Likely because the sort keeps the rows of one page while it
            // reads the table by rising track_id, and a tie that ranks before the rows kept replaces one.
            static const std::vector<std::vector<std::string_view>> indexKeys{
                {"title"}, {"artist_name"}, {"album_title"}, {"bpm"}, {"album_id"}, {"filesize_bytes", "duration"}, {"date_added"}};
            if (args.sortBy.back().columnName != "track_id")
            {
                const bool walkedBackwards = std::ranges::all_of(args.sortBy, &SortOrderInfo::descending) &&
                                             std::ranges::any_of(indexKeys,
                                                 [&](const auto &keys)
                                                 {
                                                     return std::ranges::equal(keys, args.sortBy, {}, {}, &SortOrderInfo::columnName);
                                                 });
                writer.append(walkedBackwards ? ", Tracks.track_id DESC" : ", Tracks.track_id ASC");
            }
        }

        void SqliteStatementConstruction::addFilterCriteria(StringWriter &writer, const TrackQueryArgs &args, bool whereAdded)
        {
            if (args.filterCriteria.empty())
                return;

            for (const auto& criterion : args.filterCriteria)
            {
                // Map field name to SQL column
                const auto columnName = utils::mapFieldToColumn(criterion.fieldName);
                if (columnName.empty())
                {
                    spdlog::warn("Unknown filter field: {}", criterion.fieldName);
                    continue;
                }

                // Build the SQL condition using parameterized placeholders
                writer.append(whereAdded ? " AND " : " WHERE ");
                whereAdded = true;

                if (criterion.op == "..")
                {
                    // Range: field BETWEEN ?N AND ?N+1
                    const int firstParam = m_paramIndex++;
                    const int secondParam = m_paramIndex++;
                    writer.append(columnName);
                    writer.appendFormatted(" BETWEEN ?{} AND ?{}", firstParam, secondParam);
                    m_filterParams.push_back(criterion.value);
                    m_filterParams.push_back(criterion.value2);
                }
                else if (criterion.op == "=" && !utils::isNumericField(criterion.fieldName))
                {
                    // The whole field, case-insensitive, with * as the only wildcard; \* is an asterisk. LIKE's own
                    // % and _ in the value are escaped, so artist:"AC_DC" does not also match "AC/DC".
                    std::string pattern;
                    const auto &value = criterion.value;
                    for (size_t i = 0; i < value.size(); ++i)
                    {
                        char c = value[i];
                        if (c == '*')
                        {
                            pattern += '%';
                            continue;
                        }
                        if (c == '\\' && i + 1 < value.size() && value[i + 1] == '*')
                        {
                            c = value[++i];
                        }
                        if (c == '%' || c == '_' || c == '\\')
                        {
                            pattern += '\\';
                        }
                        pattern += c;
                    }
                    writer.append(columnName);
                    writer.appendFormatted(" LIKE ?{} ESCAPE '\\'", m_paramIndex++);
                    m_filterParams.push_back(pattern);
                }
                else
                {
                    // Numeric comparison or string with operator
                    writer.append(columnName);
                    writer.append(" ");
                    writer.append(criterion.op);
                    writer.appendFormatted(" ?{}", m_paramIndex++);
                    m_filterParams.push_back(criterion.value);
                }

                spdlog::debug("Added filter SQL: {} {} {} (parameterized)", columnName, criterion.op, criterion.value);
            }
        }

        bool SqliteStatementConstruction::finalizeStatement(StringWriter &writer, const TrackQueryArgs &args, WorkingSetId wsId)
        {
            if (m_scopeFailed)
            {
                spdlog::error("Refusing a folder-scoped query whose folder list could not be prepared");
                return false;
            }

            // The logic for INSERT...SELECT needs a closing parenthesis
            if (wsId > 0)
            {
                writer.append(")");
            }

            const auto sqlStatement = writer.asString();
            if (!m_stmt.bindStatement(sqlStatement))
            {
                spdlog::error("Failed to bind statement: {}", sqlStatement);
                return false;
            }

            // Bind parameters in the exact order they were added
            if (wsId > 0)
            {
                m_stmt.addParam(wsId);
            }
            // FTS5 search term binding is now handled directly in the create methods
            if (!args.searchTerms.empty() && !args.searchTerms[0].empty())
            {
                spdlog::debug("Binding FTS5 search parameter: '{}'", args.searchTerms[0]);
                m_stmt.addParam(args.searchTerms[0]);
            }
            if (args.workingSetId > 0)
            {
                m_stmt.addParam(args.workingSetId);
            }
            if (args.mixId > 0)
            {
                m_stmt.addParam(args.mixId);
            }
            // Folder IDs are now handled via temp table, no need to bind them as parameters

            // Bind filter criteria parameters (added via addFilterCriteria)
            for (const auto& filterValue : m_filterParams)
            {
                m_stmt.addParam(filterValue);
            }

            return true;
        }

        bool SqliteStatementConstruction::createSelectStatement(const TrackQueryArgs &args)
        {
            m_paramIndex = 1;
            m_workingSetParamIndex = 0;
            m_filterParams.clear();
            m_scopeFailed = false;
            StringWriter writer;
            
            // If we have search terms, use FTS5 for searching
            if (!args.searchTerms.empty() && !args.searchTerms[0].empty())
            {
                spdlog::debug("FTS5 Search: Using search term: '{}'", args.searchTerms[0]);
                writer.append("SELECT ");
                if (args.columns.empty())
                {
                    writer.append(trackColumnsForDecoding);
                }
                else
                {
                    for (size_t i = 0; i < args.columns.size(); ++i)
                    {
                        writer.append(i == 0 ? "" : ", ");
                        writer.append("Tracks.");
                        writer.append(args.columns[i]);
                    }
                }
                // FTS5 with content table - just join on track_id directly
                writer.append(" FROM Tracks INNER JOIN TracksSearchFTS ON Tracks.track_id = TracksSearchFTS.rowid");
                writer.appendFormatted(" WHERE TracksSearchFTS MATCH ?{}", m_paramIndex++);

                // Add other WHERE conditions if needed
                if (args.workingSetId > 0)
                {
                    m_workingSetParamIndex = m_paramIndex++;
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM WorkingSetTracks WHERE ws_id = ?{})", m_workingSetParamIndex);
                }
                if (args.mixId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM MixTracks WHERE mix_id = ?{})", m_paramIndex++);
                }
                if (!args.folderIds.empty())
                {
                    // Populate temp table with folder IDs
                    std::vector<FolderId> folderIdsToUse;
                    if (args.recursive)
                    {
                        const auto& folderDb = theTrackLibrary.getFolderDatabase();
                        auto allFolderIds = folderDb.getAllChildFolders(args.folderIds);
                        folderIdsToUse = std::vector<FolderId>{allFolderIds.begin(), allFolderIds.end()};
                    }
                    else
                    {
                        folderIdsToUse = args.folderIds;
                    }

                    if (!populateQueryScopeFoldersTable(folderIdsToUse))
                    {
                        spdlog::error("createSelectStatement(FTS): Failed to populate QueryScopeFolders temp table");
                        return false;
                    }

                    writer.append(" AND folder_id IN (SELECT folder_id FROM temp.QueryScopeFolders)");
                }

                // Add filter criteria (e.g., year:1991, bpm:>120)
                addFilterCriteria(writer, args, true);
            }
            else
            {
                // No search terms, use regular query
                writer.append("SELECT ");
                if (args.columns.empty())
                {
                    writer.append(trackColumnsForDecoding);
                }
                else
                {
                    for (size_t i = 0; i < args.columns.size(); ++i)
                    {
                        writer.append(i == 0 ? "" : ", ");
                        writer.append(args.columns[i]);
                    }
                }
                writer.append(" FROM Tracks");
                addWhereClause(writer, args);
            }

            addOrderByClause(writer, args);
            if (args.usePaging)
            {
                writer.appendFormatted(" LIMIT {} OFFSET {}", QUERY_PAGE_SIZE, args.offset);
            }

            // At debug, and the SQL text copied only when debug is on: this runs for every page of every
            // view, each time the list scrolls into a page it has not loaded, and it logged the whole
            // statement at info level (#90).
            if (spdlog::should_log(spdlog::level::debug))
            {
                spdlog::debug("FTS5 Search SQL: {}", writer.asString());
                spdlog::debug("FTS5 Search will bind {} parameters", m_paramIndex - 1);
            }

            return finalizeStatement(writer, args);
        }

        bool SqliteStatementConstruction::createCountStatement(const TrackQueryArgs &args)
        {
            m_paramIndex = 1;
            m_filterParams.clear();
            m_scopeFailed = false;
            StringWriter writer;
            
            // If we have search terms, use FTS5 for searching
            if (!args.searchTerms.empty() && !args.searchTerms[0].empty())
            {
                spdlog::debug("FTS5 Count: Using search term: '{}'", args.searchTerms[0]);
                writer.append("SELECT COUNT(*) FROM Tracks INNER JOIN TracksSearchFTS ON Tracks.track_id = TracksSearchFTS.rowid");
                writer.appendFormatted(" WHERE TracksSearchFTS MATCH ?{}", m_paramIndex++);

                // Add other WHERE conditions if needed
                if (args.workingSetId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM WorkingSetTracks WHERE ws_id = ?{})", m_paramIndex++);
                }
                if (args.mixId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM MixTracks WHERE mix_id = ?{})", m_paramIndex++);
                }
                if (!args.folderIds.empty())
                {
                    // Populate temp table with folder IDs
                    std::vector<FolderId> folderIdsToUse;
                    if (args.recursive)
                    {
                        const auto& folderDb = theTrackLibrary.getFolderDatabase();
                        auto allFolderIds = folderDb.getAllChildFolders(args.folderIds);
                        folderIdsToUse = std::vector<FolderId>{allFolderIds.begin(), allFolderIds.end()};
                    }
                    else
                    {
                        folderIdsToUse = args.folderIds;
                    }

                    if (!populateQueryScopeFoldersTable(folderIdsToUse))
                    {
                        spdlog::error("createCountStatement(FTS): Failed to populate QueryScopeFolders temp table");
                        return false;
                    }

                    writer.append(" AND folder_id IN (SELECT folder_id FROM temp.QueryScopeFolders)");
                }

                // Add filter criteria
                addFilterCriteria(writer, args, true);
            }
            else
            {
                writer.append("SELECT COUNT(*) FROM Tracks");
                addWhereClause(writer, args);
            }

            return finalizeStatement(writer, args);
        }

        bool SqliteStatementConstruction::createAggregateStatement(const TrackQueryArgs &args)
        {
            m_paramIndex = 1;
            m_filterParams.clear();
            m_scopeFailed = false;
            StringWriter writer;

            // If we have search terms, use FTS5 for searching
            if (!args.searchTerms.empty() && !args.searchTerms[0].empty())
            {
                writer.append("SELECT COUNT(*), COALESCE(SUM(filesize_bytes), 0), COALESCE(SUM(duration), 0) ");
                writer.append("FROM Tracks INNER JOIN TracksSearchFTS ON Tracks.track_id = TracksSearchFTS.rowid");
                writer.appendFormatted(" WHERE TracksSearchFTS MATCH ?{}", m_paramIndex++);

                // Add other WHERE conditions if needed
                if (args.workingSetId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM WorkingSetTracks WHERE ws_id = ?{})", m_paramIndex++);
                }
                if (args.mixId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM MixTracks WHERE mix_id = ?{})", m_paramIndex++);
                }
                if (!args.folderIds.empty())
                {
                    // Populate temp table with folder IDs
                    std::vector<FolderId> folderIdsToUse;
                    if (args.recursive)
                    {
                        const auto& folderDb = theTrackLibrary.getFolderDatabase();
                        auto allFolderIds = folderDb.getAllChildFolders(args.folderIds);
                        folderIdsToUse = std::vector<FolderId>{allFolderIds.begin(), allFolderIds.end()};
                    }
                    else
                    {
                        folderIdsToUse = args.folderIds;
                    }

                    if (!populateQueryScopeFoldersTable(folderIdsToUse))
                    {
                        spdlog::error("createAggregateStatement(FTS): Failed to populate QueryScopeFolders temp table");
                        return false;
                    }

                    writer.append(" AND folder_id IN (SELECT folder_id FROM temp.QueryScopeFolders)");
                }

                // Add filter criteria
                addFilterCriteria(writer, args, true);
            }
            else
            {
                writer.append("SELECT COUNT(*), COALESCE(SUM(filesize_bytes), 0), COALESCE(SUM(duration), 0) FROM Tracks");
                addWhereClause(writer, args);
            }

            return finalizeStatement(writer, args);
        }

        bool SqliteStatementConstruction::createInsertIntoSelectTrackIdsStatement(const TrackQueryArgs &args, WorkingSetId wsId)
        {
            m_paramIndex = 1;
            m_filterParams.clear();
            m_scopeFailed = false;
            StringWriter writer;
            
            // If we have search terms, use FTS5 for searching
            if (!args.searchTerms.empty() && !args.searchTerms[0].empty())
            {
                writer.appendFormatted("INSERT INTO WorkingSetTracks (ws_id, track_id) SELECT ?{}, Tracks.track_id FROM Tracks INNER JOIN TracksSearchFTS ON Tracks.track_id = TracksSearchFTS.rowid", m_paramIndex++);
                writer.appendFormatted(" WHERE TracksSearchFTS MATCH ?{}", m_paramIndex++);

                // Add other WHERE conditions if needed
                if (args.workingSetId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM WorkingSetTracks WHERE ws_id = ?{})", m_paramIndex++);
                }
                if (args.mixId > 0)
                {
                    writer.appendFormatted(" AND track_id IN (SELECT track_id FROM MixTracks WHERE mix_id = ?{})", m_paramIndex++);
                }
                if (!args.folderIds.empty())
                {
                    // Populate temp table with folder IDs
                    std::vector<FolderId> folderIdsToUse;
                    if (args.recursive)
                    {
                        const auto& folderDb = theTrackLibrary.getFolderDatabase();
                        auto allFolderIds = folderDb.getAllChildFolders(args.folderIds);
                        folderIdsToUse = std::vector<FolderId>{allFolderIds.begin(), allFolderIds.end()};
                    }
                    else
                    {
                        folderIdsToUse = args.folderIds;
                    }

                    if (!populateQueryScopeFoldersTable(folderIdsToUse))
                    {
                        spdlog::error("createInsertIntoSelectTrackIdsStatement(FTS): Failed to populate QueryScopeFolders temp table");
                        return false;
                    }

                    writer.append(" AND folder_id IN (SELECT folder_id FROM temp.QueryScopeFolders)");
                }

                // Add filter criteria (was previously missing - caused filters to be ignored for FTS queries)
                addFilterCriteria(writer, args, true);

                const auto sqlStatement = writer.asString();
                if (!m_stmt.bindStatement(sqlStatement))
                {
                    spdlog::error("Failed to bind statement: {}", sqlStatement);
                    return false;
                }
                // Bind parameters - note: no folder IDs to bind since we use temp table
                m_stmt.addParam(wsId);
                m_stmt.addParam(args.searchTerms[0]);
                if (args.workingSetId > 0)
                {
                    m_stmt.addParam(args.workingSetId);
                }
                if (args.mixId > 0)
                {
                    m_stmt.addParam(args.mixId);
                }
                // Bind filter criteria parameters
                for (const auto& filterValue : m_filterParams)
                {
                    m_stmt.addParam(filterValue);
                }
                return true;
            }
            else
            {
                writer.appendFormatted("INSERT INTO WorkingSetTracks (ws_id, track_id) SELECT ?{}, track_id FROM (SELECT track_id FROM Tracks", m_paramIndex++);
                addWhereClause(writer, args);
                // Note: `finalizeStatement` adds the closing parenthesis.
                return finalizeStatement(writer, args, wsId);
            }
        }
    } // namespace database
} // namespace jucyaudio