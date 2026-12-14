#include <Tests/SelfTestsCommon.h>

namespace jucyaudio
{
    namespace tests
    {
        int runFolderCacheSelfTest(const std::filesystem::path &selfTestRoot)
        {
            Report report;
            const auto resultsPath = selfTestRoot / "foldercache-results.txt";
            const auto workRoot = selfTestRoot / "foldercache-library";

            spdlog::info("[SelfTest] Starting folder cache self test. Root: {}", pathToString(selfTestRoot));

            auto &folders = theTrackLibrary.getTrackDatabase().getFolderDatabase();

            // Rows, not directories: findOrCreateFolderByPath writes the Folders table and never looks
            // at the disk. Enough of them that a cache build takes long enough to overlap with the
            // other thread - the window this test exists to enter is open only while one is running.
            constexpr int kSeedFolders = 400;
            for (int i = 0; i < kSeedFolders; ++i)
            {
                const auto path = workRoot / std::format("artist{:02}", i % 20) / std::format("album{:03}", i);
                if (folders.findOrCreateFolderByPath(path) <= 0)
                {
                    report.abort(std::format("Could not create the seed folder {}", pathToString(path)));
                    writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                    return 1;
                }
            }
            const auto rootFolderId = folders.findOrCreateFolderByPath(workRoot);
            if (rootFolderId <= 0)
            {
                report.abort("Could not create the folder the reader watches.");
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }
            report.note(std::format("seeded {} folders under {} (folder id {})", kSeedFolders, pathToString(workRoot), rootFolderId));

            // The two paths that used to take the two mutexes in opposite orders. A reader forces cache
            // builds by invalidating between reads - buildCacheIfNeeded then holds the cache mutex and
            // reaches for the database mutex through its statements - while a writer runs
            // findOrCreateFolderByPath, which holds the database mutex and then wants the cache mutex.
            // Run against the inverted order these two stop each other dead; the test then fails by
            // deadline rather than by assertion, which is why there is one.
            constexpr int kIterations = 300;
            std::atomic<int> readsDone{0};
            std::atomic<int> writesDone{0};
            std::atomic<bool> readerFinished{false};
            std::atomic<bool> writerFinished{false};
            std::atomic<bool> invalidatorFinished{false};
            std::atomic<bool> stopInvalidating{false};
            std::atomic<int> readsThatLostTheRoot{0};
            std::atomic<int> creationsThatFailed{0};
            std::atomic<int> pathsThatChangedId{0};

            std::thread reader{[&]()
                {
                    for (int i = 0; i < kIterations; ++i)
                    {
                        folders.invalidateCache();
                        const auto seen = folders.getAllChildFolders({rootFolderId});
                        std::ignore = seen;
                        if (!folders.getFolderById(rootFolderId).has_value())
                        {
                            ++readsThatLostTheRoot;
                        }
                        ++readsDone;
                    }
                    readerFinished = true;
                }};

            // A third thread doing nothing but invalidating. The window that produced duplicate
            // folder rows is between the cache build inside findOrCreateFolderByPath and the lookup
            // that follows it, and it is a few microseconds wide: the reader above invalidates once
            // per pass and hit it about half the time. This one spins, which is not realistic use but
            // is what makes the check reliable rather than lucky.
            std::thread invalidator{[&]()
                {
                    while (!stopInvalidating)
                    {
                        folders.invalidateCache();
                    }
                    invalidatorFinished = true;
                }};

            std::thread writer{[&]()
                {
                    for (int i = 0; i < kIterations; ++i)
                    {
                        const auto path = workRoot / std::format("artist{:02}", i % 20) / std::format("live{:03}", i);
                        const auto id = folders.findOrCreateFolderByPath(path);
                        if (id <= 0)
                        {
                            ++creationsThatFailed;
                        }
                        else if (folders.findOrCreateFolderByPath(path) != id)
                        {
                            // The same path twice must be the same row, whatever the reader is doing to
                            // the cache in between.
                            ++pathsThatChangedId;
                        }
                        ++writesDone;
                    }
                    writerFinished = true;
                }};

            // Generous: this is a deadline for a hang, not a performance assertion. The work itself is
            // hundreds of small statements and takes a fraction of it.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
            while ((!readerFinished || !writerFinished) && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
            }

            const bool finished = readerFinished && writerFinished;
            report.check(finished,
                std::format("the cache reader and the folder writer both finished ({}/{} reads, {}/{} writes)",
                    readsDone.load(),
                    kIterations,
                    writesDone.load(),
                    kIterations));

            // Told to stop either way, though on the failure path below nothing waits for it.
            stopInvalidating = true;

            if (!finished)
            {
                report.abort("Timed out. Two threads holding one mutex each and waiting for the other is what this looks like.");
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);

                // Out, without unwinding. There is no safe way back from here: a thread stuck on a mutex
                // never returns, so it can be neither joined nor left behind - joining hangs the run,
                // and returning destroys the state these threads hold references to and then tears down
                // the folder database they are standing in. The report is written and the log flushed
                // above, which is everything this run had to say.
                spdlog::error("[SelfTest] Folder cache test timed out; leaving the process without unwinding.");
                spdlog::default_logger()->flush();
                std::_Exit(1);
            }

            reader.join();
            writer.join();
            invalidator.join();
            report.check(invalidatorFinished, "the invalidator came back too");

            report.check(creationsThatFailed == 0,
                std::format("every folder the writer asked for was created ({} failed)", creationsThatFailed.load()));
            report.check(pathsThatChangedId == 0,
                std::format("the same path always came back as the same row ({} did not)", pathsThatChangedId.load()));
            // A check since #36: an accessor reads under the lock that saw the cache valid, so an
            // invalidation can no longer land between the build and the read.
            report.check(readsThatLostTheRoot == 0,
                std::format("#36: no read found the cache emptied under it ({} of {} did)", readsThatLostTheRoot.load(), kIterations));

            // #36 again, with the odds in the defect's favour. The pass above invalidates once per read and
            // rebuilds before reading, so the gap between an accessor's build and its read was rarely hit
            // there. Here the readers only read, several at once, while one thread does nothing but empty
            // the cache: every read that finds it empty rebuilds it and then reads, which is the gap.
            {
                constexpr int kReaders = 4;
                std::atomic<bool> stop{false};
                std::atomic<long long> reads{0};
                std::atomic<long long> misses{0};
                std::thread emptier{[&]()
                    {
                        while (!stop)
                        {
                            folders.invalidateCache();
                        }
                    }};
                const auto ancestors = folders.getParentSet(rootFolderId).size();
                report.check(ancestors > 1, std::format("#36: the watched folder has ancestors in the cache, so a miss is visible ({} in its parent set)", ancestors));
                // Taken after the setup above, so the readers get their full two seconds however long it took.
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                std::vector<std::thread> readers;
                for (int r = 0; r < kReaders; ++r)
                {
                    readers.emplace_back([&]()
                        {
                            while (std::chrono::steady_clock::now() < until)
                            {
                                misses += folders.getFolderById(rootFolderId).has_value() ? 0 : 1;
                                // The starting id is always in the set; on a miss the walk finds none of its ancestors.
                                misses += folders.getParentSet(rootFolderId).size() > 1 ? 0 : 1;
                                reads += 2;
                            }
                        });
                }
                for (auto &reader : readers)
                {
                    reader.join();
                }
                stop = true;
                emptier.join();
                report.check(reads > 0 && misses == 0,
                    std::format("#36: reads racing a thread that empties the cache never find a folder missing ({} of {} did)", misses.load(), reads.load()));
            }

            // The cache has to agree with the database afterwards, or the locking is right and the
            // bookkeeping is not.
            folders.invalidateCache();
            const auto rebuiltCount = folders.getAllChildFolders({rootFolderId}).size();
            report.check(rebuiltCount > static_cast<size_t>(kSeedFolders),
                std::format("a rebuilt cache holds the seeded folders and the ones written during the run (found {})", rebuiltCount));


