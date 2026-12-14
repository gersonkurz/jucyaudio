#include <Tests/SelfTestsCommon.h>

namespace jucyaudio
{
    namespace tests
    {
        int runScanSelfTest(const std::filesystem::path &selfTestRoot, const std::filesystem::path &databasePath)
        {
            Report report;
            const auto workRoot = selfTestRoot / "library";
            // Deliberately a sibling of workRoot, not a child. The scan is recursive, so an album parked
            // inside the scanned tree would simply be rediscovered under its new name: four extra tracks
            // inserted, the originals still flagged, and the test proving the opposite of what it claims.
            const auto awayRoot = selfTestRoot / "away";
            const auto resultsPath = selfTestRoot / "selftest-results.txt";

            spdlog::info("[SelfTest] Starting scan self test. Root: {}", pathToString(selfTestRoot));

            // Each step gets its own error_code and its own check. Sharing one across consecutive calls
            // means a success quietly clears the failure before it, and the run continues on a tree that
            // was never cleaned.
            const auto cleanUp = [&report](const std::filesystem::path &path) -> bool
            {
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
                if (ec)
                {
                    report.abort(std::format("Could not clear {}: {}", pathToString(path), ec.message()));
                    return false;
                }
                return true;
            };
            const auto makeDirectory = [&report](const std::filesystem::path &path) -> bool
            {
                std::error_code ec;
                std::filesystem::create_directories(path, ec);
                if (ec)
                {
                    report.abort(std::format("Could not create {}: {}", pathToString(path), ec.message()));
                    return false;
                }
                return true;
            };

            const auto albumPath = workRoot / kAlbumFolder;
            const auto awayPath = awayRoot / kAlbumFolder;

            // Both trees, not just the scanned one: a previous run interrupted mid-cycle leaves the album
            // parked in awayRoot, and moving it back would then fail on an existing directory.
            if (!cleanUp(workRoot) || !cleanUp(awayRoot) || !makeDirectory(awayRoot) || !makeDirectory(albumPath))
            {
                writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                return 1;
            }

            for (int i = 1; i <= kTrackCount; ++i)
            {
                const auto file = albumPath / std::format("track{:02}.wav", i);
                // long enough to be a real file, short enough to be instant
                if (!writeSilentWav(file, static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000)))
                {
                    report.abort(std::format("Could not write the fixture {}", pathToString(file)));
                    writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                    return 1;
                }
            }
            report.note(std::format("built a {}-track scratch library at {}", kTrackCount, pathToString(albumPath)));

            auto &db = theTrackLibrary.getTrackDatabase();
            if (!db.getLibraryRootManager().addRoot(pathToString(workRoot)).has_value())
            {
                report.abort("Could not add the scratch library as a library root.");
                writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                return 1;
            }

            const auto rootFolderId = db.getFolderDatabase().findOrCreateFolderByPath(workRoot);
            if (rootFolderId <= 0)
            {
                report.abort("Could not resolve a FolderId for the scratch library root.");
                writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                return 1;
            }

            // --- 1. First scan: the tracks are discovered and none of them is missing. ---

            report.check(runScan({rootFolderId}, false, report, "initial discovery"), "initial scan reports success");

            auto tracks = tracksUnder(db, rootFolderId);
            report.check(static_cast<int>(tracks.size()) == kTrackCount, std::format("{} tracks discovered (found {})", kTrackCount, tracks.size()));
            report.check(countMissing(tracks) == 0, "no track is flagged missing after discovery");

            const auto originalIds = idsOf(tracks);
            if (static_cast<int>(originalIds.size()) != kTrackCount)
            {
                report.abort("Discovery did not produce the expected tracks; the rest of the test would prove nothing.");
                writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                return 1;
            }

            // Real rows in MixTracks and WorkingSetTracks, created now so the missing/recovery cycle has
            // something to break. Stable ids alone would not prove these survived - nothing would have
            // referenced the tracks at all.
            std::vector<TrackInfo> trackInfos;
            std::vector<MixTrack> mixTracks;
            for (const auto &entry : tracks)
            {
                trackInfos.push_back(entry.second);

                MixTrack mixTrack{};
                mixTrack.trackId = entry.second.trackId;
                mixTrack.orderInMix = static_cast<int>(mixTracks.size());
                mixTracks.push_back(mixTrack);
            }

            MixInfo mixInfo{};
            mixInfo.name = kMixName;
            // createOrUpdateMix asserts that a non-empty mix carries a duration, so a zero here aborts a
            // Debug run outright. The value only has to be positive and plausible - nothing in this test
            // reads it back - so the fixtures' own length will do.
            mixInfo.totalDuration = Duration_t{kTrackCount * kFixtureDurationMs};
            const bool mixCreated = theTrackLibrary.getMixManager().createOrUpdateMix(mixInfo, mixTracks);
            report.check(mixCreated && mixInfo.mixId > 0, std::format("created a mix referencing all {} tracks", kTrackCount));

            WorkingSetInfo workingSetInfo{};
            const bool workingSetCreated =
                theTrackLibrary.getWorkingSetManager().createWorkingSetFromTrackInfos(trackInfos, kWorkingSetName, workingSetInfo);
            report.check(workingSetCreated && workingSetInfo.id > 0, std::format("created a working set holding all {} tracks", kTrackCount));

            if (!mixCreated || !workingSetCreated)
            {
                report.abort("Could not create the referencing rows; the recovery checks would prove nothing.");
                writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                return 1;
            }

            // --- 2. The folder goes away: every track is flagged, and nothing is deleted. ---

            {
                std::error_code renameEc;
                std::filesystem::rename(albumPath, awayPath, renameEc);
                if (renameEc)
                {
                    report.abort(std::format("Could not move the album folder aside: {}", renameEc.message()));
                    writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                    return 1;
                }
            }
            report.note("moved the album folder aside");

            report.check(runScan({rootFolderId}, false, report, "folder missing"), "scan reports success with the folder gone");

            tracks = tracksUnder(db, rootFolderId);
            report.check(countMissing(tracks) == kTrackCount, std::format("all {} tracks flagged missing (flagged {})", kTrackCount, countMissing(tracks)));
            report.check(static_cast<int>(tracks.size()) == kTrackCount, "no track row was deleted when the file vanished");
            report.check(idsOf(tracks) == originalIds, "track ids are unchanged after being flagged");

            // --- 3. Scanning again with the folder still gone changes nothing (B4). ---

            report.check(runScan({rootFolderId}, false, report, "folder still missing"), "repeat scan reports success");

            tracks = tracksUnder(db, rootFolderId);
            report.check(countMissing(tracks) == kTrackCount, "tracks are still flagged after a repeat scan");
            report.check(idsOf(tracks) == originalIds, "track ids survive a repeat scan");
            report.note("the log line above should read '0 newly missing ... (4 were already flagged)' - that is B4's skip");

            // --- 4. The folder comes back: the flag clears and the rows are the same rows. ---

            {
                std::error_code renameEc;
                std::filesystem::rename(awayPath, albumPath, renameEc);
                if (renameEc)
                {
                    report.abort(std::format("Could not move the album folder back: {}", renameEc.message()));
                    writeResultsFile(resultsPath, "jucyaudio scan self test", report);
                    return 1;
                }
            }
            report.note("moved the album folder back");

            report.check(runScan({rootFolderId}, false, report, "folder restored"), "scan reports success with the folder back");

            tracks = tracksUnder(db, rootFolderId);
            report.check(countMissing(tracks) == 0, std::format("no track is flagged any more (still flagged: {})", countMissing(tracks)));

            // The point of the whole exercise.
            report.check(static_cast<int>(tracks.size()) == kTrackCount,
                std::format("still exactly {} track rows - recovery did not insert duplicates (found {})", kTrackCount, tracks.size()));
            report.check(idsOf(tracks) == originalIds, "every recovered track kept its original track_id");

            // Read the references back rather than inferring them from the ids. Both tables cascade on
            // track deletion, so had recovery gone through a delete-and-reinsert these would be empty
            // even though the track count looked right.
            const auto survivingMixTracks = theTrackLibrary.getMixManager().getMixTracks(mixInfo.mixId);
            report.check(static_cast<int>(survivingMixTracks.size()) == kTrackCount,
                std::format("the mix still lists {} tracks (lists {})", kTrackCount, survivingMixTracks.size()));

            std::map<std::string, TrackId> mixIdsByName;
            for (const auto &mixTrack : survivingMixTracks)
            {
                for (const auto &entry : tracks)
                {
                    if (entry.second.trackId == mixTrack.trackId)
                    {
                        mixIdsByName[entry.first] = mixTrack.trackId;
                    }
                }
            }
            report.check(mixIdsByName == originalIds, "the mix still points at the same track ids it was built from");

            report.check(workingSetMembers(db, workingSetInfo.id) == originalIds,
                std::format("the working set still holds the same {} tracks", kTrackCount));

            // --- 5. An empty waveform in the cache is a miss, not a hit. ---
            //
            // Here rather than in a suite of its own because this is the same failure the four
            // steps above describe, one layer down: a track whose file was missing when the mix
            // editor drew it had an AudioThumbnail that decoded nothing written to WaveformCache.
            // JUCE serialises that as a valid 52-byte header, so it read back as a cache hit and
            // the track kept a blank waveform for good - even after the scan above cleared
            // is_missing and the file was demonstrably back. 24 tracks in the real library were
            // in exactly that state.
            //
            // The bytes are written by hand: nothing reachable through the interfaces produces
            // one any more, which is the point of the write guards.
            {
                const auto victimId = originalIds.begin()->second;

                // "jatm", samplesPerThumbSample = 2048, then a zero totalSamples - what
                // MixTrackComponent stored for a source it could not read.
                std::vector<unsigned char> tombstone(52, 0);
                tombstone[0] = 'j';
                tombstone[1] = 'a';
                tombstone[2] = 't';
                tombstone[3] = 'm';
                tombstone[5] = 0x08;

                report.check(theTrackLibrary.saveWaveform(victimId, tombstone).isOk(), "an empty waveform could be staged into the cache");

                std::vector<unsigned char> readBack{0xFF};
                const auto emptyResult = theTrackLibrary.loadWaveform(victimId, readBack);
                report.check(!emptyResult.isOk(), "an empty cached waveform reads back as a miss, so the track regenerates");
                report.check(readBack.empty(), "a rejected waveform hands back nothing rather than the empty blob");

                // The same header carrying samples must still be returned, or the guard would have
                // turned every waveform in the library into a permanent cache miss.
                auto realOne = tombstone;
                realOne[8] = 0x00;
                realOne[9] = 0xD2;
                realOne[10] = 0xE4;
                report.check(theTrackLibrary.saveWaveform(victimId, realOne).isOk(), "a waveform with samples could be staged");

                std::vector<unsigned char> goodBack;
                report.check(theTrackLibrary.loadWaveform(victimId, goodBack).isOk() && goodBack == realOne,
                    "a waveform with samples still reads back unchanged");
            }

            // --- 5b. Cancelling the waveform task stops the track it is decoding (#138) ---
            //
            // The task looked at its cancel flag only between tracks. The wait for the decoder did not,
            // so a cancel took effect after the current file had decoded and its waveform had been stored.
            //
            // Since #193 there is no wait: the task decodes the file itself, a block at a time, where it
            // used to hand it to an AudioThumbnail from a thread JUCE does not allow that on. The checks
            // are the same; what stops the decode is now the analyzer's read of the flag between blocks.
            {
                using background_tasks::WaveformLoadingTask;

                juce::AudioFormatManager formats138;
                formats138.registerBasicFormats();

                // Two tracks that have no cached waveform yet; the block above staged one for the first.
                std::vector<WaveformLoadingTask::WaveformRequest> requests138;
                for (auto it = std::next(originalIds.begin()); it != originalIds.end() && requests138.size() < 2; ++it)
                {
                    requests138.push_back({it->second, albumPath / pathFromString(it->first), true, it->first});
                }
                std::vector<unsigned char> stored138;
                const bool fixture138 = requests138.size() == 2 && std::filesystem::exists(requests138[0].filePath) &&
                                        std::filesystem::exists(requests138[1].filePath) &&
                                        !theTrackLibrary.loadWaveform(requests138[0].trackId, stored138).isOk() &&
                                        !theTrackLibrary.loadWaveform(requests138[1].trackId, stored138).isOk();
                report.check(fixture138, "#138: two tracks with files and no cached waveform to load");

                if (fixture138)
                {
                    // Cancelled from the first progress report. The task raises it after its between-tracks
                    // check and before it starts on the file, so the only place left to notice is the wait.
                    {
                        std::atomic<bool> cancel{false};
                        bool saidSuccess{true};
                        std::string message;
                        auto *task = new WaveformLoadingTask{requests138, formats138};
                        ILongRunningTask &asTask = *task;
                        asTask.run(
                            [&cancel](int, const std::string &)
                            {
                                cancel = true;
                            },
                            [&saidSuccess, &message](bool success, const std::string &text)
                            {
                                saidSuccess = success;
                                message = text;
                            },
                            cancel);

                        report.check(!saidSuccess && message == "Cancelled. Loaded 0 of 2 waveforms",
                            std::format("#138: a cancel during the first track ends the task there (success {}, \"{}\")", saidSuccess, message));
                        report.check(task->getSuccessCount() == 0 && task->getFailedTracks().empty(),
                            std::format("#138: and the track it interrupted is neither loaded nor failed ({} loaded, {} failed)",
                                task->getSuccessCount(),
                                task->getFailedTracks().size()));
                        report.check(!theTrackLibrary.loadWaveform(requests138[0].trackId, stored138).isOk(), "#138: and no waveform was stored for it");
                        task->release(REFCOUNT_DEBUG_ARGS);
                    }

                    // The other half: left alone, the same task loads and stores both.
                    {
                        std::atomic<bool> noCancel{false};
                        bool saidSuccess{false};
                        auto *task = new WaveformLoadingTask{requests138, formats138};
                        ILongRunningTask &asTask = *task;
                        asTask.run([](int, const std::string &) {},
                            [&saidSuccess](bool success, const std::string &)
                            {
                                saidSuccess = success;
                            },
                            noCancel);

                        report.check(saidSuccess && task->getSuccessCount() == 2 && task->getFailedTracks().empty(),
                            std::format("#138: a task that is not cancelled loads both ({} loaded, {} failed)",
                                task->getSuccessCount(),
                                task->getFailedTracks().size()));
                        report.check(theTrackLibrary.loadWaveform(requests138[0].trackId, stored138).isOk() && !stored138.empty() &&
                                         theTrackLibrary.loadWaveform(requests138[1].trackId, stored138).isOk() && !stored138.empty(),
                            "#138: and both waveforms read back from the cache");
                        task->release(REFCOUNT_DEBUG_ARGS);
                    }
                }

                // The two cases above cancel before the decoder has a file. The next ones put a test format
                // in the decoder's place: SlowReadFormat reads the track's file as silence, a millisecond
                // per read, and can cancel at a point it chooses. The last track, which no block above gave
                // a waveform.
                const auto slowTrack = std::prev(originalIds.end());
                const std::vector<WaveformLoadingTask::WaveformRequest> slowRequest{
                    {slowTrack->second, albumPath / pathFromString(slowTrack->first), true, slowTrack->first}};
                const bool slowFixture = originalIds.size() >= 4 && std::filesystem::exists(slowRequest[0].filePath) &&
                                         !theTrackLibrary.loadWaveform(slowRequest[0].trackId, stored138).isOk();
                report.check(slowFixture, "#138: a third track with a file and no cached waveform, for the slow decoder");

                if (slowFixture)
                {
                    // Takes ownership of the format, as the format manager does.
                    const auto runWith = [&slowRequest](juce::AudioFormat *format, std::atomic<bool> &cancel, bool &saidSuccess, std::string &message)
                    {
                        juce::AudioFormatManager slowFormats;
                        slowFormats.registerFormat(format, true);
                        auto *task = new WaveformLoadingTask{slowRequest, slowFormats};
                        ILongRunningTask &asTask = *task;
                        asTask.run([](int, const std::string &) {},
                            [&saidSuccess, &message](bool success, const std::string &text)
                            {
                                saidSuccess = success;
                                message = text;
                            },
                            cancel);
                        const auto counts = std::pair{task->getSuccessCount(), task->getFailedTracks()};
                        task->release(REFCOUNT_DEBUG_ARGS);
                        return counts;
                    };
                    const auto runSlow = [&runWith](SlowReadState &state, std::atomic<bool> &cancel, bool &saidSuccess, std::string &message)
                    {
                        return runWith(new SlowReadFormat{state}, cancel, saidSuccess, message);
                    };

                    // Cancelled by the decoder's first read, with 31 more blocks of 32768 samples to go.
                    {
                        std::atomic<bool> cancel{false};
                        SlowReadState state;
                        state.lengthInSamples = 8 * 131072;
                        state.cancelOnFirstRead = &cancel;
                        bool saidSuccess{true};
                        std::string message;
                        const auto counts = runSlow(state, cancel, saidSuccess, message);

                        report.check(!saidSuccess && message == "Cancelled. Loaded 0 of 1 waveforms" && counts.first == 0 && counts.second.empty(),
                            std::format("#138: a cancel inside the decode ends the task (success {}, \"{}\", {} loaded, {} failed)",
                                saidSuccess,
                                message,
                                counts.first,
                                counts.second.size()));
                        const auto furthest = state.furthestSampleRead.load();
                        report.check(furthest > 0 && furthest < state.lengthInSamples,
                            std::format("#138: and the decoder stops part-way through the file (read up to sample {} of {})", furthest, state.lengthInSamples));
                        report.check(state.readersDestroyed.load() == 1,
                            std::format("#138: and its reader is gone when the task returns ({} destroyed)", state.readersDestroyed.load()));
                        report.check(!theTrackLibrary.loadWaveform(slowRequest[0].trackId, stored138).isOk(),
                            "#138: and no waveform was stored for the interrupted track");
                    }

                    // Two failures that say nothing about the audio (#193). The task now sees them itself,
                    // where the thumbnail used to hide a failed read and decode anything it was given. The
                    // mix editor drops a track whose failure provesAudioUnusable, so neither may: a read
                    // fails on a good file when its drive goes away, and a file outside the analyzer's
                    // limits is not a broken file.
                    {
                        std::atomic<bool> neverCancel{false};
                        bool saidSuccess{false};
                        std::string message;
                        const auto counts = runWith(new FailingReadFormat, neverCancel, saidSuccess, message);
                        const bool oneFailure = counts.second.size() == 1;
                        report.check(saidSuccess && counts.first == 0 && oneFailure && counts.second[0].kind == WaveformLoadingTask::FailureKind::ReadFailed &&
                                         !WaveformLoadingTask::provesAudioUnusable(counts.second[0].kind),
                            std::format(
                                "#193: a read that fails is reported as that, and does not count against the audio (success {}, {} loaded, {} failed: {})",
                                saidSuccess,
                                counts.first,
                                counts.second.size(),
                                oneFailure ? counts.second[0].reason : std::string{"-"}));
                    }
                    {
                        std::atomic<bool> neverCancel{false};
                        SlowReadState state;
                        state.lengthInSamples = 44100;
                        state.numChannels = 65535;
                        bool saidSuccess{false};
                        std::string message;
                        const auto counts = runSlow(state, neverCancel, saidSuccess, message);
                        const bool oneFailure = counts.second.size() == 1;
                        report.check(saidSuccess && counts.first == 0 && oneFailure && counts.second[0].kind == WaveformLoadingTask::FailureKind::Unsupported &&
                                         !WaveformLoadingTask::provesAudioUnusable(counts.second[0].kind) && state.furthestSampleRead.load() == 0,
                            std::format("#193: a file outside the decoder's limits is reported as that, unread, and does not count against the audio (success "
                                        "{}, {} failed: {}; read up to sample {})",
                                saidSuccess,
                                counts.second.size(),
                                oneFailure ? counts.second[0].reason : std::string{"-"},
                                state.furthestSampleRead.load()));
                    }
                    // An exception from inside the decode. It says nothing about the audio either: the
                    // same handler catches a failed allocation.
                    {
                        std::atomic<bool> neverCancel{false};
                        SlowReadState state;
                        state.lengthInSamples = 44100;
                        state.sleepMs = 0;
                        state.throwOnRead = true;
                        bool saidSuccess{false};
                        std::string message;
                        const auto counts = runSlow(state, neverCancel, saidSuccess, message);
                        const bool oneFailure = counts.second.size() == 1;
                        report.check(saidSuccess && counts.first == 0 && oneFailure &&
                                         counts.second[0].kind == WaveformLoadingTask::FailureKind::AnalysisError &&
                                         !WaveformLoadingTask::provesAudioUnusable(counts.second[0].kind),
                            std::format(
                                "#193: an exception while decoding is reported as that, and does not count against the audio (success {}, {} failed: {})",
                                saidSuccess,
                                counts.second.size(),
                                oneFailure ? counts.second[0].reason : std::string{"-"}));
                        report.check(!theTrackLibrary.loadWaveform(slowRequest[0].trackId, stored138).isOk(), "#193: and none of the three stored a waveform");
                    }

                    // Cancelled when the reader is destroyed, which is when the task is done with the
                    // file: after it stored the waveform. Too late to stop anything, but the run was
                    // cancelled and must say so, because a caller acts on the failures of a successful run.
                    {
                        std::atomic<bool> cancel{false};
                        SlowReadState state;
                        state.lengthInSamples = 131072;
                        state.cancelWhenDestroyed = &cancel;
                        bool saidSuccess{true};
                        std::string message;
                        const auto counts = runSlow(state, cancel, saidSuccess, message);

                        report.check(!saidSuccess && message == "Cancelled. Loaded 1 of 1 waveforms" && counts.first == 1,
                            std::format("#138: a cancel after the last waveform was stored is still a cancelled run, and counts the waveform (success {}, "
                                        "\"{}\", {} loaded)",
                                saidSuccess,
                                message,
                                counts.first));
                        report.check(theTrackLibrary.loadWaveform(slowRequest[0].trackId, stored138).isOk() && !stored138.empty(),
                            "#138: and that waveform is in the cache");
                    }

                    // The task where the dialog runs it: on a thread that is not the message thread and
                    // holds no message-manager lock (#193). A square wave of two seconds this time, so that
                    // the waveform it stores can be told from an empty one, read back the way the mix
                    // editor reads it.
                    //
                    // JUCE's assertions are counted while it runs. They only exist in a build configured
                    // with JUCYAUDIO_LOG_JUCE_ASSERTIONS; there, the call the task used to make is made
                    // first, on the same kind of thread, to show that the count sees what it is for.
                    {
                        struct AssertionCounter final : juce::Logger
                        {
                            std::atomic<int> assertions{0};
                            void logMessage(const juce::String &message) override
                            {
                                if (message.startsWith("JUCE Assertion failure"))
                                {
                                    ++assertions;
                                }
                            }
                        };
#if JUCE_LOG_ASSERTIONS
                        const bool assertionsAreLogged = true;
#else
                        const bool assertionsAreLogged = false;
#endif
                        const auto workerFile = selfTestRoot / "worker193.wav";
                        const bool written = writeSilentWav(workerFile, 2 * 44100, 16000);
                        const std::vector<WaveformLoadingTask::WaveformRequest> workerRequest{{slowRequest[0].trackId, workerFile, true, "worker193"}};

                        // The counter is JUCE's logger for the rest of this block. The guard is declared after
                        // it, so on every way out, a std::thread that could not be started included, the
                        // previous logger is back before the counter is destroyed.
                        AssertionCounter counter;
                        struct RestoreLogger
                        {
                            juce::Logger *const previous;
                            ~RestoreLogger()
                            {
                                juce::Logger::setCurrentLogger(previous);
                            }
                        } restoreLogger{juce::Logger::getCurrentLogger()};
                        juce::Logger::setCurrentLogger(&counter);

                        int oldCallAssertions{0};
                        if (assertionsAreLogged)
                        {
                            std::thread oldCall{[&]
                                {
                                    juce::AudioThumbnailCache cache{1};
                                    juce::AudioThumbnail thumbnail{512, formats138, cache};
                                    thumbnail.setSource(new juce::FileInputSource{juce::File{ui::jucePathFromFs(workerFile)}});
                                }};
                            oldCall.join();
                            oldCallAssertions = counter.assertions.exchange(0);
                        }

                        bool saidSuccess{false};
                        int loaded{0};
                        size_t failed{0};
                        std::thread worker{[&]
                            {
                                std::atomic<bool> neverCancel{false};
                                auto *task = new WaveformLoadingTask{workerRequest, formats138};
                                ILongRunningTask &asTask = *task;
                                asTask.run([](int, const std::string &) {},
                                    [&saidSuccess](bool success, const std::string &)
                                    {
                                        saidSuccess = success;
                                    },
                                    neverCancel);
                                loaded = task->getSuccessCount();
                                failed = task->getFailedTracks().size();
                                task->release(REFCOUNT_DEBUG_ARGS);
                            }};
                        worker.join();
                        const auto taskAssertions = counter.assertions.load();

                        report.note(std::format("#193: JUCE assertions are {} in this build", assertionsAreLogged ? "logged" : "not compiled"));
                        if (assertionsAreLogged)
                        {
                            report.check(oldCallAssertions >= 1,
                                std::format("#193: AudioThumbnail::setSource on a worker thread trips a JUCE assertion, and the count sees it ({})",
                                    oldCallAssertions));
                        }
                        report.check(written && saidSuccess && loaded == 1 && failed == 0 && taskAssertions == 0,
                            std::format("#193: run on a worker thread, the task loads the waveform and trips no JUCE assertion (success {}, {} loaded, {} "
                                        "failed, {} assertion(s))",
                                saidSuccess,
                                loaded,
                                failed,
                                taskAssertions));

                        juce::AudioFormatManager noFormats;
                        juce::AudioThumbnailCache noCache{1};
                        juce::AudioThumbnail readBack{512, noFormats, noCache};
                        const bool gotBlob = theTrackLibrary.loadWaveform(workerRequest[0].trackId, stored138).isOk();
                        juce::MemoryInputStream blobStream{stored138.data(), stored138.size(), false};
                        const bool readable = gotBlob && readBack.loadFrom(blobStream);
                        const auto peak = readable ? readBack.getApproximatePeak() : -1.0f;
                        report.check(readable && readBack.getNumChannels() == 1 && std::abs(readBack.getTotalLength() - 2.0) < 0.02 &&
                                         std::abs(peak - 16000.0f / 32768.0f) < 0.02f,
                            std::format("#193: and what it stored reads back as the file's waveform ({} bytes, {} channel(s), {:.2f} s, peak {:.3f} for a "
                                        "square wave of {:.3f})",
                                stored138.size(),
                                readable ? readBack.getNumChannels() : 0,
                                readable ? readBack.getTotalLength() : 0.0,
                                peak,
                                16000.0f / 32768.0f));

                        std::error_code removeError;
                        std::filesystem::remove(workerFile, removeError);
                    }
                }
            }

            // --- 5c. Energy analysis decodes a file a block at a time (#137) ---
            //
            // It used to read the whole file into one buffer - about 120 MB for five minutes of stereo -
            // refused anything over 200 million samples for that reason, started two threads per track to
            // walk the buffer, and looked at the cancel flag only between tracks.
            {
                using background_tasks::EnergyAnalysisTask;
                using background_tasks::EnergyAnalyzer;

                const auto readerFor = [](SlowReadState &state)
                {
                    SlowReadFormat format{state};
                    return std::unique_ptr<juce::AudioFormatReader>{format.createReaderFor(nullptr, true)};
                };

                // Three and a half seconds of stereo at a quarter, a half, full and a half of the loudest
                // second. The seconds do not fall on block boundaries, and the last window is a short one.
                {
                    SlowReadState state;
                    state.lengthInSamples = 44100 * 3 + 22050;
                    state.numChannels = 2;
                    state.sleepMs = 0;
                    state.levelPerSecond = {0x10000000, 0x20000000, 0x40000000, 0x20000000};
                    auto reader = readerFor(state);
                    std::vector<unsigned char> blob;
                    const auto result = EnergyAnalyzer::analyzeReader(*reader, &blob);

                    const std::vector<float> expected{0.25f, 0.5f, 1.0f, 0.5f};
                    bool contourMatches = result.energyContour.size() == expected.size();
                    std::string contourText;
                    for (size_t i = 0; i < result.energyContour.size(); ++i)
                    {
                        contourMatches = contourMatches && i < expected.size() && std::abs(result.energyContour[i] - expected[i]) < 1e-4f;
                        contourText += std::format("{}{:.4f}", i == 0 ? "" : " ", result.energyContour[i]);
                    }
                    report.check(result.isValid && contourMatches,
                        std::format("#137: the energy of each second is found across block boundaries, relative to the loudest (valid {}, contour {})",
                            result.isValid,
                            contourText));
                    report.check(state.largestRead.load() > 0 && state.largestRead.load() <= 32768 && state.furthestSampleRead.load() == state.lengthInSamples,
                        std::format("#137: and the file is asked for in blocks, to its end (largest request {} samples, read up to {} of {})",
                            state.largestRead.load(),
                            state.furthestSampleRead.load(),
                            state.lengthInSamples));

                    juce::AudioFormatManager noFormats;
                    juce::AudioThumbnailCache noCache{1};
                    juce::AudioThumbnail readBack{512, noFormats, noCache};
                    juce::MemoryInputStream blobStream{blob.data(), blob.size(), false};
                    const bool loaded = !blob.empty() && readBack.loadFrom(blobStream);
                    const auto peak = loaded ? readBack.getApproximatePeak() : -1.0f;
                    report.check(loaded && readBack.getNumChannels() == 2 && std::abs(readBack.getTotalLength() - 3.5) < 0.02 && std::abs(peak - 0.5f) < 0.02f,
                        std::format("#137: and the waveform built in the same pass reads back ({} bytes, {} channels, {:.2f} s, peak {:.3f})",
                            blob.size(),
                            loaded ? readBack.getNumChannels() : 0,
                            loaded ? readBack.getTotalLength() : 0.0,
                            peak));
                }

                // Longer than the old limit of 200 million samples, which is 75 minutes at 44.1 kHz. With
                // its waveform: 392579 points of two bytes.
                {
                    SlowReadState state;
                    state.lengthInSamples = 201'000'000;
                    state.sleepMs = 0;
                    auto reader = readerFor(state);
                    std::vector<unsigned char> blob;
                    const auto started = std::chrono::steady_clock::now();
                    const auto result = EnergyAnalyzer::analyzeReader(*reader, &blob);
                    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
                    report.check(result.isValid && result.energyContour.size() == 4558 && state.largestRead.load() <= 32768 && blob.size() > 785'000 &&
                                     blob.size() < 786'000,
                        std::format("#137: a file of 201 million samples is analyzed, in blocks, with its waveform (valid {}, {} seconds of contour, largest "
                                    "request {} samples, {} waveform bytes)",
                            result.isValid,
                            result.energyContour.size(),
                            state.largestRead.load(),
                            blob.size()));
                    report.note(std::format("#137: that took {} ms", took));
                }

                // A reader that reaches the end of the audio early and says nothing: its second block is
                // reported as read, and only the first 1000 samples of it are written. The level is the
                // same throughout, so anything found after that point is the first block's samples, left
                // in a buffer that was used again.
                {
                    SlowReadState state;
                    state.lengthInSamples = 2 * 32768;
                    state.sleepMs = 0;
                    state.levelPerSecond = {0x40000000};
                    state.writesStopAt = 32768 + 1000;
                    auto reader = readerFor(state);
                    std::vector<unsigned char> blob;
                    const auto result = EnergyAnalyzer::analyzeReader(*reader, &blob);

                    juce::AudioFormatManager noFormats;
                    juce::AudioThumbnailCache noCache{1};
                    juce::AudioThumbnail readBack{512, noFormats, noCache};
                    juce::MemoryInputStream blobStream{blob.data(), blob.size(), false};
                    float tailLow{-1.0f};
                    float tailHigh{1.0f};
                    float headLow{0.0f};
                    float headHigh{0.0f};
                    if (!blob.empty() && readBack.loadFrom(blobStream))
                    {
                        // Samples 35840 to 65536 are past the written part; 0 to 32768 are the first block.
                        readBack.getApproximateMinMax(35840.0 / 44100.0, 65536.0 / 44100.0, 0, tailLow, tailHigh);
                        readBack.getApproximateMinMax(0.0, 32768.0 / 44100.0, 0, headLow, headHigh);
                    }
                    // The second window is samples 44100 to 65536, all of them past the written part.
                    report.check(result.isValid && result.energyContour.size() == 2 && result.energyContour[0] == 1.0f && result.energyContour[1] == 0.0f,
                        std::format("#137: what a reader reports as read and did not write counts as silence in the energy (valid {}, contour {} {})",
                            result.isValid,
                            result.energyContour.size() > 0 ? result.energyContour[0] : -1.0f,
                            result.energyContour.size() > 1 ? result.energyContour[1] : -1.0f));
                    // The waveform keeps eight bits a point, so silence reads back to within a step of zero.
                    report.check(std::abs(tailLow) < 0.02f && std::abs(tailHigh) < 0.02f && headHigh > 0.4f,
                        std::format(
                            "#137: and in the waveform (written part peaks at {:.3f}, the rest lies between {:.3f} and {:.3f})", headHigh, tailLow, tailHigh));
                }

                // Headers that claim more than is analyzed. Each must be refused before anything is sized
                // from it, which shows as no read at all. The reader raises the cancel flag on its first
                // read, so an analyzer that did start on one of these stops after a block.
                {
                    struct Claim
                    {
                        const char *what;
                        juce::int64 lengthInSamples;
                        double sampleRate;
                        unsigned int numChannels;
                        bool withWaveform;
                    };
                    const Claim claims[]{
                        {"a length of 2^62 samples", juce::int64{1} << 62, 44100.0, 1, true},
                        {"eight hours and a second", juce::int64{44100} * (8 * 3600 + 1), 44100.0, 1, false},
                        {"65535 channels", 44100, 44100.0, 65535, true},
                        {"a sample rate of 4294967295 Hz", 44100, 4294967295.0, 2, true},
                        {"a sample rate of 0 Hz", 44100, 0.0, 2, true},
                        {"a sample rate that is not a number", 44100, std::numeric_limits<double>::quiet_NaN(), 2, true},
                        {"a waveform of 67 MB (46 minutes, 16 channels at 400 kHz)", juce::int64{1'100'000'000}, 400'000.0, 16, true},
                    };
                    for (const auto &claim : claims)
                    {
                        std::atomic<bool> cancel{false};
                        SlowReadState state;
                        state.lengthInSamples = claim.lengthInSamples;
                        state.sampleRate = claim.sampleRate;
                        state.numChannels = claim.numChannels;
                        state.sleepMs = 0;
                        state.cancelOnFirstRead = &cancel;
                        auto reader = readerFor(state);
                        std::vector<unsigned char> blob{0xFF};
                        const auto result = EnergyAnalyzer::analyzeReader(*reader, claim.withWaveform ? &blob : nullptr, &cancel);
                        report.check(!result.isValid && state.furthestSampleRead.load() == 0 && (!claim.withWaveform || blob.empty()),
                            std::format("#137: a file that claims {} is refused before it is read (valid {}, read up to sample {})",
                                claim.what,
                                result.isValid,
                                state.furthestSampleRead.load()));
                    }
                }

                // A file of one block, cancelled during its only read: there is no next block to stop at.
                {
                    std::atomic<bool> cancel{false};
                    SlowReadState state;
                    state.lengthInSamples = 1000;
                    state.sleepMs = 0;
                    state.cancelOnFirstRead = &cancel;
                    auto reader = readerFor(state);
                    std::vector<unsigned char> blob{0xFF};
                    const auto result = EnergyAnalyzer::analyzeReader(*reader, &blob, &cancel);
                    report.check(!result.isValid && blob.empty() && state.furthestSampleRead.load() == 1000,
                        std::format("#137: a cancel during the last block gives no result either (valid {}, {} waveform bytes, read up to {} of {})",
                            result.isValid,
                            blob.size(),
                            state.furthestSampleRead.load(),
                            state.lengthInSamples));
                }

                // A file that cannot be opened leaves nothing in the waveform it was handed.
                {
                    std::vector<unsigned char> blob{0xFF};
                    const auto result = EnergyAnalyzer::analyzeFile(albumPath / "not-here-137.wav", &blob);
                    report.check(!result.isValid && blob.empty(),
                        std::format("#137: a file that is not there gives no analysis and an empty waveform (valid {}, {} waveform bytes)",
                            result.isValid,
                            blob.size()));
                }

                // Cancelled by the reader's first read. The flag is looked at before every block, so the
                // first block is the only one.
                {
                    std::atomic<bool> cancel{false};
                    SlowReadState state;
                    state.lengthInSamples = 100 * 32768;
                    state.sleepMs = 0;
                    state.cancelOnFirstRead = &cancel;
                    auto reader = readerFor(state);
                    std::vector<unsigned char> blob{0xFF};
                    const auto result = EnergyAnalyzer::analyzeReader(*reader, &blob, &cancel);
                    report.check(!result.isValid && blob.empty() && state.furthestSampleRead.load() == 32768,
                        std::format("#137: a cancel during a file stops the analysis at the next block (valid {}, {} waveform bytes, read up to {} of {})",
                            result.isValid,
                            blob.size(),
                            state.furthestSampleRead.load(),
                            state.lengthInSamples));
                }

                // A reader that opens and then cannot decode.
                {
                    FailingReadFormat failing;
                    std::unique_ptr<juce::AudioFormatReader> reader{failing.createReaderFor(nullptr, true)};
                    std::vector<unsigned char> blob{0xFF};
                    const auto result = EnergyAnalyzer::analyzeReader(*reader, &blob);
                    report.check(!result.isValid && blob.empty(),
                        std::format(
                            "#137: a file that fails to decode gives no analysis and no waveform (valid {}, {} waveform bytes)", result.isValid, blob.size()));
                }

                // The task, on a track of the scratch library that has a waveform (from the #138 block)
                // and no energy data yet.
                const auto trackName = std::prev(originalIds.end())->first;
                const auto energyTrack = [&]
                {
                    return tracksUnder(db, rootFolderId)[trackName];
                };
                const bool taskFixture = energyTrack().trackId > 0 && !EnergyAnalyzer::hasValidCachedData(energyTrack());
                report.check(taskFixture, "#137: a track with a file and no energy data");
                if (taskFixture)
                {
                    const auto runTask = [&](bool cancelAtFirstReport, bool &saidSuccess, std::string &message)
                    {
                        std::atomic<bool> cancel{false};
                        auto *task = new EnergyAnalysisTask{{energyTrack()}};
                        task->run(
                            [&cancel, cancelAtFirstReport](int, const std::string &)
                            {
                                if (cancelAtFirstReport)
                                {
                                    cancel = true;
                                }
                            },
                            [&saidSuccess, &message](bool success, const std::string &text)
                            {
                                saidSuccess = success;
                                message = text;
                            },
                            cancel);
                        const auto analyzed = task->getTracksAnalyzedCount();
                        task->release(REFCOUNT_DEBUG_ARGS);
                        return analyzed;
                    };

                    // Cancelled from the progress report the task raises before it starts on the file,
                    // which is after its own between-tracks check. It used to analyze and store the track,
                    // and with one track in the list report success.
                    {
                        bool saidSuccess{true};
                        std::string message;
                        const auto analyzed = runTask(true, saidSuccess, message);
                        report.check(!saidSuccess && message == "Analysis cancelled" && analyzed == 0 && !EnergyAnalyzer::hasValidCachedData(energyTrack()),
                            std::format("#137: a cancel while the task is on a track ends it without storing that track (success {}, \"{}\", {} analyzed, "
                                        "energy data stored: {})",
                                saidSuccess,
                                message,
                                analyzed,
                                EnergyAnalyzer::hasValidCachedData(energyTrack())));
                    }
                    {
                        bool saidSuccess{false};
                        std::string message;
                        const auto analyzed = runTask(false, saidSuccess, message);
                        report.check(saidSuccess && analyzed == 1 && EnergyAnalyzer::hasValidCachedData(energyTrack()),
                            std::format("#137: left alone, the task analyzes and stores it (success {}, \"{}\", {} analyzed, energy data stored: {})",
                                saidSuccess,
                                message,
                                analyzed,
                                EnergyAnalyzer::hasValidCachedData(energyTrack())));
                    }
                }

                // Several tracks at once (#195). The analysis is replaced, so that a check can see what
                // ran when: a substitute that records how many ran at the same time, and whose result
                // names the track it was given.
                {
                    using background_tasks::EnergyAnalysisResult;
                    using background_tasks::EnergyAnalysisTaskTestAccess;

                    std::vector<TrackInfo> pending;
                    for (const auto &[name, track] : tracksUnder(db, rootFolderId))
                    {
                        if (!EnergyAnalyzer::hasValidCachedData(track) && pending.size() < 3)
                        {
                            pending.push_back(track);
                        }
                    }
                    report.check(pending.size() == 3, std::format("#195: three tracks without energy data ({})", pending.size()));
                    if (pending.size() == 3)
                    {
                        const auto positionOf = [&](const std::filesystem::path &path)
                        {
                            for (size_t i = 0; i < pending.size(); ++i)
                            {
                                if (pending[i].reconstructFullPath() == path)
                                {
                                    return i;
                                }
                            }
                            return pending.size();
                        };
                        // The intro of the track at position p ends at (p + 1) seconds.
                        const auto resultFor = [](size_t position)
                        {
                            EnergyAnalysisResult result;
                            result.energyContour = {0.5f, 1.0f, 0.5f};
                            result.introEnd = Duration_t{1000 * static_cast<int64_t>(position + 1)};
                            result.outroStart = Duration_t{60'000};
                            result.isValid = true;
                            return result;
                        };

                        struct Overlap
                        {
                            std::mutex mutex;
                            std::condition_variable changed;
                            size_t running{0};
                            size_t mostAtOnce{0};
                            size_t finished{0};
                            size_t calls{0};
                        };

                        using Analyze =
                            std::function<EnergyAnalysisResult(const std::filesystem::path &, std::vector<unsigned char> *, const std::atomic<bool> *)>;
                        // Runs the task on the three tracks. When cancelAtReport says so, a progress report cancels the
                        // task; atCompletion runs inside its completion report.
                        const auto runTask = [&](unsigned int workers,
                                                 std::function<void(size_t)> beforeStart,
                                                 Analyze analyze,
                                                 bool &succeeded,
                                                 std::string &message,
                                                 std::function<bool()> cancelAtReport = [] { return false; },
                                                 std::function<void()> atCompletion = [] {})
                        {
                            std::atomic<bool> cancel{false};
                            auto *task = new EnergyAnalysisTask{pending};
                            EnergyAnalysisTaskTestAccess::setWorkerCount(*task, workers);
                            EnergyAnalysisTaskTestAccess::setBeforeWorkerStart(*task, std::move(beforeStart));
                            EnergyAnalysisTaskTestAccess::setAnalyze(*task, std::move(analyze));
                            task->run(
                                [&cancel, &cancelAtReport](int, const std::string &)
                                {
                                    if (cancelAtReport())
                                    {
                                        cancel = true;
                                    }
                                },
                                [&succeeded, &message, &atCompletion](bool success, const std::string &text)
                                {
                                    atCompletion();
                                    succeeded = success;
                                    message = text;
                                },
                                cancel);
                            const auto analyzed = task->getTracksAnalyzedCount();
                            task->release(REFCOUNT_DEBUG_ARGS);
                            return analyzed;
                        };
                        const auto refuseThread = [](size_t refused)
                        {
                            return [refused](size_t worker)
                            {
                                if (worker >= refused)
                                {
                                    throw std::system_error{std::make_error_code(std::errc::resource_unavailable_try_again), "selftest refuses this thread"};
                                }
                            };
                        };
                        // Counts the tracks it was given and stores nothing: an invalid result is a failed analysis.
                        const auto countOnly = [](Overlap &overlap)
                        {
                            return [&overlap](const std::filesystem::path &, std::vector<unsigned char> *, const std::atomic<bool> *)
                            {
                                std::lock_guard lock{overlap.mutex};
                                ++overlap.calls;
                                return EnergyAnalysisResult{};
                            };
                        };

                        // A worker that cannot start: the one that did analyzes every track.
                        {
                            Overlap overlap;
                            bool succeeded{false};
                            std::string message;
                            runTask(2, refuseThread(1), countOnly(overlap), succeeded, message);
                            report.check(succeeded && overlap.calls == 3,
                                std::format("#195: when the second of two workers cannot start, the first analyzes every track (success {}, {} of 3 "
                                            "analyzed, \"{}\")",
                                    succeeded,
                                    overlap.calls,
                                    message));
                        }
                        // None: the task fails and says so, and nothing was analyzed.
                        {
                            Overlap overlap;
                            bool succeeded{true};
                            std::string message;
                            runTask(2, refuseThread(0), countOnly(overlap), succeeded, message);
                            report.check(!succeeded && overlap.calls == 0 && message.find("could not start") != std::string::npos,
                                std::format("#195: when no worker can start, the task fails and says so (success {}, {} analyzed, \"{}\")",
                                    succeeded,
                                    overlap.calls,
                                    message));
                        }

                        // The tracks have waveforms by now. Set aside, so that the task is asked for new ones,
                        // and put back at the end.
                        const auto pendingIds = std::format("{}, {}, {}", pending[0].trackId, pending[1].trackId, pending[2].trackId);
                        SqliteDatabase side;
                        const bool setAside = side.open(pathToString(theTrackLibrary.getDatabaseFilePath())) &&
                                              side.execute("DROP TABLE IF EXISTS selftest_waveform_backup") &&
                                              side.execute(std::format("CREATE TABLE selftest_waveform_backup AS "
                                                                       "SELECT * FROM WaveformCache WHERE track_id IN ({})",
                                                  pendingIds)) &&
                                              side.execute(std::format("DELETE FROM WaveformCache WHERE track_id IN ({})", pendingIds));
                        report.check(setAside, "#195: the three tracks' waveforms could be set aside");

                        // Two workers, three tracks. Every analysis waits until two have been running at the
                        // same time. The first track's then waits until the second has finished and gives the
                        // third a second to start: it must not, because two tracks claimed and not yet stored
                        // is as far as two workers may run ahead. So the results come in as 2nd, 1st, 3rd,
                        // and are stored as 1st, 2nd, 3rd. Each wait gives up after five seconds: one worker
                        // at a time still finishes then, and fails the check.
                        {
                            Overlap overlap;
                            bool thirdStartedEarly{false};
                            std::vector<bool> askedForWaveform(pending.size(), false);
                            const auto analyze = [&](const std::filesystem::path &path, std::vector<unsigned char> *waveform, const std::atomic<bool> *)
                            {
                                const auto position = positionOf(path);
                                std::unique_lock lock{overlap.mutex};
                                ++overlap.calls;
                                ++overlap.running;
                                overlap.mostAtOnce = std::max(overlap.mostAtOnce, overlap.running);
                                overlap.changed.notify_all();
                                overlap.changed.wait_for(lock,
                                    std::chrono::seconds{5},
                                    [&]
                                    {
                                        return overlap.mostAtOnce >= 2 && (position != 0 || overlap.finished >= 1);
                                    });
                                if (position == 0)
                                {
                                    overlap.changed.wait_for(lock,
                                        std::chrono::seconds{1},
                                        [&]
                                        {
                                            return overlap.calls >= 3;
                                        });
                                    thirdStartedEarly = overlap.calls >= 3;
                                }
                                // A waveform that names its track, for the tracks that have none yet.
                                if (waveform != nullptr && position < askedForWaveform.size())
                                {
                                    askedForWaveform[position] = true;
                                    waveform->assign(16, static_cast<unsigned char>(position + 1));
                                }
                                --overlap.running;
                                ++overlap.finished;
                                overlap.changed.notify_all();
                                return resultFor(position);
                            };
                            bool succeeded{false};
                            std::string message;
                            const auto analyzed = runTask(2, [](size_t) {}, analyze, succeeded, message);
                            report.check(succeeded && analyzed == 3 && overlap.mostAtOnce == 2,
                                std::format("#195: two workers analyze two tracks at the same time (success {}, {} analyzed, at most {} at once, \"{}\")",
                                    succeeded,
                                    analyzed,
                                    overlap.mostAtOnce,
                                    message));
                            report.check(!thirdStartedEarly,
                                std::format("#195: and the workers do not run further ahead of the writer than one track each (third track started "
                                            "while the first was held back: {})",
                                    thirdStartedEarly));

                            // Each track holds the result of its own analysis, the first one included, and the
                            // waveform it was given.
                            const auto after = tracksUnder(db, rootFolderId);
                            std::string stored;
                            bool ownResults = true;
                            for (size_t i = 0; i < pending.size(); ++i)
                            {
                                const auto found = after.find(pending[i].filename);
                                const auto cached = found != after.end() ? EnergyAnalyzer::getCachedData(found->second) : std::nullopt;
                                const auto introEnd = cached.has_value() && cached->isValid ? cached->introEnd.count() : int64_t{-1};
                                ownResults = ownResults && introEnd == 1000 * static_cast<int64_t>(i + 1);
                                stored += std::format("{}{}", i == 0 ? "" : " ", introEnd);
                            }
                            report.check(ownResults,
                                std::format("#195: and each track stores its own result, in order (intro ends {} ms, want 1000 2000 3000)", stored));

                            size_t asked{0};
                            size_t ownWaveforms{0};
                            for (size_t i = 0; i < pending.size(); ++i)
                            {
                                if (askedForWaveform[i])
                                {
                                    ++asked;
                                    std::vector<unsigned char> blob;
                                    const bool loaded = theTrackLibrary.loadWaveform(pending[i].trackId, blob).isOk();
                                    ownWaveforms += (loaded && blob == std::vector<unsigned char>(16, static_cast<unsigned char>(i + 1))) ? 1 : 0;
                                }
                            }
                            report.check(asked > 0 && ownWaveforms == asked,
                                std::format("#195: and each track that had no waveform stores its own ({} of {} asked for)", ownWaveforms, asked));
                        }

                        // Cancelled while two analyses are under way, which take a while to notice: the task
                        // says it is done only once both have returned. Once it says so the dialog can be
                        // closed, which joins the task's thread on the message thread.
                        {
                            Overlap overlap;
                            size_t runningAtCompletion{0};
                            const auto analyze = [&](const std::filesystem::path &, std::vector<unsigned char> *, const std::atomic<bool> *cancel)
                            {
                                {
                                    std::unique_lock lock{overlap.mutex};
                                    ++overlap.calls;
                                    ++overlap.running;
                                    overlap.changed.notify_all();
                                }
                                for (int waited = 0; waited < 5000 && !cancel->load(); waited += 10)
                                {
                                    std::this_thread::sleep_for(std::chrono::milliseconds{10});
                                }
                                std::this_thread::sleep_for(std::chrono::milliseconds{300}); // the decode's current block
                                std::lock_guard lock{overlap.mutex};
                                --overlap.running;
                                return EnergyAnalysisResult{};
                            };
                            bool succeeded{true};
                            std::string message;
                            runTask(
                                2,
                                [](size_t) {},
                                analyze,
                                succeeded,
                                message,
                                [&]
                                {
                                    // Cancelled from the first report, once both analyses are under way.
                                    std::unique_lock lock{overlap.mutex};
                                    overlap.changed.wait_for(lock,
                                        std::chrono::seconds{5},
                                        [&]
                                        {
                                            return overlap.calls >= 2;
                                        });
                                    return true;
                                },
                                [&]
                                {
                                    std::lock_guard lock{overlap.mutex};
                                    runningAtCompletion = overlap.running;
                                });
                            report.check(!succeeded && message == "Analysis cancelled" && overlap.calls == 2 && runningAtCompletion == 0,
                                std::format("#195: a cancel is reported only after the analyses under way have returned (success {}, \"{}\", "
                                            "{} still running when it was reported, {} started)",
                                    succeeded,
                                    message,
                                    runningAtCompletion,
                                    overlap.calls));
                        }

                        // The checks after this one build mixes from these tracks and work out their lengths
                        // from tracks without energy data, which the transitions then do not use; and they
                        // get the waveforms these tracks had, not the ones written above.
                        const bool reset =
                            setAside &&
                            side.execute(std::format("UPDATE Tracks SET intro_end = NULL, outro_start = NULL, beat_locations_json = NULL "
                                                     "WHERE track_id IN ({})",
                                pendingIds)) &&
                            side.execute(std::format("DELETE FROM WaveformCache WHERE track_id IN ({})", pendingIds)) &&
                            side.execute("INSERT INTO WaveformCache SELECT * FROM selftest_waveform_backup") &&
                            side.execute("DROP TABLE selftest_waveform_backup");
                        report.check(reset, "#195: the three tracks are without energy data again, and have their own waveforms back");
                    }
                }
            }

            // --- 5d. Task dialogs are closed, and their workers finished, before the main window goes (#196) ---
            //
            // A task dialog is a desktop window of its own. Quitting destroyed the main window and left a
            // running dialog where it was, with its worker still using what the task had borrowed from the
            // main window's components. TaskDialog::closeAll is what shutdown now calls first.
            {
                // Runs until it is cancelled, then looks at what it borrowed. "owner" stands for the
                // component a real task takes a reference from.
                struct BorrowingTask final : ILongRunningTask
                {
                    BorrowingTask(const std::atomic<bool> &ownerAlive, std::atomic<int> &finishedWithOwnerAlive, std::atomic<int> &finishedWithOwnerGone)
                        : ILongRunningTask{"SelfTest borrowing task", true},
                          m_ownerAlive{ownerAlive},
                          m_finishedWithOwnerAlive{finishedWithOwnerAlive},
                          m_finishedWithOwnerGone{finishedWithOwnerGone}
                    {
                    }

                    void run(ProgressCallback, CompletionCallback completionCb, std::atomic<bool> &shouldCancel) override
                    {
                        while (!shouldCancel.load())
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds{5});
                        }
                        // What a worker does after a cancel: one more use of what it was given.
                        std::this_thread::sleep_for(std::chrono::milliseconds{100});
                        ++(m_ownerAlive.load() ? m_finishedWithOwnerAlive : m_finishedWithOwnerGone);
                        completionCb(false, "cancelled");
                    }

                    const std::atomic<bool> &m_ownerAlive;
                    std::atomic<int> &m_finishedWithOwnerAlive;
                    std::atomic<int> &m_finishedWithOwnerGone;
                };
                const auto windowsNamed = [](const juce::String &prefix)
                {
                    int count = 0;
                    for (int i = 0; i < juce::TopLevelWindow::getNumTopLevelWindows(); ++i)
                    {
                        if (auto *window = juce::TopLevelWindow::getTopLevelWindow(i); window != nullptr && window->getName().startsWith(prefix))
                        {
                            ++count;
                        }
                    }
                    return count;
                };

                std::atomic<bool> ownerAlive{true};
                std::atomic<int> finishedWithOwnerAlive{0};
                std::atomic<int> finishedWithOwnerGone{0};
                for (const auto *title : {"SelfTest 196 a", "SelfTest 196 b"})
                {
                    auto *task = new BorrowingTask{ownerAlive, finishedWithOwnerAlive, finishedWithOwnerGone};
                    ui::TaskDialog::launch(title, task);
                    task->release(REFCOUNT_DEBUG_ARGS);
                }
                juce::MessageManager::getInstance()->runDispatchLoopUntil(200);
                const auto openBefore = windowsNamed("SelfTest 196");
                report.check(openBefore == 2 && finishedWithOwnerAlive.load() + finishedWithOwnerGone.load() == 0,
                    std::format("#196: two task dialogs are open and their tasks are running ({} window(s), {} task(s) finished)",
                        openBefore,
                        finishedWithOwnerAlive.load() + finishedWithOwnerGone.load()));

                // Shutdown's order: the dialogs first, then what their tasks borrowed from.
                ui::TaskDialog::closeAll();
                const auto finishedAtReturn = finishedWithOwnerAlive.load() + finishedWithOwnerGone.load();
                const auto openAtReturn = windowsNamed("SelfTest 196");
                ownerAlive = false;

                report.check(openAtReturn == 0 && finishedAtReturn == 2,
                    std::format("#196: closeAll returns with every dialog gone and every worker finished ({} window(s) left, {} of 2 task(s) finished)",
                        openAtReturn,
                        finishedAtReturn));

                // Had a dialog been left, its worker would still be running here, after the owner. Close what
                // is left the ordinary way, so that the count is final and nothing outlives this block.
                for (int i = juce::TopLevelWindow::getNumTopLevelWindows(); --i >= 0;)
                {
                    if (auto *window = dynamic_cast<juce::DocumentWindow *>(juce::TopLevelWindow::getTopLevelWindow(i));
                        window != nullptr && window->getName().startsWith("SelfTest 196"))
                    {
                        window->closeButtonPressed();
                    }
                }
                for (int waited = 0; waited < 100 && finishedWithOwnerAlive.load() + finishedWithOwnerGone.load() < 2; ++waited)
                {
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                }
                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                report.check(finishedWithOwnerGone.load() == 0 && finishedWithOwnerAlive.load() == 2,
                    std::format("#196: so no task used what it borrowed after its owner was gone ({} did, {} did not)",
                        finishedWithOwnerGone.load(),
                        finishedWithOwnerAlive.load()));
            }

            // --- 5e. A dialog whose worker thread cannot be started reports a failed task and leaks nothing (#198) ---
            //
            // std::thread throws when the system has no thread to give. That used to leave the dialog's
            // constructor, which skipped the release of the dialog's reference and the one the caller does
            // after launch().
            {
                struct CountingTask final : ILongRunningTask
                {
                    CountingTask(std::atomic<int> &ran, std::atomic<int> &destroyed)
                        : ILongRunningTask{"SelfTest unstartable task", true},
                          m_ran{ran},
                          m_destroyed{destroyed}
                    {
                    }
                    ~CountingTask() override
                    {
                        ++m_destroyed;
                    }

                    void run(ProgressCallback, CompletionCallback completionCb, std::atomic<bool> &) override
                    {
                        ++m_ran;
                        completionCb(true, "done");
                    }

                    std::atomic<int> &m_ran;
                    std::atomic<int> &m_destroyed;
                };

                std::atomic<int> ran{0};
                std::atomic<int> destroyed{0};
                int completions{0};
                bool completedWithSuccess{false};
                bool launchThrew{false};

                auto *task = new CountingTask{ran, destroyed};
                ui::TaskDialog::failNextWorkerStartForTesting = true;
                try
                {
                    ui::TaskDialog::launch("SelfTest 198",
                        task,
                        ui::TaskDialog::AutoCloseMode::NoAutoClose,
                        500,
                        nullptr,
                        [&completions, &completedWithSuccess](bool success)
                        {
                            ++completions;
                            completedWithSuccess = success;
                        });
                }
                catch (const std::exception &)
                {
                    launchThrew = true;
                }
                // What every caller does after launch(). An exception out of launch() skips it there.
                if (!launchThrew)
                {
                    task->release(REFCOUNT_DEBUG_ARGS);
                }
                ui::TaskDialog::failNextWorkerStartForTesting = false;
                juce::MessageManager::getInstance()->runDispatchLoopUntil(200);

                report.check(!launchThrew && completions == 1 && !completedWithSuccess && ran.load() == 0,
                    std::format("#198: a dialog without a worker reports one failed completion and throws nothing (threw: {}, {} completion(s), success: {}, "
                                "task ran {} time(s))",
                        launchThrew,
                        completions,
                        completedWithSuccess,
                        ran.load()));

                ui::TaskDialog::closeAll();
                report.check(destroyed.load() == 1, std::format("#198: and its task is destroyed with the dialog ({} destroyed)", destroyed.load()));
            }

            // --- 6. Renaming a genre reaches the vocabulary and every album that uses it. ---
            //
            // Three branches worth separating: a rename to a free name, a rename onto a name that
            // already exists (a merge, because Genres.name is UNIQUE COLLATE NOCASE and refusing
            // would decline the case people rename for), and a change of capitalisation only, which
            // is the same row under that index and so cannot be done by insert-then-delete.
            {
                auto &albums = theTrackLibrary.getAlbumManager();

                const auto albumOne = albums.findOrCreateAlbum("SelfTest Album One", rootFolderId);
                const auto albumTwo = albums.findOrCreateAlbum("SelfTest Album Two", rootFolderId);
                const auto albumBoth = albums.findOrCreateAlbum("SelfTest Album Both", rootFolderId);
                report.check(albumOne > 0 && albumTwo > 0 && albumBoth > 0, "three scratch albums could be created");

                // Into the vocabulary as well as onto the albums. renameGenre resolves both rows in
                // Genres, so names that exist only inside album JSON are not renameable at all - and
                // the merge case below turns on the target already being in the vocabulary.
                report.check(albums.addGenre("selftest-alpha") && albums.addGenre("selftest-beta"), "two scratch genres could be added to the vocabulary");

                // The third album carries both names, in this order, so the merge below has to drop
                // one of them and keep the position of the earlier.
                const std::vector<std::string> moods{"nocturnal"};
                const std::vector<std::string> tags{"selftest"};
                albums.updateAlbumMetadata(albumOne, {"selftest-alpha"}, moods, tags);
                albums.updateAlbumMetadata(albumTwo, {"selftest-beta"}, moods, tags);
                albums.updateAlbumMetadata(albumBoth, {"selftest-alpha", "selftest-beta"}, moods, tags);

                const auto genresOf = [&albums](AlbumId id)
                {
                    const auto info = albums.getAlbumById(id);
                    return info.has_value() ? info->genres : std::vector<std::string>{};
                };
                const auto vocabularyHas = [&albums](const std::string &name)
                {
                    const auto vocabulary = albums.getGenresWithUsage();
                    return std::any_of(vocabulary.begin(),
                        vocabulary.end(),
                        [&name](const GenreUsage &entry) { return entry.name == name; });
                };

                // (a) Rename to a name nothing else uses.
                bool merged = true;
                report.check(albums.renameGenre("selftest-alpha", "selftest-gamma", &merged), "a genre can be renamed to a free name");
                report.check(!merged, "renaming to a free name does not report a merge");
                report.check(vocabularyHas("selftest-gamma") && !vocabularyHas("selftest-alpha"), "the vocabulary carries the new name and not the old");
                report.check(genresOf(albumOne) == std::vector<std::string>{"selftest-gamma"}, "the album using it was relabelled");

                // The rename must not disturb the columns it was not given. updateAlbumMetadata
                // writes genres, moods and tags together, so going through it would blank two of
                // them - which is why renameGenre writes the genres column on its own.
                const auto untouched = albums.getAlbumById(albumOne);
                report.check(untouched.has_value() && untouched->moods == moods && untouched->tags == tags,
                    "renaming a genre leaves the album's moods and tags alone");

                // (b) Rename onto a name that already exists: a merge.
                merged = false;
                report.check(albums.renameGenre("selftest-gamma", "selftest-beta", &merged), "a genre can be renamed onto an existing one");
                report.check(merged, "renaming onto an existing name reports a merge");
                report.check(!vocabularyHas("selftest-gamma"), "the merged-away name is gone from the vocabulary");
                report.check(genresOf(albumOne) == std::vector<std::string>{"selftest-beta"}, "an album holding only the old name now holds the new one");
                report.check(genresOf(albumTwo) == std::vector<std::string>{"selftest-beta"}, "an album that already held the new name is unchanged");

                // The point of the merge rule: one entry, not two, and in the position the first of
                // the two occupied - the leading genre is the headline and must stay the headline.
                report.check(genresOf(albumBoth) == std::vector<std::string>{"selftest-beta"},
                    std::format("an album that held both ends up with one entry (holds {})", genresOf(albumBoth).size()));

                // (c) Capitalisation only. The two names are the same row under COLLATE NOCASE, so
                // an insert-then-delete would delete the row it had just matched.
                merged = true;
                report.check(albums.renameGenre("selftest-beta", "SelfTest-Beta", &merged), "a genre can be recased");
                report.check(!merged, "recasing is a rename, not a merge");
                report.check(vocabularyHas("SelfTest-Beta"), "the vocabulary carries the new capitalisation");
                report.check(genresOf(albumOne) == std::vector<std::string>{"SelfTest-Beta"}, "albums carry the new capitalisation too");

                // (e) A merge adopts the surviving row's spelling, not the one that was typed.
                report.check(albums.addGenre("selftest-delta"), "another scratch genre could be added");
                albums.updateAlbumMetadata(albumTwo, {"selftest-delta"}, moods, tags);
                report.check(albums.renameGenre("selftest-delta", "SELFTEST-BETA", &merged) && merged, "a genre can be merged using a different capitalisation");
                report.check(vocabularyHas("SelfTest-Beta"), "the surviving vocabulary row kept its own spelling");
                report.check(genresOf(albumTwo) == std::vector<std::string>{"SelfTest-Beta"},
                    "the relabelled album carries the surviving spelling, not the typed one");

                // (f) Refusals leave everything alone.
                report.check(!albums.renameGenre("SelfTest-Beta", "   "), "a rename to an empty name is refused");
                report.check(!albums.renameGenre("selftest-not-in-the-vocabulary", "selftest-anything"),
                    "renaming a name that is not in the vocabulary is refused");
                report.check(!albums.renameGenre("selftest-not-in-the-vocabulary", "selftest-not-in-the-vocabulary"),
                    "renaming an absent name to itself is refused too, not waved through as a no-op");
                report.check(albums.renameGenre("SelfTest-Beta", "SelfTest-Beta"), "renaming a genre to exactly its own name is a no-op, not a failure");
                report.check(!vocabularyHas("selftest-anything"), "a refused rename did not invent a vocabulary entry");
                report.check(genresOf(albumOne) == std::vector<std::string>{"SelfTest-Beta"}, "a refused rename changed nothing");

                // (g) An album that lists an unrelated genre twice is not tidied up in passing.
                report.check(albums.addGenre("selftest-epsilon"), "one more scratch genre could be added");
                albums.updateAlbumMetadata(albumBoth, {"selftest-epsilon", "selftest-epsilon"}, moods, tags);
                report.check(albums.renameGenre("SelfTest-Beta", "selftest-zeta"), "an unrelated genre can be renamed");
                report.check(genresOf(albumBoth) == std::vector<std::string>{"selftest-epsilon", "selftest-epsilon"},
                    "an album not carrying the renamed genre was left exactly as it was");

                // (h) Two names that differ only by an accented capital are two rows to SQLite, whose
                // NOCASE collation folds A-Z and nothing else, and they have to stay two throughout.
                // A Unicode-aware fold calls them one, and everything downstream then acts on
                // whichever row it happens to find - relabelling albums that belong to the other.
                //
                // Written as bytes rather than as literals so the test does not depend on how the
                // compiler was told to read this file: C3 89 is U+00C9 E-acute, C3 A9 is U+00E9.
                const std::string accentedUpper{"\xC3\x89" "lectro-selftest"};
                const std::string accentedLower{"\xC3\xA9" "lectro-selftest"};
                report.check(albums.addGenre(accentedUpper) && albums.addGenre(accentedLower),
                    "two genres differing only by an accented capital could both be added");
                report.check(vocabularyHas(accentedUpper) && vocabularyHas(accentedLower), "the vocabulary keeps them as two separate rows");

                albums.updateAlbumMetadata(albumOne, {accentedUpper}, moods, tags);
                albums.updateAlbumMetadata(albumTwo, {accentedLower}, moods, tags);
                report.check(albums.renameGenre(accentedUpper, "selftest-eta"), "one of the two can be renamed to a free name");
                report.check(genresOf(albumOne) == std::vector<std::string>{"selftest-eta"}, "the album carrying the renamed spelling was relabelled");
                report.check(genresOf(albumTwo) == std::vector<std::string>{accentedLower},
                    "the album carrying the other spelling was left alone - this is the whole point");
                report.check(vocabularyHas(accentedLower), "the other vocabulary row survives the rename");
            }

            // --- 7. Mixes.total_length is derived on every write, not carried by the caller. ---
            //
            // It used to be whatever the caller put in MixInfo, and six of the eight paths that wrote
            // a mix passed along the value they were already holding. Appending therefore stored the
            // length the mix had before the append, again and again: one five-hour mix in the real
            // library had accumulated a stored length of sixty-six hours.
            //
            // Every check below reads the figure back out of the database rather than from the
            // MixInfo that was passed in. An in-memory check would have passed throughout the entire
            // period the bug existed, because the editor recomputed for its own display and only the
            // stored column was wrong - which is why reopening a mix brought the wrong number back.
            {
                auto &mixes = theTrackLibrary.getMixManager();

                // Attach points make a mix shorter than the sum of its tracks. Without them every
                // check here would pass against a plain sum, which is one of the wrong answers.
                static constexpr int64_t kOverlapMs = 20;

                // Read from a scanned fixture rather than assumed from kFixtureDurationMs: what the
                // decoder reports is what the walk uses, and a rounded value would put every expected
                // figure below slightly out while looking like a real failure.
                const auto fixtureDuration = tracks.begin()->second.duration;
                report.check(fixtureDuration > Duration_t{0}, std::format("the fixtures have a usable duration ({} ms)", fixtureDuration.count()));

                std::vector<TrackId> orderedIds;
                for (const auto &entry : tracks)
                {
                    orderedIds.push_back(entry.second.trackId);
                }

                const auto buildTracks = [&orderedIds, fixtureDuration](size_t count)
                {
                    std::vector<MixTrack> built;
                    for (size_t i = 0; i < count && i < orderedIds.size(); ++i)
                    {
                        MixTrack mixTrack{};
                        mixTrack.trackId = orderedIds[i];
                        mixTrack.orderInMix = static_cast<int>(i);
                        mixTrack.attachFrom = Duration_t{kOverlapMs};
                        mixTrack.attachTo = fixtureDuration;
                        built.push_back(mixTrack);
                    }
                    return built;
                };

                // What the walk should produce: the first track in full, then each further track
                // adding its length less the overlap. Written out here rather than by calling the
                // production walk, so this asserts a number and not that the code agrees with itself.
                const auto expectedLength = [fixtureDuration](size_t count) -> Duration_t
                {
                    if (count == 0)
                    {
                        return Duration_t{0};
                    }
                    return fixtureDuration + Duration_t{static_cast<int64_t>(count - 1) * (fixtureDuration.count() - kOverlapMs)};
                };

                const auto storedLengthOf = [&mixes](MixId mixId)
                {
                    return mixes.getMix(mixId).totalDuration;
                };

                // (a) Creation stores the walk, not the sum, and not what the caller passed.
                MixInfo durationMix{};
                durationMix.name = "SelfTest Duration Mix";
                // Deliberately absurd, and deliberately non-zero so it would have survived the old
                // assertion. If this value reaches the database, the caller is still being trusted.
                durationMix.totalDuration = Duration_t{99'999'999};

                auto twoTracks = buildTracks(2);
                const bool created = mixes.createOrUpdateMix(durationMix, twoTracks);
                report.check(created && durationMix.mixId > 0, "a mix could be created for the duration checks");

                if (created && durationMix.mixId > 0)
                {
                    report.check(storedLengthOf(durationMix.mixId) == expectedLength(2),
                        std::format("creation stores the walked length ({} ms, expected {} ms)",
                            storedLengthOf(durationMix.mixId).count(),
                            expectedLength(2).count()));
                    report.check(durationMix.totalDuration == expectedLength(2),
                        "creation hands the derived length back to the caller instead of keeping the one passed in");

                    // (b) Appending replaces the length. This is the one that regressed: the old code
                    // stored the previous total, so the figure never grew with the mix.
                    auto fourTracks = buildTracks(4);
                    report.check(mixes.createOrUpdateMix(durationMix, fourTracks), "tracks could be appended to the mix");
                    report.check(storedLengthOf(durationMix.mixId) == expectedLength(4),
                        std::format("appending stores the new length, not the previous one ({} ms, expected {} ms)",
                            storedLengthOf(durationMix.mixId).count(),
                            expectedLength(4).count()));

                    // (c) Deleting a track goes through removeTracksFromMix, which writes MixTracks
                    // directly and never touched Mixes.total_length.
                    report.check(mixes.removeTracksFromMix(durationMix.mixId, {orderedIds.back()}), "a track could be removed from the mix");
                    report.check(storedLengthOf(durationMix.mixId) == expectedLength(3),
                        std::format("removing a track updates the stored length ({} ms, expected {} ms)",
                            storedLengthOf(durationMix.mixId).count(),
                            expectedLength(3).count()));
                    report.check(mixes.getMix(durationMix.mixId).numberOfTracks == 3, "removing a track updates the stored count");

                    // (d) A cue edit changes the length without changing the membership. updateMixTrack
                    // is another direct MixTracks write.
                    auto edited = mixes.getMixTracks(durationMix.mixId);
                    report.check(edited.size() == 3, "the mix reads back with three tracks before the cue edit");
                    if (edited.size() == 3)
                    {
                        // Trims the last track, so only the tail of the mix moves.
                        edited.back().cueEnd = Duration_t{-10};
                        report.check(mixes.updateMixTrack(durationMix.mixId, edited.back()), "a cue point could be edited");
                        report.check(storedLengthOf(durationMix.mixId) == expectedLength(3) - Duration_t{10},
                            std::format("a cue edit updates the stored length ({} ms, expected {} ms)",
                                storedLengthOf(durationMix.mixId).count(),
                                (expectedLength(3) - Duration_t{10}).count()));
                        edited.back().cueEnd = Duration_t{0};
                        mixes.updateMixTrack(durationMix.mixId, edited.back());
                    }

                    // (e) Reordering. With three identical tracks the length cannot change, so a check
                    // against it would pass whether or not reordering refreshes anything. The first
                    // track is therefore given a distinct attachTo, which makes the total depend on the
                    // order: the walk excludes the last track's attachTo and the first track's
                    // attachFrom, so moving that track from front to back changes the answer.
                    auto ordered = mixes.getMixTracks(durationMix.mixId);
                    report.check(ordered.size() == 3, "the mix has three tracks before the reorder");
                    if (ordered.size() == 3)
                    {
                        ordered.front().attachTo = fixtureDuration - Duration_t{40};
                        report.check(mixes.updateMixTrack(durationMix.mixId, ordered.front()), "the first track could be given a distinct attach point");

                        // [A B C] with A handing over 40 ms earlier: A at 0, B at D-60, C at 2D-80.
                        const auto beforeReorder = Duration_t{3 * fixtureDuration.count() - 80};
                        report.check(storedLengthOf(durationMix.mixId) == beforeReorder,
                            std::format("the distinct attach point shortened the mix ({} ms, expected {} ms)",
                                storedLengthOf(durationMix.mixId).count(),
                                beforeReorder.count()));

                        // [B C A]: B at 0, C at D-20, A at 2D-40. A's early handover no longer counts,
                        // because nothing follows it.
                        const auto afterReorder = Duration_t{3 * fixtureDuration.count() - 40};
                        report.check(afterReorder != beforeReorder, "the two orders really do have different lengths, so the next check can fail");

                        report.check(mixes.reorderTrackInMix(durationMix.mixId, 0, 2), "a track could be reordered");
                        report.check(storedLengthOf(durationMix.mixId) == afterReorder,
                            std::format("reordering updates the stored length ({} ms, expected {} ms)",
                                storedLengthOf(durationMix.mixId).count(),
                                afterReorder.count()));

                        // Back to uniform, so the checks after this one can keep using expectedLength.
                        auto restored = mixes.getMixTracks(durationMix.mixId);
                        restored.back().attachTo = fixtureDuration;
                        report.check(mixes.updateMixTrack(durationMix.mixId, restored.back()), "the attach point could be restored");
                        report.check(storedLengthOf(durationMix.mixId) == expectedLength(3),
                            std::format("restoring it returns the mix to its uniform length ({} ms, expected {} ms)",
                                storedLengthOf(durationMix.mixId).count(),
                                expectedLength(3).count()));
                    }

                    // (#70) The status line asks the mix's node. It has to answer with the mix's own count
                    // and length: the track query counted a track held twice once, and summed whole
                    // files with no overlap.
                    {
                        MixInfo repeatMix{};
                        repeatMix.name = "SelfTest Repeat Mix";
                        auto repeated = buildTracks(2);
                        auto again = repeated.front();
                        again.orderInMix = 2;
                        repeated.push_back(again);
                        report.check(mixes.createOrUpdateMix(repeatMix, repeated) && repeatMix.mixId > 0, "#70: a mix holding one track twice could be created");

                        auto *node = new MixNode{nullptr, mixes.getMix(repeatMix.mixId)};
                        AggregateStats stats{};
                        const bool answered = node->getAggregateStats(stats);
                        report.check(answered && stats.totalTracks == 3,
                            std::format("#70: the mix node counts every entry, the repeated track twice ({}, expected 3)", stats.totalTracks));
                        report.check(stats.totalDurationMs == expectedLength(3).count(),
                            std::format("#70: and reports the mix's length, overlaps taken off ({} ms, expected {} ms)",
                                stats.totalDurationMs,
                                expectedLength(3).count()));

                        // An append to the mix while its node exists, as Create Auto-Mix does to the selected
                        // mix: the node is kept and refreshed, not rebuilt. [A B A] + C is [A B A C].
                        auto appended = repeated;
                        auto extra = buildTracks(3).back();
                        extra.orderInMix = 3;
                        appended.push_back(extra);
                        report.check(mixes.createOrUpdateMix(repeatMix, appended), "#70: a track could be appended to the mix");
                        node->refreshCache(true);
                        AggregateStats afterAppend{};
                        const bool answeredAppend = node->getAggregateStats(afterAppend);
                        report.check(answeredAppend && afterAppend.totalTracks == 4,
                            std::format("#70: the refreshed node reports the appended count ({}, expected 4)", afterAppend.totalTracks));
                        report.check(afterAppend.totalDurationMs == expectedLength(4).count(),
                            std::format("#70: and the appended length ({} ms, expected {} ms)", afterAppend.totalDurationMs, expectedLength(4).count()));

                        // Deleting a row in the mix's view goes through the node, and what it reports next has
                        // to follow. [A B A C] less B is [A A C].
                        AggregateStats afterRemoval{};
                        // As MainComponent does it: analyze the selected row (B, row 1), then remove what the analysis
                        // offered. Since #110 that is the row's position, checked against the row as analyzed.
                        INavigationNode &asNode = *node;
                        const bool removed = asNode.removeObjects(asNode.analyzeDeletionRequest({1}).deletableObjectIds);
                        const bool answeredAfter = node->getAggregateStats(afterRemoval);
                        node->release(REFCOUNT_DEBUG_ARGS);
                        report.check(removed && answeredAfter && afterRemoval.totalTracks == 3,
                            std::format("#70: after a row is deleted through the node it reports the new count ({}, expected 3)", afterRemoval.totalTracks));
                        report.check(afterRemoval.totalDurationMs == expectedLength(3).count(),
                            std::format("#70: and the new length ({} ms, expected {} ms)", afterRemoval.totalDurationMs, expectedLength(3).count()));

                        // (#103) Editing one occurrence of the repeated track changes that occurrence only.
                        // updateMixTrack selected the row by track_id, so the second A's gain was written
                        // over the first A as well. The mix is [A A C] now.
                        auto rows = mixes.getMixTracks(repeatMix.mixId);
                        if (rows.size() == 3 && rows[0].trackId == rows[1].trackId)
                        {
                            const auto firstGain = rows[0].gainAdjustment;
                            auto secondA = rows[1];
                            secondA.gainAdjustment = firstGain + 1.5f;
                            report.check(mixes.updateMixTrack(repeatMix.mixId, secondA), "#103: the second occurrence of a repeated track could be edited");
                            const auto afterEdit = mixes.getMixTracks(repeatMix.mixId);
                            report.check(
                                afterEdit.size() == 3 && afterEdit[1].gainAdjustment == secondA.gainAdjustment, "#103: the edited occurrence has the new gain");
                            report.check(afterEdit.size() == 3 && afterEdit[0].gainAdjustment == firstGain,
                                std::format("#103: and the other occurrence keeps its own ({}, was {})",
                                    afterEdit.empty() ? -1.0f : afterEdit[0].gainAdjustment,
                                    firstGain));

                            // A position that no longer holds the track - the caller's view is stale - changes nothing.
                            auto stale = rows[2];
                            stale.trackId = rows[0].trackId;
                            stale.gainAdjustment = 3.75f;
                            report.check(!mixes.updateMixTrack(repeatMix.mixId, stale), "#103: an edit naming a position that holds another track is refused");
                            const auto afterStale = mixes.getMixTracks(repeatMix.mixId);
                            report.check(afterStale.size() == 3 && afterStale[0].gainAdjustment == firstGain && afterStale[2].gainAdjustment != 3.75f,
                                "#103: and changes no row");

                            // Two rows at one position. The index on (mix_id, order_in_mix) is not unique, so
                            // a damaged mix can hold the same track twice at one position. The update matches
                            // both and must be rolled back, not left writing one payload over two rows. The
                            // second row is added over a connection of its own, with a gain of its own.
                            SqliteDatabase side;
                            const bool sideOpen = side.open(pathToString(theTrackLibrary.getDatabaseFilePath()));
                            const bool duplicated =
                                sideOpen && side.execute(std::format("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) "
                                                                     "SELECT mix_id, track_id, order_in_mix, json_set(mix_data, '$.gainAdjustment', 2.0) "
                                                                     "FROM MixTracks WHERE mix_id = {} AND order_in_mix = 0",
                                                repeatMix.mixId));
                            report.check(duplicated, "#103: a second row could be put at the first row's position");
                            const auto gainsAtFirstPosition = [&side, &repeatMix]()
                            {
                                std::vector<double> gains;
                                SqliteStatement read{side,
                                    std::format("SELECT json_extract(mix_data, '$.gainAdjustment') FROM MixTracks "
                                                "WHERE mix_id = {} AND order_in_mix = 0 ORDER BY rowid",
                                        repeatMix.mixId)};
                                while (read.isValid() && read.getNextResult())
                                {
                                    gains.push_back(read.getFloat(0));
                                }
                                return gains;
                            };
                            const auto gainsBefore = gainsAtFirstPosition();
                            auto ambiguous = rows.front(); // rows holds three entries here; a re-read could be empty
                            ambiguous.gainAdjustment = 3.25f;
                            report.check(!mixes.updateMixTrack(repeatMix.mixId, ambiguous), "#103: an edit of a position two rows share is refused");
                            const auto gainsAfter = gainsAtFirstPosition();
                            report.check(gainsBefore.size() == 2 && gainsAfter == gainsBefore,
                                std::format("#103: and both rows keep their own gain ({} rows, {} and {})",
                                    gainsAfter.size(),
                                    gainsAfter.empty() ? -1.0 : gainsAfter.front(),
                                    gainsAfter.size() < 2 ? -1.0 : gainsAfter.back()));
                        }
                        else
                        {
                            report.check(false, std::format("#103: the mix is [A A C] after the removal ({} rows)", rows.size()));
                        }
                        mixes.removeMix(repeatMix.mixId);
                    }

                    // (#104) Moving one occurrence of a repeated track moves that occurrence only.
                    // reorderTrackInMix set the new position by track_id, so in [A B A] moving the second A to
                    // the front gave both A rows position 0. Each occurrence has a gain of its own here, to
                    // tell them apart.
                    {
                        MixInfo reorderMix{};
                        reorderMix.name = "SelfTest Repeat Reorder Mix";
                        auto aba = buildTracks(2);
                        auto secondA = aba.front();
                        secondA.orderInMix = 2;
                        aba.push_back(secondA);
                        aba[0].gainAdjustment = 1.0f;
                        aba[1].gainAdjustment = 1.5f;
                        aba[2].gainAdjustment = 2.0f;
                        report.check(mixes.createOrUpdateMix(reorderMix, aba) && reorderMix.mixId > 0, "#104: a mix [A B A] could be created");

                        report.check(mixes.reorderTrackInMix(reorderMix.mixId, 2, 0), "#104: the second A could be moved to the front");
                        const auto moved = mixes.getMixTracks(reorderMix.mixId);
                        std::vector<int> positions;
                        std::vector<float> gains;
                        std::string positionText;
                        for (const auto &row : moved)
                        {
                            positions.push_back(row.orderInMix);
                            gains.push_back(row.gainAdjustment);
                            positionText += std::format("{}{}", positionText.empty() ? "" : " ", row.orderInMix);
                        }
                        report.check(positions == std::vector<int>{0, 1, 2}, std::format("#104: every row keeps a position of its own ({})", positionText));
                        report.check(gains == std::vector<float>{2.0f, 1.0f, 1.5f}, "#104: and the order is [second A, first A, B]");

                        // A damaged mix with two rows at one position: moving "the" row there is refused, and
                        // nothing moves. The second row is added over a connection of its own.
                        SqliteDatabase side;
                        const bool duplicated = side.open(pathToString(theTrackLibrary.getDatabaseFilePath())) &&
                                                side.execute(std::format("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) "
                                                                         "SELECT mix_id, track_id, order_in_mix, mix_data FROM MixTracks "
                                                                         "WHERE mix_id = {} AND order_in_mix = 1",
                                                    reorderMix.mixId));
                        report.check(duplicated, "#104: a second row could be put at position 1");
                        // Position and gain per row, in stored order: the gains tell the occurrences apart.
                        const auto positionsOf = [&mixes, &reorderMix]()
                        {
                            std::vector<std::pair<int, float>> result;
                            for (const auto &row : mixes.getMixTracks(reorderMix.mixId))
                            {
                                result.emplace_back(row.orderInMix, row.gainAdjustment);
                            }
                            return result;
                        };
                        const auto beforeAmbiguous = positionsOf();
                        report.check(!mixes.reorderTrackInMix(reorderMix.mixId, 1, 0), "#104: moving a position two rows share is refused");
                        const auto afterAmbiguous = positionsOf();
                        report.check(beforeAmbiguous.size() == 4 && afterAmbiguous == beforeAmbiguous, "#104: and moves nothing");

                        // (#105) Removing "the" row at that position deleted every row there.
                        report.check(!mixes.removeTrackFromMixAtOrder(reorderMix.mixId, 1), "#105: removing at a position two rows share is refused");
                        const auto afterRemoval = positionsOf();
                        report.check(afterRemoval == beforeAmbiguous,
                            std::format("#105: and removes nothing ({} rows, was {})", afterRemoval.size(), beforeAmbiguous.size()));

                        // And with one row at the position it removes that row, and only that one.
                        report.check(mixes.removeTrackFromMixAtOrder(reorderMix.mixId, 0), "#105: removing at a position one row holds succeeds");
                        const auto afterSingle = positionsOf();
                        report.check(afterSingle.size() == 3 && std::ranges::none_of(afterSingle,
                                                                    [](const auto &row)
                                                                    {
                                                                        return row.second == 2.0f;
                                                                    }),
                            std::format("#105: and removes exactly that row ({} rows left)", afterSingle.size()));

                        // (#106) The removals by track id resolve an occurrence to its position and deleted every
                        // row there. Both A rows are at position 0 now, and B alone at 1.
                        const auto beforeById = positionsOf();
                        report.check(
                            !mixes.removeTrackFromMix(reorderMix.mixId, aba[0].trackId), "#106: removing one A by track id at a shared position is refused");
                        report.check(!mixes.removeTracksFromMix(reorderMix.mixId, {aba[0].trackId}), "#106: so is removing it through the batch removal");
                        const auto afterById = positionsOf();
                        report.check(
                            afterById == beforeById, std::format("#106: and neither removes anything ({} rows, was {})", afterById.size(), beforeById.size()));
                        report.check(mixes.removeTracksFromMix(reorderMix.mixId, {aba[1].trackId}), "#106: removing B, alone at its position, succeeds");
                        report.check(positionsOf().size() == 2, std::format("#106: and removes B only ({} rows left)", positionsOf().size()));
                        mixes.removeMix(reorderMix.mixId);
                    }

                    // (#108) A batch removal asking for more occurrences than the mix holds removes nothing and
                    // says so. It removed what it could and reported success.
                    {
                        MixInfo partialMix{};
                        partialMix.name = "SelfTest Partial Removal Mix";
                        auto ab = buildTracks(2);
                        report.check(mixes.createOrUpdateMix(partialMix, ab) && partialMix.mixId > 0, "#108: a mix [A B] could be created");
                        report.check(!mixes.removeTracksFromMix(partialMix.mixId, {ab[0].trackId, ab[0].trackId}),
                            "#108: removing A twice from a mix holding it once is refused");
                        report.check(mixes.getMixTracks(partialMix.mixId).size() == 2,
                            std::format("#108: and removes nothing ({} rows)", mixes.getMixTracks(partialMix.mixId).size()));
                        report.check(mixes.removeTracksFromMix(partialMix.mixId, {ab[0].trackId}), "#108: removing A once succeeds");
                        report.check(mixes.getMixTracks(partialMix.mixId).size() == 1,
                            std::format("#108: and removes it ({} rows)", mixes.getMixTracks(partialMix.mixId).size()));
                        mixes.removeMix(partialMix.mixId);
                    }

                    // (#110) Deleting a selected row of a mix view removes that row. The node handed the rows' track
                    // ids to the removal, which took the first occurrence of each - so selecting the second A of
                    // [A B A] removed the first. Each occurrence has a gain of its own here, to tell them apart.
                    {
                        MixInfo viewMix{};
                        viewMix.name = "SelfTest Row Removal Mix";
                        auto aba = buildTracks(2);
                        auto secondA = aba.front();
                        secondA.orderInMix = 2;
                        aba.push_back(secondA);
                        aba[0].gainAdjustment = 1.0f;
                        aba[1].gainAdjustment = 1.5f;
                        aba[2].gainAdjustment = 2.0f;
                        report.check(mixes.createOrUpdateMix(viewMix, aba) && viewMix.mixId > 0, "#110: a mix [A B A] could be created");

                        auto *view = new MixNode{nullptr, mixes.getMix(viewMix.mixId)};
                        EnsureNodeIsReleased releaseView{view};
                        INavigationNode &asView = *view;
                        const auto analysis = asView.analyzeDeletionRequest({2});
                        const bool removed = !analysis.deletableObjectIds.empty() && asView.removeObjects(analysis.deletableObjectIds);
                        std::vector<float> gains;
                        for (const auto &row : mixes.getMixTracks(viewMix.mixId))
                        {
                            gains.push_back(row.gainAdjustment);
                        }
                        report.check(removed, "#110: the selected row could be removed through the mix's view");
                        report.check(gains == std::vector<float>{1.0f, 1.5f},
                            std::format("#110: and it is the selected occurrence that went - the first A stays ({} rows left)", gains.size()));

                        // The position-based removal is all or nothing.
                        const auto left = mixes.getMixTracks(viewMix.mixId);
                        report.check(left.size() == 2, std::format("#110: the mix holds the two rows the refusals are tried on ({})", left.size()));
                        if (left.size() == 2)
                        {
                            auto nowhere = left.front();
                            nowhere.orderInMix = 7;
                            report.check(!mixes.removeTracksFromMixAtOrders(viewMix.mixId, {left[0], left[0]}), "#110: a position given twice is refused");
                            report.check(!mixes.removeTracksFromMixAtOrders(viewMix.mixId, {left[0], nowhere}), "#110: so is a position the mix does not have");
                            report.check(mixes.getMixTracks(viewMix.mixId).size() == 2, "#110: and neither removes anything");
                        }

                        // The same with two occurrences of one track, where only their settings tell them apart:
                        // A1 selected in [A1 B A2], then A2 moved to the front, so A2 sits where A1 was.
                        {
                            MixInfo swapMix{};
                            swapMix.name = "SelfTest Stale Occurrence Mix";
                            auto swapRows = buildTracks(2);
                            auto a2 = swapRows.front();
                            a2.orderInMix = 2;
                            swapRows.push_back(a2);
                            swapRows[0].gainAdjustment = 1.0f;
                            swapRows[1].gainAdjustment = 1.5f;
                            swapRows[2].gainAdjustment = 2.0f;
                            report.check(mixes.createOrUpdateMix(swapMix, swapRows) && swapMix.mixId > 0, "#110: a mix [A1 B A2] could be created");
                            auto *swapView = new MixNode{nullptr, mixes.getMix(swapMix.mixId)};
                            EnsureNodeIsReleased releaseSwap{swapView};
                            INavigationNode &asSwap = *swapView;
                            const auto swapAnalysis = asSwap.analyzeDeletionRequest({0});
                            const bool a2Moved = mixes.reorderTrackInMix(swapMix.mixId, 2, 0);
                            const bool swapRemoved = asSwap.removeObjects(swapAnalysis.deletableObjectIds);
                            std::vector<float> swapGains;
                            for (const auto &row : mixes.getMixTracks(swapMix.mixId))
                            {
                                swapGains.push_back(row.gainAdjustment);
                            }
                            report.check(a2Moved && !swapRemoved, "#110: a removal of A1 confirmed after A2 took its place is refused");
                            report.check(swapGains == std::vector<float>{2.0f, 1.0f, 1.5f},
                                std::format("#110: and every occurrence keeps its row and its gain ({} rows)", swapGains.size()));
                            mixes.removeMix(swapMix.mixId);
                        }

                        // A removal confirmed after the mix changed in another window is refused. Analyzed with B
                        // at position 1 of [A, B, C]; then B is moved to the end, so C sits at position 1.
                        auto abc = buildTracks(3);
                        MixInfo staleMix{};
                        staleMix.name = "SelfTest Stale Removal Mix";
                        report.check(mixes.createOrUpdateMix(staleMix, abc) && staleMix.mixId > 0, "#110: a mix [A B C] could be created");
                        auto *staleView = new MixNode{nullptr, mixes.getMix(staleMix.mixId)};
                        EnsureNodeIsReleased releaseStale{staleView};
                        INavigationNode &asStale = *staleView;
                        const auto staleAnalysis = asStale.analyzeDeletionRequest({1});
                        const bool movedElsewhere = mixes.reorderTrackInMix(staleMix.mixId, 1, 2);
                        const bool staleRemoved = asStale.removeObjects(staleAnalysis.deletableObjectIds);
                        std::vector<TrackId> afterStale;
                        for (const auto &row : mixes.getMixTracks(staleMix.mixId))
                        {
                            afterStale.push_back(row.trackId);
                        }
                        report.check(movedElsewhere && !staleRemoved, "#110: a removal confirmed after the row moved elsewhere is refused");
                        report.check(afterStale == std::vector<TrackId>{abc[0].trackId, abc[2].trackId, abc[1].trackId},
                            std::format("#110: and the mix keeps all three rows, as moved ({} rows)", afterStale.size()));
                        mixes.removeMix(staleMix.mixId);
                        mixes.removeMix(viewMix.mixId);
                    }

                    // (f) A track deleted from the middle of the mix.
                    //
                    // Not a mix row whose track cannot be resolved: MixTracks.track_id is a foreign key
                    // that cascades, so deleting a track takes its mix row with it, and no row pointing
                    // at a deleted track can exist while that key stands. An unresolvable row is
                    // reached the other way, through a query that filters offline folders, and what a
                    // walk over a mix does with one is checked separately over the walk itself. What is
                    // reachable here, and what this checks, is that a cascade leaves the stored length
                    // describing what remains.
                    const auto beforeDeletion = mixes.getMixTracks(durationMix.mixId);
                    report.check(beforeDeletion.size() == 3, std::format("the mix has three tracks before the deletion (has {})", beforeDeletion.size()));
                    if (beforeDeletion.size() == 3)
                    {
                        report.check(db.removeTracks({beforeDeletion[1].trackId}).isOk(), "the middle track could be deleted from the library");

                        const auto survivors = mixes.getMixTracks(durationMix.mixId);
                        report.check(survivors.size() == 2, std::format("deleting it cascaded its row out of the mix (left {})", survivors.size()));

                        // Read before anything is recomputed. Repairing first and checking afterwards
                        // would pass whether or not the deletion refreshed anything, which is exactly
                        // what production does not do for itself.
                        report.check(storedLengthOf(durationMix.mixId) == expectedLength(2),
                            std::format("deleting a track updates the mixes it cascaded out of ({} ms, expected {} ms)",
                                storedLengthOf(durationMix.mixId).count(),
                                expectedLength(2).count()));
                        report.check(mixes.getMix(durationMix.mixId).numberOfTracks == 2, "the cascade updated the stored count too");

                        // And the recomputation finds nothing to do, which is the same statement made
                        // from the other side: the deletion already left the row correct.
                        MixDurationCheck check;
                        report.check(mixes.recomputeMixDuration(durationMix.mixId, check).isOk(), "the mix can be rechecked after the cascade");
                        report.check(!check.changed, "the recheck finds nothing to correct, because the deletion already did it");
                    }

                    // (g) Rechecking a mix that is already right must not write. That is what makes a
                    // second run of the repair a verification of the first rather than a repeat.
                    MixDurationCheck recheck;
                    report.check(mixes.recomputeMixDuration(durationMix.mixId, recheck).isOk(), "a correct mix can be rechecked");
                    report.check(!recheck.changed, "rechecking a mix that is already correct does not write to it");
                    report.check(recheck.previous.totalLength == recheck.current.totalLength,
                        "an unchanged recheck reports the same length before and after");

                    // (h) The repair actually repairing something.
                    //
                    // Every check above starts from a correct row, so none of them would notice if
                    // recomputeMixDuration never wrote anything at all. This stages the state the whole
                    // one-off pass exists for - a stored summary that disagrees with the rows - and
                    // checks the correction, both reported figures, and what actually landed in the row.
                    //
                    // Staged over the test's own connection because nothing reachable through the
                    // interfaces can write those columns any more. That is the fix; it is also why this
                    // case has to be built from outside.
                    const auto correctLength = storedLengthOf(durationMix.mixId);
                    const auto correctCount = mixes.getMix(durationMix.mixId).numberOfTracks;

                    // Deliberately both wrong, and wrong in the direction the real library was: a length
                    // far longer than the mix, and a count that does not match its rows either.
                    constexpr int64_t kWrongLengthMs = 99'999'999;
                    const bool staged = setMixSummary(databasePath, durationMix.mixId, correctCount + 7, kWrongLengthMs);
                    report.check(staged, "a wrong summary could be staged onto the mix");

                    if (staged)
                    {
                        report.check(storedLengthOf(durationMix.mixId) == Duration_t{kWrongLengthMs}, "the staged summary really is in the row");

                        MixDurationCheck repair;
                        report.check(mixes.recomputeMixDuration(durationMix.mixId, repair).isOk(), "the mix with a wrong summary can be rechecked");
                        report.check(repair.changed, "a mix whose summary disagrees with its rows is corrected");

                        report.check(repair.previous.totalLength == Duration_t{kWrongLengthMs} && repair.previous.trackCount == correctCount + 7,
                            "the report of what was there beforehand matches what was staged");
                        report.check(repair.current.totalLength == correctLength && repair.current.trackCount == correctCount,
                            "the report of what it became matches the walk");

                        // The row itself, not just what the call said about it.
                        report.check(storedLengthOf(durationMix.mixId) == correctLength,
                            std::format("the corrected length reached the database ({} ms, expected {} ms)",
                                storedLengthOf(durationMix.mixId).count(),
                                correctLength.count()));
                        report.check(mixes.getMix(durationMix.mixId).numberOfTracks == correctCount, "the corrected count reached the database too");

                        // And running it again finds nothing to do, which is what makes a second pass a
                        // verification of the first.
                        MixDurationCheck second;
                        report.check(mixes.recomputeMixDuration(durationMix.mixId, second).isOk(), "the repaired mix can be rechecked");
                        report.check(!second.changed, "a second pass over a repaired mix changes nothing");
                    }

                    // (i) A middle row that cannot be decoded.
                    //
                    // The failure this pins down is not the parse itself - it is what the readers do
                    // with it. Returning the rows that came before the bad one hands back a shorter
                    // mix, and the next save rewrites the row set to match: every track after the
                    // corrupt one, permanently gone. So the rule is all rows or none, and every caller
                    // that might write the mix back has to be able to tell those apart from an empty
                    // mix.
                    //
                    // Three rows first. The cascade above left two, and corrupting the last of two
                    // proves less: with a valid row on each side of the bad one, a reader that
                    // published what it had managed to read would hand back exactly one row - a number
                    // that is neither the empty answer nor the right one, so the checks below can tell
                    // all three outcomes apart.
                    auto survivors = mixes.getMixTracks(durationMix.mixId);
                    report.check(survivors.size() == 2, "two rows survived the cascade, to be built back up to three");
                    if (survivors.size() == 2)
                    {
                        // The same track twice is fine - a mix may list one more than once - and it
                        // avoids depending on a fourth track that earlier steps may have deleted.
                        auto three = survivors;
                        three.push_back(survivors.front());

                        // Renumbered from zero, rather than kept as they came back. A cascade does not
                        // renumber, so these two carry orders 0 and 2 - and MixTracks has only an
                        // index on (mix_id, order_in_mix), not a unique constraint, so appending a
                        // third at position 2 is accepted and leaves the mix with no row at position
                        // 1 at all. The corruption below then matches nothing.
                        for (size_t i = 0; i < three.size(); ++i)
                        {
                            three[i].orderInMix = static_cast<int>(i);
                        }
                        report.check(mixes.createOrUpdateMix(durationMix, three), "the mix could be built back up to three rows");

                        const auto rebuilt = mixes.getMixTracks(durationMix.mixId);
                        bool contiguous = rebuilt.size() == 3;
                        for (size_t i = 0; contiguous && i < rebuilt.size(); ++i)
                        {
                            contiguous = rebuilt[i].orderInMix == static_cast<int>(i);
                        }
                        report.check(contiguous, "the rebuilt rows sit at positions 0, 1 and 2, so there is a middle one to corrupt");
                    }

                    const auto beforeCorruption = mixes.getMix(durationMix.mixId);
                    report.check(beforeCorruption.numberOfTracks == 3, std::format("three rows are in place before the corruption (found {})", beforeCorruption.numberOfTracks));

                    // Order 1 of 0, 1, 2: a valid row before it and a valid row after it.
                    const bool corrupted = corruptMixData(databasePath, durationMix.mixId, 1);
                    report.check(corrupted, "the middle row's mix_data could be corrupted");

                    if (corrupted)
                    {
                        std::vector<MixTrack> readBack;
                        const auto readResult = mixes.readMixTracks(durationMix.mixId, readBack);
                        report.check(!readResult.isOk(), "reading a mix with an undecodable row fails rather than succeeding partly");
                        report.check(readBack.empty(),
                            std::format("a failed read hands back nothing, not the row before the bad one (got {})", readBack.size()));
                        report.check(readResult.errorMessage.find("mix_data") != std::string::npos,
                            std::format("the reason names what went wrong (said: '{}')", readResult.errorMessage));

                        // The statusless wrapper is what display-only callers use. It must return an
                        // empty mix, which is obviously wrong, rather than a prefix, which is not.
                        report.check(mixes.getMixTracks(durationMix.mixId).empty(), "the statusless reader returns nothing rather than a prefix");

                        // And the summary is not rewritten from what could be parsed.
                        MixDurationCheck afterCorruption;
                        report.check(!mixes.recomputeMixDuration(durationMix.mixId, afterCorruption).isOk(),
                            "recomputing refuses a mix it cannot fully read");
                        report.check(!afterCorruption.changed, "a refused recomputation writes nothing");

                        const auto afterMix = mixes.getMix(durationMix.mixId);
                        report.check(afterMix.totalDuration == beforeCorruption.totalDuration && afterMix.numberOfTracks == beforeCorruption.numberOfTracks,
                            "the stored summary is left exactly as it was");
                    }

                    mixes.removeMix(durationMix.mixId);
                }

                // #120, #109: after a removal, Smart Automix recalculates the transitions at the boundaries the
                // removal created, and only those. A, B and X/C are three fixture tracks; A and B get valid
                // cached energy analysis, so a recalculation moves A's attachTo off 1234 ms and B's attachFrom
                // off 777 ms. Rows whose values stay are rows that were left alone. The tracks are read again here:
                // checks above remove some of the fixtures.
                std::vector<TrackId> currentIds;
                for (const auto &entry : tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId))
                {
                    currentIds.push_back(entry.second.trackId);
                }
                if (currentIds.size() >= 3)
                {
                    const auto trackA = currentIds[0];
                    const auto trackB = currentIds[1];
                    const auto trackOther = currentIds[2];
                    SqliteDatabase side;
                    const bool sideOpen = side.open(pathToString(theTrackLibrary.getDatabaseFilePath()));
                    // The tracks' own energy columns, put back afterwards for the sections below.
                    const bool backedUp = sideOpen && side.execute(std::format("CREATE TABLE selftest_energy_backup AS SELECT track_id, intro_end, "
                                                                               "outro_start, beat_locations_json FROM Tracks WHERE track_id IN ({}, {})",
                                                          trackA,
                                                          trackB));
                    background_tasks::EnergyAnalysisResult energy{};
                    energy.energyContour = {0.2f, 0.9f};
                    energy.isValid = true;
                    const auto energyJson = energy.toJson().dump();
                    auto &trackDb = theTrackLibrary.getTrackDatabase();
                    const bool analysed = backedUp && trackDb.updateTrackEnergyData(trackA, Duration_t{500}, Duration_t{1500}, energyJson).isOk() &&
                                          trackDb.updateTrackEnergyData(trackB, Duration_t{500}, Duration_t{1500}, energyJson).isOk();
                    const bool smartBefore = config::theSettings.mixEditingSettings.useSmartAutomix.get();
                    config::theSettings.mixEditingSettings.useSmartAutomix.set(true);
                    report.check(analysed, "#120: two tracks were given energy analysis for the recalculation");

                    const auto row = [](TrackId trackId, int order)
                    {
                        MixTrack mixTrack{};
                        mixTrack.trackId = trackId;
                        mixTrack.orderInMix = order;
                        mixTrack.attachFrom = Duration_t{777};
                        mixTrack.attachTo = Duration_t{1234};
                        return mixTrack;
                    };
                    const auto attachText = [](const std::vector<MixTrack> &rows)
                    {
                        std::string text;
                        for (const auto &r : rows)
                        {
                            text += std::format("{}[{}..{}]", text.empty() ? "" : " ", r.attachFrom.count(), r.attachTo.count());
                        }
                        return text;
                    };

                    // #120: [A1 X B1 A2 B2] without X. The new boundary is A1 -> B1; B1 -> A2 and A2 -> B2 were there
                    // before. Through each of the three removals, which delete and renumber on their own and then
                    // share the recalculation.
                    const auto removeX = [&](const std::string &how, const std::function<bool(MixId, const std::vector<MixTrack> &)> &remove)
                    {
                        MixInfo pairMix{};
                        pairMix.name = "SelfTest Repeated Pair Mix";
                        std::vector<MixTrack> pairRows{row(trackA, 0), row(trackOther, 1), row(trackB, 2), row(trackA, 3), row(trackB, 4)};
                        const bool made = mixes.createOrUpdateMix(pairMix, pairRows) && pairMix.mixId > 0;
                        const bool removed = made && remove(pairMix.mixId, mixes.getMixTracks(pairMix.mixId));
                        const auto after = mixes.getMixTracks(pairMix.mixId);
                        report.check(
                            removed && after.size() == 4, std::format("#120 ({}): X could be removed from [A1 X B1 A2 B2] ({} rows left)", how, after.size()));
                        if (after.size() == 4)
                        {
                            report.check(after[0].attachTo != Duration_t{1234} && after[1].attachFrom != Duration_t{777},
                                std::format("#120 ({}): the new boundary A1 -> B1 is recalculated ({})", how, attachText(after)));
                            report.check(after[1].attachTo == Duration_t{1234} && after[2].attachFrom == Duration_t{777} &&
                                             after[2].attachTo == Duration_t{1234} && after[3].attachFrom == Duration_t{777} &&
                                             after[3].attachTo == Duration_t{1234},
                                std::format(
                                    "#120 ({}): and the boundaries that were there before - B1 -> A2, A2 -> B2 - are left alone ({})", how, attachText(after)));
                        }
                        if (made)
                        {
                            mixes.removeMix(pairMix.mixId);
                        }
                    };
                    if (analysed)
                    {
                        removeX("by position",
                            [&mixes](MixId mixId, const std::vector<MixTrack> &)
                            {
                                return mixes.removeTrackFromMixAtOrder(mixId, 1);
                            });
                        removeX("by track id",
                            [&mixes, trackOther](MixId mixId, const std::vector<MixTrack> &)
                            {
                                return mixes.removeTrackFromMix(mixId, trackOther);
                            });
                        removeX("as the mix view removes rows",
                            [&mixes](MixId mixId, const std::vector<MixTrack> &rows)
                            {
                                return rows.size() == 5 && mixes.removeTracksFromMixAtOrders(mixId, {rows[1]});
                            });
                    }

                    // #178: A's analysis no longer matches the track - its outro marker lies past the end, as after a
                    // rescan found the file shorter - and A's saved attachTo (3500 ms) lies past the end of the 2000 ms
                    // file too. A removal that puts A next to B gives that boundary the fixed fallback, inside both
                    // files; a new automix gives the pair the fallback with the crossfade it was asked for.
                    if (analysed)
                    {
                        const bool stale = trackDb.updateTrackEnergyData(trackA, Duration_t{500}, Duration_t{86'400'000}, energyJson).isOk();
                        const auto infoA = trackDb.getTrackById(trackA);
                        const auto infoB = trackDb.getTrackById(trackB);
                        const bool staged = stale && infoA && infoB;
                        using background_tasks::TransitionCalculator;
                        using background_tasks::TransitionResult;

                        MixInfo staleMix{};
                        staleMix.name = "SelfTest Stale Analysis Mix";
                        std::vector<MixTrack> staleRows{row(trackA, 0), row(trackOther, 1), row(trackB, 2)};
                        staleRows[0].attachTo = Duration_t{3500};
                        const bool made = staged && mixes.createOrUpdateMix(staleMix, staleRows) && staleMix.mixId > 0;
                        const bool removed = made && mixes.removeTrackFromMixAtOrder(staleMix.mixId, 1);
                        const auto after = mixes.getMixTracks(staleMix.mixId);
                        const auto recalculated =
                            staged ? TransitionCalculator::calculateFallback(infoA->duration, infoB->duration, Duration_t{5000}) : TransitionResult{};
                        report.check(removed && after.size() == 2 && after[0].attachTo == recalculated.attachToA && after[0].attachTo < infoA->duration &&
                                         after[1].attachFrom == recalculated.attachFromB,
                            std::format("#178: a recalculation gives a boundary the fallback when A's analysis does not match the track ({}; expected A "
                                        "to {} ms, B from {} ms)",
                                attachText(after),
                                recalculated.attachToA.count(),
                                recalculated.attachFromB.count()));
                        if (made)
                        {
                            mixes.removeMix(staleMix.mixId);
                        }

                        // 300 ms: below the quarter of a 2000 ms track that the fallback caps a crossfade at, so the
                        // result shows whose crossfade was used.
                        MixInfo autoMix{};
                        autoMix.name = "SelfTest Stale Analysis Automix";
                        std::vector<MixTrack> autoRows;
                        const bool autoMade = staged && mixes.createAndSaveAutoMix({*infoA, *infoB}, autoMix, autoRows, WorkingSetId{0}, Duration_t{300});
                        const auto expected =
                            staged ? TransitionCalculator::calculateFallback(infoA->duration, infoB->duration, Duration_t{300}) : TransitionResult{};
                        report.check(autoMade && autoRows.size() == 2 && expected.crossfadeDuration == Duration_t{300} &&
                                         autoRows[0].attachTo == expected.attachToA && autoRows[1].attachFrom == expected.attachFromB,
                            std::format("#178: a new automix gives that pair the fallback with its own crossfade ({}; expected A to {} ms, B from {} ms)",
                                attachText(autoRows),
                                expected.attachToA.count(),
                                expected.attachFromB.count()));
                        if (autoMix.mixId > 0)
                        {
                            mixes.removeMix(autoMix.mixId);
                        }
                        // The Create Mix dialog appending B to a mix that ends in A: the same fallback, applied to the row
                        // already in the mix and saved. A's envelope is moved with its attach point and stays in the file.
                        MixInfo appendMix{};
                        appendMix.name = "SelfTest Stale Analysis Append";
                        std::vector<MixTrack> appendRows(1);
                        appendRows[0].trackId = trackA;
                        appendRows[0].orderInMix = 0;
                        appendRows[0].attachFrom = Duration_t{0};
                        appendRows[0].attachTo = staged ? infoA->duration : Duration_t{0};
                        appendRows[0].envelopePoints = {{Duration_t{0}, VOLUME_NORMALIZATION}, {appendRows[0].attachTo, VOLUME_NORMALIZATION}};
                        const bool appendMade = staged && mixes.createOrUpdateMix(appendMix, appendRows) && appendMix.mixId > 0;
                        int appendCalls = 0;
                        bool appendSucceeded = false;
                        if (appendMade)
                        {
                            jucyaudio::ui::CreateMixDialogComponent dialog{{*infoB},
                                WorkingSetId{0},
                                [&appendCalls, &appendSucceeded](bool success, const MixInfo &)
                                {
                                    ++appendCalls;
                                    appendSucceeded = success;
                                }};
                            jucyaudio::ui::CreateMixDialogTestAccess::finishAppendToMix(dialog, appendMix);
                        }
                        const auto appended = mixes.getMixTracks(appendMix.mixId);
                        const bool envelopeInFile = appended.size() == 2 && !appended[0].envelopePoints.empty() &&
                                                    std::ranges::all_of(appended[0].envelopePoints,
                                                        [&infoA](const EnvelopePoint &point)
                                                        {
                                                            return point.time >= Duration_t{0} && point.time <= infoA->duration;
                                                        });
                        std::string envelopeText;
                        if (appended.size() == 2)
                        {
                            for (const auto &point : appended[0].envelopePoints)
                            {
                                envelopeText += std::format("{}{}@{}", envelopeText.empty() ? "" : " ", point.volume, point.time.count());
                            }
                        }
                        report.check(appendCalls == 1 && appendSucceeded && appended.size() == 2 && appended[0].attachTo == recalculated.attachToA &&
                                         appended[1].trackId == trackB && appended[1].attachFrom == recalculated.attachFromB && envelopeInFile,
                            std::format("#178: the Create Mix dialog appends B with the fallback and saves it ({}; expected A to {} ms, B from {} ms; A's "
                                        "envelope: {})",
                                attachText(appended),
                                recalculated.attachToA.count(),
                                recalculated.attachFromB.count(),
                                envelopeText));
                        if (appendMix.mixId > 0)
                        {
                            mixes.removeMix(appendMix.mixId);
                        }

                        report.check(trackDb.updateTrackEnergyData(trackA, Duration_t{500}, Duration_t{1500}, energyJson).isOk(),
                            "#178: A's analysis was put back for the checks below");
                    }

                    // A recalculated row whose write changes nothing - here a trigger that ignores the update of the
                    // row now at position 1, B1, after A1's write went through - fails the removal, and the whole
                    // removal is rolled back: the mix is as it was.
                    if (analysed)
                    {
                        MixInfo ignoredMix{};
                        ignoredMix.name = "SelfTest Ignored Rewrite Mix";
                        std::vector<MixTrack> ignoredRows{row(trackA, 0), row(trackOther, 1), row(trackB, 2), row(trackA, 3), row(trackB, 4)};
                        const bool made = mixes.createOrUpdateMix(ignoredMix, ignoredRows) && ignoredMix.mixId > 0;
                        const auto before = mixes.getMixTracks(ignoredMix.mixId);
                        const bool armed = made && side.execute(std::format("CREATE TRIGGER selftest_ignore_rewrite BEFORE UPDATE OF mix_data ON MixTracks "
                                                                            "WHEN OLD.mix_id = {} AND OLD.order_in_mix = 1 BEGIN SELECT RAISE(IGNORE); END;",
                                                       ignoredMix.mixId));
                        const bool removed = armed && mixes.removeTrackFromMixAtOrder(ignoredMix.mixId, 1);
                        std::ignore = side.execute("DROP TRIGGER IF EXISTS selftest_ignore_rewrite;");
                        const auto after = mixes.getMixTracks(ignoredMix.mixId);
                        const auto sameRows = [](const std::vector<MixTrack> &left, const std::vector<MixTrack> &right)
                        {
                            return left.size() == right.size() && std::ranges::equal(left,
                                                                      right,
                                                                      [](const MixTrack &l, const MixTrack &r)
                                                                      {
                                                                          return l.trackId == r.trackId && l.orderInMix == r.orderInMix &&
                                                                                 l.attachFrom == r.attachFrom && l.attachTo == r.attachTo;
                                                                      });
                        };
                        report.check(armed && !removed && before.size() == 5 && sameRows(after, before),
                            std::format("#120: a recalculated row whose write changes nothing fails the removal, and the mix is as it was "
                                        "(armed={}, removed={}, {} rows: {})",
                                armed,
                                removed,
                                after.size(),
                                attachText(after)));
                        if (made)
                        {
                            mixes.removeMix(ignoredMix.mixId);
                        }
                    }

                    // #109: a damaged mix with two A rows at position 0, then C, then B. Removing C makes the second
                    // A row and B neighbours; only that A row may change, not both rows at its position.
                    if (analysed)
                    {
                        MixInfo damagedMix{};
                        damagedMix.name = "SelfTest Shared Position Mix";
                        std::vector<MixTrack> damagedRows{row(trackA, 0), row(trackOther, 1), row(trackB, 2)};
                        const bool made = mixes.createOrUpdateMix(damagedMix, damagedRows) && damagedMix.mixId > 0;
                        const bool duplicated = made && side.execute(std::format("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) "
                                                                                 "SELECT mix_id, track_id, order_in_mix, mix_data FROM MixTracks "
                                                                                 "WHERE mix_id = {} AND order_in_mix = 0",
                                                            damagedMix.mixId));
                        const bool removed = duplicated && mixes.removeTrackFromMixAtOrder(damagedMix.mixId, 1);
                        const auto after = mixes.getMixTracks(damagedMix.mixId);
                        report.check(removed && after.size() == 3,
                            std::format("#109: C could be removed from a mix holding two A rows at position 0 ({} rows left)", after.size()));
                        if (after.size() == 3)
                        {
                            report.check(
                                after[0].attachTo == Duration_t{1234} && after[1].attachTo != Duration_t{1234} && after[2].attachFrom != Duration_t{777},
                                std::format("#109: only the A row next to B is recalculated, not every row at its position ({})", attachText(after)));
                        }
                        if (made)
                        {
                            mixes.removeMix(damagedMix.mixId);
                        }
                    }

                    config::theSettings.mixEditingSettings.useSmartAutomix.set(smartBefore);
                    if (backedUp)
                    {
                        const bool restored = side.execute("UPDATE Tracks SET intro_end = b.intro_end, outro_start = b.outro_start, "
                                                           "beat_locations_json = b.beat_locations_json FROM selftest_energy_backup AS b "
                                                           "WHERE Tracks.track_id = b.track_id") &&
                                              side.execute("DROP TABLE selftest_energy_backup");
                        report.check(restored, "#120: the two tracks' energy columns were put back");
                    }
                }
                else
                {
                    report.check(false, std::format("#120: three fixture tracks for the recalculation checks ({})", currentIds.size()));
                }
            }

            // --- 8. A forced rescan refreshes rows instead of colliding with them. ---
            //
            // The forced path used to build a TrackInfo from the file, leave its track id unset, and
            // hand it to saveTrackInfo - which decides insert or update on that id. So every file it
            // was asked to refresh took the INSERT branch and hit UNIQUE(folder_id, filename). A forced
            // rescan did nothing at all, once per file, and reported success.
            //
            // Setting the id would have been the smaller fix and the wrong one: saveTrackInfo's UPDATE
            // writes every column, and a TrackInfo built from a file carries defaults for everything
            // the file cannot answer for. The checks below are as much about what a rescan must not
            // touch as about what it must.
            {
                // A baseline of its own, taken now rather than reusing step 1's.
                //
                // Section 7 deleted a track from the library whose file is still sitting in the tree, so
                // the next scan legitimately inserts it again under a new id. Comparing against the ids
                // step 1 recorded would fail on that alone and say nothing about the forced path. One
                // plain scan settles the library against the tree first; everything below is measured
                // from what that leaves.
                report.check(runScan({rootFolderId}, false, report, "settle before the forced rescan"), "the settling scan reports success");

                const auto baselineCount = static_cast<int>(trackRowsUnder(db, rootFolderId).size());
                const auto baselineIds = idsOf(tracksUnder(db, rootFolderId));
                report.check(baselineCount > 0 && static_cast<int>(baselineIds.size()) == baselineCount,
                    std::format("the library and the tree agree before the forced rescan ({} tracks)", baselineCount));

                const auto victimId = baselineIds.begin()->second;

                // Analysis and library history, staged so a rescan has something to flatten. Neither is
                // derivable from the file, which is what makes them the test.
                report.check(db.updateTrackBpm(victimId, AudioMetadata{128.0f}).isOk(), "a BPM could be staged onto a track");

                const auto before = db.getTrackById(victimId);
                report.check(before.has_value() && before->bpm.has_value() && before->bpm.value() > 0, "the staged BPM really is in the row");

                // Compared against itself afterwards rather than against a literal: the column is
                // normalised on the way in, and this is a test of what a rescan preserves, not of the
                // normalisation constant.
                const auto bpmBefore = (before.has_value() && before->bpm.has_value()) ? before->bpm.value() : 0;
                const auto dateAddedBefore = before.has_value() ? before->date_added : Timestamp_t{};

                // A title to lose, staged before the rescan. The fixtures carry no tags at all, so
                // without this every check about tags below would be comparing empty to empty.
                const auto stageTitle = [&db, victimId](const std::string &title)
                {
                    const auto row = db.getTrackById(victimId);
                    if (!row.has_value())
                    {
                        return false;
                    }

                    auto staged = row.value();
                    staged.title = title;
                    return db.updateScannedTrackData(staged, ScannedFields::Tags).isOk();
                };

                report.check(stageTitle("SelfTest Title Before Rescan"), "a title could be staged onto the track");

                report.check(runScan({rootFolderId}, false, report, "forced rescan", true), "a forced rescan reports success");

                const auto rescanRows = trackRowsUnder(db, rootFolderId);
                report.check(static_cast<int>(rescanRows.size()) == baselineCount,
                    std::format("a forced rescan inserted nothing - still {} rows (found {})", baselineCount, rescanRows.size()));
                report.check(idsOf(tracksUnder(db, rootFolderId)) == baselineIds, "and every track kept its id through the forced rescan");

                const auto after = db.getTrackById(victimId);
                report.check(after.has_value(), "the rescanned track can still be read back");
                if (after.has_value())
                {
                    report.check(after->bpm.has_value() && after->bpm.value() == bpmBefore,
                        "a forced rescan leaves the BPM alone - the file cannot answer for it");
                    report.check(after->date_added == dateAddedBefore,
                        "and leaves date_added alone - that is the library's history, not the file's");
                    report.check(after->duration > Duration_t{0}, "while the columns a scan does own are filled in");
                    report.check(!after->is_missing, "and the track is not missing");

                    // The other half of the rule. This file reads perfectly well and genuinely has no
                    // tags, so its empty tag is an answer and the staged title has to go. Without this,
                    // "never write an empty tag" would be indistinguishable from the correct rule, and
                    // clearing a title in a tag editor would stop working.
                    report.check(after->title.empty(),
                        std::format("a readable file with no tags clears the title - an empty tag is an answer (title is now '{}')", after->title));
                }

                // A file that cannot be read is not a file that says everything is blank.
                //
                // Id3TagScanner returns false for a file it cannot open, having filled in nothing - so
                // the TrackInfo carries a zero duration, an empty title and no audio properties. Writing
                // those over an existing row erases what the library knew because one read failed. The
                // file is truncated rather than deleted so that the scan still finds it: this is the
                // unreadable case, not the missing case, and the two take different paths.
                const auto durationBefore = after.has_value() ? after->duration : Duration_t{0};
                const auto victimPath = albumPath / (after.has_value() ? after->filename : std::string{});
                report.check(durationBefore > Duration_t{0}, "the track about to be truncated has a duration to lose");

                // And a title to lose as well. TagLib returns a non-null, empty tag object for a
                // malformed file exactly as it does for a real file with no tags, so without a
                // non-empty title staged here the erasure would look identical to a correct no-op.
                const std::string titleBefore{"SelfTest Title Before Truncation"};
                report.check(stageTitle(titleBefore), "a title could be staged before the file is truncated");

                {
                    std::ofstream truncate{victimPath, std::ios::binary | std::ios::trunc};
                    report.check(truncate.good(), std::format("{} could be truncated to nothing", pathToString(victimPath)));
                }

                report.check(runScan({rootFolderId}, false, report, "forced rescan over an unreadable file", true),
                    "a forced rescan over an unreadable file reports success");

                const auto afterTruncation = db.getTrackById(victimId);
                report.check(afterTruncation.has_value(), "the unreadable track still has its row");
                if (afterTruncation.has_value())
                {
                    report.check(afterTruncation->duration == durationBefore, "an unreadable file does not blank the duration the library already had");
                    report.check(afterTruncation->bpm.has_value() && afterTruncation->bpm.value() == bpmBefore, "nor the BPM");
                    report.check(afterTruncation->title == titleBefore,
                        std::format("nor the title - an empty tag object from a file that would not decode is not an answer (title is now '{}')",
                            afterTruncation->title));
                    report.check(afterTruncation->filesize_bytes == 0, "while the size the filesystem reports is written, because that much was read");
                }
            }

            // --- 8a. A save whose tags cannot be written fails as a whole (#171). ---
            //
            // saveTrackInfo replaces a track's tags by deleting them and inserting the new list, and ignored a failed
            // insert: it committed the row without its tags and reported success. A trigger refuses one tag - the second
            // of two, so a tag insert has already gone through when it fails. The whole save must roll back: row
            // fields, the delete, the first insert, and for a new track the row itself and the id it would have had.
            {
                const auto ids = idsOf(tracksUnder(db, rootFolderId));
                auto &tags = db.getTagManager();
                const auto kept = tags.getOrCreateTagId("SelfTest Kept Tag");
                const auto refused = tags.getOrCreateTagId("SelfTest Refused Tag");
                auto track = ids.empty() ? std::optional<TrackInfo>{} : db.getTrackById(ids.begin()->second);
                bool tagged = false;
                if (track && kept && refused)
                {
                    track->tag_ids = {*kept};
                    tagged = db.saveTrackInfo(*track).isOk();
                }
                const auto tagsBefore = track ? db.getTrackTags(track->trackId) : std::vector<TagId>{};
                report.check(tagged && tagsBefore == std::vector<TagId>{*kept}, "#171: a track was given one tag");
                if (tagged && tagsBefore == std::vector<TagId>{*kept})
                {
                    SqliteDatabase side;
                    const bool armed = side.open(pathToString(theTrackLibrary.getDatabaseFilePath())) &&
                                       side.execute(std::format("CREATE TRIGGER selftest_refuse_tag BEFORE INSERT ON TrackTags WHEN NEW.tag_id = {} "
                                                                "BEGIN SELECT RAISE(ABORT, 'selftest refuses the tag'); END;",
                                           *refused));
                    report.check(armed, "#171: inserting one particular tag could be made to fail");

                    // An existing track: a changed title and the tag list [kept, refused].
                    const auto titleBefore = track->title;
                    auto changed = *track;
                    changed.title = "SelfTest #171 title that must not be saved";
                    changed.tag_ids = {*kept, *refused};
                    const auto updated = db.saveTrackInfo(changed);
                    const auto afterUpdate = db.getTrackById(track->trackId);
                    report.check(armed && !updated.isOk() && updated.errorMessage.find("selftest refuses the tag") != std::string::npos,
                        std::format("#171: a save whose tags cannot be written fails, and says why ('{}')", updated.errorMessage));
                    report.check(afterUpdate && afterUpdate->title == titleBefore && db.getTrackTags(track->trackId) == tagsBefore,
                        std::format("#171: and the track keeps its title and the tag it had ('{}', {} tag(s))",
                            afterUpdate ? afterUpdate->title : std::string{"(gone)"},
                            db.getTrackTags(track->trackId).size()));

                    // A new track: the failed save leaves no row and no id, and the same object can be saved again.
                    auto fresh = *track;
                    fresh.trackId = -1;
                    fresh.filename = "selftest-171-new-track.wav";
                    fresh.tag_ids = {*kept, *refused};
                    const auto inserted = db.saveTrackInfo(fresh);
                    const auto rowsNamed = [&side]()
                    {
                        SqliteStatement count{side, "SELECT COUNT(*) FROM Tracks WHERE filename = 'selftest-171-new-track.wav';"};
                        return (count.isValid() && count.getNextResult()) ? count.getInt64(0) : int64_t{-1};
                    };
                    const auto rowsAfterFailure = rowsNamed();
                    report.check(!inserted.isOk() && fresh.trackId == -1 && rowsAfterFailure == 0,
                        std::format("#171: a new track whose tags cannot be written leaves no row and keeps no id (id {}, {} row(s))",
                            fresh.trackId,
                            rowsAfterFailure));

                    std::ignore = side.execute("DROP TRIGGER IF EXISTS selftest_refuse_tag;");
                    const auto retried = db.saveTrackInfo(fresh);
                    const auto retriedTags = fresh.trackId > 0 ? db.getTrackTags(fresh.trackId) : std::vector<TagId>{};
                    report.check(retried.isOk() && fresh.trackId > 0 && rowsNamed() == 1 && retriedTags.size() == 2,
                        std::format("#171: and the same object saves once the tags can be written (id {}, {} tag(s))", fresh.trackId, retriedTags.size()));
                    // #125: deleting a track from the library takes its working-set and mix rows with it, through the
                    // foreign keys' ON DELETE CASCADE, and the mix's stored summary follows. The new track is put in a
                    // working set and in a mix with one other track, then deleted.
                    if (fresh.trackId > 0)
                    {
                        WorkingSetInfo holding{};
                        const bool inSet =
                            theTrackLibrary.getWorkingSetManager().createWorkingSetFromTrackInfos({fresh}, "SelfTest #125 set", holding) && holding.id > 0;
                        MixInfo mix{};
                        mix.name = "SelfTest #125 mix";
                        std::vector<MixTrack> mixTracks(2);
                        mixTracks[0].trackId = track->trackId;
                        mixTracks[0].orderInMix = 0;
                        mixTracks[1].trackId = fresh.trackId;
                        mixTracks[1].orderInMix = 1;
                        const bool inMix = theTrackLibrary.getMixManager().createOrUpdateMix(mix, mixTracks) && mix.mixId > 0;
                        const auto rowsFor = [&side](std::string_view table, TrackId trackId)
                        {
                            SqliteStatement count{side, std::format("SELECT COUNT(*) FROM {} WHERE track_id = {};", table, trackId)};
                            return (count.isValid() && count.getNextResult()) ? count.getInt64(0) : int64_t{-1};
                        };
                        const bool staged = inSet && inMix && rowsFor("WorkingSetTracks", fresh.trackId) == 1 && rowsFor("MixTracks", fresh.trackId) == 1;

                        const auto deleted = db.deleteTracksFromLibrary({fresh.trackId});
                        const auto setRows = rowsFor("WorkingSetTracks", fresh.trackId);
                        const auto mixRows = rowsFor("MixTracks", fresh.trackId);
                        const auto mixAfter = theTrackLibrary.getMixManager().getMix(mix.mixId);
                        report.check(staged && deleted.isOk() && rowsNamed() == 0 && setRows == 0 && mixRows == 0 && mixAfter.numberOfTracks == 1,
                            std::format("#125: deleting a track removes its working-set and mix rows and the mix counts what is left "
                                        "(staged={}, deleted={}, track rows={}, set rows={}, mix rows={}, mix tracks={})",
                                staged,
                                deleted.isOk(),
                                rowsNamed(),
                                setRows,
                                mixRows,
                                mixAfter.numberOfTracks));
                        theTrackLibrary.getMixManager().removeMix(mix.mixId);
                        theTrackLibrary.getWorkingSetManager().removeWorkingSet(holding.id);
                    }
                }
            }

            // --- 8a1. Deleting tracks with their files removes the library rows first (#177). ---
            //
            // Three new tracks with a file each. While a trigger refuses the delete, nothing may be touched: rows and
            // files stay. Once it is allowed, the rows go, then the files - and a file that cannot be deleted (here a
            // non-empty directory standing where the file was, which remove() refuses on every platform) is counted,
            // not reported as deleted.
            {
                const auto ids = idsOf(tracksUnder(db, rootFolderId));
                const auto model = ids.empty() ? std::optional<TrackInfo>{} : db.getTrackById(ids.begin()->second);
                std::vector<TrackId> doomed;
                std::vector<std::filesystem::path> files;
                bool staged = model.has_value();
                for (int i = 0; staged && i < 3; ++i)
                {
                    auto track = *model;
                    track.trackId = -1;
                    track.filename = std::format("selftest-177-{}.wav", i);
                    track.tag_ids.clear();
                    staged = db.saveTrackInfo(track).isOk() && track.trackId > 0;
                    if (staged)
                    {
                        doomed.push_back(track.trackId);
                        files.push_back(db.reconstructFullPath(track));
                        std::ofstream out{files.back(), std::ios::binary | std::ios::trunc};
                        out << "selftest";
                        staged = out.good();
                    }
                }
                const auto filesPresent = [&files]
                {
                    return std::ranges::count_if(files,
                        [](const std::filesystem::path &file)
                        {
                            std::error_code ec;
                            return std::filesystem::exists(file, ec);
                        });
                };
                SqliteDatabase side;
                const auto rowsLeft = [&side]
                {
                    SqliteStatement count{side, "SELECT COUNT(*) FROM Tracks WHERE filename LIKE 'selftest-177-%';"};
                    return (count.isValid() && count.getNextResult()) ? count.getInt64(0) : int64_t{-1};
                };
                const bool armed = staged && side.open(pathToString(theTrackLibrary.getDatabaseFilePath())) &&
                                   side.execute("CREATE TRIGGER selftest_refuse_track_delete BEFORE DELETE ON Tracks WHEN OLD.filename LIKE "
                                                "'selftest-177-%' BEGIN SELECT RAISE(ABORT, 'selftest refuses the delete'); END;");
                report.check(armed && filesPresent() == 3 && rowsLeft() == 3, "#177: three tracks with files were added, and their deletion could be refused");
                if (armed)
                {
                    INavigationNode *library = new LibraryNode{nullptr, "", "Library", "Libraries"};
                    size_t notDeleted = 99;
                    const bool refused = !library->deleteTracksFromLibrary(doomed, true, notDeleted);
                    report.check(refused && notDeleted == 0 && filesPresent() == 3 && rowsLeft() == 3,
                        std::format("#177: when the library refuses the delete, no file is touched (failed: {}, files left: {} of 3, rows left: {}, not "
                                    "deleted: {})",
                            refused,
                            filesPresent(),
                            rowsLeft(),
                            notDeleted));

                    std::ignore = side.execute("DROP TRIGGER IF EXISTS selftest_refuse_track_delete;");
                    // The second file becomes a directory with something in it.
                    std::error_code ec;
                    std::filesystem::remove(files[1], ec);
                    std::filesystem::create_directory(files[1], ec);
                    {
                        std::ofstream inside{files[1] / "keeps-it-non-empty.txt", std::ios::trunc};
                        inside << "selftest";
                    }
                    // A fourth track whose file is a symbolic link to something that is not there, as a link into a
                    // volume that is offline would be. Its row goes; the link is not a file to delete and stays.
                    // Creating a link needs a privilege on Windows that not every account has.
                    auto linked = *model;
                    linked.trackId = -1;
                    linked.filename = "selftest-177-link.wav";
                    linked.tag_ids.clear();
                    std::filesystem::path link;
                    bool linkMade = false;
                    if (db.saveTrackInfo(linked).isOk() && linked.trackId > 0)
                    {
                        doomed.push_back(linked.trackId);
                        link = db.reconstructFullPath(linked);
                        files.push_back(link);
                        std::filesystem::create_symlink(link.parent_path() / "selftest-177-target-that-is-away.wav", link, ec);
                        linkMade = !ec;
                    }
                    const auto isLink = [&link]
                    {
                        std::error_code linkEc;
                        return std::filesystem::is_symlink(std::filesystem::symlink_status(link, linkEc));
                    };
                    const bool linkBefore = linkMade && isLink();

                    notDeleted = 99;
                    const bool deleted = library->deleteTracksFromLibrary(doomed, true, notDeleted);
                    if (linkMade)
                    {
                        report.check(linkBefore && deleted && rowsLeft() == 0 && isLink(),
                            std::format("#177: a track whose file is a link to a missing target loses its row and keeps the link (link before: {}, "
                                        "rows left: {}, link after: {})",
                                linkBefore,
                                rowsLeft(),
                                isLink()));
                    }
                    else
                    {
                        report.check(
                            true, std::format("#177: no symbolic link could be created here ({}), so the dangling-link case was not run", ec.message()));
                    }
                    const bool firstGone = !std::filesystem::exists(files[0], ec);
                    const bool secondStays = std::filesystem::exists(files[1], ec);
                    const bool thirdGone = !std::filesystem::exists(files[2], ec);
                    report.check(deleted && rowsLeft() == 0 && notDeleted == 1 && firstGone && secondStays && thirdGone,
                        std::format("#177: once it is allowed the rows go, then the files, and the one that cannot be deleted is counted (deleted: {}, "
                                    "rows left: {}, not deleted: {}, files gone: {}/{}, undeletable one still there: {})",
                            deleted,
                            rowsLeft(),
                            notDeleted,
                            firstGone,
                            thirdGone,
                            secondStays));
                    library->release(REFCOUNT_DEBUG_ARGS);
                    std::filesystem::remove_all(files[1], ec);
                }
                std::ignore = side.execute("DROP TRIGGER IF EXISTS selftest_refuse_track_delete;");
                std::ignore = side.execute("DELETE FROM Tracks WHERE filename LIKE 'selftest-177-%';");
                for (const auto &file : files)
                {
                    std::error_code ec;
                    std::filesystem::remove_all(file, ec);
                }
            }

            // --- 8a1b. A track whose folder cannot be resolved has no path, and its deletion touches no file (#181). ---
            //
            // The row's folder_id is pointed at a folder that does not exist, from a connection without foreign-key
            // enforcement. A file of the track's name stands in the working directory, which is moved to a scratch
            // folder for the purpose: a path made of the filename alone would name that file.
            {
                const auto ids = idsOf(tracksUnder(db, rootFolderId));
                const auto model = ids.empty() ? std::optional<TrackInfo>{} : db.getTrackById(ids.begin()->second);
                auto orphan = model.value_or(TrackInfo{});
                orphan.trackId = -1;
                orphan.filename = "selftest-181-orphan.wav";
                orphan.tag_ids.clear();
                const bool saved = model.has_value() && db.saveTrackInfo(orphan).isOk() && orphan.trackId > 0;

                SqliteDatabase side;
                const bool orphaned = saved && side.open(pathToString(theTrackLibrary.getDatabaseFilePath())) &&
                                      side.execute(std::format("UPDATE Tracks SET folder_id = 987654321 WHERE track_id = {};", orphan.trackId));
                const auto stored = orphaned ? db.getTrackById(orphan.trackId) : std::optional<TrackInfo>{};
                report.check(
                    stored.has_value() && stored->folderId == 987654321, "#181: a track was saved and its row pointed at a folder that does not exist");
                if (stored.has_value())
                {
                    report.check(db.reconstructFullPath(*stored).empty() && stored->reconstructFullPath().empty(),
                        std::format("#181: a track whose folder cannot be resolved has no path, by either route ('{}', '{}')",
                            pathToString(db.reconstructFullPath(*stored)),
                            pathToString(stored->reconstructFullPath())));

                    // The M3U export leaves such a track out instead of writing an entry with a blank line where
                    // the file belongs, and the track after it keeps its own metadata and path.
                    {
                        MixInfo mix{};
                        mix.name = "SelfTest #181 mix";
                        std::vector<MixTrack> mixTracks(2);
                        mixTracks[0].trackId = orphan.trackId;
                        mixTracks[0].orderInMix = 0;
                        mixTracks[1].trackId = model->trackId;
                        mixTracks[1].orderInMix = 1;
                        const bool inMix = theTrackLibrary.getMixManager().createOrUpdateMix(mix, mixTracks) && mix.mixId > 0;
                        const auto playlist = selfTestRoot / "export-181.m3u";
                        const bool exported = inMix && audio::ExportMixToM3U{}.exportMix(mix.mixId, playlist);
                        std::string text;
                        {
                            std::ifstream in{playlist, std::ios::binary};
                            text.assign(std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{});
                        }
                        const auto count = [&text](std::string_view needle)
                        {
                            size_t found = 0;
                            for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size()))
                            {
                                ++found;
                            }
                            return found;
                        };
                        const auto modelPath = model->reconstructFullPath();
                        const auto modelEntry = std::format("#EXTREM:{}\n{}\n\n", pathToString(modelPath.filename()), pathToString(modelPath));
                        report.check(exported && !modelPath.empty() && count("#EXTINF:") == 1 && count("#EXTREM:") == 1 && text.ends_with(modelEntry) &&
                                         count(orphan.filename) == 0,
                            std::format("#181: the M3U export leaves out a track without a path and writes the next one whole (exported: {}, "
                                        "#EXTINF lines: {}, #EXTREM lines: {}, ends with the resolvable track's entry: {}, names the orphan: {})",
                                exported,
                                count("#EXTINF:"),
                                count("#EXTREM:"),
                                text.ends_with(modelEntry),
                                count(orphan.filename)));
                        if (inMix)
                        {
                            theTrackLibrary.getMixManager().removeMix(mix.mixId);
                        }
                    }

                    // The deletion runs with file deletion on, so it only runs once the working directory is known
                    // to be the scratch folder and the bystander is known to stand in it. Nothing below returns or
                    // throws between the move and the restore; a failed restore is a failed check.
                    std::error_code ec;
                    const auto before = std::filesystem::current_path(ec);
                    const bool knewBefore = !ec;
                    // Absolute before the move: a relative self-test root would otherwise be resolved from inside the scratch folder.
                    const auto scratch = std::filesystem::absolute(selfTestRoot / "cwd-181", ec);
                    std::filesystem::create_directories(scratch, ec);
                    bool moved = false;
                    if (knewBefore)
                    {
                        std::filesystem::current_path(scratch, ec);
                        moved = !ec;
                    }
                    bool staged = false;
                    if (moved)
                    {
                        {
                            std::ofstream bystander{scratch / orphan.filename, std::ios::binary | std::ios::trunc};
                            bystander << "not the library's file";
                        }
                        const auto now = std::filesystem::current_path(ec);
                        staged = !ec && std::filesystem::equivalent(now, scratch, ec) && !ec && std::filesystem::exists(orphan.filename, ec);
                    }
                    bool deleted = false;
                    bool bystanderLeft = false;
                    size_t notDeleted = 99;
                    if (staged)
                    {
                        INavigationNode *library = new LibraryNode{nullptr, "", "Library", "Libraries"};
                        deleted = library->deleteTracksFromLibrary({orphan.trackId}, true, notDeleted);
                        library->release(REFCOUNT_DEBUG_ARGS);
                        bystanderLeft = std::filesystem::exists(scratch / orphan.filename, ec);
                    }
                    bool restored = true;
                    if (moved)
                    {
                        std::filesystem::current_path(before, ec);
                        restored = !ec;
                    }
                    report.check(restored, "#181: the working directory was put back after the deletion check");
                    report.check(staged && deleted && !db.getTrackById(orphan.trackId).has_value() && notDeleted == 1 && bystanderLeft,
                        std::format("#181: deleting it with its file removes the row, counts the file as not deleted and leaves the file of that name "
                                    "in the working directory alone (staged: {}, deleted: {}, not deleted: {}, file left: {})",
                            staged,
                            deleted,
                            notDeleted,
                            bystanderLeft));
                }
                if (orphaned)
                {
                    // Only does anything when the deletion check above did not run.
                    std::ignore = side.execute("DELETE FROM Tracks WHERE filename = 'selftest-181-orphan.wav';");
                }
            }

            // --- 8a2. Tags compare without case, as Tags.name does; text binds and reads back whole (#133). ---
            //
            // The tag cache was keyed by the exact name while the column is COLLATE NOCASE: asking for "rock" after "Rock"
            // missed the cache, found Rock's row, and then cached "rock" as that tag's name. And SqliteStatement read text
            // with strlen, which stops at a NUL the value contains.
            {
                auto &tags = db.getTagManager();
                const auto created = tags.getOrCreateTagId("SelfTest Case Tag");
                const auto otherCase = tags.getOrCreateTagId("selftest CASE tag");
                const auto lookedUp = tags.getOrCreateTagId("SELFTEST case TAG", false);
                const auto name = created ? tags.getTagNameById(*created) : std::nullopt;
                report.check(created && otherCase == created && lookedUp == created && name == "SelfTest Case Tag",
                    std::format("#133: a tag is found under any case and keeps the name it was stored with (ids {}, {}, {}; name '{}')",
                        created.value_or(-1),
                        otherCase.value_or(-1),
                        lookedUp.value_or(-1),
                        name.value_or("(none)")));

                SqliteDatabase memory;
                bool roundTrip = false;
                size_t readBack = 0;
                int64_t stored = -1;
                const bool memoryOpen = memory.open(":memory:");
                if (memoryOpen && memory.execute("CREATE TABLE T (x TEXT);"))
                {
                    const std::string_view withNul{"before\0after", 12};
                    {
                        SqliteStatement insert{memory, "INSERT INTO T (x) VALUES (?);"};
                        roundTrip = insert.addParam(withNul) && insert.execute();
                    }
                    SqliteStatement select{memory, "SELECT x, length(CAST(x AS BLOB)) FROM T;"};
                    if (roundTrip && select.getNextResult())
                    {
                        const auto text = select.getText(0);
                        readBack = text.size();
                        stored = select.getInt64(1);
                        roundTrip = text == withNul;
                    }
                }
                report.check(roundTrip && stored == 12,
                    std::format("#133: text with a NUL in it is bound and read back whole ({} bytes stored, {} read)", stored, readBack));

                // An empty view binds the empty string, not NULL: a default-constructed string_view has no data pointer.
                bool emptyBound = false;
                std::string emptyType;
                if (memoryOpen && memory.execute("CREATE TABLE E (x TEXT NOT NULL);"))
                {
                    {
                        SqliteStatement insert{memory, "INSERT INTO E (x) VALUES (?);"};
                        emptyBound = insert.addParam(std::string_view{}) && insert.execute();
                    }
                    SqliteStatement select{memory, "SELECT typeof(x), length(x) FROM E;"};
                    if (emptyBound && select.getNextResult())
                    {
                        emptyType = select.getText(0);
                        emptyBound = select.getInt64(1) == 0;
                    }
                }
                report.check(emptyBound && emptyType == "text",
                    std::format("#133: an empty string_view binds as empty text, accepted by a NOT NULL column (type '{}')", emptyType));

                // The tag cache on its own connection, with the library's Tags definition.
                const auto freshTagDatabase = [](SqliteDatabase &tagDb) -> bool
                {
                    return tagDb.open(":memory:") && tagDb.execute("CREATE TABLE Tags (tag_id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE);");
                };

                // A table without tags is read once, not on every lookup.
                {
                    SqliteDatabase tagDb;
                    const bool opened = freshTagDatabase(tagDb);
                    SqliteTagManager manager{tagDb};
                    // Only on an open connection: the trace helper hands the raw handle to sqlite3_trace_v2.
                    int statements = -1;
                    if (opened)
                    {
                        statements = SqliteDatabaseTestAccess::statementsRunBy(tagDb,
                            [&manager]()
                            {
                                std::ignore = manager.getOrCreateTagId("first", false);
                                std::ignore = manager.getOrCreateTagId("second", false);
                                std::ignore = manager.getTagNameById(1);
                            });
                    }
                    report.check(
                        opened && statements == 1, std::format("#133: an empty tag table is read once for three lookups ({} statement(s))", statements));
                }

                // A read that fails leaves the cache unbuilt, so a later lookup reads again and finds the tag.
                {
                    SqliteDatabase tagDb;
                    const bool opened = freshTagDatabase(tagDb);
                    SqliteTagManager manager{tagDb};
                    const bool movedAway = opened && tagDb.execute("ALTER TABLE Tags RENAME TO TagsAside;");
                    const auto duringFailure = movedAway ? manager.getOrCreateTagId("Rock", false) : std::nullopt;
                    const bool restored = movedAway && tagDb.execute("ALTER TABLE TagsAside RENAME TO Tags;") &&
                                          tagDb.execute("INSERT INTO Tags (tag_id, name) VALUES (7, 'Rock');");
                    const auto afterwards = restored ? manager.getOrCreateTagId("rock", false) : std::nullopt;
                    report.check(restored && !duringFailure && afterwards == TagId{7},
                        std::format("#133: a failed read of the tags is tried again, and then finds them (found {})", afterwards.value_or(-1)));
                }

                // Names with a NUL in them are equal exactly as NOCASE says: the text before the NUL without case, and
                // the same total length.
                {
                    SqliteDatabase tagDb;
                    bool stored = freshTagDatabase(tagDb);
                    if (stored)
                    {
                        SqliteStatement insert{tagDb, "INSERT INTO Tags (tag_id, name) VALUES (9, ?);"};
                        stored = insert.addParam(std::string_view{"Rock\0A", 6}) && insert.execute();
                    }
                    SqliteTagManager manager{tagDb};
                    const auto sameToSqlite = stored ? manager.getOrCreateTagId(std::string{"rock\0b", 6}, false) : std::nullopt;
                    const auto longer = stored ? manager.getOrCreateTagId(std::string{"rock\0bc", 7}, false) : std::nullopt;
                    report.check(stored && sameToSqlite == TagId{9} && !longer,
                        std::format("#133: a name with a NUL matches as SQLite's NOCASE matches it (same length: {}, longer: {})",
                            sameToSqlite.value_or(-1),
                            longer.value_or(-1)));
                }

                // #179: a tag whose creation does not commit is neither returned nor cached. A trigger makes every new
                // tag insert a row that breaks a deferred foreign key, so the INSERT succeeds and the COMMIT fails.
                {
                    SqliteDatabase tagDb;
                    const bool armed = freshTagDatabase(tagDb) && tagDb.execute("PRAGMA foreign_keys = ON;") &&
                                       tagDb.execute("CREATE TABLE Anchor (id INTEGER PRIMARY KEY);") &&
                                       tagDb.execute("CREATE TABLE Dangling (anchor_id INTEGER REFERENCES Anchor(id) DEFERRABLE INITIALLY DEFERRED);") &&
                                       tagDb.execute("CREATE TRIGGER selftest_doom_tags AFTER INSERT ON Tags BEGIN INSERT INTO Dangling VALUES (42); END;");
                    SqliteTagManager manager{tagDb};
                    const auto created = armed ? manager.getOrCreateTagId("SelfTest Doomed Tag") : std::optional<TagId>{1};
                    const auto cachedAfter = armed ? manager.getOrCreateTagId("SelfTest Doomed Tag", false) : std::optional<TagId>{1};
                    int64_t rows = -1;
                    if (armed)
                    {
                        SqliteStatement count{tagDb, "SELECT COUNT(*) FROM Tags;"};
                        rows = count.getNextResult() ? count.getInt64(0) : -1;
                    }
                    report.check(armed && !created && !cachedAfter && rows == 0,
                        std::format("#179: a tag whose commit fails is not returned or cached, and leaves no row (returned {}, cached {}, rows {})",
                            created.value_or(-1),
                            cachedAfter.value_or(-1),
                            rows));
                }

                // The library's tag cache does not outlive its connection: a cache built on a database without tags must
                // not answer for the next database the same object opens. The lookup on the first one builds the cache
                // (getAllTags would not: it reads the table directly until the cache is built).
                {
                    const auto tagless = selfTestRoot / "tags-reopen-without.db";
                    const auto tagged = selfTestRoot / "tags-reopen-with.db";
                    std::error_code removeError;
                    std::filesystem::remove(tagless, removeError);
                    std::filesystem::remove(tagged, removeError);
                    bool prepared = false;
                    {
                        SqliteTrackDatabase seed;
                        prepared = seed.connect(tagged).isOk() && seed.getTagManager().getOrCreateTagId("SelfTest Reopen Tag").has_value();
                    }
                    SqliteTrackDatabase library;
                    const bool first = library.connect(tagless).isOk() && !library.getTagManager().getOrCreateTagId("selftest reopen tag", false).has_value();
                    library.close();
                    const bool second = library.connect(tagged).isOk();
                    const auto found = second ? library.getTagManager().getOrCreateTagId("selftest reopen tag", false) : std::nullopt;
                    report.check(prepared && first && second && found.has_value(),
                        std::format("#133: after reconnecting to another database, its tags are found (prepared={}, first empty={}, found={})",
                            prepared,
                            first,
                            found.has_value()));
                }
            }

            // --- 8b. A BPM result keeps the energy analysis a track already has (#93). ---
            //
            // updateTrackBpm set intro_end and outro_start to NULL on every track it wrote, to clear
            // values the BPM analyzer stored before energy analysis existed. But energy analysis stores
            // those two columns with its JSON, and EnergyAnalyzer::hasValidCachedData needs all three,
            // so analysing BPM after energy threw the energy result away and the next smart automix
            // decoded the whole file again. Legacy values never came with energy JSON, so they are
            // still cleared; values that did are kept.
            {
                const auto ids = idsOf(tracksUnder(db, rootFolderId));
                report.check(ids.size() >= 2, std::format("two tracks to stage analysis on ({} available)", ids.size()));
                if (ids.size() >= 2)
                {
                    const auto analysedId = ids.begin()->second;
                    const auto legacyId = std::next(ids.begin())->second;
                    const std::string energyJson{R"({"probe":"energy analysis result"})"};

                    report.check(db.updateTrackEnergyData(analysedId, Duration_t{12000}, Duration_t{180000}, energyJson).isOk(),
                        "energy analysis could be staged onto one track");
                    report.check(db.updateTrackEnergyData(legacyId, Duration_t{3000}, Duration_t{4000}, std::string{}).isOk(),
                        "and legacy intro/outro values, without energy JSON, onto another");

                    report.check(db.updateTrackBpm(std::vector<std::pair<TrackId, AudioMetadata>>{{analysedId, AudioMetadata{124.0f}}, {legacyId, AudioMetadata{98.0f}}})
                                     .isOk(),
                        "a BPM result could be written for both");

                    const auto analysed = db.getTrackById(analysedId);
                    report.check(analysed.has_value() && analysed->bpm.has_value() && analysed->bpm.value() > 0, "the analysed track has its BPM");
                    report.check(analysed.has_value() && analysed->intro_end == Duration_t{12000} && analysed->outro_start == Duration_t{180000},
                        std::format("and still has the intro and outro energy analysis found (intro {} ms)",
                            analysed.has_value() && analysed->intro_end.has_value() ? analysed->intro_end->count() : -1));
                    report.check(analysed.has_value() && analysed->beat_locations_json == energyJson, "and the energy JSON");

                    const auto legacy = db.getTrackById(legacyId);
                    report.check(legacy.has_value() && legacy->bpm.has_value() && legacy->bpm.value() > 0, "the legacy track has its BPM");
                    report.check(legacy.has_value() && !legacy->intro_end.has_value() && !legacy->outro_start.has_value(),
                        "and its legacy intro and outro are cleared, as before");
                }
            }

            // --- 9. A file that moved keeps its track id, and the mixes that use it. ---
            //
            // Moving a file used to be an insert and a flagging: a new row for the file in its new
            // folder, the old row marked missing. Every mix, working set and album entry stayed pointing
            // at the row that was now missing, so reorganising a folder outside the app broke every mix
            // that used anything in it - with the files sitting right there on disk.
            //
            // The decision cannot be made during the walk, because "the old file is gone" is not known
            // until every folder has been visited. What that buys is the second half of this section: a
            // file that was copied rather than moved must not take the original's identity.
            {
                const auto movedRoot = workRoot / "moved";
                const auto copyRoot = workRoot / "copied";
                if (makeDirectory(movedRoot) && makeDirectory(copyRoot))
                {
                    // Again its own baseline, and its own choice of victim: which of the fixture files
                    // still has a row depends on what the sections above deleted, so the file to move is
                    // picked from what is actually in the library now.
                    const auto beforeMove = tracksUnder(db, rootFolderId);
                    const auto baselineCount = static_cast<int>(trackRowsUnder(db, rootFolderId).size());
                    const auto baselineIds = idsOf(beforeMove);

                    // What the mix lists now, not what it was built with - section 7's cascade took a
                    // row out of it, and the point here is that the move takes none.
                    const auto mixTracksBeforeMove = theTrackLibrary.getMixManager().getMixTracks(mixInfo.mixId);
                    const auto mixBeforeMove = mixTracksBeforeMove.size();

                    // A track the mix actually uses, or the mix check below would hold however badly the
                    // move went. Not just any surviving row: the settling scan above re-inserted the file
                    // section 7 deleted, and that new row is in no mix at all.
                    std::string movedName;
                    TrackId movedTrackId{-1};
                    FolderId albumFolderId{-1};
                    for (const auto &entry : beforeMove)
                    {
                        const auto inTheMix = std::any_of(mixTracksBeforeMove.begin(),
                            mixTracksBeforeMove.end(),
                            [&entry](const MixTrack &mixTrack)
                            {
                                return mixTrack.trackId == entry.second.trackId;
                            });
                        if (inTheMix && entry.second.folderId == db.getFolderDatabase().findOrCreateFolderByPath(albumPath))
                        {
                            movedName = entry.second.filename;
                            movedTrackId = entry.second.trackId;
                            albumFolderId = entry.second.folderId;
                            break;
                        }
                    }
                    const auto movedTo = movedRoot / movedName;

                    report.check(movedTrackId > 0, std::format("the track about to be moved ('{}') is in the library and in the mix", movedName));

                    std::error_code moveEc;
                    if (movedTrackId > 0)
                    {
                        std::filesystem::rename(albumPath / movedName, movedTo, moveEc);
                        report.check(!moveEc, std::format("the file could be moved into {}", pathToString(movedRoot)));
                    }

                    if (!moveEc && movedTrackId > 0)
                    {
                        report.check(runScan({rootFolderId}, false, report, "after a file moved"), "the scan after the move reports success");

                        // Rows for the count, because a duplicate insert would put the same filename in
                        // a second folder - which is precisely what a map keyed by filename hides. The
                        // keyed view is still what the id comparison needs.
                        const auto moveRows = trackRowsUnder(db, rootFolderId);
                        report.check(static_cast<int>(moveRows.size()) == baselineCount,
                            std::format("no duplicate row was inserted for the moved file - still {} (found {})", baselineCount, moveRows.size()));
                        report.check(countMissing(moveRows) == 0, "and nothing is flagged missing, because nothing is");
                        report.check(idsOf(tracksUnder(db, rootFolderId)) == baselineIds, "every track id survived the move, the moved one included");

                        // The mix is the reason any of this matters. Matching ids are not enough on
                        // their own: MixTracks cascades on track deletion, so a delete-and-reinsert
                        // would leave the mix short while the id set still looked plausible.
                        const auto mixAfterMove = theTrackLibrary.getMixManager().getMixTracks(mixInfo.mixId).size();
                        report.check(mixAfterMove == mixBeforeMove,
                            std::format("the mix still lists the same {} tracks after the move (lists {})", mixBeforeMove, mixAfterMove));

                        const auto moved = db.getTrackById(movedTrackId);
                        report.check(moved.has_value() && moved->folderId != albumFolderId,
                            "the moved track's row now names the folder the file is actually in");
                    }

                    // A copy is not a move. Same name, same size, but the original never went anywhere,
                    // so the match must be refused and a new row inserted. Getting this wrong hands the
                    // original's mix references to the copy and leaves the original looking new.
                    std::error_code copyEc;
                    if (!moveEc && movedTrackId > 0)
                    {
                        std::filesystem::copy_file(movedTo, copyRoot / movedName, copyEc);
                        report.check(!copyEc, "a second file with the same name and size could be made");
                    }

                    if (!copyEc && !moveEc && movedTrackId > 0)
                    {
                        report.check(runScan({rootFolderId}, false, report, "after a file was copied"), "the scan after the copy reports success");

                        // Unkeyed, because the copy and the original share a filename and a keyed map
                        // would show one entry whether the insert happened or not.
                        const auto afterCopy = trackRowsUnder(db, rootFolderId);
                        report.check(static_cast<int>(afterCopy.size()) == baselineCount + 1,
                            std::format("the copy was inserted as its own track ({} rows, expected {})", afterCopy.size(), baselineCount + 1));

                        const auto stillThere = db.getTrackById(movedTrackId);
                        report.check(stillThere.has_value() && stillThere->folderId == db.getFolderDatabase().findOrCreateFolderByPath(movedRoot),
                            "and the original kept its own row rather than being re-identified as the copy");
                        report.check(countMissing(afterCopy) == 0, "with nothing flagged missing on either side of it");
                    }
                }
            }

            // --- 10. Two shapes that look like a move and are not. ---
            //
            // The rule is one file, one row, and that row's file is gone. Each half below breaks one of
            // those and must be refused: guessing here attaches a track's history and every mix that
            // uses it to an arbitrary file, and nothing afterwards says it happened.
            {
                const auto ambiguousRoot = workRoot / "ambiguous";
                const auto twinRootA = ambiguousRoot / "a";
                const auto twinRootB = ambiguousRoot / "b";
                const auto copyRoot = workRoot / "copied"; // section 9's, named again rather than shared

                if (makeDirectory(twinRootA) && makeDirectory(twinRootB))
                {
                    // (a) A row that vanished, and another row of the same name and size that did not.
                    //
                    // Section 9 left two rows sharing a name and size: the moved file and the copy. Move
                    // the copy on, and its old row is gone while the other is still on disk - so the
                    // name and size identify nothing, and the fact that one of them vanished does not
                    // make the survivor's twin this file.
                    const auto rowsBefore = static_cast<int>(trackRowsUnder(db, rootFolderId).size());
                    const auto copyFolderId = db.getFolderDatabase().findOrCreateFolderByPath(copyRoot);

                    TrackId copyTrackId{-1};
                    std::string twinName;
                    for (const auto &track : trackRowsUnder(db, rootFolderId))
                    {
                        if (track.folderId == copyFolderId)
                        {
                            copyTrackId = track.trackId;
                            twinName = track.filename;
                        }
                    }
                    report.check(copyTrackId > 0, "section 9's copy has a row of its own to move");

                    std::error_code twinEc;
                    if (copyTrackId > 0)
                    {
                        std::filesystem::rename(copyRoot / twinName, twinRootA / twinName, twinEc);
                        report.check(!twinEc, "the copy could be moved on again");
                    }

                    if (copyTrackId > 0 && !twinEc)
                    {
                        report.check(runScan({rootFolderId}, false, report, "a vanished row with a live twin"),
                            "the scan reports success with an ambiguous match on offer");

                        const auto rowsAfter = trackRowsUnder(db, rootFolderId);
                        report.check(static_cast<int>(rowsAfter.size()) == rowsBefore + 1,
                            std::format("the file was inserted as a new track rather than matched ({} rows, expected {})",
                                rowsAfter.size(),
                                rowsBefore + 1));

                        const auto orphan = db.getTrackById(copyTrackId);
                        report.check(orphan.has_value() && orphan->is_missing,
                            "and the row whose file went away is flagged missing, not quietly handed to the new file");
                        report.check(orphan.has_value() && orphan->folderId == copyFolderId,
                            "the flagged row still names the folder it was in");
                    }

                    // (b) One vanished row, two new files that both match it.
                    //
                    // Whichever the directory walk returned first would otherwise take the identity,
                    // which is an accident rather than a decision.
                    const auto rowsBeforeTwins = static_cast<int>(trackRowsUnder(db, rootFolderId).size());
                    const auto albumFolderId = db.getFolderDatabase().findOrCreateFolderByPath(albumPath);

                    TrackId twinSourceId{-1};
                    std::string twinSourceName;
                    for (const auto &track : trackRowsUnder(db, rootFolderId))
                    {
                        if (track.folderId == albumFolderId && !track.is_missing && track.filesize_bytes > 0)
                        {
                            twinSourceId = track.trackId;
                            twinSourceName = track.filename;
                        }
                    }
                    report.check(twinSourceId > 0, "a readable track is still in the album folder to make twins of");

                    if (twinSourceId > 0)
                    {
                        std::error_code copyEcA;
                        std::error_code copyEcB;
                        std::error_code removeEc;
                        std::filesystem::copy_file(albumPath / twinSourceName, twinRootA / twinSourceName, copyEcA);
                        std::filesystem::copy_file(albumPath / twinSourceName, twinRootB / twinSourceName, copyEcB);
                        std::filesystem::remove(albumPath / twinSourceName, removeEc);
                        report.check(!copyEcA && !copyEcB && !removeEc, "one file could be turned into two identical files elsewhere");

                        if (!copyEcA && !copyEcB && !removeEc)
                        {
                            report.check(runScan({rootFolderId}, false, report, "two new files matching one vanished row"),
                                "the scan reports success with two files competing for one row");

                            const auto rowsAfterTwins = trackRowsUnder(db, rootFolderId);
                            report.check(static_cast<int>(rowsAfterTwins.size()) == rowsBeforeTwins + 2,
                                std::format("both files were inserted as new tracks ({} rows, expected {})",
                                    rowsAfterTwins.size(),
                                    rowsBeforeTwins + 2));

                            const auto contested = db.getTrackById(twinSourceId);
                            report.check(contested.has_value() && contested->is_missing,
                                "and the row they were competing for is flagged missing rather than given to one of them");
                            report.check(contested.has_value() && contested->folderId == albumFolderId,
                                "it did not follow either file out of the album folder");
                        }
                    }
                }
            }

            // --- 11. The write mask, one field group at a time. ---
            //
            // A read can half succeed: TagLib hands back a tag object for plenty of files whose audio
            // properties it cannot work out, and the reverse happens too. A single "did the read work"
            // answer forces a choice between throwing away tags that were read and writing a zero
            // duration over a real one, and the second is what a coarse flag would have done.
            //
            // Tested here rather than through a crafted file, because a file that gives up its tags and
            // defeats the property reader is not something a test can reliably construct - while the
            // write mask is exactly where the damage would be done.
            {
                const auto subject = trackRowsUnder(db, rootFolderId);
                report.check(!subject.empty(), "there is a track to write masked updates over");

                if (!subject.empty())
                {
                    const auto original = subject.front();

                    // Everything a scan establishes, deliberately different from what is stored, so
                    // either half writing when it should not is visible.
                    TrackInfo scanned{};
                    scanned.trackId = original.trackId;
                    scanned.folderId = original.folderId;
                    scanned.filename = original.filename;
                    scanned.filesize_bytes = original.filesize_bytes;
                    scanned.last_scanned = std::chrono::system_clock::now();
                    scanned.title = "SelfTest Masked Title";
                    scanned.artist_name = "SelfTest Masked Artist";
                    scanned.duration = Duration_t{1234};
                    scanned.samplerate = 12345;

                    report.check(original.duration != scanned.duration && original.title != scanned.title,
                        "the stored row and the scanned one disagree about both halves, so either can be told apart");

                    // (a) Tags only: the titles move, the audio properties do not.
                    report.check(db.updateScannedTrackData(scanned, ScannedFields::Tags).isOk(), "a tags-only update is accepted");

                    const auto afterTags = db.getTrackById(original.trackId);
                    report.check(afterTags.has_value() && afterTags->title == scanned.title, "a tags-only update writes the title");
                    report.check(afterTags.has_value() && afterTags->duration == original.duration,
                        "and leaves the duration alone - the property read is what failed, and it says nothing");
                    report.check(afterTags.has_value() && afterTags->samplerate == original.samplerate, "nor does it touch the samplerate");

                    // (b) Audio properties only: the reverse.
                    TrackInfo propertiesOnly{scanned};
                    propertiesOnly.title.clear();
                    propertiesOnly.artist_name.clear();
                    report.check(db.updateScannedTrackData(propertiesOnly, ScannedFields::AudioProperties).isOk(),
                        "an audio-properties-only update is accepted");

                    const auto afterProperties = db.getTrackById(original.trackId);
                    report.check(afterProperties.has_value() && afterProperties->duration == scanned.duration,
                        "an audio-properties-only update writes the duration");
                    report.check(afterProperties.has_value() && afterProperties->samplerate == scanned.samplerate, "and the samplerate");
                    report.check(afterProperties.has_value() && afterProperties->title == scanned.title,
                        "and leaves the title that was read earlier alone, rather than blanking it");

                    // (c) Nothing at all still moves the row to where the file is.
                    TrackInfo locationOnly{propertiesOnly};
                    locationOnly.duration = Duration_t{0};
                    locationOnly.samplerate = 0;
                    locationOnly.filesize_bytes = original.filesize_bytes + 1;
                    report.check(db.updateScannedTrackData(locationOnly, ScannedFields::None).isOk(), "an update establishing nothing is still accepted");

                    const auto afterNothing = db.getTrackById(original.trackId);
                    report.check(afterNothing.has_value() && afterNothing->filesize_bytes == original.filesize_bytes + 1,
                        "it writes what the filesystem said, because that much was never in doubt");
                    report.check(afterNothing.has_value() && afterNothing->duration == scanned.duration && afterNothing->title == scanned.title,
                        "and writes none of the metadata it did not read");
                }
            }

            // --- 11b. A scan leaves the folder counts telling the truth. ---
            //
            // trackCount is an aggregate over a folder's descendants, worked out once while the cache is
            // built. The scan writes tracks straight past that cache, and a folder it discovers is added
            // surgically with the -1 that FolderInfo starts life with, so after a scan the cache no
            // longer agrees with the database about what is where.
            //
            // Nothing inside the library corrected that. The one thing that did was the library roots
            // dialog, which invalidated the cache itself after calling scanLibrary - so the tree a user
            // sees was right, and every other caller got stale counts. That is the defect this covers:
            // an invariant of the scan enforced by one of its callers rather than by the scan. It is
            // checked here, at the API, because that is the level it was missing from.
            //
            // Read without invalidating anything first, because that is the state a user is in when they
            // look at the tree after a scan. A check that invalidated first would pass against the defect.
            {
                const auto countedRoot = workRoot / "counted";
                const auto countedDeep = countedRoot / "deep";

                std::error_code countEc;
                const bool built = makeDirectory(countedRoot) && makeDirectory(countedDeep) &&
                                   writeSilentWav(countedDeep / "counted.wav", static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000));
                report.check(built, "a nested folder with one file could be added to the library on disk");

                if (built)
                {
                    const auto rootCountBefore = db.getFolderDatabase().getFolderById(rootFolderId);
                    report.check(rootCountBefore.has_value(), "the root folder's count could be read before the scan");

                    report.check(runScan({rootFolderId}, false, report, "a new nested folder appears"), "the scan that discovers it reports success");

                    // After the scan and before anything else touches the cache.
                    const auto deepId = db.getFolderDatabase().findOrCreateFolderByPath(countedDeep);
                    const auto countedId = db.getFolderDatabase().findOrCreateFolderByPath(countedRoot);
                    report.check(deepId > 0 && countedId > 0, "the scan created rows for both new folders");

                    const auto deep = db.getFolderDatabase().getFolderById(deepId);
                    report.check(deep.has_value() && deep->trackCount == 1,
                        std::format("the folder the file landed in says it holds 1 track (says {})", deep.has_value() ? deep->trackCount : -99));

                    // The count is recursive, so the folder above it sees the same track.
                    const auto counted = db.getFolderDatabase().getFolderById(countedId);
                    report.check(counted.has_value() && counted->trackCount == 1,
                        std::format("and its parent counts it too (says {})", counted.has_value() ? counted->trackCount : -99));

                    const auto rootCountAfter = db.getFolderDatabase().getFolderById(rootFolderId);
                    report.check(rootCountBefore.has_value() && rootCountAfter.has_value() && rootCountAfter->trackCount == rootCountBefore->trackCount + 1,
                        std::format("and the library root is one higher than it was ({} -> {})",
                            rootCountBefore.has_value() ? rootCountBefore->trackCount : -99,
                            rootCountAfter.has_value() ? rootCountAfter->trackCount : -99));
                }

                // --- and a scan that does not run to the end leaves them honest too ---
                //
                // scanLoop has a dozen ways out - a cancellation between two files, a failed write, a
                // root whose folders could not be determined - and every one of them can happen after
                // rows have already changed. So the refresh belongs to the attempt, not to the happy
                // path: it sits in TrackScanner::scan where scanLoop returns, and this is the check
                // that says so. Invalidating at the end of scanLoop instead passes every check above
                // and fails this one.
                //
                // Cancelled rather than failed because it is the exit that can be staged exactly: the
                // cancellation is raised from the progress callback, which fires every hundredth file,
                // so it lands well inside the walk with rows already written. The count below asserts
                // that - an early cancellation that inserted nothing would leave the cache and the
                // database trivially agreeing, and prove none of this.
                {
                    const auto cancelRoot = workRoot / "cancelme";

                    // Enough files to reach the progress callback, which fires every hundredth, and
                    // tiny ones: nothing reads their audio, they only have to be walked.
                    constexpr int kFilesToWalk = 150;
                    bool built = makeDirectory(cancelRoot);
                    for (int i = 0; built && i < kFilesToWalk; ++i)
                    {
                        built = writeSilentWav(cancelRoot / std::format("c{:03}.wav", i), 4410);
                    }
                    report.check(built, std::format("{} small files could be written for the cancelled scan", kFilesToWalk));

                    if (built)
                    {
                        std::atomic<bool> cancel{false};
                        bool scanSaidSuccess = true;
                        int progressReports = 0;
                        std::vector<FolderId> scope{rootFolderId};
                        theTrackLibrary.scanLibrary(
                            scope,
                            false,
                            false,
                            [&cancel, &progressReports](int, const std::string &)
                            {
                                // Not the first one. That is "Initializing scan...", raised before any
                                // root is walked, and cancelling there stops the scan before it creates
                                // anything - which would leave this checking a folder the test made
                                // itself rather than one the scan did. The second is the hundredth file,
                                // by which point the walk is well inside the directory above and its
                                // folder row exists. The next file sees the flag and stops.
                                if (++progressReports >= 2)
                                {
                                    cancel = true;
                                }
                            },
                            [&scanSaidSuccess](bool success, const std::string &)
                            {
                                scanSaidSuccess = success;
                            },
                            &cancel);

                        report.check(!scanSaidSuccess, "a cancelled scan reports failure");

                        const auto cancelFolderId = db.getFolderDatabase().findOrCreateFolderByPath(cancelRoot);
                        report.check(cancelFolderId > 0, "the cancelled scan still created the folder row it walked into");

                        // Whatever the cancellation left behind, the cache has to agree with the
                        // database about it. Counted in SQL rather than through the cache, because the
                        // cache is the thing under test.
                        int64_t rowsInDatabase = -1;
                        {
                            SqliteDatabase counter;
                            if (counter.open(pathToString(databasePath)))
                            {
                                SqliteStatement stmt{counter, "SELECT COUNT(*) FROM Tracks WHERE folder_id = ?;"};
                                if (stmt.isValid() && stmt.addParam(cancelFolderId) && stmt.getNextResult())
                                {
                                    rowsInDatabase = stmt.getInt64(0);
                                }
                            }
                        }
                        // Greater than zero, not merely countable. Tracks being inserted before the
                        // cancellation is what makes this a test rather than a tautology.
                        report.check(rowsInDatabase > 0,
                            std::format("the cancellation landed after rows had already been written ({} in the database)", rowsInDatabase));

                        const auto cancelled = db.getFolderDatabase().getFolderById(cancelFolderId);
                        report.check(cancelled.has_value() && cancelled->trackCount == rowsInDatabase,
                            std::format("and the cache agrees with the database about that folder ({} cached, {} in the database)",
                                cancelled.has_value() ? cancelled->trackCount : -99,
                                rowsInDatabase));
                    }
                }
            }

            // --- 12. A root nobody could look at is not evidence that its files are gone. ---
            //
            // A leftover only means "the walk did not find it", and the walk finds nothing under a root
            // it could not resolve or could not reach. An unplugged drive therefore produces a library
            // full of rows that look exactly like deleted files - and if a copy of one of them turns up
            // under a root that *was* walked, matching on that would hand the track, and every mix that
            // uses it, to the copy while the original sits there on a disk that is merely unplugged.
            //
            // A deleted *folder* under a healthy root is a different thing entirely, and is the ordinary
            // case section 9 covers. This is about the root.
            {
                const auto secondRoot = selfTestRoot / "second-root";
                const auto strandedName = std::string{"stranded.wav"};

                std::error_code secondEc;
                std::filesystem::remove_all(secondRoot, secondEc);
                if (makeDirectory(secondRoot) && writeSilentWav(secondRoot / strandedName, static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000)))
                {
                    const auto addedRoot = db.getLibraryRootManager().addRoot(pathToString(secondRoot));
                    const auto secondRootFolderId = db.getFolderDatabase().findOrCreateFolderByPath(secondRoot);
                    report.check(addedRoot.has_value() && secondRootFolderId > 0, "a second library root could be added");

                    if (addedRoot.has_value() && secondRootFolderId > 0)
                    {
                        report.check(runScan({rootFolderId, secondRootFolderId}, false, report, "two roots, both present"),
                            "the scan across both roots reports success");

                        TrackId strandedId{-1};
                        for (const auto &track : trackRowsUnder(db, secondRootFolderId))
                        {
                            if (track.filename == strandedName)
                            {
                                strandedId = track.trackId;
                            }
                        }
                        report.check(strandedId > 0, "the file under the second root has a row of its own");

                        // The root goes away entirely - the disconnected-drive shape - and an identical
                        // file turns up under the root that is still there.
                        const auto arrivedRoot = workRoot / "arrived";
                        std::error_code setupEc;
                        if (makeDirectory(arrivedRoot))
                        {
                            std::filesystem::copy_file(secondRoot / strandedName, arrivedRoot / strandedName, setupEc);
                        }
                        std::error_code removeEc;
                        std::filesystem::remove_all(secondRoot, removeEc);
                        report.check(!setupEc && !removeEc, "the second root could be taken away with a copy of its file left elsewhere");

                        if (strandedId > 0 && !setupEc && !removeEc)
                        {
                            const auto rowsBefore = static_cast<int>(trackRowsUnder(db, rootFolderId).size());

                            report.check(runScan({rootFolderId, secondRootFolderId}, false, report, "one root gone, its file apparently elsewhere"),
                                "the scan reports success with a root it could not look at");

                            const auto rowsAfter = trackRowsUnder(db, rootFolderId);
                            report.check(static_cast<int>(rowsAfter.size()) == rowsBefore + 1,
                                std::format("the file under the healthy root was inserted as a new track ({} rows, expected {})",
                                    rowsAfter.size(),
                                    rowsBefore + 1));

                            const auto stranded = db.getTrackById(strandedId);
                            report.check(stranded.has_value(), "the row under the unreachable root still exists");
                            report.check(stranded.has_value() && stranded->folderId == secondRootFolderId,
                                "and still names the folder it was in - it was not handed to the copy");

                            // --- and a scan that is allowed to delete does not delete it either ---
                            //
                            // Everything above runs with removeMissingFiles off, so it proves the
                            // stranded row keeps its identity and nothing more. The row was still
                            // reaching the missing branch, which walked every leftover without asking
                            // whether anybody had looked in its folder - so a destructive scan handed it
                            // to removeTracks, and the delete cascaded into mix membership.
                            //
                            // Both directions in one scan, because a guard that simply stopped deleting
                            // would pass the first half on its own: a file that really was deleted, under
                            // the root that is still there, has to go.
                            if (stranded.has_value())
                            {
                                // Put the stranded track in the mix, so the cascade has something to take
                                // if the row is deleted.
                                {
                                    auto mixTracksNow = theTrackLibrary.getMixManager().getMixTracks(mixInfo.mixId);
                                    MixTrack strandedInMix{};
                                    strandedInMix.trackId = strandedId;
                                    strandedInMix.orderInMix = static_cast<int>(mixTracksNow.size());
                                    mixTracksNow.push_back(strandedInMix);
                                    report.check(theTrackLibrary.getMixManager().createOrUpdateMix(mixInfo, mixTracksNow),
                                        "the stranded track could be added to the mix");
                                }

                                const auto mixHolds = [](MixId mixId, TrackId trackId)
                                {
                                    const auto rows = theTrackLibrary.getMixManager().getMixTracks(mixId);
                                    return std::any_of(rows.begin(),
                                        rows.end(),
                                        [trackId](const MixTrack &row)
                                        {
                                            return row.trackId == trackId;
                                        });
                                };
                                report.check(mixHolds(mixInfo.mixId, strandedId), "and the mix holds it before the destructive scan");

                                // A file under the healthy root that really is deleted, so the same scan
                                // has real work to do.
                                // Whatever is still on disk under the healthy root - reconstructed from
                                // the row rather than assumed, because these fixtures live in a subfolder
                                // and earlier sections have moved and deleted some of them.
                                TrackId reallyGoneId{-1};
                                std::filesystem::path reallyGonePath;
                                for (const auto &row : trackRowsUnder(db, rootFolderId))
                                {
                                    const auto folder = db.reconstructFullPath(row.folderId);
                                    if (folder.empty())
                                    {
                                        continue;
                                    }
                                    const auto onDisk = folder / row.filename;
                                    if (std::filesystem::exists(onDisk))
                                    {
                                        reallyGoneId = row.trackId;
                                        reallyGonePath = onDisk;
                                        break;
                                    }
                                }
                                std::error_code deleteEc;
                                if (reallyGoneId > 0)
                                {
                                    std::filesystem::remove(reallyGonePath, deleteEc);
                                }
                                report.check(reallyGoneId > 0 && !deleteEc,
                                    std::format("a file under the healthy root ('{}') could be deleted for real", pathToString(reallyGonePath)));

                                if (reallyGoneId > 0 && !deleteEc)
                                {
                                    report.check(runScan({rootFolderId, secondRootFolderId}, true, report, "destructive, one root unreachable"),
                                        "a scan that may delete reports success with a root it could not look at");

                                    report.check(!db.getTrackById(reallyGoneId).has_value(),
                                        "the file that really was deleted, under the root that was walked, is gone from the database");

                                    const auto afterDestructive = db.getTrackById(strandedId);
                                    report.check(
                                        afterDestructive.has_value(), "the row under the unreachable root survived a scan that was allowed to delete it");
                                    report.check(afterDestructive.has_value() && !afterDestructive->is_missing,
                                        "and was not marked missing either - nobody looked in its folder");
                                    report.check(mixHolds(mixInfo.mixId, strandedId), "so the mix still holds it, rather than losing it to the delete cascade");
                                }
                            }
                        }
                    }

                    // --- the other shape of unreachable: present, and not listable ---
                    //
                    // Everything above takes the root away, so `is_directory` answers no. A root whose
                    // permissions deny listing answers yes and then enumerates to nothing, which is why
                    // eligibility had to come from opening the directory rather than from its type.
                    // Without that, this root looks walked, and every row under it looks deleted.
                    {
                        const auto lockedRoot = selfTestRoot / "locked-root";
                        const auto lockedName = std::string{"locked.wav"};

                        std::error_code lockedEc;
                        std::filesystem::remove_all(lockedRoot, lockedEc);
                        const bool built =
                            makeDirectory(lockedRoot) && writeSilentWav(lockedRoot / lockedName, static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000));

                        const auto lockedRootInfo = built ? db.getLibraryRootManager().addRoot(pathToString(lockedRoot)) : std::nullopt;
                        const auto lockedFolderId = built ? db.getFolderDatabase().findOrCreateFolderByPath(lockedRoot) : FolderId{-1};
                        report.check(built && lockedRootInfo.has_value() && lockedFolderId > 0, "a third root could be added with a file in it");

                        if (lockedRootInfo.has_value() && lockedFolderId > 0)
                        {
                            report.check(
                                runScan({lockedFolderId}, false, report, "the third root, still listable"), "the scan that discovers it reports success");

                            TrackId lockedId{-1};
                            for (const auto &row : trackRowsUnder(db, lockedFolderId))
                            {
                                if (row.filename == lockedName)
                                {
                                    lockedId = row.trackId;
                                }
                            }
                            report.check(lockedId > 0, "its file has a row");

                            const bool denied = lockedId > 0 && setDirectoryListable(lockedRoot, false);
                            report.check(denied, "the root could be made unlistable while still being a directory");

                            if (denied)
                            {
                                std::error_code stillEc;
                                report.check(std::filesystem::is_directory(lockedRoot, stillEc),
                                    "it still answers is_directory, which is what the old eligibility check asked");

                                report.check(runScan({lockedFolderId}, true, report, "destructive, the third root unlistable"),
                                    "a scan that may delete reports success with a root it could not list");

                                const auto afterLocked = db.getTrackById(lockedId);
                                report.check(afterLocked.has_value(), "the row under the unlistable root survived it");
                                report.check(afterLocked.has_value() && !afterLocked->is_missing, "and was not marked missing either");

                                // Put the permissions back before anything tries to clean up.
                                report.check(setDirectoryListable(lockedRoot, true), "the root could be made listable again");
                            }

                            db.getLibraryRootManager().removeRoot(lockedRootInfo->id);
                        }

                        std::filesystem::remove_all(lockedRoot, lockedEc);
                    }

                    if (addedRoot.has_value())
                    {
                        db.getLibraryRootManager().removeRoot(addedRoot->id);
                    }
                }
            }

            // --- 13. A scan that did not complete is not a completed scan ---
            //
            // "Last Scanned" is a column the user reads, and ScanRootsTask used to stamp it on every
            // selected root whatever the scan returned - so a scan that was cancelled or refused told
            // them the opposite of what happened. The two changes that landed this week made that
            // reachable rather than theoretical: a scan now refuses a scope it could not determine
            // (8b85c54) and skips a root it could not walk (a6d888e).
            //
            // Driven through the real ScanRootsTask::run rather than a copy of its logic, which is
            // why that class is in a header now. A check that made the decision itself would pass
            // whatever run() actually did with the result.
            //
            // Nothing is recorded on failure rather than something partial: scanLibrary reports one
            // result for the whole batch, so a root it finished before the failure cannot be told
            // from one it never reached. Leaving every timestamp alone keeps a date that was true.
            {
                const auto statsRoot = selfTestRoot / "scanstats-root";
                std::error_code statsEc;
                std::filesystem::remove_all(statsRoot, statsEc);

                // Enough to reach the progress callback, which fires every hundredth file, so the
                // cancellation lands inside the walk rather than before it starts.
                constexpr int kStatsFiles = 150;
                bool statsBuilt = makeDirectory(statsRoot);
                for (int i = 0; statsBuilt && i < kStatsFiles; ++i)
                {
                    statsBuilt = writeSilentWav(statsRoot / std::format("s{:03}.wav", i), 4410);
                }
                report.check(statsBuilt, std::format("{} files could be written for the scan-stats checks", kStatsFiles));

                const auto statsRootInfo = statsBuilt ? db.getLibraryRootManager().addRoot(pathToString(statsRoot)) : std::nullopt;
                const auto statsFolderId = statsBuilt ? db.getFolderDatabase().findOrCreateFolderByPath(statsRoot) : FolderId{-1};
                report.check(statsRootInfo.has_value() && statsFolderId > 0, "a library root could be added for the scan-stats checks");

                if (statsRootInfo.has_value() && statsFolderId > 0)
                {
                    auto &rootManager = db.getLibraryRootManager();
                    const auto rootId = statsRootInfo->id;

                    // Reads the stored value back, so every comparison below is between two values
                    // that have been through the database. last_scanned is stored as whole seconds,
                    // and comparing a round-tripped value against an in-memory one would fail on the
                    // rounding rather than on the behaviour.
                    const auto storedScanTime = [&rootManager, rootId]() -> std::optional<Timestamp_t>
                    {
                        for (const auto &root : rootManager.getAllRoots())
                        {
                            if (root.id == rootId)
                            {
                                return root.lastScanned;
                            }
                        }
                        return std::nullopt;
                    };

                    // A known time to watch, an hour old. updateScanStats takes one, so this needs no
                    // waiting and no assumption about how fast the clock ticks.
                    report.check(rootManager.updateScanStats(rootId, std::chrono::system_clock::now() - std::chrono::hours{1}),
                        "the root's last_scanned could be set to a known time");

                    const auto before = storedScanTime();
                    report.check(before.has_value(), "and reads back");

                    // A cancelled scan. The task is built and released the way the component builds
                    // and releases it.
                    {
                        std::atomic<bool> cancel{false};
                        int reports = 0;
                        bool taskSaidSuccess = true;

                        auto *task = new ui::ScanRootsTask{{statsFolderId}, {rootId}, false, false, nullptr};
                        task->run(
                            [&cancel, &reports](int, const std::string &)
                            {
                                // Not the first, which is raised before any root is walked. The
                                // second is the hundredth file, well inside the walk.
                                if (++reports >= 2)
                                {
                                    cancel = true;
                                }
                            },
                            [&taskSaidSuccess](bool success, const std::string &)
                            {
                                taskSaidSuccess = success;
                            },
                            cancel);
                        task->release(REFCOUNT_DEBUG_ARGS);

                        report.check(!taskSaidSuccess, "a cancelled scan reports failure to the task");
                        report.check(reports >= 2, std::format("and was cancelled inside the walk, not before it ({} progress reports)", reports));

                        const auto afterCancel = storedScanTime();
                        report.check(afterCancel == before, "and leaves last_scanned exactly as it was, rather than stamping the attempt");
                    }

                    // And the other half, so the check above cannot pass on a task that never records
                    // anything at all.
                    {
                        std::atomic<bool> noCancel{false};
                        bool taskSaidSuccess = false;

                        auto *task = new ui::ScanRootsTask{{statsFolderId}, {rootId}, false, false, nullptr};
                        task->run(
                            nullptr,
                            [&taskSaidSuccess](bool success, const std::string &)
                            {
                                taskSaidSuccess = success;
                            },
                            noCancel);
                        task->release(REFCOUNT_DEBUG_ARGS);

                        report.check(taskSaidSuccess, "a scan that runs to the end reports success");

                        const auto afterSuccess = storedScanTime();
                        report.check(afterSuccess.has_value() && afterSuccess != before, "and does move last_scanned");
                        report.check(
                            afterSuccess.has_value() && before.has_value() && afterSuccess.value() > before.value(), "forwards, to the time it finished");
                    }

                    // --- and a root the scan skipped is not a scanned root either ---
                    //
                    // The other half, and a different mechanism. A root that is gone, is not a
                    // directory, or cannot be listed is stepped over and the scan still reports
                    // success (TrackScanner.cpp, the two continues in the root loop) - deliberately,
                    // because the roots that were there really were scanned, and failing the whole
                    // run over one unplugged drive was the worse behaviour that a6d888e removed.
                    //
                    // So the check above cannot catch this one: the scan succeeds, and every root in
                    // the batch used to be stamped including the one nobody looked at.
                    {
                        const auto lockedStatsRoot = selfTestRoot / "scanstats-locked";
                        std::error_code lockedEc;
                        std::filesystem::remove_all(lockedStatsRoot, lockedEc);

                        const bool lockedBuilt = makeDirectory(lockedStatsRoot) &&
                                                 writeSilentWav(lockedStatsRoot / "locked.wav", static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000));
                        report.check(lockedBuilt, "a second root could be built for the skipped-root check");

                        const auto lockedRootInfo = lockedBuilt ? rootManager.addRoot(pathToString(lockedStatsRoot)) : std::nullopt;
                        const auto lockedFolderId = lockedBuilt ? db.getFolderDatabase().findOrCreateFolderByPath(lockedStatsRoot) : FolderId{-1};
                        report.check(lockedRootInfo.has_value() && lockedFolderId > 0, "and added as a library root");

                        if (lockedRootInfo.has_value() && lockedFolderId > 0)
                        {
                            const auto lockedId = lockedRootInfo->id;
                            const auto marker = std::chrono::system_clock::now() - std::chrono::hours{2};
                            report.check(rootManager.updateScanStats(rootId, marker) && rootManager.updateScanStats(lockedId, marker),
                                "both roots could be given the same known last_scanned");

                            const auto storedFor = [&rootManager](LibraryRootId id) -> std::optional<Timestamp_t>
                            {
                                for (const auto &root : rootManager.getAllRoots())
                                {
                                    if (root.id == id)
                                    {
                                        return root.lastScanned;
                                    }
                                }
                                return std::nullopt;
                            };

                            const auto healthyBefore = storedFor(rootId);
                            const auto skippedBefore = storedFor(lockedId);

                            const bool denied = setDirectoryListable(lockedStatsRoot, false);
                            report.check(denied, "the second root could be made unlistable");

                            if (denied)
                            {
                                std::atomic<bool> noCancel{false};
                                bool taskSaidSuccess = false;

                                auto *task = new ui::ScanRootsTask{{statsFolderId, lockedFolderId}, {rootId, lockedId}, false, false, nullptr};
                                task->run(
                                    nullptr,
                                    [&taskSaidSuccess](bool success, const std::string &)
                                    {
                                        taskSaidSuccess = success;
                                    },
                                    noCancel);
                                task->release(REFCOUNT_DEBUG_ARGS);

                                report.check(taskSaidSuccess, "a scan that skips an unlistable root still reports success");

                                const auto healthyAfter = storedFor(rootId);
                                report.check(healthyAfter.has_value() && healthyAfter != healthyBefore, "the root that was walked has its last_scanned moved");

                                const auto skippedAfter = storedFor(lockedId);
                                report.check(skippedAfter == skippedBefore, "and the root nobody could look at keeps the date it had");

                                // Before anything tries to clean up.
                                report.check(setDirectoryListable(lockedStatsRoot, true), "the second root could be made listable again");
                            }

                            rootManager.removeRoot(lockedId);
                        }

                        std::filesystem::remove_all(lockedStatsRoot, lockedEc);
                    }

                    rootManager.removeRoot(rootId);
                }

                // One of each shape of LongRunningTask:: record, for scripts/refcountd to read back.
                //
                // This is a producer, not a check - the assertion is on the other side of the format
                // boundary, in the tool that parses what this writes. A retain and a release are the
                // two records that carry a count, and the middle release is the non-final one, which
                // logs at a different level from the last. Costs nothing when the instrumentation is
                // off, which is how it ships: the logging is inside the ifdef and what remains is
                // three atomic operations.
                //
                // See the README in scripts/refcountd for how to run the two together.
                {
                    auto *probe = new ui::ScanRootsTask{{}, {}, false, false, nullptr};
                    probe->retain(REFCOUNT_DEBUG_ARGS);
                    probe->release(REFCOUNT_DEBUG_ARGS);
                    probe->release(REFCOUNT_DEBUG_ARGS);
                    report.note("wrote one retain and two releases from a long-running task, for scripts/refcountd");
                }

                std::filesystem::remove_all(statsRoot, statsEc);
            }

            // --- Where a mix's tracks sit does not depend on whether they can be resolved ---
            //
            // The one property that makes every walk over a mix agree. The timeline, the playback
            // engine, both exporters and the stored length all position tracks from the mix's own
            // attach points, and they now do it through calculateMixTrackStarts - so a track on a
            // disconnected drive leaves a silent gap where it belongs rather than pulling everything
            // after it earlier in some of those places and not others.
            //
            // Over the walk directly, with no database: it is a pure function of a track list, and the
            // five callers agree by sharing it rather than by each being checked to behave alike.
            {
                const auto ms = [](int64_t value)
                {
                    return Duration_t{value};
                };

                // Three tracks, each handing over 1000 ms before it ends, with distinct attach points
                // so an off-by-one in the chain cannot look correct by symmetry.
                std::vector<MixTrack> tracks(3);
                tracks[0].trackId = 1;
                tracks[0].attachTo = ms(9000);
                tracks[1].trackId = 2;
                tracks[1].attachFrom = ms(1000);
                tracks[1].attachTo = ms(19000);
                tracks[2].trackId = 3;
                tracks[2].attachFrom = ms(2000);
                tracks[2].attachTo = ms(29000);

                // 0, then 0 + 9000 - 1000, then 8000 + 19000 - 2000.
                const std::vector<Duration_t> expectedStarts{ms(0), ms(8000), ms(25000)};
                report.check(database::calculateMixTrackStarts(tracks) == expectedStarts,
                    std::format("the ATTACH chain places three tracks at 0, 8000, 25000 ms (got {}, {}, {})",
                        database::calculateMixTrackStarts(tracks)[0].count(),
                        database::calculateMixTrackStarts(tracks)[1].count(),
                        database::calculateMixTrackStarts(tracks)[2].count()));

                // Durations of 10, 20 and 30 seconds, so the ends are 10000, 28000 and 55000.
                const auto lengthOf = [](TrackId trackId) -> std::optional<Duration_t>
                {
                    return Duration_t{trackId * 10000};
                };
                report.check(database::calculateMixDuration(tracks, lengthOf) == ms(55000),
                    std::format("the mix is as long as its last track's end ({} ms, expected 55000)",
                        database::calculateMixDuration(tracks, lengthOf).count()));

                // The middle track offline. Its position is unchanged and so is the third's - which is
                // the whole point, and what used to differ between the walk, the engine and the
                // exporter. Only the end it would have contributed goes.
                const auto lengthWithoutTheMiddle = [](TrackId trackId) -> std::optional<Duration_t>
                {
                    if (trackId == 2)
                    {
                        return std::nullopt;
                    }
                    return Duration_t{trackId * 10000};
                };

                report.check(database::calculateMixTrackStarts(tracks) == expectedStarts,
                    "an unresolvable track moves nothing: the starts come from the mix, not from the audio");
                report.check(database::calculateMixDuration(tracks, lengthWithoutTheMiddle) == ms(55000),
                    std::format("and the mix is still as long, because the last track has not moved ({} ms, expected 55000)",
                        database::calculateMixDuration(tracks, lengthWithoutTheMiddle).count()));

                // The last track offline instead, which is the case where the total really does change:
                // 55000 was its end, and the longest remaining end is the middle track's 28000.
                const auto lengthWithoutTheLast = [](TrackId trackId) -> std::optional<Duration_t>
                {
                    if (trackId == 3)
                    {
                        return std::nullopt;
                    }
                    return Duration_t{trackId * 10000};
                };
                report.check(database::calculateMixDuration(tracks, lengthWithoutTheLast) == ms(28000),
                    std::format("losing the last track shortens the mix to what is left ({} ms, expected 28000)",
                        database::calculateMixDuration(tracks, lengthWithoutTheLast).count()));

                // A track whose length was never determined is not the same as one that cannot be
                // resolved: it resolves, to zero, and still ends where it starts.
                const auto zeroLengthMiddle = [](TrackId trackId) -> std::optional<Duration_t>
                {
                    if (trackId == 2)
                    {
                        return Duration_t{0};
                    }
                    return Duration_t{trackId * 10000};
                };
                report.check(database::calculateMixDuration(tracks, zeroLengthMiddle) == ms(55000),
                    "a track that resolves to zero length is not treated as unresolvable");

                report.check(database::calculateMixTrackStarts({}).empty(), "an empty mix has no positions");
                report.check(database::calculateMixDuration(std::vector<MixTrack>{}, lengthOf) == ms(0), "and no length");
            }

            // --- The Albums view adds up its albums with one query, not one per album and two per track (#86) ---
            //
            // AlbumsNode::prepareToShowData asked for each album's track ids and then loaded every track by id
            // to sum its duration - on the message thread, whenever Albums was opened, sorted or searched. With
            // 137k albums and 1.5M tracks that is millions of queries. Three albums are staged over the scanned
            // tracks here; the view must report what SQL says and run a fixed number of statements.
            {
                SqliteDatabase side;
                const auto libraryPath = pathToString(theTrackLibrary.getDatabaseFilePath());
                const bool sideOpen = side.open(libraryPath);
                const auto rootId = std::to_string(rootFolderId);
                const bool staged = sideOpen && side.execute("DELETE FROM Albums WHERE album_artist = 'SelfTest';") &&
                                    side.execute(std::format("INSERT INTO Albums (album_artist, title, folder_id) VALUES "
                                                             "('SelfTest', 'SelfTest Album 1', {0}), ('SelfTest', 'SelfTest Album 2', {0}), "
                                                             "('SelfTest', 'SelfTest Album 3', {0}), ('SelfTest', 'SelfTest Unrelated', {0});",
                                        rootId)) &&
                                    side.execute(std::format("UPDATE Tracks SET album_id = (SELECT album_id FROM Albums WHERE album_artist = 'SelfTest' "
                                                             "AND folder_id = {} AND title = 'SelfTest Album ' || (1 + track_id % 3)) "
                                                             "WHERE track_id IN (SELECT track_id FROM Tracks ORDER BY track_id LIMIT 9);",
                                        rootId)) &&
                                    side.execute(std::format("UPDATE Tracks SET album_id = (SELECT album_id FROM Albums WHERE album_artist = 'SelfTest' "
                                                             "AND folder_id = {} AND title = 'SelfTest Unrelated') "
                                                             "WHERE track_id IN (SELECT track_id FROM Tracks ORDER BY track_id LIMIT 2 OFFSET 9);",
                                        rootId));
                report.check(staged, "#86: three albums could be staged over the scanned tracks");

                const auto expectedFor = [&side](const std::string &title)
                {
                    SqliteStatement totals{side,
                        std::format("SELECT COUNT(t.track_id), COALESCE(SUM(t.duration), 0) FROM Albums a LEFT JOIN Tracks t ON t.album_id = a.album_id "
                                    "WHERE a.album_artist = 'SelfTest' AND a.title = '{}';",
                            title)};
                    return (totals.isValid() && totals.getNextResult()) ? std::pair{totals.getInt64(0), totals.getInt64(1)}
                                                                        : std::pair<int64_t, int64_t>{-1, -1};
                };

                auto *albums = new AlbumsNode{nullptr, "Albums", "album", "albums"};
                EnsureNodeIsReleased releaseAlbums{albums};
                INavigationNode &albumsView = *albums;
                auto &sqliteTracks = dynamic_cast<SqliteTrackDatabase &>(theTrackLibrary.getTrackDatabase());
                bool prepared = false;
                const auto statements = SqliteDatabaseTestAccess::statementsRunBy(SqliteDatabaseTestAccess::connectionOf(sqliteTracks),
                    [&albumsView, &prepared]()
                    {
                        prepared = albumsView.prepareToShowData();
                    });
                report.check(prepared, "#86: the Albums view could be prepared");

                int matched = 0;
                int64_t stagedTracks = 0;
                std::string firstMismatch;
                for (const auto &title : {std::string{"SelfTest Album 1"}, std::string{"SelfTest Album 2"}, std::string{"SelfTest Album 3"}})
                {
                    const auto [count, duration] = expectedFor(title);
                    stagedTracks += count;
                    int64_t rows = 0;
                    albumsView.getNumberOfRows(rows);
                    for (RowIndex_t row = 0; row < static_cast<RowIndex_t>(rows); ++row)
                    {
                        const auto *album = albums->getAlbumInfoForRow(row);
                        if (album != nullptr && album->albumArtist == "SelfTest" && album->title == title)
                        {
                            if (album->trackCount == count && album->totalDuration.count() == duration)
                            {
                                ++matched;
                            }
                            else if (firstMismatch.empty())
                            {
                                firstMismatch =
                                    std::format("{}: {} tracks/{} ms, SQL {}/{}", title, album->trackCount, album->totalDuration.count(), count, duration);
                            }
                        }
                    }
                }
                report.check(matched == 3,
                    std::format("#86: each staged album shows its track count and length ({} of 3 match{}{})",
                        matched,
                        firstMismatch.empty() ? "" : "; ",
                        firstMismatch));
                report.check(stagedTracks >= 6 && statements >= 1 && statements <= 4,
                    std::format("#86: preparing the view ran {} statements for albums holding {} tracks - a fixed few, not one per album and per track",
                        statements,
                        stagedTracks));
                // The same totals through both of getAlbumTrackTotals' ways: indexed lookups for a few albums,
                // one pass over Tracks for many - padded here past the crossover with ids no album has. And
                // asking for no albums, as a search that matches nothing does, runs no query at all.
                {
                    auto &albumManager = theTrackLibrary.getAlbumManager();
                    std::vector<AlbumId> stagedIds;
                    SqliteStatement ids{
                        side, "SELECT album_id FROM Albums WHERE album_artist = 'SelfTest' AND title LIKE 'SelfTest Album %' ORDER BY album_id;"};
                    while (ids.isValid() && ids.getNextResult())
                    {
                        stagedIds.push_back(ids.getInt64(0));
                    }
                    auto manyIds = stagedIds;
                    for (AlbumId missing = -1; manyIds.size() <= 6000; --missing)
                    {
                        manyIds.push_back(missing);
                    }
                    const auto few = albumManager.getAlbumTrackTotals(stagedIds);
                    const auto many = albumManager.getAlbumTrackTotals(manyIds);
                    bool same = stagedIds.size() == 3;
                    std::string detail;
                    for (const auto id : stagedIds)
                    {
                        const auto f = few.find(id);
                        const auto m = many.find(id);
                        const bool equal = f != few.end() && m != many.end() && f->second.trackCount == m->second.trackCount &&
                                           f->second.totalDuration == m->second.totalDuration;
                        same = same && equal;
                        detail += std::format(" {}:{}/{}", id, f != few.end() ? f->second.trackCount : -1, m != many.end() ? m->second.trackCount : -1);
                    }
                    report.check(same,
                        std::format("#86: a few albums and many give the same totals ({} staged ids, track counts few/many:{})", stagedIds.size(), detail));
                    // Only what was asked for, on both sides of the crossover: the unrelated album has tracks too.
                    const std::unordered_set<AlbumId> asked{manyIds.begin(), manyIds.end()};
                    report.check(few.size() == 3 && many.size() == 3 &&
                                     std::ranges::all_of(many,
                                         [&asked](const auto &entry)
                                         {
                                             return asked.contains(entry.first);
                                         }),
                        std::format("#86: and neither answers for an album it was not asked about ({} and {} entries)", few.size(), many.size()));
                    const auto none = SqliteDatabaseTestAccess::statementsRunBy(SqliteDatabaseTestAccess::connectionOf(sqliteTracks),
                        [&albumManager]()
                        {
                            std::ignore = albumManager.getAlbumTrackTotals({});
                        });
                    report.check(none == 0, std::format("#86: and asking for no albums runs no query ({} statements)", none));
                }

                if (sideOpen)
                {
                    std::ignore =
                        side.execute("UPDATE Tracks SET album_id = NULL WHERE album_id IN (SELECT album_id FROM Albums WHERE album_artist = 'SelfTest');");
                    std::ignore = side.execute("DELETE FROM Albums WHERE album_artist = 'SelfTest';");
                }
            }

            // --- Sorting by a number walks that column's index instead of sorting the whole result (#87) ---
            //
            // addOrderByClause put COLLATE NOCASE on every sort column. On an INTEGER column that changes no
            // order, but the column's index is BINARY, so SQLite could not use it and built a temporary B-tree
            // of the whole library to sort by BPM. The query plan says which it does.
            {
                auto &connection = SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(theTrackLibrary.getTrackDatabase()));
                const auto planOfSort = [&connection](const std::vector<SortOrderInfo> &sortBy)
                {
                    TrackQueryArgs args{};
                    args.sortBy = sortBy;
                    args.usePaging = true;
                    std::string sql;
                    {
                        SqliteStatement select{connection};
                        SqliteStatementConstruction build{select};
                        if (build.createSelectStatement(args))
                        {
                            sql = SqliteDatabaseTestAccess::sqlOf(select);
                        }
                    }
                    std::string plan;
                    if (!sql.empty())
                    {
                        SqliteStatement explain{connection, "EXPLAIN QUERY PLAN " + sql};
                        while (explain.isValid() && explain.getNextResult())
                        {
                            plan += explain.getText(3) + "; ";
                        }
                    }
                    return plan;
                };
                const auto planFor = [&planOfSort](const std::string &column, bool descending = false)
                {
                    return planOfSort({SortOrderInfo{column, descending}});
                };
                // #117: an earlier, unrelated SQLite failure on the connection does not empty a folder search.
                const auto foldersBefore = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks({"selftest"});
                std::ignore = connection.execute("SELECT * FROM NoSuchTableForTheSelfTest;");
                const auto foldersAfter = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks({"selftest"});
                const auto sizeOf = [](const std::optional<std::unordered_set<FolderId>> &folders)
                {
                    return folders ? static_cast<int64_t>(folders->size()) : int64_t{-1};
                };
                report.check(foldersBefore && !foldersBefore->empty() && foldersAfter == foldersBefore,
                    std::format("#117: a folder search after an unrelated SQLite error finds the same folders ({} before, {} after)",
                        sizeOf(foldersBefore),
                        sizeOf(foldersAfter)));

                // #234: a field filter is read as the track list reads it. One track gets an artist no other track has; its
                // folder, with the ancestors, is what artist: finds. Before, the whole string went to FTS5, which has no
                // artist column, and every field filter failed.
                {
                    const auto tracksForFilter = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                    const bool haveTrack = !tracksForFilter.empty();
                    const TrackId filterTrack = haveTrack ? tracksForFilter.begin()->second.trackId : TrackId{0};
                    const FolderId filterFolder = haveTrack ? tracksForFilter.begin()->second.folderId : FolderId{0};
                    const std::string artistBefore = haveTrack ? tracksForFilter.begin()->second.artist_name : std::string{};
                    const bool renamed =
                        haveTrack && connection.execute(std::format("UPDATE Tracks SET artist_name = 'Zorblaxfilter' WHERE track_id = {};", filterTrack));
                    const auto &tracks = theTrackLibrary.getTrackDatabase();
                    const auto byArtist = tracks.getFoldersContainingMatchingTracks({"artist:Zorblaxfilter"});
                    // The text matches through the artist the check has just set, which is part of the search content:
                    // a word from the path would make the check depend on where the self-test root is (#244).
                    const auto byArtistAndText = tracks.getFoldersContainingMatchingTracks({"artist:Zorblaxfilter zorblaxfilter"});
                    const auto byArtistNoText = tracks.getFoldersContainingMatchingTracks({"artist:Zorblaxfilter zzqxjnomatchselftest"});
                    const auto byOtherArtist = tracks.getFoldersContainingMatchingTracks({"artist:Nosuchartistzq"});
                    // The same text with an artist no track has: the text alone would find the track, so this is
                    // what says the filter still applies when there is text.
                    const auto byOtherArtistAndText = tracks.getFoldersContainingMatchingTracks({"artist:Nosuchartistzq zorblaxfilter"});
                    std::unordered_set<FolderId> expected{filterFolder};
                    for (const auto parent : theTrackLibrary.getFolderDatabase().getParentSet(filterFolder))
                    {
                        expected.insert(parent);
                    }
                    report.check(renamed && byArtist == expected && byArtistAndText == expected && byArtistNoText && byArtistNoText->empty() && byOtherArtist &&
                                     byOtherArtist->empty() && byOtherArtistAndText && byOtherArtistAndText->empty(),
                        std::format("#234: a folder search reads field filters: artist: finds the track's folder and its ancestors, with or without "
                                    "matching text, and no folder when nothing matches (artist {} of {} expected, with text {}, with other text {}, "
                                    "other artist {}, other artist with the text {})",
                            sizeOf(byArtist),
                            expected.size(),
                            sizeOf(byArtistAndText),
                            sizeOf(byArtistNoText),
                            sizeOf(byOtherArtist),
                            sizeOf(byOtherArtistAndText)));

                    // #234: the folder rows of a folder node follow a field-only search too. That search leaves the
                    // node no FTS terms, and the rows read those to decide whether a search is active.
                    {
                        const auto rootInfoForRows = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId);
                        INavigationNode *rowsNode = rootInfoForRows ? new VirtualFolderNode{nullptr, *rootInfoForRows} : nullptr;
                        EnsureNodeIsReleased releaseRowsNode{rowsNode};
                        const bool searched = rowsNode && rowsNode->setSearchTerms({"artist:Zorblaxfilter"});
                        const auto children = theTrackLibrary.getFolderDatabase().getChildFolders(rootFolderId);
                        int accented{0};
                        int dimmed{0};
                        int wrong{0};
                        for (RowIndex_t row = 0; searched && row <= static_cast<RowIndex_t>(children.size()); ++row)
                        {
                            const auto info = rowsNode->getCellRenderInfo(row, 0);
                            for (const auto &child : children)
                            {
                                if (info.text == "📁 " + child.name)
                                {
                                    const bool shouldBeBright = expected.contains(child.folderId);
                                    const bool isBright = info.state != RenderState::Subdued;
                                    (isBright ? accented : dimmed) += 1;
                                    wrong += shouldBeBright == isBright ? 0 : 1;
                                }
                            }
                        }
                        report.check(searched && accented >= 1 && dimmed >= 1 && wrong == 0 && accented + dimmed == static_cast<int>(children.size()),
                            std::format("#234: with artist: alone, a folder node shows the child that holds the track bright and dims the others "
                                        "({} children, {} bright, {} dimmed, {} wrong)",
                                children.size(),
                                accented,
                                dimmed,
                                wrong));
                    }

                    // #234: a filter of spaces is no search: no folder set, nothing dimmed, no shared folder filter.
                    {
                        INavigationNode *spacesOverview = new VirtualFoldersOverview{nullptr};
                        EnsureNodeIsReleased releaseSpacesOverview{spacesOverview};
                        const std::vector<std::string> spaces{"   "};
                        const auto bySpaces = tracks.getFoldersContainingMatchingTracks(spaces);
                        const bool searched = spacesOverview->setSearchTerms(spaces);
                        const bool offersNone = spacesOverview->getFoldersMatchingSearch() == nullptr;
                        const bool rootBright = spacesOverview->getCellRenderInfo(0, 0).state != RenderState::Subdued;
                        theTrackLibrary.setFolderFilter(spaces, spacesOverview->getFoldersMatchingSearch());
                        const bool noFilter = !theTrackLibrary.hasFolderFilter();
                        report.check(!bySpaces && searched && offersNone && rootBright && noFilter,
                            std::format("#234: a filter of spaces dims no folder (set {}, offers none {}, root bright {}, shared filter cleared {})",
                                sizeOf(bySpaces),
                                offersNone,
                                rootBright,
                                noFilter));
                    }

                    // #234: a quote doubled inside a phrase is part of the phrase, as FTS5 reads it, not the end of one
                    // phrase and the start of the next. "zorblaxa""quixb" is the phrase zorblaxa quixb, in that order.
                    {
                        const bool renamedForPhrase =
                            haveTrack && connection.execute(std::format("UPDATE Tracks SET artist_name = 'Zorblaxa Quixb' WHERE track_id = {};", filterTrack));
                        const auto parsedPhrase = utils::parseFilterString(R"("zorblaxa""quixb")");
                        const auto inOrder = tracks.getFoldersContainingMatchingTracks({R"("zorblaxa""quixb")"});
                        const auto reversed = tracks.getFoldersContainingMatchingTracks({R"("quixb""zorblaxa")"});
                        report.check(
                            renamedForPhrase && parsedPhrase.remainingText == R"("zorblaxa""quixb")" && inOrder == expected && reversed && reversed->empty(),
                            std::format("#234: a doubled quote stays inside its phrase (parsed '{}'; in order {} of {}, reversed {})",
                                parsedPhrase.remainingText,
                                sizeOf(inOrder),
                                expected.size(),
                                sizeOf(reversed)));

                        // A backslash in a phrase is a separator to FTS5, as in a quoted Windows path; the parser keeps
                        // it. Dropped, "zorblaxa\quixb" would be the one word zorblaxaquixb and match nothing.
                        const auto parsedPath = utils::parseFilterString(R"("zorblaxa\quixb")");
                        const auto byPath = tracks.getFoldersContainingMatchingTracks({R"("zorblaxa\quixb")"});
                        report.check(renamedForPhrase && parsedPath.remainingText == R"("zorblaxa\quixb")" && byPath == expected,
                            std::format("#234: a backslash stays in a quoted phrase, as in a path (parsed '{}'; {} of {})",
                                parsedPath.remainingText,
                                sizeOf(byPath),
                                expected.size()));
                    }
                    if (renamed)
                    {
                        SqliteStatement restore{connection, "UPDATE Tracks SET artist_name = ? WHERE track_id = ?;"};
                        restore.addParam(artistBefore);
                        restore.addParam(filterTrack);
                        std::ignore = restore.execute();
                    }
                }

                // #148: a filter change in the Folders view ran that search twice, once in the node and once in
                // TrackLibrary::setFolderFilter. The node now hands its answer on, and setFolderFilter keeps what
                // it is given.
                {
                    INavigationNode *overview = new VirtualFoldersOverview{nullptr};
                    EnsureNodeIsReleased releaseOverview{overview};
                    INavigationNode *libraryNodeForFilter = new LibraryNode{nullptr, "", "Library", "Libraries"};
                    EnsureNodeIsReleased releaseLibraryNodeForFilter{libraryNodeForFilter};
                    const auto rootInfoForFilter = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId);
                    INavigationNode *folderNode = rootInfoForFilter ? new VirtualFolderNode{nullptr, *rootInfoForFilter} : nullptr;
                    EnsureNodeIsReleased releaseFolderNode{folderNode};

                    const auto setOf = [](INavigationNode *node, const std::vector<std::string> &terms) -> std::optional<std::unordered_set<FolderId>>
                    {
                        if (node == nullptr || !node->setSearchTerms(terms) || node->getFoldersMatchingSearch() == nullptr)
                        {
                            return std::nullopt;
                        }
                        return *node->getFoldersMatchingSearch();
                    };
                    const auto overviewSet = setOf(overview, {"selftest"});
                    const auto folderSet = setOf(folderNode, {"selftest"});
                    const auto overviewCleared = setOf(overview, {});
                    report.check(overviewSet == foldersBefore && folderSet == foldersBefore && overviewCleared && overviewCleared->empty() &&
                                     libraryNodeForFilter->getFoldersMatchingSearch() == nullptr,
                        std::format("#148: both Folders-view nodes offer the folders their search found, and a library node offers none (overview {}, "
                                    "folder node {}, search {}, after clearing {})",
                            overviewSet ? static_cast<int64_t>(overviewSet->size()) : -1,
                            folderSet ? static_cast<int64_t>(folderSet->size()) : -1,
                            sizeOf(foldersBefore),
                            overviewCleared ? static_cast<int64_t>(overviewCleared->size()) : -1));

                    // A set the search would not return, to tell "kept" from "searched again".
                    const std::unordered_set<FolderId> given{FolderId{987654321}};
                    theTrackLibrary.setFolderFilter({"selftest"}, &given);
                    const bool kept = theTrackLibrary.hasFolderFilter() && theTrackLibrary.getVisibleFolderIds() == given;
                    theTrackLibrary.setFolderFilter({}, &given);
                    const bool cleared = !theTrackLibrary.hasFolderFilter() && theTrackLibrary.getVisibleFolderIds().empty();
                    report.check(kept && cleared,
                        std::format("#148: the shared folder filter keeps the set it is given and does not search again; without terms it is empty "
                                    "(kept: {}, cleared: {})",
                            kept,
                            cleared));

                    // #201: a search without a match is an empty set, a search that failed is none. A trailing AND is
                    // an FTS5 syntax error; the filter parser passes it through (it closes an unterminated quote, #234).
                    const std::vector<std::string> noMatch{"zzqxjnomatchselftest"};
                    const std::vector<std::string> broken{"selftest AND"};
                    const auto noMatchFolders = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks(noMatch);
                    const auto brokenFolders = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks(broken);
                    const auto overviewNoMatch = setOf(overview, noMatch);
                    const auto noMatchState = overview->getCellRenderInfo(0, 0).state;
                    const bool overviewBrokenSearched = overview->setSearchTerms(broken);
                    const bool overviewBrokenOffersNone = overview->getFoldersMatchingSearch() == nullptr;
                    const auto brokenState = overview->getCellRenderInfo(0, 0).state;
                    report.check(noMatchFolders && noMatchFolders->empty() && !brokenFolders && overviewNoMatch && overviewNoMatch->empty() &&
                                     noMatchState == RenderState::Subdued && overviewBrokenSearched && overviewBrokenOffersNone &&
                                     brokenState != RenderState::Subdued,
                        std::format("#201: a folder search without a match finds no folder and dims the roots; one that failed offers no set and "
                                    "dims nothing (no match {}, failed {}, overview {}, dimmed {} and {}, offers none after failing: {})",
                            sizeOf(noMatchFolders),
                            sizeOf(brokenFolders),
                            sizeOf(overviewNoMatch),
                            noMatchState == RenderState::Subdued,
                            brokenState == RenderState::Subdued,
                            overviewBrokenOffersNone));

                    // #201: in the tree, a filter without a match dims every folder; a filter whose set holds a folder
                    // leaves that one bright.
                    const auto *treeFolder = dynamic_cast<VirtualFolderNode *>(folderNode);
                    const std::unordered_set<FolderId> none{};
                    const std::unordered_set<FolderId> onlyRoot{rootFolderId};
                    theTrackLibrary.setFolderFilter(noMatch, &none);
                    const bool dimmedWithoutMatch = treeFolder && treeFolder->shouldBeSubduedInNav();
                    theTrackLibrary.setFolderFilter({"selftest"}, &onlyRoot);
                    const bool brightWhenMatched = treeFolder && !treeFolder->shouldBeSubduedInNav();
                    report.check(dimmedWithoutMatch && brightWhenMatched,
                        std::format("#201: a tree folder is dimmed by a filter without a match and bright when it holds one (dimmed: {}, bright: {})",
                            dimmedWithoutMatch,
                            brightWhenMatched));

                    // #200: a node that offers no set - outside the Folders view, or after a failed search - keeps
                    // the shading made for the same terms and clears shading made for other terms.
                    theTrackLibrary.setFolderFilter({"selftest"}, nullptr);
                    const bool keptForSameTerms = theTrackLibrary.hasFolderFilter() && theTrackLibrary.getVisibleFolderIds() == onlyRoot;
                    theTrackLibrary.setFolderFilter({}, nullptr);
                    const bool clearedWhenCleared = !theTrackLibrary.hasFolderFilter() && theTrackLibrary.getVisibleFolderIds().empty();
                    theTrackLibrary.setFolderFilter({"selftest"}, &onlyRoot);
                    theTrackLibrary.setFolderFilter({"other"}, nullptr);
                    const bool clearedForOtherTerms = !theTrackLibrary.hasFolderFilter() && theTrackLibrary.getVisibleFolderIds().empty();
                    report.check(keptForSameTerms && clearedWhenCleared && clearedForOtherTerms,
                        std::format("#200: without a set the tree's shading is kept for the same terms and cleared otherwise (kept: {}, cleared "
                                    "with the filter: {}, cleared for other terms: {})",
                            keptForSameTerms,
                            clearedWhenCleared,
                            clearedForOtherTerms));
                    std::ignore = overview->setSearchTerms({});
                }

                // #117: a folder-scoped query whose folder table cannot be written is refused. It was built
                // without the folder condition and returned tracks from every folder. query_only makes the temp
                // table write fail while a plain SELECT still works.
                {
                    TrackQueryArgs scoped{};
                    scoped.folderIds = {rootFolderId};
                    scoped.recursive = false;
                    scoped.usePaging = false;
                    std::vector<TrackInfo> scopedTracks;
                    const bool readOnly = connection.execute("PRAGMA query_only=ON;");
                    const auto scopedRead = theTrackLibrary.getTrackDatabase().getTracks(scoped, scopedTracks);
                    const auto scopedIds = theTrackLibrary.getTrackDatabase().getTrackIds(scoped);
                    std::ignore = connection.execute("PRAGMA query_only=OFF;");
                    const bool outsideFolder = std::ranges::any_of(scopedTracks,
                        [rootFolderId](const TrackInfo &track)
                        {
                            return track.folderId != rootFolderId;
                        });
                    report.check(readOnly && !scopedRead.isOk() && scopedTracks.empty() && scopedIds.empty(),
                        std::format("#117: a folder query that cannot build its folder list fails instead of reading every folder "
                                    "({}, {} tracks, {} ids, {} outside the folder)",
                            scopedRead.isOk() ? "ok" : "failed",
                            scopedTracks.size(),
                            scopedIds.size(),
                            outsideFolder ? "some" : "none"));
                }

                // #119: a folder view whose track count fails reports a failed read, not one row less. The count is
                // folder-scoped, so query_only makes it fail as above.
                if (const auto rootInfo = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId))
                {
                    auto *folderNode = new VirtualFolderNode{nullptr, *rootInfo};
                    EnsureNodeIsReleased releaseFolderNode{folderNode};
                    int64_t failedRows = -2;
                    std::ignore = connection.execute("PRAGMA query_only=ON;");
                    const bool failedRead = folderNode->getNumberOfRows(failedRows);
                    std::ignore = connection.execute("PRAGMA query_only=OFF;");
                    int64_t rows = -2;
                    const bool read = folderNode->getNumberOfRows(rows);
                    report.check(!failedRead && failedRows == 0 && read && rows > 0,
                        std::format("#119: a folder view whose track count fails says so ({}, {} rows), and counts again once it can ({}, {} rows)",
                            failedRead ? "ok" : "failed",
                            failedRows,
                            read ? "ok" : "failed",
                            rows));
                }
                else
                {
                    report.check(false, "#119: the root folder could be read");
                }

                SqliteStatement tempStore{connection, "PRAGMA temp_store;"};
                const auto store = (tempStore.isValid() && tempStore.getNextResult()) ? tempStore.getInt32(0) : -1;
                report.check(store == 2, std::format("#87: the library sorts and keeps temporary tables in memory (temp_store {})", store));

                const auto bpmPlan = planFor("bpm");
                report.check(bpmPlan.find("idx_tracks_bpm") != std::string::npos && bpmPlan.find("TEMP B-TREE FOR ORDER BY") == std::string::npos,
                    std::format("#87: sorting by BPM walks its index, no temporary sort ('{}')", bpmPlan));
                const auto titlePlan = planFor("title");
                report.check(titlePlan.find("idx_tracks_title") != std::string::npos && titlePlan.find("TEMP B-TREE FOR ORDER BY") == std::string::npos,
                    std::format("#87: sorting by title still walks its NOCASE index ('{}')", titlePlan));

                // #143, #183: every track statement has a complete order, the same for a page and for the id list, so
                // rows with equal sort keys are in one order in both. On the self-test databases, and on the library
                // this was measured on, SQLite happens to read both statements the same way without it, so no lookup
                // goes wrong when the last key is left out; what is checked here is that it is asked for, and that
                // asking costs no sort where an index gives the order.
                const auto sqlOfSelect =
                    [&connection](const std::vector<SortOrderInfo> &sort, const std::vector<FolderId> &folders, const std::string &search, bool paged)
                {
                    TrackQueryArgs args{};
                    args.sortBy = sort;
                    args.folderIds = folders;
                    if (!search.empty())
                    {
                        args.searchTerms = {search};
                    }
                    args.usePaging = paged;
                    SqliteStatement select{connection};
                    SqliteStatementConstruction build{select};
                    return build.createSelectStatement(args) ? SqliteDatabaseTestAccess::sqlOf(select) : std::string{};
                };
                const auto orderOf = [&sqlOfSelect](
                                         const std::vector<SortOrderInfo> &sort, const std::vector<FolderId> &folders, const std::string &search = {})
                {
                    const auto sql = sqlOfSelect(sort, folders, search, false);
                    const auto at = sql.rfind(" ORDER BY ");
                    return at == std::string::npos ? std::string{"no order"} : sql.substr(at + 10);
                };
                const auto planOfUnsortedPage = [&connection, &sqlOfSelect](const std::vector<FolderId> &folders, const std::string &search)
                {
                    const auto sql = sqlOfSelect({}, folders, search, true);
                    std::string plan;
                    SqliteStatement explain{connection, "EXPLAIN QUERY PLAN " + sql};
                    while (!sql.empty() && explain.isValid() && explain.getNextResult())
                    {
                        plan += explain.getText(3) + "; ";
                    }
                    return plan;
                };
                const auto bpmDescending = orderOf({SortOrderInfo{"bpm", true}}, {});
                const auto titleAscending = orderOf({SortOrderInfo{"title", false}}, {});
                const auto byTrackId = orderOf({SortOrderInfo{"track_id", true}}, {});
                const auto unsorted = orderOf({}, {});
                const auto unsortedFolder = orderOf({}, {rootFolderId});
                const auto unsortedSearch = orderOf({}, {}, "selftest");
                const auto unsortedFolderSearch = orderOf({}, {rootFolderId}, "selftest");
                report.check(bpmDescending == "bpm DESC, Tracks.track_id DESC" && titleAscending == "title COLLATE NOCASE ASC, Tracks.track_id ASC" &&
                                 byTrackId == "track_id DESC" && unsorted == "Tracks.track_id ASC" &&
                                 unsortedFolder == "Tracks.folder_id ASC, Tracks.filename ASC" && unsortedSearch == "TracksSearchFTS.rowid ASC" &&
                                 unsortedFolderSearch == "TracksSearchFTS.rowid ASC",
                    std::format("#143: a track statement is ordered completely ('{}', '{}', '{}', '{}', '{}', '{}', '{}')",
                        bpmDescending,
                        titleAscending,
                        byTrackId,
                        unsorted,
                        unsortedFolder,
                        unsortedSearch,
                        unsortedFolderSearch));

                // The order of a view with no sort is the one its rows are read in, so no page sorts anything: not
                // the whole library, not a folder, and not the matches of a search, with or without a folder scope.
                const auto unsortedPlans = planOfUnsortedPage({}, {}) + "| " + planOfUnsortedPage({rootFolderId}, {}) + "| " +
                                           planOfUnsortedPage({}, "selftest") + "| " + planOfUnsortedPage({rootFolderId}, "selftest");
                report.check(unsortedPlans.find("TracksSearchFTS") != std::string::npos && unsortedPlans.find("TEMP B-TREE") == std::string::npos &&
                                 std::ranges::count(unsortedPlans, '|') == 3 && unsortedPlans.find("| |") == std::string::npos &&
                                 !unsortedPlans.starts_with("|") && !unsortedPlans.ends_with("| "),
                    std::format("#143: a page of a view with no sort is read in its order, nothing is sorted ('{}')", unsortedPlans));
                const auto bpmDescendingPlan = planFor("bpm", true);
                report.check(bpmDescendingPlan.find("idx_tracks_bpm") != std::string::npos && bpmDescendingPlan.find("TEMP B-TREE") == std::string::npos,
                    std::format("#143: sorting by BPM descending walks its index backwards, the last key adds no sort ('{}')", bpmDescendingPlan));

                // #202: ties of a descending sort by rising track_id, except where an index walked backwards gives
                // them by falling track_id. Every index's columns sorted descending have to be walked without a sort,
                // or the list in addOrderByClause and the schema disagree.
                std::string indexedDescendingPlans;
                bool everyIndexWalked{true};
                for (const auto &sortBy : std::vector<std::vector<SortOrderInfo>>{{SortOrderInfo{"title", true}},
                         {SortOrderInfo{"artist_name", true}},
                         {SortOrderInfo{"album_title", true}},
                         {SortOrderInfo{"bpm", true}},
                         {SortOrderInfo{"album_id", true}},
                         {SortOrderInfo{"filesize_bytes", true}, SortOrderInfo{"duration", true}},
                         {SortOrderInfo{"date_added", true}}})
                {
                    const auto plan = planOfSort(sortBy);
                    everyIndexWalked =
                        everyIndexWalked && !plan.empty() && plan.find("USING INDEX") != std::string::npos && plan.find("TEMP B-TREE") == std::string::npos;
                    indexedDescendingPlans += std::format("{}: {}| ", sortBy.front().columnName, plan);
                }
                const auto titleDescending = orderOf({SortOrderInfo{"title", true}}, {});
                const auto playCountDescending = orderOf({SortOrderInfo{"play_count", true}}, {});
                const auto lastPlayedDescending = orderOf({SortOrderInfo{"last_played", true}}, {});
                const auto twoKeysDescending = orderOf({SortOrderInfo{"artist_name", false}, SortOrderInfo{"title", true}}, {});
                const auto statsDescending = orderOf({SortOrderInfo{"filesize_bytes", true}, SortOrderInfo{"duration", true}}, {});
                const auto sizeOnlyDescending = orderOf({SortOrderInfo{"filesize_bytes", true}}, {});
                const auto dateAddedDescending = orderOf({SortOrderInfo{"date_added", true}}, {});
                report.check(
                    everyIndexWalked && titleDescending == "title COLLATE NOCASE DESC, Tracks.track_id DESC" &&
                        playCountDescending == "play_count DESC, Tracks.track_id ASC" && lastPlayedDescending == "last_played DESC, Tracks.track_id ASC" &&
                        twoKeysDescending == "artist_name COLLATE NOCASE ASC, title COLLATE NOCASE DESC, Tracks.track_id ASC" &&
                        statsDescending == "filesize_bytes DESC, duration DESC, Tracks.track_id DESC" &&
                        sizeOnlyDescending == "filesize_bytes DESC, Tracks.track_id ASC" && dateAddedDescending == "date_added DESC, Tracks.track_id DESC",
                    std::format("#202: a descending sort orders its ties by falling track_id only where an index gives that order ('{}', '{}', "
                                "'{}', '{}', '{}', '{}', '{}'; {})",
                        titleDescending,
                        playCountDescending,
                        lastPlayedDescending,
                        twoKeysDescending,
                        statsDescending,
                        sizeOnlyDescending,
                        dateAddedDescending,
                        indexedDescendingPlans));
            }

            // --- A track query does not log its SQL at info level (#90) ---
            //
            // createSelectStatement built the whole statement text and logged it, and the search term and
            // parameter count with it, at info level for every query - every page of every view.
            {
                const auto previousLogger = spdlog::default_logger();
                auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                auto captureSinks = previousLogger->sinks();
                captureSinks.push_back(ring);
                auto capture = std::make_shared<spdlog::logger>("selftest-capture", captureSinks.begin(), captureSinks.end());
                capture->set_level(spdlog::level::info);
                spdlog::set_default_logger(capture);

                TrackQueryArgs args{};
                args.searchTerms = {"selftest"};
                args.sortBy = {SortOrderInfo{"title", false}};
                args.usePaging = true;
                std::vector<TrackInfo> page;
                const auto pageRead = theTrackLibrary.getTrackDatabase().getTracks(args, page);
                const int64_t matching = theTrackLibrary.getTrackDatabase().getTotalTrackCount(args);
                const bool counted = matching >= 0;

                spdlog::set_default_logger(previousLogger);
                spdlog::drop("selftest-capture");

                const auto lines = ring->last_formatted();
                const auto logged = std::ranges::count_if(lines,
                    [](const std::string &line)
                    {
                        return line.find("FTS5") != std::string::npos;
                    });
                report.check(pageRead.isOk() && counted && static_cast<int64_t>(page.size()) <= matching,
                    std::format("#90: a search page and its count both ran ({} rows of {} matching)", page.size(), matching));
                report.check(logged == 0, std::format("#90: and neither logs anything about its SQL at info level ({} lines)", logged));
            }

            // --- Rendering a cell logs nothing and gives the text the node gives for it (#142) ---
            //
            // getCellRenderInfo runs for every cell of every painted row. LibraryNode logged one info line per
            // row and VirtualFolderNode up to three, and LibraryNode looked the row's track up twice.
            {
                const auto previousLogger = spdlog::default_logger();
                auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                auto captureSinks = previousLogger->sinks();
                captureSinks.push_back(ring);
                auto capture = std::make_shared<spdlog::logger>("selftest-capture-142", captureSinks.begin(), captureSinks.end());
                capture->set_level(spdlog::level::info);

                int cells{0};
                int texts{0};
                int mismatches{0};
                int titles{0};
                const auto renderRows = [&](INavigationNode &node)
                {
                    int64_t rows = 0;
                    if (!node.prepareToShowData() || !node.getNumberOfRows(rows))
                    {
                        return int64_t{-1};
                    }
                    const auto columns = static_cast<ColumnIndex_t>(node.getColumns().size());
                    spdlog::set_default_logger(capture);
                    for (RowIndex_t row = 0; row < static_cast<RowIndex_t>(std::min<int64_t>(rows, 8)); ++row)
                    {
                        for (ColumnIndex_t column = 0; column < columns; ++column)
                        {
                            const auto info = node.getCellRenderInfo(row, column);
                            ++cells;
                            texts += info.text.empty() ? 0 : 1;
                            if (const auto trackId = node.getTrackIdForRow(row); column == 0 && trackId > 0)
                            {
                                // Column 0 is the title, which the database can confirm independently of the node.
                                const auto stored = theTrackLibrary.getTrackDatabase().getTrackById(trackId);
                                ++titles;
                                mismatches += stored.has_value() && stored->title == info.text ? 0 : 1;
                            }
                        }
                    }
                    spdlog::set_default_logger(previousLogger);
                    return rows;
                };

                INavigationNode *libraryNode = new LibraryNode{nullptr, "", "Library", "Libraries"};
                EnsureNodeIsReleased releaseLibraryNode{libraryNode};
                const auto libraryRows = renderRows(*libraryNode);
                int64_t folderRows = -1;
                if (const auto rootInfo = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId))
                {
                    INavigationNode *folderNode = new VirtualFolderNode{nullptr, *rootInfo};
                    EnsureNodeIsReleased releaseFolderNode{folderNode};
                    folderRows = renderRows(*folderNode);
                }
                // The folder of the library's first track, so that a folder view's track rows are rendered too.
                const int titlesBeforeTrackFolder = titles;
                int64_t trackFolderRows = -1;
                const auto firstTrack = theTrackLibrary.getTrackDatabase().getTrackById(libraryNode->getTrackIdForRow(0));
                if (const auto trackFolder = firstTrack ? theTrackLibrary.getFolderDatabase().getFolderById(firstTrack->folderId) : std::nullopt)
                {
                    INavigationNode *folderNode = new VirtualFolderNode{nullptr, *trackFolder};
                    EnsureNodeIsReleased releaseFolderNode{folderNode};
                    trackFolderRows = renderRows(*folderNode);
                }
                const int folderTitles = titles - titlesBeforeTrackFolder;
                spdlog::drop("selftest-capture-142");

                const auto lines = ring->last_formatted();
                const auto logged = std::ranges::count_if(lines,
                    [](const std::string &line)
                    {
                        return line.find("getCellRenderInfo") != std::string::npos;
                    });
                report.check(
                    libraryRows > 0 && folderRows > 0 && trackFolderRows > 0 && texts > 0 && titles > folderTitles && folderTitles > 0 && mismatches == 0,
                    std::format(
                        "#142: the cells of a library view and a folder view render, and a track row's title is the stored one ({} and {} rows, {} cells, "
                        "{} with text, {} titles compared, {} of them in a folder view of {} rows, {} that differ)",
                        libraryRows,
                        folderRows,
                        cells,
                        texts,
                        titles,
                        folderTitles,
                        trackFolderRows,
                        mismatches));
                report.check(logged == 0, std::format("#142: and rendering them logs nothing ({} lines)", logged));

                // --- The folder tree (#131) ---
                //
                // A folder node finds out whether it is online by asking for the library roots, once per folder
                // shown, and getAllRoots wrote two info lines and one per root each time; making a folder node
                // wrote another. And the folder overview asked which folders hold a match for the search and
                // dropped the answer, so it showed every root subdued while a search was active.
                {
                    auto ring131 = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                    auto sinks131 = previousLogger->sinks();
                    sinks131.push_back(ring131);
                    auto capture131 = std::make_shared<spdlog::logger>("selftest-capture-131", sinks131.begin(), sinks131.end());
                    capture131->set_level(spdlog::level::info);

                    size_t roots = 0;
                    bool made = false;
                    if (const auto rootInfo = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId))
                    {
                        spdlog::set_default_logger(capture131);
                        INavigationNode *folderNode = new VirtualFolderNode{nullptr, *rootInfo};
                        EnsureNodeIsReleased releaseFolderNode{folderNode};
                        std::ignore = folderNode->canExpand(); // asks for the roots, whatever it answers
                        made = true;
                        roots = theTrackLibrary.getLibraryRootManager().getAllRoots().size();
                        spdlog::set_default_logger(previousLogger);
                    }
                    spdlog::drop("selftest-capture-131");
                    const auto lines131 = ring131->last_formatted();
                    const auto logged131 = std::ranges::count_if(lines131,
                        [](const std::string &line)
                        {
                            return line.find("[info]") != std::string::npos &&
                                   (line.find("getAllRoots") != std::string::npos || line.find("Root ID") != std::string::npos ||
                                       line.find("VirtualFolderNode created") != std::string::npos);
                        });
                    report.check(roots > 0 && made && logged131 == 0,
                        std::format(
                            "#131: asking a folder node whether it can expand, and for the {} root(s), logs nothing at info ({} line(s))", roots, logged131));

                    // The overview's rows are the roots. With a search that matches a track under the root, the
                    // root is shown as usual; with one that matches nothing, subdued; with none, as usual.
                    // Through the interface: the overview keeps prepareToShowData to itself.
                    INavigationNode *overview = new VirtualFoldersOverview{nullptr};
                    EnsureNodeIsReleased releaseOverview{overview};
                    int64_t overviewRows = 0;
                    const bool overviewReady = overview->prepareToShowData() && overview->getNumberOfRows(overviewRows) && overviewRows > 0;
                    const auto stateWith = [&](const std::vector<std::string> &terms)
                    {
                        overview->setSearchTerms(terms);
                        return overview->getCellRenderInfo(0, 0).state;
                    };
                    const auto matching = firstTrack ? std::format("\"{}\"", firstTrack->title) : std::string{};
                    const auto withMatch = overviewReady && !matching.empty() ? stateWith({matching}) : RenderState::Inactive;
                    const auto withoutMatch = overviewReady ? stateWith({"zzqqxxnotatitle"}) : RenderState::Inactive;
                    const auto withoutSearch = overviewReady ? stateWith({}) : RenderState::Inactive;
                    report.check(
                        overviewReady && withMatch == RenderState::Accent && withoutMatch == RenderState::Subdued && withoutSearch == RenderState::Accent,
                        std::format("#131: the folder overview shows a root that holds a match as usual and one that holds none subdued (searching for {}: "
                                    "{}, for nothing that exists: {}, without a search: {}; {} row(s))",
                            matching,
                            static_cast<int>(withMatch),
                            static_cast<int>(withoutMatch),
                            static_cast<int>(withoutSearch),
                            overviewRows));

                    auto &connection131 = SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(theTrackLibrary.getTrackDatabase()));

                    // The search stays, the library changes under it: a track gets a title the search matches, as a
                    // scan or an edit would give it. The view is flushed then, and the overview has to ask again.
                    if (overviewReady && firstTrack)
                    {
                        const auto retitle = [&](const std::string &title)
                        {
                            SqliteStatement statement{connection131, "UPDATE Tracks SET title = ? WHERE track_id = ?"};
                            statement.addParam(title);
                            statement.addParam(firstTrack->trackId);
                            return statement.execute();
                        };
                        const auto before = stateWith({"qq131arrives"});
                        const bool retitled = retitle("qq131arrives");
                        const auto unflushed = overview->getCellRenderInfo(0, 0).state;
                        overview->refreshCache(true);
                        const auto flushed = overview->getCellRenderInfo(0, 0).state;
                        const bool restored = retitle(firstTrack->title);
                        overview->setSearchTerms({});
                        report.check(
                            retitled && restored && before == RenderState::Subdued && unflushed == RenderState::Subdued && flushed == RenderState::Accent,
                            std::format("#131: a track that comes to match a search that stays shows its root as usual once the view is flushed (before: {}, "
                                        "retitled, not flushed: {}, flushed: {})",
                                static_cast<int>(before),
                                static_cast<int>(unflushed),
                                static_cast<int>(flushed)));
                    }

                    // A folder node that outlives its folder: a scan that removes missing files prunes the folder
                    // while its view is shown, and flushes the view when it ends. The node then has no ".." row.
                    if (const auto rootInfo = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId))
                    {
                        auto &folders = theTrackLibrary.getFolderDatabase();
                        const auto goneId = folders.findOrCreateFolderByPath(std::filesystem::path{rootInfo->path} / "gone131");
                        const auto goneInfo = folders.getFolderById(goneId);
                        int64_t rowsWithFolder = -1;
                        int64_t rowsWithoutFolder = -1;
                        bool deleted = false;
                        if (goneInfo)
                        {
                            INavigationNode *goneNode = new VirtualFolderNode{nullptr, *goneInfo};
                            EnsureNodeIsReleased releaseGoneNode{goneNode};
                            std::ignore = goneNode->getNumberOfRows(rowsWithFolder);
                            {
                                SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                                statement.addParam(goneId);
                                deleted = statement.execute();
                            }
                            folders.invalidateCache();
                            goneNode->refreshCache(true);
                            std::ignore = goneNode->getNumberOfRows(rowsWithoutFolder);
                        }
                        report.check(goneInfo && deleted && rowsWithFolder == 1 && rowsWithoutFolder == 0,
                            std::format("#131: an empty folder below a root shows its parent row, and none once the folder is gone and the view is flushed "
                                        "({} row(s), then {})",
                                rowsWithFolder,
                                rowsWithoutFolder));
                    }

                    // What asking for the roots once per folder node costs, now that it logs nothing: 500 nodes
                    // made and asked whether they can expand, as when a folder with 500 subfolders is opened.
                    if (const auto rootInfo = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId))
                    {
                        const auto started = std::chrono::steady_clock::now();
                        for (int i = 0; i < 500; ++i)
                        {
                            INavigationNode *timedNode = new VirtualFolderNode{nullptr, *rootInfo};
                            EnsureNodeIsReleased releaseTimedNode{timedNode};
                            std::ignore = timedNode->canExpand();
                        }
                        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                        report.check(true, std::format("#131: (measurement) 500 folder nodes made and asked whether they can expand: {:.1f} ms", elapsed));
                    }

                    // --- A flushed folder view reads its folders and its matches again (#186, #187) ---
                    //
                    // A folder node read the folders below it once, and which of them hold a match only when the
                    // search terms were set. A scan changes both under a view that stays open.
                    const auto rootInfo186 = theTrackLibrary.getFolderDatabase().getFolderById(rootFolderId);
                    if (rootInfo186 && firstTrack)
                    {
                        auto &folders = theTrackLibrary.getFolderDatabase();
                        INavigationNode *rootNode = new VirtualFolderNode{nullptr, *rootInfo186};
                        EnsureNodeIsReleased releaseRootNode{rootNode};
                        const auto rowsOf = [&]()
                        {
                            int64_t rows = -1;
                            std::ignore = rootNode->getNumberOfRows(rows);
                            return rows;
                        };
                        // The row that shows the folder "kid186", or -1.
                        const auto kidRow = [&]()
                        {
                            const auto rows = rowsOf();
                            for (int64_t row = 0; row < rows; ++row)
                            {
                                if (rootNode->getCellRenderInfo(static_cast<RowIndex_t>(row), 0).text.ends_with("kid186"))
                                {
                                    return row;
                                }
                            }
                            return int64_t{-1};
                        };
                        const auto kidState = [&]()
                        {
                            const auto row = kidRow();
                            return row < 0 ? RenderState::Inactive : rootNode->getCellRenderInfo(static_cast<RowIndex_t>(row), 0).state;
                        };

                        // A search that matches nothing, so the rows are the folder rows only.
                        rootNode->setSearchTerms({"qq187arrives"});
                        const auto rowsBefore = rowsOf();
                        const auto kidId = folders.findOrCreateFolderByPath(std::filesystem::path{rootInfo186->path} / "kid186");
                        const auto rowsUnflushed = rowsOf();
                        rootNode->refreshCache(true);
                        const auto rowsFlushed = rowsOf();
                        report.check(kidId > 0 && rowsBefore >= 0 && rowsUnflushed == rowsBefore && rowsFlushed == rowsBefore + 1 && kidRow() >= 0,
                            std::format("#186: a folder that arrives below an open folder view has its row once the view is flushed ({} row(s), not flushed: "
                                        "{}, flushed: {}, its row: {})",
                                rowsBefore,
                                rowsUnflushed,
                                rowsFlushed,
                                kidRow()));

                        // A track comes to match the search in that folder, as when a scan finds it there.
                        const auto place = [&](const std::string &title, FolderId folderId)
                        {
                            SqliteStatement statement{connection131, "UPDATE Tracks SET title = ?, folder_id = ? WHERE track_id = ?"};
                            statement.addParam(title);
                            statement.addParam(folderId);
                            statement.addParam(firstTrack->trackId);
                            return statement.execute();
                        };
                        const auto stateBefore = kidState();
                        const bool placed = place("qq187arrives", kidId);
                        const auto stateUnflushed = kidState();
                        rootNode->refreshCache(true);
                        const auto stateFlushed = kidState();
                        const bool putBack = place(firstTrack->title, firstTrack->folderId);
                        report.check(placed && putBack && stateBefore == RenderState::Subdued && stateUnflushed == RenderState::Subdued &&
                                         stateFlushed == RenderState::Accent,
                            std::format("#187: a child folder that comes to hold a match for a search that stays is shown as usual once the view is flushed "
                                        "(before: {}, not flushed: {}, flushed: {})",
                                static_cast<int>(stateBefore),
                                static_cast<int>(stateUnflushed),
                                static_cast<int>(stateFlushed)));

                        // And the folder goes again.
                        bool deleted = false;
                        {
                            SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                            statement.addParam(kidId);
                            deleted = statement.execute();
                        }
                        folders.invalidateCache();
                        rootNode->refreshCache(true);
                        const auto rowsAfter = rowsOf();
                        report.check(deleted && rowsAfter == rowsBefore && kidRow() < 0,
                            std::format("#186: and a folder that goes loses its row ({} row(s), before it arrived: {})", rowsAfter, rowsBefore));

                        // The overview's rows are the library roots. One is added and removed, as in the dialog
                        // that manages them; the overview is flushed when that dialog closes.
                        auto &rootManager = theTrackLibrary.getLibraryRootManager();
                        const auto overviewRowsOf = [&]()
                        {
                            int64_t rows = -1;
                            std::ignore = overview->getNumberOfRows(rows);
                            return rows;
                        };
                        const auto extraPath = std::filesystem::path{rootInfo186->path}.parent_path() / "root186";
                        const auto rootsBefore = overviewRowsOf();
                        const auto added = rootManager.addRoot(pathToString(extraPath));
                        const auto rootsUnflushed = overviewRowsOf();
                        overview->refreshCache(true);
                        const auto rootsFlushed = overviewRowsOf();
                        const bool removed = added && rootManager.removeRoot(added->id);
                        overview->refreshCache(true);
                        const auto rootsAfter = overviewRowsOf();
                        // The overview made a folder row for the root it showed; the library is left as it was.
                        {
                            SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                            statement.addParam(folders.findOrCreateFolderByPath(extraPath));
                            std::ignore = statement.execute();
                        }
                        folders.invalidateCache();
                        report.check(added && removed && rootsBefore > 0 && rootsUnflushed == rootsBefore && rootsFlushed == rootsBefore + 1 &&
                                         rootsAfter == rootsBefore,
                            std::format("#186: the folder overview shows a root that is added, and not one that is removed, once it is flushed ({} row(s), "
                                        "added and not flushed: {}, flushed: {}, removed and flushed: {})",
                                rootsBefore,
                                rootsUnflushed,
                                rootsFlushed,
                                rootsAfter));

                        // The sidebar: an open Folders branch shows the roots there are after the dialog that manages
                        // them closes, and keeps open what was open in it and selected what was selected (#188). The
                        // tree items were updated from the children they already had, so a root that was added did
                        // not appear until Folders was closed and opened again.
                        {
                            const auto kid188Id = folders.findOrCreateFolderByPath(std::filesystem::path{rootInfo186->path} / "nav188");
                            folders.invalidateCache();
                            // As the app does at startup: an offline root's folder does not expand. The fixture's root is on disk.
                            rootManager.refreshRootStatuses();
                            ui::NavigationPanelComponent panel;
                            int selectionsSent = 0;
                            panel.m_onNodeSelected = [&selectionsSent](INavigationNode *node)
                            {
                                ++selectionsSent;
                                if (node)
                                {
                                    node->release(REFCOUNT_DEBUG_ARGS);
                                }
                            };
                            INavigationNode *navRoot = new RootNode{};
                            EnsureNodeIsReleased releaseNavRoot{navRoot};
                            const bool rooted = panel.setRootNode(navRoot);
                            // The sub-item of `item` whose node passes `matches`, or null.
                            const auto childOf = [](juce::TreeViewItem *item, const auto &matches) -> ui::NavTreeViewItem *
                            {
                                for (int i = 0; item && i < item->getNumSubItems(); ++i)
                                {
                                    if (auto *child = dynamic_cast<ui::NavTreeViewItem *>(item->getSubItem(i)); child && matches(child->getNode()))
                                    {
                                        return child;
                                    }
                                }
                                return nullptr;
                            };
                            const auto isFolder = [](FolderId id)
                            {
                                return [id](INavigationNode *node)
                                {
                                    return dynamic_cast<VirtualFolderNode *>(node) && node->getUniqueId() == id;
                                };
                            };
                            auto *foldersItem = childOf(panel.getTreeView().getRootItem(),
                                [](INavigationNode *node)
                                {
                                    return dynamic_cast<VirtualFoldersOverview *>(node) != nullptr;
                                });
                            if (foldersItem)
                            {
                                foldersItem->setOpen(true);
                            }
                            // The folder the data view shows, held as MainComponent holds its current node.
                            INavigationNode *activeNode = nullptr;
                            if (auto *rootItem = childOf(foldersItem, isFolder(rootFolderId)))
                            {
                                rootItem->setOpen(true);
                                if (auto *kidItem = childOf(rootItem, isFolder(kid188Id)))
                                {
                                    kidItem->setSelected(true, true, juce::dontSendNotification);
                                    activeNode = kidItem->getNode();
                                    activeNode->retain(REFCOUNT_DEBUG_ARGS);
                                }
                            }
                            // The other top-level branches, opened, and the items they hold: a library refresh leaves them.
                            std::vector<juce::TreeViewItem *> otherItems;
                            const auto otherItemsNow = [&]()
                            {
                                std::vector<juce::TreeViewItem *> items;
                                auto *top = panel.getTreeView().getRootItem();
                                for (int i = 0; top && i < top->getNumSubItems(); ++i)
                                {
                                    if (auto *item = top->getSubItem(i); item != foldersItem)
                                    {
                                        for (int k = 0; k < item->getNumSubItems(); ++k)
                                        {
                                            items.push_back(item->getSubItem(k));
                                        }
                                    }
                                }
                                return items;
                            };
                            for (int i = 0; panel.getTreeView().getRootItem() && i < panel.getTreeView().getRootItem()->getNumSubItems(); ++i)
                            {
                                if (auto *item = panel.getTreeView().getRootItem()->getSubItem(i); item != foldersItem)
                                {
                                    item->setOpen(true);
                                }
                            }
                            otherItems = otherItemsNow();
                            // Whether the root folder is open and the folder below it selected, in the items there are now.
                            const auto keptOpenAndSelected = [&]()
                            {
                                auto *rootItem = childOf(foldersItem, isFolder(rootFolderId));
                                auto *selected = dynamic_cast<ui::NavTreeViewItem *>(panel.getTreeView().getSelectedItem(0));
                                return rootItem && rootItem->isOpen() && selected && selected->getParentItem() == rootItem &&
                                       isFolder(kid188Id)(selected->getNode());
                            };
                            // What the check sees, for its message: the root folder's item, whether it is open, and what is selected.
                            const auto describeTree = [&]()
                            {
                                auto *rootItem = childOf(foldersItem, isFolder(rootFolderId));
                                auto *selected = dynamic_cast<ui::NavTreeViewItem *>(panel.getTreeView().getSelectedItem(0));
                                return std::format("root folder item: {}, online: {}, {} child folder(s), open: {}, {} sub-item(s), selected: '{}'",
                                    rootItem != nullptr,
                                    rootItem && rootItem->getNode()->isOnline(),
                                    folders.getChildFolders(rootFolderId).size(),
                                    rootItem && rootItem->isOpen(),
                                    rootItem ? rootItem->getNumSubItems() : -1,
                                    selected && selected->getNode() ? selected->getNode()->getName() : std::string{});
                            };
                            const bool setUp = rooted && foldersItem && keptOpenAndSelected();
                            const auto setUpTree = describeTree();
                            const auto rootItemsBefore = foldersItem ? foldersItem->getNumSubItems() : -1;

                            const auto extra188 = std::filesystem::path{rootInfo186->path}.parent_path() / "root188";
                            const auto added188 = rootManager.addRoot(pathToString(extra188));
                            panel.refreshAfterLibraryChange();
                            const auto rootItemsAdded = foldersItem ? foldersItem->getNumSubItems() : -1;
                            const bool keptAfterAdd = keptOpenAndSelected();
                            const auto afterAddTree = describeTree();
                            const bool removed188 = added188 && rootManager.removeRoot(added188->id);
                            panel.refreshAfterLibraryChange();
                            const auto rootItemsRemoved = foldersItem ? foldersItem->getNumSubItems() : -1;
                            const bool keptAfterRemove = keptOpenAndSelected();
                            // The root folder closed with the folder selected in it: it stays closed, and the folder
                            // stays selected. Finding the selected item opens the items on the way to it.
                            bool keptClosed = false;
                            if (auto *rootItem = childOf(foldersItem, isFolder(rootFolderId)))
                            {
                                rootItem->setOpen(false);
                                panel.refreshAfterLibraryChange();
                                auto *rootAfter = childOf(foldersItem, isFolder(rootFolderId));
                                auto *selected = dynamic_cast<ui::NavTreeViewItem *>(panel.getTreeView().getSelectedItem(0));
                                keptClosed = rootAfter && !rootAfter->isOpen() && selected && selected->getParentItem() == rootAfter &&
                                             isFolder(kid188Id)(selected->getNode());
                            }

                            // Every root removed, as in the dialog: Folders stays open with nothing in it, and shows the
                            // roots again when they are added back, without being opened again.
                            const auto roots188 = rootManager.getAllRoots();
                            bool allRemoved = !roots188.empty();
                            for (const auto &root : roots188)
                            {
                                allRemoved = rootManager.removeRoot(root.id) && allRemoved;
                            }
                            panel.refreshAfterLibraryChange();
                            const bool openWhenEmpty = foldersItem && foldersItem->isOpen() && foldersItem->getNumSubItems() == 0;
                            bool allAdded = true;
                            for (const auto &root : roots188)
                            {
                                const auto again = rootManager.addRoot(root.path);
                                allAdded = again.has_value() && allAdded;
                                if (again && root.lastScanned)
                                {
                                    std::ignore = rootManager.updateScanStats(again->id, root.lastScanned);
                                }
                            }
                            rootManager.refreshRootStatuses();
                            panel.refreshAfterLibraryChange();
                            const auto rootItemsReadded = foldersItem ? foldersItem->getNumSubItems() : -1;

                            // The folder the data view still shows, whose tree items have all been rebuilt: its ".." row
                            // reads its parent folder's node, which the tree no longer holds.
                            std::string upTo;
                            int64_t upRows = -1;
                            bool upSelected = false;
                            if (activeNode)
                            {
                                auto up = activeNode->onRowActivated(0);
                                if (up.type == RowActivationResultType::NavigateToNode && up.newNode)
                                {
                                    // The handoff DataViewComponent::cellDoubleClicked makes through navigateToNode:
                                    // handleNodeSelection takes the reference ".." returned and releases the node it
                                    // showed, which may be the parent's only other owner; nothing else releases it.
                                    activeNode->release(REFCOUNT_DEBUG_ARGS);
                                    activeNode = up.newNode;
                                    // handleNodeSelection then has the sidebar select it, and the data view shows it.
                                    panel.selectNode(activeNode);
                                    auto *selected = dynamic_cast<ui::NavTreeViewItem *>(panel.getTreeView().getSelectedItem(0));
                                    upSelected = selected && selected == childOf(foldersItem, isFolder(rootFolderId));
                                    upTo = activeNode->getName();
                                    std::ignore = activeNode->getNumberOfRows(upRows);
                                }
                            }
                            if (activeNode)
                            {
                                activeNode->release(REFCOUNT_DEBUG_ARGS);
                            }
                            const bool othersKept = otherItemsNow() == otherItems;

                            for (const auto id : {folders.findOrCreateFolderByPath(extra188), kid188Id})
                            {
                                SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                                statement.addParam(id);
                                std::ignore = statement.execute();
                            }
                            folders.invalidateCache();

                            report.check(setUp && added188 && removed188 && rootItemsAdded == rootItemsBefore + 1 && rootItemsRemoved == rootItemsBefore,
                                std::format("#188: an open Folders branch in the sidebar shows a library root that is added, and not one that is removed "
                                            "(set up: {} ({}), {} root item(s), added: {}, removed: {})",
                                    setUp,
                                    setUpTree,
                                    rootItemsBefore,
                                    rootItemsAdded,
                                    rootItemsRemoved));
                            report.check(setUp && keptAfterAdd && keptAfterRemove && keptClosed && selectionsSent == 0,
                                std::format("#188: and keeps the open root folder open and the folder selected in it, without telling the data view "
                                            "(after the add: {} ({}), after the removal: {}, closed and kept closed: {}, selections sent: {})",
                                    keptAfterAdd,
                                    afterAddTree,
                                    keptAfterRemove,
                                    keptClosed,
                                    selectionsSent));
                            report.check(allRemoved && openWhenEmpty && allAdded && rootItemsReadded == rootItemsBefore,
                                std::format("#188: with every root removed Folders stays open and empty, and shows them again when they are added back "
                                            "(open and empty: {}, {} root item(s) again)",
                                    openWhenEmpty,
                                    rootItemsReadded));
                            report.check(upTo == rootInfo186->name && upRows > 0 && upSelected,
                                std::format("#188: the folder the data view shows goes up to its parent after its tree items were rebuilt, "
                                            "and the sidebar selects the parent (went to '{}', expected '{}', {} row(s), selected: {})",
                                    upTo,
                                    rootInfo186->name,
                                    upRows,
                                    upSelected));
                            report.check(
                                othersKept, std::format("#188: and the other open branches of the sidebar keep their items ({} item(s))", otherItems.size()));
                        }

                        // Starting a track in a view sorted by what playing changes reads the track rows again, and the
                        // view keeps its selection by index after that re-read (owner's decision on #186). A folder that
                        // has arrived meanwhile, as during a running scan, must not take a row then: it would shift the
                        // kept index onto another row, possibly a folder's.
                        const bool sorted = rootNode->setSortOrder({SortOrderInfo{"last_played", true}});
                        const auto rowsSorted = rowsOf();
                        const auto arrivedId = folders.findOrCreateFolderByPath(std::filesystem::path{rootInfo186->path} / "played186");
                        const bool reread = rootNode->refreshAfterTrackPlayed(firstTrack->trackId);
                        const auto rowsPlayed = rowsOf();
                        rootNode->refreshCache(true);
                        const auto rowsScanned = rowsOf();
                        {
                            SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                            statement.addParam(arrivedId);
                            std::ignore = statement.execute();
                        }
                        folders.invalidateCache();
                        std::ignore = rootNode->setSortOrder({});
                        rootNode->refreshCache(true);
                        report.check(sorted && arrivedId > 0 && reread && rowsPlayed == rowsSorted && rowsScanned == rowsSorted + 1,
                            std::format("#186: the re-read after a track starts leaves the folder rows as they were, so the kept selection does not "
                                        "shift ({} row(s), after the track started: {}, re-read: {}, after the flush that ends a scan: {})",
                                rowsSorted,
                                rowsPlayed,
                                reread,
                                rowsScanned));
                        // The data view keeps its selection by row index, and Delete acts on the selection: a folder row
                        // that arrives above the tracks would leave the selected index on another track. A refresh drops
                        // the selection unless its caller says to keep it (#186). DataViewComponent needs a MainComponent,
                        // which the self test does not have; refreshView hands the rows part to ui::refreshRows, run
                        // here against a real TableListBox.
                        if (const auto trackFolder = folders.getFolderById(firstTrack->folderId))
                        {
                            INavigationNode *tracksNode = new VirtualFolderNode{nullptr, *trackFolder};
                            EnsureNodeIsReleased releaseTracksNode{tracksNode};
                            struct NodeRows : juce::TableListBoxModel
                            {
                                INavigationNode *node{nullptr};
                                int getNumRows() override
                                {
                                    int64_t rows = 0;
                                    return node->getNumberOfRows(rows) ? static_cast<int>(rows) : 0;
                                }
                                void paintRowBackground(juce::Graphics &, int, int, int, bool) override
                                {
                                }
                                void paintCell(juce::Graphics &, int, int, int, int, bool) override
                                {
                                }
                            };
                            NodeRows nodeRows;
                            nodeRows.node = tracksNode;
                            juce::TableListBox list{{}, &nodeRows};
                            list.getHeader().addColumn("Title", 1, 200);
                            list.setMultipleSelectionEnabled(true);
                            list.setSize(400, 300);
                            list.updateContent();

                            int trackRow = -1;
                            for (int row = 0; row < nodeRows.getNumRows() && trackRow < 0; ++row)
                            {
                                trackRow = tracksNode->getTrackIdForRow(static_cast<RowIndex_t>(row)) > 0 ? row : -1;
                            }
                            const auto trackId = trackRow >= 0 ? tracksNode->getTrackIdForRow(static_cast<RowIndex_t>(trackRow)) : TrackId{0};
                            // Selects the track's row, makes the change, refreshes as refreshView does, and returns the
                            // rows selected after.
                            const auto selectedAfter = [&](bool flush, ui::SelectionOnRefresh selection, const auto &change)
                            {
                                list.selectRow(trackRow);
                                change();
                                ui::refreshRows(tracksNode, list, flush, selection);
                                std::vector<int> rows;
                                const auto selected = list.getSelectedRows();
                                for (int i = 0; i < selected.size(); ++i)
                                {
                                    rows.push_back(selected[i]);
                                }
                                return rows;
                            };

                            // A folder arrives above the tracks, and the view is flushed, as after a scan.
                            FolderId aboveId = -1;
                            const auto afterArrival = selectedAfter(true,
                                ui::SelectionOnRefresh::Drop,
                                [&]()
                                {
                                    aboveId = folders.findOrCreateFolderByPath(std::filesystem::path{trackFolder->path} / "above186");
                                });
                            const auto nowAtRow = tracksNode->getTrackIdForRow(static_cast<RowIndex_t>(trackRow));
                            const auto trackMovedDown = tracksNode->getTrackIdForRow(static_cast<RowIndex_t>(trackRow + 1)) == trackId;
                            {
                                SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                                statement.addParam(aboveId);
                                std::ignore = statement.execute();
                            }
                            folders.invalidateCache();
                            ui::refreshRows(tracksNode, list, true, ui::SelectionOnRefresh::Drop);

                            // A refresh without a flush, as for a filter or a sort, drops it too.
                            const auto afterUnflushed = selectedAfter(false, ui::SelectionOnRefresh::Drop, []() {});
                            // A caller that keeps it: the selected-tracks shuffle, and the re-read after a track starts.
                            const auto afterKept = selectedAfter(true, ui::SelectionOnRefresh::Keep, []() {});
                            list.deselectAllRows();

                            report.check(trackRow >= 0 && trackId > 0 && aboveId > 0 && nowAtRow != trackId && trackMovedDown && afterArrival.empty(),
                                std::format("#186: a folder that arrives above the selected track moves it down a row, and the flush drops "
                                            "the selection instead of leaving it on another object (track {} at row {}, row {} shows object {} now, "
                                            "moved down: {}; {} row(s) still selected)",
                                    trackId,
                                    trackRow,
                                    trackRow,
                                    nowAtRow,
                                    trackMovedDown,
                                    afterArrival.size()));
                            report.check(afterUnflushed.empty(),
                                std::format("#186: a refresh without a flush drops the selection as well ({} row(s) still selected)", afterUnflushed.size()));
                            report.check(afterKept == std::vector<int>{trackRow},
                                std::format("#186: a refresh told to keep the selection keeps it on the same row ({} row(s) selected, the first: {})",
                                    afterKept.size(),
                                    afterKept.empty() ? -1 : afterKept.front()));
                        }
                    }

                    // Which root a folder belongs to (#185). Two roots, the name of one the beginning of the
                    // other's: 'Music' is not on disk and so offline, 'Music2' is there. A folder node took the
                    // status of the first root whose path its own began with, and the roots come sorted by path.
                    // 'Music3' is there too and is stored with a separator at its end.
                    {
                        auto &folders = theTrackLibrary.getFolderDatabase();
                        auto &rootManager = theTrackLibrary.getLibraryRootManager();
                        const auto countOf = [&](const char *sql)
                        {
                            SqliteStatement statement{connection131, sql};
                            return statement.getNextResult() ? statement.getInt64(0) : int64_t{-1};
                        };
                        const auto tracksBefore = countOf("SELECT COUNT(*) FROM Tracks");
                        const auto foldersBefore = countOf("SELECT COUNT(*) FROM Folders");

                        const auto base185 = selfTestRoot / "roots185";
                        std::error_code made185;
                        std::filesystem::create_directories(base185 / "Music2" / "Sub", made185);
                        std::filesystem::create_directories(base185 / "Music3" / "Sub", made185);
                        const auto offlineRoot = rootManager.addRoot(pathToString(base185 / "Music"));
                        const auto onlineRoot = rootManager.addRoot(pathToString(base185 / "Music2"));
                        const auto trailingRoot =
                            rootManager.addRoot(pathToString(base185 / "Music3") + static_cast<char>(std::filesystem::path::preferred_separator));
                        // And one whose name is not ASCII, scanned while the app had its UTF-8 locale.
                        const auto utf8Dir = base185 / pathFromString("M\xC3\xBCsic");
                        std::filesystem::create_directories(utf8Dir / "Sub", made185);
                        const auto utf8Root = rootManager.addRoot(pathToString(utf8Dir));
                        // And a pair: 'Copy(c)' with the copyright sign, not on disk, and the folder whose name is
                        // what the first one's reads as in code page 1252, on disk. The first sorts first.
                        const auto aliasedDir = base185 / pathFromString("Copy\xC2\xA9");
                        const auto aliasDir = base185 / pathFromString("Copy\xC3\x82\xC2\xA9");
                        std::filesystem::create_directories(aliasDir / "Sub", made185);
                        const auto aliasedRoot = rootManager.addRoot(pathToString(aliasedDir));
                        const auto aliasRoot = rootManager.addRoot(pathToString(aliasDir));
                        rootManager.refreshRootStatuses();

                        // Every folder made here, so that exactly these are removed again.
                        std::vector<FolderId> made;
                        const auto folderFor = [&](const std::filesystem::path &path)
                        {
                            const auto id = folders.findOrCreateFolderByPath(path);
                            if (id > 0 && std::ranges::find(made, id) == made.end())
                            {
                                made.push_back(id);
                            }
                            return id;
                        };
                        const auto onlineOf = [&](FolderId id)
                        {
                            const auto info = folders.getFolderById(id);
                            if (!info)
                            {
                                return -1;
                            }
                            INavigationNode *node = new VirtualFolderNode{nullptr, *info};
                            EnsureNodeIsReleased releaseNode{node};
                            return node->isOnline() ? 1 : 0;
                        };
                        // Parents first: a folder made on the way to another is not in the list otherwise.
                        const int aboveBoth = onlineOf(folderFor(base185));
                        const int offlineItself = onlineOf(folderFor(base185 / "Music"));
                        const int underOffline = onlineOf(folderFor(base185 / "Music" / "Sub"));
                        const int onlineItself = onlineOf(folderFor(base185 / "Music2"));
                        const int underOnline = onlineOf(folderFor(base185 / "Music2" / "Sub"));
                        const int trailingItself = onlineOf(folderFor(base185 / "Music3"));
                        const int underTrailing = onlineOf(folderFor(base185 / "Music3" / "Sub"));
                        report.check(!made185 && offlineRoot && onlineRoot && underOffline == 0 && offlineItself == 0 && underOnline == 1 &&
                                         onlineItself == 1 && aboveBoth == 0,
                            std::format("#185: a folder takes the online status of the root it is below, not of one whose name its root's begins with "
                                        "(below the offline 'Music': {}, 'Music' itself: {}, below the online 'Music2': {}, 'Music2' itself: {}, above "
                                        "both: {}; 1 online, 0 offline)",
                                underOffline,
                                offlineItself,
                                underOnline,
                                onlineItself,
                                aboveBoth));
                        report.check(trailingRoot && trailingItself == 1 && underTrailing == 1,
                            std::format("#185: a root stored with a separator at its end has its folders (stored as '{}'; the folder itself: {}, a folder "
                                        "below it: {})",
                                trailingRoot ? trailingRoot->path : std::string{},
                                trailingItself,
                                underTrailing));

                        // The rows of that root were written with the UTF-8 locale. A later launch that could not
                        // set it reads the stored root path in another code page; the folders are still below
                        // their root.
                        const auto utf8Itself = folderFor(utf8Dir);
                        const auto utf8Sub = folderFor(utf8Dir / "Sub");
                        const int underUtf8 = onlineOf(utf8Sub);
                        int underUtf8Fallback = -1;
                        bool readingsDiffer = false;
                        {
                            const ScopedCTypeLocale notUtf8{"C"};
                            readingsDiffer = utf8Root && std::filesystem::path{utf8Root->path} != pathFromString(utf8Root->path);
                            underUtf8Fallback = onlineOf(utf8Sub);
                        }
                        report.check(utf8Root && utf8Itself > 0 && underUtf8 == 1 && underUtf8Fallback == 1,
                            std::format("#191: a folder below a root with a name that is not ASCII is online, and still is in a process that reads the "
                                        "stored path in another code page ({} and {}; the two readings differ here: {})",
                                underUtf8,
                                underUtf8Fallback,
                                readingsDiffer));

                        // The pair, in that process: the offline root's path reads as the online root's name there,
                        // and the online root's folders are still the online root's.
                        const auto aliasItself = folderFor(aliasDir);
                        const auto aliasSub = folderFor(aliasDir / "Sub");
                        int underAliasFallback = -1;
                        bool readsAsOther = false;
                        {
                            const ScopedCTypeLocale notUtf8{"C"};
                            readsAsOther = aliasedRoot && aliasRoot && std::filesystem::path{aliasedRoot->path} == pathFromString(aliasRoot->path);
                            underAliasFallback = onlineOf(aliasSub);
                        }
                        report.check(aliasedRoot && aliasRoot && aliasItself > 0 && underAliasFallback == 1,
                            std::format("#191: a root keeps its folders when another root's path reads as its name in the other code page ({}; the "
                                        "offline root's path reads as the online root's here: {})",
                                underAliasFallback,
                                readsAsOther));

                        // A root whose stored path cannot be made into a path at all: bytes that are not valid in
                        // the encoding they are read in, which makes the conversion throw. The folders of the other
                        // roots are still found. (On macOS a path is its bytes and nothing throws.)
                        const auto unreadableRoot =
                            rootManager.addRoot(pathToString(base185) + static_cast<char>(std::filesystem::path::preferred_separator) + "Bad\xFF\xFE");
                        rootManager.refreshRootStatuses();
                        bool conversionThrows = false;
                        try
                        {
                            std::ignore = libraryRootFolderPath(unreadableRoot ? unreadableRoot->path : std::string{});
                        }
                        catch (const std::system_error &)
                        {
                            conversionThrows = true;
                        }
                        const int withUnreadableRoot = onlineOf(utf8Sub);
                        const int offlineWithUnreadableRoot = onlineOf(folderFor(base185 / "Music" / "Sub"));
                        report.check(unreadableRoot && withUnreadableRoot == 1 && offlineWithUnreadableRoot == 0,
                            std::format("#191: a root whose stored path cannot be made into a path does not stop the lookup for the other roots (a folder "
                                        "below an online root: {}, below an offline one: {}; the conversion throws here: {})",
                                withUnreadableRoot,
                                offlineWithUnreadableRoot,
                                conversionThrows));

                        // Windows 10 1803 is the minimum, because its C runtime is the first with UTF-8 locales, and
                        // startup refuses to go on when setting one fails (#192). A locale the runtime does not have is
                        // reported and leaves the global locale as it was; the one startup sets is there. Setting it
                        // again changes nothing for the rest of the run: startup set the same one.
                        // What the locale is for: on Windows a narrow string becomes a path in the C locale's code
                        // page, and with the locale startup set that is UTF-8. Checked before anything here changes it.
                        const std::string utf8Name{"Bj\xC3\xB6rk"};
                        const auto convertedName = std::filesystem::path{utf8Name};
#ifdef _WIN32
                        const bool pathReadAsUtf8 = convertedName.wstring() == std::wstring{L"Bj\u00F6rk"};
                        constexpr bool utf8LocaleRequired = true;
#else
                        const bool pathReadAsUtf8 = convertedName.string() == utf8Name;
                        constexpr bool utf8LocaleRequired = false;
#endif
                        const auto localeBefore = std::locale{}.name();
                        const auto missingLocale = setGlobalLocale("xx_NOLOCALE.192");
                        const auto localeAfterMissing = std::locale{}.name();
                        const auto utf8Locale = setGlobalLocale("en_US.UTF-8");
                        const auto localeAfterUtf8 = std::locale{}.name();
                        report.check(pathReadAsUtf8,
                            std::format("#192: a stored UTF-8 name becomes the path it names, in the locale startup set (locale '{}')", localeBefore));
                        report.check(missingLocale.has_value() && localeAfterMissing == localeBefore &&
                                         (!utf8LocaleRequired || (!utf8Locale && localeAfterUtf8.find("UTF-8") != std::string::npos)),
                            std::format("#192: a locale the runtime lacks is reported and changes nothing, and the UTF-8 locale startup needs is set "
                                        "(missing: '{}', locale before '{}', after '{}'; UTF-8: {}, locale after '{}')",
                                missingLocale.value_or("no error"),
                                localeBefore,
                                localeAfterMissing,
                                utf8Locale.value_or("set"),
                                localeAfterUtf8));

                        // Two folders of a damaged database that name each other as parent, below no root. The
                        // walk has to end.
                        const auto loopOuter = folderFor(base185 / "Loop");
                        const auto loopInner = folderFor(base185 / "Loop" / "Inner");
                        const auto outerBefore = folders.getFolderById(loopOuter);
                        const auto reparent = [&](FolderId folder, FolderId parent)
                        {
                            SqliteStatement statement{connection131, "UPDATE Folders SET parent_id = ? WHERE folder_id = ?"};
                            statement.addParam(parent);
                            statement.addParam(folder);
                            const bool done = statement.execute();
                            folders.invalidateCache();
                            return done;
                        };
                        const bool looped = outerBefore && reparent(loopOuter, loopInner);
                        const auto innerInLoop = looped ? folders.getFolderById(loopInner) : std::nullopt;
                        const bool parentsLoop = innerInLoop && innerInLoop->parentId == loopOuter;
                        const int inLoop = looped ? onlineOf(loopInner) : -1;
                        // The same loop for the ancestor lookup navigation and search use (#190).
                        const auto loopParents = looped ? folders.getParentSet(loopInner) : std::unordered_set<FolderId>{};
                        const bool unlooped = looped && reparent(loopOuter, outerBefore->parentId);
                        report.check(looped && unlooped && parentsLoop && inLoop == 0,
                            std::format("#185: two folders that name each other as parent are offline, and asking ends (the folder cache hands out the "
                                        "looping row: {}, answer: {})",
                                parentsLoop,
                                inLoop));
                        report.check(looped && loopParents.size() == 2 && loopParents.contains(loopInner) && loopParents.contains(loopOuter),
                            std::format("#190: and asking for the parents of one of them ends, with the two of them ({} folder(s))", loopParents.size()));

                        // Away again: the roots, and the folders made here and no others.
                        const bool removed = offlineRoot && onlineRoot && trailingRoot && utf8Root && rootManager.removeRoot(offlineRoot->id) &&
                                             rootManager.removeRoot(onlineRoot->id) && rootManager.removeRoot(trailingRoot->id) &&
                                             rootManager.removeRoot(utf8Root->id) && aliasedRoot && aliasRoot && rootManager.removeRoot(aliasedRoot->id) &&
                                             rootManager.removeRoot(aliasRoot->id) && unreadableRoot && rootManager.removeRoot(unreadableRoot->id);
                        rootManager.refreshRootStatuses();
                        bool cleared = true;
                        for (const auto id : made | std::views::reverse)
                        {
                            SqliteStatement statement{connection131, "DELETE FROM Folders WHERE folder_id = ?"};
                            statement.addParam(id);
                            cleared = statement.execute() && cleared;
                        }
                        folders.invalidateCache();
                        const auto tracksAfter = countOf("SELECT COUNT(*) FROM Tracks");
                        const auto foldersAfter = countOf("SELECT COUNT(*) FROM Folders");
                        report.check(removed && cleared && made.size() == 13 && tracksAfter == tracksBefore && foldersAfter == foldersBefore &&
                                         folders.getFolderById(rootFolderId).has_value(),
                            std::format("#185: the check leaves the library as it found it ({} folder(s) made and removed; tracks {} then {}, folders {} then "
                                        "{})",
                                made.size(),
                                tracksBefore,
                                tracksAfter,
                                foldersBefore,
                                foldersAfter));
                    }
                }

                // --- The file check writes its changes in batches, and progress reports do not queue up (#140) ---
                //
                // MissingFileCheckTask committed every changed flag on its own, and TaskDialog posted a message to
                // the message thread for every progress report, one per track.
                {
                    auto &tracks140 = dynamic_cast<SqliteTrackDatabase &>(theTrackLibrary.getTrackDatabase());
                    auto &connection140 = SqliteDatabaseTestAccess::connectionOf(tracks140);
                    const auto flaggedTracks = [&]()
                    {
                        SqliteStatement statement{connection140, "SELECT COUNT(*) FROM Tracks WHERE is_missing = 1"};
                        return statement.getNextResult() ? statement.getInt64(0) : int64_t{-1};
                    };
                    TrackQueryArgs allArgs;
                    allArgs.usePaging = false;
                    const auto library140 = theTrackLibrary.getTracks(allArgs);
                    const auto flaggedBefore = flaggedTracks();

                    using background_tasks::MissingFileCheckTask;
                    struct Outcome
                    {
                        bool completed{false};
                        bool success{false};
                        std::string message;
                        int commits{0};
                        int64_t updates{0};
                        int progressReports{0};
                    };
                    // Runs the task as TaskDialog does, on this thread. cancelAfter: the progress report after
                    // which the cancel flag is set, or -1.
                    const auto check = [&](std::vector<MissingFileCheckTask::WorkItem> items, int cancelAfter = -1)
                    {
                        Outcome outcome;
                        std::atomic<bool> cancel{false};
                        auto *task = new MissingFileCheckTask{std::move(items)};
                        ILongRunningTask &asTask = *task;
                        outcome.commits = SqliteDatabaseTestAccess::commitsRunBy(connection140,
                            [&]()
                            {
                                const auto statements = SqliteDatabaseTestAccess::sqlRunBy(connection140,
                                    [&]()
                                    {
                                        asTask.run(
                                            [&](int, const std::string &)
                                            {
                                                if (++outcome.progressReports == cancelAfter)
                                                {
                                                    cancel = true;
                                                }
                                            },
                                            [&](bool success, const std::string &message)
                                            {
                                                outcome.completed = true;
                                                outcome.success = success;
                                                outcome.message = message;
                                            },
                                            cancel);
                                    });
                                outcome.updates = std::ranges::count_if(statements,
                                    [](const std::string &sql)
                                    {
                                        return sql.find("UPDATE Tracks SET is_missing") != std::string::npos;
                                    });
                            });
                        task->release(REFCOUNT_DEBUG_ARGS);
                        return outcome;
                    };
                    // One item per track of `source`, the file where it is or nowhere.
                    const auto itemsFor = [&](const std::vector<TrackInfo> &source, bool onDisk, bool flagged, size_t count)
                    {
                        std::vector<MissingFileCheckTask::WorkItem> items;
                        for (size_t i = 0; i < count && i < source.size(); ++i)
                        {
                            const auto &track = source[i];
                            items.push_back(
                                {track.trackId, onDisk ? track.reconstructFullPath() : selfTestRoot / "nowhere140" / track.filename, track.filename, flagged});
                        }
                        return items;
                    };
                    // The tracks whose file is there. About half of this library's tracks have none.
                    std::vector<TrackInfo> present;
                    for (const auto &track : library140)
                    {
                        std::error_code ec;
                        if (std::filesystem::exists(track.reconstructFullPath(), ec))
                        {
                            present.push_back(track);
                        }
                    }
                    // How many of the first `count` present tracks are flagged.
                    const auto flaggedAmongPresent = [&](size_t count)
                    {
                        int64_t flagged = 0;
                        for (size_t i = 0; i < count && i < present.size(); ++i)
                        {
                            SqliteStatement statement{connection140, "SELECT is_missing FROM Tracks WHERE track_id = ?"};
                            statement.addParam(present[i].trackId);
                            flagged += statement.getNextResult() && statement.getInt64(0) != 0 ? 1 : 0;
                        }
                        return flagged;
                    };
                    const auto all = static_cast<int64_t>(library140.size());

                    // 120 changes, more than two batches. Every file is "gone".
                    const auto gone = check(itemsFor(library140, false, false, 120));
                    report.check(library140.size() >= 120 && present.size() >= 120 && flaggedBefore == 0 && gone.completed && gone.success &&
                                     gone.updates == 120 && gone.commits == 3 && flaggedTracks() == 120,
                        std::format("#140: a file check that has to change 120 flags writes them in 3 transactions ({} update(s), {} commit(s), {} of {} "
                                    "track(s) flagged; said '{}')",
                            gone.updates,
                            gone.commits,
                            flaggedTracks(),
                            library140.size(),
                            gone.message));

                    // Every track flagged. Then the tracks that have a file are checked, and the check is cancelled
                    // after the seventh report: the seven it had found are written, and only those.
                    const auto flaggedAll = check(itemsFor(library140, false, false, library140.size()));
                    const auto cancelled = check(itemsFor(present, true, true, 120), 7);
                    report.check(flaggedAll.success && cancelled.completed && !cancelled.success && cancelled.updates == 7 && cancelled.commits == 1 &&
                                     flaggedAmongPresent(7) == 0 && flaggedTracks() == all - 7,
                        std::format("#140: a cancelled file check writes what it had found, in one transaction ({} update(s), {} commit(s), {} of the "
                                    "first seven still flagged, {} of {} in all; said '{}')",
                            cancelled.updates,
                            cancelled.commits,
                            flaggedAmongPresent(7),
                            flaggedTracks(),
                            all,
                            cancelled.message));

                    // The same check while the tenth of those tracks cannot be updated. Its batch is one
                    // transaction: the eighth and ninth, found before it, keep their flags, and the run fails.
                    const bool blocked =
                        present.size() >= 120 &&
                        connection140.execute(std::format("CREATE TEMP TRIGGER block140 BEFORE UPDATE OF is_missing ON main.Tracks WHEN NEW.track_id = {} "
                                                          "BEGIN SELECT RAISE(ABORT, 'self test: this track cannot be updated'); END;",
                            present[9].trackId));
                    // The first seven are not flagged any more, so they are passed as such and need no change.
                    auto afterCancel = itemsFor(present, true, true, present.size());
                    for (size_t i = 0; i < 7 && i < afterCancel.size(); ++i)
                    {
                        afterCancel[i].wasMissing = false;
                    }
                    const auto refused = check(afterCancel);
                    const auto flaggedAfterRefusal = flaggedTracks();
                    const bool unblocked = connection140.execute("DROP TRIGGER IF EXISTS block140;");
                    report.check(blocked && unblocked && refused.completed && !refused.success && refused.updates >= 2 && flaggedAfterRefusal == all - 7 &&
                                     flaggedAmongPresent(10) == 3,
                        std::format("#140: a batch that cannot be written is not written in part, and the check reports the failure ({} update(s) run, {} "
                                    "of {} track(s) still flagged, {} of the first ten; said '{}')",
                            refused.updates,
                            flaggedAfterRefusal,
                            all,
                            flaggedAmongPresent(10),
                            refused.message.substr(0, 120)));

                    // With nothing in the way, the tracks that have a file lose their flag; the others keep it.
                    const auto recovered = check(afterCancel);
                    const auto flaggedAfterRecovery = flaggedTracks();
                    const auto expectedUpdates = static_cast<int64_t>(present.size()) - 7;
                    const auto expectedCommits = static_cast<int>((expectedUpdates + 49) / 50);
                    // And the library is left as it was, with no track flagged.
                    const bool reset = connection140.execute("UPDATE Tracks SET is_missing = 0 WHERE is_missing <> 0;");
                    report.check(recovered.success && recovered.updates == expectedUpdates && recovered.commits == expectedCommits &&
                                     flaggedAfterRecovery == all - static_cast<int64_t>(present.size()) && reset && flaggedTracks() == flaggedBefore,
                        std::format("#140: with the files back, the remaining {} track(s) that have one lose their flag in {} transaction(s) ({} "
                                    "update(s), {} commit(s), {} still flagged; said '{}')",
                            expectedUpdates,
                            expectedCommits,
                            recovered.updates,
                            recovered.commits,
                            flaggedAfterRecovery,
                            recovered.message));

                    // --- A lookup that fails is not a missing file (#189) ---
                    //
                    // The check ignored the error exists() reports and took its "false" for "gone". Three tracks
                    // that are there and not flagged; the lookup of the second fails.
                    if (present.size() >= 3)
                    {
                        const auto deniedPath = present[1].reconstructFullPath();
                        int lookups = 0;
                        auto *task = new MissingFileCheckTask{itemsFor(present, true, false, 3),
                            nullptr,
                            [&](const std::filesystem::path &path, std::error_code &ec)
                            {
                                ++lookups;
                                if (path == deniedPath)
                                {
                                    ec = std::make_error_code(std::errc::permission_denied);
                                    return false;
                                }
                                return std::filesystem::exists(path, ec);
                            }};
                        ILongRunningTask &asTask = *task;
                        std::atomic<bool> cancel{false};
                        bool success = false;
                        std::string message;
                        asTask.run([](int, const std::string &) {},
                            [&](bool succeeded, const std::string &said)
                            {
                                success = succeeded;
                                message = said;
                            },
                            cancel);
                        const auto unchecked = task->getUncheckedCount();
                        const auto newlyMissing = task->getNewlyMissingCount();
                        task->release(REFCOUNT_DEBUG_ARGS);
                        const auto flaggedNow = flaggedTracks();
                        const bool reset = connection140.execute("UPDATE Tracks SET is_missing = 0 WHERE is_missing <> 0;");
                        report.check(success && reset && lookups == 3 && unchecked == 1 && newlyMissing == 0 && flaggedNow == 0 &&
                                         message.starts_with("Attempted to check 3 track(s)") && message.find("1 could not be checked") != std::string::npos,
                            std::format("#189: a track whose file could not be looked up keeps its flag and is counted ({} lookup(s), {} unchecked, {} "
                                        "newly missing, {} track(s) flagged; said '{}')",
                                lookups,
                                unchecked,
                                newlyMissing,
                                flaggedNow,
                                message));

                        // The lookup itself. What the library reports is read by classify: "not found" counts as
                        // absent only when the error says the file or its folder is not there. 64 is Windows'
                        // ERROR_NETNAME_DELETED, which MSVC's exists() turns into "not there"; on macOS the same
                        // number is EHOSTDOWN, as little an absence.
                        using Found = MissingFileCheckTask::Found;
                        const std::filesystem::file_status notFound{std::filesystem::file_type::not_found};
                        const std::filesystem::file_status noAnswer{std::filesystem::file_type::none};
                        const auto lostConnection = MissingFileCheckTask::classify(notFound, std::error_code{64, std::system_category()});
                        const auto noSuchFile = MissingFileCheckTask::classify(notFound, std::error_code{2, std::system_category()});
                        const auto noSuchFileGeneric = MissingFileCheckTask::classify(notFound, std::make_error_code(std::errc::no_such_file_or_directory));
                        const auto notFoundNoError = MissingFileCheckTask::classify(notFound, std::error_code{});
                        const auto denied = MissingFileCheckTask::classify(noAnswer, std::make_error_code(std::errc::permission_denied));
                        const auto regular =
                            MissingFileCheckTask::classify(std::filesystem::file_status{std::filesystem::file_type::regular}, std::error_code{});
                        report.check(lostConnection == Found::Unknown && noSuchFile == Found::Absent && noSuchFileGeneric == Found::Absent &&
                                         notFoundNoError == Found::Absent && denied == Found::Unknown && regular == Found::Present,
                            std::format("#189: a lookup that lost its connection found out nothing, one that says no such file found the file absent "
                                        "(lost connection: {}, no such file: {} and {}, not found without an error: {}, permission denied: {}, a file: {}; "
                                        "0 present, 1 absent, 2 unknown)",
                                static_cast<int>(lostConnection),
                                static_cast<int>(noSuchFile),
                                static_cast<int>(noSuchFileGeneric),
                                static_cast<int>(notFoundNoError),
                                static_cast<int>(denied),
                                static_cast<int>(regular)));

                        // And through the file system: a file that is there, one that is not, and one below a
                        // folder that is not there.
                        std::error_code thereError;
                        std::error_code goneError;
                        std::error_code folderGoneError;
                        const bool there = MissingFileCheckTask::fileIsThere(deniedPath, thereError);
                        const bool gone = MissingFileCheckTask::fileIsThere(deniedPath.parent_path() / "not-here-189.wav", goneError);
                        const bool folderGone = MissingFileCheckTask::fileIsThere(selfTestRoot / "nowhere189" / "deeper" / "x.wav", folderGoneError);
                        report.check(there && !thereError && !gone && !goneError && !folderGone && !folderGoneError,
                            std::format("#189: the lookup finds a file that is there, and one that is not, without an error (there: {} '{}', absent: {} "
                                        "'{}', folder absent: {} '{}')",
                                there,
                                thereError.message(),
                                gone,
                                goneError.message(),
                                folderGone,
                                folderGoneError.message()));
                    }

                    // TaskDialog's progress reports: a thousand of them before the message thread gets to run need
                    // one message, which delivers the last one; the report after that posts again.
                    ui::LatestProgress latest;
                    int messagesToPost = 0;
                    for (int i = 0; i < 1000; ++i)
                    {
                        messagesToPost += latest.store(i / 10, std::format("Checking {}", i)) ? 1 : 0;
                    }
                    const auto delivered = latest.take();
                    const bool postsAgain = latest.store(100, "done");
                    const bool notTwice = !latest.store(100, "done again");
                    report.check(messagesToPost == 1 && delivered.first == 99 && delivered.second == "Checking 999" && postsAgain && notTwice &&
                                     latest.take().second == "done again",
                        std::format("#140: a thousand progress reports ahead of the message thread post one message, which delivers the newest ({} "
                                    "message(s), delivered '{}' at {} %)",
                            messagesToPost,
                            delivered.second,
                            delivered.first));
                }

                // The row state is decided from the filename's ending, as before: exactly ".mp3" or ".MP3".
                struct StateProbe final : LibraryNode
                {
                    using LibraryNode::renderStateForTrack;
                };
                const auto stateOf = [](std::string filename, int bitrate, bool missing = false)
                {
                    TrackInfo track{};
                    track.filename = std::move(filename);
                    track.bitrate = bitrate;
                    track.is_missing = missing;
                    return StateProbe::renderStateForTrack(&track);
                };
                report.check(stateOf("a.mp3", 128) == RenderState::Subdued && stateOf("A.MP3", 192) == RenderState::Subdued &&
                                 stateOf("a.mp3", 320) == RenderState::Normal && stateOf("a.Mp3", 128) == RenderState::Normal &&
                                 stateOf("mp3", 128) == RenderState::Normal && stateOf("aMP3", 128) == RenderState::Normal &&
                                 stateOf("", 128) == RenderState::Normal && stateOf("a.wav", 128) == RenderState::Normal &&
                                 stateOf("a.mp3", 128, true) == RenderState::Accent && StateProbe::renderStateForTrack(nullptr) == RenderState::Normal,
                    "#142: a row is subdued for an .mp3 or .MP3 below 320 kbps, accented when missing, and normal otherwise");
            }

            // --- A node says which row shows a track without walking its rows (#143) ---
            //
            // DataViewComponent::selectTrackById runs for every track that starts playing. It asked the node for
            // the tracks of each row in turn, which on a paged view is a query per page with a growing OFFSET.
            {
                auto &connection = SqliteDatabaseTestAccess::connectionOf(dynamic_cast<SqliteTrackDatabase &>(theTrackLibrary.getTrackDatabase()));
                const auto describe = [](const std::optional<RowIndex_t> &row)
                {
                    return row ? std::to_string(*row) : std::string{"none"};
                };

                // A second node reads the ids, so that the node under test has loaded no page yet.
                INavigationNode *reference = new LibraryNode{nullptr, "", "Library", "Libraries"};
                EnsureNodeIsReleased releaseReference{reference};
                int64_t rows = 0;
                const bool shown = reference->prepareToShowData() && reference->getNumberOfRows(rows) && rows > 2;
                const auto lastRow = static_cast<RowIndex_t>(shown ? rows - 1 : 0);
                const TrackId firstId = shown ? reference->getTrackIdForRow(0) : -1;
                const TrackId lastId = shown ? reference->getTrackIdForRow(lastRow) : -1;

                INavigationNode *libraryNode = new LibraryNode{nullptr, "", "Library", "Libraries"};
                EnsureNodeIsReleased releaseLibraryNode{libraryNode};
                const bool prepared = libraryNode->prepareToShowData();
                std::optional<RowIndex_t> cold;
                const auto coldStatements = SqliteDatabaseTestAccess::statementsRunBy(connection,
                    [&]()
                    {
                        cold = libraryNode->getRowForTrackId(lastId);
                    });
                report.check(shown && prepared && lastId > 0 && cold == lastRow && coldStatements >= 2 && coldStatements <= 4,
                    std::format("#143: a library view that has loaded no page finds the row of its last track with the id list and one page (row {} of {}, "
                                "{} statement(s))",
                        describe(cold),
                        rows,
                        coldStatements));

                const bool pageLoaded = libraryNode->getTrackIdForRow(0) == firstId;
                std::optional<RowIndex_t> warm;
                const auto warmStatements = SqliteDatabaseTestAccess::statementsRunBy(connection,
                    [&]()
                    {
                        warm = libraryNode->getRowForTrackId(lastId);
                    });
                report.check(pageLoaded && static_cast<size_t>(rows) <= QUERY_PAGE_SIZE && warm == lastRow && warmStatements == 0,
                    std::format("#143: and with the track's page loaded, with none (row {}, {} statement(s))", describe(warm), warmStatements));

                const auto absent = libraryNode->getRowForTrackId(987654321);
                const auto negative = libraryNode->getRowForTrackId(-1);
                report.check(
                    !absent && !negative, std::format("#143: a track the view does not show has no row ({}, {})", describe(absent), describe(negative)));

                // A folder view shows its track rows after the folder rows; the answer has to count those.
                const auto firstTrack = theTrackLibrary.getTrackDatabase().getTrackById(firstId);
                if (const auto trackFolder = firstTrack ? theTrackLibrary.getFolderDatabase().getFolderById(firstTrack->folderId) : std::nullopt)
                {
                    INavigationNode *walked = new VirtualFolderNode{nullptr, *trackFolder};
                    EnsureNodeIsReleased releaseWalked{walked};
                    int64_t folderRows = 0;
                    std::optional<RowIndex_t> expected;
                    if (walked->prepareToShowData() && walked->getNumberOfRows(folderRows))
                    {
                        for (RowIndex_t row = 0; row < static_cast<RowIndex_t>(folderRows) && !expected; ++row)
                        {
                            if (walked->getTrackIdForRow(row) == firstId)
                            {
                                expected = row;
                            }
                        }
                    }
                    INavigationNode *folderNode = new VirtualFolderNode{nullptr, *trackFolder};
                    EnsureNodeIsReleased releaseFolderNode{folderNode};
                    const bool folderPrepared = folderNode->prepareToShowData();
                    const auto inFolder = folderNode->getRowForTrackId(firstId);
                    report.check(folderPrepared && expected && *expected > 0 && inFolder == expected,
                        std::format("#143: a folder view counts the folder rows above its tracks (row {}, walking the rows gives {}, of {} rows)",
                            describe(inFolder),
                            describe(expected),
                            folderRows));

                    // #128: all tracks of a folder view are its track rows, and the rows above them are counted as
                    // not applicable, as they were when the rows were walked.
                    std::vector<TrackId> walkedTracks;
                    int walkedOthers{0};
                    for (RowIndex_t row = 0; row < static_cast<RowIndex_t>(folderRows); ++row)
                    {
                        const TrackId id = walked->getTrackIdForRow(row);
                        if (id >= 0)
                        {
                            walkedTracks.push_back(id);
                        }
                        else
                        {
                            ++walkedOthers;
                        }
                    }
                    const auto allInFolder = folderNode->getAllTrackInfosForOperation();
                    std::vector<TrackId> returned;
                    std::ranges::transform(allInFolder.trackInfos, std::back_inserter(returned), &TrackInfo::trackId);
                    report.check(!walkedTracks.empty() && walkedOthers > 0 && returned == walkedTracks && allInFolder.nonApplicableCount == walkedOthers,
                        std::format("#128: all tracks of a folder view are its track rows, the folder rows are counted ({} tracks, {} not "
                                    "applicable; walking the rows gives {} and {})",
                            returned.size(),
                            allInFolder.nonApplicableCount,
                            walkedTracks.size(),
                            walkedOthers));
                }
                else
                {
                    report.check(false, "#143: the folder of the library's first track could be read");
                }

                // A mix shows its tracks in mix order, which is not the order of a library query.
                {
                    auto &mixes = theTrackLibrary.getMixManager();
                    MixInfo mix{};
                    mix.name = "SelfTest #143 mix";
                    std::vector<MixTrack> mixTracks(2);
                    mixTracks[0].trackId = std::max(firstId, lastId);
                    mixTracks[0].orderInMix = 0;
                    mixTracks[1].trackId = std::min(firstId, lastId);
                    mixTracks[1].orderInMix = 1;
                    const bool inMix = mixes.createOrUpdateMix(mix, mixTracks) && mix.mixId > 0;
                    std::optional<RowIndex_t> first;
                    std::optional<RowIndex_t> second;
                    std::vector<TrackId> allInMix;
                    if (inMix)
                    {
                        INavigationNode *mixNode = new MixNode{nullptr, mixes.getMix(mix.mixId)};
                        EnsureNodeIsReleased releaseMixNode{mixNode};
                        first = mixNode->getRowForTrackId(mixTracks[0].trackId);
                        second = mixNode->getRowForTrackId(mixTracks[1].trackId);
                        std::ranges::transform(mixNode->getAllTrackInfosForOperation().trackInfos, std::back_inserter(allInMix), &TrackInfo::trackId);
                        mixes.removeMix(mix.mixId);
                    }
                    report.check(inMix && firstId != lastId && allInMix == std::vector<TrackId>{mixTracks[0].trackId, mixTracks[1].trackId},
                        std::format("#128: all tracks of a mix view come in mix order, the higher track id first ({} tracks{})",
                            allInMix.size(),
                            allInMix.empty() ? std::string{} : std::format(", first {}", allInMix.front())));
                    report.check(inMix && firstId != lastId && first == RowIndex_t{0} && second == RowIndex_t{1},
                        std::format("#143: a mix view answers in mix order, the higher track id first as the mix has it (rows {} and {})",
                            describe(first),
                            describe(second)));
                }
            }

            // --- A scan writes its tracks a batch at a time (#134) ---
            //
            // Every track was its own transaction, and a commit waits for the disk. The scanner now collects
            // what it has read and hands 50 rows at a time to saveScannedTracks, which writes them in one
            // transaction or not at all; when a batch is refused, its tracks are written one at a time as before.
            // Counted here by the commits a scan makes, on a scratch library of its own with 450 files.
            {
                const auto offlineShownBefore = config::theSettings.uiSettings.showOfflineTracks.get();
                config::theSettings.uiSettings.showOfflineTracks.set(true);

                const auto batchRoot = selfTestRoot / "scanbatch";
                std::error_code batchEc;
                std::filesystem::remove_all(batchRoot, batchEc);
                std::filesystem::create_directories(batchRoot / "music", batchEc);
                std::filesystem::create_directories(batchRoot / "cancelled", batchEc);
                const auto file = [&batchRoot](int n, const char *folder = "music")
                {
                    return batchRoot / folder / std::format("t{}.wav", n);
                };
                const int fileCount = 450;
                bool written = true;
                for (int n = 1; n <= fileCount; ++n)
                {
                    written = written && writeSilentWav(file(n), 8);
                }

                SqliteTrackDatabase batchDb;
                const bool connected = written && batchDb.connect(batchRoot / "jucyaudio.db").isOk();
                auto &connection = SqliteDatabaseTestAccess::connectionOf(batchDb);
                const auto musicRoot = connected ? batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "music") : FolderId{-1};
                const auto scalar = [&connection](const std::string &sql) -> int64_t
                {
                    SqliteStatement stmt{connection, sql};
                    return stmt.isValid() && stmt.getNextResult() ? stmt.getInt64(0) : int64_t{-1};
                };
                std::atomic<bool> neverCancel{false};
                bool scanSucceeded = false;
                const auto commitsOfScan =
                    [&](const std::vector<FolderId> &roots, bool force, ProgressCallback progress = nullptr, std::atomic<bool> *cancel = nullptr)
                {
                    return SqliteDatabaseTestAccess::commitsRunBy(connection,
                        [&]
                        {
                            TrackScanner scanner{batchDb};
                            scanSucceeded = scanner.scan(roots, force, false, progress, nullptr, cancel != nullptr ? cancel : &neverCancel);
                        });
                };
                report.check(connected && musicRoot > 0, std::format("#134: a scratch library with {} files was set up", fileCount));

                if (connected && musicRoot > 0)
                {
                    // A first scan: 450 new rows in nine batches. A tenth of one commit per track is far above
                    // what the batches and the scan's other writes need, and far below what it used to be.
                    const auto firstCommits = commitsOfScan({musicRoot}, false);
                    const auto rowsAfterFirst = scalar("SELECT COUNT(*) FROM Tracks");
                    report.check(scanSucceeded && rowsAfterFirst == fileCount && firstCommits < fileCount / 10,
                        std::format("#134: a first scan of {} files writes them in batches ({} row(s), {} commit(s), scan said {})",
                            fileCount,
                            rowsAfterFirst,
                            firstCommits,
                            scanSucceeded));

                    // A forced rescan goes through the same batches, as updates: every row gets its size back,
                    // and the BPM a scan does not own is left alone.
                    const bool staged = connection.execute("UPDATE Tracks SET filesize_bytes = 1;") &&
                                        connection.execute("UPDATE Tracks SET bpm = 123000 WHERE filename = 't7.wav';");
                    const auto forcedCommits = commitsOfScan({musicRoot}, true);
                    const auto stillWrongSize = scalar("SELECT COUNT(*) FROM Tracks WHERE filesize_bytes = 1");
                    const auto keptBpm = scalar("SELECT bpm FROM Tracks WHERE filename = 't7.wav'");
                    report.check(staged && scanSucceeded && stillWrongSize == 0 && keptBpm == 123000 && scalar("SELECT COUNT(*) FROM Tracks") == fileCount &&
                                     forcedCommits < fileCount / 10,
                        std::format("#134: a forced rescan refreshes them in batches ({} row(s) not refreshed, BPM of t7 {}, {} commit(s), scan said {})",
                            stillWrongSize,
                            keptBpm,
                            forcedCommits,
                            scanSucceeded));

                    // One track the database refuses, among ten new ones. The batch fails as a whole, the ten are
                    // written one at a time, nine arrive and the scan reports the tenth.
                    for (int n = fileCount + 1; n <= fileCount + 10; ++n)
                    {
                        written = written && writeSilentWav(file(n), 8);
                    }
                    const bool refusing = written && connection.execute("CREATE TRIGGER refuse_t455 BEFORE INSERT ON Tracks WHEN NEW.filename = 't455.wav' "
                                                                        "BEGIN SELECT RAISE(ABORT, 'refused by the self test'); END;");
                    std::ignore = commitsOfScan({musicRoot}, false);
                    const auto rowsAfterRefusal = scalar("SELECT COUNT(*) FROM Tracks");
                    const auto refusedRows = scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 't455.wav'");
                    report.check(refusing && !scanSucceeded && rowsAfterRefusal == fileCount + 9 && refusedRows == 0,
                        std::format("#134: a batch with one track that cannot be written loses only that track, and the scan says so ({} row(s), wanted {}; "
                                    "{} row(s) for the refused file; scan said {})",
                            rowsAfterRefusal,
                            fileCount + 9,
                            refusedRows,
                            scanSucceeded));

                    // saveScannedTracks itself: all of a batch or none of it. An update of t1, a new row, then the
                    // refused one; afterwards t1 has the size it had and the new row is not there.
                    {
                        const auto sizeBefore = scalar("SELECT filesize_bytes FROM Tracks WHERE filename = 't1.wav'");
                        const auto musicFolder = scalar("SELECT folder_id FROM Tracks WHERE filename = 't1.wav'");
                        const auto entry = [musicFolder](TrackId id, const char *name)
                        {
                            ScannedTrack track{};
                            track.info.trackId = id;
                            track.info.folderId = musicFolder;
                            track.info.filename = name;
                            track.info.filesize_bytes = 777;
                            return track;
                        };
                        const std::vector<ScannedTrack> refusedBatch{entry(scalar("SELECT track_id FROM Tracks WHERE filename = 't1.wav'"), "t1.wav"),
                            entry(-1, "new-in-batch.wav"),
                            entry(-1, "t455.wav")};
                        const auto refusedResult = batchDb.saveScannedTracks(refusedBatch);
                        const auto sizeAfter = scalar("SELECT filesize_bytes FROM Tracks WHERE filename = 't1.wav'");
                        const auto newRows = scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'new-in-batch.wav'");
                        report.check(!refusedResult.isOk() && sizeBefore > 0 && sizeAfter == sizeBefore && newRows == 0,
                            std::format("#134: a refused batch writes nothing (t1's size {} before and {} after, {} new row(s), said: '{}')",
                                sizeBefore,
                                sizeAfter,
                                newRows,
                                refusedResult.errorMessage));

                        // And the same two without the refused one are written: the update and the insert both ran.
                        const std::vector<ScannedTrack> goodBatch{refusedBatch[0], refusedBatch[1]};
                        const auto goodCommits = SqliteDatabaseTestAccess::commitsRunBy(connection,
                            [&]
                            {
                                std::ignore = batchDb.saveScannedTracks(goodBatch);
                            });
                        report.check(goodCommits == 1 && scalar("SELECT filesize_bytes FROM Tracks WHERE filename = 't1.wav'") == 777 &&
                                         scalar("SELECT filesize_bytes FROM Tracks WHERE filename = 'new-in-batch.wav'") == 777,
                            std::format("#134: an update and a new row in one batch are one commit ({})", goodCommits));

                        // An id that is neither a track nor -1 is refused, where the single form would update nothing.
                        const std::vector<ScannedTrack> zeroId{entry(0, "zero-id.wav")};
                        report.check(!batchDb.saveScannedTracks(zeroId).isOk() && scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'zero-id.wav'") == 0,
                            "#134: a batch entry whose id is neither a track id nor -1 is refused");
                    }
                    std::ignore = connection.execute("DROP TRIGGER refuse_t455;");

                    // A cancelled scan keeps what it had read. The progress callback, which the scanner calls at
                    // every hundredth file, cancels, and the scanner stops at the next file. The first file it
                    // visits is in a root of its own and already in the library, so the hundred visited are that
                    // one and 99 new ones: one full batch written, and 49 that only the flush at the cancellation
                    // check writes. A hundred new files would be two full batches, with nothing left to flush.
                    {
                        bool cancelFilesWritten =
                            std::filesystem::create_directories(batchRoot / "indexed", batchEc) && writeSilentWav(file(901, "indexed"), 8);
                        const auto indexedRoot = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "indexed");
                        std::ignore = commitsOfScan({indexedRoot}, false);
                        cancelFilesWritten = cancelFilesWritten && scanSucceeded;
                        for (int n = 1; n <= 150; ++n)
                        {
                            cancelFilesWritten = cancelFilesWritten && writeSilentWav(file(n, "cancelled"), 8);
                        }
                        const auto cancelRoot = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "cancelled");
                        const auto rowsBefore = scalar("SELECT COUNT(*) FROM Tracks");
                        std::atomic<bool> cancel{false};
                        std::ignore = commitsOfScan(
                            {indexedRoot, cancelRoot},
                            false,
                            [&cancel](int, const std::string &message)
                            {
                                if (message.starts_with("Scanned"))
                                {
                                    cancel = true;
                                }
                            },
                            &cancel);
                        const auto keptRows = scalar("SELECT COUNT(*) FROM Tracks") - rowsBefore;
                        report.check(cancelFilesWritten && indexedRoot > 0 && cancelRoot > 0 && !scanSucceeded && keptRows == 99,
                            std::format("#134: a scan cancelled after 100 files, 99 of them new, has written those 99 ({} row(s), scan said {})",
                                keptRows,
                                scanSucceeded));
                    }

                    // A scan that stops on a database error keeps what it had read as well. Two roots: five new
                    // files under the first, and under the second a track flagged missing whose file is there.
                    // Clearing that flag is refused, which stops the scan; the five are in the database anyway. The flagged file has a name of its own: one
                    // that matched a new file by name and size would have that file held back as a possible move.
                    {
                        bool stopFilesWritten = std::filesystem::create_directories(batchRoot / "kept", batchEc) &&
                                                std::filesystem::create_directories(batchRoot / "flagged", batchEc) && writeSilentWav(file(900, "flagged"), 8);
                        for (int n = 1; n <= 5; ++n)
                        {
                            stopFilesWritten = stopFilesWritten && writeSilentWav(file(n, "kept"), 8);
                        }
                        const auto keptRoot = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "kept");
                        const auto flaggedRoot = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "flagged");
                        std::ignore = commitsOfScan({flaggedRoot}, false);
                        const bool staged = stopFilesWritten && scanSucceeded &&
                                            connection.execute(std::format("UPDATE Tracks SET is_missing = 1 WHERE folder_id = {};", flaggedRoot)) &&
                                            connection.execute("CREATE TRIGGER refuse_flag BEFORE UPDATE OF is_missing ON Tracks "
                                                               "BEGIN SELECT RAISE(ABORT, 'refused by the self test'); END;");
                        std::ignore = commitsOfScan({keptRoot, flaggedRoot}, false);
                        const auto keptRows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {}", keptRoot));
                        report.check(staged && keptRoot > 0 && flaggedRoot > 0 && !scanSucceeded && keptRows == 5,
                            std::format("#134: a scan stopped by a missing flag it cannot clear has written the 5 files it read before that ({} row(s), "
                                        "scan said {})",
                                keptRows,
                                scanSucceeded));
                        std::ignore = connection.execute("DROP TRIGGER refuse_flag;");
                    }

                    // --- What a scan reads about the tracks it already has (#136) ---
                    //
                    // It read them through getTracks: whole rows, beat analysis included, and then every tag, to
                    // use five fields. getTracksForScan reads those five, from exactly the folders it is given. The
                    // library here has five tracks under "kept" and one under "flagged", still marked missing.
                    {
                        const auto keptRoot = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "kept");
                        const auto flaggedRoot = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "flagged");
                        const auto wholeTree = batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot);

                        std::vector<ScanIndexEntry> entries;
                        const auto read = batchDb.getTracksForScan({keptRoot, flaggedRoot}, entries);
                        int keptRight = 0;
                        int flaggedRight = 0;
                        for (const auto &entry : entries)
                        {
                            const auto onDisk =
                                std::filesystem::file_size(batchRoot / (entry.folderId == keptRoot ? "kept" : "flagged") / entry.filename, batchEc);
                            const bool rowMatches =
                                scalar(std::format(
                                    "SELECT COUNT(*) FROM Tracks WHERE track_id = {} AND folder_id = {} AND filename = '{}' AND filesize_bytes = {}",
                                    entry.trackId,
                                    entry.folderId,
                                    entry.filename,
                                    entry.filesize_bytes)) == 1;
                            const bool sizeRight = !batchEc && entry.filesize_bytes == onDisk;
                            keptRight += (entry.folderId == keptRoot && rowMatches && sizeRight && !entry.is_missing) ? 1 : 0;
                            flaggedRight +=
                                (entry.folderId == flaggedRoot && rowMatches && sizeRight && entry.is_missing && entry.filename == "t900.wav") ? 1 : 0;
                        }
                        report.check(read.isOk() && entries.size() == 6 && keptRight == 5 && flaggedRight == 1,
                            std::format("#136: the scan read lists the tracks of the folders it is given, with their id, folder, name, size and missing flag "
                                        "({} entr(ies); {} of 5 and {} of 1 right)",
                                entries.size(),
                                keptRight,
                                flaggedRight));

                        // The folders as given, not what lies below them: the fixture's top folder holds no track
                        // itself. And no folders is no tracks, where the statement builder would read every track.
                        std::vector<ScanIndexEntry> topOnly;
                        std::vector<ScanIndexEntry> none;
                        const bool topRead = batchDb.getTracksForScan({wholeTree}, topOnly).isOk();
                        const bool noneRead = batchDb.getTracksForScan({}, none).isOk();
                        report.check(wholeTree > 0 && topRead && topOnly.empty() && noneRead && none.empty(),
                            std::format("#136: it does not descend into subfolders, and an empty folder list is no tracks ({} and {} entr(ies))",
                                topOnly.size(),
                                none.size()));

                        // The scan's read is not a view (#184). "kept" is listed as offline, as a root is that was
                        // unplugged when the app started and has been plugged back in since, and offline tracks are
                        // hidden. The views show none of its tracks; the scan still has to know them, or every file
                        // in the folder looks new.
                        {
                            LibraryRootInfo staleRoot{};
                            staleRoot.id = 1;
                            staleRoot.path = pathToString(batchRoot / "kept");
                            staleRoot.isOnline = false;
                            FixedRootManager staleRoots{{staleRoot}};
                            FixedRootManager noRoots{{}};
                            auto &folders184 = dynamic_cast<SqliteFolderDatabase &>(batchDb.getFolderDatabase());
                            folders184.rebuildOfflineFoldersTable(staleRoots);
                            config::theSettings.uiSettings.showOfflineTracks.set(false);

                            TrackQueryArgs viewArgs{};
                            viewArgs.folderIds = {keptRoot};
                            const auto shownInView = batchDb.getTotalTrackCount(viewArgs);
                            std::vector<ScanIndexEntry> knownToScan;
                            const bool scanRead = batchDb.getTracksForScan({keptRoot, flaggedRoot}, knownToScan).isOk();

                            const auto rowsBefore = scalar("SELECT COUNT(*) FROM Tracks");
                            const auto newestBefore = scalar("SELECT MAX(track_id) FROM Tracks");
                            std::vector<std::string> statements184;
                            {
                                TrackScanner scanner{batchDb};
                                statements184 = SqliteDatabaseTestAccess::sqlRunBy(connection,
                                    [&]
                                    {
                                        scanSucceeded = scanner.scan({keptRoot}, false, false, nullptr, nullptr, &neverCancel);
                                    });
                            }
                            const auto inserts184 = std::ranges::count_if(statements184,
                                [](const std::string &sql)
                                {
                                    return sql.find("INSERT INTO Tracks") != std::string::npos;
                                });
                            const auto rowsAfter = scalar("SELECT COUNT(*) FROM Tracks");
                            const auto newestAfter = scalar("SELECT MAX(track_id) FROM Tracks");

                            config::theSettings.uiSettings.showOfflineTracks.set(true);
                            folders184.rebuildOfflineFoldersTable(noRoots);
                            const auto offlineLeft = scalar("SELECT COUNT(*) FROM temp.OfflineFolders");

                            report.check(shownInView == 0 && scanRead && knownToScan.size() == 6,
                                std::format("#184: a scan knows the tracks of a folder that is listed as offline and hidden from the views ({} shown in a "
                                            "view, {} known to the scan)",
                                    shownInView,
                                    knownToScan.size()));
                            report.check(scanSucceeded && inserts184 == 0 && rowsAfter == rowsBefore && newestAfter == newestBefore && offlineLeft == 0,
                                std::format("#184: and scanning that folder inserts nothing ({} insert(s) into Tracks, {} row(s) then {}, newest id {} then "
                                            "{}, scan said {})",
                                    inserts184,
                                    rowsBefore,
                                    rowsAfter,
                                    newestBefore,
                                    newestAfter,
                                    scanSucceeded));
                        }

                        // A scan that finds nothing new reads no whole track row and no tag.
                        std::vector<std::string> statements;
                        {
                            TrackScanner scanner{batchDb};
                            statements = SqliteDatabaseTestAccess::sqlRunBy(connection,
                                [&]
                                {
                                    scanSucceeded = scanner.scan({keptRoot}, false, false, nullptr, nullptr, &neverCancel);
                                });
                        }
                        int wholeRowReads = 0;
                        int tagReads = 0;
                        int scopeReads = 0;
                        for (const auto &sql : statements)
                        {
                            const bool isSelect = sql.find("SELECT") != std::string::npos && sql.find("INSERT") == std::string::npos;
                            wholeRowReads += (isSelect && sql.find("beat_locations_json") != std::string::npos) ? 1 : 0;
                            tagReads += (isSelect && sql.find("FROM TrackTags") != std::string::npos) ? 1 : 0;
                            scopeReads += (isSelect && sql.find("filesize_bytes, is_missing FROM Tracks") != std::string::npos) ? 1 : 0;
                        }
                        report.check(scanSucceeded && scopeReads == 1 && wholeRowReads == 0 && tagReads == 0,
                            std::format("#136: a scan with nothing new reads its scope once, and no whole row or tag ({} scope read(s), {} whole-row read(s), "
                                        "{} tag read(s), {} statement(s) in all, scan said {})",
                                scopeReads,
                                wholeRowReads,
                                tagReads,
                                statements.size(),
                                scanSucceeded));

                        // A scope that cannot be read stops the scan before it treats known tracks as new files.
                        // Tracks is renamed aside, so the read fails when it is prepared. (It used to be made to fail
                        // by hiding offline tracks, which named a temp table this library did not have; the scan's
                        // read no longer has that filter, #184.) A sixth file is waiting under "kept": a scan that
                        // went on would insert it, and try to insert the five it could not see. The folder cache is
                        // built first, for the reason given at the next check.
                        const bool sixthWritten = writeSilentWav(file(6, "kept"), 8);
                        const bool asideCacheWarm = batchDb.getFolderDatabase().initialize().isOk();
                        const bool aside = asideCacheWarm && connection.execute("PRAGMA legacy_alter_table=ON;") &&
                                           connection.execute("ALTER TABLE Tracks RENAME TO Tracks_aside;");
                        std::vector<ScanIndexEntry> unreadable{ScanIndexEntry{}};
                        const auto failedRead = batchDb.getTracksForScan({keptRoot}, unreadable);
                        std::ignore = commitsOfScan({keptRoot}, false);
                        const bool refused = aside && !scanSucceeded;
                        const bool putBack =
                            aside && connection.execute("ALTER TABLE Tracks_aside RENAME TO Tracks;") && connection.execute("PRAGMA legacy_alter_table=OFF;");
                        const auto rowsWhileRefused = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {}", keptRoot));
                        std::ignore = commitsOfScan({keptRoot}, false);
                        const auto rowsAfterwards = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {}", keptRoot));
                        report.check(sixthWritten && putBack && !failedRead.isOk() && unreadable.empty() && refused && rowsWhileRefused == 5 && scanSucceeded &&
                                         rowsAfterwards == 6,
                            std::format("#136: a scan whose scope cannot be read is refused and writes nothing; the next one adds the new file (read said: "
                                        "'{}'; {} row(s) while refused, {} afterwards)",
                                failedRead.errorMessage,
                                rowsWhileRefused,
                                rowsAfterwards));

                        // The same for a read that fails after it has yielded rows, which is the dangerous one: a
                        // list that is short looks complete. Tracks becomes a view that hands over the rows of
                        // t1 to t3 and raises on the next - abs() of the most negative integer is a runtime
                        // error, and its argument depends on the row, so it is not met before the fourth. The read
                        // is ordered by folder and filename and walks the index, so nothing is sorted first.
                        //
                        // The folder cache is built first. The scan before this one invalidated it, and a rebuild
                        // reads Tracks: with the view in place that fails too, and the scan would be refused for
                        // its folders before it ever read its tracks.
                        const bool cacheWarm = batchDb.getFolderDatabase().initialize().isOk();
                        const bool broken = cacheWarm && connection.execute("PRAGMA legacy_alter_table=ON;") &&
                                            connection.execute("ALTER TABLE Tracks RENAME TO Tracks_real;") &&
                                            connection.execute("CREATE VIEW Tracks AS SELECT * FROM Tracks_real WHERE "
                                                               "CASE WHEN filename < 't4' THEN 1 ELSE abs(track_id - track_id - 9223372036854775807 - 1) END;");
                        std::vector<ScanIndexEntry> partial{ScanIndexEntry{}};
                        DbResult partialRead{DbResult::success()};
                        const auto scopeStatements = SqliteDatabaseTestAccess::sqlRunBy(connection,
                            [&]
                            {
                                partialRead = batchDb.getTracksForScan({keptRoot}, partial);
                            });
                        // How far SQLite got, asked of the statement the read ran: the scope table it names is still
                        // filled, so the same text runs again as it is.
                        int rowsBeforeFailure = -1;
                        bool endedInError = false;
                        for (const auto &sql : scopeStatements)
                        {
                            if (sql.find("is_missing FROM Tracks") != std::string::npos)
                            {
                                SqliteStatement again{connection, sql};
                                rowsBeforeFailure = 0;
                                while (again.isValid() && again.getNextResult())
                                {
                                    ++rowsBeforeFailure;
                                }
                                endedInError = again.hasError();
                            }
                        }
                        // The scan itself: it has to get as far as that read, and stop there. Told from the
                        // statements it runs: the five-column read is the last of them, and nothing before it writes
                        // except the builder filling its temp scope table. A scan that went on would run more - and
                        // its inserts would not show, because an insert into a view fails when it is prepared.
                        const auto realRowsBefore = scalar("SELECT COUNT(*) FROM Tracks_real");
                        std::vector<std::string> scanStatements;
                        {
                            TrackScanner scanner{batchDb};
                            scanStatements = SqliteDatabaseTestAccess::sqlRunBy(connection,
                                [&]
                                {
                                    scanSucceeded = scanner.scan({keptRoot}, false, false, nullptr, nullptr, &neverCancel);
                                });
                        }
                        const bool partialRefused = !scanSucceeded;
                        int scanScopeReads = 0;
                        int scanWrites = 0;
                        for (const auto &sql : scanStatements)
                        {
                            const auto start = sql.find_first_not_of(" \t\r\n");
                            const auto text = start == std::string::npos ? std::string{} : sql.substr(start);
                            scanScopeReads += sql.find("is_missing FROM Tracks") != std::string::npos ? 1 : 0;
                            const bool writes =
                                text.starts_with("INSERT") || text.starts_with("UPDATE") || text.starts_with("DELETE") || text.starts_with("REPLACE");
                            scanWrites += (writes && sql.find("temp.QueryScopeFolders") == std::string::npos) ? 1 : 0;
                        }
                        // The album pass runs at the end of every scan, refused or not (#73). Its transaction and its two
                        // reads are left out here; a write of its would still be counted above.
                        std::erase_if(scanStatements,
                            [](const std::string &sql)
                            {
                                return sql.starts_with("BEGIN DEFERRED") || sql.starts_with("ROLLBACK") ||
                                       sql.starts_with("SELECT album_id, album_artist, title, folder_id FROM Albums") ||
                                       sql.find("FROM Tracks ORDER BY folder_ID ASC") != std::string::npos;
                            });
                        const bool stoppedAtScopeRead = !scanStatements.empty() && scanStatements.back().find("is_missing FROM Tracks") != std::string::npos;
                        const auto realRowsAfter = scalar("SELECT COUNT(*) FROM Tracks_real");
                        const bool mended = connection.execute("DROP VIEW Tracks;") && connection.execute("ALTER TABLE Tracks_real RENAME TO Tracks;") &&
                                            connection.execute("PRAGMA legacy_alter_table=OFF;");
                        report.check(broken && rowsBeforeFailure == 3 && endedInError && !partialRead.isOk() && partial.empty() && mended,
                            std::format("#136: a scope read that fails after {} row(s) reports failure with no entries ({}; read said: '{}')",
                                rowsBeforeFailure,
                                partial.size(),
                                partialRead.errorMessage));
                        report.check(
                            broken && partialRefused && scanScopeReads == 1 && stoppedAtScopeRead && scanWrites == 0 && realRowsAfter == realRowsBefore,
                            std::format("#136: and a scan that meets it runs that read, is refused there and writes nothing ({} scope read(s), the last "
                                        "statement it ran: {}; {} writing "
                                        "statement(s) outside the scope table, {} statement(s) in all, scan said {})",
                                scanScopeReads,
                                stoppedAtScopeRead,
                                scanWrites,
                                scanStatements.size(),
                                scanSucceeded));
                        std::ignore = commitsOfScan({keptRoot}, false);
                        report.check(mended && scanSucceeded && scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {}", keptRoot)) == 6,
                            "#136: with Tracks put back the same scan runs and the folder still holds its six tracks");

                        // A library root below the one that is scanned, and not there (#184): a drive mounted inside
                        // another and unplugged. The scan knows its tracks now, whatever the views show, and the
                        // walk of the root above finds none of its files. With "remove missing files" that must not
                        // take its tracks out of the library and out of a mix; a file of the scanned root that
                        // really is gone still goes.
                        {
                            // Its name is not ASCII: the scanner has to find this root's folder under the name the
                            // offline table finds it under.
                            const auto nestedDir = batchRoot / "kept" / pathFromString("n\xC3\xA4sted");
                            std::filesystem::create_directories(nestedDir, batchEc);
                            const bool nestedWritten = writeSilentWav(nestedDir / "n1.wav", 8);
                            // Stored with a separator at its end, too: the guard has to find the folder the track
                            // is in, not the empty row that spelling used to name (#191).
                            const auto nestedRoot = batchDb.getLibraryRootManager().addRoot(
                                pathToString(nestedDir) + static_cast<char>(std::filesystem::path::preferred_separator));
                            std::ignore = commitsOfScan({keptRoot}, false);
                            const auto nestedTrack = scalar("SELECT track_id FROM Tracks WHERE filename = 'n1.wav'");
                            const bool inMix =
                                nestedTrack > 0 && connection.execute("INSERT INTO Mixes (mix_id, name) VALUES (184, 'Nested 184');") &&
                                connection.execute(
                                    std::format("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (184, {}, 0, '{{}}');", nestedTrack));

                            std::error_code unplugEc;
                            std::filesystem::rename(nestedDir, batchRoot / "nested-unplugged", unplugEc);
                            const bool goneDeleted = std::filesystem::remove(file(6, "kept"), batchEc);
                            const auto scanAndRemove = [&]
                            {
                                TrackScanner scanner{batchDb};
                                return scanner.scan({keptRoot}, false, true, nullptr, nullptr, &neverCancel);
                            };
                            const auto nestedRows = [&]
                            {
                                return scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'n1.wav' AND is_missing = 0");
                            };
                            const auto mixRows = [&]
                            {
                                return scalar("SELECT COUNT(*) FROM MixTracks WHERE mix_id = 184");
                            };

                            // What the views' filter protected before: the offline table as the app builds it, from
                            // the root manager's own statuses, lists the folder the track is in.
                            auto &roots184 = batchDb.getLibraryRootManager();
                            auto &offlineFolders184 = dynamic_cast<SqliteFolderDatabase &>(batchDb.getFolderDatabase());
                            roots184.refreshRootStatuses();
                            offlineFolders184.rebuildOfflineFoldersTable(roots184);
                            const auto coveredByOfflineTable =
                                scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'n1.wav' AND folder_id IN (SELECT folder_id FROM temp.OfflineFolders)");

                            // Without the list of library roots the scan cannot tell which folders are roots, and
                            // is refused before it removes anything.
                            const bool listAside = connection.execute("PRAGMA legacy_alter_table=ON;") &&
                                                   connection.execute("ALTER TABLE LibraryRoots RENAME TO LibraryRoots_aside;");
                            const bool scanWithoutList = scanAndRemove();
                            const bool listBack = listAside && connection.execute("ALTER TABLE LibraryRoots_aside RENAME TO LibraryRoots;") &&
                                                  connection.execute("PRAGMA legacy_alter_table=OFF;");
                            const auto nestedWithoutList = nestedRows();
                            const auto mixWithoutList = mixRows();
                            const auto goneWithoutList =
                                scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND filename = 't6.wav'", keptRoot));
                            report.check(listBack && !scanWithoutList && nestedWithoutList == 1 && mixWithoutList == 1 && goneWithoutList == 1,
                                std::format("#184: a scan that cannot read the list of library roots is refused and removes nothing (scan said {}; {} track(s) "
                                            "of the nested root, {} mix row(s), {} row(s) for the deleted file)",
                                    scanWithoutList,
                                    nestedWithoutList,
                                    mixWithoutList,
                                    goneWithoutList));
                            const bool firstScan = scanAndRemove();
                            const auto nestedKept = nestedRows();
                            const auto mixKept = mixRows();
                            const auto goneRows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND filename = 't6.wav'", keptRoot));
                            const auto keptRows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {}", keptRoot));
                            report.check(nestedWritten && nestedRoot && inMix && !unplugEc && goneDeleted && coveredByOfflineTable == 1 && firstScan &&
                                             nestedKept == 1 && mixKept == 1 && goneRows == 0 && keptRows == 5,
                                std::format("#184: scanning a root with removal keeps the track of a library root below it that is not there, and its place "
                                            "in a mix, and removes a file that is gone (the offline table lists the folder of {} of its track(s); {} track(s) "
                                            "of the nested root, not missing; {} mix row(s); {} row(s) for the deleted file; {} left in the scanned folder; "
                                            "scan said {})",
                                    coveredByOfflineTable,
                                    nestedKept,
                                    mixKept,
                                    goneRows,
                                    keptRows,
                                    firstScan));

                            // The other half: the same folder when it is no longer a root is a folder that was
                            // deleted, and its track goes, as it always did.
                            const bool unregistered = nestedRoot && roots184.removeRoot(nestedRoot->id);
                            roots184.refreshRootStatuses();
                            offlineFolders184.rebuildOfflineFoldersTable(roots184);
                            const bool secondScan = scanAndRemove();
                            const auto nestedAfter = scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'n1.wav'");
                            const auto mixAfter = mixRows();
                            report.check(unregistered && secondScan && nestedAfter == 0 && mixAfter == 0,
                                std::format("#184: and once that folder is no longer a library root it is a deleted folder, and its track is removed ({} "
                                            "track(s), {} mix row(s), scan said {})",
                                    nestedAfter,
                                    mixAfter,
                                    secondScan));
                        }

                        // The same nested root in a process whose narrow code page is not UTF-8, which the app is
                        // when it could not set its locale. A std::string made into a path is then read in the ANSI
                        // code page: the folder rows are filed under that reading, by the walk and by the offline
                        // table alike, and it names another directory than the one the user registered. Here that
                        // other directory exists. The scan has to ask the disk about the registered one.
                        {
                            const ScopedCTypeLocale notUtf8{"C"};

                            const auto registered = pathToString(batchRoot / "kept" / pathFromString("n\xC3\xA4sted"));
                            const auto registeredDir = pathFromString(registered);
                            const std::filesystem::path narrowDir{registered};
                            const bool pathsDiffer = registeredDir != narrowDir;

                            std::error_code ansiEc;
                            std::filesystem::create_directories(registeredDir, ansiEc);
                            const bool written = !ansiEc && writeSilentWav(registeredDir / "n1.wav", 8);
                            auto &rootsAnsi = batchDb.getLibraryRootManager();
                            auto &offlineFoldersAnsi = dynamic_cast<SqliteFolderDatabase &>(batchDb.getFolderDatabase());
                            const auto ansiRoot = rootsAnsi.addRoot(registered);
                            std::ignore = commitsOfScan({keptRoot}, false);
                            const auto ansiTrack = scalar("SELECT track_id FROM Tracks WHERE filename = 'n1.wav'");
                            const bool inMix = ansiTrack > 0 && connection.execute("INSERT INTO Mixes (mix_id, name) VALUES (185, 'Nested 184 ANSI');") &&
                                               connection.execute(std::format(
                                                   "INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (185, {}, 0, '{{}}');", ansiTrack));

                            // Unplugged, and the directory of the other reading is there.
                            std::filesystem::rename(registeredDir, batchRoot / "nested-unplugged-ansi", ansiEc);
                            const bool unplugged = !ansiEc;
                            if (pathsDiffer)
                            {
                                std::filesystem::create_directories(narrowDir, ansiEc);
                            }
                            const bool goneDeleted = std::filesystem::remove(file(5, "kept"), ansiEc);
                            rootsAnsi.refreshRootStatuses();
                            offlineFoldersAnsi.rebuildOfflineFoldersTable(rootsAnsi);
                            const auto covered =
                                scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'n1.wav' AND folder_id IN (SELECT folder_id FROM temp.OfflineFolders)");
                            bool scanned = false;
                            {
                                TrackScanner scanner{batchDb};
                                scanned = scanner.scan({keptRoot}, false, true, nullptr, nullptr, &neverCancel);
                            }
                            const auto nestedKept = scalar("SELECT COUNT(*) FROM Tracks WHERE filename = 'n1.wav' AND is_missing = 0");
                            const auto mixKept = scalar("SELECT COUNT(*) FROM MixTracks WHERE mix_id = 185");
                            const auto goneRows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND filename = 't5.wav'", keptRoot));

                            const bool unregistered = ansiRoot && rootsAnsi.removeRoot(ansiRoot->id);
                            rootsAnsi.refreshRootStatuses();
                            offlineFoldersAnsi.rebuildOfflineFoldersTable(rootsAnsi);

                            report.check(written && ansiRoot && inMix && unplugged && goneDeleted && unregistered && covered == 1 && scanned &&
                                             nestedKept == 1 && mixKept == 1 && goneRows == 0,
                                std::format(
                                    "#184: with a narrow code page that is not UTF-8 the scan asks the disk about the registered directory, not the one "
                                    "its path reads as (the two differ here: {}; the offline table lists the folder of {} of its track(s); {} track(s) "
                                    "of the nested root, not missing; {} mix row(s); {} row(s) for the deleted file; scan said {})",
                                    pathsDiffer,
                                    covered,
                                    nestedKept,
                                    mixKept,
                                    goneRows,
                                    scanned));
                        }
                    }

                    // Tags are read on several threads (#135). The read is replaced, so that a check can see
                    // what ran when: it records how many reads ran at the same time, and gives each file a title
                    // and a genre named after the file. Everything after the read - the genre's tag id, the row -
                    // happens on the scan's thread, and each row has to end up with its own file's answer.
                    {
                        constexpr int parallelCount = 12;
                        const auto stage = [&](const char *folder)
                        {
                            bool staged = std::filesystem::create_directories(batchRoot / folder, batchEc);
                            for (int n = 1; n <= parallelCount; ++n)
                            {
                                staged = staged && writeSilentWav(file(n, folder), 8);
                            }
                            return staged ? batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / folder) : FolderId{-1};
                        };
                        struct Reads
                        {
                            std::mutex mutex;
                            std::condition_variable changed;
                            int running{0};
                            int mostAtOnce{0};
                            int calls{0};
                        };
                        // Waits, up to five seconds, until `together` reads have run at the same time.
                        const auto readNamed = [](Reads &reads, int together)
                        {
                            return [&reads, together](TrackInfo &info, const std::filesystem::path &path, std::vector<std::string> &genres)
                            {
                                std::unique_lock lock{reads.mutex};
                                ++reads.calls;
                                ++reads.running;
                                reads.mostAtOnce = std::max(reads.mostAtOnce, reads.running);
                                reads.changed.notify_all();
                                reads.changed.wait_for(lock,
                                    std::chrono::seconds{5},
                                    [&]
                                    {
                                        return reads.mostAtOnce >= together;
                                    });
                                --reads.running;
                                const auto stem = pathToString(path.stem());
                                info.title = "title-" + stem;
                                genres = {"genre-" + stem};
                                return ScannedFields::Tags;
                            };
                        };
                        // Rows of the folder whose title, and whose genre, are their own file's.
                        const auto ownAnswers = [&scalar](FolderId folder)
                        {
                            const auto titles = scalar(
                                std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND title = 'title-' || replace(filename, '.wav', '')", folder));
                            const auto genres = scalar(std::format("SELECT COUNT(*) FROM Tracks t JOIN TrackTags tt ON tt.track_id = t.track_id "
                                                                   "JOIN Tags g ON g.tag_id = tt.tag_id "
                                                                   "WHERE t.folder_id = {} AND g.name = 'genre-' || replace(t.filename, '.wav', '')",
                                folder));
                            return std::pair{titles, genres};
                        };

                        {
                            const auto parallelRoot = stage("parallel");
                            Reads reads;
                            TrackScanner scanner{batchDb};
                            TrackScannerTestAccess::setReadFile(scanner, readNamed(reads, 4));
                            TrackScannerTestAccess::setReadThreads(scanner, 4);
                            scanSucceeded = parallelRoot > 0 && scanner.scan({parallelRoot}, false, false, nullptr, nullptr, &neverCancel);
                            const auto [titles, genres] = ownAnswers(parallelRoot);
                            report.check(scanSucceeded && reads.calls == parallelCount && reads.mostAtOnce == 4,
                                std::format("#135: a scan on four reader threads reads four files at the same time ({} of {} read, at most {} at once, "
                                            "scan said {})",
                                    reads.calls,
                                    parallelCount,
                                    reads.mostAtOnce,
                                    scanSucceeded));
                            report.check(titles == parallelCount && genres == parallelCount,
                                std::format("#135: and each row has its own file's title and genre ({} and {} of {})", titles, genres, parallelCount));
                        }

                        // No reader thread can be started: the scan's own thread reads every file.
                        {
                            const auto refusedRoot = stage("refused-readers");
                            Reads reads;
                            TrackScanner scanner{batchDb};
                            TrackScannerTestAccess::setReadFile(scanner, readNamed(reads, 1));
                            TrackScannerTestAccess::setReadThreads(scanner, 4);
                            TrackScannerTestAccess::setBeforeReaderStart(scanner,
                                [](size_t)
                                {
                                    throw std::system_error{std::make_error_code(std::errc::resource_unavailable_try_again), "selftest refuses this thread"};
                                });
                            scanSucceeded = refusedRoot > 0 && scanner.scan({refusedRoot}, false, false, nullptr, nullptr, &neverCancel);
                            const auto [titles, genres] = ownAnswers(refusedRoot);
                            report.check(
                                scanSucceeded && reads.calls == parallelCount && reads.mostAtOnce == 1 && titles == parallelCount && genres == parallelCount,
                                std::format("#135: when no reader thread can start, the scan's thread reads every file ({} of {} read, at most {} at once, "
                                            "{} own titles, {} own genres, scan said {})",
                                    reads.calls,
                                    parallelCount,
                                    reads.mostAtOnce,
                                    titles,
                                    genres,
                                    scanSucceeded));
                        }

                        // A read that throws after it has filled in a field: the new row is the file as the walk
                        // found it, without that field.
                        {
                            std::error_code throwEc;
                            const bool staged = std::filesystem::create_directories(batchRoot / "throwing", throwEc) && writeSilentWav(file(1, "throwing"), 8);
                            const auto throwingRoot = staged ? batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "throwing") : FolderId{-1};
                            TrackScanner scanner{batchDb};
                            TrackScannerTestAccess::setReadFile(scanner,
                                [](TrackInfo &info, const std::filesystem::path &, std::vector<std::string> &genres) -> ScannedFields
                                {
                                    info.title = "half-read";
                                    genres = {"half-read"};
                                    throw std::runtime_error{"selftest read fails halfway"};
                                });
                            scanSucceeded = throwingRoot > 0 && scanner.scan({throwingRoot}, false, false, nullptr, nullptr, &neverCancel);
                            const auto rows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {}", throwingRoot));
                            const auto halfRead = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND title = 'half-read'", throwingRoot));
                            const auto halfGenre = scalar("SELECT COUNT(*) FROM Tags WHERE name = 'half-read'");
                            report.check(scanSucceeded && rows == 1 && halfRead == 0 && halfGenre == 0,
                                std::format("#135: a read that throws halfway leaves no half-read title or genre behind ({} row(s), {} half-read title(s), "
                                            "{} half-read genre(s), scan said {})",
                                    rows,
                                    halfRead,
                                    halfGenre,
                                    scanSucceeded));
                        }

                        // A cancel that comes in while the last chunk is read stops the scan before it removes the
                        // tracks whose files are gone: the new files are written, the gone one and its mix row stay.
                        {
                            std::error_code cancelEc;
                            bool staged = std::filesystem::create_directories(batchRoot / "last-chunk", cancelEc) && writeSilentWav(file(1, "last-chunk"), 8);
                            const auto lastRoot = staged ? batchDb.getFolderDatabase().findOrCreateFolderByPath(batchRoot / "last-chunk") : FolderId{-1};
                            staged = staged && lastRoot > 0 && commitsOfScan({lastRoot}, false) >= 0 && scanSucceeded;
                            const auto goneTrack = scalar(std::format("SELECT track_id FROM Tracks WHERE folder_id = {} AND filename = 't1.wav'", lastRoot));
                            staged = staged && goneTrack > 0 && connection.execute("INSERT INTO Mixes (mix_id, name) VALUES (135, 'Last chunk 135');") &&
                                     connection.execute(std::format(
                                         "INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (135, {}, 0, '{{}}');", goneTrack)) &&
                                     std::filesystem::remove(file(1, "last-chunk"), cancelEc) && writeSilentWav(file(2, "last-chunk"), 8) &&
                                     writeSilentWav(file(3, "last-chunk"), 8);
                            std::atomic<bool> cancel{false};
                            TrackScanner scanner{batchDb};
                            TrackScannerTestAccess::setReadFile(scanner,
                                [&cancel](TrackInfo &info, const std::filesystem::path &path, std::vector<std::string> &)
                                {
                                    cancel = true;
                                    info.title = "title-" + pathToString(path.stem());
                                    return ScannedFields::Tags;
                                });
                            scanSucceeded = staged && scanner.scan({lastRoot}, false, true, nullptr, nullptr, &cancel);
                            const auto newRows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE folder_id = {} AND filename <> 't1.wav'", lastRoot));
                            const auto goneRows = scalar(std::format("SELECT COUNT(*) FROM Tracks WHERE track_id = {}", goneTrack));
                            const auto mixRows = scalar("SELECT COUNT(*) FROM MixTracks WHERE mix_id = 135");
                            report.check(staged && !scanSucceeded && newRows == 2 && goneRows == 1 && mixRows == 1,
                                std::format("#135: a cancel during the last chunk's reads keeps the gone track and its mix row, and writes the new files "
                                            "({} new row(s), {} row(s) for the gone file, {} mix row(s), scan said {})",
                                    newRows,
                                    goneRows,
                                    mixRows,
                                    scanSucceeded));
                        }
                    }
                }

                config::theSettings.uiSettings.showOfflineTracks.set(offlineShownBefore);
            }

            // Every bundled theme loads; they are base16 .yaml files, read through fkYAML (a .toml one would go through
            // toml++). The self test exits before the app loads them, so nothing else here parses a theme. Loaded as
            // the app loads them, from ThemeManager::bundledThemesDirectory; initialize leaves out a file
            // that does not load, so the count of loaded themes is compared with the count of theme files.
            {
                const auto themesPath = ui::ThemeManager::bundledThemesDirectory();
                size_t themeFiles{0};
                std::error_code ec;
                for (const auto &entry : std::filesystem::directory_iterator{themesPath, ec})
                {
                    const auto ext = entry.path().extension().string();
                    themeFiles += entry.is_regular_file() && (ext == ".yaml" || ext == ".yml" || ext == ".toml") ? 1 : 0;
                }
                if (!ec)
                {
                    ui::theThemeManager.initialize(themesPath, "");
                }
                const auto loaded = ui::theThemeManager.getAvailableThemes().size();
                report.check(
                    !ec && themeFiles > 0 && loaded == themeFiles, std::format("every bundled theme loads ({} of {} theme files)", loaded, themeFiles));
            }

            writeResultsFile(resultsPath, "jucyaudio scan self test", report);
            spdlog::info("[SelfTest] Finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

    } // namespace tests
} // namespace jucyaudio
