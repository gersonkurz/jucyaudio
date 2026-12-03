#include <algorithm>
#include <cctype>
#include <chrono> // For filesystem last_modified_time
#include <format>
#include <random>
#include <set>

#include <spdlog/spdlog.h>

#include <Database/DatabaseBackupManager.h>
#include <Database/Nodes/RootNode.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteFolderDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteTrackDatabase.h>
#include <Database/TrackLibrary.h>
#include <Database/TrackScanner.h>
#include <Utils/AssortedUtils.h>

namespace jucyaudio
{
    namespace database
    {
        TrackLibrary theTrackLibrary;

        std::filesystem::path TrackInfo::reconstructFullPath() const
        {
            return theTrackLibrary.getTrackDatabase().reconstructFullPath(*this);
        }

        TrackLibrary::TrackLibrary()
              // Create a root node with no children
        {
            spdlog::debug("TrackLibrary created.");
        }

        TrackLibrary::~TrackLibrary()
        {
            shutdown();
            spdlog::debug("TrackLibrary destroyed.");
        }

        bool TrackLibrary::initialise(
            const std::filesystem::path &databaseFilePath)
        {
            if (m_isInitialised)
            {
                spdlog::warn("TrackLibrary already initialised.");
                return true;
            }

            spdlog::info("Initialising TrackLibrary with database: {}",
                         databaseFilePath.string());
            m_databaseFilePath = databaseFilePath;

            DbResult connectResult = m_builtinDatabase.connect(databaseFilePath);
            if (!connectResult.isOk())
            {
                spdlog::error(
                    "TrackLibrary initialisation failed - DB connect: {}",
                    connectResult.errorMessage);
                return false;
            }
            m_scanner = new TrackScanner{m_builtinDatabase}; // Scanner needs the DB

            // First, initialize the folder database cache
            auto& folderDb = m_builtinDatabase.getFolderDatabase();
            if (const auto cacheResult = folderDb.initialize(); !cacheResult.isOk())
            {
                spdlog::error("TrackLibrary initialisation: the folder cache did not build: {}", cacheResult.errorMessage);
            }

            // Then refresh root statuses
            auto& rootManager = m_builtinDatabase.getLibraryRootManager();
            rootManager.refreshRootStatuses();
            
            // Finally, build the offline folders table
            dynamic_cast<SqliteFolderDatabase&>(folderDb).rebuildOfflineFoldersTable(rootManager);

            m_isInitialised = true;
            spdlog::info("TrackLibrary initialised successfully.");
            return true;
        }

        void TrackLibrary::shutdown()
        {
            if (!m_isInitialised)
            {
                return;
            }
            spdlog::info("Shutting down TrackLibrary...");
            if (m_scanner)
            {
                delete m_scanner;
                m_scanner = nullptr;
            }
            m_builtinDatabase.close();
            m_isInitialised = false;
            spdlog::info("TrackLibrary shut down.");
        }

        bool TrackLibrary::restoreFromBackup(const std::filesystem::path &backup, std::string &error, std::chrono::milliseconds patience)
        {
            return writeBackupIntoLibrary(backup, error, patience) && reopenAfterRestore(error);
        }

        bool TrackLibrary::reopenAfterRestore(std::string &error)
        {
            // Its caches - folders, roots, offline folders - describe the database it had.
            const auto dbPath = m_databaseFilePath;
            shutdown();
            if (!initialise(dbPath))
            {
                error = "The backup was restored, but the library could not be reopened.";
                spdlog::error("reopenAfterRestore: {}", error);
                return false;
            }
            return true;
        }