            // --- What removeEmptyFolders deletes, and what it must not ---
            //
            // A destructive path, and the one whose phases were rearranged to get the lock order right,
            // so it gets exercised rather than reasoned about. It deletes every folder with no tracks
            // under it, which is why it runs at the end: the folders seeded above are all empty.
            const auto usedRoot = selfTestRoot / "foldercache-used";
            const auto usedAlbum = usedRoot / "deep" / "album";
            std::error_code removalEc;
            std::filesystem::create_directories(usedAlbum, removalEc);
            if (removalEc)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(usedAlbum), removalEc.message()));
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }
            if (!writeSilentWav(usedAlbum / "keep.wav", static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000)))
            {
                report.abort("Could not write the fixture the surviving folder is built on.");
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }

            auto &trackDb = theTrackLibrary.getTrackDatabase();
            if (!trackDb.getLibraryRootManager().addRoot(pathToString(usedRoot)).has_value())
            {
                report.abort("Could not add the used-folder library as a root.");
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }
            const auto usedRootId = folders.findOrCreateFolderByPath(usedRoot);
            if (usedRootId <= 0 || !runScan({usedRootId}, false, report, "used-folder discovery"))
            {
                report.abort("Could not discover the used-folder library.");
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }

            // The three that must survive - the folder holding the track and both its ancestors - and
            // one sibling with nothing in it, which must not.
            const auto albumId = folders.findOrCreateFolderByPath(usedAlbum);
            const auto deepId = folders.findOrCreateFolderByPath(usedRoot / "deep");
            const auto emptySiblingId = folders.findOrCreateFolderByPath(usedRoot / "deep" / "nothing-here");
            if (albumId <= 0 || deepId <= 0 || emptySiblingId <= 0)
            {
                report.abort("Could not resolve the folders the removal check is about.");
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }

            report.check(folders.removeEmptyFolders(), "removeEmptyFolders reports success");

            // By id, not by path: findOrCreateFolderByPath would put a deleted folder straight back.
            report.check(folders.getFolderById(albumId).has_value(),
                std::format("the folder holding a track survived (id {})", albumId));
            report.check(folders.getFolderById(deepId).has_value(),
                std::format("its ancestor survived (id {})", deepId));
            report.check(folders.getFolderById(usedRootId).has_value(),
                std::format("the library root above it survived (id {})", usedRootId));
            report.check(!folders.getFolderById(emptySiblingId).has_value(),
                std::format("the empty sibling is gone (id {})", emptySiblingId));
            report.check(!folders.getFolderById(rootFolderId).has_value(),
                std::format("so are the empty folders this suite seeded (id {})", rootFolderId));

            // --- A path the cache does not know, but the table does ---
            //
            // The schema says one Folders row per path since v31, so the insert findOrCreateFolderByPath
            // falls back on can now be refused - and it is refused exactly when the cache it just
            // consulted is out of date. Reporting that as "could not create the folder" would leave a
            // scan unable to place any track in the folder while the row it needed sat in the table.
            //
            // Staged over a second connection, because nothing reachable through this interface can
            // produce a cache that is valid and missing a row - which is the whole point of the index.
            // Its own database, since it deliberately writes behind a live cache's back.
            {
                const auto stagedDbPath = selfTestRoot / "foldercache-staged" / "jucyaudio.db";
                std::filesystem::remove_all(stagedDbPath.parent_path(), removalEc);
                std::filesystem::create_directories(stagedDbPath.parent_path(), removalEc);
                if (removalEc)
                {
                    report.abort(std::format("Could not create {}: {}", pathToString(stagedDbPath.parent_path()), removalEc.message()));
                    writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                    return 1;
                }

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(stagedDbPath);
                report.check(connected.isOk(), std::format("a scratch database for the staged folder could be created (said: '{}')", connected.errorMessage));
                if (!connected.isOk())
                {
                    writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                    return 1;
                }

                auto &scratchFolders = scratch.getFolderDatabase();
                const auto knownPath = stagedDbPath.parent_path() / "library";
                const auto knownId = scratchFolders.findOrCreateFolderByPath(knownPath);
                report.check(knownId > 0, "the parent of the staged folder is in the cache");

                // A child of it, so the recursion in findOrCreateFolderByPath resolves the parent from
                // the cache and only the child itself reaches the insert.
                const auto stagedPath = knownPath / "staged";
                const auto stagedKey = normalizeForCache(pathToString(stagedPath));
                FolderId stagedId{-1};
                {
                    SqliteDatabase direct;
                    if (!direct.open(pathToString(stagedDbPath)))
                    {
                        report.abort("Could not reopen the scratch database to stage a folder behind its cache.");
                        writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                        return 1;
                    }

                    SqliteStatement insert{direct, "INSERT INTO Folders (parent_id, name, root_path, actual_path) VALUES (?, 'staged', ?, ?);"};
                    const bool staged = insert.isValid() && insert.addParam(knownId) && insert.addParam(stagedKey) &&
                        insert.addParam(pathToString(stagedPath)) && insert.execute();
                    report.check(staged, "a folder row could be written behind the live cache's back");
                    if (!staged)
                    {
                        writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                        return 1;
                    }
                    stagedId = direct.getLastInsertRowId();

                    // The index refuses a second row for that path, which is what makes the recovery
                    // below reachable in the first place.
                    SqliteStatement again{direct, "INSERT INTO Folders (parent_id, name, root_path) VALUES (?, 'staged-again', ?);"};
                    report.check(again.isValid() && again.addParam(knownId) && again.addParam(stagedKey) && !again.execute(),
                        "a second row for a path the table already has is refused");
                }

                report.check(scratchFolders.findOrCreateFolderByPath(stagedPath) == stagedId,
                    std::format("a folder the cache never saw comes back as the row that already exists (id {})", stagedId));
                report.check(scratchFolders.findOrCreateFolderByPath(stagedPath) == stagedId, "and the rebuilt cache agrees");
                report.check(scratchFolders.getFolderById(stagedId).has_value(), "the cache holds it by id too");
            }

            // --- A read that fails must delete nothing ---
            //
            // Everything removeEmptyFolders deletes is decided by what is *absent* from one read of
            // Tracks, so a read that fails or stops partway looks exactly like a library nobody uses.
            // Its own database, its own connection: this deliberately breaks the table the read needs,
            // and doing that to the library the other suites share would be a poor trade for a check.
            const auto brokenDbPath = selfTestRoot / "foldercache-broken" / "jucyaudio.db";
            std::filesystem::remove_all(brokenDbPath.parent_path(), removalEc);
            std::filesystem::create_directories(brokenDbPath.parent_path(), removalEc);
            if (removalEc)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(brokenDbPath.parent_path()), removalEc.message()));
                writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                return 1;
            }

            {
                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(brokenDbPath);
                report.check(connected.isOk(), std::format("a scratch database could be created (said: '{}')", connected.errorMessage));
                if (!connected.isOk())
                {
                    writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                    return 1;
                }

                auto &scratchFolders = scratch.getFolderDatabase();
                std::vector<FolderId> seeded;
                for (int i = 0; i < 5; ++i)
                {
                    const auto id = scratchFolders.findOrCreateFolderByPath(brokenDbPath.parent_path() / std::format("empty{:02}", i));
                    if (id <= 0)
                    {
                        report.abort("Could not seed the scratch database with folders.");
                        writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                        return 1;
                    }
                    seeded.push_back(id);
                }

                // Counted in the database rather than through the cache. With a broken Tracks the cache
                // cannot be rebuilt at all, so a cache-based count would drop to zero whether the rows
                // were deleted or not - it would report a refusal that never happened as a success.
                const auto countFolderRows = [&brokenDbPath, &report]() -> int64_t
                {
                    SqliteDatabase counter;
                    if (!counter.open(pathToString(brokenDbPath)))
                    {
                        report.abort("Could not reopen the scratch database to count its folders.");
                        return -1;
                    }
                    SqliteStatement stmt{counter, "SELECT COUNT(*) FROM Folders"};
                    return (stmt.isValid() && stmt.getNextResult()) ? stmt.getInt64(0) : -1;
                };

                // Built while Tracks still answers, and not invalidated afterwards: removeEmptyFolders
                // takes its list of candidates from the cache as it finds it, so an empty cache would
                // leave it nothing to delete and every check below would pass without proving anything.
                report.check(scratchFolders.getFolderById(seeded.front()).has_value(), "the scratch folder cache is built and holds the seeded folders");

                const auto folderRowsBefore = countFolderRows();
                report.check(folderRowsBefore >= static_cast<int64_t>(seeded.size()),
                    std::format("the scratch database holds the {} empty folders and their parents ({} rows)", seeded.size(), folderRowsBefore));

                // A Tracks that answers one row and then fails, over a second connection so the schema
                // change is committed before the folder database reads it. abs() of the most negative
                // integer is a runtime error in SQLite, not a parse error, so the failure lands in the
                // middle of the read rather than when it is prepared - the partial read this is about.
                {
                    SqliteDatabase saboteur;
                    if (!saboteur.open(pathToString(brokenDbPath)))
                    {
                        report.abort("Could not reopen the scratch database to break its Tracks table.");
                        writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                        return 1;
                    }
                    const bool broken = saboteur.execute("DROP TABLE Tracks;") &&
                        saboteur.execute("CREATE VIEW Tracks (folder_id, track_id) AS "
                                         "SELECT 1, 1 UNION ALL SELECT abs(-9223372036854775807 - 1), 2;");
                    report.check(broken, "the scratch Tracks was replaced by one that fails halfway through a read");
                    if (!broken)
                    {
                        writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                        return 1;
                    }
                }

                report.check(!scratchFolders.removeEmptyFolders(), "removeEmptyFolders refuses when the read of the folders in use fails");
                report.check(countFolderRows() == folderRowsBefore,
                    std::format("it deleted no folder it could not prove was unused ({} rows before, {} after)",
                        folderRowsBefore,
                        countFolderRows()));

                // And a Tracks that is not there at all. Worth its own case even though it lands in the
                // same check: sqlite3_prepare_v2 re-prepares a statement when the schema has changed, so
                // a table that has since been dropped is reported when the statement is stepped and not
                // when it is prepared. Reading the missing table is a runtime failure, not a syntax one.
                {
                    SqliteDatabase saboteur;
                    if (!saboteur.open(pathToString(brokenDbPath)) || !saboteur.execute("DROP VIEW Tracks;"))
                    {
                        report.abort("Could not remove the scratch Tracks view.");
                        writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
                        return 1;
                    }
                }

                report.check(!scratchFolders.removeEmptyFolders(), "removeEmptyFolders refuses when the table it reads is gone");
                report.check(countFolderRows() == folderRowsBefore,
                    std::format("it deleted nothing then either ({} rows)", countFolderRows()));

                // --- What a caller can now find out about a cache that did not build ---
                //
                // Tracks is gone at this point, so a rebuild fails at the read that fills the track
                // pass. The cache has to be invalidated first: removeEmptyFolders refused before it
                // committed, so it never invalidated anything, and the cache built when these folders
                // were seeded is still marked valid. Without this the fast path at the top of
                // buildCacheIfNeeded returns the old good cache and none of the checks below mean
                // anything - which is exactly what they did on the first run of this test.
                scratchFolders.invalidateCache();
                //
                // The old shape of this was that nobody could tell. buildCacheIfNeeded returned bool
                // and all eight call sites dropped it, initialize() returned void, and every accessor
                // answered out of whatever the maps held when the read gave up - so a folder came back
                // from a build that failed exactly as it does from one that worked.
                {
                    const auto cacheResult = scratchFolders.initialize();
                    report.check(!cacheResult.isOk(), "initialize() reports a folder cache that could not be built");
                    report.check(!cacheResult.errorMessage.empty(),
                        std::format("and says what went wrong rather than only that it did ('{}')", cacheResult.errorMessage));

                    std::unordered_set<FolderId> reported;
                    const auto walkResult = scratchFolders.getAllChildFolders(seeded, reported);
                    report.check(!walkResult.isOk(), "the reporting form of getAllChildFolders says the tree it walked was partial");

                    // Deliberately still answering. The point of the pair is that a caller who wants to
                    // show what could be read still can, and only the caller who must not act on a
                    // partial tree refuses - the same bargain ITrackDatabase::getTracks strikes.
                    const auto quiet = scratchFolders.getAllChildFolders(seeded);
                    report.check(quiet.size() == reported.size(),
                        std::format("the quiet form answers the same as ever, status and all ({} folder(s) either way)", quiet.size()));
                }

                // --- And the caller that must not act on it ---
                //
                // What a short scope actually costs, stated carefully, because the obvious guess is
                // wrong and this check is only worth what its reasoning is. existingTrackCache holds
                // the tracks the scan has in scope; every file found on disk is erased from it, and
                // whatever is left at the end is treated as gone. So a scope that is too short means
                // FEWER tracks in that cache, fewer leftovers, and therefore LESS deletion - it
                // under-reports rather than destroys. A scan on a partial tree does not lose data; it
                // returns true having examined a subset of the library and told nobody.
                //
                // That is what the guard buys and all it buys: the difference between a scan that
                // admits it could not determine its scope and one that reports success for work it did
                // not do. The genuinely destructive cousin - a root that could not be walked, whose
                // tracks DO reach the leftovers because the scope query does not care whether the disk
                // is plugged in - is a different defect and is tracked as issue #42.
                //
                // Both directions are checked, because a guard that refuses everything would pass the
                // first one on its own.
                {
                    std::atomic<bool> neverCancel{false};
                    // A real folder id rather than an empty list, so the scope query has something to
                    // resolve and the assertion below is about a scope that was actually asked for.
                    const auto runScan = [&neverCancel](ITrackDatabase &db, const std::vector<FolderId> &scope)
                    {
                        TrackScanner scanner{db};
                        return scanner.scan(scope, false, true, nullptr, nullptr, &neverCancel);
                    };

                    report.check(!runScan(scratch, seeded), "a scan refuses a scope it could not determine rather than reporting success for a subset");

                    // The control, on its own database. This one's Tracks was dropped outright rather
                    // than renamed, so there is nothing here to repair - and a check that only ever sees
                    // the broken case would pass just as well against a guard that refused everything.
                    {
                        const auto healthyDbPath = selfTestRoot / "foldercache-healthy" / "jucyaudio.db";
                        std::error_code healthyEc;
                        std::filesystem::remove_all(healthyDbPath.parent_path(), healthyEc);
                        std::filesystem::create_directories(healthyDbPath.parent_path(), healthyEc);

                        SqliteTrackDatabase healthy;
                        const auto healthyConnected = healthy.connect(healthyDbPath);
                        report.check(healthyConnected.isOk(),
                            std::format("a database whose reads all work could be created (said: '{}')", healthyConnected.errorMessage));

                        if (healthyConnected.isOk())
                        {
                            report.check(healthy.getFolderDatabase().initialize().isOk(), "its folder cache builds");
                            // Its own folder, so this scan resolves a non-empty scope too and the two
                            // halves differ only in whether the cache behind them could be built.
                            const auto healthyFolder = healthy.getFolderDatabase().findOrCreateFolderByPath(healthyDbPath.parent_path() / "one");
                            report.check(healthyFolder > 0, std::format("a folder could be created in it (id {})", healthyFolder));
                            // With the setting as it is, offline tracks hidden or not: a scan does not read through
                            // the views' offline filter (#184), so it does not need the temp table that filter names,
                            // which this library does not have.
                            report.check(runScan(healthy, {healthyFolder}),
                                "and the same scan runs against it, so the refusal is the broken cache and not scanning as such");
                        }
                    }
                }
            }

            // How a sabotaged read actually ended, asked of the exact query the cache runs.
            //
            // Every check below rests on the induced failure being *partial* - rows and then an error.
            // A total failure is a different case and a much weaker one: the album pass never learns a
            // folder id from it, so it invents nothing, and a check that could not tell the two apart
            // would stay green with the guard removed. That is not hypothetical here. The obvious
            // sabotage, the UNION ALL view the timeline suite uses, is a total failure against the
            // track query, because a UNION ALL view cannot be answered from an index and SQLite sorts -
            // which consumes every row before handing over the first.
            //
            // So the shape is asserted rather than assumed, and asserted against the production SQL, so
            // that a planner that stops streaming one day is reported here instead of quietly making
            // these checks vacuous.
            struct ReadPrefix
            {
                int64_t rows{0};
                bool prepared{false};
                bool failed{false};
            };

            const auto prefixOf = [](const std::filesystem::path &dbPath, const char *sql)
            {
                ReadPrefix result;
                SqliteDatabase probe;
                if (!probe.open(pathToString(dbPath)))
                {
                    return result;
                }
                SqliteStatement stmt{probe, sql};
                result.prepared = stmt.isValid();
                if (!result.prepared)
                {
                    return result;
                }
                while (stmt.getNextResult())
                {
                    ++result.rows;
                }
                result.failed = stmt.hasError();
                return result;
            };

            // --- A folder's track count includes every folder below it, at every depth (#73) ---
            //
            // The cache build adds each folder's tracks to the folder and to every ancestor, walking parent ids. Three
            // levels, with a track directly in a middle folder as well as in its children.
            {
                const auto depthRoot = selfTestRoot / "foldercache-depth";
                std::error_code depthEc;
                std::filesystem::remove_all(depthRoot, depthEc);
                std::filesystem::create_directories(depthRoot, depthEc);

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(depthRoot / "jucyaudio.db");
                std::string counts;
                if (connected.isOk())
                {
                    bool seeded = false;
                    {
                        SqliteDatabase seed;
                        seeded = seed.open(pathToString(depthRoot / "jucyaudio.db")) &&
                                 seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES "
                                              "(1, NULL, 'r', 'c:\\r'), (2, 1, 'a', 'c:\\r\\a'), (3, 1, 'b', 'c:\\r\\b'), "
                                              "(4, 2, 'a1', 'c:\\r\\a\\a1'), (5, 2, 'a2', 'c:\\r\\a\\a2'), (6, 3, 'b1', 'c:\\r\\b\\b1');") &&
                                 seed.execute("INSERT INTO Tracks (folder_id, filename) VALUES "
                                              "(4, 'x1.mp3'), (4, 'x2.mp3'), (5, 'y1.mp3'), (5, 'y2.mp3'), (5, 'y3.mp3'), "
                                              "(6, 'z1.mp3'), (2, 'w1.mp3');");
                    }
                    auto &depthFolders = scratch.getFolderDatabase();
                    depthFolders.invalidateCache();
                    for (FolderId id = 1; seeded && id <= 6; ++id)
                    {
                        const auto info = depthFolders.getFolderById(id);
                        counts += std::format("{}{}:{}", counts.empty() ? "" : " ", id, info ? info->trackCount : -99);
                    }
                }
                scratch.close();
                report.check(counts == "1:7 2:6 3:1 4:2 5:3 6:1",
                    std::format("#73: a folder's track count includes the tracks of every folder below it, at every depth (folder:count "
                                "'{}', expected '1:7 2:6 3:1 4:2 5:3 6:1'; said '{}')",
                        counts,
                        connected.errorMessage));
            }

            // --- A folder's first track counts when the album pass decides whether it qualifies (#215) ---
            //
            // The row that starts a folder only reset the pass's state, so a two-track folder got an album
            // from its second track alone, whatever the first one said. A folder of one track still gets no
            // album (your rule). Its own database, because it writes Albums.
            {
                const auto firstRowRoot = selfTestRoot / "foldercache-firstrow";
                const auto firstRowDb = firstRowRoot / "jucyaudio.db";
                std::error_code firstRowEc;
                std::filesystem::remove_all(firstRowRoot, firstRowEc);
                std::filesystem::create_directories(firstRowRoot, firstRowEc);

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(firstRowDb);
                report.check(connected.isOk(), std::format("#215: a scratch database could be created (said: '{}')", connected.errorMessage));
                if (connected.isOk())
                {
                    // 1: the first track names another artist. 2: both agree. 3: one track. 4: the first track has
                    // no album title. 5: one track, in the last folder read, which the check after the loop decides.
                    // Filenames in index order (idx_tracks_parent_filename decides the row order).
                    bool seeded = false;
                    {
                        SqliteDatabase seed;
                        seeded = seed.open(pathToString(firstRowDb)) &&
                                 seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES "
                                              "(1, NULL, 'f1', 'c:\\f1'), (2, NULL, 'f2', 'c:\\f2'), (3, NULL, 'f3', 'c:\\f3'), "
                                              "(4, NULL, 'f4', 'c:\\f4'), (5, NULL, 'f5', 'c:\\f5');") &&
                                 seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                              "(1, 1, 'a1.mp3', 'Other Artist', 'Album One'), (2, 1, 'a2.mp3', 'Artist One', 'Album One'), "
                                              "(3, 2, 'b1.mp3', 'Artist Two', 'Album Two'), (4, 2, 'b2.mp3', 'Artist Two', 'Album Two'), "
                                              "(5, 3, 'c1.mp3', 'Artist Three', 'Album Three'), "
                                              "(6, 4, 'd1.mp3', 'Artist Four', ''), (7, 4, 'd2.mp3', 'Artist Four', 'Album Four'), "
                                              "(8, 5, 'e1.mp3', 'Artist Five', 'Album Five');");
                    }
                    const bool passed = seeded && scratch.getFolderDatabase().discoverAlbums();
                    std::string albumFolders;
                    {
                        SqliteDatabase reader;
                        if (reader.open(pathToString(firstRowDb)))
                        {
                            SqliteStatement stmt{reader, "SELECT folder_id FROM Albums ORDER BY folder_id;"};
                            while (stmt.isValid() && stmt.getNextResult())
                            {
                                albumFolders += std::format("{}{}", albumFolders.empty() ? "" : ",", stmt.getInt64(0));
                            }
                        }
                    }
                    report.check(passed && albumFolders == "2",
                        std::format("#215: the album pass checks a folder's first track too: only the folder whose two tracks agree "
                                    "gets an album, not one whose first track disagrees, has no album title, or is its only track, the last folder included "
                                    "(seeded: {}, pass: {}, albums in folder(s): '{}', expected '2')",
                            seeded,
                            passed,
                            albumFolders));
                }
            }

            // --- A cache build that could not read the tracks invents no album ---
            //
            // The album pass decides a folder's album from the tracks it has seen so far, and it only
            // learns a folder is finished when a row for the next one arrives. So a read that stops
            // part way has seen a prefix, the last folder is still pending, and the block after the
            // loop used to add it and the transaction below used to write it - neither having asked
            // whether the read finished. The track that would have disqualified the folder was simply
            // never reached.
            //
            // That row outlives everything. A wrong track count is corrected by the next rebuild; a
            // wrong Albums row is not, because the rebuild finds an album already there and leaves it
            // alone. Nothing deletes it.
            //
            // Its own database, because it renames Tracks and would write Albums.
            {
                const auto readFailRoot = selfTestRoot / "foldercache-readfail";
                const auto readFailDb = readFailRoot / "jucyaudio.db";
                std::error_code readFailEc;
                std::filesystem::remove_all(readFailRoot, readFailEc);
                std::filesystem::create_directories(readFailRoot, readFailEc);

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(readFailDb);
                report.check(connected.isOk(), std::format("a scratch database for the failed read could be created (said: '{}')", connected.errorMessage));

                if (connected.isOk())
                {
                    auto &folders = scratch.getFolderDatabase();

                    const auto albumCount = [&](const char *what)
                    {
                        SqliteDatabase counter;
                        if (!counter.open(pathToString(readFailDb)))
                        {
                            report.check(false, std::format("the albums could be counted {}", what));
                            return -1LL;
                        }
                        SqliteStatement stmt{counter, "SELECT COUNT(*) FROM Albums;"};
                        return (stmt.isValid() && stmt.getNextResult()) ? stmt.getInt64(0) : -1LL;
                    };

                    // One folder, four tracks, and the fourth is the one that disqualifies it: three
                    // tracks agree on artist and album, the fourth names a different artist. So a
                    // complete read must create no album at all, and a read that stops before the
                    // fourth row sees a folder that looks like one album.
                    //
                    // Filenames in index order, because ORDER BY folder_id is answered from
                    // idx_tracks_parent_filename and that decides which rows arrive first.
                    {
                        SqliteDatabase seed;
                        const bool seeded = seed.open(pathToString(readFailDb)) &&
                            seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'aged', 'c:\\aged');") &&
                            seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                         "(1, 1, 'a1.mp3', 'Aged Artist', 'Aged Album'), "
                                         "(2, 1, 'a2.mp3', 'Aged Artist', 'Aged Album'), "
                                         "(3, 1, 'a3.mp3', 'Aged Artist', 'Aged Album'), "
                                         "(4, 1, 'a4.mp3', 'Other Artist', 'Aged Album');");
                        report.check(seeded, std::format("the folder and its four tracks could be seeded (said: '{}')", seed.getLastError()));
                    }

                    // The complete read first, so that "no album" below means the read was refused
                    // rather than that this fixture never had an album in it to invent.
                    report.check(folders.discoverAlbums(), "the album pass over four tracks that disagree runs to the end");
                    report.check(albumCount("after a complete read") == 0,
                        std::format("a complete read of four tracks that disagree creates no album ({} albums)", albumCount("after a complete read")));

                    // Tracks becomes a view that answers with part of itself and then raises. abs() of
                    // the most negative integer is a runtime error, so it lands mid-read rather than
                    // when the statement is prepared.
                    //
                    // A simple view with the error in its WHERE, not the UNION ALL form the timeline
                    // suite uses: this query has an ORDER BY, and a UNION ALL view cannot be answered
                    // from the index, so SQLite sorts - which consumes every row, and the error then
                    // arrives before the first one is handed over. That would be a total failure, and
                    // a total failure invents nothing, because the pass never learns a folder id. The
                    // flattened form streams through idx_tracks_parent_filename and fails partway,
                    // which is the case the fix is about.
                    {
                        SqliteDatabase saboteur;
                        const bool broken = saboteur.open(pathToString(readFailDb)) &&
                            saboteur.execute("PRAGMA legacy_alter_table=ON;") &&
                            saboteur.execute("ALTER TABLE Tracks RENAME TO Tracks_real;") &&
                            saboteur.execute("CREATE VIEW Tracks AS SELECT * FROM Tracks_real "
                                             "WHERE (CASE WHEN track_id >= 4 THEN abs(-9223372036854775807 - 1) ELSE 1 END) = 1;");
                        report.check(broken, "Tracks was replaced by one that answers with part of itself and then fails");
                    }

                    {
                        const auto prefix = prefixOf(readFailDb,
                            "SELECT folder_id, COALESCE(artist_name, ''), COALESCE(album_title, '') FROM Tracks ORDER BY folder_ID ASC");
                        report.check(prefix.prepared && prefix.rows > 0 && prefix.failed,
                            std::format("the track read really does answer and then fail - {} row(s), prepared={}, failed={}",
                                prefix.rows,
                                prefix.prepared,
                                prefix.failed));
                    }

                    report.check(!folders.discoverAlbums(), "the album pass reports a track read that stopped partway");

                    // The cache build reads Tracks too, for the counts, and a count that stopped partway must
                    // not leave a cache marked valid with folders short of tracks.
                    folders.invalidateCache();
                    report.check(!folders.initialize().isOk(), "#73: a cache build whose track count stopped partway reports that it could not be built");

                    const auto afterFailure = albumCount("after a failed read");
                    report.check(afterFailure == 0,
                        std::format("a read that stopped partway writes no album from the folder it never finished ({} albums)", afterFailure));

                    // And the cache still works once the table is back, so what the fix refuses is the
                    // failed read and not the folder.
                    {
                        SqliteDatabase repair;
                        const bool restored = repair.open(pathToString(readFailDb)) && repair.execute("PRAGMA legacy_alter_table=ON;") &&
                            repair.execute("DROP VIEW Tracks;") && repair.execute("ALTER TABLE Tracks_real RENAME TO Tracks;");
                        report.check(restored, "Tracks was put back");
                    }

                    folders.invalidateCache();
                    const auto recovered = folders.getFolderById(1);
                    report.check(recovered.has_value() && recovered->folderId == 1, "the folder reads back once its tracks can be read again");
                    report.check(folders.discoverAlbums(), "the album pass runs to the end again once the tracks can be read");
                    report.check(albumCount("after the repair") == 0, "and the complete read still creates no album");
                }
            }

            // --- And a cache build that could not read the albums invents no album either ---
            //
            // The other direction, and it writes. What Albums already holds decides what the pass may
            // add: a folder whose existing album does not describe its tracks is left alone, and a
            // folder with no album at all gets one. A read that stops before a folder's row cannot
            // tell those apart, so it takes the second branch and writes an album the complete read
            // would have suppressed.
            //
            // The unique index on (title, folder_id) does not stand in the way, which is the point of
            // the shape below: the invented album carries the tracks' title, the existing one carries
            // a different title, so the index permits both and the folder ends up with two.
            //
            // Its own database again, and Tracks is left alone here - this failure is in the Albums
            // read, and mixing the two would not say which guard refused the build.
            {
                const auto albumFailRoot = selfTestRoot / "foldercache-albumfail";
                const auto albumFailDb = albumFailRoot / "jucyaudio.db";
                std::error_code albumEc;
                std::filesystem::remove_all(albumFailRoot, albumEc);
                std::filesystem::create_directories(albumFailRoot, albumEc);

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(albumFailDb);
                report.check(connected.isOk(),
                    std::format("a scratch database for the failed album read could be created (said: '{}')", connected.errorMessage));

                if (connected.isOk())
                {
                    auto &folders = scratch.getFolderDatabase();

                    // Counted from the real table, because Albums becomes a view below.
                    const auto albumCount = [&](const char *table)
                    {
                        SqliteDatabase counter;
                        if (!counter.open(pathToString(albumFailDb)))
                        {
                            return -1LL;
                        }
                        SqliteStatement stmt{counter, std::format("SELECT COUNT(*) FROM {};", table)};
                        return (stmt.isValid() && stmt.getNextResult()) ? stmt.getInt64(0) : -1LL;
                    };

                    {
                        SqliteDatabase seed;
                        const bool seeded = seed.open(pathToString(albumFailDb)) &&
                            seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES "
                                         "(1, NULL, 'aged', 'c:\\aged'), (2, NULL, 'other', 'c:\\other'), (3, NULL, 'third', 'c:\\third');") &&
                            // Two tracks, agreeing, so the folder qualifies for an album at all.
                            seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                         "(1, 1, 'a1.mp3', 'Aged Artist', 'Aged Album'), "
                                         "(2, 1, 'a2.mp3', 'Aged Artist', 'Aged Album');") &&
                            // Folder 1's album names something else, so a complete read suppresses any
                            // new one. It is last, so the rows before it are the prefix the sabotaged
                            // read gets through before failing.
                            seed.execute("INSERT INTO Albums (album_id, album_artist, title, folder_id) VALUES "
                                         "(1, 'Other One', 'Album One', 2), "
                                         "(2, 'Other Two', 'Album Two', 3), "
                                         "(3, 'Someone Else', 'Something Else', 1);");
                        report.check(seeded, std::format("the folders, tracks and albums could be seeded (said: '{}')", seed.getLastError()));
                    }

                    report.check(folders.discoverAlbums(), "the album pass over a folder whose album says something else runs to the end");
                    report.check(albumCount("Albums") == 3,
                        std::format("a complete read leaves the folder whose album says something else alone ({} albums)", albumCount("Albums")));

                    // Albums answers with part of itself and then raises, the same flattened-view trick
                    // the track sabotage uses. The INSTEAD OF trigger keeps the write working: without
                    // it the build's INSERT would fail against a view, and a build that failed to write
                    // would look like a build that declined to - which is the distinction being tested.
                    {
                        SqliteDatabase saboteur;
                        const bool broken = saboteur.open(pathToString(albumFailDb)) &&
                            saboteur.execute("PRAGMA legacy_alter_table=ON;") &&
                            saboteur.execute("ALTER TABLE Albums RENAME TO Albums_real;") &&
                            saboteur.execute("CREATE VIEW Albums AS SELECT * FROM Albums_real "
                                             "WHERE (CASE WHEN album_id >= 3 THEN abs(-9223372036854775807 - 1) ELSE 1 END) = 1;") &&
                            saboteur.execute("CREATE TRIGGER albums_insert INSTEAD OF INSERT ON Albums BEGIN "
                                             "INSERT INTO Albums_real (album_artist, title, folder_id) "
                                             "VALUES (new.album_artist, new.title, new.folder_id); END;");
                        report.check(broken, "Albums was replaced by one that answers with part of itself and then fails");
                    }

                    {
                        const auto prefix = prefixOf(albumFailDb, "SELECT album_id, album_artist, title, folder_id FROM Albums");
                        report.check(prefix.prepared && prefix.rows > 0 && prefix.failed,
                            std::format("the album read really does answer and then fail - {} row(s), prepared={}, failed={}",
                                prefix.rows,
                                prefix.prepared,
                                prefix.failed));
                    }

                    report.check(!folders.discoverAlbums(), "the album pass reports an album read that stopped partway");

                    const auto afterFailure = albumCount("Albums_real");
                    report.check(afterFailure == 3,
                        std::format("a read that stopped partway writes no album for a folder it never saw the album of ({} albums)", afterFailure));

                    {
                        SqliteDatabase repair;
                        const bool restored = repair.open(pathToString(albumFailDb)) && repair.execute("PRAGMA legacy_alter_table=ON;") &&
                            repair.execute("DROP TRIGGER albums_insert;") && repair.execute("DROP VIEW Albums;") &&
                            repair.execute("ALTER TABLE Albums_real RENAME TO Albums;");
                        report.check(restored, "Albums was put back");
                    }

                    folders.invalidateCache();
                    const auto recovered = folders.getFolderById(1);
                    report.check(recovered.has_value() && recovered->folderId == 1, "the folder reads back once its albums can be read again");
                    report.check(folders.discoverAlbums(), "the album pass runs to the end again once the albums can be read");
                    report.check(albumCount("Albums") == 3, "and the complete read still leaves that folder alone");
                }
            }

            // --- Building the folder cache writes no album, and a scan runs the album pass (#73) ---
            //
            // The album pass left the cache build so that startup does not wait for it. What it got from
            // running with every rebuild - albums for the tracks a scan added, in the same session - it
            // now gets from the scanner calling it. Both halves are checked: a build that still wrote
            // albums would put the pass back in front of the main window, and a scanner that stopped
            // calling it would leave new albums until the next start.
            {
                const auto discoveryRoot = selfTestRoot / "foldercache-discovery";
                const auto discoveryDb = discoveryRoot / "jucyaudio.db";
                std::error_code discoveryEc;
                std::filesystem::remove_all(discoveryRoot, discoveryEc);
                std::filesystem::create_directories(discoveryRoot / "scanned", discoveryEc);

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(discoveryDb);
                report.check(connected.isOk(), std::format("#73: a scratch database for the album pass could be created (said: '{}')", connected.errorMessage));

                if (connected.isOk())
                {
                    const auto albumCount = [&discoveryDb]
                    {
                        SqliteDatabase counter;
                        if (!counter.open(pathToString(discoveryDb)))
                        {
                            return -1LL;
                        }
                        SqliteStatement stmt{counter, "SELECT COUNT(*) FROM Albums;"};
                        return (stmt.isValid() && stmt.getNextResult()) ? stmt.getInt64(0) : -1LL;
                    };

                    // Two tracks in folder 1 naming one artist and one album, which the pass turns into an
                    // album. Seeded rather than scanned, because a silent WAV has no tags, and outside the
                    // scope of the scan below, so that scan leaves them alone.
                    {
                        SqliteDatabase seed;
                        const bool seeded =
                            seed.open(pathToString(discoveryDb)) &&
                            seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'seeded', 'c:\\seeded');") &&
                            seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                         "(1, 1, 'a1.mp3', 'Seed Artist', 'Seed Album'), "
                                         "(2, 1, 'a2.mp3', 'Seed Artist', 'Seed Album');");
                        report.check(seeded, std::format("#73: a folder with two tracks of one album could be seeded (said: '{}')", seed.getLastError()));
                    }

                    auto &folders = scratch.getFolderDatabase();
                    folders.invalidateCache();
                    const auto seededFolder = folders.getFolderById(1);
                    report.check(seededFolder.has_value() && seededFolder->trackCount == 2,
                        std::format(
                            "#73: the cache build counts the folder's two tracks (says {})", seededFolder.has_value() ? seededFolder->trackCount : -99));
                    const auto afterBuild = albumCount();
                    report.check(afterBuild == 0, std::format("#73: and writes no album for them ({} albums)", afterBuild));

                    const auto scannedId = folders.findOrCreateFolderByPath(discoveryRoot / "scanned");
                    std::atomic<bool> neverCancel{false};
                    TrackScanner scanner{scratch};
                    const bool scanned = scannedId > 0 && scanner.scan({scannedId}, false, true, nullptr, nullptr, &neverCancel);
                    report.check(scanned, "#73: a scan of another, empty folder succeeds");
                    const auto afterScan = albumCount();
                    report.check(afterScan == 1, std::format("#73: and the album pass at its end creates the seeded folder's album ({} albums)", afterScan));

                    // --- A commit on another connection between the pass's reads and its writes (round 2) ---
                    //
                    // A restore from backup writes the library through a connection of its own, and the startup
                    // pass can be between its reads and its writes when it commits. The pass must then write
                    // nothing: what it decided describes a library that is no longer there. The gap is reached
                    // through a test hook rather than timing. In the gap, folder 102's second track loses its
                    // album title, so the albums decided before the gap include one that the library no longer
                    // supports.
                    {
                        SqliteDatabase seed;
                        const bool seeded = seed.open(pathToString(discoveryDb)) &&
                                            seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (102, NULL, 'gap', 'c:\\gap');") &&
                                            seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                                         "(103, 102, 'g1.mp3', 'Gap Artist', 'Gap Album'), "
                                                         "(104, 102, 'g2.mp3', 'Gap Artist', 'Gap Album');");
                        report.check(seeded, std::format("#73: a second folder of one album could be seeded (said: '{}')", seed.getLastError()));
                    }
                    auto &sqliteFolders = dynamic_cast<SqliteFolderDatabase &>(folders);
                    bool changedInTheGap = false;
                    SqliteDatabaseTestAccess::setAfterAlbumReads(sqliteFolders,
                        [&]
                        {
                            SqliteDatabase other;
                            changedInTheGap =
                                other.open(pathToString(discoveryDb)) && other.execute("UPDATE Tracks SET album_title = '' WHERE track_id = 104;");
                        });
                    const bool gapPass = folders.discoverAlbums();
                    SqliteDatabaseTestAccess::setAfterAlbumReads(sqliteFolders, {});
                    const auto afterGap = albumCount();
                    report.check(changedInTheGap && !gapPass && afterGap == 1,
                        std::format("#73: a commit between the album pass's reads and its writes makes the pass write nothing (changed: {}, pass said {}, {} "
                                    "albums)",
                            changedInTheGap,
                            gapPass,
                            afterGap));
                    const bool laterPass = folders.discoverAlbums();
                    const auto afterLaterPass = albumCount();
                    report.check(laterPass && afterLaterPass == 1,
                        std::format(
                            "#73: and the next pass decides from the library as it is now, which has no album for that folder ({} albums)", afterLaterPass));

                    // --- Another process holding the write lock (round 2) ---
                    //
                    // The pass holds this connection's mutex, so a wait for the lock would be every other thread's
                    // wait too, and the connection's busy timeout is a minute. The pass's deferred transaction does
                    // not wait: in WAL mode its upgrade to a write fails at once while another connection holds
                    // the lock.
                    {
                        SqliteDatabase seed;
                        const bool seeded =
                            seed.open(pathToString(discoveryDb)) &&
                            seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (103, NULL, 'locked', 'c:\\locked');") &&
                            seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                         "(105, 103, 'l1.mp3', 'Lock Artist', 'Lock Album'), "
                                         "(106, 103, 'l2.mp3', 'Lock Artist', 'Lock Album');");
                        report.check(seeded, std::format("#73: a third folder of one album could be seeded (said: '{}')", seed.getLastError()));
                    }
                    {
                        SqliteDatabase holder;
                        const bool holding = holder.open(pathToString(discoveryDb)) && holder.execute("BEGIN IMMEDIATE;");
                        const auto started = std::chrono::steady_clock::now();
                        const bool lockedPass = folders.discoverAlbums();
                        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
                        std::ignore = holder.execute("ROLLBACK;");
                        report.check(holding && !lockedPass && waited < std::chrono::seconds{10} && albumCount() == 1,
                            std::format("#73: with another connection holding the write lock the pass gives up within seconds and writes nothing "
                                        "(holding: {}, pass said {}, waited {} ms)",
                                holding,
                                lockedPass,
                                waited.count()));
                    }
                    const bool unlockedPass = folders.discoverAlbums();
                    const auto afterUnlocked = albumCount();
                    report.check(unlockedPass && afterUnlocked == 2,
                        std::format("#73: and once the lock is released the next pass writes that folder's album ({} albums)", afterUnlocked));

                    // --- The same on a connection that is not in WAL mode (round 3) ---
                    //
                    // connect() goes on without WAL if it cannot switch, and in rollback-journal mode the pass's
                    // COMMIT waits for every other connection's readers to finish, on the busy handler, holding the
                    // connection mutex. The pass shortens that wait to a second. A second connection holds a read
                    // transaction here.
                    {
                        const auto journalDb = discoveryRoot / "journal.db";
                        {
                            SqliteTrackDatabase creator;
                            std::ignore = creator.connect(journalDb);
                        }
                        SqliteDatabase journal;
                        const bool journalReady =
                            journal.open(pathToString(journalDb)) && journal.execute("PRAGMA journal_mode=DELETE;") &&
                            journal.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'journal', 'c:\\journal');") &&
                            journal.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                            "(1, 1, 'j1.mp3', 'Journal Artist', 'Journal Album'), "
                                            "(2, 1, 'j2.mp3', 'Journal Artist', 'Journal Album');");
                        std::string journalMode{"?"};
                        {
                            SqliteStatement mode{journal, "PRAGMA journal_mode;"};
                            journalMode = mode.isValid() && mode.getNextResult() ? mode.getText(0) : std::string{"?"};
                        }
                        const auto journalAlbums = [&journalDb]
                        {
                            SqliteDatabase counter;
                            if (!counter.open(pathToString(journalDb)))
                            {
                                return -1LL;
                            }
                            SqliteStatement stmt{counter, "SELECT COUNT(*) FROM Albums;"};
                            return (stmt.isValid() && stmt.getNextResult()) ? stmt.getInt64(0) : -1LL;
                        };
                        SqliteFolderDatabase journalFolders{journal};
                        {
                            SqliteDatabase reader;
                            const bool reading =
                                reader.open(pathToString(journalDb)) && reader.execute("BEGIN;") && reader.execute("SELECT COUNT(*) FROM Tracks;");
                            const auto started = std::chrono::steady_clock::now();
                            const bool journalPass = journalFolders.discoverAlbums();
                            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
                            std::ignore = reader.execute("ROLLBACK;");
                            const auto albumsWhileRead = journalAlbums();
                            report.check(
                                journalReady && journalMode == "delete" && reading && !journalPass && waited < std::chrono::seconds{10} && albumsWhileRead == 0,
                                std::format("#73: in rollback-journal mode, with another connection reading, the pass gives up within seconds and "
                                            "writes nothing (mode {}, reading: {}, pass said {}, waited {} ms, {} albums)",
                                    journalMode,
                                    reading,
                                    journalPass,
                                    waited.count(),
                                    albumsWhileRead));
                        }
                        const bool journalPassAfter = journalFolders.discoverAlbums();
                        const auto albumsAfterRead = journalAlbums();
                        report.check(journalPassAfter && albumsAfterRead == 1,
                            std::format("#73: and once the reader is done the next pass writes the album ({} albums)", albumsAfterRead));
                    }
                }
            }

            // --- The scanner's second guard: a root whose folders cannot be determined (#43) ---
            //
            // TrackScanner reads the folder tree twice: once for the scan scope and once per root, for
            // inspectedFolders. The first guard is covered above. The second fires only when the cache goes
            // invalid between the two and then cannot be rebuilt, which is staged here without timing:
            //   - the scanning database's cache is built, and then a folder under the first root is created
            //     through another connection, so the cache is valid but does not have it;
            //   - a folder row whose parent does not exist is added, so every rebuild fails after the
            //     folders have been read - the maps hold them, so a root's path still resolves, but the
            //     cache never becomes valid again;
            //   - walking the first root finds the folder, the insert is refused by the unique index, and
            //     addFolder's recovery branch invalidates the cache.
            // The second root's path then resolves out of the maps, and its folders cannot be determined.
            {
                const auto guardRoot = selfTestRoot / "scanner-second-guard";
                std::error_code guardEc;
                std::filesystem::remove_all(guardRoot, guardEc);
                const auto rootA = guardRoot / "rootA";
                const auto rootB = guardRoot / "rootB";
                const bool filesWritten = std::filesystem::create_directories(rootA / "F", guardEc) && std::filesystem::create_directories(rootB, guardEc) && writeSilentWav(rootA / "F" / "a.wav", 4410) &&
                                          writeSilentWav(rootB / "b.wav", 4410);
                report.check(filesWritten, "#43: the two roots could be written");

                const auto guardDbPath = guardRoot / "jucyaudio.db";
                SqliteTrackDatabase scanning;
                const bool connected = filesWritten && scanning.connect(guardDbPath).isOk();
                auto &scanningFolders = scanning.getFolderDatabase();
                const auto rootAId = connected ? scanningFolders.findOrCreateFolderByPath(rootA) : FolderId{-1};
                const auto rootBId = connected ? scanningFolders.findOrCreateFolderByPath(rootB) : FolderId{-1};

                FolderId behindItsBack{-1};
                if (rootAId > 0 && rootBId > 0)
                {
                    SqliteTrackDatabase other;
                    if (other.connect(guardDbPath).isOk())
                    {
                        behindItsBack = other.getFolderDatabase().findOrCreateFolderByPath(rootA / "F");
                    }
                }
                bool sabotaged = false;
                if (behindItsBack > 0)
                {
                    SqliteDatabase saboteur;
                    // Foreign keys off on this connection only, so the orphan can be written at all. Until
                    // #73 the sabotage was an Albums column the build read; the build reads no album now.
                    sabotaged = saboteur.open(pathToString(guardDbPath)) && saboteur.execute("PRAGMA foreign_keys = OFF;") &&
                                saboteur.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (9001, 9000, 'orphan', 'c:\\orphan');");
                }
                report.check(rootAId > 0 && rootBId > 0 && behindItsBack > 0 && sabotaged,
                    std::format(
                        "#43: staged two roots, a folder the scanning cache does not have (id {}) and a folder tree that cannot be completed", behindItsBack));

                if (sabotaged)
                {
                    // The scanner reports only true or false, so which guard refused is read from the log. A
                    // temporary default logger with the same sinks plus a ring buffer, swapped back afterwards:
                    // adding a sink to the live logger would race the periodic flush, which walks its sinks.
                    const auto previousLogger = spdlog::default_logger();
                    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                    auto captureSinks = previousLogger->sinks();
                    captureSinks.push_back(ring);
                    auto capture = std::make_shared<spdlog::logger>("selftest-capture", captureSinks.begin(), captureSinks.end());
                    capture->set_level(previousLogger->level());
                    spdlog::set_default_logger(capture);

                    std::atomic<bool> neverCancel{false};
                    TrackScanner scanner{scanning};
                    const bool scanSucceeded = scanner.scan({rootAId, rootBId}, false, true, nullptr, nullptr, &neverCancel);

                    spdlog::set_default_logger(previousLogger);
                    spdlog::drop("selftest-capture");

                    const auto lines = ring->last_formatted();
                    const auto logged = [&lines](const std::string &needle, const std::string &alsoNeedle = {})
                    {
                        return std::any_of(lines.begin(),
                            lines.end(),
                            [&](const std::string &line)
                            {
                                return line.find(needle) != std::string::npos && (alsoNeedle.empty() || line.find(alsoNeedle) != std::string::npos);
                            });
                    };

                    report.check(logged("the cache did not have it"), "#43: walking the first root took addFolder's recovery branch, which invalidates the cache");
                    report.check(!scanSucceeded, "#43: the scan refuses");
                    report.check(logged("Scan refused: the folders under root", pathToString(rootB)),
                        "#43: and it is the per-root guard that refused, for the second root, not some other failure");

                    // What the first root's walk read is written before the scan gives up (#134): the scanner
                    // collects its writes, and a refusal must not drop the ones it holds.
                    {
                        SqliteDatabase reader;
                        int64_t firstRootRows{-1};
                        if (reader.open(pathToString(guardDbPath)))
                        {
                            SqliteStatement stmt{reader, "SELECT COUNT(*) FROM Tracks WHERE filename = 'a.wav'"};
                            firstRootRows = stmt.isValid() && stmt.getNextResult() ? stmt.getInt64(0) : int64_t{-1};
                        }
                        report.check(
                            firstRootRows == 1, std::format("#134: the first root's track was written before the scan refused ({} row(s))", firstRootRows));
                    }
                }
            }

            // --- Building the offline folder table leaks no statement, and removing folders logs no error (#90) ---
            //
            // rebuildOfflineFoldersTable bound its INSERT again inside the loop, once per offline
            // folder. bindStatement asserts that nothing is bound yet, so a Debug build stopped at the
            // second folder; a Release build prepared a new statement over the old one and leaked it.
            // sqlite3_close refuses a connection with an unfinalized statement, so after that the
            // database was never closed. And removeEmptyFolders ran VACUUM inside its transaction, which
            // SQLite always refuses - it never vacuumed, and logged an error every time.
            {
                const auto offlineDbPath = selfTestRoot / "foldercache-offline" / "jucyaudio.db";
                std::filesystem::remove_all(offlineDbPath.parent_path(), removalEc);
                std::filesystem::create_directories(offlineDbPath.parent_path(), removalEc);
                {
                    SqliteTrackDatabase creator;
                    report.check(creator.connect(offlineDbPath).isOk(), "a scratch database for the offline folders could be created");
                }

                SqliteDatabase connection;
                report.check(connection.open(pathToString(offlineDbPath)), "and opened on a connection of its own");
                {
                    SqliteFolderDatabase folders{connection};
                    const auto offlineRoot = offlineDbPath.parent_path() / "unplugged";
                    for (const auto *child : {"a", "b", "c"})
                    {
                        std::ignore = folders.findOrCreateFolderByPath(offlineRoot / child);
                    }
                    const auto rootId = folders.findOrCreateFolderByPath(offlineRoot);
                    report.check(rootId > 0, "an offline root with three folders under it was staged");

                    LibraryRootInfo root{};
                    root.id = 1;
                    root.path = pathToString(offlineRoot);
                    root.isOnline = false;
                    FixedRootManager roots{{root}};

                    const auto statementsBefore = SqliteDatabaseTestAccess::openStatements(connection);
                    folders.rebuildOfflineFoldersTable(roots);
                    const auto statementsAfter = SqliteDatabaseTestAccess::openStatements(connection);
                    report.check(statementsAfter == statementsBefore,
                        std::format("rebuilding the offline folder table leaves no statement open ({} before, {} after)", statementsBefore, statementsAfter));

                    SqliteStatement countOffline{connection, "SELECT COUNT(*) FROM temp.OfflineFolders"};
                    const auto offlineRows = (countOffline.isValid() && countOffline.getNextResult()) ? countOffline.getInt64(0) : -1;
                    report.check(offlineRows == 4, std::format("and the table lists the root and the three folders under it ({} rows)", offlineRows));

                    // The same root stored with a separator at its end (#191). That spelling was looked up as a folder
                    // of its own, a new and empty row below the real one, and the table listed that row alone.
                    const auto count = [&connection](const char *sql)
                    {
                        SqliteStatement statement{connection, sql};
                        return statement.isValid() && statement.getNextResult() ? statement.getInt64(0) : int64_t{-1};
                    };
                    const auto foldersBefore = count("SELECT COUNT(*) FROM Folders");
                    root.path += static_cast<char>(std::filesystem::path::preferred_separator);
                    FixedRootManager trailingRoots{{root}};
                    folders.rebuildOfflineFoldersTable(trailingRoots);
                    const auto trailingRows = count("SELECT COUNT(*) FROM temp.OfflineFolders");
                    const auto foldersAfter = count("SELECT COUNT(*) FROM Folders");
                    const auto drive = offlineRoot.root_path();
                    const bool driveKept = libraryRootFolderPath(pathToString(drive)) == drive;
                    report.check(trailingRows == 4 && foldersAfter == foldersBefore && driveKept,
                        std::format("#191: a root stored with a separator at its end lists the same folders, and no folder is made for that spelling "
                                    "({} row(s); folders {} then {}; a drive's root keeps its separator: {})",
                            trailingRows,
                            foldersBefore,
                            foldersAfter,
                            driveKept));
                }

                {
                    SqliteFolderDatabase folders{connection};
                    const auto previousLogger = spdlog::default_logger();
                    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                    auto captureSinks = previousLogger->sinks();
                    captureSinks.push_back(ring);
                    auto capture = std::make_shared<spdlog::logger>("selftest-capture", captureSinks.begin(), captureSinks.end());
                    capture->set_level(previousLogger->level());
                    spdlog::set_default_logger(capture);

                    const bool removed = folders.removeEmptyFolders();

                    spdlog::set_default_logger(previousLogger);
                    spdlog::drop("selftest-capture");

                    const auto lines = ring->last_formatted();
                    const auto vacuumLine = std::find_if(lines.begin(), lines.end(), [](const std::string &line) { return line.find("VACUUM") != std::string::npos; });
                    report.check(removed, "removeEmptyFolders reports success on the scratch database");
                    report.check(vacuumLine == lines.end(),
                        std::format("and logs nothing about VACUUM (logged: {})", vacuumLine == lines.end() ? std::string{"nothing"} : *vacuumLine));
                }
            }

            // --- normalizeForCache answers plain ASCII without the OS, and timestamps format without a stream (#89) ---
            //
            // normalizeForCache ran every input through the platform's Unicode normalization and case
            // folding - eight Win32 calls and four allocations on Windows - for every folder and file a scan
            // walks. ASCII is already NFC, and both platforms fold exactly A-Z in that range, so it now
            // returns noCaseKey's answer for ASCII. Non-ASCII still goes to the OS, and must still be both
            // composed and folded.
            {
                report.check(normalizeForCache("C:\\Music\\ABC Def - 01.MP3") == "c:\\music\\abc def - 01.mp3",
                    std::format("#89: an ASCII path is lowercased ('{}')", normalizeForCache("C:\\Music\\ABC Def - 01.MP3")));
                report.check(normalizeForCache("\xC3\x84"
                                               "BC") == "\xC3\xA4"
                                                        "bc",
                    "#89: a precomposed capital umlaut is still folded");
                report.check(normalizeForCache("A\xCC\x88"
                                               "BC") == "\xC3\xA4"
                                                        "bc",
                    "#89: and a decomposed one is still composed and folded");

                // The shortcut and the OS give the same key for every ASCII character, alone and in names. This is
                // what holds a scanned file to the row it already has: the scanner matches on these keys.
                int asciiMismatches = 0;
                std::string firstMismatch;
                for (int c = 1; c < 0x80; ++c)
                {
                    const std::string one(1, static_cast<char>(c));
                    const std::string inName = "Ab" + one + "Cd";
                    for (const auto &probe : {one, inName})
                    {
                        if (normalizeForCache(probe) != normalizeForCacheViaOs(probe))
                        {
                            ++asciiMismatches;
                            if (firstMismatch.empty())
                            {
                                firstMismatch = std::format("0x{:02x}", c);
                            }
                        }
                    }
                }
                for (const std::string name : {"C:\\Music\\The Artist - Song (Live) [2024].FLAC", "/Volumes/MUSIC/ABBA/Waterloo.mp3", "K", "k", "ZZ Top"})
                {
                    if (normalizeForCache(name) != normalizeForCacheViaOs(name))
                    {
                        ++asciiMismatches;
                        firstMismatch = firstMismatch.empty() ? name : firstMismatch;
                    }
                }
                report.check(asciiMismatches == 0,
                    std::format("#89: the ASCII shortcut and the OS agree on all of ASCII ({} mismatches, first {})", asciiMismatches, firstMismatch));

                // An ASCII name still matches its Unicode equivalent, which takes the OS path: the Kelvin sign
                // composes to K under NFC and folds to k.
                report.check(normalizeForCache("K") == normalizeForCache("\xE2\x84\xAA"),
                    std::format("#89: ASCII 'K' and the Kelvin sign give one key ('{}' and '{}')", normalizeForCache("K"), normalizeForCache("\xE2\x84\xAA")));

#if defined(_WIN32)
                // Windows only: macOS keeps the OS path for now (see normalizeForCache).
                // Same length, one byte apart: the ASCII one must not pay for the OS round trip. Best of five
                // runs each, so a scheduler pause in one run cannot decide it.
                const std::string ascii(48, 'A');
                std::string accented(46, 'A');
                accented += "\xC3\x89";
                const auto fastestOfFive = [](const std::string &input)
                {
                    double best = std::numeric_limits<double>::max();
                    for (int run = 0; run < 5; ++run)
                    {
                        const auto started = std::chrono::steady_clock::now();
                        std::size_t total = 0;
                        for (int i = 0; i < 4000; ++i)
                        {
                            total += normalizeForCache(input).size();
                        }
                        const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
                        best = total > 0 ? std::min(best, elapsed) : best;
                    }
                    return best;
                };
                const auto asciiMicros = fastestOfFive(ascii);
                const auto accentedMicros = fastestOfFive(accented);
                report.check(asciiMicros < accentedMicros * 0.5,
                    std::format("#89: ASCII input skips the OS (best of five: {:.0f} us for 4000 ASCII names, {:.0f} us with one accent)",
                        asciiMicros,
                        accentedMicros));
#endif

                // timestampToString formats with strftime now; the text must be what std::put_time gave.
                const auto stamp = std::chrono::system_clock::from_time_t(1700000000) + std::chrono::milliseconds{123};
                const std::time_t asTime = std::chrono::system_clock::to_time_t(stamp);
                std::tm local{};
#if defined(_WIN32)
                localtime_s(&local, &asTime);
#else
                localtime_r(&asTime, &local);
#endif
                std::ostringstream expected;
                expected << std::put_time(&local, "%Y-%m-%d %H:%M");
                report.check(timestampToString(stamp) == expected.str(),
                    std::format("#89: a timestamp reads as before ('{}', expected '{}')", timestampToString(stamp), expected.str()));
                report.check(timestampToString(Timestamp_t{}) == "Never", "#89: and an unset one still reads 'Never'");
            }

            writeResultsFile(resultsPath, "jucyaudio folder cache self test", report);
            spdlog::info("[SelfTest] Folder cache test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }


        int runTransactionSelfTest(const std::filesystem::path &selfTestRoot)
        {
            Report report;
            const auto workRoot = selfTestRoot / "transaction";
            const auto resultsPath = selfTestRoot / "transaction-results.txt";
            const auto dbPath = workRoot / "isolation.db";

            spdlog::info("[SelfTest] Starting transaction self test. Root: {}", pathToString(selfTestRoot));

            std::error_code ec;
            std::filesystem::remove_all(workRoot, ec);
            std::filesystem::create_directories(workRoot, ec);
            if (ec)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(workRoot), ec.message()));
                writeResultsFile(resultsPath, "jucyaudio transaction self test", report);
                return 1;
            }

            // Its own connection, not the library's: this test holds a transaction open on purpose while
            // another thread hammers the same connection, and nothing else should be waiting behind it.
            SqliteDatabase db;
            if (!db.open(pathToString(dbPath)) || !db.execute("CREATE TABLE Marks (name TEXT NOT NULL);"))
            {
                report.abort(std::format("Could not set up the scratch database: {}", db.getLastError()));
                writeResultsFile(resultsPath, "jucyaudio transaction self test", report);
                return 1;
            }

            // Two threads, one connection. The holder begins a transaction, writes a row and then stands
            // still with it open. The intruder, told that the transaction is open, runs a plain INSERT
            // and then a transaction of its own. Then the holder rolls back.
            //
            // A SQLite transaction belongs to the connection, so on a connection nobody owns the
            // intruder's plain INSERT lands inside the holder's transaction and goes with the rollback,
            // and its own BEGIN is refused because the connection is already in one. On an owned
            // connection the intruder waits at the mutex until the rollback, and both writes stand.
            using Clock = std::chrono::steady_clock;
            const auto ticksNow = []() -> int64_t
            {
                return Clock::now().time_since_epoch().count();
            };
            std::atomic<bool> holderBegan{false};
            std::atomic<bool> holderBeginOk{false};
            std::atomic<bool> holderWriteOk{false};
            std::atomic<bool> intruderAboutToWrite{false};
            std::atomic<bool> holderFinished{false};
            std::atomic<bool> intruderFinished{false};
            std::atomic<bool> plainWriteOk{false};
            std::atomic<bool> intruderBeginOk{false};
            std::atomic<bool> intruderCommitOk{false};
            std::atomic<int64_t> rollbackStartedAt{0};
            std::atomic<int64_t> plainWriteAt{0};

            // Generous: this is a deadline for a hang, not a performance assertion.
            const auto deadline = Clock::now() + std::chrono::seconds{30};

            std::thread holder{[&]()
                {
                    SqliteTransaction transaction{db};
                    holderBeginOk = static_cast<bool>(transaction);
                    if (transaction)
                    {
                        holderWriteOk = transaction.execute("INSERT INTO Marks (name) VALUES ('holder');");
                    }
                    holderBegan = true;

                    while (!intruderAboutToWrite && Clock::now() < deadline)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds{1});
                    }
                    // Long enough for a statement on an unowned connection to get in. On an owned one
                    // this is time the intruder spends waiting at the mutex.
                    std::this_thread::sleep_for(std::chrono::milliseconds{250});
                    // Stamped before, not after: rollback() hands the connection back on its way out, and
                    // the intruder can have written before this thread gets to the next line.
                    rollbackStartedAt = ticksNow();
                    transaction.rollback();
                    holderFinished = true;
                }};

            std::thread intruder{[&]()
                {
                    while (!holderBegan && Clock::now() < deadline)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds{1});
                    }
                    intruderAboutToWrite = true;
                    {
                        SqliteStatement stmt{db, "INSERT INTO Marks (name) VALUES ('plain');"};
                        plainWriteOk = stmt.execute();
                        plainWriteAt = ticksNow();
                    }
                    {
                        SqliteTransaction transaction{db};
                        intruderBeginOk = static_cast<bool>(transaction);
                        if (transaction && transaction.execute("INSERT INTO Marks (name) VALUES ('transacted');"))
                        {
                            intruderCommitOk = transaction.commit();
                        }
                    }
                    intruderFinished = true;
                }};

            while ((!holderFinished || !intruderFinished) && Clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
            }

            if (!holderFinished || !intruderFinished)
            {
                report.abort(std::format("Timed out with the holder {} and the intruder {}. A thread that never gets the connection back is what this looks like.",
                    holderFinished ? "finished" : "stuck",
                    intruderFinished ? "finished" : "stuck"));
                writeResultsFile(resultsPath, "jucyaudio transaction self test", report);

                // Out, without unwinding, for the same reason the folder cache test does it: a thread
                // stuck on a mutex can be neither joined nor left behind with references to this frame.
                spdlog::error("[SelfTest] Transaction test timed out; leaving the process without unwinding.");
                spdlog::default_logger()->flush();
                std::_Exit(1);
            }

            holder.join();
            intruder.join();

            report.check(holderBeginOk && holderWriteOk, "the holder's transaction began and wrote its row");
            report.check(plainWriteOk, "the intruder's plain INSERT executed");
            report.check(intruderBeginOk, "the intruder's own transaction began while the holder's was open - it waited rather than being refused");
            report.check(intruderCommitOk, "the intruder's transaction committed");
            report.check(plainWriteAt > rollbackStartedAt, "the intruder's INSERT ran after the holder's rollback began, not inside its transaction");

            const auto countOf = [&db](std::string_view name) -> int64_t
            {
                SqliteStatement stmt{db, "SELECT COUNT(*) FROM Marks WHERE name = ?;"};
                stmt.addParam(name);
                return stmt.execute() ? stmt.getInt64(0) : -1;
            };
            report.check(countOf("holder") == 0, "the holder's row went with its rollback");
            report.check(countOf("plain") == 1, "the intruder's plain INSERT survived the holder's rollback");
            report.check(countOf("transacted") == 1, "the intruder's transacted INSERT survived the holder's rollback");

            // The other way a transaction ends up owning nothing: BEGIN IMMEDIATE itself is refused. A
            // second connection holds the write lock, so this connection's BEGIN comes back SQLITE_BUSY -
            // quickly, because the busy timeout is shortened first. The lock is then released, and a
            // write goes through the transaction that never began, the way a caller that does not check
            // its transaction would issue one. With nothing begun that write would autocommit on its
            // own, so it has to be refused, and nothing may reach the table.
            {
                SqliteDatabase blocker;
                report.check(blocker.open(pathToString(dbPath)) && blocker.execute("BEGIN IMMEDIATE;"),
                    "a second connection could take the write lock");
                report.check(db.execute("PRAGMA busy_timeout = 100;"), "the busy timeout could be shortened for the refused BEGIN");

                SqliteTransaction refused{db};
                report.check(!refused, "BEGIN IMMEDIATE was refused while another connection held the write lock");

                // #169: execute can hand back its own error, taken before the connection is released. A later
                // failure on the connection does not reach the copy.
                {
                    std::string firstError;
                    const bool firstOk = db.execute("SELECT * FROM NoSuchTableForTheFirstStatement;", firstError);
                    std::ignore = db.execute("SELECT * FROM NoSuchTableForTheSecondStatement;");
                    std::string untouched{"unchanged"};
                    const bool okStatement = db.execute("SELECT 1;", untouched);
                    report.check(!firstOk && firstError.find("NoSuchTableForTheFirstStatement") != std::string::npos &&
                                     firstError.find("Second") == std::string::npos && okStatement && untouched == "unchanged",
                        std::format("#169: a failed statement's own error is handed back, and a successful one leaves it alone ('{}')", firstError));
                }

                // #159: why it was refused is kept from the moment it happened. Once the transaction let go of the
                // connection, anything else can fail on it and replace the connection's error.
                std::ignore = db.execute("SELECT * FROM NoSuchTableAfterTheRefusedBegin;");
                report.check(refused.beginError().find("locked") != std::string::npos && refused.beginError().find("NoSuchTable") == std::string::npos,
                    std::format("#159: the refused BEGIN keeps its own reason after a later failure on the connection ('{}')", refused.beginError()));

                report.check(blocker.execute("ROLLBACK;"), "the second connection released the write lock");

                report.check(!refused.execute("INSERT INTO Marks (name) VALUES ('orphan');"),
                    "a write through a transaction that never began is refused");
                report.check(countOf("orphan") == 0, "nothing reached the table through the refused transaction");
            }

            // #173: a statement that makes SQLite roll the transaction back by itself, here RAISE(ROLLBACK) in a trigger.
            // The rollback that follows must not issue a ROLLBACK of its own, whose "no transaction is active" would
            // replace the statement's error, and must still hand the connection back.
            {
                const bool setUp = db.execute("CREATE TABLE RolledBackBySqlite (x INTEGER); "
                                              "CREATE TRIGGER RolledBackBySqliteTrigger BEFORE INSERT ON RolledBackBySqlite "
                                              "BEGIN SELECT RAISE(ROLLBACK, 'the original cause'); END;");
                // Whether another thread can take the connection right now. The mutex is recursive, so this
                // thread taking it would prove nothing.
                const auto connectionIsFree = [&db]() -> bool
                {
                    bool taken = false;
                    std::thread probe{[&]()
                        {
                            taken = db.getMutex().try_lock();
                            if (taken)
                            {
                                db.getMutex().unlock();
                            }
                        }};
                    probe.join();
                    return taken;
                };
                const auto beginsAfterwards = [&db]() -> bool
                {
                    SqliteTransaction next{db};
                    const bool began = static_cast<bool>(next);
                    next.rollback();
                    return began;
                };

                // An explicit rollback: the wrapper is finished and the connection handed back at once, not at scope exit.
                {
                    bool insertFailed = false;
                    bool inactive = false;
                    bool freed = false;
                    std::string error;
                    {
                        SqliteTransaction transaction{db};
                        insertFailed = transaction && !transaction.execute("INSERT INTO RolledBackBySqlite VALUES (1);");
                        transaction.rollback();
                        inactive = !transaction;
                        freed = connectionIsFree();
                        error = db.getLastError();
                    }
                    const bool nextBegan = beginsAfterwards();
                    report.check(setUp && insertFailed && inactive && freed && error.find("the original cause") != std::string::npos && nextBegan,
                        std::format("#173: after SQLite rolled back by itself, rollback() keeps the statement's error and ends the transaction "
                                    "(set up={}, insert failed={}, inactive={}, connection free={}, next began={}, error '{}')",
                            setUp,
                            insertFailed,
                            inactive,
                            freed,
                            nextBegan,
                            error));
                }

                // No rollback() call: the destructor does the cleanup, and must not issue the failing ROLLBACK either.
                {
                    bool insertFailed = false;
                    {
                        SqliteTransaction transaction{db};
                        insertFailed = transaction && !transaction.execute("INSERT INTO RolledBackBySqlite VALUES (1);");
                    }
                    const auto error = db.getLastError();
                    const bool nextBegan = beginsAfterwards();
                    report.check(insertFailed && error.find("the original cause") != std::string::npos && nextBegan,
                        std::format("#173: so does the destructor (insert failed={}, next began={}, error '{}')", insertFailed, nextBegan, error));
                }

                // The destructor still rolls back a transaction that is open: its pending write is discarded.
                {
                    bool wrote = false;
                    {
                        SqliteTransaction transaction{db};
                        wrote = transaction && transaction.execute("INSERT INTO Marks (name) VALUES ('abandoned');");
                    }
                    const bool nextBegan = beginsAfterwards();
                    report.check(wrote && countOf("abandoned") == 0 && nextBegan,
                        std::format("#173: the destructor still rolls back an open transaction (wrote={}, rows left={}, next began={})",
                            wrote,
                            countOf("abandoned"),
                            nextBegan));
                }
            }

            // #172: maintenance skips the search index only where it does not exist. A rebuild that fails on an index
            // that does exist - here its content table has lost the column the index is built from - fails the
            // maintenance instead of being skipped and reported as success.
            {
                const auto maintenanceRoot = workRoot / "maintenance";
                std::filesystem::create_directories(maintenanceRoot, ec);
                const auto runMaintenanceOn = [&](const std::string &name, const std::string &damage) -> std::pair<bool, bool>
                {
                    const auto path = maintenanceRoot / (name + ".db");
                    std::filesystem::remove(path, ec);
                    {
                        SqliteTrackDatabase fresh;
                        if (!fresh.connect(path).isOk())
                        {
                            return {false, false};
                        }
                    }
                    SqliteDatabase side;
                    const bool damaged = side.open(pathToString(path)) && side.execute(damage);
                    side.close();
                    SqliteTrackDatabase library;
                    if (!damaged || !library.connect(path).isOk())
                    {
                        return {false, false};
                    }
                    std::atomic<bool> cancel{false};
                    return {true, library.runMaintenanceTasks(cancel)};
                };
                const auto [brokenSetUp, brokenSucceeded] =
                    runMaintenanceOn("broken-index", "ALTER TABLE TracksSearchData RENAME COLUMN search_content TO renamed_content;");
                report.check(brokenSetUp && !brokenSucceeded,
                    std::format(
                        "#172: maintenance fails when the search index exists and its rebuild fails (set up={}, succeeded={})", brokenSetUp, brokenSucceeded));
                // The same index declared with its name in lower case: SQLite resolves table names regardless of
                // case, so the statements reach it and the rebuild fails the same way - and the lookup must find it.
                const auto [casedSetUp, casedSucceeded] = runMaintenanceOn("lower-case-index",
                    "DROP TABLE TracksSearchFTS; "
                    "CREATE VIRTUAL TABLE trackssearchfts USING fts5(search_content, content='TracksSearchData', content_rowid='track_id', "
                    "tokenize='unicode61'); "
                    "ALTER TABLE TracksSearchData RENAME COLUMN search_content TO renamed_content;");
                report.check(casedSetUp && !casedSucceeded,
                    std::format("#172: so it does when the index's name is declared in another case (set up={}, succeeded={})", casedSetUp, casedSucceeded));
                const auto [missingSetUp, missingSucceeded] = runMaintenanceOn("no-index", "DROP TABLE TracksSearchFTS;");
                report.check(missingSetUp && missingSucceeded,
                    std::format(
                        "#172: and still succeeds where there is no search index to maintain (set up={}, succeeded={})", missingSetUp, missingSucceeded));
            }

            writeResultsFile(resultsPath, "jucyaudio transaction self test", report);
            spdlog::info("[SelfTest] Transaction test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

        int runAudioFormatSelfTest(const std::filesystem::path &selfTestRoot)
        {
            Report report;
            const auto resultsPath = selfTestRoot / "audioformat-results.txt";
            const auto workingDir = selfTestRoot / "audioformat";

            std::error_code ec;
            std::filesystem::remove_all(workingDir, ec);
            std::filesystem::create_directories(workingDir, ec);
            if (ec)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(workingDir), ec.message()));
                writeResultsFile(resultsPath, "jucyaudio audio format self test", report);
                return 1;
            }

            juce::AudioFormatManager formatManager;
            formatManager.registerBasicFormats();

            // A WAV whose last chunk has an odd length and no pad byte after it.
            {
                const auto wavPath = workingDir / "odd-data-no-pad.wav";
                const bool written = writeOddLengthWavWithoutFinalPadByte(wavPath, kOddSampleCount);
                report.check(written, std::format("the odd-length WAV fixture could be written ({} samples, no trailing pad byte)", kOddSampleCount));

                if (written)
                {
                    const auto actualSize = std::filesystem::file_size(wavPath, ec);
                    report.check(!ec && (actualSize % 2) == 1,
                        std::format("the fixture really is odd-sized on disk ({} bytes)", ec ? static_cast<std::uintmax_t>(0) : actualSize));

                    std::unique_ptr<juce::AudioFormatReader> reader{
                        formatManager.createReaderFor(juce::File{juce::String{pathToString(wavPath)}})};
                    report.check(reader != nullptr, "a reader opens the WAV that is missing its final pad byte");

                    if (reader != nullptr)
                    {
                        report.check(reader->lengthInSamples == static_cast<juce::int64>(kOddSampleCount),
                            std::format("the reader reports all {} samples (said {})", kOddSampleCount, static_cast<int64_t>(reader->lengthInSamples)));

                        juce::AudioBuffer<float> buffer{static_cast<int>(reader->numChannels), static_cast<int>(kOddSampleCount)};
                        buffer.clear();
                        const bool read = reader->read(&buffer, 0, static_cast<int>(kOddSampleCount), 0, true, false);
                        report.check(read, "every sample of it reads back");

                        // The fixture is a square wave. A decode that quietly produced nothing fails
                        // here even though the read above said it succeeded.
                        report.check(buffer.getMagnitude(0, static_cast<int>(kOddSampleCount)) > 0.0f,
                            "and what reads back is the fixture's audio, not silence");
                    }
                }
            }

            // The same omission one chunk later: a final LIST chunk of odd length, unpadded. Kept as a
            // regression guard - it passed on both 9.0.0 and 9.0.2, so it is not evidence for the
            // upgrade, only a check that a shape which works today goes on working.
            {
                const auto wavPath = workingDir / "odd-list-no-pad.wav";
                std::string expectedLabel;
                const bool written = writeWavWithUnpaddedFinalListChunk(wavPath, expectedLabel);
                report.check(written, "the WAV with an unpadded odd-length final LIST chunk could be written");

                if (written)
                {
                    std::unique_ptr<juce::AudioFormatReader> reader{
                        formatManager.createReaderFor(juce::File{juce::String{pathToString(wavPath)}})};
                    report.check(reader != nullptr, "a reader opens it");

                    if (reader != nullptr)
                    {
                        report.check(reader->lengthInSamples == static_cast<juce::int64>(kListFixtureSampleCount),
                            std::format("its {} samples are all there (said {})", kListFixtureSampleCount, static_cast<int64_t>(reader->lengthInSamples)));

                        // The metadata behind the missing pad byte. A parser that runs the last chunk to
                        // a boundary one byte past the file could read the label against the wrong end
                        // and come back with nothing, having reported a perfectly good reader and the
                        // right sample count. Both tested versions read it correctly.
                        const auto label = reader->metadataValues.getValue("CueLabel0Text", juce::String{}).toStdString();
                        report.check(label == expectedLabel, std::format("and the cue label behind the missing pad byte reads back as '{}' (said '{}')", expectedLabel, label));
                    }
                }
            }

            // A truncated WAV whose header still describes the whole thing.
            {
                const auto wavPath = workingDir / "overclaiming-data.wav";
                constexpr uint32_t actualBytes = 6;
                const bool written = writeWavWithOverclaimingDataChunk(wavPath, kOverclaimedSampleCount, actualBytes);
                report.check(written, std::format("the truncated WAV could be written - its data chunk claims {} bytes and {} are there", kOverclaimedSampleCount, actualBytes));

                if (written)
                {
                    std::unique_ptr<juce::AudioFormatReader> reader{
                        formatManager.createReaderFor(juce::File{juce::String{pathToString(wavPath)}})};

                    // The invariant is that the samples which do not exist are not reported, not that
                    // the reader answers in one particular way. Refusing the file is correct; so is
                    // opening it and reporting nothing; so would be clamping to the six samples that
                    // are really there. Only a length past the end of the file is wrong, so that is
                    // what the check draws the line at - a reader that legitimately clamped would pass
                    // here rather than fail a test pinned to zero.
                    const auto reported = reader == nullptr ? int64_t{-1} : static_cast<int64_t>(reader->lengthInSamples);
                    report.check(reader == nullptr || reader->lengthInSamples <= static_cast<juce::int64>(actualBytes),
                        std::format("a data chunk claiming more than the file holds is not believed (reader {}, length {}, at most {} real samples)",
                            reader == nullptr ? "refused" : "opened",
                            reported,
                            actualBytes));
                }
            }

            // A VBR MP3 with bytes between the end of the ID3v2 tag and the first frame sync.
            {
                const auto mp3Path = workingDir / "vbr-padded-id3v2.mp3";
                std::vector<unsigned char> frames;
                const auto encodeError = encodeVbrMp3Frames(frames);
                report.check(encodeError.empty(),
                    std::format("a VBR MP3 could be encoded for the fixture ({} bytes of frames){}",
                        frames.size(),
                        encodeError.empty() ? std::string{} : std::format(" - {}", encodeError)));

                if (encodeError.empty())
                {
                    const bool written = writeMp3WithPaddingAfterId3v2(mp3Path, frames, kDeclaredId3Padding, kExtraPaddingAfterId3);
                    report.check(written,
                        std::format("the fixture could be written - a {}-byte ID3v2 tag followed by {} bytes that are not a frame sync",
                            kDeclaredId3Padding + kId3HeaderBytes,
                            kExtraPaddingAfterId3));

                    if (written)
                    {
                        // Before asking what a reader makes of the fixture, check the fixture is the
                        // one shape it is supposed to be. A file malformed in a second, unintended way
                        // would still fail on 9.0.0 and pass on 9.0.2, and the mutation proof would be
                        // evidence for the wrong thing. This is exactly how the first version of this
                        // suite was wrong: the finished Xing frame was put in front of the placeholder
                        // rather than over it, and 42 frames sat behind a header declaring 40.
                        const auto shape = describeMp3Fixture(mp3Path, kId3HeaderBytes + kDeclaredId3Padding + kExtraPaddingAfterId3);
                        report.check(shape.problem.empty(), std::format("the fixture's frames walk end to end{}", shape.problem.empty() ? "" : std::format(" - {}", shape.problem)));
                        report.check(shape.firstFrameCarriesVbrTag, "its first frame is the Xing header, so it reads as VBR");
                        report.check(shape.declaredBytes == shape.presentBytes,
                            std::format("the Xing header's byte count matches what is there ({} declared, {} present)", shape.declaredBytes, shape.presentBytes));
                        report.check(shape.parsedFrames == shape.declaredFrames + 1,
                            std::format("and its frame count does too - {} audio frames plus the tag frame, {} walked", shape.declaredFrames, shape.parsedFrames));

                        std::unique_ptr<juce::AudioFormatReader> reader{
                            formatManager.createReaderFor(juce::File{juce::String{pathToString(mp3Path)}})};
                        report.check(reader != nullptr, "a reader opens the VBR MP3 that has padding after its ID3v2 header");

                        if (reader != nullptr)
                        {
                            // Not ">0". A reader that stops at the padding still finds some frames -
                            // on JUCE 9.0.0 this fixture reports 20736 samples, 18 frames of the 40
                            // that are there - so the check is that the whole second is there.
                            report.check(reader->lengthInSamples >= kMp3EncodedSamples,
                                std::format("the reader finds every frame past the padding ({} samples, at least {} expected)",
                                    static_cast<int64_t>(reader->lengthInSamples),
                                    kMp3EncodedSamples));

                            const auto toRead = static_cast<int>(std::min<juce::int64>(reader->lengthInSamples, kMp3SamplesToRead));
                            if (toRead > 0)
                            {
                                juce::AudioBuffer<float> buffer{static_cast<int>(reader->numChannels), toRead};
                                buffer.clear();
                                const bool read = reader->read(&buffer, 0, toRead, 0, true, false);
                                report.check(read, std::format("{} samples of it decode", toRead));

                                // A reader that opened the file, reported a length and then handed back
                                // an empty buffer - which is what losing the frames behind the padding
                                // looks like from outside - fails here rather than passing three checks
                                // and saying nothing.
                                report.check(buffer.getMagnitude(0, toRead) > 0.0f, "and what decodes is the tone that was encoded, not silence");
                            }
                            else
                            {
                                report.check(false, "there was something to read");
                            }
                        }
                    }
                }
            }

            // An ID3v2.4 tag whose title frame is zlib-compressed.
            //
            // The one path in this binary that calls zlib for a user's file: TagLib inflates the frame
            // body before it parses the text. On macOS TagLib is built against the SDK's libz, and
            // JUCE's embedded zlib is switched off there so that the executable does not define a second
            // inflate beside the one libz exports. The fixture is deflated by JUCE and inflated by
            // TagLib - a round trip between the two users, not within one - so it passes only if both
            // are bound to a working zlib, whichever copy that is on the platform at hand.
            {
                const auto mp3Path = workingDir / "compressed-title-frame.mp3";
                const std::string title{"Compressed Title \xc3\xa9\xc3\xa8 Self Test"}; // with two non-ASCII characters
                std::vector<unsigned char> frames;
                const auto encodeError = encodeVbrMp3Frames(frames);
                report.check(encodeError.empty(),
                    std::format("an MP3 could be encoded to carry the compressed frame{}", encodeError.empty() ? std::string{} : std::format(" - {}", encodeError)));

                if (encodeError.empty())
                {
                    std::vector<unsigned char> compressed;
                    const bool written = writeMp3WithCompressedTitleFrame(mp3Path, frames, title, compressed);
                    report.check(written,
                        std::format("the fixture could be written - a v2.4 TIT2 frame whose {}-byte text field is a {}-byte zlib stream",
                            title.size() + 1,
                            compressed.size()));

                    if (written)
                    {
                        // JUCE's half on its own first, so that a failure below is attributable: what
                        // JUCE deflated, JUCE inflates back.
                        const auto roundTrip = inflateThroughJuce(compressed);
                        // Compared as strings, not element by element: the title has bytes above 0x7F,
                        // and char against unsigned char makes those unequal while looking right.
                        const std::string inflatedText{roundTrip.begin() + (roundTrip.empty() ? 0 : 1), roundTrip.end()};
                        report.check(!roundTrip.empty() && roundTrip.front() == 3 && inflatedText == title,
                            std::format("JUCE inflates its own stream back to the {} bytes it deflated (got {}: '{}')", title.size() + 1, roundTrip.size(), inflatedText));

                        // The fixture is the shape under test: TagLib parses the frame and sees the
                        // compression flag. Without this a scanner that read the title would prove
                        // only that plain frames work.
                        {
                            TagLib::MPEG::File file{mp3Path.c_str()};
                            const auto *tag = file.ID3v2Tag();
                            const bool flagged = tag != nullptr && !tag->frameList("TIT2").isEmpty() && tag->frameList("TIT2").front()->header()->compression();
                            report.check(flagged, "TagLib parses the frame and sees its compression flag, so the fixture is the shape under test");
                        }

                        // Then the production path: the scanner that fills a TrackInfo during a library
                        // scan, through the interface the scan drives it by.
                        NoTagManager noTags;
                        database::scanners::Id3TagScanner scanner{noTags};
                        database::ITrackInfoScanner &viaInterface = scanner;
                        database::TrackInfo info{};
                        const auto established = viaInterface.processTrack(info, mp3Path);
                        report.check(database::includes(established, database::ScannedFields::Tags), "the scanner reads the tag");
                        report.check(database::includes(established, database::ScannedFields::AudioProperties) && info.duration > Duration_t{0},
                            std::format("and the audio behind it ({} ms)", info.duration.count()));

                        // Asserted on both platforms now, where this used to assert on macOS and
                        // record a note on Windows.
                        //
                        // Without a zlib TagLib does not attempt the frame at all: its factory hands
                        // back an UnknownFrame whose text is empty, so the scanner reports the tag as
                        // read and writes an empty title - silent data loss on a scan that says it
                        // succeeded. That was Windows until issue #58, because nothing there answered
                        // find_package(ZLIB). It now borrows the zlib JUCE already compiles into this
                        // executable; see the comment in CMakeLists.txt next to the HAVE_ZLIB define.
                        //
                        // isAvailable() is checked first and separately, because it is the difference
                        // between "the decoder was not built" and "the decoder is wrong". Those want
                        // different fixes, and one assertion on the title alone cannot tell them apart.
                        report.check(TagLib::zlib::isAvailable(), "TagLib on this platform was built with a zlib");
                        report.check(info.title == title, std::format("and the compressed title inflates to what was written (scanner said '{}')", info.title));
                    }
                }
            }

            writeResultsFile(resultsPath, "jucyaudio audio format self test", report);
            spdlog::info("[SelfTest] Audio format test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

        int runWorkingSetOrderSelfTest(const std::filesystem::path &selfTestRoot, const std::filesystem::path &databasePath)
        {
            Report report;
            const auto resultsPath = selfTestRoot / "wsorder-results.txt";
            constexpr const char *title = "jucyaudio working set order self test";
            // More than one page, so the order is checked across the LIMIT/OFFSET boundary the view pages at.
            constexpr int kTracks = 2100;

            spdlog::info("[SelfTest] Starting working set order self test. Root: {}", pathToString(selfTestRoot));

            auto &trackDb = theTrackLibrary.getTrackDatabase();
            auto &wsManager = theTrackLibrary.getWorkingSetManager();

            // A second connection to the library's database, for fixtures and for reading positions
            // straight out of the table. What it writes is committed, so the library sees it.
            SqliteDatabase direct;
            if (!direct.open(pathToString(databasePath)))
            {
                report.abort("Could not open a second connection to the self test library.");
                writeResultsFile(resultsPath, title, report);
                return 1;
            }

            // Tracks inserted directly, under a folder no root knows about, so no scan touches them. Every
            // third has no BPM, the rest a scattered one; titles alternate 'even' and 'odd' so a search
            // term selects half; years cycle so a structured filter selects a known subset.
            FolderId folderId{0};
            {
                const bool built = direct.execute("INSERT INTO Folders (parent_id, name, root_path, actual_path) VALUES "
                                                  "(NULL, 'wsorder', 'c:\\wsorder-selftest', 'C:\\wsorder-selftest');");
                folderId = direct.getLastInsertRowId();
                const auto sql = std::format(
                    "INSERT INTO Tracks (folder_id, filename, title, bpm, year) "
                    "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < {}) "
                    "SELECT {}, 'wso' || i || '.wav', (CASE WHEN i % 2 = 0 THEN 'even' ELSE 'odd' END) || ' w' || ((i * 7907) % 10007), "
                    "CASE WHEN i % 3 = 0 THEN NULL ELSE (60 + (i * 7919) % 120) * 1000 END, 1990 + i % 30 FROM n;",
                    kTracks,
                    folderId);
                if (!built || folderId <= 0 || !direct.execute(sql))
                {
                    report.abort(std::format("Could not build the fixture tracks: {}", direct.getLastError()));
                    writeResultsFile(resultsPath, title, report);
                    return 1;
                }
            }

            std::vector<TrackId> allIds;
            {
                SqliteStatement stmt{direct, "SELECT track_id FROM Tracks WHERE folder_id = ? ORDER BY track_id;"};
                stmt.addParam(folderId);
                while (stmt.getNextResult())
                {
                    allIds.push_back(stmt.getInt64(0));
                }
            }
            report.check(static_cast<int>(allIds.size()) == kTracks, std::format("the fixture holds {} tracks ({} expected)", allIds.size(), kTracks));

            const auto trackInfosFor = [](const std::vector<TrackId> &ids)
            {
                std::vector<TrackInfo> infos;
                for (const auto id : ids)
                {
                    TrackInfo info{};
                    info.trackId = id;
                    infos.push_back(info);
                }
                return infos;
            };

            // What the view shows: the working set query, paged exactly as LibraryNode pages it.
            const auto displayed = [&trackDb](WorkingSetId wsId, const std::string &search = {}, const std::vector<utils::FilterCriterion> &filters = {})
            {
                std::vector<TrackId> ids;
                TrackQueryArgs args{};
                args.workingSetId = wsId;
                if (!search.empty())
                {
                    args.searchTerms = {search};
                }
                args.filterCriteria = filters;
                args.usePaging = true;
                for (args.offset = 0;; args.offset += QUERY_PAGE_SIZE)
                {
                    const auto page = trackDb.getTracks(args);
                    for (const auto &track : page)
                    {
                        ids.push_back(track.trackId);
                    }
                    if (page.size() < QUERY_PAGE_SIZE)
                    {
                        break;
                    }
                }
                return ids;
            };

            const auto positions = [&direct](WorkingSetId wsId)
            {
                std::map<TrackId, std::optional<int64_t>> byTrack;
                SqliteStatement stmt{direct, "SELECT track_id, position FROM WorkingSetTracks WHERE ws_id = ?;"};
                stmt.addParam(wsId);
                while (stmt.getNextResult())
                {
                    byTrack[stmt.getInt64(0)] = stmt.isNull(1) ? std::nullopt : std::optional<int64_t>{stmt.getInt64(1)};
                }
                return byTrack;
            };

            // An order computed independently of the code under test: a plain ORDER BY over the members.
            const auto membersOrderedBy = [&direct](WorkingSetId wsId, const std::string &orderBy)
            {
                std::vector<TrackId> ids;
                SqliteStatement stmt{direct,
                    std::format("SELECT t.track_id FROM WorkingSetTracks w JOIN Tracks t ON t.track_id = w.track_id WHERE w.ws_id = ? ORDER BY {};", orderBy)};
                stmt.addParam(wsId);
                while (stmt.getNextResult())
                {
                    ids.push_back(stmt.getInt64(0));
                }
                return ids;
            };

            const auto sameMembers = [](std::vector<TrackId> a, std::vector<TrackId> b)
            {
                std::ranges::sort(a);
                std::ranges::sort(b);
                return a == b;
            };

            const auto createSet = [&](const std::string &name, const std::vector<TrackId> &ids) -> WorkingSetId
            {
                WorkingSetInfo info{};
                if (!wsManager.createWorkingSetFromTrackInfos(trackInfosFor(ids), name, info) || info.id <= 0)
                {
                    report.check(false, std::format("working set '{}' could be created", name));
                    return 0;
                }
                return info.id;
            };

            // --- T3: a new set is numbered BPM ascending, whatever order it was handed its tracks in ---
            {
                std::vector<TrackId> scrambled{allIds};
                std::ranges::reverse(scrambled);
                std::rotate(scrambled.begin(), scrambled.begin() + 333, scrambled.end());
                const auto wsId = createSet("WsOrder T3", scrambled);
                const auto shown = displayed(wsId);
                report.check(shown == membersOrderedBy(wsId, "t.bpm ASC, t.track_id"),
                    std::format("T3: a new set of {} tracks reads back BPM ascending, missing BPM first, across {} pages", shown.size(), (shown.size() + QUERY_PAGE_SIZE - 1) / QUERY_PAGE_SIZE));

                std::vector<WorkingSetInfo> sets = wsManager.getWorkingSets(TrackQueryArgs{});
                const auto it = std::ranges::find_if(sets, [wsId](const WorkingSetInfo &ws) { return ws.id == wsId; });
                report.check(it != sets.end() && it->sortOrder == defaultWorkingSetSortOrder(), "T3: and it is saved as sorted by BPM ascending, so the header shows that");
            }

            // --- T6: the view is in position order, across pages, with search and filter too ---
            {
                const auto wsId = createSet("WsOrder T6", allIds);
                // Positions written by hand: reversed track_id order, and one track left without one.
                const auto unpositioned = allIds[kTracks / 2];
                const bool written = direct.execute(std::format("UPDATE WorkingSetTracks SET position = 100000 - track_id WHERE ws_id = {};", wsId)) &&
                    direct.execute(std::format("UPDATE WorkingSetTracks SET position = NULL WHERE ws_id = {} AND track_id = {};", wsId, unpositioned));
                report.check(written, "T6: positions could be written directly");

                std::vector<TrackId> expected;
                for (auto it = allIds.rbegin(); it != allIds.rend(); ++it)
                {
                    if (*it != unpositioned)
                    {
                        expected.push_back(*it);
                    }
                }
                expected.push_back(unpositioned);
                report.check(displayed(wsId) == expected, "T6: the view follows position across the page boundary, and the row without one comes last");

                // Subsets of the same order. The predicates are the fixture's own formulas, applied to track_id.
                const auto filtered = [&expected, &direct](const std::string &where)
                {
                    std::vector<TrackId> keep;
                    for (const auto id : expected)
                    {
                        SqliteStatement stmt{direct, std::format("SELECT COUNT(*) FROM Tracks WHERE track_id = ? AND ({});", where)};
                        stmt.addParam(id);
                        if (stmt.getNextResult() && stmt.getInt64(0) == 1)
                        {
                            keep.push_back(id);
                        }
                    }
                    return keep;
                };
                const std::vector<utils::FilterCriterion> after2005{utils::FilterCriterion{"year", ">", "2005", ""}};

                const auto bySearch = displayed(wsId, "even");
                report.check(!bySearch.empty() && bySearch == filtered("title LIKE 'even %'"),
                    std::format("T6: with a search term, the {} matching rows are in position order", bySearch.size()));
                const auto byFilter = displayed(wsId, {}, after2005);
                report.check(!byFilter.empty() && byFilter == filtered("year > 2005"),
                    std::format("T6: with a structured filter, the {} matching rows are in position order", byFilter.size()));
                const auto byBoth = displayed(wsId, "even", after2005);
                report.check(!byBoth.empty() && byBoth == filtered("title LIKE 'even %' AND year > 2005"),
                    std::format("T6: with both, the {} matching rows are in position order", byBoth.size()));
            }

            // --- Field filters with quoted and wildcard values ---
            // Typed into the filter box: artist:"the the" is that artist and no other, a quoted value can hold
            // spaces, * matches any run of characters, and LIKE's own % and _ in a value are taken literally.
            {
                const std::vector<std::pair<const char *, const char *>> tags{{"The The", "Dusk"},
                    {"The Theatre", "Dark Side of the Moon"},
                    {"the the", "Moonlight"},
                    {"AC_DC", "A 50% Chance"},
                    {"AC/DC", "Highway"},
                    {"A*Teens", "Dancing Queen"},
                    {"A Teens", "Upside Down"}};
                std::vector<TrackId> tagged;
                bool taggedAll = allIds.size() >= tags.size();
                for (size_t i = 0; taggedAll && i < tags.size(); ++i)
                {
                    SqliteStatement stmt{direct, "UPDATE Tracks SET artist_name = ?, album_title = ? WHERE track_id = ?;"};
                    stmt.addParam(std::string{tags[i].first});
                    stmt.addParam(std::string{tags[i].second});
                    stmt.addParam(allIds[i]);
                    taggedAll = stmt.execute();
                    tagged.push_back(allIds[i]);
                }
                report.check(taggedAll, "filter: seven fixture tracks are tagged");
                const auto wsId = createSet("WsOrder filter", tagged);
                // The tracks a typed filter shows, by their index in `tags`.
                const auto shown = [&](const std::string &typed)
                {
                    const auto parsed = utils::parseFilterString(typed);
                    std::vector<size_t> indices;
                    for (const auto id : displayed(wsId, parsed.remainingText, parsed.criteria))
                    {
                        indices.push_back(static_cast<size_t>(std::ranges::find(tagged, id) - tagged.begin()));
                    }
                    std::ranges::sort(indices);
                    return indices;
                };
                const auto expect = [&](const std::string &typed, const std::vector<size_t> &indices)
                {
                    const auto got = shown(typed);
                    std::string gotText;
                    for (const auto i : got)
                    {
                        gotText += std::format("{} ", i);
                    }
                    report.check(got == indices, std::format("filter: {} shows tracks [ {}]", typed, gotText));
                };
                expect(R"(artist:"the the")", {0, 2});
                expect(R"(album:"dark side of the moon")", {1});
                expect("album:*moon*", {1, 2});
                expect("artist:the", {});
                expect("artist:the*", {0, 1, 2});
                expect(R"(artist:"AC_DC")", {3});
                expect(R"(album:"a 50% chance")", {3});
                expect(R"(album:"a 5_% chance")", {});
                // * is a wildcard, quoted or not; \* is an asterisk.
                expect(R"(artist:"A*Teens")", {5, 6});
                expect("artist:A*Teens", {5, 6});
                expect(R"(artist:"A\*Teens")", {5});
                expect(R"(artist:"the the*")", {0, 1, 2});
                expect(R"(artist:"* *")", {0, 1, 2, 6});

                // #239: bpm: is typed as the BPM is shown, and stored in centi-BPM. The same tracks get 0 (never
                // analysed), 120, 120.34, 120.99, 121, 130.02 and no BPM. 130.02 times 100 is not 13002 in floating
                // point.
                const std::vector<std::optional<int64_t>> centiBpm{0, 12000, 12034, 12099, 12100, 13002, std::nullopt};
                bool bpmSet = taggedAll;
                for (size_t i = 0; bpmSet && i < centiBpm.size(); ++i)
                {
                    SqliteStatement stmt{direct, "UPDATE Tracks SET bpm = ? WHERE track_id = ?;"};
                    centiBpm[i] ? stmt.addParam(*centiBpm[i]) : stmt.addNullParam();
                    stmt.addParam(tagged[i]);
                    bpmSet = stmt.execute();
                }
                report.check(bpmSet, "filter: the seven fixture tracks are given BPMs");
                expect("bpm:>120", {2, 3, 4, 5});
                expect("bpm:>=120", {1, 2, 3, 4, 5});
                expect("bpm:120", {1, 2, 3});
                expect("bpm:120.34", {2});
                expect("bpm:<=90", {0});
                expect("bpm:<100", {0});
                expect("bpm:120..121", {1, 2, 3, 4});
                // Not rounded: a threshold between two stored values keeps its place, and a decimal that is not a
                // stored value matches nothing.
                expect("bpm:>120.339", {2, 3, 4, 5});
                expect("bpm:<120.341", {0, 1, 2});
                expect("bpm:120.341", {});
                expect("bpm:130.02", {5});
                expect("bpm:<130.02", {0, 1, 2, 3, 4});
                expect("bpm:<=130.02", {0, 1, 2, 3, 4, 5});
                expect("bpm:>=130.02", {5});
                expect("bpm:>130.02", {});
                expect("bpm:120..130.02", {1, 2, 3, 4, 5});
                expect("bpm:0", {0});
                expect("bpm:<-0.001", {});
                expect("bpm:>-0.001", {0, 1, 2, 3, 4, 5});
                // Input the parser takes as a number but holds no digit, or does not fit an integer.
                expect("bpm:.", {});
                expect("bpm:<99999999999999999999", {0, 1, 2, 3, 4, 5});
                expect("bpm:9223372036854775807", {});

                // The delete shortcut of the track list (#233). Backspace is the key that edits the filter box's
                // text, and on Windows it must not offer to delete files when the list has the focus; on macOS it
                // is the key labelled delete, and does.
                using List = ui::ScalableTableListBox;
                const juce::KeyPress backspace{juce::KeyPress::backspaceKey};
                const bool backspaceDeletes = List::isDeleteShortcut(backspace);
#if JUCE_MAC
                const bool backspaceShould = true;
#else
                const bool backspaceShould = false;
#endif
                report.check(List::isDeleteShortcut(juce::KeyPress{juce::KeyPress::deleteKey}) && backspaceDeletes == backspaceShould &&
                                 !List::isDeleteShortcut(juce::KeyPress{juce::KeyPress::deleteKey, juce::ModifierKeys::shiftModifier, 0}),
                    std::format("#233: the track list deletes on Delete, on Backspace {}, and not with a modifier (Backspace deletes: {})",
                        backspaceShould ? "too (macOS)" : "not (Windows)",
                        backspaceDeletes));
                // The keys of a confirmation box (#235). JUCE 9.0.7's showOkCancelBox and showYesNoCancelBox bind
                // neither Escape nor Return; the options in UI/ConfirmBox.h set the roles that do. Built through a
                // plain JUCE look and feel, because the default one changes with every dialog that applies a theme.
                {
                    juce::LookAndFeel_V4 plain;
                    const auto has = [](const std::unique_ptr<juce::AlertWindow> &alert, const char *name, const juce::KeyPress &key)
                    {
                        const auto *button = alert->getButton(name);
                        return button != nullptr && button->isRegisteredForShortcut(key);
                    };
                    const juce::KeyPress escape{juce::KeyPress::escapeKey};
                    const juce::KeyPress enter{juce::KeyPress::returnKey};
                    const auto okCancel = plain.createAlertWindowForOptions(ui::okCancelOptions(juce::MessageBoxIconType::WarningIcon, "t", "m", "Overwrite"));
                    report.check(has(okCancel, "Cancel", escape) && has(okCancel, "Overwrite", enter) && !has(okCancel, "Overwrite", escape),
                        "#235: an OK/Cancel box cancels on Escape and confirms on Return");
                    const auto yesNoCancel = plain.createAlertWindowForOptions(
                        ui::yesNoCancelOptions(juce::MessageBoxIconType::QuestionIcon, "t", "m", "Remove from Both", "Remove from Mix Only"));
                    report.check(
                        has(yesNoCancel, "Cancel", escape) && !has(yesNoCancel, "Remove from Both", enter) && !has(yesNoCancel, "Remove from Mix Only", enter),
                        "#235: a Yes/No/Cancel box cancels on Escape, and Return picks neither of the other two");
                    const auto destructive =
                        plain.createAlertWindowForOptions(ui::destructiveOptions(juce::MessageBoxIconType::QuestionIcon, "t", "m", "Delete"));
                    report.check(has(destructive, "Cancel", escape) && !has(destructive, "Delete", enter) && !has(destructive, "Cancel", enter),
                        "#235: a destructive box (EQ preset delete) cancels on Escape, and Return does not delete");
                }
                const auto parsed = utils::parseFilterString(R"(artist:"the the" dusk)");
                report.check(parsed.criteria.size() == 1 && parsed.criteria.front().value == "the the" && parsed.remainingText == "dusk",
                    std::format("filter: a quoted field value and free text after it parse apart ({} criteria, rest '{}')",
                        parsed.criteria.size(),
                        parsed.remainingText));
            }

            // --- T1: a shuffle permutes the selection among its own rows and moves nothing else ---
            {
                const auto wsId = createSet("WsOrder T1", allIds);
                const auto before = displayed(wsId);
                const auto positionsBefore = positions(wsId);
                // Rows 1020..1039, so the selection straddles the page boundary.
                const std::vector<TrackId> selected{before.begin() + 1020, before.begin() + 1040};

                report.check(wsManager.shuffleTracks(wsId, selected), "T1: shuffleTracks succeeded");
                const auto after = displayed(wsId);
                const auto positionsAfter = positions(wsId);

                bool othersUnchanged{true};
                std::vector<int64_t> heldBefore, heldAfter;
                for (const auto &[id, position] : positionsBefore)
                {
                    if (std::ranges::find(selected, id) == selected.end())
                    {
                        othersUnchanged = othersUnchanged && positionsAfter.at(id) == position;
                    }
                    else
                    {
                        heldBefore.push_back(position.value_or(-1));
                        heldAfter.push_back(positionsAfter.at(id).value_or(-1));
                    }
                }
                std::ranges::sort(heldBefore);
                std::ranges::sort(heldAfter);
                report.check(othersUnchanged, "T1: no track outside the selection changed position");
                report.check(heldBefore == heldAfter, "T1: the selection holds the same positions it held before");

                bool rowsOutsideUnchanged{after.size() == before.size()};
                for (size_t i = 0; rowsOutsideUnchanged && i < before.size(); ++i)
                {
                    rowsOutsideUnchanged = (i >= 1020 && i < 1040) || after[i] == before[i];
                }
                const std::vector<TrackId> selectedRowsAfter{after.begin() + 1020, after.begin() + 1040};
                report.check(rowsOutsideUnchanged, "T1: every row outside the selection shows the track it showed before");
                report.check(sameMembers(selectedRowsAfter, selected), "T1: the selected rows still hold exactly the selected tracks");
                // A uniform shuffle of 20 returns the identity with probability 1/20!, about 4e-19.
                report.check(selectedRowsAfter != selected, "T1: and in a different order");

                report.check(wsManager.shuffleTracks(wsId, {selected.front()}) && positions(wsId) == positionsAfter, "T1: shuffling a single track changes nothing");
            }

            // --- T2: tracks added to a set go after everything already in it ---
            {
                const std::vector<TrackId> first{allIds.begin(), allIds.begin() + 1000};
                const std::vector<TrackId> second{allIds.begin() + 1000, allIds.begin() + 1100};
                const auto wsId = createSet("WsOrder T2", first);
                const auto before = positions(wsId);
                const auto shownBefore = displayed(wsId);

                std::vector<TrackId> toAdd{second};
                toAdd.push_back(first[500]); // already a member
                report.check(wsManager.addToWorkingSet(wsId, trackInfosFor(toAdd)), "T2: addToWorkingSet succeeded");
                const auto after = positions(wsId);

                int64_t maxBefore{0};
                bool existingUnchanged{true};
                for (const auto &[id, position] : before)
                {
                    maxBefore = std::max(maxBefore, position.value_or(0));
                    existingUnchanged = existingUnchanged && after.at(id) == position;
                }
                bool newAfterExisting{true};
                for (const auto id : second)
                {
                    newAfterExisting = newAfterExisting && after.contains(id) && after.at(id).has_value() && *after.at(id) > maxBefore;
                }
                report.check(existingUnchanged, "T2: no existing track moved, including the one that was added again");
                report.check(newAfterExisting, "T2: every new track is positioned after every existing one");

                const auto shownAfter = displayed(wsId);
                const bool prefixKept = shownAfter.size() == shownBefore.size() + second.size() &&
                    std::equal(shownBefore.begin(), shownBefore.end(), shownAfter.begin());
                report.check(prefixKept, "T2: the view shows the old rows unchanged, then the new ones");
            }

            // --- T4: a column sort renumbers the whole set in that order ---
            {
                const auto wsId = createSet("WsOrder T4", allIds);
                const std::vector<SortOrderInfo> titleDescending{SortOrderInfo{"title", true}};
                report.check(wsManager.applySortOrder(wsId, titleDescending), "T4: applySortOrder succeeded");
                report.check(displayed(wsId) == membersOrderedBy(wsId, "t.title COLLATE NOCASE DESC, t.track_id"), "T4: the set reads back sorted by title, descending");
            }

            // --- T5: showing a set re-applies its saved sort, and that must not renumber it ---
            {
                const auto wsId = createSet("WsOrder T5", allIds);
                const auto sets = wsManager.getWorkingSets(TrackQueryArgs{});
                const auto it = std::ranges::find_if(sets, [wsId](const WorkingSetInfo &ws) { return ws.id == wsId; });
                if (it == sets.end())
                {
                    report.check(false, "T5: the new working set is listed");
                }
                else
                {
                    const std::vector<TrackId> selected{allIds.begin() + 10, allIds.begin() + 40};
                    wsManager.shuffleTracks(wsId, selected);
                    const auto shuffled = positions(wsId);

                    auto *node = new WorkingSetNode{nullptr, *it};
                    report.check(node->setSortOrder(it->sortOrder), "T5: the node accepts its own saved sort");
                    report.check(positions(wsId) == shuffled, "T5: re-applying the saved sort left the shuffle alone");

                    const std::vector<SortOrderInfo> bpmDescending{SortOrderInfo{"bpm", true}};
                    report.check(node->setSortOrder(bpmDescending) && displayed(wsId) == membersOrderedBy(wsId, "t.bpm DESC, t.track_id"),
                        "T5: a different sort through the node does renumber the set");

                    // #143: where a track is, in a view of more than two pages with only the first one loaded.
                    {
                        const auto shown = displayed(wsId);
                        const INavigationNode *asNode = node;
                        const bool firstPageLoaded = shown.size() > 2 * QUERY_PAGE_SIZE && asNode->getTrackIdForRow(0) == shown.front();
                        const size_t farIndex = shown.empty() ? 0 : shown.size() - 5;
                        const auto farRow = firstPageLoaded ? asNode->getRowForTrackId(shown[farIndex]) : std::nullopt;
                        const auto nearRow = firstPageLoaded ? asNode->getRowForTrackId(shown[7]) : std::nullopt;
                        report.check(firstPageLoaded && farRow == RowIndex_t{farIndex} && nearRow == RowIndex_t{7},
                            std::format("#143: a working set view finds a track on its last page and one on the loaded page (rows {} and {}, "
                                        "expected {} and 7, of {})",
                                farRow ? std::to_string(*farRow) : std::string{"none"},
                                nearRow ? std::to_string(*nearRow) : std::string{"none"},
                                farIndex,
                                shown.size()));

                        // And with the last page the loaded one: the answer is the row in the view, not the place on the page.
                        const bool lastPageLoaded = firstPageLoaded && asNode->getTrackIdForRow(farIndex) == shown[farIndex];
                        std::optional<RowIndex_t> neighbour;
                        const auto statements =
                            SqliteDatabaseTestAccess::statementsRunBy(SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(trackDb)),
                                [&]()
                                {
                                    neighbour = lastPageLoaded ? asNode->getRowForTrackId(shown[farIndex - 1]) : std::nullopt;
                                });
                        report.check(lastPageLoaded && neighbour == RowIndex_t{farIndex - 1} && statements == 0,
                            std::format("#143: and a track on a loaded page that is not the first, without a statement (row {}, expected {}, "
                                        "{} statement(s))",
                                neighbour ? std::to_string(*neighbour) : std::string{"none"},
                                farIndex - 1,
                                statements));
                    }

                    // #143: the page the node holds is older than a change to the order. The fourth track is moved
                    // to the end behind the node, as playing a track moves it in a view sorted by last played.
                    // The answer has to be a row that shows the track when the node is asked for it.
                    {
                        const INavigationNode *asNode = node;
                        const auto before = displayed(wsId);
                        const TrackId moved = before.size() > 3 ? before[3] : -1;
                        const bool lastPageHeld = moved > 0 && asNode->getTrackIdForRow(before.size() - 1) == before.back();
                        // Only the last page held. The first page, which the earlier lookups left as the other page,
                        // has the track at its old row, and a held page is taken as it is (#144): the node would answer
                        // with the row it still shows the track on. What is checked here is the lookup of a track
                        // that no held page has.
                        if (lastPageHeld)
                        {
                            asNode->refreshCache(true);
                        }
                        const bool reordered =
                            lastPageHeld && direct.execute(std::format("UPDATE WorkingSetTracks SET position = (SELECT MAX(position) + 1 FROM "
                                                                       "WorkingSetTracks WHERE ws_id = {0}) WHERE ws_id = {0} AND track_id = {1};",
                                                wsId,
                                                moved));
                        const auto after = displayed(wsId);
                        const auto row = reordered ? asNode->getRowForTrackId(moved) : std::nullopt;
                        const TrackId shownThere = row ? asNode->getTrackIdForRow(*row) : -1;
                        report.check(reordered && !after.empty() && after.back() == moved && row == RowIndex_t{after.size() - 1} && shownThere == moved,
                            std::format("#143: a track that moved onto the page the node holds is found where the node now shows it (row {}, "
                                        "expected {}, the node shows track {} there, wanted {})",
                                row ? std::to_string(*row) : std::string{"none"},
                                after.empty() ? 0 : after.size() - 1,
                                shownThere,
                                moved));
                    }

                    // #128: all tracks of a working set come in the order of its positions, with one statement for
                    // the tracks and one for the tags of each 1,024 of them, and the page the node holds stays held.
                    // Walking the rows took a track statement for each page, each skipping the rows before it, and
                    // left the node on the last page.
                    {
                        const INavigationNode *asNode = node;
                        const auto shown = displayed(wsId);
                        const bool firstPageHeld = !shown.empty() && asNode->getTrackIdForRow(0) == shown.front();
                        TrackInfosForOperationResult all;
                        const auto statements =
                            SqliteDatabaseTestAccess::statementsRunBy(SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(trackDb)),
                                [&]()
                                {
                                    all = asNode->getAllTrackInfosForOperation();
                                });
                        const auto statementsAfter =
                            SqliteDatabaseTestAccess::statementsRunBy(SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(trackDb)),
                                [&]()
                                {
                                    std::ignore = asNode->getTrackIdForRow(0);
                                });
                        std::vector<TrackId> returned;
                        std::ranges::transform(all.trackInfos, std::back_inserter(returned), &TrackInfo::trackId);
                        const auto statementsAllowed = static_cast<int>(1 + (shown.size() + QUERY_PAGE_SIZE - 1) / QUERY_PAGE_SIZE);
                        report.check(firstPageHeld && shown.size() > 2 * QUERY_PAGE_SIZE && returned == shown && all.nonApplicableCount == 0 &&
                                         statements <= statementsAllowed && statementsAfter == 0,
                            std::format("#128: all tracks of a working set view come in position order with at most {} statements, and the "
                                        "first page stays loaded ({} of {} tracks, {} statement(s), {} more to show row 0 again)",
                                statementsAllowed,
                                returned.size(),
                                shown.size(),
                                statements,
                                statementsAfter));
                    }
                    node->release(REFCOUNT_DEBUG_ARGS);
                }
            }

            // --- #143: with equal sort keys, a track is found on the row that shows it, with a bounded number of statements ---
            //
            // Sorted by year, duration or BPM the fixture's tracks tie in groups, and with no sort every row ties.
            // The statement that lists the ids and the statement that loads a page have to order a group the same
            // way, or the track is on another page than its rank says and the pages are read one after another to
            // find it. Each answer is checked against what the node shows on that row, and the statements each
            // lookup runs are counted: the id list and one page with its tags, however many pages the view has.
            // That is three statements, and nine in a folder view, where the id list and the page each fill the
            // table of folders in scope first, with three more.
            //
            // BPM descending is the case that went wrong: a third of the fixture has no BPM, those rows come last
            // as one group of ties wider than a page, and the page statement walks the BPM index backwards and has
            // them by falling track id. The folder view with no sort is the other: this database reads its pages
            // from the table, by track id, and its id list from the folder index, by filename, which is another
            // order here ('wso10.wav' sorts before 'wso2.wav').
            {
                auto &connection = SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(trackDb));
                FolderInfo fixtureFolder{};
                fixtureFolder.folderId = folderId;
                fixtureFolder.name = "wsorder";

                // #128: a tag on the tracks at both sides of each 1,024-track boundary of the library in track id
                // order, which is where an unpaged read of the unsorted library view splits its tag reads, and on the
                // first and the last track. Every view below has to return these tracks with the tag and no others.
                const bool tagged =
                    direct.execute("INSERT INTO Tags (tag_id, name) VALUES (128, 'selftest-128');") &&
                    direct.execute("INSERT INTO TrackTags (track_id, tag_id) SELECT track_id, 128 FROM (SELECT track_id, ROW_NUMBER() OVER (ORDER BY "
                                   "track_id) - 1 AS n, COUNT(*) OVER () AS total FROM Tracks) WHERE n IN (0, 1023, 1024, 1025, 2047, 2048) OR n = total - 1;");
                std::set<TrackId> taggedIds;
                {
                    SqliteStatement readTagged{direct, "SELECT track_id FROM TrackTags WHERE tag_id = 128;"};
                    while (tagged && readTagged.isValid() && readTagged.getNextResult())
                    {
                        taggedIds.insert(readTagged.getInt64(0));
                    }
                }
                report.check(taggedIds.size() == 7, std::format("#128: seven tracks around the tag read boundaries carry a tag ({})", taggedIds.size()));
                struct View final
                {
                    std::string name;
                    bool folderView;
                    std::vector<SortOrderInfo> sort;
                    std::string search{};
                };
                const std::vector<View> views{{"a library view with no sort", false, {}},
                    {"a library view by year ascending", false, {SortOrderInfo{"year", false}}},
                    {"a library view by year descending", false, {SortOrderInfo{"year", true}}},
                    {"a library view by duration ascending", false, {SortOrderInfo{"duration", false}}},
                    {"a library view by BPM ascending", false, {SortOrderInfo{"bpm", false}}},
                    {"a library view by BPM descending", false, {SortOrderInfo{"bpm", true}}},
                    {"a folder view with no sort", true, {}},
                    {"a folder view by year descending", true, {SortOrderInfo{"year", true}}},
                    // Half of the fixture's titles begin with 'even': 1,050 matches, on two pages.
                    {"a search in the library with no sort", false, {}, "even"},
                    {"a search in a folder view with no sort", true, {}, "even"},
                    {"a search in the library by year descending", false, {SortOrderInfo{"year", true}}, "even"}};
                for (const auto &view : views)
                {
                    const auto make = [&]() -> INavigationNode *
                    {
                        if (view.folderView)
                        {
                            return new VirtualFolderNode{nullptr, fixtureFolder};
                        }
                        return new LibraryNode{nullptr, "", "Library", "Libraries"};
                    };
                    INavigationNode *reference = make();
                    EnsureNodeIsReleased releaseReference{reference};
                    INavigationNode *asked = make();
                    EnsureNodeIsReleased releaseAsked{asked};
                    int64_t rows = 0;
                    const auto searchTerms = view.search.empty() ? std::vector<std::string>{} : std::vector<std::string>{view.search};
                    const bool shown = reference->prepareToShowData() && reference->setSearchTerms(searchTerms) && reference->setSortOrder(view.sort) &&
                                       reference->getNumberOfRows(rows) && asked->prepareToShowData() && asked->setSearchTerms(searchTerms) &&
                                       asked->setSortOrder(view.sort);
                    int lookedUp{0};
                    int answered{0};
                    int wrong{0};
                    int mostStatements{0};
                    for (RowIndex_t row = 0; shown && row < static_cast<RowIndex_t>(rows); ++row)
                    {
                        const auto nearBoundary = (row + 20) % QUERY_PAGE_SIZE < 40;
                        if (row % 7 != 0 && !nearBoundary)
                        {
                            continue;
                        }
                        const TrackId id = reference->getTrackIdForRow(row);
                        if (id < 0)
                        {
                            continue; // a folder row
                        }
                        std::optional<RowIndex_t> found;
                        mostStatements = std::max(mostStatements,
                            SqliteDatabaseTestAccess::statementsRunBy(connection,
                                [&]()
                                {
                                    found = asked->getRowForTrackId(id);
                                }));
                        ++lookedUp;
                        answered += found == row ? 1 : 0;
                        wrong += found && asked->getTrackIdForRow(*found) != id ? 1 : 0;
                    }
                    const int statementsAllowed{view.folderView ? 9 : 3};
                    report.check(shown && static_cast<size_t>(rows) > (view.search.empty() ? 2 : 1) * QUERY_PAGE_SIZE && lookedUp > 150 &&
                                     answered == lookedUp && wrong == 0 && mostStatements <= statementsAllowed,
                        std::format("#143: {}: every track is found on the row that shows it, with at most {} statements ({} looked up in {} "
                                    "rows, {} found on their row, {} wrong, at most {} statement(s) for one)",
                            view.name,
                            statementsAllowed,
                            lookedUp,
                            rows,
                            answered,
                            wrong,
                            mostStatements));

                    // #128: all tracks of the view, in the order its rows show them and with their tags, with one
                    // statement for the tracks and one for the tags of each 1,024 of them (three more to fill the folder
                    // scope), and the page the node holds for display still held afterwards. Walking the rows took a
                    // track statement for each page, each skipping the rows before it, and left the node on the last page.
                    std::vector<TrackId> walkedIds;
                    for (RowIndex_t row = 0; shown && row < static_cast<RowIndex_t>(rows); ++row)
                    {
                        if (const TrackId id = reference->getTrackIdForRow(row); id >= 0)
                        {
                            walkedIds.push_back(id);
                        }
                    }
                    const bool firstPageHeld = shown && !walkedIds.empty() && asked->getTrackIdForRow(0) == walkedIds.front();
                    TrackInfosForOperationResult all;
                    const auto allStatements = SqliteDatabaseTestAccess::statementsRunBy(connection,
                        [&]()
                        {
                            all = asked->getAllTrackInfosForOperation();
                        });
                    TrackId firstAgain{-1};
                    const auto statementsAfter = SqliteDatabaseTestAccess::statementsRunBy(connection,
                        [&]()
                        {
                            firstAgain = asked->getTrackIdForRow(0);
                        });
                    std::vector<TrackId> returned;
                    std::ranges::transform(all.trackInfos, std::back_inserter(returned), &TrackInfo::trackId);
                    std::set<TrackId> expectedTagged;
                    for (const auto id : walkedIds)
                    {
                        if (taggedIds.contains(id))
                        {
                            expectedTagged.insert(id);
                        }
                    }
                    std::set<TrackId> returnedTagged;
                    for (const auto &track : all.trackInfos)
                    {
                        if (std::ranges::find(track.tag_ids, TagId{128}) != track.tag_ids.end())
                        {
                            returnedTagged.insert(track.trackId);
                        }
                    }
                    const auto allStatementsAllowed =
                        static_cast<int>(1 + (walkedIds.size() + QUERY_PAGE_SIZE - 1) / QUERY_PAGE_SIZE + (view.folderView ? 3 : 0));
                    report.check(firstPageHeld && walkedIds.size() > QUERY_PAGE_SIZE && returned == walkedIds && !expectedTagged.empty() &&
                                     returnedTagged == expectedTagged && allStatements <= allStatementsAllowed && statementsAfter == 0 &&
                                     firstAgain == walkedIds.front(),
                        std::format("#128: {}: all tracks come in the order of the rows and with their tags, with at most {} statements, and "
                                    "the first page stays loaded ({} of {} tracks, {} of {} tagged, {} statement(s), {} more to show row 0 again)",
                            view.name,
                            allStatementsAllowed,
                            returned.size(),
                            walkedIds.size(),
                            returnedTagged.size(),
                            expectedTagged.size(),
                            allStatements,
                            statementsAfter));
                }
            }

            // --- #127: a library view holds two pages, so rows on both sides of a page boundary load each page once ---
            {
                auto &connection = SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(trackDb));
                const std::vector<SortOrderInfo> byYear{SortOrderInfo{"year", false}};
                const auto idsOf = [&](const std::vector<SortOrderInfo> &sort, const std::vector<RowIndex_t> &rowsWanted)
                {
                    // A node of its own for each row, so nothing it answers comes from a page held for another row.
                    std::vector<TrackId> ids;
                    for (const auto row : rowsWanted)
                    {
                        INavigationNode *fresh = new LibraryNode{nullptr, "", "Library", "Libraries"};
                        EnsureNodeIsReleased releaseFresh{fresh};
                        ids.push_back(fresh->prepareToShowData() && fresh->setSortOrder(sort) ? fresh->getTrackIdForRow(row) : -1);
                    }
                    return ids;
                };
                INavigationNode *node = new LibraryNode{nullptr, "", "Library", "Libraries"};
                EnsureNodeIsReleased releaseNode{node};
                int64_t rows = 0;
                const bool shown = node->prepareToShowData() && node->setSortOrder(byYear) && node->getNumberOfRows(rows) &&
                                   static_cast<size_t>(rows) > 2 * QUERY_PAGE_SIZE + 10;
                const RowIndex_t lastOfFirst{QUERY_PAGE_SIZE - 1};
                const RowIndex_t firstOfSecond{QUERY_PAGE_SIZE};
                const RowIndex_t onThird{2 * QUERY_PAGE_SIZE + 5};
                const auto statementsFor = [&](RowIndex_t row, TrackId &shownThere)
                {
                    return SqliteDatabaseTestAccess::statementsRunBy(connection,
                        [&]()
                        {
                            shownThere = node->getTrackIdForRow(row);
                        });
                };

                // Twenty paints of a viewport across the boundary: each page and its tags are read once.
                const auto expected = idsOf(byYear, {lastOfFirst, firstOfSecond, onThird});
                int acrossBoundary{0};
                bool rightRows{shown};
                for (int paint = 0; shown && paint < 20; ++paint)
                {
                    TrackId above{-1};
                    TrackId below{-1};
                    acrossBoundary += statementsFor(lastOfFirst, above);
                    acrossBoundary += statementsFor(firstOfSecond, below);
                    rightRows = rightRows && above == expected[0] && below == expected[1];
                }
                report.check(shown && rightRows && acrossBoundary == 4,
                    std::format("#127: twenty paints of the rows on both sides of a page boundary read each page once ({} statement(s), rows {})",
                        acrossBoundary,
                        rightRows ? "right" : "wrong"));

                // Two pages, not more: a third page takes the place of the one used longest ago.
                TrackId third{-1};
                TrackId second{-1};
                TrackId first{-1};
                const auto forThird = shown ? statementsFor(onThird, third) : -1;
                const auto forSecondAgain = shown ? statementsFor(firstOfSecond, second) : -1;
                const auto forFirstAgain = shown ? statementsFor(lastOfFirst, first) : -1;
                report.check(shown && forThird == 2 && forSecondAgain == 0 && forFirstAgain == 2 && third == expected[2] && second == expected[1] &&
                                 first == expected[0],
                    std::format("#127: a third page is loaded, the page left for it is still held and the one before that is not ({}, {} and {} "
                                "statement(s))",
                        forThird,
                        forSecondAgain,
                        forFirstAgain));

                // A page whose read failed is not kept. Held now: the first page, with the second as the other one.
                // The offline-folder table every track statement names is moved aside, so the read of the third
                // page fails; then it is put back, the view goes to the first page and returns to the third. That
                // has to read the third page again, where keeping the failed page would show its nothing.
                {
                    const bool broken = shown && connection.execute("ALTER TABLE temp.OfflineFolders RENAME TO OfflineFoldersAside;");
                    TrackId duringFailure{-1};
                    if (broken)
                    {
                        std::ignore = statementsFor(onThird, duringFailure);
                    }
                    const bool mended = broken && connection.execute("ALTER TABLE temp.OfflineFoldersAside RENAME TO OfflineFolders;");
                    TrackId back{-1};
                    TrackId retried{-1};
                    const auto forBack = mended ? statementsFor(lastOfFirst, back) : -1;
                    const auto forRetry = mended ? statementsFor(onThird, retried) : -1;
                    report.check(broken && mended && duringFailure != expected[2] && back == expected[0] && retried == expected[2] && forRetry == 2,
                        std::format("#127: a page whose read failed is read again when the view returns to it (showed track {} while it failed, "
                                    "{} afterwards, wanted {}; {} statement(s) to go back to the first page, {} to return)",
                            duringFailure,
                            retried,
                            expected[2],
                            forBack,
                            forRetry));

                    // And refreshCache(true): its page is no more reusable than any other when its read failed.
                    const bool brokenAgain = mended && connection.execute("ALTER TABLE temp.OfflineFolders RENAME TO OfflineFoldersAside;");
                    if (brokenAgain)
                    {
                        node->refreshCache(true); // reads the third page, and fails
                    }
                    const bool mendedAgain = brokenAgain && connection.execute("ALTER TABLE temp.OfflineFoldersAside RENAME TO OfflineFolders;");
                    TrackId backAgain{-1};
                    TrackId retriedAgain{-1};
                    const auto forBackAgain = mendedAgain ? statementsFor(lastOfFirst, backAgain) : -1;
                    const auto forRetryAgain = mendedAgain ? statementsFor(onThird, retriedAgain) : -1;
                    report.check(
                        brokenAgain && mendedAgain && backAgain == expected[0] && forBackAgain == 2 && retriedAgain == expected[2] && forRetryAgain == 2,
                        std::format("#127: and so is a page that refreshCache(true) failed to read (track {} afterwards, wanted {}; {} and {} "
                                    "statement(s))",
                            retriedAgain,
                            expected[2],
                            forBackAgain,
                            forRetryAgain));

                    // Back to the first page held and the second as the other one, for what follows.
                    std::ignore = node->getTrackIdForRow(firstOfSecond);
                    std::ignore = node->getTrackIdForRow(lastOfFirst);
                }

                // A new sort order drops both pages. Held now: the first page, and the second as the other one.
                const std::vector<SortOrderInfo> byYearDescending{SortOrderInfo{"year", true}};
                const auto expectedDescending = idsOf(byYearDescending, {lastOfFirst, firstOfSecond});
                const bool resorted = shown && node->setSortOrder(byYearDescending);
                TrackId aboveResorted{-1};
                TrackId belowResorted{-1};
                // The first page first: the stale page a missing drop would leave behind is the second one, and it is only served when asked for after another
                // page was loaded.
                const auto forFirstResorted = resorted ? statementsFor(lastOfFirst, aboveResorted) : -1;
                const auto forSecondResorted = resorted ? statementsFor(firstOfSecond, belowResorted) : -1;
                const auto afterSort = forFirstResorted + forSecondResorted;
                report.check(resorted && afterSort == 4 && aboveResorted == expectedDescending[0] && belowResorted == expectedDescending[1] &&
                                 expectedDescending[0] != expected[0] && expectedDescending[1] != expected[1],
                    std::format("#127: a new sort order drops both pages; the rows across the boundary are read again and are the new ones ({} "
                                "statement(s))",
                        afterSort));

                // refreshCache(true) drops the other page too. The track on the third page is given the highest
                // year behind the node's back, which makes it row 0 of this descending view; the node holds the
                // second page (held, asked for last) and the first (other). refreshCache reads the held page again,
                // so row 0 is only right if the other page was dropped: it has to be read again and show that track.
                {
                    const bool pagesHeld = resorted && node->getTrackIdForRow(lastOfFirst) == expectedDescending[0] &&
                                           node->getTrackIdForRow(firstOfSecond) == expectedDescending[1];
                    const TrackId moved = pagesHeld ? idsOf(byYearDescending, {onThird})[0] : -1;
                    int originalYear{-1};
                    {
                        SqliteStatement readYear{direct, std::format("SELECT year FROM Tracks WHERE track_id = {};", moved)};
                        if (readYear.isValid() && readYear.getNextResult())
                        {
                            originalYear = readYear.getInt32(0);
                        }
                    }
                    const bool changed =
                        moved > 0 && originalYear > 0 && direct.execute(std::format("UPDATE Tracks SET year = 9999 WHERE track_id = {};", moved));
                    if (changed)
                    {
                        node->refreshCache(true);
                    }
                    const TrackId nowFirst = changed ? node->getTrackIdForRow(0) : -1;
                    const bool restored = !changed || direct.execute(std::format("UPDATE Tracks SET year = {} WHERE track_id = {};", originalYear, moved));
                    report.check(changed && nowFirst == moved && restored,
                        std::format(
                            "#127: refreshCache(true) drops the other page as well (row 0 shows track {}, the track moved there is {})", nowFirst, moved));
                }

                // #144: playing a track read the view's page again, one statement over the whole view when the
                // sort column has no index. The node now reads the one track and puts it where it is on the pages
                // it holds, unless the view is sorted by what playing changes.
                {
                    INavigationNode *played = new LibraryNode{nullptr, "", "Library", "Libraries"};
                    EnsureNodeIsReleased releasePlayed{played};
                    const bool ready = shown && played->prepareToShowData() && played->setSortOrder(byYear);
                    const auto above = ready ? played->getTrackIdForRow(lastOfFirst) : -1;
                    const auto below = ready ? played->getTrackIdForRow(firstOfSecond) : -1;
                    const auto lastPlayedOnRow = [&](RowIndex_t row)
                    {
                        // The public way to a row's track, which the UI uses to play it.
                        const auto infos = played->getTrackInfosForOperation({row}).trackInfos;
                        return infos.empty() ? Timestamp_t{} : infos.front().last_played;
                    };
                    const auto aboveBefore = lastPlayedOnRow(lastOfFirst);
                    const auto belowBefore = lastPlayedOnRow(firstOfSecond);
                    const auto playCountOnRow = [&](RowIndex_t row)
                    {
                        const auto infos = played->getTrackInfosForOperation({row}).trackInfos;
                        return infos.empty() ? -1 : infos.front().play_count;
                    };
                    const auto abovePlaysBefore = playCountOnRow(lastOfFirst);

                    // Something other than playing changes the track's sort key after its page was read, as a
                    // background analysis can. Taking it into the held row would show it out of the held order.
                    const auto yearOnRow = [&](RowIndex_t row)
                    {
                        const auto infos = played->getTrackInfosForOperation({row}).trackInfos;
                        return infos.empty() ? -1 : infos.front().year;
                    };
                    const auto aboveYear = yearOnRow(lastOfFirst);
                    const bool yearChanged =
                        ready && aboveYear >= 0 && direct.execute(std::format("UPDATE Tracks SET year = {} WHERE track_id = {};", aboveYear + 500, above));

                    bool reread{true};
                    int statements{0};
                    for (const auto trackId : {above, below})
                    {
                        const bool counted = ready && trackDb.incrementTrackPlayCount(trackId).isOk();
                        statements += SqliteDatabaseTestAccess::statementsRunBy(connection,
                            [&]()
                            {
                                reread = played->refreshAfterTrackPlayed(trackId) || !counted;
                            });
                    }
                    Timestamp_t aboveAfter{};
                    Timestamp_t belowAfter{};
                    std::optional<RowIndex_t> aboveRow;
                    std::optional<RowIndex_t> belowRow;
                    // What the UI does next: show the rows, and find the playing track's row to highlight it.
                    const auto statementsToShow = SqliteDatabaseTestAccess::statementsRunBy(connection,
                        [&]()
                        {
                            aboveAfter = lastPlayedOnRow(lastOfFirst);
                            belowAfter = lastPlayedOnRow(firstOfSecond);
                            aboveRow = played->getRowForTrackId(above);
                            belowRow = played->getRowForTrackId(below);
                        });
                    report.check(ready && !reread && aboveAfter > aboveBefore && belowAfter > belowBefore && statements == 4 && statementsToShow == 0 &&
                                     aboveRow == lastOfFirst && belowRow == firstOfSecond,
                        std::format("#144: after a track is played, a view not sorted by play shows its new last-played time on both held pages, and finds "
                                    "both tracks' rows, without reading a page (read again: {}, {} statement(s) for two tracks, {} to show them and find "
                                    "their rows, newer: {} and {}, rows {} and {})",
                            reread,
                            statements,
                            statementsToShow,
                            aboveAfter > aboveBefore,
                            belowAfter > belowBefore,
                            aboveRow.value_or(-1),
                            belowRow.value_or(-1)));

                    // #203: the count is read with the row, updated with the play, and shown in its column.
                    const auto &playColumns = played->getColumns();
                    const auto playCountColumn = std::ranges::find(playColumns, std::string{"play_count"}, &DataColumn::sqlId);
                    const auto abovePlaysAfter = playCountOnRow(lastOfFirst);
                    const auto playCountText =
                        playCountColumn == playColumns.end() ? std::string{"(no column)"} : played->getCellRenderInfo(lastOfFirst, playCountColumn->index).text;
                    report.check(ready && abovePlaysBefore >= 0 && abovePlaysAfter == abovePlaysBefore + 1 && playCountText == std::to_string(abovePlaysAfter),
                        std::format("#203: a row holds the track's play count, a play updates it, and the Play Count column shows it (before {}, after "
                                    "{}, shown '{}')",
                            abovePlaysBefore,
                            abovePlaysAfter,
                            playCountText));

                    // saveTrackInfo's UPDATE writes every column from the TrackInfo; it used to write 0 for this one.
                    // The count is read with SQL before and after, so the check does not rest on the decoder.
                    const auto storedPlays = [&]()
                    {
                        SqliteStatement read{connection, std::format("SELECT play_count FROM Tracks WHERE track_id = {};", above)};
                        return read.isValid() && read.getNextResult() ? read.getInt32(0) : -1;
                    };
                    const auto playsBeforeSave = storedPlays();
                    auto aboveSaved = trackDb.getTrackById(above);
                    const bool resaved = aboveSaved && trackDb.saveTrackInfo(*aboveSaved).isOk();
                    const auto playsAfterSave = storedPlays();
                    report.check(resaved && playsBeforeSave > 0 && playsAfterSave == playsBeforeSave,
                        std::format("#203: saving a track read from the database keeps its play count (saved: {}, stored {} before, {} after)",
                            resaved,
                            playsBeforeSave,
                            playsAfterSave));

                    const auto yearShown = yearOnRow(lastOfFirst);
                    const bool yearRestored = !yearChanged || direct.execute(std::format("UPDATE Tracks SET year = {} WHERE track_id = {};", aboveYear, above));
                    report.check(yearChanged && yearRestored && yearShown == aboveYear,
                        std::format("#144: of the played track's row only what playing wrote is taken; a sort key changed meanwhile is not (year "
                                    "on the page {}, in the database {}, shown {})",
                            aboveYear,
                            aboveYear + 500,
                            yearShown));

                    // Sorted by last played, newest first: the track played now moves to row 0, so the page is read again.
                    const bool sortedByPlay = ready && played->setSortOrder({SortOrderInfo{"last_played", true}});
                    const auto firstBefore = sortedByPlay ? played->getTrackIdForRow(0) : -1;
                    const auto movingId = expected[2] != firstBefore ? expected[2] : expected[0];
                    std::this_thread::sleep_for(std::chrono::milliseconds{1100}); // last_played is kept in whole seconds
                    const bool countedMoving = sortedByPlay && trackDb.incrementTrackPlayCount(movingId).isOk();
                    const bool rereadWhenSorted = countedMoving && played->refreshAfterTrackPlayed(movingId);
                    const auto firstAfter = sortedByPlay ? played->getTrackIdForRow(0) : -1;
                    report.check(rereadWhenSorted && firstAfter == movingId,
                        std::format("#144: a view sorted by last played is read again, and the track played now is its first row (read again: {}, row "
                                    "0 was track {}, is {}, played {})",
                            rereadWhenSorted,
                            firstBefore,
                            firstAfter,
                            movingId));

                    // Filtered by play count: a track played once more no longer matches, and leaves the view.
                    INavigationNode *filtered = new LibraryNode{nullptr, "", "Library", "Libraries"};
                    EnsureNodeIsReleased releaseFiltered{filtered};
                    const auto playsBefore = [&]() -> int
                    {
                        SqliteStatement read{connection, std::format("SELECT play_count FROM Tracks WHERE track_id = {};", expected[1])};
                        return read.isValid() && read.getNextResult() ? read.getInt32(0) : -1;
                    }();
                    const bool filterReady = shown && playsBefore >= 0 && filtered->prepareToShowData() && filtered->setSortOrder(byYear) &&
                                             filtered->setSearchTerms({std::format("play_count:<{}", playsBefore + 1)});
                    const bool listedBefore = filterReady && filtered->getRowForTrackId(expected[1]).has_value();
                    const bool countedFiltered = listedBefore && trackDb.incrementTrackPlayCount(expected[1]).isOk();
                    const bool rereadWhenFiltered = countedFiltered && filtered->refreshAfterTrackPlayed(expected[1]);
                    // The held page is looked at first, so a page that kept the track would still name a row for it.
                    const bool shownAfterPlay = !rereadWhenFiltered || filtered->getRowForTrackId(expected[1]).has_value();
                    report.check(listedBefore && rereadWhenFiltered && !shownAfterPlay,
                        std::format("#144: a view filtered by play count is read again, and a track that no longer matches is not on its pages (listed "
                                    "before: {}, read again: {}, still shown: {}, track {})",
                            listedBefore,
                            rereadWhenFiltered,
                            shownAfterPlay,
                            expected[1]));

                    // A working set sorted by last played is in its stored positions, which playing does not change:
                    // the row is updated where it is, nothing is read again, and the set keeps its order.
                    const std::vector<TrackId> members{allIds.begin(), allIds.begin() + 40};
                    const auto wsId = createSet("WsOrder 144", members);
                    const auto sets = wsManager.getWorkingSets(TrackQueryArgs{});
                    const auto wsInfo = std::ranges::find_if(sets,
                        [wsId](const WorkingSetInfo &ws)
                        {
                            return ws.id == wsId;
                        });
                    INavigationNode *wsNode = wsInfo != sets.end() ? new WorkingSetNode{nullptr, *wsInfo} : nullptr;
                    EnsureNodeIsReleased releaseWsNode{wsNode};
                    const bool wsReady = wsNode != nullptr && wsNode->prepareToShowData() && wsNode->setSortOrder({SortOrderInfo{"last_played", true}});
                    const auto wsRows = [&]()
                    {
                        std::vector<TrackId> ids;
                        for (RowIndex_t row = 0; wsReady && row < members.size(); ++row)
                        {
                            ids.push_back(wsNode->getTrackIdForRow(row));
                        }
                        return ids;
                    };
                    const auto wsOrderBefore = wsRows();
                    const auto wsPositionsBefore = wsReady ? positions(wsId) : decltype(positions(wsId)){};
                    const RowIndex_t wsLast{members.size() - 1};
                    const auto wsTrack = wsReady ? wsNode->getTrackIdForRow(wsLast) : -1;
                    const auto wsLastPlayed = [&]()
                    {
                        const auto infos = wsReady ? wsNode->getTrackInfosForOperation({wsLast}).trackInfos : std::vector<TrackInfo>{};
                        return infos.empty() ? Timestamp_t{} : infos.front().last_played;
                    };
                    const auto wsPlayedBefore = wsLastPlayed();
                    const bool wsCounted = wsReady && trackDb.incrementTrackPlayCount(wsTrack).isOk();
                    const bool wsReread = !wsCounted || wsNode->refreshAfterTrackPlayed(wsTrack);
                    const auto wsPlayedAfter = wsLastPlayed();
                    report.check(wsReady && !wsReread && wsPlayedAfter > wsPlayedBefore && wsRows() == wsOrderBefore && positions(wsId) == wsPositionsBefore,
                        std::format("#144: a working set sorted by last played keeps its rows after a play and shows the new time where the track is "
                                    "(read again: {}, newer: {}, same order: {}, same positions: {})",
                            wsReread,
                            wsPlayedAfter > wsPlayedBefore,
                            wsRows() == wsOrderBefore,
                            positions(wsId) == wsPositionsBefore));
                }
            }

            // --- T5a: rows without a position are repaired where they are shown, not by the saved sort ---
            {
                // Saved sort title ascending; half the rows lose their position. track_id order and title
                // order disagree for them, so a repair by the saved sort would move them on screen.
                const std::vector<TrackId> members{allIds.begin(), allIds.begin() + 200};
                const auto setUp = [&](const std::string &name)
                {
                    const auto wsId = createSet(name, members);
                    const std::vector<SortOrderInfo> titleAscending{SortOrderInfo{"title", false}};
                    wsManager.applySortOrder(wsId, titleAscending);
                    direct.execute(std::format("UPDATE WorkingSetTracks SET position = NULL WHERE ws_id = {} AND track_id % 2 = 0;", wsId));
                    return wsId;
                };

                {
                    const auto wsId = setUp("WsOrder T5a shuffle");
                    const auto before = displayed(wsId);
                    // Rows 90..129: the last positioned rows and the first unpositioned ones.
                    const size_t from{90}, to{130};
                    const std::vector<TrackId> selected{before.begin() + from, before.begin() + to};
                    report.check(wsManager.shuffleTracks(wsId, selected), "T5a: shuffle with unpositioned rows succeeded");
                    const auto after = displayed(wsId);

                    bool outsideUnchanged{after.size() == before.size()};
                    for (size_t i = 0; outsideUnchanged && i < before.size(); ++i)
                    {
                        outsideUnchanged = (i >= from && i < to) || after[i] == before[i];
                    }
                    report.check(outsideUnchanged, "T5a: every unselected row, positioned or not, keeps its row");
                    report.check(sameMembers({after.begin() + from, after.begin() + to}, selected), "T5a: the selected rows still hold exactly the selected tracks");
                }

                {
                    const auto wsId = setUp("WsOrder T5a append");
                    const auto before = displayed(wsId);
                    const std::vector<TrackId> added{allIds.begin() + 200, allIds.begin() + 230};
                    report.check(wsManager.addToWorkingSet(wsId, trackInfosFor(added)), "T5a: append with unpositioned rows succeeded");
                    const auto after = displayed(wsId);
                    const bool prefixKept = after.size() == before.size() + added.size() && std::equal(before.begin(), before.end(), after.begin());
                    report.check(prefixKept, "T5a: every existing row keeps its row, and the new tracks all come after them");
                    report.check(sameMembers({after.begin() + static_cast<std::ptrdiff_t>(before.size()), after.end()}, added), "T5a: the rows after them are the new tracks");
                }
            }

            // --- T6a: shuffling under a filter keeps the visible set and leaves hidden rows alone ---
            {
                const auto wsId = createSet("WsOrder T6a", allIds);
                const std::vector<utils::FilterCriterion> after2005{utils::FilterCriterion{"year", ">", "2005", ""}};
                const auto visibleBefore = displayed(wsId, {}, after2005);
                const auto positionsBefore = positions(wsId);
                const std::vector<TrackId> selected{visibleBefore.begin() + 5, visibleBefore.begin() + 45};

                report.check(wsManager.shuffleTracks(wsId, selected), "T6a: shuffle under a filter succeeded");
                const auto visibleAfter = displayed(wsId, {}, after2005);
                const auto positionsAfter = positions(wsId);

                bool hiddenUnchanged{true};
                for (const auto &[id, position] : positionsBefore)
                {
                    if (std::ranges::find(visibleBefore, id) == visibleBefore.end())
                    {
                        hiddenUnchanged = hiddenUnchanged && positionsAfter.at(id) == position;
                    }
                }
                bool outsideUnchanged{visibleAfter.size() == visibleBefore.size()};
                for (size_t i = 0; outsideUnchanged && i < visibleBefore.size(); ++i)
                {
                    outsideUnchanged = (i >= 5 && i < 45) || visibleAfter[i] == visibleBefore[i];
                }
                report.check(sameMembers(visibleAfter, visibleBefore), "T6a: the filtered view shows the same tracks after the shuffle");
                report.check(outsideUnchanged && sameMembers({visibleAfter.begin() + 5, visibleAfter.begin() + 45}, selected),
                    "T6a: only the selected visible rows traded places");
                report.check(hiddenUnchanged, "T6a: no track hidden by the filter changed position");
            }

            // --- #75: a set created from a view filtered without search text holds only what the filter shows ---
            {
                const std::vector<utils::FilterCriterion> after2005{utils::FilterCriterion{"year", ">", "2005", ""}};
                const auto idsWhere = [&direct](const std::string &condition)
                {
                    std::vector<TrackId> ids;
                    SqliteStatement stmt{direct, std::format("SELECT track_id FROM Tracks WHERE {} ORDER BY track_id;", condition)};
                    while (stmt.getNextResult())
                    {
                        ids.push_back(stmt.getInt64(0));
                    }
                    return ids;
                };
                const auto membersOf = [&membersOrderedBy](WorkingSetId wsId)
                {
                    return membersOrderedBy(wsId, "t.track_id");
                };

                TrackQueryArgs args{};
                args.folderIds = {folderId};
                args.filterCriteria = after2005;
                WorkingSetInfo created{};
                report.check(wsManager.createWorkingSetFromQuery(args, "WsOrder #75 folder", created), "#75: a set could be created from a folder view with a filter");
                const auto expected = idsWhere(std::format("folder_id = {} AND year > 2005", folderId));
                report.check(!expected.empty() && membersOf(created.id) == expected,
                    std::format("#75: it holds the {} tracks the filter shows, not the folder's {}", expected.size(), allIds.size()));

                // With offline tracks shown and no folder, set or mix, the filter is the whole WHERE clause.
                const auto offlineShownBefore = config::theSettings.uiSettings.showOfflineTracks.get();
                config::theSettings.uiSettings.showOfflineTracks.set(true);
                TrackQueryArgs libraryArgs{};
                libraryArgs.filterCriteria = after2005;
                WorkingSetInfo fromLibrary{};
                const bool createdFromLibrary = wsManager.createWorkingSetFromQuery(libraryArgs, "WsOrder #75 library", fromLibrary);
                libraryArgs.usePaging = false;
                const auto shownInLibrary = trackDb.getTracks(libraryArgs).size();
                config::theSettings.uiSettings.showOfflineTracks.set(offlineShownBefore);
                const auto expectedInLibrary = idsWhere("year > 2005");
                report.check(createdFromLibrary && membersOf(fromLibrary.id) == expectedInLibrary,
                    std::format("#75: with offline tracks shown, a set from the filtered library holds the {} filtered tracks", expectedInLibrary.size()));
                report.check(shownInLibrary == expectedInLibrary.size(),
                    std::format("#75: and the filtered library view itself shows them ({} of {})", shownInLibrary, expectedInLibrary.size()));
            }

            // --- #74: a set whose tracks could not be inserted is not created ---
            {
                // A trigger from the second connection; the library's connection sees the schema change.
                const bool armed = direct.execute("CREATE TRIGGER wsorder_fail_insert BEFORE INSERT ON WorkingSetTracks "
                                                  "BEGIN SELECT RAISE(ABORT, 'wsorder self test'); END;");
                report.check(armed, "#74: an insert into WorkingSetTracks could be made to fail");
                TrackQueryArgs args{};
                args.folderIds = {folderId};
                WorkingSetInfo created{};
                const bool reported = wsManager.createWorkingSetFromQuery(args, "WsOrder #74", created);
                direct.execute("DROP TRIGGER IF EXISTS wsorder_fail_insert;");

                SqliteStatement stmt{direct, "SELECT COUNT(*) FROM WorkingSets WHERE name = 'WsOrder #74';"};
                const auto stored = stmt.getNextResult() ? stmt.getInt64(0) : -1;
                report.check(!reported, "#74: creation reports failure when its tracks could not be inserted");
                report.check(stored == 0, std::format("#74: and leaves no working set behind ({} found)", stored));
            }

            // --- #76: a set from a folder without its subfolders holds the folder's own tracks ---
            {
                // A subfolder with one track, which only a recursive set would take.
                const bool built = direct.execute(std::format("INSERT INTO Folders (parent_id, name, root_path, actual_path) VALUES "
                                                              "({}, 'child', 'c:\\wsorder-selftest\\child', 'C:\\wsorder-selftest\\child');",
                                       folderId)) &&
                    direct.execute(std::format("INSERT INTO Tracks (folder_id, filename) VALUES ({}, 'child.wav');", direct.getLastInsertRowId()));
                report.check(built, std::format("#76: a subfolder with a track could be added ({})", direct.getLastError()));

                WorkingSetInfo created{};
                report.check(wsManager.createWorkingSetFromVirtualFolder(folderId, "WsOrder #76", created, false),
                    "#76: a set could be created from a folder without its subfolders");
                report.check(membersOrderedBy(created.id, "t.track_id") == allIds,
                    std::format("#76: it holds the folder's {} tracks and not the subfolder's", allIds.size()));
            }

            // --- T7: a v32 library is numbered by the sort each set was displayed by ---
            {
                const auto workRoot = selfTestRoot / "wsorder-migration";
                const auto dbPath = workRoot / "v32.db";
                std::error_code ec;
                std::filesystem::remove_all(workRoot, ec);
                std::filesystem::create_directories(workRoot, ec);

                {
                    SqliteTrackDatabase fresh;
                    report.check(fresh.connect(dbPath).isOk(), "T7: a scratch database could be created");
                }

                std::vector<TrackId> titleOrder, bpmOrder;
                {
                    SqliteDatabase seed;
                    // Put WorkingSetTracks back into its v32 shape, with two sets in it: one sorted by
                    // title, one with no sort at all, which displayed in whatever order SQLite chose and
                    // is given BPM ascending.
                    const bool seeded = seed.open(pathToString(dbPath)) &&
                        seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'v32', 'c:\\v32');") &&
                        seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, title, bpm) VALUES "
                                     "(1, 1, 'a.wav', 'Delta', 120000), (2, 1, 'b.wav', 'alpha', NULL), (3, 1, 'c.wav', 'Charlie', 90000), "
                                     "(4, 1, 'd.wav', 'bravo', 100000), (5, 1, 'e.wav', 'Echo', NULL);") &&
                        seed.execute("DROP INDEX idx_workingsettracks_position;") &&
                        seed.execute("ALTER TABLE WorkingSetTracks DROP COLUMN position;") &&
                        seed.execute("INSERT INTO WorkingSets (ws_id, name, sort_order) VALUES (1, 'by title', '[{\"column\":\"title\",\"descending\":false}]'), "
                                     "(2, 'unsorted', NULL);") &&
                        seed.execute("INSERT INTO WorkingSetTracks (ws_id, track_id) VALUES (1, 1), (1, 2), (1, 3), (1, 4), (1, 5), (2, 1), (2, 2), (2, 3), (2, 4), (2, 5);") &&
                        seed.execute("UPDATE SchemaInfo SET value = '32' WHERE key = 'schema_version';");
                    report.check(seeded, std::format("T7: a v32-shaped database with two working sets could be seeded ({})", seed.getLastError()));
                    // Expected: what the old query showed for set 1, and BPM ascending for set 2.
                    titleOrder = {2, 4, 3, 1, 5};
                    bpmOrder = {2, 5, 3, 4, 1};
                }

                {
                    SqliteTrackDatabase migrated;
                    report.check(migrated.connect(dbPath).isOk(), "T7: it migrates to 33");
                }

                SqliteDatabase check;
                if (check.open(pathToString(dbPath)))
                {
                    const auto orderOf = [&check](WorkingSetId wsId)
                    {
                        std::vector<TrackId> ids;
                        SqliteStatement stmt{check, "SELECT track_id FROM WorkingSetTracks WHERE ws_id = ? ORDER BY position;"};
                        stmt.addParam(wsId);
                        while (stmt.getNextResult())
                        {
                            ids.push_back(stmt.getInt64(0));
                        }
                        return ids;
                    };
                    SqliteStatement unnumbered{check, "SELECT COUNT(*) FROM WorkingSetTracks WHERE position IS NULL;"};
                    report.check(unnumbered.getNextResult() && unnumbered.getInt64(0) == 0, "T7: every row has a position after the migration");
                    report.check(orderOf(1) == titleOrder, "T7: the set sorted by title is numbered in the order it was displayed in");
                    report.check(orderOf(2) == bpmOrder, "T7: the set with no sort is numbered BPM ascending");
                    SqliteStatement sort{check, "SELECT sort_order FROM WorkingSets WHERE ws_id = 2;"};
                    report.check(sort.getNextResult() && parseSortOrderJson(sort.getText(0)) == defaultWorkingSetSortOrder(),
                        "T7: and is saved as sorted by BPM ascending");
                }
                else
                {
                    report.check(false, "T7: the migrated database could be reopened");
                }
            }

            // --- T8: reads that fail part way are failures, in the migration and in the shuffle ---
            //
            // Both make a table answer with some of its rows and then raise, the technique the timeline
            // suite uses: abs() of the most negative integer is a runtime error, so the statement prepares
            // and the failure lands in the middle of the iteration, where only hasError() can see it.
            {
                const auto workRoot = selfTestRoot / "wsorder-partial";
                std::error_code ec;
                std::filesystem::remove_all(workRoot, ec);
                std::filesystem::create_directories(workRoot, ec);

                // The migration: WorkingSets yields set 1 and then fails on set 2. Reading only set 1 and
                // carrying on would number it, stamp 33 and commit, and set 2 would never be numbered.
                {
                    const auto dbPath = workRoot / "migration.db";
                    {
                        SqliteTrackDatabase fresh;
                        report.check(fresh.connect(dbPath).isOk(), "T8: a scratch database for the failing migration read could be created");
                    }
                    {
                        SqliteDatabase seed;
                        const bool seeded = seed.open(pathToString(dbPath)) && seed.execute("PRAGMA legacy_alter_table=ON;") &&
                            seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'p', 'c:\\p');") &&
                            seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, title, bpm) VALUES (1, 1, 'a.wav', 'B', 1000), (2, 1, 'b.wav', 'A', 2000);") &&
                            seed.execute("DROP INDEX idx_workingsettracks_position;") &&
                            seed.execute("ALTER TABLE WorkingSetTracks DROP COLUMN position;") &&
                            seed.execute("INSERT INTO WorkingSets (ws_id, name, sort_order) VALUES (1, 'one', '[{\"column\":\"title\",\"descending\":false}]'), (2, 'two', NULL);") &&
                            seed.execute("INSERT INTO WorkingSetTracks (ws_id, track_id) VALUES (1, 1), (1, 2), (2, 1), (2, 2);") &&
                            seed.execute("ALTER TABLE WorkingSets RENAME TO WorkingSets_real;") &&
                            seed.execute("CREATE VIEW WorkingSets AS SELECT ws_id, name, timestamp, "
                                         "CASE WHEN ws_id = 2 THEN abs(-9223372036854775807 - 1) ELSE sort_order END AS sort_order, next_mix_number "
                                         "FROM WorkingSets_real ORDER BY ws_id;") &&
                            seed.execute("UPDATE SchemaInfo SET value = '32' WHERE key = 'schema_version';");
                        report.check(seeded, std::format("T8: a v32 database whose WorkingSets fails part way could be seeded ({})", seed.getLastError()));
                    }
                    {
                        SqliteTrackDatabase migrating;
                        report.check(!migrating.connect(dbPath).isOk(), "T8: the migration fails when its read of the working sets fails part way");
                    }
                    SqliteDatabase after;
                    if (after.open(pathToString(dbPath)))
                    {
                        SqliteStatement version{after, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
                        report.check(version.getNextResult() && version.getText(0) == "32", "T8: and the schema stays at 32, so the next open tries again");
                        SqliteStatement column{after, "SELECT COUNT(*) FROM pragma_table_info('WorkingSetTracks') WHERE name = 'position';"};
                        report.check(column.getNextResult() && column.getInt64(0) == 0, "T8: with nothing of the rung left behind");
                    }
                }

                // The shuffle: WorkingSetTracks serves its rows until a write has gone through it, then
                // fails part way through the next read. The repair before the shuffle is that write, so
                // the shuffle's own read is the one that fails, after it has returned some rows.
                {
                    const auto dbPath = workRoot / "shuffle.db";
                    {
                        SqliteTrackDatabase fresh;
                        report.check(fresh.connect(dbPath).isOk(), "T8: a scratch database for the failing shuffle read could be created");
                    }
                    SqliteDatabase db;
                    const bool seeded = db.open(pathToString(dbPath)) && db.execute("PRAGMA legacy_alter_table=ON;") &&
                        db.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'p', 'c:\\p');") &&
                        db.execute("INSERT INTO Tracks (track_id, folder_id, filename) VALUES (1, 1, 'a.wav'), (2, 1, 'b.wav'), (3, 1, 'c.wav'), (4, 1, 'd.wav'), (5, 1, 'e.wav');") &&
                        db.execute("INSERT INTO WorkingSets (ws_id, name) VALUES (1, 'one');") &&
                        db.execute("INSERT INTO WorkingSetTracks (ws_id, track_id, position) VALUES (1, 1, 1), (1, 2, 2), (1, 3, 3), (1, 4, 4), (1, 5, NULL);") &&
                        db.execute("ALTER TABLE WorkingSetTracks RENAME TO WorkingSetTracks_real;") &&
                        db.execute("CREATE TABLE Sabotage (armed INTEGER);") && db.execute("INSERT INTO Sabotage VALUES (0);") &&
                        db.execute("CREATE VIEW WorkingSetTracks AS SELECT ws_id, track_id, "
                                   "CASE WHEN track_id = 4 AND (SELECT armed FROM Sabotage) = 1 THEN abs(-9223372036854775807 - 1) ELSE position END AS position "
                                   "FROM WorkingSetTracks_real;") &&
                        db.execute("CREATE TRIGGER wst_update INSTEAD OF UPDATE ON WorkingSetTracks BEGIN "
                                   "UPDATE WorkingSetTracks_real SET position = NEW.position WHERE ws_id = OLD.ws_id AND track_id = OLD.track_id; "
                                   "UPDATE Sabotage SET armed = 1; END;");
                    report.check(seeded, std::format("T8: a working set whose positions fail part way through a read could be seeded ({})", db.getLastError()));

                    SqliteWorkingSetManager scratchManager{db};
                    IWorkingSetManager &manager = scratchManager;
                    report.check(!manager.shuffleTracks(1, {1, 2, 3, 4, 5}), "T8: the shuffle fails when its read of the positions fails part way");

                    std::vector<std::string> left;
                    SqliteStatement stmt{db, "SELECT track_id, COALESCE(position, 'NULL') FROM WorkingSetTracks_real ORDER BY track_id;"};
                    while (stmt.getNextResult())
                    {
                        left.push_back(std::format("{}:{}", stmt.getInt64(0), stmt.getText(1)));
                    }
                    const std::vector<std::string> untouched{"1:1", "2:2", "3:3", "4:4", "5:NULL"};
                    report.check(left == untouched, "T8: and nothing it wrote is left behind, not the repair and not a partial shuffle");
                }
            }

            writeResultsFile(resultsPath, title, report);
            spdlog::info("[SelfTest] Working set order test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

        int runBpmSkipReportSelfTest(const std::filesystem::path &selfTestRoot, const std::filesystem::path &databasePath)
        {
            Report report;
            const auto resultsPath = selfTestRoot / "bpmskip-results.txt";
            constexpr const char *title = "jucyaudio BPM skip report self test";
            const auto workRoot = selfTestRoot / "bpmskip-library";

            spdlog::info("[SelfTest] Starting BPM skip report self test. Root: {}", pathToString(selfTestRoot));

            const auto stop = [&](const std::string &why)
            {
                report.abort(why);
                writeResultsFile(resultsPath, title, report);
                return 1;
            };

            std::error_code ec;
            std::filesystem::remove_all(workRoot, ec);
            std::filesystem::create_directories(workRoot, ec);
            if (ec)
            {
                return stop(std::format("Could not create {}: {}", pathToString(workRoot), ec.message()));
            }

            // One file of each kind the task can tell apart, and two it should simply analyze:
            // - good.wav, a valid WAV;
            // - padded.mp3, a valid VBR MP3 with bytes the ID3v2 tag does not declare between the tag
            //   and the first frame. The decoder reads it; the pre-check used to reject it (#77);
            // - noise.wav and bogus.mp3, the same garbage under two extensions. Both reach the decoder
            //   now, which refuses both;
            // - lowrate.mp3, a single 32 kbps frame header: the bitrate rule skips it, a policy;
            // - missing.wav, a track with no file.
            const std::string garbage(4096, '\x5a');
            const auto writeBytes = [](const std::filesystem::path &path, const std::string &bytes)
            {
                std::ofstream out{path, std::ios::binary};
                out << bytes;
                return static_cast<bool>(out);
            };
            // MPEG-1 Layer III, no CRC, bitrate index 1 (32 kbps), 44.1 kHz - then zeros.
            const std::string lowRate = std::string{"\xFF\xFB\x10\xC4", 4} + std::string(2048, '\0');
            std::vector<unsigned char> frames;
            const auto encodeError = encodeVbrMp3Frames(frames);
            if (!encodeError.empty())
            {
                return stop("Could not encode the padded MP3 fixture: " + encodeError);
            }
            if (!writeSilentWav(workRoot / "good.wav", 44100) || !writeBytes(workRoot / "noise.wav", garbage) ||
                !writeBytes(workRoot / "bogus.mp3", garbage) || !writeBytes(workRoot / "lowrate.mp3", lowRate) ||
                !writeMp3WithPaddingAfterId3v2(workRoot / "padded.mp3", frames, kDeclaredId3Padding, kExtraPaddingAfterId3))
            {
                return stop("Could not write the fixture files.");
            }

            auto &trackDb = theTrackLibrary.getTrackDatabase();
            if (!trackDb.getLibraryRootManager().addRoot(pathToString(workRoot)).has_value())
            {
                return stop("Could not add the fixture folder as a library root.");
            }
            const auto folderId = trackDb.getFolderDatabase().findOrCreateFolderByPath(workRoot);
            if (folderId <= 0)
            {
                return stop("Could not create the fixture folder.");
            }

            {
                SqliteDatabase direct;
                const bool inserted = direct.open(pathToString(databasePath)) &&
                    direct.execute(std::format("INSERT INTO Tracks (folder_id, filename) VALUES ({0}, 'good.wav'), ({0}, 'noise.wav'), "
                                               "({0}, 'bogus.mp3'), ({0}, 'missing.wav'), ({0}, 'padded.mp3'), ({0}, 'lowrate.mp3');",
                        folderId));
                if (!inserted)
                {
                    return stop(std::format("Could not insert the fixture tracks: {}", direct.getLastError()));
                }
            }

            TrackQueryArgs args{};
            args.folderIds = {folderId};
            args.usePaging = false;
            auto tracks = trackDb.getTracks(args);
            std::map<std::string, TrackId> idOf;
            for (const auto &track : tracks)
            {
                idOf[track.filename] = track.trackId;
            }
            if (idOf.size() != 6)
            {
                return stop(std::format("Expected 6 fixture tracks, found {}.", idOf.size()));
            }

            std::atomic<bool> cancel{false};
            bool succeeded = false;
            auto *task = new background_tasks::BpmAnalysisTask{tracks};
            ILongRunningTask &asTask = *task;
            // A real progress callback, not nullptr: the task calls it unconditionally, as TaskDialog always supplies one.
            asTask.run(
                [](int, const std::string &) {},
                [&succeeded](bool success, const std::string &)
                {
                    succeeded = success;
                },
                cancel);
            const auto skipped = task->getSkippedTracks();
            task->release(REFCOUNT_DEBUG_ARGS);

            report.check(succeeded, "the analysis ran to the end");

            std::map<std::string, background_tasks::SkipReason> reasonOf;
            for (const auto &entry : skipped)
            {
                reasonOf[entry.track.filename] = entry.reason;
            }
            using background_tasks::SkipReason;
            report.check(skipped.size() == 4, std::format("four tracks were skipped ({})", skipped.size()));
            report.check(!reasonOf.contains("good.wav"), "the playable WAV was analyzed, not skipped");
            report.check(!reasonOf.contains("padded.mp3"), "the MP3 with undeclared padding after its ID3v2 tag was analyzed, not skipped (#77)");
            report.check(reasonOf.contains("missing.wav") && reasonOf["missing.wav"] == SkipReason::FileMissing, "the track without a file is reported as missing");
            report.check(reasonOf.contains("noise.wav") && reasonOf["noise.wav"] == SkipReason::NoDecoder, "the WAV no decoder accepts is reported as such");
            report.check(reasonOf.contains("bogus.mp3") && reasonOf["bogus.mp3"] == SkipReason::NoDecoder,
                "the garbage MP3 reaches the decoder and is reported as undecodable, not turned down by the pre-check");
            report.check(reasonOf.contains("lowrate.mp3") && reasonOf["lowrate.mp3"] == SkipReason::Mp3PreCheck, "the 32 kbps MP3 is skipped by the bitrate rule");

            // Only the tracks known to be broken are offered for removal from the working set.
            auto removable = background_tasks::removableTrackIds(skipped);
            std::ranges::sort(removable);
            std::vector<TrackId> expectedRemovable{idOf["missing.wav"], idOf["noise.wav"], idOf["bogus.mp3"]};
            std::ranges::sort(expectedRemovable);
            report.check(removable == expectedRemovable, "the missing and the two undecodable tracks are offered for removal, the policy skip is not");

            // What the report's two buttons do, through the same function its callback calls. Two working
            // sets hold all six tracks; the analysis is taken to have run on the first.
            {
                auto &wsManager = theTrackLibrary.getWorkingSetManager();
                WorkingSetInfo analyzed{}, other{};
                const bool created = wsManager.createWorkingSetFromTrackInfos(tracks, "BpmSkip analyzed", analyzed) &&
                    wsManager.createWorkingSetFromTrackInfos(tracks, "BpmSkip other", other);
                report.check(created, "two working sets holding all six tracks could be created");

                const auto membersOf = [&trackDb](WorkingSetId wsId)
                {
                    TrackQueryArgs members{};
                    members.workingSetId = wsId;
                    members.usePaging = false;
                    std::vector<std::string> names;
                    for (const auto &track : trackDb.getTracks(members))
                    {
                        names.push_back(track.filename);
                    }
                    std::ranges::sort(names);
                    return names;
                };
                const std::vector<std::string> all{"bogus.mp3", "good.wav", "lowrate.mp3", "missing.wav", "noise.wav", "padded.mp3"};

                const auto kept = background_tasks::applySkippedTracksChoice(wsManager, analyzed.id, skipped, false);
                report.check(kept == size_t{0} && membersOf(analyzed.id) == all && membersOf(other.id) == all,
                    "Keep All changes no working set");

                const auto removed = background_tasks::applySkippedTracksChoice(wsManager, analyzed.id, skipped, true);
                report.check(removed == size_t{3}, std::format("Remove reports the three unreadable tracks ({})", removed ? std::to_string(*removed) : "failed"));
                const std::vector<std::string> remaining{"good.wav", "lowrate.mp3", "padded.mp3"};
                report.check(membersOf(analyzed.id) == remaining, "Remove takes the unreadable tracks out of the analyzed set, and keeps the policy skip");
                report.check(membersOf(other.id) == all, "and leaves every membership of the other working set alone");

                // Finalizing a mix takes its tracks out of the working set it was built from. The DELETE that does it
                // lists the track ids in SQL text built with StringWriter (#174/#175 rewrote StringWriter). Two of the
                // six go into a mix built from one set; afterwards that set holds the other four, and a second set
                // holding all six is untouched.
                WorkingSetInfo source{}, bystander{};
                const bool setsCreated = wsManager.createWorkingSetFromTrackInfos(tracks, "BpmSkip finalize source", source) &&
                    wsManager.createWorkingSetFromTrackInfos(tracks, "BpmSkip finalize bystander", bystander);
                MixInfo finalized{};
                finalized.name = "BpmSkip finalized mix";
                finalized.source_ws_id = source.id;
                std::vector<MixTrack> mixTracks(2);
                mixTracks[0].trackId = idOf["good.wav"];
                mixTracks[0].orderInMix = 0;
                mixTracks[1].trackId = idOf["padded.mp3"];
                mixTracks[1].orderInMix = 1;
                const bool mixCreated = setsCreated && theTrackLibrary.getMixManager().createOrUpdateMix(finalized, mixTracks) && finalized.mixId > 0;
                const bool finalizedOk = mixCreated && theTrackLibrary.getMixManager().finalizeMix(finalized.mixId);
                const std::vector<std::string> afterFinalize{"bogus.mp3", "lowrate.mp3", "missing.wav", "noise.wav"};
                const auto sourceMembers = membersOf(source.id);
                report.check(finalizedOk && sourceMembers == afterFinalize && membersOf(bystander.id) == all,
                    std::format("finalizing a mix removes exactly its tracks from its source working set and no other "
                                "(sets={}, mix={}, finalized={}, source keeps {} of 6)",
                        setsCreated,
                        mixCreated,
                        finalizedOk,
                        sourceMembers.size()));
            }

            const auto summary = background_tasks::summarizeSkippedTracks(skipped);
            report.check(summary == "4 skipped: 1 file missing, 1 skipped by the MP3 size/bitrate rule, 2 no decoder could open it.",
                std::format("the summary counts each reason (said: '{}')", summary));

            // What is marked: a track that could not be read is bad_format; a policy skip is not, and an
            // analyzed track is ok (#77).
            SqliteDatabase check;
            if (check.open(pathToString(databasePath)))
            {
                const auto statusOf = [&check](TrackId id)
                {
                    SqliteStatement stmt{check, "SELECT status FROM Tracks WHERE track_id = ?;"};
                    stmt.addParam(id);
                    return stmt.getNextResult() ? stmt.getText(0) : std::string{"<none>"};
                };
                report.check(statusOf(idOf["missing.wav"]) == "bad_format" && statusOf(idOf["noise.wav"]) == "bad_format" &&
                        statusOf(idOf["bogus.mp3"]) == "bad_format",
                    "the unreadable tracks are marked bad_format");
                report.check(statusOf(idOf["lowrate.mp3"]) == "unknown", std::format("the policy skip is not marked ({})", statusOf(idOf["lowrate.mp3"])));
                report.check(statusOf(idOf["good.wav"]) == "ok" && statusOf(idOf["padded.mp3"]) == "ok",
                    std::format("the analyzed tracks are marked ok ({}, {})", statusOf(idOf["good.wav"]), statusOf(idOf["padded.mp3"])));
            }
            else
            {
                report.check(false, "the library could be reopened to read the statuses");
            }

            // --- A file that opens and then fails to decode is a read error, not an analyzed track ---
            //
            // Through analyzeTrack, which is what the task calls for each track, with a format manager that
            // has the basic formats and the failing one. Before the fix the half-read buffer was analyzed,
            // and its BPM stored with status ok.
            {
                juce::AudioFormatManager formats;
                formats.registerBasicFormats();
                formats.registerFormat(new FailingReadFormat{}, false);

                const auto failPath = workRoot / "opens-then-fails.failread";
                report.check(writeBytes(failPath, garbage), "a file for the failing reader could be written");

                const auto failed = background_tasks::analyzeTrack(formats, failPath);
                report.check(!failed.metadata.has_value() && failed.reason == SkipReason::ReadError,
                    std::format("a file whose reader opens and then fails to read is a read error ({})", failed.detail));

                // The control: the same manager analyzes a file it can read, so the failure above is the
                // reader's and not the manager's.
                const auto good = background_tasks::analyzeTrack(formats, workRoot / "good.wav");
                report.check(good.metadata.has_value(), "while a readable file through the same manager is analyzed");
            }

            // --- Mp3QuickCheck::audioStart on truncated headers (#79) ---
            //
            // It used to read the "ID3" magic and the four size bytes without checking how many bytes it
            // got, and compute the tag size from whatever the arrays held. Each case here stops short of
            // a complete header and must be "cannot tell", not a size.
            {
                const auto startOf = [](const std::string &bytes)
                {
                    std::istringstream stream{bytes};
                    return background_tasks::Mp3QuickCheck::audioStart(stream);
                };
                const std::string fullHeader{"ID3\x03\x00\x00\x00\x00\x08\x00", 10}; // declares 0x08 << 7 = 1024 bytes
                report.check(!startOf("").has_value(), "#79: an empty file has no audio start");
                report.check(!startOf("ID").has_value(), "#79: two bytes are too few to tell whether there is a tag");
                report.check(!startOf(fullHeader.substr(0, 6)).has_value(), "#79: an ID3 header cut off before its size is too short to tell");
                report.check(!startOf(fullHeader.substr(0, 9)).has_value(), "#79: and so is one cut off inside its size");
                report.check(startOf(fullHeader) == size_t{1034}, "#79: a complete header gives 10 plus the size it declares");
                report.check(startOf(std::string{"\xFF\xFB\x90\x00", 4}) == size_t{0}, "#79: a file without a tag starts at 0");

                // And the whole check on such a file: the decoder decides, nothing is skipped.
                const auto truncatedPath = workRoot / "truncated-id3.mp3";
                report.check(writeBytes(truncatedPath, fullHeader.substr(0, 7)), "#79: a truncated ID3 file could be written");
                const auto info = background_tasks::Mp3QuickCheck::checkMp3File(truncatedPath);
                report.check(info.has_value() && !info->isValid, "#79: checkMp3File leaves a file with a truncated ID3 header to the decoder");
            }

            // --- #93: progress reports do not hold back the partial commit ---
            //
            // The coordinator kept one timestamp for both its 5 s partial commit and its 500 ms progress
            // report, and each report reset it, so the commit never came due. Driven here the way the loop
            // drives it: a step every 50 ms of simulated time, reporting whenever a report is due.
            {
                const auto start = std::chrono::steady_clock::now();
                background_tasks::BatchClock clock{start};
                std::optional<std::chrono::milliseconds> firstCommitDue;
                int reports = 0;
                for (int step = 1; step <= 120 && !firstCommitDue; ++step)
                {
                    const auto now = start + std::chrono::milliseconds{50 * step};
                    if (clock.commitDue(now))
                    {
                        firstCommitDue = std::chrono::duration_cast<std::chrono::milliseconds>(now - start);
                    }
                    if (clock.reportDue(now))
                    {
                        clock.reported(now);
                        ++reports;
                    }
                }
                report.check(reports >= 9, std::format("#93: progress was reported along the way ({} reports)", reports));
                report.check(firstCommitDue.has_value() && firstCommitDue->count() > 5000 && firstCommitDue->count() <= 5100,
                    std::format(
                        "#93: and the partial commit came due just after 5 s regardless ({} ms)", firstCommitDue.has_value() ? firstCommitDue->count() : -1));
            }

            // --- #93: a real analysis run writes a partial batch on time, and a cancel keeps it ---
            //
            // The same timing through BpmAnalysisTask itself: one worker, so most of the work is still queued,
            // and a clock that moves 2.6 s per pass of the coordinator - past the 500 ms progress interval on
            // every pass, so with the old shared timestamp the 5 s commit never came due. The progress callback
            // cancels as soon as it reports a track written. What must hold: the run ends cancelled, and the
            // tracks it reported written are in the database.
            {
                const auto slowRoot = workRoot / "slow";
                std::filesystem::create_directories(slowRoot, ec);
                const bool written = writeSilentWav(slowRoot / "source.wav", 44100 * 10);
                bool linked = written;
                for (int i = 0; linked && i < 40; ++i)
                {
                    // A hard link where the volume allows one (one file's worth of disk for forty), a copy where
                    // it does not.
                    const auto target = slowRoot / std::format("slow-{:02}.wav", i);
                    std::error_code linkError;
                    std::filesystem::create_hard_link(slowRoot / "source.wav", target, linkError);
                    if (linkError)
                    {
                        linkError.clear();
                        std::filesystem::copy_file(slowRoot / "source.wav", target, std::filesystem::copy_options::overwrite_existing, linkError);
                    }
                    linked = !linkError;
                }
                const auto slowFolder = linked ? trackDb.getFolderDatabase().findOrCreateFolderByPath(slowRoot) : FolderId{-1};
                bool inserted = slowFolder > 0;
                if (inserted)
                {
                    SqliteDatabase direct;
                    std::string values;
                    for (int i = 0; i < 40; ++i)
                    {
                        values += std::format("{}({}, 'slow-{:02}.wav')", i == 0 ? "" : ", ", slowFolder, i);
                    }
                    inserted = direct.open(pathToString(databasePath)) && direct.execute("INSERT INTO Tracks (folder_id, filename) VALUES " + values + ";");
                }
                report.check(inserted, "#93: forty ten-second tracks were staged for a slow run");
                if (inserted)
                {
                    TrackQueryArgs slowArgs{};
                    slowArgs.folderIds = {slowFolder};
                    slowArgs.usePaging = false;
                    const auto slowTracks = trackDb.getTracks(slowArgs);

                    auto *task = new background_tasks::BpmAnalysisTask{slowTracks};
                    background_tasks::BpmAnalysisTaskTestAccess::setWorkerCount(*task, 1);
                    const auto start = std::chrono::steady_clock::now();
                    auto passes = std::make_shared<int>(0);
                    background_tasks::BpmAnalysisTaskTestAccess::setClock(*task,
                        [start, passes]()
                        {
                            return start + std::chrono::milliseconds{2600} * (*passes)++;
                        });

                    std::atomic<bool> cancel{false};
                    size_t reportedWritten = 0;
                    std::string finalMessage;
                    ILongRunningTask &asTask = *task;
                    asTask.run(
                        [&cancel, &reportedWritten](int, const std::string &status)
                        {
                            static const std::regex analyzed{R"(\((\d+) analyzed)"};
                            std::smatch match;
                            if (std::regex_search(status, match, analyzed))
                            {
                                reportedWritten = std::stoul(match[1].str());
                                if (reportedWritten > 0)
                                {
                                    cancel = true;
                                }
                            }
                        },
                        [&finalMessage](bool, const std::string &message)
                        {
                            finalMessage = message;
                        },
                        cancel);
                    task->release(REFCOUNT_DEBUG_ARGS);

                    SqliteDatabase check;
                    int64_t stored = -1;
                    if (check.open(pathToString(databasePath)))
                    {
                        SqliteStatement count{check, std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND bpm IS NOT NULL;", slowFolder)};
                        stored = (count.isValid() && count.getNextResult()) ? count.getInt64(0) : -1;
                    }
                    report.check(finalMessage.starts_with("Cancelled"),
                        std::format("#93: the run was cancelled after a timed write, before finishing ('{}')", finalMessage));
                    report.check(reportedWritten > 0 && stored >= static_cast<int64_t>(reportedWritten) && stored < 40,
                        std::format("#93: and the {} tracks it reported written are in the database ({} with a BPM, of 40)", reportedWritten, stored));
                }
            }

            // --- #114: analysed tracks whose save failed are not reported as saved ---
            //
            // Three short tracks, and a trigger that refuses any BPM written to them. The run analyses all three and
            // cannot save them: it must end as a failure that says so, not "Successfully analyzed 3 / 3 tracks".
            {
                const auto refusedRoot = workRoot / "refused";
                std::filesystem::create_directories(refusedRoot, ec);
                bool staged = true;
                for (int i = 0; staged && i < 3; ++i)
                {
                    staged = writeSilentWav(refusedRoot / std::format("refused-{}.wav", i), 44100 * 3);
                }
                const auto refusedFolder = staged ? trackDb.getFolderDatabase().findOrCreateFolderByPath(refusedRoot) : FolderId{-1};
                SqliteDatabase direct;
                const bool armed = refusedFolder > 0 && direct.open(pathToString(databasePath)) &&
                                   direct.execute(std::format("INSERT INTO Tracks (folder_id, filename) VALUES ({0}, 'refused-0.wav'), ({0}, "
                                                              "'refused-1.wav'), ({0}, 'refused-2.wav');",
                                       refusedFolder)) &&
                                   direct.execute(std::format("CREATE TRIGGER bpmskip_refuse_bpm BEFORE UPDATE OF bpm ON Tracks WHEN NEW.folder_id = {} "
                                                              "BEGIN SELECT RAISE(ABORT, 'bpmskip self test'); END;",
                                       refusedFolder));
                report.check(armed, "#114: three tracks were staged whose BPM cannot be saved");
                if (armed)
                {
                    TrackQueryArgs refusedArgs{};
                    refusedArgs.folderIds = {refusedFolder};
                    refusedArgs.usePaging = false;
                    auto *task = new background_tasks::BpmAnalysisTask{trackDb.getTracks(refusedArgs)};
                    std::atomic<bool> cancel{false};
                    bool succeeded = true;
                    std::string finalMessage;
                    ILongRunningTask &asTask = *task;
                    asTask.run([](int, const std::string &) {},
                        [&succeeded, &finalMessage](bool success, const std::string &message)
                        {
                            succeeded = success;
                            finalMessage = message;
                        },
                        cancel);
                    task->release(REFCOUNT_DEBUG_ARGS);
                    direct.execute("DROP TRIGGER IF EXISTS bpmskip_refuse_bpm;");

                    SqliteStatement count{direct, std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND bpm IS NOT NULL;", refusedFolder)};
                    const auto stored = (count.isValid() && count.getNextResult()) ? count.getInt64(0) : -1;
                    report.check(stored == 0, std::format("#114: the refused BPMs are not in the database ({} stored)", stored));
                    report.check(!succeeded && finalMessage.starts_with("Analyzed 0 / 3 tracks.") &&
                                     finalMessage.find("3 analysed tracks could not be saved") != std::string::npos &&
                                     finalMessage.find("bpmskip self test") != std::string::npos,
                        std::format("#114: and the run reports failure, naming the 3 tracks it could not save ('{}')", finalMessage));
                }
            }

            // --- #160: a worker thread that cannot be started does not take the application down ---
            //
            // std::thread's constructor can throw. The exception used to unwind past the workers already running, and a
            // joinable std::thread's destructor calls std::terminate. A hook makes a chosen start throw the way the
            // constructor would. Each scenario has tracks of its own: tracks with a BPM are not analysed again.
            {
                const auto stageTracks = [&](const std::string &name, int count) -> FolderId
                {
                    const auto root = workRoot / name;
                    std::filesystem::create_directories(root, ec);
                    std::string values;
                    for (int i = 0; i < count; ++i)
                    {
                        if (!writeSilentWav(root / std::format("{}-{}.wav", name, i), 44100 * 3))
                        {
                            return FolderId{-1};
                        }
                    }
                    const auto folder = trackDb.getFolderDatabase().findOrCreateFolderByPath(root);
                    for (int i = 0; folder > 0 && i < count; ++i)
                    {
                        values += std::format("{}({}, '{}-{}.wav')", i == 0 ? "" : ", ", folder, name, i);
                    }
                    SqliteDatabase direct;
                    return folder > 0 && direct.open(pathToString(databasePath)) &&
                                   direct.execute("INSERT INTO Tracks (folder_id, filename) VALUES " + values + ";")
                               ? folder
                               : FolderId{-1};
                };
                const auto storedBpms = [&](FolderId folder)
                {
                    SqliteDatabase check;
                    if (!check.open(pathToString(databasePath)))
                    {
                        return int64_t{-1};
                    }
                    SqliteStatement count{check, std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND bpm IS NOT NULL;", folder)};
                    return (count.isValid() && count.getNextResult()) ? count.getInt64(0) : int64_t{-1};
                };
                const auto runWithFailingStart = [&](FolderId folder, size_t failingWorker, std::string &message, bool outOfMemory = false)
                {
                    TrackQueryArgs args{};
                    args.folderIds = {folder};
                    args.usePaging = false;
                    auto *task = new background_tasks::BpmAnalysisTask{trackDb.getTracks(args)};
                    background_tasks::BpmAnalysisTaskTestAccess::setWorkerCount(*task, 2);
                    background_tasks::BpmAnalysisTaskTestAccess::setBeforeWorkerStart(*task,
                        [failingWorker, outOfMemory](size_t worker)
                        {
                            if (worker == failingWorker)
                            {
                                if (outOfMemory)
                                {
                                    throw std::bad_alloc{};
                                }
                                throw std::system_error{std::make_error_code(std::errc::resource_unavailable_try_again), "selftest refuses this thread"};
                            }
                        });
                    std::atomic<bool> cancel{false};
                    bool succeeded = false;
                    ILongRunningTask &asTask = *task;
                    asTask.run([](int, const std::string &) {},
                        [&succeeded, &message](bool success, const std::string &text)
                        {
                            succeeded = success;
                            message = text;
                        },
                        cancel);
                    task->release(REFCOUNT_DEBUG_ARGS);
                    return succeeded;
                };

                const auto partial = stageTracks("one-worker", 3);
                const auto none = stageTracks("no-worker", 2);
                const auto unallocated = stageTracks("bad-alloc-worker", 2);
                report.check(partial > 0 && none > 0 && unallocated > 0, "#160: tracks were staged for all three runs");
                if (partial > 0 && none > 0 && unallocated > 0)
                {
                    std::string message;
                    const bool partialSucceeded = runWithFailingStart(partial, 1, message);
                    const auto partialStored = storedBpms(partial);
                    report.check(partialSucceeded && partialStored == 3,
                        std::format("#160: when the second of two workers cannot start, the first analyses every track ({} of 3 stored, '{}')",
                            partialStored,
                            message));

                    message.clear();
                    const bool noneSucceeded = runWithFailingStart(none, 0, message);
                    const auto noneStored = storedBpms(none);
                    report.check(!noneSucceeded && noneStored == 0 && message.find("could not start") != std::string::npos,
                        std::format("#160: when no worker can start, the run fails and says so ({} stored, '{}')", noneStored, message));

                    // std::thread's constructor allocates before it creates the thread, so it can also throw
                    // std::bad_alloc - not a start that failed, but an exception the run does not handle. The worker
                    // already running is stopped and joined on the way out, and run() reports the failure; the
                    // process survives, which is what this check reaching its report shows.
                    message.clear();
                    const bool unallocatedSucceeded = runWithFailingStart(unallocated, 1, message, true);
                    report.check(!unallocatedSucceeded && message.find("Task failed") != std::string::npos,
                        std::format("#160: when a worker start throws std::bad_alloc, the run reports the failure instead of terminating ('{}')", message));
                }

                // #168: the progress callback is called by the coordinator while the workers run. One that throws took
                // the coordinator out of runInternal with the workers still joinable. One worker and a clock that
                // moves 600 ms per pass, so a report is due on every pass; the callback throws on the first in-loop
                // report ("Processed ..."), made before the workers are joined. The run must end through run()'s report,
                // not std::terminate.
                const auto throwingProgress = stageTracks("throwing-progress", 5);
                report.check(throwingProgress > 0, "#168: tracks were staged for a run whose progress report throws");
                if (throwingProgress > 0)
                {
                    TrackQueryArgs args{};
                    args.folderIds = {throwingProgress};
                    args.usePaging = false;
                    auto *task = new background_tasks::BpmAnalysisTask{trackDb.getTracks(args)};
                    background_tasks::BpmAnalysisTaskTestAccess::setWorkerCount(*task, 1);
                    const auto start = std::chrono::steady_clock::now();
                    auto passes = std::make_shared<int>(0);
                    background_tasks::BpmAnalysisTaskTestAccess::setClock(*task,
                        [start, passes]()
                        {
                            return start + std::chrono::milliseconds{600} * (*passes)++;
                        });
                    std::atomic<bool> cancel{false};
                    bool succeeded = true;
                    std::string message;
                    int reportsWhileRunning = 0;
                    ILongRunningTask &asTask = *task;
                    asTask.run(
                        [&reportsWhileRunning](int, const std::string &status)
                        {
                            // The coordinator's in-loop report, made while the workers are joinable, by its text: at any
                            // percentage, because a fast worker can be done before the first one is due (100%).
                            if (status.starts_with("Processed ") && reportsWhileRunning++ == 0)
                            {
                                throw std::runtime_error{"selftest progress report fails"};
                            }
                        },
                        [&succeeded, &message](bool success, const std::string &text)
                        {
                            succeeded = success;
                            message = text;
                        },
                        cancel);
                    task->release(REFCOUNT_DEBUG_ARGS);
                    report.check(reportsWhileRunning >= 1 && !succeeded && message.find("selftest progress report fails") != std::string::npos,
                        std::format("#168: a progress report that throws while workers run ends the run with a reported failure ({} report(s), '{}')",
                            reportsWhileRunning,
                            message));
                }
            }

            // --- The v34 rung puts every bad_format mark back to unknown, and nothing else ---
            {
                const auto dbPath = selfTestRoot / "bpmskip-v33" / "v33.db";
                std::filesystem::remove_all(dbPath.parent_path(), ec);
                std::filesystem::create_directories(dbPath.parent_path(), ec);
                {
                    SqliteTrackDatabase fresh;
                    report.check(fresh.connect(dbPath).isOk(), "v34: a scratch database could be created");
                }
                {
                    SqliteDatabase seed;
                    const bool seeded = seed.open(pathToString(dbPath)) &&
                        seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'p', 'c:\\p');") &&
                        seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, status) VALUES "
                                     "(1, 1, 'a.mp3', 'bad_format'), (2, 1, 'b.mp3', 'ok'), (3, 1, 'c.mp3', 'unknown'), (4, 1, 'd.wav', 'bad_format');") &&
                        seed.execute("UPDATE SchemaInfo SET value = '33' WHERE key = 'schema_version';");
                    report.check(seeded, std::format("v34: a v33 database with marked tracks could be seeded ({})", seed.getLastError()));
                }
                {
                    SqliteTrackDatabase migrated;
                    report.check(migrated.connect(dbPath).isOk(), "v34: it migrates");
                }
                SqliteDatabase after;
                std::string statuses;
                if (after.open(pathToString(dbPath)))
                {
                    SqliteStatement stmt{after, "SELECT status FROM Tracks ORDER BY track_id;"};
                    while (stmt.getNextResult())
                    {
                        statuses += (statuses.empty() ? "" : " ") + stmt.getText(0);
                    }
                }
                report.check(statuses == "unknown ok unknown unknown",
                    std::format("v34: both bad_format marks are reset, the ok and unknown statuses are left alone ({})", statuses));
            }

            writeResultsFile(resultsPath, title, report);
            spdlog::info("[SelfTest] BPM skip report test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }
    } // namespace tests
} // namespace jucyaudio