        bool TrackLibrary::writeBackupIntoLibrary(const std::filesystem::path &backup, std::string &error, std::chrono::milliseconds patience) const
        {
            if (!m_isInitialised)
            {
                error = "TrackLibrary not initialised.";
                return false;
            }
            const auto dbPath = m_databaseFilePath;

            // The backup is proven on a copy first, while the library stays open: a copy under a name unique to
            // this attempt (multiple instances are allowed), next to the database. The live file is never
            // renamed or deleted; it is only ever written through SQLite, so it is never missing and a write
            // that fails rolls back. The library stays open throughout, including while the write waits for
            // another instance's lock; reopenAfterRestore() closes and reopens it once the write has committed.
            // Closing it and copying a file over it lost the library when the copy or the reopen failed (#113).
            const auto attempt = std::format("{}-{:08x}", std::chrono::steady_clock::now().time_since_epoch().count(), std::random_device{}());
            auto staged = dbPath;
            staged += ".restoring-" + attempt;
            // A new, empty library to compare the copy with: what today's schema is.
            auto reference = dbPath;
            reference += ".restoring-reference-" + attempt;
            // With their -wal and -shm: opening them puts them in WAL mode, and the read-only connection that
            // copies the staged one cannot remove them when it closes.
            const auto removeStaged = [&staged, &reference]()
            {
                std::error_code ignored;
                for (const auto &base : {staged, reference})
                {
                    for (const auto *suffix : {"", "-wal", "-shm"})
                    {
                        auto file = base;
                        file += suffix;
                        std::filesystem::remove(file, ignored);
                    }
                }
            };
            const auto fail = [&error, &removeStaged](std::string why)
            {
                removeStaged();
                error = std::move(why);
                spdlog::error("writeBackupIntoLibrary: {}", error);
                return false;
            };

            std::error_code ec;
            if (!std::filesystem::copy_file(backup, staged, std::filesystem::copy_options::overwrite_existing, ec))
            {
                return fail(std::format("Could not copy the backup {}: {}", pathToString(backup), ec.message()));
            }

            // A library already, not something connect() would turn into a new empty one: an empty or truncated
            // file opens as an empty database, and connect() creates the schema in it.
            {
                SqliteDatabase probe;
                bool isLibrary = probe.open(pathToString(staged)) && probe.doesTableExist("SchemaInfo");
                if (isLibrary)
                {
                    SqliteStatement version{probe, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
                    isLibrary = version.getNextResult() && !version.getText(0).empty();
                }
                if (!isLibrary)
                {
                    probe.close();
                    return fail(std::format("{} is not a library backup.", pathToString(backup)));
                }
            }

            // And it opens as one: connect() runs the migrations an older backup needs, so what is written into
            // the library below is already at today's schema.
            {
                SqliteTrackDatabase proof;
                if (const auto opened = proof.connect(staged); !opened.isOk())
                {
                    return fail(std::format("The backup could not be opened as a library: {}", opened.errorMessage));
                }
                proof.close();
            }

            // After migration, the copy holds what a new library holds: every table with every column, and every
            // index and trigger by name - the indexes SQLite makes for a UNIQUE or PRIMARY KEY constraint
            // included, which is how a table that lost such a constraint shows. A marker claiming today's schema version with nothing, or not everything,
            // behind it skips both creation and migration, and connect() accepts it. Compared with a library
            // created for the purpose, not with the open one: that one is the thing being replaced, possibly
            // because it is damaged. What the copy holds beyond that is its own business. And its page size is
            // the library's: SQLite will not copy into a WAL database with a different one, while a library with
            // other pages is still a good backup. Before any of that its content is checked: the schema can be
            // whole in a file whose data pages are not, and the backup API copies pages without reading them. A
            // failure is reported after the block, once the connections are closed: an open one keeps a file from
            // being deleted.
            {
                SqliteTrackDatabase fresh;
                if (const auto created = fresh.connect(reference); !created.isOk())
                {
                    return fail(std::format("Could not create a library to compare the backup with: {}", created.errorMessage));
                }
                fresh.close();
            }
            std::string unusable;
            {
                // What PRAGMA integrity_check has to say about a database, empty when it says "ok". It reads every
                // page, so it takes as long as the copy does; a restore is rare and replaces everything.
                const auto damage = [](SqliteDatabase &db)
                {
                    SqliteStatement stmt{db, "PRAGMA integrity_check(1);"};
                    if (!stmt.isValid() || !stmt.getNextResult())
                    {
                        return std::format("it could not be checked: {}", db.getLastError());
                    }
                    const auto verdict = stmt.getText(0);
                    return verdict == "ok" ? std::string{} : verdict;
                };
                // "table T", "column T.c", "index i", "trigger t".
                const auto schemaObjects = [](SqliteDatabase &db)
                {
                    std::set<std::string> objects;
                    SqliteStatement stmt{db,
                        "SELECT type || ' ' || name FROM sqlite_master WHERE type IN ('index', 'trigger') OR (type = 'table' AND name NOT LIKE 'sqlite_%') "
                        "UNION ALL SELECT 'column ' || m.name || '.' || p.name FROM sqlite_master m, pragma_table_info(m.name) p "
                        "WHERE m.type = 'table' AND m.name NOT LIKE 'sqlite_%';"};
                    while (stmt.getNextResult())
                    {
                        objects.insert(stmt.getText(0));
                    }
                    return objects;
                };
                const auto pageSize = [](SqliteDatabase &db)
                {
                    SqliteStatement stmt{db, "PRAGMA page_size;"};
                    return stmt.getNextResult() ? stmt.getInt64(0) : int64_t{0};
                };
                SqliteDatabase live;
                SqliteDatabase copy;
                SqliteDatabase today;
                const bool opened = live.open(pathToString(dbPath)) && copy.open(pathToString(staged)) && today.open(pathToString(reference));
                const auto damaged = opened ? damage(copy) : std::string{};
                const auto expected = opened ? schemaObjects(today) : std::set<std::string>{};
                std::vector<std::string> missing;
                if (opened && damaged.empty())
                {
                    std::ranges::set_difference(expected, schemaObjects(copy), std::back_inserter(missing));
                }
                if (!opened)
                {
                    unusable = "Could not open the library and the backup to compare them.";
                }
                else if (!damaged.empty())
                {
                    unusable = std::format("{} is damaged: {}.", pathToString(backup), damaged);
                }
                else if (expected.empty() || !missing.empty())
                {
                    unusable = std::format("{} is not a complete library backup{}.",
                        pathToString(backup),
                        missing.empty() ? std::string{} : std::format(": it has no {} ({} missing in all)", missing.front(), missing.size()));
                }
                else if (const auto livePageSize = pageSize(live);
                    livePageSize > 0 && pageSize(copy) != livePageSize &&
                    !(copy.execute("PRAGMA journal_mode=DELETE;") && copy.execute(std::format("PRAGMA page_size={};", livePageSize)) &&
                        copy.execute("VACUUM;") && pageSize(copy) == livePageSize))
                {
                    unusable = std::format("Could not convert the backup to the library's page size ({}).", livePageSize);
                }
            }
            if (!unusable.empty())
            {
                return fail(unusable);
            }

            if (std::string copyError; !copySqliteDatabase(staged, dbPath, copyError, patience))
            {
                // One transaction: the library, which was never closed, is as it was.
                return fail(std::format("The backup could not be written into the library: {}. The library is unchanged.", copyError));
            }
            removeStaged();
            return true;
        }

        bool TrackLibrary::scanLibrary(std::vector<FolderId> &foldersToScan,
            bool forceRescanAllFiles,
            bool removeMissingFiles,
            ProgressCallback progressCb,
            CompletionCallback completionCb,
            std::atomic<bool> *shouldCancel,
            std::unordered_set<FolderId> *scannedRoots)
        {
            if (!m_isInitialised || !m_scanner)
            {
                spdlog::error("TrackLibrary not initialised or scanner "
                              "missing, cannot start scan.");
                m_lastErrorMessage = "Library or scanner not initialised.";
                return false;
            }
            return m_scanner->scan(foldersToScan, forceRescanAllFiles, removeMissingFiles, progressCb, completionCb, shouldCancel, scannedRoots);
        }

        DbResult TrackLibrary::saveWaveform(TrackId trackId, const std::vector<unsigned char>& blob)
        {
            if (!m_isInitialised)
            {
                setLastError("TrackLibrary not initialised.");
                return DbResult::failure(DbResultStatus::ErrorConnection, "Database not initialised.");
            }
            return m_builtinDatabase.saveWaveform(trackId, blob);
        }

        DbResult TrackLibrary::loadWaveform(TrackId trackId, std::vector<unsigned char>& blob)
        {
            if (!m_isInitialised)
            {
                setLastError("TrackLibrary not initialised.");
                return DbResult::failure(DbResultStatus::ErrorConnection, "Database not initialised.");
            }
            return m_builtinDatabase.loadWaveform(trackId, blob);
        }

        bool TrackLibrary::isTrackOnline(TrackId trackId) const
        {
            if (!m_isInitialised)
            {
                setLastError("TrackLibrary not initialised.");
                return false;
            }

            // Check cache first
            auto cacheIt = m_trackOnlineCache.find(trackId);
            if (cacheIt != m_trackOnlineCache.end())
            {
                spdlog::debug("TrackLibrary::isTrackOnline({}): cache hit -> {}", 
                             trackId, cacheIt->second);
                return cacheIt->second;
            }

            spdlog::info("TrackLibrary::isTrackOnline({}): cache miss, checking...", trackId);

            // Not in cache, need to determine the track's root
            // Get track info to get its folder
            auto trackInfo = m_builtinDatabase.getTrackById(trackId);
            if (!trackInfo.has_value())
            {
                // Track doesn't exist
                spdlog::warn("  Track {} doesn't exist", trackId);
                m_trackOnlineCache[trackId] = false;
                return false;
            }

            // Get the folder's full path
            auto &folderDb = m_builtinDatabase.getFolderDatabase();
            auto folderInfo = folderDb.getFolderById(trackInfo->folderId);
            if (!folderInfo.has_value())
            {
                // Folder doesn't exist
                spdlog::warn("  Folder {} doesn't exist", trackInfo->folderId);
                m_trackOnlineCache[trackId] = false;
                return false;
            }

            // Get the full path of the folder
            const std::string folderPath = folderInfo->path;
            spdlog::info("  Track folder: '{}'", folderPath);

            // Check which library root this folder belongs to
            auto &rootManager = m_builtinDatabase.getLibraryRootManager();
            const auto roots = rootManager.getAllRoots();
            
            spdlog::info("  Checking against {} roots", roots.size());
            
            bool isOnline = false;
            for (const auto &root : roots)
            {
                spdlog::debug("    Comparing folder '{}' with root '{}' (ID {}, online: {})", 
                             folderPath, root.path, root.id, root.isOnline);
                
                // Case-insensitive comparison for macOS/Windows
                std::string folderLower = folderPath;
                std::string rootLower = root.path;
                std::transform(folderLower.begin(), folderLower.end(), folderLower.begin(), ::tolower);
                std::transform(rootLower.begin(), rootLower.end(), rootLower.begin(), ::tolower);
                
                // Check if the folder path starts with this root path
                if (folderLower.find(rootLower) == 0)
                {
                    // This track belongs to this root
                    isOnline = rootManager.isRootOnline(root.id);
                    spdlog::info("  -> Track belongs to root {} ({}), isOnline = {}", 
                                root.id, root.path, isOnline);
                    break;
                }
            }

            if (!isOnline)
            {
                spdlog::info("  -> Track doesn't belong to any online root");
            }

            // Cache the result
            m_trackOnlineCache[trackId] = isOnline;
            return isOnline;
        }

        void TrackLibrary::clearTrackOnlineCache() const
        {
            m_trackOnlineCache.clear();
            spdlog::debug("Cleared track online status cache");
        }

        void TrackLibrary::setFolderFilter(const std::vector<std::string> &searchTerms)
        {
            m_currentSearchTerms = searchTerms;
            m_visibleFolderIds.clear();

            if (!searchTerms.empty())
            {
                m_visibleFolderIds = m_builtinDatabase.getFoldersContainingMatchingTracks(searchTerms);
                spdlog::info("TrackLibrary: Folder filter set, {} visible folders", m_visibleFolderIds.size());
            }
            else
            {
                spdlog::info("TrackLibrary: Folder filter cleared");
            }
        }

    } // namespace database
} // namespace jucyaudio
