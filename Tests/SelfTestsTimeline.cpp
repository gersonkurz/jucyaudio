#include <Tests/SelfTestsCommon.h>

namespace jucyaudio
{
    namespace tests
    {
        int runTimelineSelfTest(const std::filesystem::path &selfTestRoot, const std::filesystem::path &databasePath)
        {
            Report report;
            // Its own library again: this suite writes to the mix it builds, and the checks are about
            // what a second writer does to a timeline that is already showing it.
            const auto workRoot = selfTestRoot / "timeline-library";
            const auto resultsPath = selfTestRoot / "timeline-results.txt";

            spdlog::info("[SelfTest] Starting timeline self test. Root: {}", pathToString(selfTestRoot));
            // MixEditorTestAccess::loadMixNow turns waveform preloading off around each loadMix; checked at the end.
            const bool preloadAtStart{config::theSettings.mixEditingSettings.preloadWaveformsOnMixOpen.get()};

            const auto stop = [&report, &resultsPath](const std::string &why)
            {
                report.abort(why);
                writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
                return 1;
            };

            std::error_code ec;
            std::filesystem::remove_all(workRoot, ec);
            if (ec)
            {
                return stop(std::format("Could not clear {}: {}", pathToString(workRoot), ec.message()));
            }

            const auto albumPath = workRoot / kAlbumFolder;
            std::filesystem::create_directories(albumPath, ec);
            if (ec)
            {
                return stop(std::format("Could not create {}: {}", pathToString(albumPath), ec.message()));
            }

            for (int i = 1; i <= kTrackCount; ++i)
            {
                const auto file = albumPath / std::format("tl{:02}.wav", i);
                if (!writeSilentWav(file, static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000)))
                {
                    return stop(std::format("Could not write the fixture {}", pathToString(file)));
                }
            }

            auto &db = theTrackLibrary.getTrackDatabase();
            auto &mixManager = theTrackLibrary.getMixManager();

            if (!db.getLibraryRootManager().addRoot(pathToString(workRoot)).has_value())
            {
                return stop("Could not add the timeline scratch library as a library root.");
            }

            const auto rootFolderId = db.getFolderDatabase().findOrCreateFolderByPath(workRoot);
            if (rootFolderId <= 0 || !runScan({rootFolderId}, false, report, "timeline fixture discovery"))
            {
                return stop("Could not discover the timeline scratch library.");
            }

            const auto tracks = tracksUnder(db, rootFolderId);
            if (static_cast<int>(tracks.size()) != kTrackCount)
            {
                return stop(std::format("Expected {} fixture tracks, found {}.", kTrackCount, tracks.size()));
            }

            std::vector<MixTrack> mixTracks;
            for (const auto &entry : tracks)
            {
                MixTrack mixTrack{};
                mixTrack.trackId = entry.second.trackId;
                mixTrack.orderInMix = static_cast<int>(mixTracks.size());
                mixTrack.cueStart = Duration_t{10 * (mixTrack.orderInMix + 1)};
                mixTrack.cueEnd = Duration_t{kFixtureDurationMs};
                mixTracks.push_back(mixTrack);
            }

            MixInfo mixInfo{};
            mixInfo.name = "SelfTest Timeline Mix";
            mixInfo.totalDuration = Duration_t{kTrackCount * kFixtureDurationMs};
            if (!mixManager.createOrUpdateMix(mixInfo, mixTracks) || mixInfo.mixId <= 0)
            {
                return stop("Could not create the timeline fixture mix.");
            }
            const auto mixId = mixInfo.mixId;
            report.note(std::format("built a {}-track mix (id {}) over its own scratch library", kTrackCount, mixId));

            // --- 1. The loader says when its rows changed ---
            //
            // This is what the timeline's protection is built on, so it is checked on its own first: a
            // guard comparing a number that never moves is not a guard.
            audio::MixProjectLoader loader;
            if (!loader.loadMix(mixId))
            {
                return stop("Could not load the fixture mix into a MixProjectLoader.");
            }

            const auto afterFirstLoad = loader.getContentsGeneration();
            if (!loader.reloadFromDatabase())
            {
                return stop("Could not reload the fixture mix.");
            }
            const auto afterReload = loader.getContentsGeneration();
            report.check(afterReload != afterFirstLoad,
                std::format("a reload changes the contents generation ({} -> {})", afterFirstLoad, afterReload));

            // Through moveRows, which is where the rows are moved and the generation is bumped.
            report.check(loader.moveRows({0}, 0), "a reorder to the position a track already holds succeeds");
            report.check(loader.getContentsGeneration() == afterReload, "that no-op reorder leaves the generation alone");

            report.check(loader.moveRows({0}, 2), "a reorder that actually moves a track succeeds");
            const auto afterReorder = loader.getContentsGeneration();
            report.check(afterReorder != afterReload,
                std::format("an in-place reorder changes the generation ({} -> {})", afterReload, afterReorder));

            // The third way the rows change, and the third bump: removeTrackAtOrder drops a row and
            // renumbers the rest in memory, without a load and without touching the database.
            const auto rowsBeforeRemoval = loader.getMixTracks().size();
            report.check(loader.removeTrackAtOrder(0), "removing a row from the loaded mix in place succeeds");
            report.check(loader.getMixTracks().size() + 1 == rowsBeforeRemoval,
                std::format("that removal took one row out ({} -> {})", rowsBeforeRemoval, loader.getMixTracks().size()));
            const auto afterRemoval = loader.getContentsGeneration();
            report.check(afterRemoval != afterReorder,
                std::format("an in-place removal changes the generation ({} -> {})", afterReorder, afterRemoval));

            // #97: a multi-track reorder no longer dumps the whole mix as a table into the log. It did so in every
            // build, at info level, after every such reorder. After the generation checks, which it would
            // otherwise disturb by bumping the generation itself.
            {
                const auto &rows = loader.getMixTracks();
                if (rows.size() >= 2)
                {
                    const auto previousLogger = spdlog::default_logger();
                    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                    auto captureSinks = previousLogger->sinks();
                    captureSinks.push_back(ring);
                    auto capture = std::make_shared<spdlog::logger>("selftest-capture", captureSinks.begin(), captureSinks.end());
                    // At least info, so the dump - logged at info - would be caught whatever the configured level.
                    capture->set_level(std::min(previousLogger->level(), spdlog::level::info));
                    spdlog::set_default_logger(capture);

                    const bool moved = loader.moveRows({0, 1}, rows.size() >= 3 ? 1 : 0);

                    spdlog::set_default_logger(previousLogger);
                    spdlog::drop("selftest-capture");

                    const auto lines = ring->last_formatted();
                    const auto dumped = std::ranges::any_of(lines,
                        [](const std::string &line)
                        {
                            return line.find("Context dump") != std::string::npos;
                        });
                    report.check(moved, "#97: a two-track reorder succeeds");
#ifdef DEBUG_MIX_LOADING
                    report.check(dumped, "#97: and, with DEBUG_MIX_LOADING defined, dumps the mix as asked");
#else
                    report.check(!dumped, "#97: and does not dump the mix into the log");
#endif
                }
            }

            // #111: dragging rows moves those rows. moveRows takes row indices; the drag used to pass track ids,
            // and a mix holding a track twice moved its first occurrence whichever one was dragged. Checked on
            // the loader's rows as they stand, tagged with distinct gains so the occurrences can be told apart.
            {
                auto &rows = loader.getMixTracks();
                for (size_t i = 0; i < rows.size(); ++i)
                {
                    rows[i].gainAdjustment = 1.0f + static_cast<float>(i);
                }
                const auto gainsNow = [&loader]()
                {
                    std::vector<float> gains;
                    for (const auto &row : loader.getMixTracks())
                    {
                        gains.push_back(row.gainAdjustment);
                    }
                    return gains;
                };
                if (rows.size() >= 3)
                {
                    // Rows 0 and 2 to position 1 of what stays: [r1 r0 r2] - the block keeps its order, row 1 is
                    // not dragged and only moves aside.
                    const bool movedBlock = loader.moveRows({2, 0}, 1);
                    const auto gains = gainsNow();
                    report.check(movedBlock && gains.size() >= 3 && gains[0] == 2.0f && gains[1] == 1.0f && gains[2] == 3.0f,
                        std::format("#111: two dragged rows move as a block, in their order, and only they move ({}, {}, {})",
                            gains.size() > 0 ? gains[0] : -1.0f,
                            gains.size() > 1 ? gains[1] : -1.0f,
                            gains.size() > 2 ? gains[2] : -1.0f));
                    bool numbered = true;
                    for (size_t i = 0; i < loader.getMixTracks().size(); ++i)
                    {
                        numbered = numbered && loader.getMixTracks()[i].orderInMix == static_cast<int>(i);
                    }
                    report.check(numbered, "#111: and the positions are renumbered");

                    // One row to the front: [r2 r1 r0] from [r1 r0 r2].
                    const bool movedOne = loader.moveRows({2}, 0);
                    const auto afterOne = gainsNow();
                    report.check(movedOne && afterOne.size() >= 3 && afterOne[0] == 3.0f && afterOne[1] == 2.0f && afterOne[2] == 1.0f,
                        std::format("#111: a single row dragged to the front lands there ({}, {}, {})",
                            afterOne.size() > 0 ? afterOne[0] : -1.0f,
                            afterOne.size() > 1 ? afterOne[1] : -1.0f,
                            afterOne.size() > 2 ? afterOne[2] : -1.0f));
                    const auto before = gainsNow();
                    report.check(!loader.moveRows({0, 0}, 1) && !loader.moveRows({0}, static_cast<int>(rows.size())) && gainsNow() == before,
                        "#111: a row given twice or a target past the end is refused and changes nothing");
                    report.check(!loader.moveRows({}, -1) && !loader.moveRows({}, static_cast<int>(rows.size()) + 1) && loader.moveRows({}, 0),
                        "#111: an empty drag to a position outside the mix is refused, and one inside it is a no-op");

                    // Two rows at one stored position - a damaged mix - still move: the change is judged by row,
                    // not by the stored position.
                    rows[0].orderInMix = 0;
                    rows[1].orderInMix = 0;
                    const auto beforeTie = gainsNow();
                    const bool movedTie = loader.moveRows({1}, 0);
                    const auto afterTie = gainsNow();
                    report.check(movedTie && afterTie.size() >= 2 && afterTie[0] == beforeTie[1] && afterTie[1] == beforeTie[0],
                        "#111: a row moved past one holding the same stored position really moves");
                }
                else
                {
                    report.check(false, std::format("#111: the fixture mix has at least three rows ({})", rows.size()));
                }
            }

            // #111, through the save: a scratch [A1 B A2] mix with a gain per occurrence, A2 dragged to the front,
            // saved the way the mix view saves it, and read back from the database.
            {
                auto &mixManager = theTrackLibrary.getMixManager();
                const auto source = mixManager.getMixTracks(mixId);
                std::vector<MixTrack> aba;
                if (source.size() >= 2)
                {
                    aba = {source[0], source[1], source[0]};
                    for (size_t i = 0; i < aba.size(); ++i)
                    {
                        aba[i].orderInMix = static_cast<int>(i);
                    }
                    aba[0].gainAdjustment = 1.0f;
                    aba[1].gainAdjustment = 1.5f;
                    aba[2].gainAdjustment = 2.0f;
                }
                MixInfo dragMix{};
                dragMix.name = "SelfTest Drag Reorder Mix";
                const bool created = aba.size() == 3 && mixManager.createOrUpdateMix(dragMix, aba) && dragMix.mixId > 0;
                report.check(created, "#111: a mix [A1 B A2] could be created");
                if (created)
                {
                    audio::MixProjectLoader dragLoader;
                    const bool loaded = dragLoader.loadMix(dragMix.mixId);
                    const bool moved = loaded && dragLoader.moveRows({2}, 0);
                    const bool saved = moved && dragLoader.saveMix(mixManager);
                    std::vector<TrackId> storedIds;
                    std::vector<float> storedGains;
                    for (const auto &row : mixManager.getMixTracks(dragMix.mixId))
                    {
                        storedIds.push_back(row.trackId);
                        storedGains.push_back(row.gainAdjustment);
                    }
                    report.check(loaded && moved && saved, "#111: A2 could be dragged to the front and the mix saved");
                    report.check(storedIds == std::vector<TrackId>{aba[0].trackId, aba[0].trackId, aba[1].trackId} &&
                                     storedGains == std::vector<float>{2.0f, 1.0f, 1.5f},
                        std::format("#111: and the stored mix is [A2 A1 B], each occurrence with its own gain ({} rows)", storedIds.size()));
                    mixManager.removeMix(dragMix.mixId);
                }
            }

            // Back to what the database holds, so the checks below start from a loader that agrees
            // with it - the removal above was in memory only, and the reorder was never saved.
            if (!loader.reloadFromDatabase())
            {
                return stop("Could not reload the fixture mix after the reorder checks.");
            }

            // --- 2. The views survive a reload nobody told the timeline about ---
            //
            // The layout pass reads both halves of every TrackView. While those were pointers into the
            // loader's vectors, the reload below freed everything they addressed and this walk read it.
            juce::AudioFormatManager formats;
            formats.registerBasicFormats();
            juce::AudioThumbnailCache thumbnails{16};
            ui::TimelineComponent timeline{formats, thumbnails};
            timeline.setSize(4000, 600);

            if (!timeline.populateFrom(&loader))
            {
                return stop("The timeline could not be populated from the fixture mix.");
            }
            report.check(timeline.getNumChildComponents() == kTrackCount,
                std::format("the timeline built {} track components (found {})", kTrackCount, timeline.getNumChildComponents()));

            const auto generationBeforeTheReload = loader.getContentsGeneration();
            if (!loader.reloadFromDatabase())
            {
                return stop("Could not reload the mix behind the back of the timeline.");
            }
            report.check(loader.getContentsGeneration() != generationBeforeTheReload,
                "that reload is visible in the generation, which is what the timeline compares against");

            // No repopulation in between, deliberately. Nothing here can assert the absence of a
            // use-after-free - a released allocation often still reads back fine - so what is asserted
            // is that the walk completes and the views are still there afterwards.
            // Through setSize, because resized() is private: a new width runs the same layout pass,
            // which is the walk over every view that used to read the freed vectors.
            timeline.setSize(4200, 600);
            report.check(timeline.getNumChildComponents() == kTrackCount, "the layout pass after that reload leaves the track components intact");

            // --- 3. An edit whose positions came from stale views is refused ---

            // Repopulated first, so the clipboard copy is taken from a timeline that agrees with the
            // loader: what is being tested below is the paste, not the copy.
            if (!timeline.populateFrom(&loader))
            {
                return stop("The timeline could not be repopulated before the clipboard check.");
            }

            auto *const firstComponent = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(0));
            if (firstComponent == nullptr)
            {
                return stop("The first child of the timeline is not a track component.");
            }
            timeline.setSelectedTrack(firstComponent);
            timeline.copySelectedTrackToClipboard();

            const auto rowsBefore = mixManager.getMixTracks(mixId).size();
            if (!loader.reloadFromDatabase())
            {
                return stop("Could not reload the mix before the stale-paste check.");
            }

            timeline.pasteFromClipboard(false);
            const auto rowsAfterStalePaste = mixManager.getMixTracks(mixId).size();
            report.check(rowsAfterStalePaste == rowsBefore,
                std::format("a paste from views the loader has replaced is refused (rows {} -> {})", rowsBefore, rowsAfterStalePaste));

            // The other half of the same guard: it has to let a current timeline through, or it would
            // pass the check above by refusing everything.
            if (!timeline.populateFrom(&loader))
            {
                return stop("The timeline could not be repopulated after the refused paste.");
            }
            timeline.pasteFromClipboard(false);
            const auto rowsAfterFreshPaste = mixManager.getMixTracks(mixId).size();
            report.check(rowsAfterFreshPaste == rowsBefore + 1,
                std::format("the same paste goes through once the views are current again (rows {} -> {})", rowsBefore, rowsAfterFreshPaste));

            // --- 3. A row the timeline cannot resolve still holds its place ---
            //
            // The disagreement this suite exists to pin down. The timeline builds a view only for a
            // mix row whose TrackInfo resolves, so its views are a subsequence of the rows - and it
            // used to chain each view's position off the previous *view*, which meant an offline track
            // pulled everything after it earlier. Playback and the M3U export advanced through every
            // row and so kept the gap; the length the editor reported skipped the row but still took
            // the skipped row's attachTo, which was a third answer again. The picture the user edited
            // on was none of them.
            //
            // The row still has no component - there is nothing to draw - but it keeps its place.
            //
            // Staged over a second connection with foreign keys off, because nothing reachable
            // through the public interfaces can produce it: MixTracks.track_id cascades, so deleting
            // a track the ordinary way takes its mix row with it. Last in this suite, since it leaves
            // the scratch mix pointing at a track that is gone.
            {
                // The fixture mix is built with cue points but no attach points, so every track starts
                // at zero and the components sit on top of each other - a layout in which no rule can
                // be told from another. Give it a real ATTACH chain first: each track hands over at
                // the end of its fixture audio, so the tracks are one duration apart.
                {
                    auto spread = mixManager.getMixTracks(mixId);
                    bool given{true};
                    for (auto &row : spread)
                    {
                        row.attachTo = Duration_t{kFixtureDurationMs};
                        row.attachFrom = Duration_t{0};
                        given = given && mixManager.updateMixTrack(mixId, row);
                    }
                    report.check(given, "the fixture mix could be given a real attach chain to lay out");
                    if (!given)
                    {
                        writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
                        return 1;
                    }
                }

                if (!loader.reloadFromDatabase() || !timeline.populateFrom(&loader))
                {
                    return stop("Could not return the timeline to the loaded mix before the offline check.");
                }

                const auto rows = loader.getMixTracks();
                if (rows.size() < 3 || timeline.getNumChildComponents() != static_cast<int>(rows.size()))
                {
                    return stop("The offline check needs at least three resolved rows to work with.");
                }

                // Where every component sits while everything resolves. Read from the components
                // themselves rather than from the loader, so this is the layout and not the arithmetic.
                const auto viewsBefore = timeline.getNumChildComponents();
                std::vector<int> xBefore;
                for (int i = 0; i < viewsBefore; ++i)
                {
                    xBefore.push_back(timeline.getChildComponent(i)->getX());
                }

                // Which also says the layout is worth reading at all: components that all sat at the
                // same x would agree under any rule, which is how the first version of this check
                // passed while proving nothing.
                report.check(std::ranges::is_sorted(xBefore, std::less_equal<>{}) && xBefore.front() < xBefore.back(),
                    std::format("the attach chain spreads the components out (x {} .. {})", xBefore.front(), xBefore.back()));

                const auto vanishingTrackId = rows[1].trackId;
                {
                    SqliteDatabase saboteur;
                    const bool staged = saboteur.open(pathToString(databasePath)) &&
                        saboteur.execute("PRAGMA foreign_keys = OFF;") &&
                        saboteur.execute(std::format("DELETE FROM Tracks WHERE track_id = {};", vanishingTrackId).c_str());
                    report.check(staged, std::format("the second track ({}) could be made unresolvable", vanishingTrackId));
                    if (!staged)
                    {
                        writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
                        return 1;
                    }
                }

                if (!loader.reloadFromDatabase() || !timeline.populateFrom(&loader))
                {
                    return stop("Could not repopulate the timeline after the second track went missing.");
                }

                // Stated on its own, because the other half of telling a failed query from an offline
                // track is that an offline track must not be treated as a failure. The query answered
                // with fewer rows than the mix has, and that is a mix the user can still open and edit.
                report.check(loader.isLoaded(), "a mix with a track that cannot be resolved still loads");

                report.check(timeline.getNumChildComponents() == viewsBefore - 1,
                    std::format("the unresolvable row gets no component ({} -> {})", viewsBefore, timeline.getNumChildComponents()));
                report.check(loader.getMixTracks().size() == rows.size(),
                    std::format("but its row is still in the mix ({} rows)", loader.getMixTracks().size()));

                // The check the whole change is about: every surviving track is drawn exactly where it
                // was, so the missing one leaves a gap instead of pulling the rest earlier. Row 1 is
                // the one that went, so the components now correspond to rows 0, 2, 3, ...
                std::vector<int> xExpected{xBefore};
                xExpected.erase(xExpected.begin() + 1);

                std::vector<int> xAfter;
                for (int i = 0; i < timeline.getNumChildComponents(); ++i)
                {
                    xAfter.push_back(timeline.getChildComponent(i)->getX());
                }

                const auto joined = [](const std::vector<int> &values)
                {
                    std::string text;
                    for (const auto value : values)
                    {
                        text += (text.empty() ? "" : ",") + std::to_string(value);
                    }
                    return text;
                };

                report.check(xAfter == xExpected,
                    std::format("every track after the missing one is drawn where it always was, gap and all (got {}, expected {})",
                        joined(xAfter),
                        joined(xExpected)));
            }

            // --- 3b. A track that is not at 44.1 kHz is resampled at each sample's own position (#197) ---
            //
            // The exporter resampled such a track one 4096-sample block at a time, from a whole number of
            // source samples and a start position rounded down. The position was wrong by up to a source
            // sample and was set again at every block, which a tone shows as an error of 0.15 of its
            // amplitude at 1 kHz. Linear interpolation at the right position is within 0.003.
            {
                // A library of one file, a mix of that one track, exported to WAV and read back whole.
                struct ExportedTrack
                {
                    bool exported{false};
                    std::filesystem::path sourceFile;
                    double sampleRate{0.0};
                    juce::AudioBuffer<float> audio;
                };
                const auto exportOneTrack = [&](const std::string &name,
                                                const std::string &fileName,
                                                const std::function<bool(const std::filesystem::path &)> &writeFixture,
                                                Duration_t cueStart,
                                                Duration_t startsAt = Duration_t{0}) -> std::optional<ExportedTrack>
                {
                    const auto root = selfTestRoot / std::format("timeline-resample-{}", name);
                    std::error_code rootEc;
                    std::filesystem::remove_all(root, rootEc);
                    std::filesystem::create_directories(root, rootEc);
                    ExportedTrack result;
                    result.sourceFile = root / fileName;
                    const std::string leadInName{"leadin.wav"};
                    const bool leadInWritten =
                        startsAt <= Duration_t{0} || writeSilentWav(root / leadInName, static_cast<uint32_t>(44100 * (startsAt.count() / 1000 + 1)));
                    if (rootEc || !leadInWritten || !writeFixture(result.sourceFile) || !db.getLibraryRootManager().addRoot(pathToString(root)).has_value())
                    {
                        return std::nullopt;
                    }
                    const auto folderId = db.getFolderDatabase().findOrCreateFolderByPath(root);
                    if (folderId <= 0 || !runScan({folderId}, false, report, std::format("{} fixture discovery", name)))
                    {
                        return std::nullopt;
                    }
                    const auto tracks = tracksUnder(db, folderId);
                    if (tracks.size() != (startsAt > Duration_t{0} ? 2u : 1u) || !tracks.contains(fileName))
                    {
                        return std::nullopt;
                    }

                    std::vector<MixTrack> rows;
                    if (startsAt > Duration_t{0})
                    {
                        // Silence in front, so that the track starts somewhere else than at sample 0.
                        MixTrack lead{};
                        lead.trackId = tracks.at(leadInName).trackId;
                        lead.orderInMix = 0;
                        lead.attachTo = startsAt;
                        lead.attachFrom = Duration_t{0};
                        rows.push_back(lead);
                    }
                    MixTrack row{};
                    row.trackId = tracks.at(fileName).trackId;
                    row.orderInMix = static_cast<int>(rows.size());
                    row.cueStart = cueStart;
                    row.attachTo = Duration_t{1000};
                    row.attachFrom = Duration_t{0};
                    rows.push_back(row);
                    MixInfo mixInfo{};
                    mixInfo.name = std::format("SelfTest Export Resample Mix {}", name);
                    if (!mixManager.createOrUpdateMix(mixInfo, rows) || mixInfo.mixId <= 0)
                    {
                        return std::nullopt;
                    }

                    audio::ActiveExportSettings settings{};
                    settings.outputPath = selfTestRoot / std::format("timeline-resample-{}.wav", name);
                    std::filesystem::remove(settings.outputPath, rootEc);
                    const auto exportResult = audio::MixExporter{}.exportMixToFile(mixInfo.mixId, settings, nullptr);
                    result.exported = exportResult.success;

                    juce::AudioFormatManager formatsForReading;
                    formatsForReading.registerBasicFormats();
                    std::unique_ptr<juce::AudioFormatReader> reader{
                        formatsForReading.createReaderFor(juce::File{juce::String{pathToString(settings.outputPath)}})};
                    if (exportResult.success && reader != nullptr)
                    {
                        result.sampleRate = reader->sampleRate;
                        result.audio.setSize(static_cast<int>(reader->numChannels), static_cast<int>(reader->lengthInSamples));
                        result.exported = reader->read(&result.audio, 0, static_cast<int>(reader->lengthInSamples), 0, true, true);
                    }
                    return result;
                };

                // 48 kHz PCM, a 1 kHz tone.
                constexpr double kToneHz = 1000.0;
                const auto sine = exportOneTrack(
                    "pcm48k",
                    "sine48k.wav",
                    [](const std::filesystem::path &file)
                    {
                        return writeSineWav(file, 48000, 2 * 48000, kToneHz, 12000.0);
                    },
                    Duration_t{0});
                if (!sine)
                {
                    return stop("Could not set up the 48 kHz export fixture.");
                }
                report.check(sine->exported && sine->sampleRate == 44100.0 && sine->audio.getNumSamples() >= 2 * 44100 - 4410,
                    std::format("#197: a mix of one 48 kHz track exports at 44.1 kHz, about two seconds long ({} Hz, {} samples)",
                        sine->sampleRate,
                        sine->audio.getNumSamples()));
                if (sine->audio.getNumSamples() >= 2 * 44100 - 4410)
                {
                    // The middle of the track, clear of any fade at its ends, and across sixteen block borders.
                    constexpr int kFirst = 4410;
                    constexpr int kCount = 44100 + 44100 / 2;

                    // The tone the track holds, at the time of each output sample. Its level in the export is
                    // whatever the exporter's gain made it, so the level is fitted and the shape is compared.
                    const auto toneAt = [](int sample)
                    {
                        return std::sin(2.0 * std::numbers::pi * kToneHz * sample / 44100.0);
                    };
                    double dot{0.0};
                    double power{0.0};
                    for (int i = kFirst; i < kFirst + kCount; ++i)
                    {
                        dot += sine->audio.getSample(0, i) * toneAt(i);
                        power += toneAt(i) * toneAt(i);
                    }
                    const double level = dot / power;
                    double worst{0.0};
                    for (int i = kFirst; i < kFirst + kCount; ++i)
                    {
                        worst = std::max(worst, std::abs(sine->audio.getSample(0, i) - level * toneAt(i)));
                    }
                    const double relative = level > 0.0 ? worst / level : 1.0;
                    report.check(level > 0.05 && relative < 0.02,
                        std::format(
                            "#197: every exported sample is the tone at that sample's time (level {:.3f}, largest error {:.4f} of it; under 0.02 wanted)",
                            level,
                            relative));
                }

                // 32 kHz, starting 10 ms before its first sample (a negative cue start), and that first sample
                // is loud: a cosine. Output samples 0 to 440 lie before the file and are silent; sample 441 is
                // the file's first sample exactly (441 * 32000 / 44100 - 320 = 0). Interpolating towards the
                // first sample from the silence in front of it would put 27% of it into sample 440.
                const auto early = exportOneTrack(
                    "presilence",
                    "cosine32k.wav",
                    [](const std::filesystem::path &file)
                    {
                        return writeSineWav(file, 32000, 32000, 500.0, 12000.0, std::numbers::pi / 2.0);
                    },
                    Duration_t{-10});
                if (!early)
                {
                    return stop("Could not set up the pre-silence export fixture.");
                }
                if (early->exported && early->audio.getNumSamples() > 441)
                {
                    float loudestBefore{0.0f};
                    for (int i = 0; i <= 440; ++i)
                    {
                        loudestBefore = std::max(loudestBefore, std::abs(early->audio.getSample(0, i)));
                    }
                    const float first = early->audio.getSample(0, 441);
                    report.check(loudestBefore < 1.0e-4f && first > 0.3f,
                        std::format("#197: a resampled track with a negative cue start is silent up to its first sample (loudest of samples 0 to 440: {:.4f}; "
                                    "sample 441: {:.3f}, the file's first sample at 0.366)",
                            loudestBefore,
                            first));
                }
                else
                {
                    report.check(false, std::format("#197: the pre-silence mix exports ({} samples)", early->audio.getNumSamples()));
                }

                // The export against the source file itself: the file decoded in one sequential read and
                // interpolated at each output sample's position, compared with every sample the export wrote,
                // through the end of the file.
                //
                // This is what shows whether the exporter reads the source in sequence. A block needs the
                // source sample its predecessor ended on, and JUCE's MP3 reader does not return the same
                // samples for a read that goes back, or skips, as for one that continues: asked for the
                // ranges this resampler needs, each starting a sample or two before the last one ended, it
                // returned other samples from the third block on. So the resampler keeps what it has read
                // and continues, and for an MP3 this comparison fails when it does not.
                const auto compareWithSequentialDecode = [&report](const ExportedTrack &track, const std::string &what, double sourceRate, int startSample = 0)
                {
                    juce::AudioFormatManager formatsForReading;
                    formatsForReading.registerBasicFormats();
                    std::unique_ptr<juce::AudioFormatReader> source{
                        formatsForReading.createReaderFor(juce::File{juce::String{pathToString(track.sourceFile)}})};
                    const bool readable = track.exported && source != nullptr && source->sampleRate == sourceRate && source->lengthInSamples > 0 &&
                                          track.audio.getNumSamples() > 44100;
                    report.check(readable,
                        std::format("#197: a mix of one {} exports ({} Hz source, {} source samples, {} exported)",
                            what,
                            source ? source->sampleRate : 0.0,
                            source ? source->lengthInSamples : 0,
                            track.audio.getNumSamples()));
                    if (!readable)
                    {
                        return;
                    }

                    const auto sourceLength = static_cast<int>(source->lengthInSamples);
                    // Two samples of silence after the end, for the interpolation's upper neighbour.
                    juce::AudioBuffer<float> decoded{1, sourceLength + 2};
                    decoded.clear();
                    if (!source->read(&decoded, 0, sourceLength, 0, true, false))
                    {
                        report.check(false, std::format("#197: the {} could be decoded in one read", what));
                        return;
                    }
                    const float *in = decoded.getReadPointer(0);

                    double worst{0.0};
                    int worstAt{-1};
                    double loudest{0.0};
                    for (int i = 0; i < track.audio.getNumSamples(); ++i)
                    {
                        // Silence in front of the track, where it does not start the mix.
                        const double position = (i - startSample) * sourceRate / 44100.0;
                        const auto index = static_cast<int>(position);
                        double expected{0.0};
                        if (i >= startSample && index < sourceLength)
                        {
                            const double fraction = position - index;
                            expected = in[index] + fraction * (in[index + 1] - in[index]);
                        }
                        const double error = std::abs(track.audio.getSample(0, i) - expected);
                        if (error > worst)
                        {
                            worst = error;
                            worstAt = i;
                        }
                        loudest = std::max(loudest, std::abs(expected));
                    }
                    const auto lastSourceSampleReached = static_cast<juce::int64>((track.audio.getNumSamples() - 1 - startSample) * sourceRate / 44100.0);
                    // 16-bit output: half a step is 0.000015.
                    report.check(worst < 1.0e-4 && loudest > 0.1,
                        std::format("#197: the export of the {} is its sequential decode at each sample's position ({} samples compared, largest "
                                    "difference {:.6f} at sample {}, loudest {:.3f}; the export reaches source sample {} of {})",
                            what,
                            track.audio.getNumSamples(),
                            worst,
                            worstAt,
                            loudest,
                            lastSourceSampleReached,
                            sourceLength));
                };

                // 48 kHz MP3: the reader that does not seek exactly.
                const auto mp3 = exportOneTrack(
                    "mp3",
                    "tones48k.mp3",
                    [](const std::filesystem::path &file)
                    {
                        return writeTwoToneMp3(file, 48000, 2 * 48000);
                    },
                    Duration_t{0});
                // 96 kHz: more than two source samples per output sample, so a block starts past the sample
                // the last one ended on, and the samples between are read and not used.
                const auto fast = exportOneTrack(
                    "pcm96k",
                    "sine96k.wav",
                    [](const std::filesystem::path &file)
                    {
                        return writeSineWav(file, 96000, 2 * 96000, 1000.0, 12000.0);
                    },
                    Duration_t{0});
                // 32 kHz: fewer source samples than output samples, so a block starts up to two samples
                // before the end of the last one.
                const auto slow = exportOneTrack(
                    "pcm32k",
                    "sine32k.wav",
                    [](const std::filesystem::path &file)
                    {
                        return writeSineWav(file, 32000, 2 * 32000, 1000.0, 12000.0);
                    },
                    Duration_t{0});
                // 32 kHz again, starting at 10,031 ms: output sample 442,367, the last sample of a block. The
                // track's first block is that one sample, made from source samples 0 and 1, and the second
                // block starts between those two and keeps both.
                const auto late = exportOneTrack(
                    "late32k",
                    "sine32k.wav",
                    [](const std::filesystem::path &file)
                    {
                        return writeSineWav(file, 32000, 2 * 32000, 1000.0, 12000.0, std::numbers::pi / 2.0);
                    },
                    Duration_t{0},
                    Duration_t{10031});
                if (!mp3 || !fast || !slow || !late)
                {
                    return stop("Could not set up the MP3, 96 kHz and 32 kHz export fixtures.");
                }
                compareWithSequentialDecode(*mp3, "48 kHz MP3", 48000.0);
                compareWithSequentialDecode(*fast, "96 kHz WAV", 96000.0);
                compareWithSequentialDecode(*slow, "32 kHz WAV", 32000.0);
                compareWithSequentialDecode(*late, "32 kHz WAV that starts on the last sample of a block", 32000.0, 442367);
            }

            // --- 4. The exported file, against real PCM ---
            //
            // Two separate statements, and the second is not the one you would guess.
            //
            // With every track resolved, the samples that come out have to sit where the ATTACH chain
            // says - checked against the file rather than against the positions the exporter computed,
            // so the shared walk is verified end to end.
            //
            // With a track unresolvable, the export does not render a gap: prepareActiveTrackSources
            // refuses the whole export the moment a row has no TrackInfo. So there is no output to
            // compare, and the contract worth pinning is the refusal itself. The positions the
            // exporter now shares with everything else are therefore not observable in a file for
            // that case - they matter to the length the editor reports, the M3U export, playback and
            // the timeline.
            //
            // Its own library, with audible fixtures: everything else here is silent, and an onset
            // cannot be found in silence.
            {
                const auto exportRoot = selfTestRoot / "timeline-export";
                std::filesystem::remove_all(exportRoot, ec);
                std::filesystem::create_directories(exportRoot, ec);
                if (ec)
                {
                    return stop(std::format("Could not create {}: {}", pathToString(exportRoot), ec.message()));
                }

                constexpr uint32_t kToneSamples = 44100; // one second each
                for (int i = 1; i <= 3; ++i)
                {
                    if (!writeSilentWav(exportRoot / std::format("tone{:02}.wav", i), kToneSamples, 12000))
                    {
                        return stop("Could not write the audible export fixtures.");
                    }
                }

                if (!db.getLibraryRootManager().addRoot(pathToString(exportRoot)).has_value())
                {
                    return stop("Could not add the export fixture library as a root.");
                }
                const auto exportFolderId = db.getFolderDatabase().findOrCreateFolderByPath(exportRoot);
                if (exportFolderId <= 0 || !runScan({exportFolderId}, false, report, "export fixture discovery"))
                {
                    return stop("Could not discover the export fixture library.");
                }

                const auto toneTracks = tracksUnder(db, exportFolderId);
                if (toneTracks.size() != 3)
                {
                    return stop(std::format("Expected 3 audible fixtures, found {}.", toneTracks.size()));
                }

                // One second of audio each, handing over at two seconds, so the three sit at 0, 2 and 4
                // seconds with a second of silence between them. The silence is what makes the onsets
                // findable: three tracks butted together are one continuous loud run.
                std::vector<MixTrack> toneMix;
                for (const auto &entry : toneTracks)
                {
                    MixTrack row{};
                    row.trackId = entry.second.trackId;
                    row.orderInMix = static_cast<int>(toneMix.size());
                    row.attachTo = Duration_t{2000};
                    row.attachFrom = Duration_t{0};
                    toneMix.push_back(row);
                }

                MixInfo toneMixInfo{};
                toneMixInfo.name = "SelfTest Export Gap Mix";
                if (!mixManager.createOrUpdateMix(toneMixInfo, toneMix) || toneMixInfo.mixId <= 0)
                {
                    return stop("Could not create the export fixture mix.");
                }

                // Where each track's audio begins in an exported file, and how long that file is. A run
                // is a stretch of loud samples with silence before it; the fixtures are square waves,
                // so a track is uniformly loud from its first sample and the runs are its tracks.
                struct RenderedAudio
                {
                    std::vector<int64_t> onsets;
                    int64_t totalSamples{-1};
                    int64_t lastLoud{-1};
                };

                const auto renderedAudioOf = [&report](const std::filesystem::path &file)
                {
                    RenderedAudio rendered;

                    juce::AudioFormatManager formatsForReading;
                    formatsForReading.registerBasicFormats();
                    std::unique_ptr<juce::AudioFormatReader> reader{
                        formatsForReading.createReaderFor(juce::File{juce::String{pathToString(file)}})};
                    if (!reader)
                    {
                        report.abort(std::format("Could not read back {}", pathToString(file)));
                        return rendered;
                    }

                    rendered.totalSamples = reader->lengthInSamples;
                    juce::AudioBuffer<float> audio{static_cast<int>(reader->numChannels), static_cast<int>(rendered.totalSamples)};
                    reader->read(&audio, 0, static_cast<int>(rendered.totalSamples), 0, true, true);

                    bool inRun{false};
                    for (int64_t i = 0; i < rendered.totalSamples; ++i)
                    {
                        const bool loud = std::abs(audio.getSample(0, static_cast<int>(i))) > 0.05f;
                        if (loud && !inRun)
                        {
                            rendered.onsets.push_back(i);
                        }
                        if (loud)
                        {
                            rendered.lastLoud = i;
                        }
                        inRun = loud;
                    }
                    return rendered;
                };

                audio::ActiveExportSettings toneSettings{};
                toneSettings.outputPath = exportRoot / "whole.wav";
                const audio::MixExporter toneExporter{};

                const auto wholeExport = toneExporter.exportMixToFile(toneMixInfo.mixId, toneSettings, nullptr);
                report.check(wholeExport.success, std::format("the three-track mix exports (said: '{}')", wholeExport.message));
                if (!wholeExport.success)
                {
                    writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
                    return 1;
                }

                // What the ATTACH chain says, checked against the samples that came out. A tolerance,
                // because the exporter may fade a track in and the threshold then trips a little late;
                // 50 ms is far tighter than the 2000 ms a misplaced track would be out by.
                const auto rendered = renderedAudioOf(toneSettings.outputPath);
                const std::vector<int64_t> expectedOnsets{0, 88200, 176400};
                report.check(rendered.onsets.size() == expectedOnsets.size(),
                    std::format("the exported file holds three separate tracks (found {})", rendered.onsets.size()));

                if (rendered.onsets.size() == expectedOnsets.size())
                {
                    bool placed{true};
                    for (size_t i = 0; i < expectedOnsets.size(); ++i)
                    {
                        placed = placed && std::llabs(rendered.onsets[i] - expectedOnsets[i]) < 2205;
                    }
                    report.check(placed,
                        std::format("and each one starts where the attach chain puts it (samples {}, {}, {}; expected 0, 88200, 176400)",
                            rendered.onsets[0],
                            rendered.onsets[1],
                            rendered.onsets[2]));
                }

                // A row cued 500 ms into its one-second tone, with an envelope that silences the file from 700 ms on.
                // Envelope times count from the start of the file (#229), so the export is loud for the first 200 ms of
                // the row and quiet after; read from the row's start instead, the step would fall after the row's end.
                {
                    MixTrack cued{};
                    cued.trackId = toneMix[0].trackId;
                    cued.orderInMix = 0;
                    cued.cueStart = Duration_t{500};
                    cued.envelopePoints = {
                        {Duration_t{0}, VOLUME_NORMALIZATION}, {Duration_t{699}, VOLUME_NORMALIZATION}, {Duration_t{700}, 0}, {Duration_t{1000}, 0}};
                    std::vector<MixTrack> cuedRows{cued};
                    MixInfo cuedMixInfo{};
                    cuedMixInfo.name = "SelfTest Export Cued Envelope";
                    const bool created = mixManager.createOrUpdateMix(cuedMixInfo, cuedRows) && cuedMixInfo.mixId > 0;
                    audio::ActiveExportSettings cuedSettings{};
                    cuedSettings.outputPath = exportRoot / "cued.wav";
                    const auto cuedExport = created ? toneExporter.exportMixToFile(cuedMixInfo.mixId, cuedSettings, nullptr) : audio::ExportResult{};
                    const auto cuedAudio = cuedExport.success ? renderedAudioOf(cuedSettings.outputPath) : RenderedAudio{};
                    constexpr int64_t kStepAt = 8820; // 200 ms at 44.1 kHz
                    report.check(created && cuedExport.success && !cuedAudio.onsets.empty() && cuedAudio.onsets.front() < 441 &&
                                     std::llabs(cuedAudio.lastLoud - kStepAt) < 441,
                        std::format("#229: an exported row applies its envelope at file times: loud from its start until 200 ms in (exported: {}; first "
                                    "loud sample {}, last {}, expected about 0 and {} of {})",
                            cuedExport.success,
                            cuedAudio.onsets.empty() ? -1 : cuedAudio.onsets.front(),
                            cuedAudio.lastLoud,
                            kStepAt,
                            cuedAudio.totalSamples));
                    if (created)
                    {
                        mixManager.removeMix(cuedMixInfo.mixId);
                    }
                }

                // Now the middle one goes, the same way as above: over its own connection with foreign
                // keys off, because the cascade would take the mix row with it.
                const auto middleTrackId = toneMix[1].trackId;
                {
                    SqliteDatabase saboteur;
                    const bool staged = saboteur.open(pathToString(databasePath)) &&
                        saboteur.execute("PRAGMA foreign_keys = OFF;") &&
                        saboteur.execute(std::format("DELETE FROM Tracks WHERE track_id = {};", middleTrackId).c_str());
                    report.check(staged, std::format("the middle exported track ({}) could be made unresolvable", middleTrackId));
                    if (!staged)
                    {
                        writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
                        return 1;
                    }
                }

                // And the contract when one cannot be resolved, which is not "render a gap":
                // prepareActiveTrackSources refuses the whole export rather than producing a mix that
                // is quietly missing a track. Pinned down because it is the reason the exporter's
                // positions are not observable in a file for this case - and because a change that
                // made the export tolerant would need the index coupling in contributeFromActiveSource
                // dealt with first, which the comment there now says.
                //
                // Re-exported over the file the first export produced, which is the ordinary way to
                // update one, and the case that used to destroy it: the target was deleted to make the
                // writer before either of the steps that can fail had run.
                const auto reExportedPath = toneSettings.outputPath;
                const auto gappedExport = toneExporter.exportMixToFile(toneMixInfo.mixId, toneSettings, nullptr);
                report.check(!gappedExport.success, "an export whose track cannot be resolved is refused, not rendered short");

                // The file that was already there is still there, and is still the mix that was
                // exported into it - not truncated, not emptied, not replaced by a partial render.
                report.check(std::filesystem::exists(reExportedPath, ec), "the export it was written over still exists");
                if (std::filesystem::exists(reExportedPath, ec))
                {
                    const auto survivor = renderedAudioOf(reExportedPath);
                    report.check(survivor.totalSamples == rendered.totalSamples,
                        std::format("and is the same length as before the failed re-export ({} vs {} samples)",
                            survivor.totalSamples,
                            rendered.totalSamples));
                    report.check(survivor.onsets == rendered.onsets,
                        std::format("with its tracks still where they were ({} runs)", survivor.onsets.size()));
                }

                // And nothing is left lying beside it. The partial file is what the render actually
                // wrote to; a failed export has to take it away again.
                auto partialPath{reExportedPath};
                partialPath += ".jucyaudio-part";
                report.check(!std::filesystem::exists(partialPath, ec),
                    std::format("and the partial render was cleaned up ({})", pathToString(partialPath)));

                // --- A re-export that succeeds does replace the file ---
                //
                // The other half, and the one a preservation change can quietly break: every check so
                // far would pass if the commit never happened at all. The mix is shortened first, so
                // the replacement is provable from the bytes rather than from a timestamp - the file
                // that comes out has to be the new render and not the old one left in place.
                {
                    auto shortened = mixManager.getMixTracks(toneMixInfo.mixId);
                    report.check(shortened.size() == 3, std::format("the export fixture still has three rows (has {})", shortened.size()));

                    // The row whose track went missing is put back, so the mix can render again, and
                    // the last one is dropped so the result is visibly shorter than what is on disk.
                    bool restored{true};
                    for (auto &row : shortened)
                    {
                        row.attachTo = Duration_t{1000};
                        restored = restored && mixManager.updateMixTrack(toneMixInfo.mixId, row);
                    }
                    report.check(restored, "the export fixture could be given a shorter attach chain");

                    // The unresolvable row is still unresolvable, so the render would still be refused.
                    // Put the track back the same way it was taken away.
                    {
                        SqliteDatabase restorer;
                        const bool putBack = restorer.open(pathToString(databasePath)) &&
                            restorer.execute("PRAGMA foreign_keys = OFF;") &&
                            restorer.execute(std::format("INSERT INTO Tracks (track_id, folder_id, filename, title, duration) "
                                                         "SELECT {}, folder_id, 'tone02.wav', 'restored', duration FROM Tracks WHERE track_id = {};",
                                middleTrackId,
                                toneMix[0].trackId)
                                                 .c_str());
                        report.check(putBack, "the missing track could be put back for the replacement check");
                    }

                    const auto replacement = toneExporter.exportMixToFile(toneMixInfo.mixId, toneSettings, nullptr);
                    report.check(replacement.success, std::format("the shortened mix re-exports over the old file (said: '{}')", replacement.message));

                    if (replacement.success)
                    {
                        const auto replaced = renderedAudioOf(reExportedPath);
                        report.check(replaced.totalSamples > 0 && replaced.totalSamples != rendered.totalSamples,
                            std::format("and the file on disk is the new render, not the old one ({} vs {} samples)",
                                replaced.totalSamples,
                                rendered.totalSamples));
                        report.check(!std::filesystem::exists(partialPath, ec), "with no partial left beside it");
                    }
                }

                // --- Cancelling an export stops it, and keeps what was there ---
                //
                // The progress callback is the cancel button: it returns false to say stop, and being a
                // parameter of exportMixToFile it needs nothing of the export to be injectable. A failed
                // write is checked further down and takes more arranging - see the block that subclasses
                // the WAV export - but neither of them needs a hook that exists only for the test.
                //
                // The callback used to return void, and the two callers that wanted to cancel already
                // handed back `!shouldCancel` for std::function to discard. So the render ran to
                // completion and wrote the file anyway, over whatever was there.
                {
                    const auto beforeCancelling = renderedAudioOf(reExportedPath);
                    report.check(beforeCancelling.totalSamples > 0, "there is a finished export to protect from a cancelled one");

                    // The mix is lengthened again first, so that "the file did not change" means
                    // something. Cancelling a render of the same mix that is already on disk would
                    // produce an identical file if the cancel were ignored, and the check below could
                    // not tell the two apart.
                    {
                        auto lengthened = mixManager.getMixTracks(toneMixInfo.mixId);
                        bool given{true};
                        for (auto &row : lengthened)
                        {
                            row.attachTo = Duration_t{2000};
                            given = given && mixManager.updateMixTrack(toneMixInfo.mixId, row);
                        }
                        report.check(given, "the mix could be lengthened, so a completed render would differ from the file on disk");
                    }

                    // Everything before the render is allowed through, and the first report from the
                    // mixing loop is refused. So this is a cancel in the middle of rendering and not a
                    // refusal at the "Starting export..." report, which is its own case: nothing has
                    // been written then, and run() refuses before the first block rather than after it.
                    //
                    // Only the render's own reports are counted. The export also reports starting and
                    // reports the error afterwards, and those say nothing about whether it stopped; the
                    // mixing loop's messages are the ones that mean "another block went to disk".
                    int renderReports{0};
                    const auto cancelled = toneExporter.exportMixToFile(toneMixInfo.mixId,
                        toneSettings,
                        [&renderReports](float, const std::string &message)
                        {
                            if (!message.starts_with("Exporting WAV..."))
                            {
                                return true;
                            }
                            ++renderReports;
                            return false;
                        });

                    report.check(!cancelled.success, "a cancelled export reports failure rather than success");

                    // The count is what proves it stopped. A render that ignored the answer would report
                    // once per block - about thirty times for this mix - and then finish.
                    report.check(renderReports == 1,
                        std::format("and it stopped at the first refusal rather than running on ({} render reports)", renderReports));

                    // Which is the point of stopping: the file the user already had is still theirs.
                    const auto afterCancelling = renderedAudioOf(reExportedPath);
                    report.check(afterCancelling.totalSamples == beforeCancelling.totalSamples,
                        std::format("the export that was already there is untouched ({} vs {} samples)",
                            afterCancelling.totalSamples,
                            beforeCancelling.totalSamples));
                    report.check(afterCancelling.onsets == beforeCancelling.onsets, "with its tracks still where they were");
                    report.check(!std::filesystem::exists(partialPath, ec), "and the cancelled render left no partial behind");

                    // Refusing the very first report, before any work is done. The contract is that
                    // false means stop, so this has to stop too - not set up, write a block, and then
                    // notice at the next report.
                    int reportsBeforeRefusing{0};
                    const auto refusedAtOnce = toneExporter.exportMixToFile(toneMixInfo.mixId,
                        toneSettings,
                        [&reportsBeforeRefusing](float, const std::string &)
                        {
                            ++reportsBeforeRefusing;
                            return false;
                        });

                    report.check(!refusedAtOnce.success, "refusing the very first report cancels the export too");
                    report.check(reportsBeforeRefusing == 2,
                        std::format("and nothing is rendered after it - only the start and the error are reported ({} reports)",
                            reportsBeforeRefusing));
                    report.check(renderedAudioOf(reExportedPath).totalSamples == beforeCancelling.totalSamples,
                        "the file that was already there survives that too");

                    // And the last moment there is: after the render has finished and the file has been
                    // closed, patched and validated, with only the commit left. Everything else is
                    // allowed through, so this cancels at exactly one point and nowhere earlier - the
                    // whole mix really is rendered before it is thrown away.
                    //
                    // The gate there used to read what the last report had left behind rather than
                    // asking again, and closing a WAV means patching its header and reading it back, so
                    // a cancel during that work would have been answered with a stale yes.
                    int lateReports{0};
                    const auto cancelledAtTheEnd = toneExporter.exportMixToFile(toneMixInfo.mixId,
                        toneSettings,
                        [&lateReports](float, const std::string &message)
                        {
                            if (!message.starts_with("Saving the exported file"))
                            {
                                return true;
                            }
                            ++lateReports;
                            return false;
                        });

                    report.check(!cancelledAtTheEnd.success, "cancelling while the finished file is being saved still cancels");
                    report.check(lateReports == 1,
                        std::format("and that question is asked exactly once, immediately before the commit ({} times)", lateReports));

                    const auto afterLateCancel = renderedAudioOf(reExportedPath);
                    report.check(afterLateCancel.totalSamples == beforeCancelling.totalSamples,
                        std::format("the export that was already there is still untouched ({} vs {} samples)",
                            afterLateCancel.totalSamples,
                            beforeCancelling.totalSamples));
                    report.check(!std::filesystem::exists(partialPath, ec), "and the finished render was discarded rather than committed");
                }

                // --- The mixing loop reports its first and last block, and otherwise at most every 50 ms (#153) ---
                //
                // It used to report every block, about thirty times for this mix. The bound is taken from the
                // time the export really took, so a slow machine is allowed the reports it is due.
                const auto countRenderReports = [&](audio::ActiveExportSettings settings, const std::filesystem::path &target, std::string_view prefix)
                {
                    settings.outputPath = target;
                    int renderReports{0};
                    float firstProgress{-1.0f};
                    float lastProgress{-1.0f};
                    const auto started = std::chrono::steady_clock::now();
                    const auto counted = toneExporter.exportMixToFile(toneMixInfo.mixId,
                        settings,
                        [&](float progress, const std::string &message)
                        {
                            if (message.starts_with(prefix))
                            {
                                firstProgress = renderReports == 0 ? progress : firstProgress;
                                lastProgress = progress;
                                ++renderReports;
                            }
                            return true;
                        });
                    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
                    const auto allowed = elapsedMs / 50 + 2;
                    report.check(counted.success && renderReports >= 1 && renderReports <= allowed && firstProgress < 0.5f && lastProgress >= 1.0f,
                        std::format("#153: '{}' is reported for the first block, the last block and at most every 50 ms between ({} reports in "
                                    "{} ms, {} allowed; first at {:.2f}, last at {:.2f}; said: '{}')",
                            prefix,
                            renderReports,
                            elapsedMs,
                            allowed,
                            firstProgress,
                            lastProgress,
                            counted.message));

                    // A cancel through a report the interval lets through. The first render report waits out the
                    // interval, so the next block is due; that report is refused. It has to arrive before the last
                    // block, the export has to fail, and the file the export above left has to stay as it was.
                    std::error_code sizeEc;
                    const auto sizeBefore = std::filesystem::file_size(target, sizeEc);
                    int cancelReports{0};
                    float refusedAt{-1.0f};
                    const auto cancelled = toneExporter.exportMixToFile(toneMixInfo.mixId,
                        settings,
                        [&](float progress, const std::string &message)
                        {
                            if (!message.starts_with(prefix))
                            {
                                return true;
                            }
                            if (++cancelReports == 1)
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{80});
                                return true;
                            }
                            refusedAt = progress;
                            return false;
                        });
                    const auto sizeAfter = std::filesystem::file_size(target, sizeEc);
                    report.check(!cancelled.success && cancelReports == 2 && refusedAt > 0.0f && refusedAt < 1.0f && !sizeEc && sizeBefore > 0 &&
                                     sizeAfter == sizeBefore,
                        std::format("#153: a block due by the interval is reported before the last one, and refusing it cancels the export and "
                                    "keeps the previous file ({} render reports, refused at {:.2f}, cancelled: {}, {} bytes before, {} after)",
                            cancelReports,
                            refusedAt,
                            !cancelled.success,
                            sizeBefore,
                            sizeAfter));

                    std::error_code removeEc;
                    std::filesystem::remove(target, removeEc);
                    std::filesystem::remove(audio::companionM3UPathFor(target), removeEc);
                };
                countRenderReports(toneSettings, exportRoot / "counted-153.wav", "Exporting WAV...");

                // --- A write that fails part way through leaves the previous export alone ---
                //
                // The propagation this proves: a refused write makes the mixing loop fail, run()
                // discards the partial instead of committing it, and the export that was already on
                // disk is untouched. All three at once, because any one of them alone would pass on a
                // build where another was broken.
                //
                // The refusal is injected by subclassing the WAV export and giving its writer a stream
                // that accepts 64 KB and then refuses. That is a substitution of the output stream and
                // nothing else - the mixing loop, its write check, releaseOutput and run() are the
                // shipping code. See ExportWavMixImplementation, which is not final for this reason.
                {
                    constexpr int64_t kRefuseAfterBytes{64 * 1024};

                    const auto beforeFailedWrite = renderedAudioOf(reExportedPath);
                    report.check(beforeFailedWrite.totalSamples > 0, "there is a finished export for a failed write to threaten");
                    const auto sizeBefore = std::filesystem::file_size(reExportedPath, ec);

                    WriteRefusalLog log;
                    {
                        // Its own settings object, held here: ExportMixImplementation keeps a reference
                        // to it for the whole run.
                        audio::ActiveExportSettings refusingSettings{};
                        refusingSettings.outputPath = reExportedPath;

                        WriteRefusingWavExport refusing{toneMixInfo.mixId, refusingSettings, kRefuseAfterBytes, log};
                        const auto refused = refusing.run();
                        report.check(!refused.success, std::format("an export whose writes start failing reports failure (said: '{}')", refused.message));

                        // Which step failed, not merely that one did. The write check is not the only
                        // thing standing between a refused write and a committed truncation:
                        // releaseOutput reads the finished file back and compares its length, and it
                        // catches the same fault a moment later. So a check that only asked whether the
                        // export failed would pass with the write check deleted, and would be pinning
                        // the second guard while claiming to pin the first.
                        report.check(refused.message.find("Run Mixing Loop") != std::string::npos,
                            std::format("and fails in the mixing loop, where the write was refused, rather than later (said: '{}')", refused.message));
                    }

                    // Without these two the checks below would pass on an export that failed for some
                    // other reason, or never started rendering at all.
                    report.check(log.refusals > 0, std::format("the injected stream refused at least one write ({} refusals)", log.refusals));
                    report.check(log.bytesAccepted >= kRefuseAfterBytes,
                        std::format("and did so after the render was under way, not at the header ({} bytes accepted)", log.bytesAccepted));

                    report.check(std::filesystem::exists(reExportedPath, ec) && std::filesystem::file_size(reExportedPath, ec) == sizeBefore,
                        std::format("the export that was already there is untouched ({} bytes)", sizeBefore));

                    const auto afterFailedWrite = renderedAudioOf(reExportedPath);
                    report.check(afterFailedWrite.totalSamples == beforeFailedWrite.totalSamples,
                        std::format("and still reads back as the render it was ({} samples)", afterFailedWrite.totalSamples));
                    report.check(afterFailedWrite.onsets == beforeFailedWrite.onsets, "with its audio where it was");

                    report.check(!std::filesystem::exists(partialPath, ec), "and the truncated partial was discarded rather than committed");
                }

                // --- The same, through the MP3 path ---
                //
                // Its own writer, its own output stream and its own releaseOutput override, none of
                // which the WAV checks above touch. Kept small: that it renders, that a refused
                // re-export leaves the previous file alone, and that no partial survives either way.
                {
                    audio::ActiveExportSettings mp3Settings{};
                    mp3Settings.outputPath = exportRoot / "gap.mp3";

                    // Metadata, deliberately. Without it LAME emits no ID3v2 tag, the placeholder
                    // frame lands at offset zero, and the offset bookkeeping this suite exists to
                    // check is right whether or not anyone kept it. With a tag in front, an exporter
                    // that recorded the wrong offset writes the finished frame over that tag instead
                    // of over the placeholder.
                    mp3Settings.artist = "JucyAudio Self Test";
                    mp3Settings.album = "Export Format Checks";
                    mp3Settings.title = "Info frame placement";
                    mp3Settings.trackNumber = "1";
                    mp3Settings.year = "2026";
                    mp3Settings.genre = "Other";

                    // Deliberately past the 10 KiB the exporter used to reserve on the stack. Nothing
                    // limits the length of this field between the export dialog and
                    // lame_get_id3v2_tag, and when the tag outgrew that buffer LAME copied nothing and
                    // returned the size it wanted, which then went to write() as a length - reading
                    // off the end of the stack and into the file. A tag this size is unusual but it is
                    // the user's to ask for, so the export has to carry it rather than refuse or
                    // truncate it.
                    mp3Settings.comment.reserve(kOversizedCommentBytes + 64);
                    while (mp3Settings.comment.size() < kOversizedCommentBytes)
                    {
                        mp3Settings.comment += "This comment is here to outgrow a ten kilobyte buffer. ";
                    }
                    auto mp3Partial{mp3Settings.outputPath};
                    mp3Partial += ".jucyaudio-part";

                    const auto mp3Export = toneExporter.exportMixToFile(toneMixInfo.mixId, mp3Settings, nullptr);
                    report.check(mp3Export.success, std::format("the mix exports to MP3 (said: '{}')", mp3Export.message));
                    report.check(std::filesystem::exists(mp3Settings.outputPath, ec), "the MP3 was written");
                    report.check(!std::filesystem::exists(mp3Partial, ec), "and its partial was committed rather than left behind");

                    // What LAME's tag frame says about the file it heads, read back off the bytes.
                    //
                    // The encoder reserves an empty frame at the head of the audio and requires the
                    // finished tag - the one that knows how many frames and bytes there turned out to
                    // be - to replace it. This exporter appended it after the last audio frame instead,
                    // so every file it produced carried a placeholder in front declaring nothing and a
                    // duplicate behind. Players read the one in front, which is why the symptom was a
                    // wrong duration and seeking that landed in the wrong place, in other people's
                    // players rather than anywhere this application would notice.
                    //
                    // Both counts are checked because either alone can be right by accident: a zeroed
                    // placeholder declares 0 for both, and so does a frame that was never filled in.
                    if (std::filesystem::exists(mp3Settings.outputPath, ec))
                    {
                        const auto exported = describeMp3Fixture(mp3Settings.outputPath, 0);

                        // The tag has to be there, or this check is back to testing the offset-zero
                        // case where a wrong offset cannot be told from a right one.
                        report.check(exported.startsWithId3v2, "the exported MP3 carries the ID3v2 tag its settings asked for");
                        report.check(exported.id3v2Bytes > kOldId3v2BufferBytes,
                            std::format("that tag is larger than the {} bytes the exporter used to reserve on the stack, so this is the case that used to read past it ({} bytes)",
                                kOldId3v2BufferBytes,
                                exported.id3v2Bytes));
                        // The placeholder frame follows the tag immediately, so the first sync lands
                        // exactly at the tag's declared end when the whole tag was written. A short or
                        // garbage tag puts it somewhere else.
                        report.check(exported.firstSyncAt == exported.id3v2Bytes,
                            std::format("the whole tag was written - the audio starts at byte {}, where the tag says it ends ({})",
                                exported.firstSyncAt,
                                exported.id3v2Bytes));
                        report.check(!exported.id3v2WrittenTwice,
                            "and carries it once - LAME was told not to write the tag this exporter writes itself");
                        report.check(exported.id3v1Footers == 1, std::format("one ID3v1 footer, not two ({} found)", exported.id3v1Footers));

                        report.check(exported.problem.empty(),
                            std::format("the exported MP3's frames walk from the first sync to the end of the audio{}",
                                exported.problem.empty() ? "" : std::format(" - {}", exported.problem)));
                        report.check(exported.firstFrameCarriesVbrTag, "its first frame is LAME's tag frame");
                        report.check(exported.declaredBytes == exported.presentBytes,
                            std::format("and that frame is the finished one, not the placeholder - it declares {} bytes and {} are there",
                                exported.declaredBytes,
                                exported.presentBytes));
                        report.check(exported.parsedFrames == exported.declaredFrames + 1,
                            std::format("its frame count agrees too - {} audio frames plus the tag frame, {} walked",
                                exported.declaredFrames,
                                exported.parsedFrames));
                    }

                    const auto mp3SizeBefore = std::filesystem::file_size(mp3Settings.outputPath, ec);

                    // Cancelling through the MP3 loop, which is its own branch against its own writer.
                    // Before the track is removed below, while the mix still renders: a cancel is only
                    // meaningful for an export that would otherwise have succeeded, and an export that
                    // is refused at source preparation never reaches the loop being tested.
                    {
                        int mp3RenderReports{0};
                        const auto mp3Cancelled = toneExporter.exportMixToFile(toneMixInfo.mixId,
                            mp3Settings,
                            [&mp3RenderReports](float, const std::string &message)
                            {
                                if (!message.starts_with("Exporting MP3..."))
                                {
                                    return true;
                                }
                                ++mp3RenderReports;
                                return false;
                            });

                        report.check(!mp3Cancelled.success, "a cancelled MP3 export reports failure");
                        report.check(mp3RenderReports == 1,
                            std::format("and stops at the first refusal ({} render reports)", mp3RenderReports));
                        report.check(std::filesystem::exists(mp3Settings.outputPath, ec) &&
                                std::filesystem::file_size(mp3Settings.outputPath, ec) == mp3SizeBefore,
                            std::format("the MP3 that was already there is untouched ({} bytes)", mp3SizeBefore));
                        report.check(!std::filesystem::exists(mp3Partial, ec), "and the cancelled MP3 render left no partial behind");
                    }
                    countRenderReports(mp3Settings, exportRoot / "counted-153.mp3", "Exporting MP3...");

                    // --- A refused write, through the MP3 path ---
                    //
                    // The same three things the WAV check proves, against code that shares none of it:
                    // LAME rather than a juce::AudioFormatWriter, this exporter's own output stream,
                    // and its own releaseOutput override. Five writes here lead to a `return fail(...)`
                    // and until now not one of those branches had ever run - nothing reachable through
                    // exportMixToFile can make a write refuse, because every injectable failure is
                    // caught at setup before a byte of audio is written.
                    //
                    // 64 KB in, deliberately. The ID3v2 tag written at setup is larger than 12 KB here,
                    // so a stream that refused from the first byte would fail the setup step instead
                    // and test a path that is already covered. This one refuses during the render.
                    constexpr int64_t kRefuseAfterBytes{64 * 1024};
                    {
                        WriteRefusalLog mp3Log;
                        std::vector<std::string> mp3Errors;
                        {
                            // Its own settings object, held for the whole run: ExportMixImplementation
                            // keeps a reference to it.
                            audio::ActiveExportSettings refusingMp3Settings{mp3Settings};

                            WriteRefusingMp3Export refusing{toneMixInfo.mixId,
                                refusingMp3Settings,
                                RefusalTrigger::AfterBytes,
                                kRefuseAfterBytes,
                                mp3Log,
                                [&mp3Errors](float, const std::string &message)
                                {
                                    if (message.starts_with("Error: "))
                                    {
                                        mp3Errors.push_back(message);
                                    }
                                    return true;
                                }};
                            const auto refused = refusing.run();
                            report.check(
                                !refused.success, std::format("an MP3 export whose writes start failing reports failure (said: '{}')", refused.message));

                            report.check(refused.message.find("Run Mixing Loop") != std::string::npos,
                                std::format("and fails in the mixing loop rather than later (said: '{}')", refused.message));
                        }

                        // Which of the five writes refused, not merely that the step failed. This is
                        // the part the step name cannot carry: all five of this exporter's write checks
                        // live inside Run Mixing Loop, so deleting the per-block one only moves the
                        // failure to the flush write a moment later and the step name does not change.
                        // Only the message fail() reported tells them apart.
                        report.check(!mp3Errors.empty(), "the failing export reported an error through its progress callback");
                        if (!mp3Errors.empty())
                        {
                            report.check(mp3Errors.front().find("Failed to write encoded MP3 data") != std::string::npos,
                                std::format("and the first thing that failed is the per-block write, not a later one (said: '{}')", mp3Errors.front()));
                        }

                        // Exactly one, for the same reason: the loop has to stop at the first refused
                        // write. With that check removed it keeps encoding and every subsequent write
                        // is refused too, which is a far larger number.
                        report.check(
                            mp3Log.refusals == 1, std::format("and it stopped at the first refusal rather than encoding on ({} refusals)", mp3Log.refusals));

                        // Without this the checks below would pass on an export that failed for some
                        // other reason, or never reached the encoder at all.
                        report.check(mp3Log.bytesAccepted >= kRefuseAfterBytes,
                            std::format("and did so during the render, not at the ID3v2 tag ({} bytes accepted)", mp3Log.bytesAccepted));

                        report.check(
                            std::filesystem::exists(mp3Settings.outputPath, ec) && std::filesystem::file_size(mp3Settings.outputPath, ec) == mp3SizeBefore,
                            std::format("the MP3 that was already there is untouched ({} bytes)", mp3SizeBefore));
                        report.check(!std::filesystem::exists(mp3Partial, ec), "and the truncated partial was discarded rather than committed");
                    }

                    // --- The same, refused at the LAME info frame instead ---
                    //
                    // The other end of the render. A whole export is encoded and flushed successfully,
                    // and the write that refuses is the one putting the finished info frame back over
                    // LAME's placeholder - the write whose *success* path this suite already checks in
                    // detail, and whose failure path had never run.
                    //
                    // Worth its own block rather than folded into the one above, because it is a
                    // different branch reached through different code: everything from the encoder's
                    // last flush onwards has already succeeded when it fires.
                    {
                        WriteRefusalLog frameLog;
                        std::vector<std::string> frameErrors;
                        {
                            audio::ActiveExportSettings frameSettings{mp3Settings};

                            WriteRefusingMp3Export refusing{toneMixInfo.mixId,
                                frameSettings,
                                RefusalTrigger::AfterSeek,
                                0,
                                frameLog,
                                [&frameErrors](float, const std::string &message)
                                {
                                    if (message.starts_with("Error: "))
                                    {
                                        frameErrors.push_back(message);
                                    }
                                    return true;
                                }};
                            const auto refused = refusing.run();
                            report.check(
                                !refused.success, std::format("an MP3 export whose info-frame write is refused reports failure (said: '{}')", refused.message));
                        }

                        // That the render got all the way to finalisation, which is what makes this a
                        // different check from the one above rather than the same one later.
                        report.check(
                            frameLog.seeks > 0, std::format("the export encoded and flushed a whole file before it seeked back ({} seeks)", frameLog.seeks));
                        report.check(frameLog.bytesAccepted > kRefuseAfterBytes,
                            std::format("and wrote more than the block-refusal check ever got to ({} bytes accepted)", frameLog.bytesAccepted));

                        // Exactly one, for the reason the block above needs the same assertion: if the
                        // info-frame failure were logged but the encoder carried on, the ID3v1 write
                        // would refuse as well and fail the export by itself, satisfying every other
                        // check here. Two refusals would mean this block was pinning that write instead.
                        report.check(
                            frameLog.refusals == 1, std::format("and stopped there rather than carrying on to the footer ({} refusals)", frameLog.refusals));

                        report.check(!frameErrors.empty(), "the failing export reported an error through its progress callback");
                        if (!frameErrors.empty())
                        {
                            report.check(frameErrors.front().find("could not write the LAME info frame") != std::string::npos,
                                std::format("and names the info-frame write as what failed (said: '{}')", frameErrors.front()));
                        }

                        report.check(
                            std::filesystem::exists(mp3Settings.outputPath, ec) && std::filesystem::file_size(mp3Settings.outputPath, ec) == mp3SizeBefore,
                            std::format("the MP3 that was already there is untouched ({} bytes)", mp3SizeBefore));
                        report.check(
                            !std::filesystem::exists(mp3Partial, ec), "and the fully encoded partial was discarded rather than committed, tag frame and all");
                    }

                    // --- The other three refused writes (#53) ---
                    //
                    // The two blocks above pin the per-block write and the info-frame write. These are the
                    // remaining three, each asserting the same shape: the export fails, the first error names
                    // that write and not a neighbour, exactly one write was refused so the check pins this
                    // write rather than a later one, the MP3 already there is untouched and no partial is left.
                    {
                        struct RefusedWrite
                        {
                            const char *what;
                            RefusalTrigger trigger;
                            const char *expectedError;
                        };
                        const RefusedWrite refusedWrites[]{
                            // From byte zero: the tag is the first thing written, during setup.
                            {"the ID3v2 tag", RefusalTrigger::AfterBytes, "could not write the ID3v2 tag"},
                            {"the flushed MP3 data", RefusalTrigger::WhenArmed, "Failed to write flushed MP3 data"},
                            {"the ID3v1 footer", RefusalTrigger::AfterSecondSeek, "could not write the ID3v1 footer"},
                        };

                        for (const auto &refusedWrite : refusedWrites)
                        {
                            WriteRefusalLog log;
                            std::vector<std::string> errors;
                            {
                                audio::ActiveExportSettings settings{mp3Settings};
                                WriteRefusingMp3Export refusing{toneMixInfo.mixId,
                                    settings,
                                    refusedWrite.trigger,
                                    0,
                                    log,
                                    [&errors, &log](float progress, const std::string &message)
                                    {
                                        if (message.starts_with("Error: "))
                                        {
                                            errors.push_back(message);
                                        }
                                        else if (message.starts_with("Exporting MP3...") && progress >= 1.0f)
                                        {
                                            // The last block has been written; the next write is the flush.
                                            log.armed = true;
                                        }
                                        return true;
                                    }};
                                const auto refused = refusing.run();
                                report.check(!refused.success,
                                    std::format("#53: an MP3 export whose write of {} is refused reports failure (said: '{}')", refusedWrite.what, refused.message));
                            }

                            const auto firstError = errors.empty() ? std::string{"nothing"} : errors.front();
                            report.check(firstError.find(refusedWrite.expectedError) != std::string::npos,
                                std::format("#53: and names the write of {} as what failed (said: '{}')", refusedWrite.what, firstError));
                            report.check(log.refusals == 1,
                                std::format("#53: and stopped at that write rather than carrying on ({} refusals)", log.refusals));
                            report.check(std::filesystem::exists(mp3Settings.outputPath, ec) &&
                                    std::filesystem::file_size(mp3Settings.outputPath, ec) == mp3SizeBefore,
                                std::format("#53: the MP3 that was already there is untouched ({} bytes)", mp3SizeBefore));
                            report.check(!std::filesystem::exists(mp3Partial, ec), "#53: and no partial was left behind");
                        }
                    }

                    // Break it again and re-export over the MP3 that is now there.
                    {
                        SqliteDatabase saboteur;
                        const bool staged = saboteur.open(pathToString(databasePath)) && saboteur.execute("PRAGMA foreign_keys = OFF;") &&
                                            saboteur.execute(std::format("DELETE FROM Tracks WHERE track_id = {};", middleTrackId).c_str());
                        report.check(staged, "the middle track could be removed again for the MP3 check");
                    }

                    const auto mp3Refused = toneExporter.exportMixToFile(toneMixInfo.mixId, mp3Settings, nullptr);
                    report.check(!mp3Refused.success, "an MP3 export whose track cannot be resolved is refused too");
                    report.check(std::filesystem::exists(mp3Settings.outputPath, ec), "and the MP3 it was written over still exists");
                    report.check(std::filesystem::file_size(mp3Settings.outputPath, ec) == mp3SizeBefore,
                        std::format("at the size it was ({} bytes)", mp3SizeBefore));
                    report.check(!std::filesystem::exists(mp3Partial, ec), "with its partial cleaned up");
                }

                // The stage, not the track: fail() logs which track it was and hands it to the progress
                // callback, but the message that comes back to the caller names the operation. Asserted
                // as it is rather than as it might ideally be, so this says what a caller can rely on.
                report.check(gappedExport.message.find("Preparing active track sources") != std::string::npos,
                    std::format("and the refusal names the stage it failed at: '{}'", gappedExport.message));
            }

            // --- 5. A track query that fails is not a mix with no tracks ---
            //
            // The loader used to read its TrackInfos with a call that reports a failed query and an
            // empty result the same way, and published the result either way.
            //
            // The rows themselves were never at risk - they come from readMixTracks, which is checked,
            // and that is what a save writes. What was at risk is the picture: the editor draws what
            // this read returned, so a failed read makes the mix look shorter than it is, and the
            // edits the user makes against that picture are then saved against the real rows. The
            // read-only guard did not catch it either: it asks isCacheLoaded(), which the loader was
            // setting true.
            //
            // Tracks is renamed out of the way rather than dropped, so this is reversible - and with
            // legacy_alter_table on, so the rename does not rewrite the triggers and views that name
            // it. Nothing writes while it is hidden. Last in this suite, and restored before the end,
            // because the suite after this one uses the same library.
            {
                const auto hideTracks = [&report](const std::filesystem::path &dbPath, bool hide)
                {
                    SqliteDatabase saboteur;
                    const bool done = saboteur.open(pathToString(dbPath)) && saboteur.execute("PRAGMA legacy_alter_table=ON;") &&
                        saboteur.execute(hide ? "ALTER TABLE Tracks RENAME TO Tracks_hidden;" : "ALTER TABLE Tracks_hidden RENAME TO Tracks;");
                    report.check(done, hide ? "the Tracks table could be hidden" : "and put back afterwards");
                    return done;
                };

                // It loads now, so that the refusal below is the hiding and not something already wrong.
                audio::MixProjectLoader before;
                report.check(before.loadMix(mixId), "the mix loads while its tracks can be read");

                if (hideTracks(databasePath, true))
                {
                    audio::MixProjectLoader broken;
                    const auto loaded = broken.loadMix(mixId);
                    report.check(!loaded, "a mix whose track query fails does not load");

                    // The same statement from the side the editor asks from: isLoaded() is what
                    // MixNode::isCacheLoaded() returns, and that is what opens the editor read-only.
                    report.check(!broken.isLoaded(), "and says so through isLoaded(), which is what makes the editor read-only");

                    // Nothing was published from the failed read. The statusless version would have
                    // published the mix's rows in full - they come from readMixTracks and were never
                    // in doubt - alongside the TrackInfos it could not read, which is the mismatch the
                    // editor would then have drawn and been edited against.
                    report.check(broken.getMixTracks().empty(), "and publishes no rows from a read it could not trust");

                    std::ignore = hideTracks(databasePath, false);
                }

                audio::MixProjectLoader after;
                report.check(after.loadMix(mixId), "and the mix loads again once the table is back");
            }

            // --- 6. A read that stops partway is a failure, not a shorter answer ---
            //
            // The check above hides Tracks, so the statement never prepares and the hasError() branch
            // that catches a partial read is not reached - deleting that branch would leave every
            // check so far passing. This one makes the read return rows and *then* fail, which is the
            // case the branch exists for and the one that cannot be seen from the row count alone.
            //
            // Over its own scratch database and against the database directly, because the prefix is
            // what has to be inspected: the loader deliberately publishes nothing on failure, so the
            // rows that were read before it failed are only visible here.
            {
                const auto partialDbPath = selfTestRoot / "timeline-partial" / "jucyaudio.db";
                std::error_code partialEc;
                std::filesystem::remove_all(partialDbPath.parent_path(), partialEc);
                std::filesystem::create_directories(partialDbPath.parent_path(), partialEc);
                if (partialEc)
                {
                    return stop(std::format("Could not create {}: {}", pathToString(partialDbPath.parent_path()), partialEc.message()));
                }

                SqliteTrackDatabase scratch;
                const auto connected = scratch.connect(partialDbPath);
                report.check(connected.isOk(), std::format("a scratch database for the partial read could be created (said: '{}')", connected.errorMessage));
                if (!connected.isOk())
                {
                    writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
                    return 1;
                }

                {
                    SqliteDatabase seed;
                    const bool seeded = seed.open(pathToString(partialDbPath)) &&
                        seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path, actual_path) VALUES "
                                     "(60, NULL, 'partial', 'c:\\partial', 'C:\\Partial');") &&
                        seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, title) VALUES "
                                     "(600, 60, 'a.mp3', 'A'), (601, 60, 'b.mp3', 'B'), (602, 60, 'c.mp3', 'C');");
                    report.check(seeded, "the scratch database could be seeded with three tracks");
                }

                // The offline filter names temp.OfflineFolders, a temp table that only exists on a
                // connection someone has called rebuildOfflineFoldersTable on - which nothing has, for
                // this scratch database. Left in, the query fails before it reads anything, and a
                // check for a partial read would be watching the wrong failure. Restored below.
                const auto offlineFilterWasOff = config::theSettings.uiSettings.showOfflineTracks.get();
                config::theSettings.uiSettings.showOfflineTracks.set(true);

                // What a working read returns, so the partial one below can be compared against it.
                TrackQueryArgs allTracks{};
                allTracks.usePaging = false;
                // The read on its own line, not inside the check: the arguments to report.check are
                // evaluated in an unspecified order, so formatting the message from `whole` in the same
                // expression that fills it printed the size it had beforehand. The check passed and
                // said "0 of 3".
                std::vector<TrackInfo> whole;
                const auto wholeRead = scratch.getTracks(allTracks, whole);
                report.check(wholeRead.isOk() && whole.size() == 3, std::format("the scratch tracks read back cleanly ({} of 3)", whole.size()));

                // Tracks becomes a view that yields its rows and then raises. abs() of the most
                // negative integer is a runtime error in SQLite, not a parse error, so the failure
                // lands in the middle of the read rather than when the statement is prepared - which
                // is the whole point, and the same technique the folder cache suite uses.
                {
                    SqliteDatabase saboteur;
                    // The failure is the last track itself, so what comes out before it is a genuine
                    // prefix - fewer rows than the clean read gave - and not the whole answer with an
                    // error stapled to the end. A check that could not tell those apart would pass on a
                    // read that had finished and then tripped.
                    //
                    // One SELECT over the table, so that the read, which is ordered by track_id, still
                    // walks the table row by row and meets the failure third. A view that SQLite has to
                    // sort - the UNION ALL this was before every read had an order (#143) - fails while
                    // sorting, before the first row. The argument of abs() depends on the row, so it is
                    // not evaluated once up front, and CASE keeps it from the rows that are let through.
                    const bool broken = saboteur.open(pathToString(partialDbPath)) && saboteur.execute("PRAGMA legacy_alter_table=ON;") &&
                                        saboteur.execute("ALTER TABLE Tracks RENAME TO Tracks_real;") &&
                                        saboteur.execute("CREATE VIEW Tracks AS SELECT * FROM Tracks_real WHERE "
                                                         "CASE WHEN track_id < 602 THEN 1 ELSE abs(track_id - 602 - 9223372036854775807 - 1) END;");
                    report.check(broken, "Tracks was replaced by one that answers with part of itself and then fails");
                }

                std::vector<TrackInfo> partial;
                const auto partialRead = scratch.getTracks(allTracks, partial);
                const auto partialCount = partial.size();
                report.check(!partialRead.isOk(), "a read that stops partway reports failure rather than a shorter answer");
                report.check(partialCount > 0, std::format("and it really did read rows before failing ({})", partialCount));
                report.check(partialCount < whole.size(),
                    std::format("and stopped before the end - a prefix of the answer, not the whole of it ({} of {})", partialCount, whole.size()));

                // --- And a tag read that fails is a failed read too ---
                //
                // The tags are filled in by a second statement after the rows are in hand. It used to
                // report nothing, so a TrackTags that was missing or stopped early produced tracks
                // carrying some of their tags and a successful result - fewer tags reading as a
                // smaller answer rather than as a failure. Neither check above reaches it: both fail
                // on the main query and return first.
                {
                    SqliteDatabase repair;
                    const bool restored = repair.open(pathToString(partialDbPath)) && repair.execute("PRAGMA legacy_alter_table=ON;") &&
                        repair.execute("DROP VIEW Tracks;") && repair.execute("ALTER TABLE Tracks_real RENAME TO Tracks;") &&
                        repair.execute("ALTER TABLE TrackTags RENAME TO TrackTags_hidden;");
                    report.check(restored, "Tracks was put back and TrackTags hidden instead");
                }

                std::vector<TrackInfo> withoutTags;
                const auto tagRead = scratch.getTracks(allTracks, withoutTags);
                report.check(!tagRead.isOk(), "a read whose tag query fails reports failure rather than tracks with fewer tags");
                report.check(withoutTags.size() == whole.size(),
                    std::format("even though the rows themselves came back ({} of {})", withoutTags.size(), whole.size()));

                config::theSettings.uiSettings.showOfflineTracks.set(offlineFilterWasOff);
            }

            // The timeline is a local and takes its components with it; this drops the loader pointer
            // first so nothing outlives the loader either.
            timeline.releaseMixLoader();

            // --- What the export dialog takes from the mix name ---
            //
            // The dialog can rename the mix, and three of its fields are functions of that name: the
            // track title is the name, the track number is the number in front of it, and the output
            // file is the name plus an extension. Each follows a rename until the user types into it,
            // and then stops.
            {
                using jucyaudio::ui::ExportMixDialog;
                using Access = jucyaudio::ui::ExportMixDialogTestAccess;
                using Singleton = jucyaudio::ui::SingletonComponentDialogTestAccess;

                const auto numberOf = [](const char *name)
                {
                    return Access::leadingTrackNumber(juce::String{name}).toStdString();
                };

                report.check(numberOf("4025 - Automix 2025-10-26") == "4025", "a mix name that starts with a number exports as that track number");
                report.check(numberOf("7 - Seven") == "7", "one digit is enough");

                // Each of these has no track number, for a different reason.
                report.check(numberOf("Automix 2025-10-26").empty(), "a name that starts with a word has none");
                report.check(numberOf("4025-Automix").empty(), "and neither has one whose number is not a word of its own");
                report.check(numberOf("2025-10-26 Automix").empty(), "a date is not a track number, because it is not all digits");
                report.check(numberOf("4025").empty(), "nor is a name that is only a number - there is nothing after it to be the title");
                report.check(numberOf("").empty(), "an empty name gives an empty number rather than anything surprising");
                report.check(numberOf(" 4025 Automix").empty(), "and a leading space means the first word is empty, not a number");

                // One effective name, used for the comparison, the rename and every derivation.
                report.check(Access::effectiveMixName(" 7 - Set ").toStdString() == "7 - Set",
                    "the name the dialog means is the trimmed one, so padding cannot mean two things at once");

                // --- and now the dialog itself ---
                //
                // Constructed and driven directly. The message loop is pumped after construction on
                // purpose: TextEditor posts its change notifications rather than calling them, and the
                // first version of this feature marked both derived fields as user-edited when those
                // posted notifications finally arrived, so nothing ever followed a rename. Without the
                // pump that bug is invisible here and the check is worthless.
                {
                    // Its own mix, with no tracks, so the rename below has something real to write to
                    // and nothing else in this suite depends on what happens to it.
                    MixInfo dialogMix{};
                    dialogMix.name = "4025 - Automix";
                    std::vector<MixTrack> noTracks;
                    report.check(theTrackLibrary.getMixManager().createOrUpdateMix(dialogMix, noTracks) && dialogMix.mixId > 0,
                        "a mix could be created for the export dialog checks");

                    ExportMixDialog dialog{dialogMix, nullptr};
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                    report.check(Access::title(dialog).getText().toStdString() == "4025 - Automix", "the dialog opens with the mix name as the track title");
                    report.check(Access::trackNumber(dialog).getText().toStdString() == "4025", "and the number in front of it as the track number");

                    const auto fileBefore = Access::outputFile(dialog);

                    // Rename it. Nothing has been typed into the derived fields, so all three follow.
                    Access::type(dialog, Access::mixName(dialog), "4026 - Later Automix");
                    report.check(Access::title(dialog).getText().toStdString() == "4026 - Later Automix", "renaming the mix carries the track title with it");
                    report.check(Access::trackNumber(dialog).getText().toStdString() == "4026", "and the track number");
                    report.check(Access::outputFile(dialog).getFileNameWithoutExtension().toStdString() == "4026 - Later Automix",
                        std::format("and the output file ({})", Access::outputFile(dialog).getFileName().toStdString()));
                    report.check(
                        Access::outputFile(dialog).getParentDirectory() == fileBefore.getParentDirectory(), "without moving it out of the folder it was in");

                    // Type into the title, and it stops following.
                    Access::type(dialog, Access::title(dialog), "A Title Of My Own");
                    Access::type(dialog, Access::mixName(dialog), "4027 - Later Still");
                    report.check(Access::title(dialog).getText().toStdString() == "A Title Of My Own",
                        "a track title the user typed is not overwritten by a later rename");
                    report.check(Access::trackNumber(dialog).getText().toStdString() == "4027", "while the fields they left alone still follow");

                    // The output file, the other way it stops following: chosen through the component
                    // rather than typed, so it is filenameComponentChanged that has to notice.
                    {
                        const auto chosen = Access::outputFile(dialog).getParentDirectory().getChildFile("Chosen By Hand.mp3");
                        Access::chooseOutputFile(dialog, chosen);
                        Access::type(dialog, Access::mixName(dialog), "4028 - Renamed Again");
                        report.check(Access::outputFile(dialog).getFileNameWithoutExtension().toStdString() == "Chosen By Hand",
                            std::format("an output file the user picked is not renamed out from under them ({})",
                                Access::outputFile(dialog).getFileName().toStdString()));
                        report.check(Access::trackNumber(dialog).getText().toStdString() == "4028", "while the track number, still untouched, follows");
                    }

                    // A name that is a path is a name, not a path.
                    const auto parentBefore = Access::outputFile(dialog).getParentDirectory();
                    Access::type(dialog, Access::mixName(dialog), "../escaped");
                    report.check(Access::outputFile(dialog).getParentDirectory() == parentBefore,
                        std::format("a mix name that looks like a path does not move the export out of its folder ({})",
                            pathToString(std::filesystem::path{Access::outputFile(dialog).getFullPathName().toStdString()})));

                    // And the commit. Back to a plain name first.
                    Access::type(dialog, Access::mixName(dialog), "  Renamed On Export  ");
                    report.check(Access::commit(dialog), "committing a changed name reports success");
                    report.check(
                        Access::mixInfo(dialog).name == "Renamed On Export", "the dialog now holds the trimmed name, which is what the caller is handed");

                    const auto renamed = theTrackLibrary.getMixManager().getMix(dialogMix.mixId);
                    report.check(renamed.name == "Renamed On Export", std::format("and the mix in the database has it too (says '{}')", renamed.name));

                    // Committing again with nothing changed is a no-op rather than a second rename.
                    report.check(Access::commit(dialog), "committing an unchanged name succeeds without doing anything");
                }

                // --- a plugin that throws is suspended without logging from the audio thread ---
                //
                // PluginChain::processBlock is reached from PlaybackController::getNextAudioBlock, so
                // everything in it runs on the audio callback. Both of its exception handlers used to
                // call spdlog::error with plugin->getName().toStdString() - a juce::String allocation,
                // spdlog formatting, a sink mutex, and an fflush, because errors are flushed as they are
                // written (setLogLevelFromString, Utils/LoggingUtils.cpp) and error is enabled at every
                // level this app offers. Once per offending plugin, since suspendProcessing follows
                // immediately, but once is a dropout at the moment someone is listening.
                //
                // The fault is now recorded and reported later. What this checks is the split: that
                // processBlock leaves something to report rather than having reported it.
                {
                    audio::PluginChain chain;
                    auto thrower = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Throwing Probe", true);
                    auto unknownThrower = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Silent Probe", false);
                    chain.setChain({thrower, unknownThrower});

                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    chain.processBlock(block);

                    report.check(thrower->blocksProcessed() == 1, "the chain reached the plugin that throws");

                    // Stopped by the host's own flag, not by juce::AudioProcessor::suspendProcessing.
                    // That writes under callbackLock, and the message thread takes the same lock from
                    // the bypass button, from MasterPluginChainPersistence and from prepareToPlay - so
                    // calling it here let the audio callback wait on the message thread (issue #61).
                    const auto flags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    report.check(flags.size() == 2 && flags[0] && flags[1], "both plugins that threw are marked faulted by the host");
                    report.check(!thrower->isSuspended(), "without the audio thread calling suspendProcessing, which locks");
                    report.check(!unknownThrower->isSuspended(), "including for the one that threw something not derived from std::exception");

                    // The property. Before this change processBlock logged and left nothing behind.
                    report.check(chain.pendingFaultCount() == 2,
                        std::format("processBlock recorded both faults rather than reporting them ({} pending)", chain.pendingFaultCount()));

                    // A second block asks neither of them again, so nothing further is recorded.
                    chain.processBlock(block);
                    report.check(thrower->blocksProcessed() == 1, "a faulted plugin is not processed again");
                    report.check(chain.pendingFaultCount() == 2, "and nothing further is recorded");

                    // The name travels with the fault, so a plugin removed before the report is
                    // still named correctly - and, more to the point, an unrelated plugin is not
                    // named instead. Looking the name up at report time by address could attribute
                    // the fault to whatever was allocated over the top of the dead one.
                    auto replacement = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Innocent Bystander", true);
                    chain.setChain({replacement});
                    thrower.reset();
                    unknownThrower.reset();

                    report.check(chain.pendingFaultCount() == 2, "the faults survive the chain being replaced");

                    const auto names = jucyaudio::audio::PluginChainTestAccess::pendingFaultNames(chain);
                    report.check(names.size() == 2 && names[0] == "Throwing Probe" && names[1] == "Silent Probe",
                        std::format("and still name the plugins that threw, not the one that took their place ('{}', '{}')",
                            names.size() > 0 ? names[0] : std::string{},
                            names.size() > 1 ? names[1] : std::string{}));

                    chain.reportPendingFaults();
                    report.check(chain.pendingFaultCount() == 0, "reporting them clears them");
                    report.check(!replacement->isSuspended(), "and the plugin that replaced them was never touched");

                    // A new chain is a clean slate: the flags belong to the ChainState that was
                    // replaced, so the plugin taking its place starts unfaulted.
                    const auto afterReplace = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    report.check(afterReplace.size() == 1 && !afterReplace[0], "and a replacement chain starts with nothing marked faulted");
                }

                // --- a fault that cannot be recorded is counted, not lost ---
                //
                // The guard is tried once and never waited on, by either side: waiting is what this
                // arrangement exists to avoid on the audio thread, and a drain that blocked would put
                // the wait back by making the audio thread wake it. So a record that arrives while
                // the drain holds the guard has nowhere to go. It is counted and reported rather than
                // disappearing, which is the difference between a bounded buffer and a lie.
                {
                    audio::PluginChain chain;
                    std::vector<std::shared_ptr<juce::AudioPluginInstance>> many;
                    for (int i = 0; i < 10; ++i)
                    {
                        many.push_back(std::make_shared<jucyaudio::ui::ThrowingPlugin>(juce::String{"Thrower "} + juce::String{i}, true));
                    }
                    chain.setChain(many);

                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    chain.processBlock(block);

                    // Ten threw, and the buffer holds eight.
                    report.check(chain.pendingFaultCount() == 8,
                        std::format("a burst larger than the buffer records what fits ({} pending)", chain.pendingFaultCount()));

                    // Every one of them is stopped, recorded or not: a fault the buffer had no room
                    // for costs a diagnostic, never correctness.
                    const auto burstFlags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    const auto stopped = static_cast<size_t>(std::count(burstFlags.begin(), burstFlags.end(), true));
                    report.check(
                        stopped == many.size(), std::format("every plugin that threw is marked faulted, recorded or not ({} of {})", stopped, many.size()));

                    size_t suspended = 0;
                    for (const auto &plugin : many)
                    {
                        suspended += plugin->isSuspended() ? 1 : 0;
                    }
                    report.check(suspended == 0, std::format("and none of them by the locking call the audio thread used to make ({} suspended)", suspended));

                    // The two that did not fit are counted rather than forgotten, which is what makes
                    // the buffer bounded rather than lossy-and-quiet.
                    const auto dropped = jucyaudio::audio::PluginChainTestAccess::droppedFaults(chain);
                    report.check(dropped == 2, std::format("and the two that did not fit are counted ({} dropped)", dropped));

                    chain.reportPendingFaults();
                    report.check(chain.pendingFaultCount() == 0, "and the report drains the buffer");
                    report.check(jucyaudio::audio::PluginChainTestAccess::droppedFaults(chain) == 0, "and the dropped count with it");
                }

                // --- preparing the chain again gives a plugin that threw another chance ---
                //
                // The fault flags are host state, not user state, so something has to clear them or a
                // plugin that threw once is dead until the chain is rebuilt. prepareToPlay is where
                // that belongs: it already un-suspends every plugin and prepares it at the new sample
                // rate and block size, which is the case where a plugin that could not cope before
                // may cope now.
                {
                    audio::PluginChain chain;
                    auto flaky = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Flaky Probe", true);
                    chain.setChain({flaky});

                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    chain.processBlock(block);

                    auto flags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    report.check(flags.size() == 1 && flags[0], "a plugin that threw is marked faulted");
                    chain.processBlock(block);
                    report.check(flaky->blocksProcessed() == 1, "and stays skipped while the flag is set");

                    chain.prepareToPlay(44100.0, 512);
                    flags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    report.check(flags.size() == 1 && !flags[0], "preparing the chain again clears the fault");

                    chain.processBlock(block);
                    report.check(flaky->blocksProcessed() == 2, std::format("so the plugin is asked once more ({} blocks)", flaky->blocksProcessed()));
                    report.check(chain.pendingFaultCount() == 2, "and throwing again is recorded again");
                    chain.reportPendingFaults();
                }

                // --- preparing or rebuilding the chain leaves the user's bypass alone ---
                //
                // juce::AudioProcessor::suspendProcessing is the user's bypass and nothing else: it is
                // what MasterPluginChainPersistence saves as isEnabled
                // (MasterPluginChainPersistence.cpp:103) and what the editor's toggle shows
                // (UI/Plugins/PluginChainEditor.cpp:364). setChain and prepareToPlay used to call
                // suspendProcessing(false) on every plugin, so rebuilding the chain re-enabled every
                // bypassed plugin - and PluginChainEditor::updateChain saves the chain in the same
                // call, so adding one plugin discarded the user's choices and persisted the loss.
                // Starting the audio device and running an export reach prepareToPlay and did the
                // same (issue #62).
                {
                    audio::PluginChain chain;
                    auto bypassed = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Bypassed Probe", true);
                    auto running = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Running Probe", true);
                    chain.setChain({bypassed, running});

                    // What the user does: tick bypass on one of them.
                    bypassed->suspendProcessing(true);

                    // What starting the audio device does.
                    chain.prepareToPlay(44100.0, 512);
                    report.check(bypassed->isSuspended(), "preparing the chain leaves a bypassed plugin bypassed");
                    report.check(!running->isSuspended(), "and does not bypass one that was not");

                    // What adding a plugin in the editor does: setChain on a prepared chain.
                    auto added = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Added Probe", true);
                    chain.setChain({bypassed, running, added});
                    report.check(bypassed->isSuspended(), "and rebuilding it does not un-bypass it either");

                    // The one that matters, because this is what the editor persists a moment later.
                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    chain.processBlock(block);
                    report.check(
                        bypassed->blocksProcessed() == 0, std::format("so a bypassed plugin is still not processed ({} blocks)", bypassed->blocksProcessed()));
                    report.check(running->blocksProcessed() == 1, "while the rest of the chain runs");
                }

                // --- a layout the chain cannot drive is the host's decision, not the user's ---
                //
                // prepareToPlay used to call suspendProcessing(true) for this, which wrote a host
                // decision into the field that means "the user bypassed this" - and the next save
                // persisted it. It is a fault flag like any other now, and it is recomputed on every
                // prepare rather than remembered.
                {
                    audio::PluginChain chain;
                    auto refuses = std::make_shared<jucyaudio::ui::LayoutRefusingPlugin>("Awkward Probe");
                    chain.setChain({refuses});

                    chain.prepareToPlay(44100.0, 512);

                    const auto flags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    report.check(flags.size() == 1 && flags[0], "a plugin whose layout is refused is disabled by the host");
                    report.check(!refuses->isSuspended(), "without writing to the field that holds the user's bypass");

                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    chain.processBlock(block);
                    report.check(refuses->blocksProcessed() == 0, "and it is not processed");
                }

                // --- a refused layout costs a plugin its turn, never its place in the chain ---
                //
                // setChain used to `continue` past a plugin whose layout configurePlugin refused, but
                // only in the branch taken when the chain was already prepared - so whether a plugin
                // was in the chain at all depended on whether it happened to be prepared at that
                // moment. The editor holds its own list and rebuilds it from getChainSnapshot
                // (UI/Plugins/PluginChainEditor.cpp:50), so it would show a plugin the chain did not
                // have, persist that list, and then lose the plugin the next time it was reopened
                // (issue #63).
                //
                // Both orders are checked, because it is the difference between them that was the
                // defect.
                {
                    // Order one: install first, prepare afterwards. This path never had the check.
                    audio::PluginChain unprepared;
                    auto refusesA = std::make_shared<jucyaudio::ui::LayoutRefusingPlugin>("Awkward A");
                    auto fineA = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Fine A", true);
                    unprepared.setChain({refusesA, fineA});
                    report.check(unprepared.getChainSnapshot().size() == 2, "a chain installed before preparation holds both plugins");

                    unprepared.prepareToPlay(44100.0, 512);
                    const auto afterPrepare = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(unprepared);
                    report.check(unprepared.getChainSnapshot().size() == 2, "and still holds both after preparing");
                    report.check(afterPrepare.size() == 2 && afterPrepare[0] && !afterPrepare[1], "with only the refused one disabled by the host");

                    // Order two: prepare first, install afterwards. This is the path that dropped it.
                    audio::PluginChain prepared;
                    prepared.prepareToPlay(44100.0, 512);
                    auto refusesB = std::make_shared<jucyaudio::ui::LayoutRefusingPlugin>("Awkward B");
                    auto fineB = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Fine B", true);
                    prepared.setChain({refusesB, fineB});

                    const auto snapshot = prepared.getChainSnapshot();
                    report.check(snapshot.size() == 2, std::format("a chain installed into a prepared chain holds both too ({} plugins)", snapshot.size()));
                    report.check(snapshot.size() == 2 && snapshot[0] == refusesB && snapshot[1] == fineB, "in the order they were given, refused one included");

                    const auto flags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(prepared);
                    report.check(flags.size() == 2 && flags[0] && !flags[1], "and the refusal is recorded rather than acted on by removal");

                    // Which is the point: the flag stops it, so dropping it bought nothing.
                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    prepared.processBlock(block);
                    report.check(refusesB->blocksProcessed() == 0, "the plugin whose layout was refused is not processed");
                    report.check(fineB->blocksProcessed() == 1, "and the one after it still is");
                }

                // --- restoring the saved chain keeps a plugin whose layout is refused ---
                //
                // MasterPluginChainPersistence::loadFromDatabase used to run its own stereo-layout
                // check and skip a plugin that failed it, before the plugin reached the vector
                // setChain is given. So one startup at an awkward sample rate erased it from the
                // running chain and the editor, and PluginChainEditor::updateChain - setChain
                // followed by saveToDatabase - wrote the shortened list back over the stored chain
                // (issue #64).
                //
                // buildChain is the half of the restore that decides; the factory it takes is the
                // half that goes through juce::AudioPluginFormatManager and cannot be driven here.
                {
                    using jucyaudio::audio::MasterPluginChainPersistence;

                    database::MasterPluginChainEntry refused;
                    refused.orderIndex = 0;
                    refused.name = "Awkward Restored";
                    refused.isEnabled = true;
                    refused.stateBlob = {0xDE, 0xAD, 0xBE, 0xEF};

                    database::MasterPluginChainEntry bypassed;
                    bypassed.orderIndex = 1;
                    bypassed.name = "Bypassed Restored";
                    bypassed.isEnabled = false;

                    database::MasterPluginChainEntry missing;
                    missing.orderIndex = 2;
                    missing.name = "Absent Restored";
                    missing.isEnabled = true;

                    const auto chain = MasterPluginChainPersistence::buildChain({refused, bypassed, missing},
                        [](const database::MasterPluginChainEntry &entry) -> std::unique_ptr<juce::AudioPluginInstance>
                        {
                            if (entry.name == "Absent Restored")
                            {
                                // What the real factory returns for a plugin that is not installed
                                // any more, or that the format manager could not create.
                                return nullptr;
                            }
                            return std::make_unique<jucyaudio::ui::LayoutRefusingPlugin>(juce::String{entry.name});
                        });

                    report.check(
                        chain.size() == 2, std::format("a plugin whose layout is refused is still restored into the chain ({} of 3 entries)", chain.size()));
                    report.check(chain.size() == 2 && chain[0]->getName() == "Awkward Restored" && chain[1]->getName() == "Bypassed Restored",
                        "in stored order, and the one that could not be created is the only one missing");

                    // Indexed only once the size is known good: a check that reads past the end
                    // crashes the run instead of failing it, which hides every check after it.
                    const auto *first = chain.size() > 0 ? dynamic_cast<const jucyaudio::ui::LayoutRefusingPlugin *>(chain[0].get()) : nullptr;

                    // It reaches the state restore too, which it never did while it was dropped.
                    report.check(
                        first != nullptr && first->restoredState() == std::vector<unsigned char>{0xDE, 0xAD, 0xBE, 0xEF}, "with its saved state applied");

                    // And the user's bypass is what the suspended flag carries out of the restore.
                    report.check(chain.size() > 0 && !chain[0]->isSuspended(), "an entry saved as enabled comes back enabled");
                    report.check(chain.size() > 1 && chain[1]->isSuspended(), "and one saved as disabled comes back bypassed");

                    // The point of keeping it: the chain records the refusal instead of the restore
                    // acting on it, so the plugin is in the list the editor shows and the database
                    // keeps.
                    audio::PluginChain installed;
                    installed.prepareToPlay(44100.0, 512);
                    installed.setChain(chain);
                    report.check(installed.getChainSnapshot().size() == 2, "and installing that chain keeps both");

                    const auto flags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(installed);
                    report.check(flags.size() == 2 && flags[0] && flags[1], "with the refusal recorded by the chain rather than by the restore");
                }

                // --- neither side waits for the other, and nothing is lost when they collide ---
                //
                // The block above fills the buffer, which is a different branch: every one of its
                // records takes the guard successfully. What is checked here is what happens when the
                // guard is already held - the audio thread's record and the timer's drain both give up
                // rather than wait, because a wait on either side is what puts the audio thread back
                // in the kernel. Held by hand rather than by a second thread: the branches do not care
                // who holds the flag, only that somebody does, and a real race would not be
                // deterministic.
                {
                    audio::PluginChain chain;
                    auto first = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Guarded Probe", true);
                    chain.setChain({first});

                    juce::AudioBuffer<float> block{2, 64};
                    block.clear();
                    chain.processBlock(block);
                    report.check(chain.pendingFaultCount() == 1, "one fault is recorded while nothing holds the guard");

                    report.check(jucyaudio::audio::PluginChainTestAccess::holdGuard(chain), "the guard is free to take");

                    // Reading the count does not wait either - it answers 0 rather than block.
                    report.check(chain.pendingFaultCount() == 0, "a count taken while the guard is held gives up instead of waiting");

                    // The record side. The plugin is still stopped: a fault that could not be written
                    // down costs a diagnostic, never correctness.
                    auto second = std::make_shared<jucyaudio::ui::ThrowingPlugin>("Collided Probe", true);
                    chain.setChain({second});
                    chain.processBlock(block);
                    report.check(second->blocksProcessed() == 1, "a plugin still throws while the guard is held");

                    const auto collidedFlags = jucyaudio::audio::PluginChainTestAccess::hostDisabledFlags(chain);
                    report.check(collidedFlags.size() == 1 && collidedFlags[0], "and is marked faulted even though its fault could not be recorded");
                    report.check(!second->isSuspended(), "still without the locking call on the audio thread");

                    const auto droppedWhileHeld = jucyaudio::audio::PluginChainTestAccess::droppedFaults(chain);
                    report.check(droppedWhileHeld == 1, std::format("the record it could not make is counted ({} dropped)", droppedWhileHeld));

                    auto held = jucyaudio::audio::PluginChainTestAccess::pendingFaultNames(chain);
                    report.check(held.size() == 1 && held[0] == "Guarded Probe",
                        std::format("and the fault already in the buffer is untouched ('{}')", held.empty() ? std::string{} : held[0]));

                    // The drain side. It leaves the buffer alone and comes back on the next tick.
                    chain.reportPendingFaults();
                    held = jucyaudio::audio::PluginChainTestAccess::pendingFaultNames(chain);
                    report.check(held.size() == 1 && held[0] == "Guarded Probe",
                        std::format("a report that finds the guard held drains nothing ({} still pending)", held.size()));
                    report.check(jucyaudio::audio::PluginChainTestAccess::droppedFaults(chain) == 1, "and leaves the dropped count for the next one");

                    // And once it is free, the deferred report is the one that runs.
                    jucyaudio::audio::PluginChainTestAccess::releaseGuard(chain);
                    report.check(chain.pendingFaultCount() == 1, "with the guard free the fault is visible again");
                    chain.reportPendingFaults();
                    report.check(chain.pendingFaultCount() == 0, "and the next report drains it");
                    report.check(jucyaudio::audio::PluginChainTestAccess::droppedFaults(chain) == 0, "along with what was dropped while they collided");
                }

                // --- the equalizer allocates nothing on the audio thread, and a flat band does nothing (#97) ---
                //
                // Equalizer::process recomputes the filter coefficients when the settings change, on
                // the audio thread. It did that with Coefficients::makePeakFilter and makeAllPass, each
                // a heap-allocated object, copied into the band's state - and that copy swaps in a new
                // coefficient array, so every band's storage was reallocated too. Now the coefficients
                // are computed into a std::array and assigned into storage prepare() reserved, so the
                // storage does not move. And a flat band ran as an all-pass filter, which leaves the
                // level alone but shifts the phase, so a flat EQ changed the signal and cost as much as
                // a shaped one. A flat band is not run at all now - not merely bypassed, since a
                // bypassed JUCE IIR filter still computes every sample.
                {
                    audio::Equalizer eq;
                    eq.prepare(juce::dsp::ProcessSpec{44100.0, 256, 2});

                    // A flat EQ: every band active at 0 dB, no preamp gain.
                    audio::model::EQSettings flat{};
                    eq.updateParameters(flat);

                    juce::AudioBuffer<float> buffer{2, 256};
                    juce::Random random{1234};
                    for (int channel = 0; channel < 2; ++channel)
                    {
                        for (int i = 0; i < 256; ++i)
                        {
                            buffer.setSample(channel, i, random.nextFloat() * 2.0f - 1.0f);
                        }
                    }
                    juce::AudioBuffer<float> original{buffer};
                    juce::dsp::AudioBlock<float> block{buffer};
                    eq.process(block);

                    float largestChange = 0.0f;
                    for (int channel = 0; channel < 2; ++channel)
                    {
                        for (int i = 0; i < 256; ++i)
                        {
                            largestChange = std::max(largestChange, std::abs(buffer.getSample(channel, i) - original.getSample(channel, i)));
                        }
                    }
                    report.check(largestChange == 0.0f, std::format("a flat EQ leaves the signal exactly as it was (largest change {:g})", largestChange));

                    const auto flatRuns = audio::EqualizerTestAccess::bandRuns(eq);
                    report.check(std::ranges::none_of(flatRuns, [](bool b) { return b; }), "no flat band is run, as an all-pass filter or otherwise");

                    // Skipped, not computed and discarded: a flat EQ costs a fraction of a shaped one.
                    // Timed against a second equalizer with every band shaped, over the same blocks.
                    // Its own buffer, refilled every pass: a shaped EQ run over its own output 4000
                    // times would amplify it without bound. The copy costs both the same.
                    const auto timeBlocks = [&original](audio::Equalizer &which)
                    {
                        juce::AudioBuffer<float> scratch{2, 256};
                        juce::dsp::AudioBlock<float> scratchBlock{scratch};
                        const auto started = std::chrono::steady_clock::now();
                        for (int i = 0; i < 4000; ++i)
                        {
                            scratch.makeCopyOf(original, true);
                            which.process(scratchBlock);
                        }
                        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
                    };
                    audio::Equalizer shapedForTiming;
                    shapedForTiming.prepare(juce::dsp::ProcessSpec{44100.0, 256, 2});
                    audio::model::EQSettings allShaped{};
                    for (auto &band : allShaped.bands)
                    {
                        band.gainInDecibels = 3.0f;
                    }
                    shapedForTiming.updateParameters(allShaped);
                    const auto flatMicros = timeBlocks(eq);
                    const auto shapedMicros = timeBlocks(shapedForTiming);
                    report.check(flatMicros < shapedMicros * 0.5,
                        std::format("so a flat EQ does a fraction of the work ({:.0f} us against {:.0f} us for ten shaped bands)", flatMicros, shapedMicros));

                    // Now a setting for every band, applied by process() on what stands in for the audio thread.
                    const auto storageBefore = audio::EqualizerTestAccess::coefficientStorage(eq);
                    audio::model::EQSettings shaped{};
                    for (auto &band : shaped.bands)
                    {
                        band.gainInDecibels = 6.0f;
                    }
                    eq.updateParameters(shaped);
                    eq.process(block);
                    const auto storageAfter = audio::EqualizerTestAccess::coefficientStorage(eq);

                    int moved = 0;
                    for (size_t i = 0; i < storageBefore.size(); ++i)
                    {
                        moved += storageBefore[i] != storageAfter[i] ? 1 : 0;
                    }
                    report.check(moved == 0, std::format("new coefficients go into the storage prepare() reserved ({} of 10 bands reallocated)", moved));

                    const auto shapedRuns = audio::EqualizerTestAccess::bandRuns(eq);
                    report.check(std::ranges::all_of(shapedRuns, [](bool b) { return b; }), "and every band with a gain runs");
                }

                // --- the reverb does not wait on the audio thread for new settings (#97) ---
                //
                // Reverb::process, called from the audio callback, took a mutex to read new settings,
                // the same lock the message thread holds while it writes them - so moving a reverb
                // slider could make the audio callback wait on the message thread. It also read the
                // change flag, applied, and only then cleared it, so a change that arrived in between
                // was lost. process now tries the settings handoff once, and a change that finds it
                // busy stays pending for the next block.
                {
                    audio::Reverb reverb;
                    reverb.prepare(juce::dsp::ProcessSpec{44100.0, 64, 2});
                    juce::AudioBuffer<float> buffer{2, 64};
                    buffer.clear();
                    juce::dsp::AudioBlock<float> block{buffer};

                    audio::model::ReverbSettings changed{};
                    changed.roomSize = 0.9f;
                    reverb.updateParameters(changed);

                    // The message thread, mid-write, as far as the audio thread can tell.
                    std::atomic<bool> held{false};
                    std::thread holder{[&reverb, &held]
                        {
                            auto &handoff = audio::ReverbTestAccess::pending(reverb);
                            held.store(util::SettingsHandoffTestAccess::hold(handoff));
                            std::this_thread::sleep_for(std::chrono::milliseconds{300});
                            util::SettingsHandoffTestAccess::release(handoff);
                        }};
                    while (!held.load())
                    {
                        std::this_thread::yield();
                    }

                    const auto started = std::chrono::steady_clock::now();
                    reverb.process(block);
                    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
                    holder.join();

                    report.check(waited < 100, std::format("a block processed while the settings are being written does not wait for them ({} ms)", waited));
                    const auto whileHeld = audio::ReverbTestAccess::current(reverb).roomSize;
                    report.check(whileHeld != changed.roomSize, std::format("so the new settings are not applied in that block (room size {:.2f})", whileHeld));

                    reverb.process(block);
                    const auto afterwards = audio::ReverbTestAccess::current(reverb).roomSize;
                    report.check(afterwards == changed.roomSize, std::format("and the next block applies them - the change stayed pending (room size {:.2f})", afterwards));
                }

                // --- the chain is not reconfigured while the audio thread is running it (#97) ---
                //
                // setChain released the old chain's plugins and prepared the new one's while the old
                // chain was still published - and both usually hold the same instances, because the
                // editor rebuilds the chain from the one it has. prepareToPlay and releaseResources
                // worked on the published chain in place, and the export threads call both while the
                // audio callback may be playing. So a plugin could be released or prepared while the
                // audio thread was inside its processBlock. And setChain dropped its reference to the
                // old chain while the audio thread could still hold one, so a plugin that was only in
                // the old chain could be destroyed in the audio callback.
                //
                // A second thread stands in for the audio callback and calls processBlock without
                // pause, the way the device does. The probe plugin spends 200 us in each block, so a
                // reconfiguration that does not wait for the audio thread lands inside one nearly
                // every time.
                {
                    jucyaudio::ui::ConcurrencyProbeLog log;
                    audio::PluginChain chain;
                    chain.prepareToPlay(44100.0, 64);

                    std::atomic<bool> stopAudio{false};
                    std::thread audioThread{[&chain, &stopAudio]
                        {
                            juce::AudioBuffer<float> block{2, 64};
                            while (!stopAudio.load())
                            {
                                block.clear();
                                chain.processBlock(block);
                            }
                        }};
                    log.audioThread.store(audioThread.get_id());

                    constexpr int rounds = 100;
                    int roundsThatRan = 0;
                    for (int round = 0; round < rounds; ++round)
                    {
                        // A new plugin each round, held only by the chain once this scope ends, so
                        // the next setChain retires the last reference to the previous one.
                        auto probe = std::make_shared<jucyaudio::ui::ConcurrencyProbePlugin>("Concurrency Probe", log);
                        chain.setChain({probe});

                        // Until the audio thread is actually running it, or the race is not there.
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{200};
                        while (probe->blocksProcessed() < 2 && std::chrono::steady_clock::now() < deadline)
                        {
                            std::this_thread::yield();
                        }
                        if (probe->blocksProcessed() >= 2)
                        {
                            ++roundsThatRan;
                        }

                        // What the editor does: rebuild the chain from the instances it already has,
                        // so the old and the new chain share this one.
                        chain.setChain({probe});

                        chain.prepareToPlay(48000.0, 128);
                        chain.releaseResources();
                        chain.prepareToPlay(44100.0, 64);
                    }
                    chain.clear();
                    stopAudio.store(true);
                    audioThread.join();

                    report.check(roundsThatRan == rounds,
                        std::format("the audio thread ran the plugin in every round ({} of {}), so the race was there to lose", roundsThatRan, rounds));
                    const auto overlaps = log.overlaps.load();
                    report.check(overlaps == 0, std::format("no plugin was prepared or released while inside processBlock ({} times it was)", overlaps));
                    const auto destroyed = log.destroyed.load();
                    report.check(destroyed == rounds, std::format("every probe was destroyed ({} of {})", destroyed, rounds));
                    const auto onAudio = log.destroyedOnAudioThread.load();
                    report.check(onAudio == 0, std::format("and none of them on the audio thread ({} were)", onAudio));
                }

                // --- a dismissed singleton dialog leaves the registry at dismissal ---
                //
                // The regression check issue #55 could not have. Its fix was one line - create()
                // instead of launchAsync(), so the enterModalState already written below it is the
                // only one - and the leak it stopped is invisible from outside: the orphaned callback
                // is unreachable and uncounted, and the jassertfalse is Debug-only while this builds
                // Release.
                //
                // What *is* visible is the timing. Owned, the callback runs modalStateFinished on
                // dismissal and unregisters the dialog there. Orphaned, the entry sits in the map
                // until something asks for that id again. getValidDialogWindow cannot show the
                // difference because it erases a dead entry while answering, so this reads the raw
                // map through SingletonComponentDialogTestAccess.
                //
                // This is the one check in the suite that puts a window on screen: enterModalState
                // calls setVisible(true), and a juce::TopLevelWindow becoming visible goes on the
                // desktop. It is created and dismissed inside this block.
                {
                    const juce::String probeId{"SelfTestModalProbe"};
                    report.check(!Singleton::registered(probeId), "the registry does not already hold the probe id");

                    juce::DialogWindow::LaunchOptions probeOptions;
                    probeOptions.resizable = false;
                    jucyaudio::ui::SingletonComponentDialog::showComponent(probeId, "Self Test Modal Probe", new juce::Component{}, probeOptions, true);
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                    report.check(Singleton::registered(probeId), "showing a modal singleton dialog registers it");

                    auto *probeWindow = Singleton::window(probeId);
                    report.check(probeWindow != nullptr, "and the registry holds the window it made");

                    if (probeWindow != nullptr)
                    {
                        report.check(probeWindow->isCurrentlyModal(false), "which is modal, once");

                        // Dismissed the way the window itself would be, rather than through
                        // closeDialog - closeDialog unregisters by hand before deleting, so it erases
                        // the entry whether the callback was owned or not, and would pass either way.
                        probeWindow->exitModalState(0);
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        report.check(!Singleton::registered(probeId),
                            "and dismissing it unregisters the dialog there and then, which only the owned cleanup callback does");
                    }

                    // Whatever happened above, do not leave an entry behind for the next run.
                    jucyaudio::ui::SingletonComponentDialog::closeDialog(probeId);
                }

                // --- entering modal state twice drops the second callback on the floor ---
                //
                // The premise SingletonComponentDialog's modal path rests on, executed rather than
                // read. It used to call launchOptions.launchAsync(), which is create() followed by
                // enterModalState(true, nullptr, true) (juce_DialogWindow.cpp:125-130), and then call
                // enterModalState again with a heap-allocated cleanup callback. Component::enterModalState
                // guards its body with `if (! isCurrentlyModal (false))`, so the second call reached
                // the else branch - a jassertfalse and nothing else. mcm.attachCallback never ran, so
                // nothing owned that callback and nothing deleted it.
                //
                // A plain juce::Component is used rather than a DialogWindow: enterModalState calls
                // setVisible(true), and a component that is not on the desktop shows nothing. This
                // check describes JUCE's behaviour and needs no window to do it - unlike the lifecycle
                // check above, which drives the real showComponent and does put one on screen.
                {
                    struct Recorder final : public juce::ModalComponentManager::Callback
                    {
                        Recorder(int &finishedCount, int &destroyedCount)
                            : finished{finishedCount},
                              destroyed{destroyedCount}
                        {
                        }
                        ~Recorder() override
                        {
                            ++destroyed;
                        }
                        void modalStateFinished(int) override
                        {
                            ++finished;
                        }
                        int &finished;
                        int &destroyed;
                    };

                    int firstFinished = 0;
                    int firstDestroyed = 0;
                    int secondFinished = 0;
                    int secondDestroyed = 0;

                    juce::Component probe;
                    probe.enterModalState(false, new Recorder{firstFinished, firstDestroyed}, false);
                    report.check(probe.isCurrentlyModal(false), "a component that has entered modal state says so");

                    // The second entry. Its callback is kept here because nothing else will own it -
                    // which is the whole point - and is deleted below rather than leaked by the suite.
                    auto *orphan = new Recorder{secondFinished, secondDestroyed};
                    probe.enterModalState(false, orphan, false);

                    probe.exitModalState(0);
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                    report.check(firstFinished == 1, std::format("the callback of the first entry is invoked ({} time(s))", firstFinished));
                    report.check(firstDestroyed == 1, std::format("and deleted by the modal manager that took it ({} time(s))", firstDestroyed));
                    report.check(secondFinished == 0, std::format("the second entry's callback is never invoked ({} time(s))", secondFinished));
                    report.check(
                        secondDestroyed == 0, std::format("nor deleted - nothing took ownership of it, which is the leak ({} deletion(s))", secondDestroyed));

                    delete orphan;
                }

                // --- Escape reaches the dialog even while the caret is in a text field ---
                //
                // Reported from use: "Create Working Set" could not be dismissed with Escape until the
                // user tabbed out of the name field. juce::TextEditor::consumeEscAndReturnKeys defaults
                // to true (juce_TextEditor.h:825) and TextEditor::keyPressed returns it for the escape
                // key, so the key never reaches the DialogWindow and escapeKeyTriggersCloseButton -
                // which these dialogs all set - has nothing to act on.
                //
                // Focusing the field on open is the right behaviour and is not what changed. What
                // changed is that Escape now works while the focus is where it should be, through the
                // listener callback JUCE offers for exactly this, the way ExportMixDialog already did.
                {
                    const auto escape = juce::KeyPress{juce::KeyPress::escapeKey};

                    // The metadata dialogs, through their shared base. These were never broken -
                    // MetaDataEditorDialogBase already wires m_nameEditor.onEscapeKey, which is why
                    // Escape worked on them while Create Working Set needed a tab-out first, and how
                    // the idiom used by the three dialogs that were broken was chosen. The check is
                    // here to hold that wiring in place. closeDialog(false) invokes the finished
                    // callback before it touches any window, so it needs no window.
                    {
                        MixInfo escapeMix{};
                        escapeMix.name = "Escape Me";
                        std::vector<MixTrack> noTracks;
                        const bool created = theTrackLibrary.getMixManager().createOrUpdateMix(escapeMix, noTracks) && escapeMix.mixId > 0;
                        report.check(created, "a mix could be created for the Escape checks");

                        if (created)
                        {
                            int calls = 0;
                            bool sawNameChanged = true;
                            jucyaudio::ui::EditMixMetaDataDialog metadata{escapeMix,
                                [&calls, &sawNameChanged](bool nameChanged, std::string_view)
                                {
                                    ++calls;
                                    sawNameChanged = nameChanged;
                                }};
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                            auto *editor = firstTextEditor(metadata);
                            report.check(editor != nullptr, "the mix metadata dialog has a text field to press Escape in");

                            if (editor != nullptr)
                            {
                                report.check(editor->keyPressed(escape), "the field consumes Escape, which is why the dialog has to be told");

                                // escapePressed() is postCommandMessage, not a direct call
                                // (juce_TextEditor.cpp:623), so the listener hears about it from the
                                // message loop rather than from keyPressed. Same shape as the
                                // textChanged notification ExportMixDialog documents.
                                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                                report.check(calls == 1, std::format("and the dialog closes anyway ({} call(s))", calls));
                                report.check(!sawNameChanged, "as a cancel rather than a save - Escape is the discard key");
                            }
                        }
                    }

                    // The two dialogs that take a name. Their cancel is exitModalState on a parent
                    // DialogWindow, which this suite does not construct, so what is checked here is
                    // that the handler is wired at all - the line the fix adds, and the line whose
                    // absence was the defect. What that handler then does is the same handleCancel
                    // the Cancel button has always called.
                    {
                        jucyaudio::ui::CreateWorkingSetDialogComponent workingSet{5, [](const juce::String &, WorkingSetId) {}};
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        auto *editor = firstTextEditor(workingSet);
                        report.check(editor != nullptr, "the create-working-set dialog has a text field");
                        report.check(editor != nullptr && editor->onEscapeKey != nullptr, "and something listening for Escape in it");
                    }

                    // Create Mix, which unlike its sibling can be driven all the way here:
                    // closeThisDialog(false) invokes the callback before it looks for a parent
                    // window, so the cancel is observable without one.
                    {
                        int calls = 0;
                        bool sawSuccess = true;
                        std::vector<TrackInfo> noTracksForMix;
                        jucyaudio::ui::CreateMixDialogComponent createMix{noTracksForMix,
                            -1,
                            [&calls, &sawSuccess](bool success, const database::MixInfo &)
                            {
                                ++calls;
                                sawSuccess = success;
                            }};
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        auto *editor = firstTextEditor(createMix);
                        report.check(editor != nullptr, "the create-mix dialog has a text field to press Escape in");

                        if (editor != nullptr)
                        {
                            report.check(editor->keyPressed(escape), "its field consumes Escape as well");

                            // Delivered through the message loop - see the note above.
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                            report.check(calls == 1, std::format("and the dialog closes anyway ({} call(s))", calls));
                            report.check(!sawSuccess, "as a cancel, so nothing is created");
                        }
                    }

                    // The marker dialog, whose comment field is multi-line - which changes what Return
                    // does in it and nothing about Escape.
                    {
                        int cancels = 0;
                        jucyaudio::ui::MarkerEditDialog marker;
                        marker.onCancel = [&cancels]
                        {
                            ++cancels;
                        };
                        marker.setupForNewMarker(std::chrono::milliseconds{1000});
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        auto *editor = firstTextEditor(marker);
                        report.check(editor != nullptr, "the marker dialog has a text field to press Escape in");

                        if (editor != nullptr)
                        {
                            report.check(editor->keyPressed(escape), "its field consumes Escape too");

                            // Delivered through the message loop - see the note above.
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                            report.check(cancels == 1, std::format("and the dialog cancels anyway ({} call(s))", cancels));
                        }
                    }
                }

                // --- a mix whose stored name is a path opens inside the Music folder ---
                //
                // The other half of "a name that is a path is a name". The rename check above covers a
                // name typed into the dialog; this covers one the dialog was opened with, which used
                // to go straight to userMusicDirectory.getChildFile. getChildFile *resolves* ".."
                // rather than rejecting it, so such a mix opened already pointing outside Music - and
                // the guard on renaming could not undo it, because what that guarantees is the file
                // staying in the folder it is already in.
                {
                    const auto musicFolder = juce::File::getSpecialLocation(juce::File::userMusicDirectory);

                    for (const auto *hostileName : {"../escaped", "..", "../../deeper/still", "/", "   "})
                    {
                        MixInfo hostileMix{};
                        hostileMix.name = hostileName;
                        std::vector<MixTrack> noTracks;
                        // Reported rather than skipped over. Nothing rejects a name like these today,
                        // so a failure here means the database could not be written - and a silent
                        // continue would drop the checks below while leaving the suite green, which
                        // is the shape of every false clean this project has spent the week removing.
                        // If mix naming ever does start refusing these, this says so out loud and the
                        // case can be dropped deliberately.
                        const bool created = theTrackLibrary.getMixManager().createOrUpdateMix(hostileMix, noTracks) && hostileMix.mixId > 0;
                        report.check(created, std::format("a mix stored as '{}' could be created for the check", hostileName));
                        if (!created)
                        {
                            continue;
                        }

                        ExportMixDialog hostile{hostileMix, nullptr};
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        const auto opened = Access::outputFile(hostile);
                        report.check(opened.getParentDirectory() == musicFolder,
                            std::format("a mix stored as '{}' opens inside the Music folder ({})",
                                hostileName,
                                pathToString(std::filesystem::path{opened.getFullPathName().toStdString()})));
                        report.check(opened.getFileName().isNotEmpty(), std::format("and on a file with a name ('{}')", opened.getFileName().toStdString()));
                    }
                }

                // --- a name nobody touched is not renamed, however it is spelled ---
                //
                // The name this dialog works in is the trimmed one, so a mix stored with padding
                // differs from its own effective name the moment the two are compared. Comparing them
                // is what the first version did, and exporting such a mix quietly renamed it to
                // something the user never typed.
                {
                    MixInfo paddedMix{};
                    paddedMix.name = "  Padded Mix  ";
                    std::vector<MixTrack> noTracks;
                    const bool created = theTrackLibrary.getMixManager().createOrUpdateMix(paddedMix, noTracks) && paddedMix.mixId > 0;
                    report.check(created, "a mix whose stored name has padding could be created");

                    if (created)
                    {
                        ExportMixDialog padded{paddedMix, nullptr};
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        report.check(Access::commit(padded), "committing without touching the name succeeds");
                        report.check(theTrackLibrary.getMixManager().getMix(paddedMix.mixId).name == "  Padded Mix  ",
                            std::format(
                                "and leaves the stored name exactly as it was (says '{}')", theTrackLibrary.getMixManager().getMix(paddedMix.mixId).name));

                        // Typed in and put back. "Has the user been in this field" is the wrong
                        // question - what matters is whether the name in it now differs from the one
                        // stored, and after an edit and an undo it does not.
                        Access::type(padded, Access::mixName(padded), "Something Else");
                        Access::type(padded, Access::mixName(padded), "  Padded Mix  ");
                        report.check(Access::commit(padded), "committing after an edit that was undone succeeds");
                        report.check(theTrackLibrary.getMixManager().getMix(paddedMix.mixId).name == "  Padded Mix  ",
                            std::format("and still leaves the stored name alone (says '{}')", theTrackLibrary.getMixManager().getMix(paddedMix.mixId).name));

                        // Editing the padding, on the other hand, is editing. The field no longer
                        // holds what was stored, so the effective name is written - which normalises
                        // the stored name rather than preserving padding nobody can see. Pinned
                        // because the code decides it either way and the decision should be visible:
                        // untouched is preserved, touched is normalised.
                        Access::type(padded, Access::mixName(padded), "   Padded Mix   ");
                        report.check(Access::commit(padded), "committing a name whose padding was edited succeeds");
                        report.check(theTrackLibrary.getMixManager().getMix(paddedMix.mixId).name == "Padded Mix",
                            std::format("and stores the effective name, because the field was edited (says '{}')",
                                theTrackLibrary.getMixManager().getMix(paddedMix.mixId).name));
                    }
                }

                // --- a rename that cannot happen stops the export ---
                //
                // Mixes.name is UNIQUE COLLATE NOCASE, so a second mix wanting the first one's name is
                // a refusal the database produces on its own - no table has to be broken for it.
                {
                    MixInfo takenName{};
                    takenName.name = "Name Already Taken";
                    MixInfo wantsIt{};
                    wantsIt.name = "Wants That Name";
                    std::vector<MixTrack> noTracks;
                    const bool created = theTrackLibrary.getMixManager().createOrUpdateMix(takenName, noTracks) &&
                                         theTrackLibrary.getMixManager().createOrUpdateMix(wantsIt, noTracks) && takenName.mixId > 0 && wantsIt.mixId > 0;
                    report.check(created, "two mixes could be created, one holding the name the other will ask for");

                    if (created)
                    {
                        ExportMixDialog clashing{wantsIt, nullptr};
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        Access::type(clashing, Access::mixName(clashing), "Name Already Taken");
                        std::string refusal;
                        report.check(!Access::commit(clashing, refusal), "a rename onto a name another mix already has is refused");
                        report.check(!refusal.empty(), std::format("and says why, for the caller to show ('{}')", refusal));
                        report.check(theTrackLibrary.getMixManager().getMix(wantsIt.mixId).name == "Wants That Name", "and the mix keeps the name it had");
                        report.check(Access::mixInfo(clashing).name == "Wants That Name", "so the dialog still reports the old name to its caller");
                    }
                }

                // --- Export, Schedule and Cancel, through the buttons rather than around them ---
                //
                // handleExport is where the rename is committed, so a check that calls
                // commitMixNameIfChanged directly proves it works and not that anything calls it. These
                // go through the same code the buttons run, and watch what the callback is handed.
                {
                    MixInfo buttonMix{};
                    buttonMix.name = "Button Mix";
                    std::vector<MixTrack> noTracks;
                    const bool created = theTrackLibrary.getMixManager().createOrUpdateMix(buttonMix, noTracks) && buttonMix.mixId > 0;
                    report.check(created, "a mix could be created for the button checks");

                    const auto exportTarget = juce::File{juce::String{pathToString(selfTestRoot / "dialog-export.mp3")}};

                    if (created)
                    {
                        // Cancel first: it must not rename, whatever has been typed.
                        {
                            int calls = 0;
                            ExportMixDialog::Result seen{ExportMixDialog::Result::ExportNow};
                            std::string seenName;
                            ExportMixDialog dialog{buttonMix,
                                [&](ExportMixDialog::Result result, const MixInfo &info, const audio::ActiveExportSettings &)
                                {
                                    ++calls;
                                    seen = result;
                                    seenName = info.name;
                                }};
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                            Access::type(dialog, Access::mixName(dialog), "Cancelled Rename");
                            Access::pressCancel(dialog);

                            report.check(
                                calls == 1 && seen == ExportMixDialog::Result::Cancelled, std::format("Cancel reports itself once ({} call(s))", calls));
                            report.check(seenName == "Button Mix", "and hands the caller the name the mix still has");
                            report.check(theTrackLibrary.getMixManager().getMix(buttonMix.mixId).name == "Button Mix",
                                "Cancel renames nothing, however much was typed into the name");
                        }

                        // What the dialog actually handed over, so the reopen check compares against
                        // what was submitted rather than what it assumes was.
                        audio::ActiveExportSettings submitted{};
                        bool scheduledInDatabase = false;

                        // Schedule: renames, because the name belongs to the mix and not to the file.
                        //
                        // handleExport refuses without an export folder, and a scratch library has
                        // none, so one is made here rather than the check being skipped.
                        report.check(theTrackLibrary.getMixManager().createExportFolder("SelfTest Exports", "for the export dialog checks"),
                            "an export folder could be created");

                        // #72: the folder the dialog last used has to reach the config file, not only memory. The
                        // file is given a different value first, because the self-test config outlives a run.
                        const auto savedExportFolder = []
                        {
                            config::RootSettings fromDisk;
                            config::TomlBackend backend{ui::g_strConfigFilename};
                            fromDisk.load(backend);
                            return fromDisk.exportSettings.lastUsedExportFolder.get();
                        };
                        config::theSettings.exportSettings.lastUsedExportFolder.set("#72: not the folder the dialog will use");
                        {
                            config::TomlBackend backend{ui::g_strConfigFilename};
                            config::theSettings.save(backend);
                        }
                        {
                            int calls = 0;
                            ExportMixDialog::Result seen{ExportMixDialog::Result::Cancelled};
                            std::string seenName;
                            ExportMixDialog dialog{buttonMix,
                                [&](ExportMixDialog::Result result, const MixInfo &info, const audio::ActiveExportSettings &settings)
                                {
                                    ++calls;
                                    seen = result;
                                    seenName = info.name;

                                    // What MainComponent.cpp:2908 does with a ScheduleForLater, and the
                                    // only thing anywhere that writes pending_export_settings: the
                                    // dialog hands the settings over, it does not persist them. The
                                    // reopen check below reads back what this writes.
                                    if (result == ExportMixDialog::Result::ScheduleForLater)
                                    {
                                        submitted = settings;
                                        scheduledInDatabase = theTrackLibrary.getMixManager().scheduleMixForExport(info.mixId, settings);
                                    }
                                }};
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                            report.check(!Access::isScheduled(dialog) && Access::exportButtonText(dialog) == "Export",
                                std::format("#257: with no mixes scheduled, Schedule for later defaults unchecked (scheduled={}, button='{}')",
                                    Access::isScheduled(dialog),
                                    Access::exportButtonText(dialog).toStdString()));

                            const bool folderSelected = Access::selectAnExportFolder(dialog);
                            report.check(folderSelected, "an export folder could be selected");
                            if (folderSelected)
                            {
                                Access::setOutputFile(dialog, exportTarget);
                                Access::setSchedule(dialog, true);
                                Access::type(dialog, Access::mixName(dialog), "Scheduled Rename");
                                Access::pressExport(dialog);

                                report.check(calls == 1 && seen == ExportMixDialog::Result::ScheduleForLater,
                                    std::format("scheduling reports itself once ({} call(s))", calls));
                                report.check(seenName == "Scheduled Rename", "and hands the caller the new name");
                                report.check(theTrackLibrary.getMixManager().getMix(buttonMix.mixId).name == "Scheduled Rename",
                                    "a scheduled export renames the mix now rather than when it runs");

                                const auto onDisk = savedExportFolder();
                                report.check(!submitted.exportFolder.empty() && onDisk == submitted.exportFolder,
                                    std::format("#72: the export folder the dialog used is saved to the config file (file says '{}', dialog used '{}')",
                                        onDisk,
                                        submitted.exportFolder));

                                // #72: showing a view with no stored columns used to reload every setting from disk,
                                // discarding whatever had changed in memory since the last save.
                                config::theSettings.exportSettings.lastUsedExportFolder.set("#72: changed in memory, not saved");
                                config::theSettings.uiSettings.libraryViewColumns.clear();
                                database::INavigationNode *libraryNode = new database::LibraryNode{nullptr, "", "Library", "Libraries"};
                                std::vector<database::DataColumnWithIndex> shown;
                                const bool gotColumns = ui::columns::get(libraryNode, shown);
                                const auto shownCount = shown.size();
                                const auto columnCount = libraryNode->getColumns().size();
                                shown.clear(); // its entries point into the node's columns
                                libraryNode->release(REFCOUNT_DEBUG_ARGS);
                                report.check(gotColumns && columnCount > 0 && shownCount == columnCount,
                                    std::format("#72: a view with no stored columns gets all of them ({} shown of {})", shownCount, columnCount));
                                const auto inMemory = config::theSettings.exportSettings.lastUsedExportFolder.get();
                                report.check(inMemory == "#72: changed in memory, not saved",
                                    std::format("#72: and an unrelated setting changed in memory survives it (now '{}')", inMemory));

                                // Back to what the dialog chose, in memory and on disk, for the checks that follow.
                                config::theSettings.exportSettings.lastUsedExportFolder.set(submitted.exportFolder);
                                config::TomlBackend backend{ui::g_strConfigFilename};
                                config::theSettings.save(backend);
                            }
                        }

                        // #257: once another mix is scheduled for export, opening ExportMixDialog for a new
                        // unscheduled mix defaults "Schedule for later" to checked and the button to "Schedule".
                        if (scheduledInDatabase)
                        {
                            MixInfo otherMix{};
                            otherMix.name = "Unscheduled Followup Mix";
                            std::vector<MixTrack> noTracksOther;
                            const bool otherCreated = theTrackLibrary.getMixManager().createOrUpdateMix(otherMix, noTracksOther) && otherMix.mixId > 0;
                            if (otherCreated)
                            {
                                ExportMixDialog otherDialog{otherMix, nullptr};
                                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                                report.check(Access::isScheduled(otherDialog) && Access::exportButtonText(otherDialog) == "Schedule",
                                    std::format("#257: with another mix already scheduled, Schedule for later defaults checked (scheduled={}, button='{}')",
                                        Access::isScheduled(otherDialog),
                                        Access::exportButtonText(otherDialog).toStdString()));
                            }
                        }

                        // #235: Escape in the export dialog's real overwrite prompt. The file exists and a rename is
                        // pending; Escape must leave both as they were. The prompt is answered with Escape once it is up.
                        {
                            const auto existing = juce::File{juce::String{pathToString(selfTestRoot / "escape-overwrite.mp3")}};
                            const juce::String content{"#235: not an mp3, and it has to stay exactly this"};
                            existing.replaceWithText(content);
                            const auto nameBefore = theTrackLibrary.getMixManager().getMix(buttonMix.mixId).name;
                            ModalBoxAnswerer escape{"File Exists",
                                [](juce::AlertWindow &alert)
                                {
                                    // Through Component, where keyPressed is public; AlertWindow's override handles it.
                                    return static_cast<juce::Component &>(alert).keyPressed(juce::KeyPress{juce::KeyPress::escapeKey});
                                }};

                            int calls = 0;
                            ExportMixDialog dialog{buttonMix,
                                [&](ExportMixDialog::Result, const MixInfo &, const audio::ActiveExportSettings &)
                                {
                                    ++calls;
                                }};
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                            const bool folderSelected = Access::selectAnExportFolder(dialog);
                            if (folderSelected)
                            {
                                Access::setSchedule(dialog, false);
                                Access::type(dialog, Access::mixName(dialog), "#235 Renamed Then Escaped");
                                Access::chooseOutputFile(dialog, existing);
                                Access::pressExport(dialog);
                            }
                            report.check(folderSelected && escape.seen && escape.acted && !escape.closedByFallback,
                                std::format("#235: Escape closes the export dialog's overwrite prompt (prompt seen {}, Escape taken {}, closed by the "
                                            "fallback {})",
                                    escape.seen,
                                    escape.acted,
                                    escape.closedByFallback));
                            const auto nameAfter = theTrackLibrary.getMixManager().getMix(buttonMix.mixId).name;
                            report.check(calls == 0 && existing.loadFileAsString() == content && nameAfter == nameBefore,
                                std::format("#235: and cancels the export: no result reported ({} call(s)), the file untouched, the mix still '{}' "
                                            "(was '{}')",
                                    calls,
                                    nameAfter,
                                    nameBefore));
                            existing.deleteFile();
                        }

                        // Reopening a mix that has a pending export restores what was chosen last time,
                        // and a rename must leave every bit of it alone. The scheduled export above
                        // wrote exactly such a row, so this reads one back rather than staging one.
                        {
                            report.check(scheduledInDatabase, "scheduling wrote the pending settings, the way the app writes them");

                            const auto pending = theTrackLibrary.getMixManager().getPendingExportSettings(buttonMix.mixId);
                            report.check(pending.has_value(), "and they read back");

                            const auto scheduled = theTrackLibrary.getMixManager().getMix(buttonMix.mixId);
                            const juce::File submittedFile{juce::String{submitted.outputPath.string()}};

                            ExportMixDialog reopened{scheduled, nullptr};
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                            report.check(Access::outputFile(reopened) == submittedFile,
                                std::format("reopening restores the output file the scheduled export was given ({})",
                                    Access::outputFile(reopened).getFileName().toStdString()));

                            const auto restoredTitle = Access::title(reopened).getText().toStdString();
                            const auto restoredNumber = Access::trackNumber(reopened).getText().toStdString();
                            report.check(restoredTitle == submitted.title, std::format("and the track title it was given (says '{}')", restoredTitle));

                            // Why the restore marks all three fields edited: everything here was chosen
                            // deliberately last time, so a rename now must not quietly discard it.
                            Access::type(reopened, Access::mixName(reopened), "4099 - Renamed After Scheduling");
                            report.check(Access::outputFile(reopened) == submittedFile,
                                std::format("and renaming does not move the pending export's output file ({})",
                                    Access::outputFile(reopened).getFileName().toStdString()));
                            report.check(Access::title(reopened).getText().toStdString() == restoredTitle,
                                std::format("nor rewrite the track title it restored (says '{}')", Access::title(reopened).getText().toStdString()));
                            report.check(Access::trackNumber(reopened).getText().toStdString() == restoredNumber,
                                std::format("nor the track number (says '{}')", Access::trackNumber(reopened).getText().toStdString()));
                        }
                    }
                }
            }

            // --- 7. Seeks and rebuilt states are placed on the audio thread, without the engine's lock (#66) ---
            //
            // m_critSec is held by the message thread while it unloads a mix, rebuilds the playback state
            // or the device is prepared. A callback that took it to apply a seek waited on the message
            // thread, which is a dropout. Without the lock, only the audio thread may move the sources of a
            // published state, so a rebuilt state is placed by the audio thread when it first renders it.
            {
                using Engine = audio::MixPlaybackEngineTestAccess;
                audio::MixProjectLoader engineLoader;
                audio::MixPlaybackEngine engine;
                constexpr int kBlock = 512;
                static constexpr double kRate = 44100.0;
                const auto blockMs = static_cast<int64_t>(kBlock * 1000.0 / kRate); // 11 ms, truncated as getPosition does
                const auto samplesAt = [](int64_t ms)
                {
                    return static_cast<juce::int64>((ms / 1000.0) * kRate);
                };

                if (!engineLoader.loadMix(mixId) || !engine.loadMix(&engineLoader))
                {
                    report.check(false, "#66: the fixture mix loads into a playback engine");
                }
                else
                {
                    engine.prepareToPlay(kBlock, kRate);
                    engine.setPaused(false);
                    juce::AudioBuffer<float> buffer{2, kBlock};
                    const juce::AudioSourceChannelInfo block{&buffer, 0, kBlock};
                    const auto total = engine.getTotalDuration().count();
                    report.note(std::format("#66: the engine holds a {} ms mix", total));

                    // A seek takes effect on the next block, before it is rendered.
                    engine.setPosition(Duration_t{total / 2});
                    engine.getNextAudioBlock(block);
                    const auto afterSeek = engine.getPosition().count();
                    report.check(afterSeek == total / 2 + blockMs,
                        std::format("#66: a seek takes effect on the next block, which then plays from there (at {} ms, expected {})",
                            afterSeek,
                            total / 2 + blockMs));
                    const auto misplacedBySeek = Engine::misplacedSources(engine, samplesAt(total / 2));
                    report.check(misplacedBySeek == 0, std::format("#66: and every source was placed at the seek target ({} misplaced)", misplacedBySeek));

                    // Applied while another thread holds the lock. The callback runs with a deadline: one that
                    // blocks fails the check, and is then let go, instead of hanging the suite.
                    bool returned = false;
                    {
                        const juce::ScopedLock heldByAnotherThread{engine.getLock()};
                        engine.setPosition(Duration_t{total / 4});
                        auto callback = std::async(std::launch::async,
                            [&engine, &block]
                            {
                                engine.getNextAudioBlock(block);
                            });
                        returned = callback.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
                        if (!returned)
                        {
                            const juce::ScopedUnlock release{engine.getLock()};
                            callback.wait();
                        }
                    }
                    report.check(returned, "#66: the audio callback applies a seek while another thread holds the engine's lock");
                    const auto afterLockedSeek = engine.getPosition().count();
                    report.check(afterLockedSeek == total / 4 + blockMs,
                        std::format("#66: and that seek took effect (at {} ms, expected {})", afterLockedSeek, total / 4 + blockMs));

                    // A rebuilt state is published unplaced and placed by the callback at the clock it renders
                    // from. The rebuild itself leaves the clock alone.
                    const auto clockBeforeRebuild = Engine::clock(engine);
                    engine.recalculateTrackPositions();
                    report.check(Engine::clock(engine) == clockBeforeRebuild,
                        std::format("#66: rebuilding the playback state leaves the clock alone ({} -> {} samples)", clockBeforeRebuild, Engine::clock(engine)));
                    engine.getNextAudioBlock(block);
                    const auto misplacedAfterRebuild = Engine::misplacedSources(engine, clockBeforeRebuild);
                    report.check(misplacedAfterRebuild == 0,
                        std::format("#66: the first block of the rebuilt state places every source at the clock ({} misplaced)", misplacedAfterRebuild));
                    report.check(Engine::clock(engine) == clockBeforeRebuild + kBlock,
                        std::format("#66: and plays one block from there ({} -> {} samples)", clockBeforeRebuild, Engine::clock(engine)));

                    // A seek still pending when a rebuilt state is first rendered wins over the clock.
                    engine.recalculateTrackPositions();
                    engine.setPosition(Duration_t{total / 3});
                    engine.getNextAudioBlock(block);
                    const auto misplacedRebuildAndSeek = Engine::misplacedSources(engine, samplesAt(total / 3));
                    report.check(misplacedRebuildAndSeek == 0,
                        std::format("#66: a seek pending when a rebuilt state is first rendered places it at the seek target ({} misplaced)",
                            misplacedRebuildAndSeek));
                    report.check(Engine::clock(engine) == samplesAt(total / 3) + kBlock,
                        std::format("#66: and plays from there ({} samples, expected {})", Engine::clock(engine), samplesAt(total / 3) + kBlock));

                    engine.setPaused(true);
                    engine.releaseResources();
                }
            }

            // --- 7b. Sources are read through a buffer the read-ahead thread fills, for a window of them (#151) ---
            //
            // The audio thread used to read and decode every playing file itself, and every source of the mix was
            // prepared up front. Now each source reads from a ReadAheadSource the engine's read-ahead thread fills,
            // without a lock on the audio thread, and only the sources playing and the next two to start are
            // prepared. One-second ramps, each its own level, so a sample read from the wrong file, the wrong place
            // or not at all is told apart from the right one. Blocks are rendered at about the real-time rate.
            {
                using Engine = audio::MixPlaybackEngineTestAccess;
                constexpr int kRampFiles = 5;
                constexpr int kRampSamples = 44100;
                static constexpr int kCueMs = 100;
                constexpr int kSegmentMs = 900;
                constexpr int kBlock = 512;
                // Sample n of ramp k (1-based) holds base(k) + 4 * (n % 1000): a step of four, so a one-sample slip
                // shows even where rows overlap and their samples add up.
                const auto rampValue = [](int k, juce::int64 n)
                {
                    return 4000 * k + 4 * static_cast<int>(n % 1000);
                };

                // A mono 16-bit WAV of ramp k, `samples` long, at `rate`.
                const auto writeRamp = [&rampValue](const std::filesystem::path &path, int k, int rate, int samples)
                {
                    std::ofstream out{path, std::ios::binary};
                    const auto u32 = [&out](uint32_t v)
                    {
                        const unsigned char bytes[4]{static_cast<unsigned char>(v & 0xFF),
                            static_cast<unsigned char>((v >> 8) & 0xFF),
                            static_cast<unsigned char>((v >> 16) & 0xFF),
                            static_cast<unsigned char>((v >> 24) & 0xFF)};
                        out.write(reinterpret_cast<const char *>(bytes), 4);
                    };
                    const auto u16 = [&out](uint16_t v)
                    {
                        const unsigned char bytes[2]{static_cast<unsigned char>(v & 0xFF), static_cast<unsigned char>((v >> 8) & 0xFF)};
                        out.write(reinterpret_cast<const char *>(bytes), 2);
                    };
                    out.write("RIFF", 4);
                    u32(36 + samples * 2);
                    out.write("WAVEfmt ", 8);
                    u32(16);
                    u16(1);
                    u16(1);
                    u32(rate);
                    u32(rate * 2);
                    u16(2);
                    u16(16);
                    out.write("data", 4);
                    u32(samples * 2);
                    for (int n = 0; n < samples; ++n)
                    {
                        u16(static_cast<uint16_t>(rampValue(k, n)));
                    }
                    return out.good();
                };
                const auto rampDir = workRoot / "Ramps";
                std::filesystem::create_directories(rampDir, ec);
                bool written = !ec;
                for (int k = 1; k <= kRampFiles && written; ++k)
                {
                    written = writeRamp(rampDir / std::format("ramp{}.wav", k), k, 44100, kRampSamples);
                }
                // One second of ramp 1 at 96 kHz, alone in its folder, so the same loader plays it.
                const auto ramp96Dir = workRoot / "Ramps96";
                std::filesystem::create_directories(ramp96Dir, ec);
                written = written && !ec && writeRamp(ramp96Dir / "ramp1.wav", 1, 96000, 96000);

                // A loader filled directly: these rows need no database, only a folder their paths resolve under.
                // Row k plays ramp k+1 from its cue point, with the attach points given, and to its end or, where
                // `cueEnds` has an entry for it, that many milliseconds from its end (a negative cueEnd ends it early).
                // The files are ramp<k>.<extension>. Every row gets `envelope`, none if it is empty.
                struct RampMixLoader final : audio::MixProjectLoader
                {
                    RampMixLoader(FolderId folderId,
                        const std::vector<std::pair<int, int>> &attach,
                        const std::vector<int> &cueEnds = {},
                        const std::string &extension = "wav",
                        const std::vector<EnvelopePoint> &envelope = {})
                    {
                        m_trackInfos.reserve(attach.size());
                        for (int k = 1; k <= static_cast<int>(attach.size()); ++k)
                        {
                            TrackInfo info{};
                            info.trackId = 9150 + k;
                            info.folderId = folderId;
                            info.filename = std::format("ramp{}.{}", k, extension);
                            info.duration = Duration_t{1000};
                            info.samplerate = 44100;
                            m_trackInfos.push_back(info);

                            MixTrack row{};
                            row.trackId = info.trackId;
                            row.orderInMix = k - 1;
                            row.cueStart = Duration_t{kCueMs};
                            row.attachFrom = Duration_t{attach[k - 1].first};
                            row.attachTo = Duration_t{attach[k - 1].second};
                            row.cueEnd = Duration_t{k <= static_cast<int>(cueEnds.size()) ? cueEnds[k - 1] : 0};
                            row.envelopePoints = envelope;
                            m_mixTracks.push_back(row);
                        }
                        for (const auto &info : m_trackInfos)
                        {
                            m_trackInfosMap[info.trackId] = &info;
                        }
                    }
                };

                // Rows back to back: each starts where the one before ends.
                const std::vector<std::pair<int, int>> sequential(kRampFiles, {kCueMs, kCueMs + kSegmentMs});

                const auto rampFolder = written ? db.getFolderDatabase().findOrCreateFolderByPath(rampDir) : FolderId{-1};
                const auto ramp96Folder = written ? db.getFolderDatabase().findOrCreateFolderByPath(ramp96Dir) : FolderId{-1};
                report.check(rampFolder > 0 && ramp96Folder > 0, "#151: the ramp fixtures are written and their folders resolve");

                struct Tally
                {
                    int blocks{0};
                    int silentBlocks{0};
                    int wrongSamples{0};
                    std::string firstWrong;
                    // The most sources the audio thread visited for one block.
                    int mostVisited{0};

                    bool clean() const
                    {
                        return silentBlocks == 0 && wrongSamples == 0;
                    }
                    std::string describe() const
                    {
                        return std::format(
                            "{} blocks, {} silent, {} wrong{}{}", blocks, silentBlocks, wrongSamples, firstWrong.empty() ? "" : ", ", firstWrong);
                    }
                };

                // One engine over one ramp mix at 44.1 kHz, and what it must play.
                struct RampPlayer
                {
                    RampMixLoader loader;
                    audio::MixPlaybackEngine engine;
                    juce::AudioBuffer<float> buffer{2, kBlock};
                    std::vector<juce::int64> starts;
                    // How long each row plays, and how long one plays that has no cueEnd.
                    std::vector<juce::int64> lengths;
                    juce::int64 segment{0};
                    juce::int64 cue{0};
                    juce::int64 mixEnd{0};
                    bool loaded{false};

                    RampPlayer(FolderId folder,
                        const std::vector<std::pair<int, int>> &attach,
                        const std::vector<int> &cueEnds = {},
                        const std::vector<EnvelopePoint> &envelope = {})
                        : loader{folder, attach, cueEnds, "wav", envelope}
                    {
                        constexpr double kRate{44100.0};
                        segment = static_cast<juce::int64>(kSegmentMs * kRate / 1000.0);
                        cue = static_cast<juce::int64>(kCueMs * kRate / 1000.0);
                        const auto &rows = loader.getMixTracks();
                        const auto rowStarts = database::calculateMixTrackStarts(rows);
                        for (size_t k = 0; k < rows.size(); ++k)
                        {
                            starts.push_back(static_cast<juce::int64>((rowStarts[k].count() / 1000.0) * kRate));
                            lengths.push_back(static_cast<juce::int64>(((kSegmentMs + rows[k].cueEnd.count()) / 1000.0) * kRate));
                            mixEnd = std::max(mixEnd, starts.back() + lengths.back());
                        }
                        engine.prepareToPlay(kBlock, kRate);
                        loaded = engine.loadMix(&loader);
                    }
                };

                // What the sample at mix clock c must be: every row playing there, each from its cue point.
                const auto expectedAt = [&](const RampPlayer &player, juce::int64 c)
                {
                    int value = 0;
                    for (size_t k = 0; k < player.starts.size(); ++k)
                    {
                        if (c >= player.starts[k] && c < player.starts[k] + player.lengths[k])
                        {
                            value += rampValue(static_cast<int>(k) + 1, c - player.starts[k] + player.cue);
                        }
                    }
                    return value;
                };

                // Renders one block and compares it with the ramps. The block starts where the clock is after it,
                // less its length, so a seek applied at its start is accounted for; at the end of the mix, where the
                // clock stops, it starts where the clock was before it. No sample the mix plays is zero,
                // so a zero is a buffer not filled in time and counts the block as silent; any other mismatch is a
                // sample read from the wrong place or missing a row.
                const auto renderAndCompare = [&](RampPlayer &player, Tally &tally)
                {
                    const juce::AudioSourceChannelInfo block{&player.buffer, 0, kBlock};
                    const auto before = Engine::clock(player.engine);
                    player.engine.getNextAudioBlock(block);
                    const auto after = Engine::clock(player.engine);
                    tally.mostVisited = std::max(tally.mostVisited, Engine::sourcesVisited(player.engine));
                    const auto from = after == player.mixEnd ? before : after - kBlock;
                    bool silent = false;
                    for (int i = 0; i < kBlock && from + i < player.mixEnd; ++i)
                    {
                        const auto got = static_cast<int>(std::lround(player.buffer.getSample(0, i) * 32768.0f));
                        const auto expected = expectedAt(player, from + i);
                        if (got == 0)
                        {
                            silent = true;
                        }
                        else if (std::abs(got - expected) > 2)
                        {
                            ++tally.wrongSamples;
                            if (tally.firstWrong.empty())
                            {
                                tally.firstWrong = std::format("clock {}: {} instead of {}", from + i, got, expected);
                            }
                        }
                    }
                    ++tally.blocks;
                    tally.silentBlocks += silent ? 1 : 0;
                };
                const auto pace = []
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds{11});
                };
                const auto playUntil = [&](RampPlayer &player, juce::int64 clock)
                {
                    Tally tally;
                    while (Engine::clock(player.engine) < clock)
                    {
                        pace();
                        renderAndCompare(player, tally);
                    }
                    return tally;
                };
                const auto waitForPrepared = [&](RampPlayer &player, const std::string &rows)
                {
                    for (int i = 0; i < 100 && Engine::preparedSources(player.engine) != rows; ++i)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds{10});
                    }
                    return Engine::preparedSources(player.engine);
                };
                // Waits for `flag`, for at most two seconds; says whether it came.
                const auto waitFor = [](const std::atomic<bool> &flag)
                {
                    for (int i = 0; i < 400 && !flag.load(); ++i)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds{5});
                    }
                    return flag.load();
                };
                // A hook that says it was entered and then holds its thread until released.
                struct Gate
                {
                    std::atomic<bool> entered{false};
                    std::atomic<bool> open{false};
                    std::function<void()> hook()
                    {
                        return [this]
                        {
                            entered.store(true);
                            for (int i = 0; i < 2000 && !open.load(); ++i)
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{5});
                            }
                        };
                    }
                };

                if (rampFolder > 0)
                {
                    RampPlayer player{rampFolder, sequential};
                    auto &engine = player.engine;
                    const auto segment = player.segment;
                    if (!player.loaded)
                    {
                        report.check(false, "#151: the ramp mix loads into a playback engine");
                    }
                    else
                    {
                        report.check(engine.getTotalDuration().count() == kRampFiles * kSegmentMs,
                            std::format("#151: the ramp mix is {} ms long (says {})", kRampFiles * kSegmentMs, engine.getTotalDuration().count()));
                        report.check(Engine::preparedSources(engine).empty(),
                            std::format("#151: while paused, loading a mix prepares no buffer (prepared: '{}')", Engine::preparedSources(engine)));

                        // Starting playback fills the buffers the first blocks read, before the first block.
                        engine.setPaused(false);
                        report.check(Engine::preparedSources(engine) == "0,1,2",
                            std::format("#151: starting playback prepares the playing source and those starting within two seconds (prepared: '{}')",
                                Engine::preparedSources(engine)));
                        Tally first;
                        renderAndCompare(player, first);
                        report.check(first.clean(), std::format("#151: and the first block plays the first ramp from its cue point ({})", first.describe()));

                        // Through two transitions at the real-time rate. Every source that starts here was prepared
                        // by the window keeper.
                        const auto run = playUntil(player, segment * 2 + segment / 2);
                        report.check(
                            run.clean(), std::format("#151: across two track changes every ramp plays from its cue point, gapless ({})", run.describe()));
                        // Rows back to back: a block overlaps one row, or two where one ends inside it.
                        report.check(run.mostVisited >= 1 && run.mostVisited <= 2,
                            std::format("#151: and the audio thread visits the one or two rows around each block, not all {} ({} at most)",
                                kRampFiles,
                                run.mostVisited));
                        const auto windowMid = waitForPrepared(player, "2,3,4");
                        report.check(windowMid == "2,3,4",
                            std::format("#151: in the third track, the two that ended are released and the two starting within two seconds are prepared "
                                        "(prepared: '{}')",
                                windowMid));

                        // Into the fourth track, which the keeper prepared while the second played and which no seek
                        // has placed since.
                        const auto intoFourth = playUntil(player, segment * 3 + segment / 4);
                        report.check(intoFourth.clean(),
                            std::format("#151: and the fourth track, prepared by the keeper, starts from its cue point ({})", intoFourth.describe()));

                        // The keeper stalled in its turn, holding m_windowMutex: the audio thread copies what is
                        // buffered without waiting for it. The callback runs with a deadline; one that blocks fails
                        // the check, and the keeper is let go before the callback is waited for, so the suite goes on.
                        {
                            Gate stall;
                            Engine::setInTurn(engine, stall.hook());
                            const bool stalled = waitFor(stall.entered);
                            Tally duringStall;
                            auto callback = std::async(std::launch::async,
                                [&]
                                {
                                    renderAndCompare(player, duringStall);
                                });
                            const bool returned = callback.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
                            if (!returned)
                            {
                                stall.open.store(true);
                            }
                            callback.wait();

                            // Control calls while it is held: a resume and a rebuild each wait for the window, but
                            // only so long. (The gate lets go by itself after ten seconds, so an unbounded wait shows
                            // as a slow call here rather than a hung suite.)
                            const auto timed = [](const auto &call)
                            {
                                const auto started = std::chrono::steady_clock::now();
                                call();
                                return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
                            };
                            const auto resumeMs = timed(
                                [&engine]
                                {
                                    engine.setPaused(true);
                                    engine.setPaused(false);
                                });
                            const auto rebuildMs = timed(
                                [&engine]
                                {
                                    engine.recalculateTrackPositions();
                                });
                            stall.open.store(true);
                            Engine::setInTurn(engine, {});
                            report.check(stalled && returned && duringStall.clean(),
                                std::format("#151: while the read-ahead thread is held in its turn, holding the window lock, the audio callback still returns "
                                            "at once with "
                                            "the buffered samples (held: {}, returned: {}, {})",
                                    stalled,
                                    returned,
                                    duringStall.describe()));
                            report.check(resumeMs < 1000 && rebuildMs < 1000,
                                std::format("#151: and a pause and resume, and a rebuild, each return within a second ({} ms and {} ms)", resumeMs, rebuildMs));
                            const auto windowAfterStall = waitForPrepared(player, "3,4");
                            report.check(windowAfterStall == "3,4",
                                std::format(
                                    "#151: once the read-ahead thread goes on, the rebuilt state's window is prepared (prepared: '{}')", windowAfterStall));
                            std::this_thread::sleep_for(std::chrono::milliseconds{100});
                        }

                        // A seek forward within a source's buffer plays at once; a seek to a released source plays no
                        // wrong sample and recovers within twenty blocks (a quarter second).
                        const auto afterSeek = [&](Duration_t target, int blocks)
                        {
                            engine.setPosition(target);
                            Tally tally;
                            int silentFirst = 0;
                            for (int i = 0; i < blocks; ++i)
                            {
                                pace();
                                const auto silentBefore = tally.silentBlocks;
                                renderAndCompare(player, tally);
                                silentFirst += (tally.silentBlocks > silentBefore && silentFirst == i) ? 1 : 0;
                            }
                            return std::pair{tally, silentFirst};
                        };
                        const auto [forward, forwardSilent] = afterSeek(Duration_t{3 * kSegmentMs + 600}, 10);
                        report.check(forward.clean(), std::format("#151: a seek forward within a buffered source plays at once ({})", forward.describe()));
                        const auto [back, backSilent] = afterSeek(Duration_t{200}, 40);
                        report.check(back.wrongSamples == 0 && back.silentBlocks == backSilent && backSilent <= 20,
                            std::format("#151: a seek back to a released source plays the right samples once it is filled ({} silent blocks first, {})",
                                backSilent,
                                back.describe()));
                        const auto windowBack = waitForPrepared(player, "0,1,2");
                        report.check(windowBack == "0,1,2", std::format("#151: and the window follows it (prepared: '{}')", windowBack));

                        // An unpause while playing (playMixFrom seeks and calls setPaused(false) without pausing)
                        // with a callback in flight: no ready source is moved off the audio thread.
                        {
                            Gate inFlight;
                            Engine::setInCallback(engine, inFlight.hook());
                            Tally held;
                            auto callback = std::async(std::launch::async,
                                [&]
                                {
                                    renderAndCompare(player, held);
                                });
                            const bool entered = waitFor(inFlight.entered);
                            const auto before = Engine::readPositions(engine);
                            engine.setPosition(Duration_t{450});
                            auto unpause = std::async(std::launch::async,
                                [&engine]
                                {
                                    engine.setPaused(false);
                                });
                            const bool unpaused = unpause.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
                            const auto after = Engine::readPositions(engine);
                            inFlight.open.store(true);
                            callback.wait();
                            unpause.wait();
                            Engine::setInCallback(engine, {});
                            report.check(entered && unpaused && before == after,
                                std::format("#151: unpausing while playing, with a callback in flight, returns and moves no ready source "
                                            "(in flight: {}, returned: {}, '{}' -> '{}')",
                                    entered,
                                    unpaused,
                                    before,
                                    after));
                        }

                        // A pause and a resume to a seek outside the window while a callback that began before the
                        // pause is still in flight. The keeper must not release a source under that callback, so it
                        // waits for it; the resume waits for the keeper only so long, then plays from the target
                        // once the keeper has gone on.
                        {
                            Gate inFlight;
                            Engine::setInCallback(engine, inFlight.hook());
                            Tally held;
                            auto callback = std::async(std::launch::async,
                                [&]
                                {
                                    renderAndCompare(player, held);
                                });
                            const bool entered = waitFor(inFlight.entered);
                            engine.setPaused(true);
                            engine.setPosition(Duration_t{4 * kSegmentMs + 300});
                            auto resume = std::async(std::launch::async,
                                [&engine]
                                {
                                    engine.setPaused(false);
                                });
                            const bool returnedWhileHeld = resume.wait_for(std::chrono::seconds{1}) == std::future_status::ready;
                            inFlight.open.store(true);
                            callback.wait();
                            resume.wait();
                            Engine::setInCallback(engine, {});
                            report.check(entered && returnedWhileHeld,
                                std::format("#151: a resume whose window needs a source released under a callback in flight returns within a "
                                            "second (in flight: {}, returned: {})",
                                    entered,
                                    returnedWhileHeld));
                            Tally resumed;
                            int silentFirst = 0;
                            for (int i = 0; i < 20; ++i)
                            {
                                pace();
                                const auto silentBefore = resumed.silentBlocks;
                                renderAndCompare(player, resumed);
                                silentFirst += (resumed.silentBlocks > silentBefore && silentFirst == i) ? 1 : 0;
                            }
                            report.check(resumed.wrongSamples == 0 && resumed.silentBlocks == silentFirst && silentFirst <= 10,
                                std::format("#151: and then plays from the seek target ({} silent blocks first, {})", silentFirst, resumed.describe()));
                        }

                        // Paused, moved, and started again: the fill happens at the target, so nothing is silent - when the
                        // keeper has the window ready within kWindowWaitMs. On a machine too busy for that, the resume gives
                        // up, logs it, and starts without the window (#221): then what follows the silence must still be the
                        // target's samples. Once as it comes, and once with the keeper held past the wait, so the second
                        // case runs every time.
                        const auto resumeAfterPausedSeek = [&](Duration_t target, bool holdKeeper)
                        {
                            engine.setPaused(true);
                            engine.setPosition(target);
                            bool waitedOut = false;
                            // The window as the resume left it, for the message when the check fails (#232).
                            std::string windowAtResume;
                            {
                                // Held in its turn until the resume has returned, so the wait gives up whatever the
                                // timing. Released, and the hook cleared, when this scope ends - also by an exception -
                                // so the keeper never calls into a gate that is gone.
                                Gate keeperHeld;
                                struct ReleaseKeeper
                                {
                                    Gate &gate;
                                    audio::MixPlaybackEngine &engine;
                                    bool installed;
                                    ~ReleaseKeeper()
                                    {
                                        gate.open.store(true);
                                        if (installed)
                                        {
                                            // Takes the lock a held turn holds, so it returns once the keeper has left the hook.
                                            Engine::setInTurn(engine, {});
                                        }
                                    }
                                } releaseKeeper{keeperHeld, engine, holdKeeper};
                                if (holdKeeper)
                                {
                                    Engine::setInTurn(engine, keeperHeld.hook());
                                }
                                const auto timedOutBefore = Engine::windowWaitsTimedOut(engine);
                                engine.setPaused(false);
                                waitedOut = Engine::windowWaitsTimedOut(engine) != timedOutBefore;
                                windowAtResume = Engine::windowSnapshot(engine, kBlock);
                            }
                            // The engine's own conversion, at the ramp mix's 44.1 kHz. The first block starts at the
                            // target, silent or not: samples that follow the clock would also match a seek ignored.
                            const auto targetClock = static_cast<juce::int64>((target.count() / 1000.0) * 44100.0);
                            juce::int64 firstFrom{-1};
                            Tally tally;
                            int silentFirst = 0;
                            for (int i = 0; i < (waitedOut ? 40 : 5); ++i)
                            {
                                if (waitedOut)
                                {
                                    pace();
                                }
                                const auto silentBefore = tally.silentBlocks;
                                renderAndCompare(player, tally);
                                if (i == 0)
                                {
                                    firstFrom = Engine::clock(engine) - kBlock;
                                }
                                silentFirst += (tally.silentBlocks > silentBefore && silentFirst == i) ? 1 : 0;
                            }
                            const bool fromTarget = firstFrom == targetClock;
                            const bool passed =
                                fromTarget && (waitedOut ? tally.wrongSamples == 0 && tally.silentBlocks == silentFirst && silentFirst < 40 : tally.clean());
                            return std::tuple{passed,
                                waitedOut,
                                silentFirst,
                                std::format("first block at {}, target {}; {}", firstFrom, targetClock, tally.describe()),
                                std::format("; window at resume (row:ready/placement/placed at/reads at/block buffered): {}", windowAtResume)};
                        };
                        // The window at resume is printed only when a check fails, whichever part of it failed (#232).
                        const auto [resumedOk, resumedWaitedOut, resumedSilent, resumedText, resumedWindow] =
                            resumeAfterPausedSeek(Duration_t{kSegmentMs + 450}, false);
                        report.check(resumedOk,
                            std::format("#151: starting playback after a seek while paused plays from the target at once, or after the fill if the "
                                        "window wait gave up (gave up: {}, {} silent blocks first, {}{})",
                                resumedWaitedOut,
                                resumedSilent,
                                resumedText,
                                resumedOk ? std::string{} : resumedWindow));
                        const auto [heldOk, heldWaitedOut, heldSilent, heldText, heldWindow] = resumeAfterPausedSeek(Duration_t{kSegmentMs + 150}, true);
                        report.check(heldOk && heldWaitedOut,
                            std::format("#221: with the keeper held past the wait, the resume gives up, says so, and plays the target's samples once "
                                        "they are filled (gave up: {}, {} silent blocks first, {}{})",
                                heldWaitedOut,
                                heldSilent,
                                heldText,
                                heldOk && heldWaitedOut ? std::string{} : heldWindow));

                        // Played on, paused, and moved back within the same source. Its buffer holds what follows the
                        // position it had read to, not the target: the keeper places it at the target and fills it
                        // there before playback starts - or, if the resume's wait gives up first (#226), after the fill.
                        std::ignore = playUntil(player, Engine::clock(engine) + 10 * kBlock);
                        const auto [movedBackOk, movedBackWaitedOut, movedBackSilent, movedBackText, movedBackWindow] =
                            resumeAfterPausedSeek(Duration_t{kSegmentMs + 150}, false);
                        report.check(movedBackOk,
                            std::format("#151: starting playback after a seek back within the same source while paused plays from the target at "
                                        "once, or after the fill if the window wait gave up (gave up: {}, {} silent blocks first, {}{})",
                                movedBackWaitedOut,
                                movedBackSilent,
                                movedBackText,
                                movedBackOk ? std::string{} : movedBackWindow));

                        // A state rebuilt during playback is filled before it is published, and the one it replaced
                        // is freed, with its buffers, once nothing holds it: at once, or by the keeper's next turn if
                        // the keeper was in one with it.
                        const auto waitForRetired = [&engine]
                        {
                            for (int i = 0; i < 100 && Engine::retiredStates(engine) != 0; ++i)
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{10});
                            }
                            return Engine::retiredStates(engine);
                        };
                        engine.recalculateTrackPositions();
                        const auto retiredAfterRebuild = waitForRetired();
                        report.check(retiredAfterRebuild == 0,
                            std::format("#151: a rebuild during playback frees the state it replaced ({} retired states held)", retiredAfterRebuild));
                        Tally rebuilt;
                        for (int i = 0; i < 5; ++i)
                        {
                            renderAndCompare(player, rebuilt);
                        }
                        report.check(rebuilt.clean(), std::format("#151: and the rebuilt state plays on without a gap ({})", rebuilt.describe()));

                        engine.recalculateTrackPositions();
                        engine.setPaused(true);
                        engine.releaseResources();
                        const auto retiredAfterRelease = waitForRetired();
                        // A buffer the keeper was reading into when the device was released is released by the keeper
                        // when that read returns, so this waits for it as for any change to the window.
                        const auto preparedAfterRelease = waitForPrepared(player, "");
                        report.check(preparedAfterRelease.empty() && retiredAfterRelease == 0,
                            std::format("#151: releasing the device after a rebuild releases every buffer (prepared: '{}', {} retired states held)",
                                preparedAfterRelease,
                                retiredAfterRelease));
                        engine.prepareToPlay(kBlock, 44100.0);
                        engine.setPaused(false);
                        engine.recalculateTrackPositions();
                        engine.unloadMix();
                        const auto retiredAfterUnload = waitForRetired();
                        report.check(retiredAfterUnload == 0,
                            std::format("#151: and unloading after a rebuild frees every state ({} retired states held)", retiredAfterUnload));
                        engine.releaseResources();
                    }

                    // Attach points can make a later row start earlier than rows ahead of it, and several rows start
                    // together: here rows 1 and 2 both start at 400 ms and row 3 at 200 ms. Every row starting within
                    // the window's lookahead is prepared, whatever its row and however many start at once.
                    {
                        RampPlayer attached{rampFolder, {{kCueMs, 500}, {kCueMs, kCueMs}, {kCueMs, kCueMs}, {300, kCueMs}}};
                        const auto startsMs = database::calculateMixTrackStarts(attached.loader.getMixTracks());
                        const auto startAt = [&startsMs](size_t row)
                        {
                            return row < startsMs.size() ? startsMs[row].count() : -1;
                        };
                        report.check(startAt(1) == 400 && startAt(2) == 400 && startAt(3) == 200,
                            std::format("#151: the attach fixture starts rows 1 and 2 together and row 3 before them ({} ms, {} ms, {} ms)",
                                startAt(1),
                                startAt(2),
                                startAt(3)));
                        report.check(attached.loaded, "#151: the attach fixture loads into a playback engine");
                        if (attached.loaded)
                        {
                            attached.engine.setPaused(false);
                            report.check(Engine::preparedSources(attached.engine) == "0,1,2,3",
                                std::format("#151: and starting playback prepares all three (prepared: '{}')", Engine::preparedSources(attached.engine)));
                            const auto played = playUntil(attached, attached.mixEnd);
                            report.check(played.clean(), std::format("#151: and the whole mix plays, overlaps included, gapless ({})", played.describe()));
                            attached.engine.setPaused(true);
                            attached.engine.releaseResources();
                        }
                    }

                    // Rows of different lengths: row 0 plays 0-900 ms, rows 1 and 2 are short and end inside it
                    // (100-300 ms, 350-550 ms), row 3 plays 600-1500 ms. From 550 ms on, row 0 is still playing behind
                    // two rows that have ended, so the audio thread must look back past them by the latest end, not by
                    // each row's own end.
                    {
                        RampPlayer nested{rampFolder, {{kCueMs, 200}, {kCueMs, 350}, {kCueMs, 350}, {kCueMs, kCueMs}}, {0, -700, -700, 0}};
                        const auto startsMs = database::calculateMixTrackStarts(nested.loader.getMixTracks());
                        report.check(startsMs.size() == 4 && startsMs[1].count() == 100 && startsMs[2].count() == 350 && startsMs[3].count() == 600 &&
                                         nested.lengths[1] == nested.lengths[2] && nested.lengths[1] * 4 < nested.lengths[0],
                            std::format("#151: the nested fixture starts rows 1, 2 and 3 at 100, 350 and 600 ms, rows 1 and 2 short (row 3 at {} ms)",
                                startsMs.size() == 4 ? startsMs[3].count() : -1));
                        report.check(nested.loaded, "#151: the nested fixture loads into a playback engine");
                        if (nested.loaded)
                        {
                            nested.engine.setPaused(false);
                            const auto played = playUntil(nested, nested.mixEnd);
                            report.check(played.clean(),
                                std::format(
                                    "#151: and the whole mix plays, the long row included while the short ones after it have ended ({})", played.describe()));
                            nested.engine.setPaused(true);
                            nested.engine.releaseResources();
                        }
                    }

                    // A fade: an envelope whose gain changes inside every block, so each block is mixed on the
                    // ramped path, sample by sample, while the blocks above take the constant-gain one (#217). From
                    // 1.0 to 0.1 over the row's 900 ms, the gain moves by about 1% within a block, so a gain held for
                    // the block, or stepped wrongly, is off by far more than the two counts allowed. What the engine
                    // must play is worked out as it does: the gain at the block's first and last sample, in whole
                    // milliseconds, stepped linearly in float across the block. Envelope times count from the start
                    // of the file, where the row starts at its cue point (#229): the row starts the mix, so a sample's
                    // file time is kCueMs plus the mix clock, and the fade spans the row exactly.
                    {
                        const std::vector<EnvelopePoint> fade{
                            {Duration_t{kCueMs}, VOLUME_NORMALIZATION}, {Duration_t{kCueMs + kSegmentMs}, VOLUME_NORMALIZATION / 10}};
                        RampPlayer faded{rampFolder, {{kCueMs, kCueMs + kSegmentMs}}, {}, fade};
                        report.check(faded.loaded, "#217: the faded fixture loads into a playback engine");
                        if (faded.loaded)
                        {
                            faded.engine.setPaused(false);
                            int blocks = 0;
                            int silentBlocks = 0;
                            int wrong = 0;
                            std::string firstWrong;
                            while (Engine::clock(faded.engine) < faded.mixEnd)
                            {
                                pace();
                                const juce::AudioSourceChannelInfo block{&faded.buffer, 0, kBlock};
                                const auto before = Engine::clock(faded.engine);
                                faded.engine.getNextAudioBlock(block);
                                const auto after = Engine::clock(faded.engine);
                                // As renderAndCompare: at the end of the mix the clock stops, so the block began before it.
                                const auto from = after == faded.mixEnd ? before : after - kBlock;
                                bool silent = false;
                                const auto count = static_cast<int>(std::min<juce::int64>(kBlock, faded.mixEnd - from));
                                const auto msAt = [](juce::int64 sample)
                                {
                                    return Duration_t{kCueMs} + Duration_t{static_cast<int64_t>((sample * 1000.0) / 44100.0)};
                                };
                                const float startGain = audio::interpolateVolumeFromEnvelope(fade, msAt(from));
                                const float endGain = audio::interpolateVolumeFromEnvelope(fade, msAt(from + count - 1));
                                const float step = count > 1 ? (endGain - startGain) / static_cast<float>(count - 1) : 0.0f;
                                float gain = startGain;
                                for (int i = 0; i < count; ++i, gain += step)
                                {
                                    const auto clock = from + i;
                                    const auto got = static_cast<int>(std::lround(faded.buffer.getSample(0, i) * 32768.0f));
                                    const auto expected = static_cast<int>(std::lround(expectedAt(faded, clock) * gain));
                                    if (got == 0)
                                    {
                                        silent = true;
                                    }
                                    else if (std::abs(got - expected) > 2)
                                    {
                                        ++wrong;
                                        if (firstWrong.empty())
                                        {
                                            firstWrong = std::format(", clock {}: {} instead of {}", clock, got, expected);
                                        }
                                    }
                                }
                                ++blocks;
                                silentBlocks += silent ? 1 : 0;
                            }
                            // Silence only where a slow machine started playback before the window was filled (#221).
                            report.check(wrong == 0 && blocks > 60 && silentBlocks < 10,
                                std::format("#217: a faded row plays every sample at the envelope's gain ({} blocks, {} silent, {} wrong{})",
                                    blocks,
                                    silentBlocks,
                                    wrong,
                                    firstWrong));
                            faded.engine.setPaused(true);
                            faded.engine.releaseResources();
                        }
                    }

                    // Corners the endpoints miss (#230). The engine used to take the gain at a block's first and last
                    // sample only and ramp between them; the export takes it sample by sample, as the envelope at the
                    // sample's file time in whole milliseconds. Every sample from a millisecond before an envelope's
                    // first point to a millisecond after its last must have the export's gain. Two envelopes:
                    // - a dip of 6 ms down to a tenth and back, where a block is 11.6 ms: its corners all fall inside
                    //   one block, whose endpoints are both at full;
                    // - a fade to a tenth whose corner is at 343 ms, the file time of the last sample of the block that
                    //   starts at clock 10240. That millisecond starts 34 samples before the block ends, so the corner
                    //   is inside the block although it is at the block's end time.
                    const auto playCorners = [&](const std::vector<EnvelopePoint> &envelope, const std::string &what, juce::int64 blockToSee)
                    {
                        RampPlayer cornered{rampFolder, {{kCueMs, kCueMs + kSegmentMs}}, {}, envelope};
                        report.check(cornered.loaded, std::format("#230: the {} fixture loads into a playback engine", what));
                        if (!cornered.loaded)
                        {
                            return;
                        }
                        cornered.engine.setPaused(false);
                        const auto firstMs = envelope.front().time.count() - 1;
                        const auto lastMs = envelope.back().time.count() + 1;
                        int compared = 0;
                        int silent = 0;
                        int wrong = 0;
                        bool blockSeen = false;
                        std::string firstWrong;
                        const auto past = static_cast<juce::int64>((lastMs + 2 - kCueMs) * 44.1);
                        while (Engine::clock(cornered.engine) < past)
                        {
                            pace();
                            const juce::AudioSourceChannelInfo block{&cornered.buffer, 0, kBlock};
                            cornered.engine.getNextAudioBlock(block);
                            const auto from = Engine::clock(cornered.engine) - kBlock;
                            blockSeen = blockSeen || from == blockToSee;
                            for (int i = 0; i < kBlock; ++i)
                            {
                                const auto clock = from + i;
                                const Duration_t fileTime{kCueMs + static_cast<int64_t>((clock * 1000.0) / 44100.0)};
                                if (fileTime.count() < firstMs || fileTime.count() > lastMs)
                                {
                                    continue;
                                }
                                const auto got = static_cast<int>(std::lround(cornered.buffer.getSample(0, i) * 32768.0f));
                                const auto expected =
                                    static_cast<int>(std::lround(expectedAt(cornered, clock) * audio::interpolateVolumeFromEnvelope(envelope, fileTime)));
                                if (got == 0)
                                {
                                    ++silent;
                                }
                                else
                                {
                                    ++compared;
                                    if (std::abs(got - expected) > 2 && ++wrong == 1)
                                    {
                                        firstWrong = std::format(", file time {} ms: {} instead of {}", fileTime.count(), got, expected);
                                    }
                                }
                            }
                        }
                        report.check(wrong == 0 && silent == 0 && blockSeen && compared > 300,
                            std::format("#230: a {} plays as the export has it ({} samples, {} silent, {} wrong, block at {} rendered: {}{})",
                                what,
                                compared,
                                silent,
                                wrong,
                                blockToSee,
                                blockSeen,
                                firstWrong));
                        cornered.engine.setPaused(true);
                        cornered.engine.releaseResources();
                    };
                    playCorners({{Duration_t{kCueMs + 235}, VOLUME_NORMALIZATION},
                                    {Duration_t{kCueMs + 238}, VOLUME_NORMALIZATION / 10},
                                    {Duration_t{kCueMs + 241}, VOLUME_NORMALIZATION}},
                        "dip shorter than a block",
                        10240);
                    playCorners(
                        {{Duration_t{330}, VOLUME_NORMALIZATION}, {Duration_t{343}, VOLUME_NORMALIZATION / 10}, {Duration_t{346}, VOLUME_NORMALIZATION}},
                        "corner at a block's end time",
                        10240);
                    // A step at a block's start time: two points at 343 ms, the file time of the first sample of the
                    // block that starts at clock 10752. At that millisecond the envelope has the first point's half, a
                    // millisecond on it has fallen towards the second's tenth, so both block endpoints are at half.
                    playCorners({{Duration_t{343}, VOLUME_NORMALIZATION / 2},
                                    {Duration_t{343}, VOLUME_NORMALIZATION / 10},
                                    {Duration_t{367}, VOLUME_NORMALIZATION * 9 / 10}},
                        "step at a block's start time",
                        10752);

                    // A gain or envelope edit during playback is handed to the playing mix without rebuilding it,
                    // so it is heard from the next block and leaves no gap (#217). A rebuild publishes another state
                    // and, during playback, waits for its window first; the edit here keeps the state it played. Row 0
                    // gets half its gain and row 1 an envelope holding it at a quarter; every sample after the edit
                    // must be the ramp at that row's new gain, and none may be silent. An edit that changes more than
                    // gains, a cue here, is refused and changes nothing.
                    {
                        RampPlayer edited{rampFolder, sequential};
                        report.check(edited.loaded, "#217: the edited fixture loads into a playback engine");
                        if (edited.loaded)
                        {
                            auto &engine = edited.engine;
                            engine.setPaused(false);
                            std::ignore = playUntil(edited, edited.segment / 2);
                            const auto *played = Engine::currentState(engine);
                            auto &rows = edited.loader.getMixTracks();

                            rows[2].cueEnd = Duration_t{-100};
                            const bool cueTaken = engine.updateRowGains(edited.loader);
                            rows[2].cueEnd = Duration_t{0};

                            std::vector<float> rowGain(rows.size(), 1.0f);
                            rows[0].gainAdjustment = rowGain[0] = 0.5f;
                            rows[1].envelopePoints = {{Duration_t{0}, VOLUME_NORMALIZATION / 4}};
                            rowGain[1] = 0.25f;
                            const bool gainsTaken = engine.updateRowGains(edited.loader);
                            report.check(!cueTaken && gainsTaken && Engine::currentState(engine) == played,
                                std::format("#217: a gain and envelope edit is taken by the playing mix, and a cue edit is not "
                                            "(cue taken: {}, gains taken: {}, same state: {})",
                                    cueTaken,
                                    gainsTaken,
                                    Engine::currentState(engine) == played));

                            int blocks = 0;
                            int silentBlocks = 0;
                            int wrong = 0;
                            std::string firstWrong;
                            while (Engine::clock(engine) < edited.mixEnd)
                            {
                                pace();
                                const juce::AudioSourceChannelInfo block{&edited.buffer, 0, kBlock};
                                const auto before = Engine::clock(engine);
                                engine.getNextAudioBlock(block);
                                const auto after = Engine::clock(engine);
                                const auto from = after == edited.mixEnd ? before : after - kBlock;
                                bool silent = false;
                                for (int i = 0; i < kBlock && from + i < edited.mixEnd; ++i)
                                {
                                    const auto clock = from + i;
                                    float expected = 0.0f;
                                    for (size_t k = 0; k < edited.starts.size(); ++k)
                                    {
                                        if (clock >= edited.starts[k] && clock < edited.starts[k] + edited.lengths[k])
                                        {
                                            expected +=
                                                static_cast<float>(rampValue(static_cast<int>(k) + 1, clock - edited.starts[k] + edited.cue)) * rowGain[k];
                                        }
                                    }
                                    const auto got = static_cast<int>(std::lround(edited.buffer.getSample(0, i) * 32768.0f));
                                    if (got == 0)
                                    {
                                        silent = true;
                                    }
                                    else if (std::abs(got - static_cast<int>(std::lround(expected))) > 2)
                                    {
                                        ++wrong;
                                        if (firstWrong.empty())
                                        {
                                            firstWrong = std::format(", clock {}: {} instead of {}", clock, got, std::lround(expected));
                                        }
                                    }
                                }
                                ++blocks;
                                silentBlocks += silent ? 1 : 0;
                            }
                            report.check(wrong == 0 && silentBlocks == 0 && blocks > 200,
                                std::format("#217: after the edit every sample plays at its row's new gain, with no gap ({} blocks, {} silent, {} wrong{})",
                                    blocks,
                                    silentBlocks,
                                    wrong,
                                    firstWrong));

                            // No callback holds a table now, so each update frees the ones replaced before it.
                            std::ignore = engine.updateRowGains(edited.loader);
                            std::ignore = engine.updateRowGains(edited.loader);
                            report.check(Engine::retiredRowGains(engine) == 1,
                                std::format("#217: replaced gain tables are freed once no callback holds them ({} held)", Engine::retiredRowGains(engine)));
                            engine.setPaused(true);
                            engine.releaseResources();
                        }
                    }

                    // A row whose file could not be opened when the mix was loaded has no source, and gets one only
                    // from a rebuild. With the file back, an edit must not be taken as gains only: the update would
                    // keep the row silent where a reload plays it (#217).
                    {
                        const auto present = rampDir / "ramp3.wav";
                        const auto away = rampDir / "ramp3.wav.away";
                        std::error_code movedAway;
                        std::error_code movedBack;
                        std::filesystem::rename(present, away, movedAway);
                        RampPlayer missing{rampFolder, sequential};
                        std::filesystem::rename(away, present, movedBack);
                        missing.loader.getMixTracks()[0].gainAdjustment = 0.5f;
                        const bool taken = missing.loaded && missing.engine.updateRowGains(missing.loader);
                        report.check(!movedAway && !movedBack && missing.loaded && !taken,
                            std::format("#217: a gain edit is not taken in place while a row's file could not be opened (loaded: {}, taken: {})",
                                missing.loaded,
                                taken));
                        missing.engine.releaseResources();
                    }

                    // Starting playback asks the warm-up threads to stop and does not wait for them (#151, change 3).
                    // Only MP3 readers are warmed, so these rows are MP3s, long enough (25 s) that warming reads
                    // them. The warm-up thread of row 0, the one that plays first, is held once it has claimed its
                    // reader: setPaused(false) returns after the bounded window wait rather than joining it, and the
                    // keeper prepares the other rows of the window but not that one until the thread lets it go.
                    {
                        const auto warmDir = workRoot / "Warm";
                        std::filesystem::create_directories(warmDir, ec);
                        bool mp3sWritten = !ec;
                        for (int k = 1; k <= 3 && mp3sWritten; ++k)
                        {
                            mp3sWritten = writeTwoToneMp3(warmDir / std::format("ramp{}.mp3", k), 44100, 25 * 44100);
                        }
                        const auto warmFolder = mp3sWritten ? db.getFolderDatabase().findOrCreateFolderByPath(warmDir) : FolderId{-1};
                        report.check(warmFolder > 0, "#151: the MP3 fixtures are written and their folder resolves");

                        // A warm-up stopped before its last read leaves the reader not warmed, so a rebuild does not
                        // reuse it as fully indexed (#216). A file shorter than one 10 s step reaches the last read
                        // without a step, so a stop that is already set is a stop between the steps and the tail.
                        {
                            // In a folder of its own: the scenario below loads its rows from warmDir.
                            const auto shortMp3 = workRoot / "Warm216" / "short.mp3";
                            std::filesystem::create_directories(shortMp3.parent_path(), ec);
                            const bool shortWritten = !ec && writeTwoToneMp3(shortMp3, 44100, 5 * 44100);
                            const auto warmedAfter = [&shortMp3](bool stop) -> std::optional<bool>
                            {
                                juce::MP3AudioFormat format;
                                audio::PlaybackTrackSource source{TrackId{1}, 0, nullptr, MixTrack{}};
                                source.reader.reset(format.createReaderFor(new juce::FileInputStream{juce::File{ui::jucePathFromFs(shortMp3)}}, true));
                                if (!source.reader)
                                {
                                    return std::nullopt;
                                }
                                source.warmed.store(false);
                                const std::atomic<bool> stopFlag{stop};
                                source.warmSeekIndex(stopFlag);
                                return source.warmed.load();
                            };
                            const auto stopped = shortWritten ? warmedAfter(true) : std::nullopt;
                            const auto run = shortWritten ? warmedAfter(false) : std::nullopt;
                            report.check(stopped.has_value() && !*stopped && run.has_value() && *run,
                                std::format("#216: a warm-up stopped before its last read leaves the reader not warmed, and one that runs "
                                            "to the end warms it (stopped: {}, run: {})",
                                    stopped ? (*stopped ? "warmed" : "not warmed") : "no reader",
                                    run ? (*run ? "warmed" : "not warmed") : "no reader"));
                        }
                        if (warmFolder > 0)
                        {
                            // Declared before the engine: its warm-up threads run the hook until the state is freed.
                            Gate warming;
                            const auto hold = warming.hook();
                            RampMixLoader loader{warmFolder, {sequential.begin(), sequential.begin() + 3}, {}, "mp3"};
                            audio::MixPlaybackEngine engineMp3;
                            Engine::openMp3WithJuceOnly(engineMp3);
                            engineMp3.prepareToPlay(kBlock, 44100.0);
                            Engine::setInWarm(engineMp3,
                                [&hold](size_t row)
                                {
                                    if (row == 0)
                                    {
                                        hold();
                                    }
                                });
                            const bool loadedMp3 = engineMp3.loadMix(&loader);
                            const bool held = loadedMp3 && waitFor(warming.entered);

                            const auto resumeStarted = std::chrono::steady_clock::now();
                            engineMp3.setPaused(false);
                            const auto resumeMs =
                                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - resumeStarted).count();
                            const auto preparedNow = [&engineMp3](const std::string &rows)
                            {
                                for (int i = 0; i < 100 && Engine::preparedSources(engineMp3) != rows; ++i)
                                {
                                    std::this_thread::sleep_for(std::chrono::milliseconds{10});
                                }
                                return Engine::preparedSources(engineMp3);
                            };
                            const auto whileHeld = preparedNow("1,2");
                            const bool stillHeld = !warming.open.load();
                            warming.open.store(true);
                            const auto afterRelease = preparedNow("0,1,2");

                            // 250 ms is kWindowWaitMs: the window is not ready while row 0 is held, so the wait runs
                            // out. Joining the held thread would take until the gate lets go by itself, ten seconds.
                            report.check(held && resumeMs >= 200 && resumeMs < 2000,
                                std::format("#151: with a warm-up thread holding the first row's file, starting playback returns after the bounded "
                                            "window wait without waiting for the thread (held: {}, {} ms)",
                                    held,
                                    resumeMs));
                            report.check(stillHeld && whileHeld == "1,2",
                                std::format("#151: and the keeper prepares the other rows of the window but not the held one (still held: {}, "
                                            "prepared: '{}')",
                                    stillHeld,
                                    whileHeld));
                            report.check(afterRelease == "0,1,2",
                                std::format("#151: and prepares the first row once the thread lets its file go (prepared: '{}')", afterRelease));
                            engineMp3.setPaused(true);
                            engineMp3.releaseResources();
                        }

                        // An edit right after starting playback, with the old state's warm-up thread still held: the
                        // rebuild retires that state, which is not freed while its thread runs, so neither the
                        // rebuild nor the keeper waits for the thread; the keeper frees it once the thread is done.
                        if (warmFolder > 0)
                        {
                            Gate warming;
                            const auto hold = warming.hook();
                            RampMixLoader loader{warmFolder, {sequential.begin(), sequential.begin() + 3}, {}, "mp3"};
                            audio::MixPlaybackEngine engineMp3;
                            Engine::openMp3WithJuceOnly(engineMp3);
                            engineMp3.prepareToPlay(kBlock, 44100.0);
                            Engine::setInWarm(engineMp3,
                                [&hold](size_t row)
                                {
                                    if (row == 0)
                                    {
                                        hold();
                                    }
                                });
                            const bool held = engineMp3.loadMix(&loader) && waitFor(warming.entered);
                            engineMp3.setPaused(false);

                            const auto rebuildStarted = std::chrono::steady_clock::now();
                            engineMp3.recalculateTrackPositions();
                            const auto rebuildMs =
                                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - rebuildStarted).count();
                            std::string rebuiltPrepared;
                            for (int i = 0; i < 100 && (rebuiltPrepared = Engine::preparedSources(engineMp3)) != "0,1,2"; ++i)
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{10});
                            }
                            const auto retiredWhileHeld = Engine::retiredStates(engineMp3);
                            const bool stillHeld = !warming.open.load();
                            warming.open.store(true);
                            size_t retiredAfter = Engine::retiredStates(engineMp3);
                            for (int i = 0; i < 100 && retiredAfter != 0; ++i)
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{10});
                                retiredAfter = Engine::retiredStates(engineMp3);
                            }

                            // The rebuild waits for the new state's window, at most 250 ms; freeing the old state
                            // would wait for the gate, ten seconds.
                            report.check(held && stillHeld && rebuildMs < 2000,
                                std::format("#151: an edit right after starting playback, with a warm-up thread of the old state still in a read, "
                                            "returns without waiting for it (held: {}, still held: {}, {} ms)",
                                    held,
                                    stillHeld,
                                    rebuildMs));
                            report.check(rebuiltPrepared == "0,1,2" && retiredWhileHeld == 1,
                                std::format("#151: and the keeper prepares the new state's window while the old state is kept (prepared: '{}', "
                                            "{} retired)",
                                    rebuiltPrepared,
                                    retiredWhileHeld));
                            report.check(retiredAfter == 0, std::format("#151: and frees the old state once its thread is done ({} retired)", retiredAfter));
                            engineMp3.setPaused(true);
                            engineMp3.releaseResources();
                        }
                    }

                    // At a device rate the files do not have, each source goes through a resampler that holds input
                    // ahead of its output. A pause and a resume without a seek must not move its input back: the
                    // output then matches playback that was never paused, sample for sample.
                    {
                        const auto renderAt48k = [&](bool pauseHalfway)
                        {
                            RampMixLoader loader{rampFolder, sequential};
                            audio::MixPlaybackEngine engine48k;
                            engine48k.prepareToPlay(kBlock, 48000.0);
                            std::vector<float> out;
                            if (!engine48k.loadMix(&loader))
                            {
                                return out;
                            }
                            engine48k.setPaused(false);
                            juce::AudioBuffer<float> buffer{2, kBlock};
                            const juce::AudioSourceChannelInfo block{&buffer, 0, kBlock};
                            for (int i = 0; i < 70; ++i)
                            {
                                if (pauseHalfway && i == 35)
                                {
                                    engine48k.setPaused(true);
                                    std::this_thread::sleep_for(std::chrono::milliseconds{30});
                                    engine48k.setPaused(false);
                                }
                                pace();
                                engine48k.getNextAudioBlock(block);
                                out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + kBlock);
                            }
                            engine48k.setPaused(true);
                            engine48k.releaseResources();
                            return out;
                        };
                        const auto uninterrupted = renderAt48k(false);
                        const auto paused = renderAt48k(true);
                        size_t differing = 0;
                        size_t silent = 0;
                        for (size_t i = 0; i < std::min(uninterrupted.size(), paused.size()); ++i)
                        {
                            differing += std::abs(uninterrupted[i] - paused[i]) > 1.0e-6f ? 1 : 0;
                            silent += uninterrupted[i] == 0.0f ? 1 : 0;
                        }
                        // A few zeros at the very start are the resampler's own run-in; more means nothing was played.
                        report.check(uninterrupted.size() == 70 * kBlock && paused.size() == uninterrupted.size() && differing == 0 && silent < 16,
                            std::format("#151: resampled from 44.1 to 48 kHz, a pause and a resume play exactly what uninterrupted playback plays "
                                        "({} and {} samples, {} differ, {} silent)",
                                uninterrupted.size(),
                                paused.size(),
                                differing,
                                silent));
                    }

                    // At a device rate below the file's, a block takes more samples from the buffer than it plays:
                    // 4096 at 44.1 kHz take 8919 of a 96 kHz file, more than the keeper reads in one turn. Starting
                    // playback waits until the buffer holds them. Here the keeper's second read is held 25 ms
                    // (well over a single callback, while leaving ample headroom under kWindowWaitMs = 250 ms on
                    // loaded CI runners, #256), and the first block must still play to its end.
                    if (ramp96Folder > 0)
                    {
                        constexpr int kBigBlock = 4096;
                        RampMixLoader loader{ramp96Folder, {{kCueMs, kCueMs + kSegmentMs}}};
                        // Before the engine, so they outlive the keeper's last turn.
                        std::atomic<int> reads{0};
                        std::atomic<int> pendingTurns{0};
                        std::atomic<bool> keeperRead{false};
                        Gate keeperGate;
                        Gate callbackGate;
                        std::atomic<int> laterPendingTurns{0};
                        Gate laterKeeperGate;
                        audio::MixPlaybackEngine engine96k;
                        engine96k.prepareToPlay(kBigBlock, 44100.0);
                        if (!engine96k.loadMix(&loader))
                        {
                            report.check(false, "#151: the 96 kHz ramp loads into a playback engine");
                        }
                        else
                        {
                            Engine::setInRead(engine96k,
                                [&reads]
                                {
                                    if (reads.fetch_add(1) == 1)
                                    {
                                        std::this_thread::sleep_for(std::chrono::milliseconds{25});
                                    }
                                });
                            engine96k.setPaused(false);
                            juce::AudioBuffer<float> buffer{2, kBigBlock};
                            engine96k.getNextAudioBlock(juce::AudioSourceChannelInfo{&buffer, 0, kBigBlock});
                            // The quietest the ramp plays is about 0.12; past the resampler's run-in, anything below
                            // 0.06 is the buffer running dry.
                            int quiet = 0;
                            for (int i = 64; i < kBigBlock; ++i)
                            {
                                quiet += std::abs(buffer.getSample(0, i)) < 0.06f ? 1 : 0;
                            }
                            // A rebuild during playback, published while the keeper is in a turn with it as the
                            // pending state. A 4096-sample block here needs two reads, so the keeper's first turn with
                            // the pending state prepares and reads it without serving the request, and its second is
                            // held once it has taken the state. The clock moves on, the rebuild times out and
                            // publishes, a callback on the published state is held in flight, and then the keeper goes
                            // on: it must move no source the audio thread can now read.
                            const auto holdKeeper = keeperGate.hook();
                            Engine::setInTurn(engine96k,
                                [&]
                                {
                                    if (Engine::hasPending(engine96k) && pendingTurns.fetch_add(1) == 1)
                                    {
                                        holdKeeper();
                                    }
                                });
                            Engine::setInRead(engine96k,
                                [&]
                                {
                                    if (keeperGate.open.load())
                                    {
                                        keeperRead.store(true);
                                    }
                                });
                            auto rebuild = std::async(std::launch::async,
                                [&engine96k]
                                {
                                    engine96k.recalculateTrackPositions();
                                });
                            const bool keeperHeld = waitFor(keeperGate.entered);
                            const bool movedBeforePublish = Engine::hasPending(engine96k);
                            for (int i = 0; i < 2; ++i)
                            {
                                engine96k.getNextAudioBlock(juce::AudioSourceChannelInfo{&buffer, 0, kBigBlock});
                            }
                            const bool published = rebuild.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
                            rebuild.wait();
                            Engine::setInCallback(engine96k, callbackGate.hook());
                            auto callback = std::async(std::launch::async,
                                [&]
                                {
                                    engine96k.getNextAudioBlock(juce::AudioSourceChannelInfo{&buffer, 0, kBigBlock});
                                });
                            const bool inFlight = waitFor(callbackGate.entered);
                            const auto before = Engine::readPositions(engine96k);
                            keeperGate.open.store(true);
                            const bool keeperWentOn = waitFor(keeperRead);
                            const auto after = Engine::readPositions(engine96k);
                            callbackGate.open.store(true);
                            callback.wait();
                            Engine::setInCallback(engine96k, {});
                            Engine::setInTurn(engine96k, {});
                            Engine::setInRead(engine96k, {});

                            // A rebuild during playback that is ready in time, while the old state plays on: the new
                            // state's first block starts where the clock is then, not where its source entered the
                            // window, so it must be buffered from there. The keeper's second turn with the pending
                            // state is held while the old state renders a block (8916 samples of the file), then let
                            // go; the rebuild must finish within the wait, and the new state's first block play to
                            // its end.
                            const auto holdLaterKeeper = laterKeeperGate.hook();
                            Engine::setInTurn(engine96k,
                                [&]
                                {
                                    if (Engine::hasPending(engine96k) && laterPendingTurns.fetch_add(1) == 1)
                                    {
                                        holdLaterKeeper();
                                    }
                                });
                            const auto rebuildStarted = std::chrono::steady_clock::now();
                            auto laterRebuild = std::async(std::launch::async,
                                [&engine96k]
                                {
                                    engine96k.recalculateTrackPositions();
                                });
                            const bool laterHeld = waitFor(laterKeeperGate.entered);
                            engine96k.getNextAudioBlock(juce::AudioSourceChannelInfo{&buffer, 0, kBigBlock});
                            laterKeeperGate.open.store(true);
                            laterRebuild.wait();
                            const auto laterRebuildMs =
                                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - rebuildStarted).count();
                            Engine::setInTurn(engine96k, {});
                            engine96k.getNextAudioBlock(juce::AudioSourceChannelInfo{&buffer, 0, kBigBlock});
                            int laterQuiet = 0;
                            for (int i = 64; i < kBigBlock; ++i)
                            {
                                laterQuiet += std::abs(buffer.getSample(0, i)) < 0.06f ? 1 : 0;
                            }
                            report.check(laterHeld && laterRebuildMs < 200 && laterQuiet == 0,
                                std::format("#151: a rebuild during playback that is ready in time plays its first block to its end from where the "
                                            "clock has moved on to (held: {}, {} ms, {} quiet samples)",
                                    laterHeld,
                                    laterRebuildMs,
                                    laterQuiet));

                            engine96k.setPaused(true);
                            engine96k.releaseResources();
                            report.check(keeperHeld && movedBeforePublish && published && inFlight && keeperWentOn && !before.empty() && before == after,
                                std::format("#151: a rebuilt state published while the keeper holds it as pending has none of its sources moved "
                                            "by the keeper under a callback (held: {}, clock moved first: {}, published: {}, in flight: {}, went on: {}, "
                                            "'{}' -> '{}')",
                                    keeperHeld,
                                    movedBeforePublish,
                                    published,
                                    inFlight,
                                    keeperWentOn,
                                    before,
                                    after));
                            report.check(quiet == 0,
                                std::format(
                                    "#151: resampled from 96 to 44.1 kHz with 4096-sample blocks, the first block plays to its end ({} quiet samples)", quiet));
                        }
                    }

                    // A read that does not return. Releasing the device does not wait for it: the buffers being read
                    // into are released when it returns. Destroying the engine does wait for it, because the reader
                    // belongs to the engine's state, and then finishes.
                    {
                        auto held = std::make_unique<RampPlayer>(rampFolder, sequential);
                        auto &heldEngine = held->engine;
                        if (!held->loaded)
                        {
                            report.check(false, "#151: the ramp mix loads into a second playback engine");
                        }
                        else
                        {
                            heldEngine.setPaused(false);
                            Gate read;
                            Engine::setInRead(heldEngine, read.hook());
                            const bool inRead = waitFor(read.entered);
                            const auto started = std::chrono::steady_clock::now();
                            heldEngine.releaseResources();
                            const auto releaseMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
                            const auto preparedDuringRead = Engine::preparedSources(heldEngine);
                            read.open.store(true);
                            const auto preparedAfterRead = waitForPrepared(*held, "");
                            report.check(inRead && releaseMs < 1000 && preparedAfterRead.empty(),
                                std::format("#151: with the read-ahead thread held in a read, releasing the device returns at once, and the buffers "
                                            "being read into are released when the read returns (held: {}, {} ms, prepared: '{}' during, '{}' after)",
                                    inRead,
                                    releaseMs,
                                    preparedDuringRead,
                                    preparedAfterRead));

                            heldEngine.prepareToPlay(kBlock, 44100.0);
                            Gate shutdownRead;
                            Engine::setInRead(heldEngine, shutdownRead.hook());
                            const bool inSecondRead = waitFor(shutdownRead.entered);
                            auto destroy = std::async(std::launch::async,
                                [&held]
                                {
                                    held.reset();
                                });
                            const bool waited = destroy.wait_for(std::chrono::milliseconds{300}) == std::future_status::timeout;
                            shutdownRead.open.store(true);
                            const bool finished = destroy.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
                            destroy.wait();
                            report.check(inSecondRead && waited && finished,
                                std::format("#151: destroying the engine with the read-ahead thread held in a read waits for the read, whose reader "
                                            "it owns, and then finishes (held: {}, waited: {}, finished: {})",
                                    inSecondRead,
                                    waited,
                                    finished));
                        }
                    }

                    // A block the buffer has nothing for still moves the source on, and the fill then starts where
                    // the mix is.
                    {
                        juce::AudioFormatManager formats;
                        formats.registerBasicFormats();
                        std::unique_ptr<juce::AudioFormatReader> reader{formats.createReaderFor(juce::File{juce::String{pathToString(rampDir / "ramp2.wav")}})};
                        if (!reader)
                        {
                            report.check(false, "#151: the ramp fixture opens for the read-position check");
                        }
                        else
                        {
                            juce::AudioBuffer<float> buffer{2, kBlock};
                            const juce::AudioSourceChannelInfo block{&buffer, 0, kBlock};
                            audio::ReadAheadSource buffered{*reader, kRampSamples};
                            buffered.prepareToPlay(kBlock, 44100.0);
                            buffered.setReadPosition(1000);
                            buffered.getNextAudioBlock(block);
                            const auto afterMiss = buffered.getReadPosition();
                            const auto missSilent = buffer.getMagnitude(0, kBlock) == 0.0f;
                            report.check(afterMiss == 1000 + kBlock && missSilent,
                                std::format(
                                    "#151: a block with nothing buffered is silent and moves the read position on by the block ({} -> {})", 1000, afterMiss));
                            std::ignore = buffered.fill(4096);
                            buffered.getNextAudioBlock(block);
                            const auto got = static_cast<int>(std::lround(buffer.getSample(0, 0) * 32768.0f));
                            const auto gotRight = static_cast<int>(std::lround(buffer.getSample(1, kBlock - 1) * 32768.0f));
                            report.check(got == rampValue(2, 1000 + kBlock) && gotRight == rampValue(2, 1000 + 2 * kBlock - 1),
                                std::format("#151: and the next fill and block play from there, mono into both channels ({} and {}, expected {} and {})",
                                    got,
                                    gotRight,
                                    rampValue(2, 1000 + kBlock),
                                    rampValue(2, 1000 + 2 * kBlock - 1)));
                            buffered.releaseResources();
                        }
                    }

                    // A reader that can be held inside a read, or made to fail without writing anything, over the same
                    // ramp as ramp2.wav.
                    struct TestRampReader final : juce::AudioFormatReader
                    {
                        std::atomic<bool> gated{false};
                        std::atomic<bool> entered{false};
                        std::atomic<bool> open{false};
                        std::atomic<bool> failing{false};
                        std::function<int(juce::int64)> value;

                        explicit TestRampReader(std::function<int(juce::int64)> v)
                            : juce::AudioFormatReader{nullptr, "test ramp"},
                              value{std::move(v)}
                        {
                            sampleRate = 44100.0;
                            bitsPerSample = 32;
                            lengthInSamples = kRampSamples;
                            numChannels = 1;
                            usesFloatingPointData = true;
                        }

                        bool readSamples(
                            int *const *destChannels, int numDestChannels, int startOffsetInDestBuffer, juce::int64 startSampleInFile, int numSamples) override
                        {
                            if (gated.load())
                            {
                                entered.store(true);
                                for (int i = 0; i < 2000 && !open.load(); ++i)
                                {
                                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                                }
                            }
                            if (failing.load())
                            {
                                return false;
                            }
                            for (int channel = 0; channel < numDestChannels; ++channel)
                            {
                                if (destChannels[channel] != nullptr)
                                {
                                    auto *out = reinterpret_cast<float *>(destChannels[channel]) + startOffsetInDestBuffer;
                                    for (int i = 0; i < numSamples; ++i)
                                    {
                                        out[i] = static_cast<float>(value(startSampleInFile + i)) / 32768.0f;
                                    }
                                }
                            }
                            return true;
                        }
                    };
                    const auto ramp2 = [&rampValue](juce::int64 n)
                    {
                        return rampValue(2, n);
                    };
                    const auto firstSample = [](const juce::AudioBuffer<float> &buffer)
                    {
                        return static_cast<int>(std::lround(buffer.getSample(0, 0) * 32768.0f));
                    };

                    // A fill is under way when the audio thread finds nothing for a block. The block is silent and the
                    // read position moves on in the same epoch, so when the fill is published the next block plays
                    // from it, at the right place. (A miss that started a new epoch threw that fill away, and with a
                    // fill slower than a block, every fill after it.)
                    {
                        TestRampReader reader{ramp2};
                        juce::AudioBuffer<float> buffer{2, kBlock};
                        const juce::AudioSourceChannelInfo block{&buffer, 0, kBlock};
                        audio::ReadAheadSource buffered{reader, 8192};
                        buffered.prepareToPlay(kBlock, 44100.0);
                        buffered.setReadPosition(1000);
                        reader.gated.store(true);
                        auto filling = std::async(std::launch::async,
                            [&buffered]
                            {
                                std::ignore = buffered.fill(4096);
                            });
                        const bool inRead = waitFor(reader.entered);
                        buffered.getNextAudioBlock(block);
                        const bool missSilent = buffer.getMagnitude(0, kBlock) == 0.0f;
                        reader.open.store(true);
                        filling.wait();
                        buffered.getNextAudioBlock(block);
                        const auto got = firstSample(buffer);
                        report.check(inRead && missSilent && got == rampValue(2, 1000 + kBlock),
                            std::format("#151: a block missed while a fill is under way is silent, and the next one plays that fill from the "
                                        "right place (in the read: {}, silent: {}, {} instead of {})",
                                inRead,
                                missSilent,
                                got,
                                rampValue(2, 1000 + kBlock)));
                        buffered.releaseResources();
                    }

                    // A read that fails once the ring has gone round: what it leaves is silence, not the audio of the
                    // lap before.
                    {
                        TestRampReader reader{ramp2};
                        juce::AudioBuffer<float> buffer{2, kBlock};
                        const juce::AudioSourceChannelInfo block{&buffer, 0, kBlock};
                        constexpr int kSmallRing = 2048;
                        audio::ReadAheadSource buffered{reader, kSmallRing};
                        buffered.prepareToPlay(kBlock, 44100.0);
                        buffered.setReadPosition(0);
                        bool lapsPlayed = true;
                        for (int lap = 0; lap < 2; ++lap)
                        {
                            std::ignore = buffered.fill(kSmallRing);
                            for (int i = 0; i < kSmallRing / kBlock; ++i)
                            {
                                const auto at = buffered.getReadPosition();
                                buffered.getNextAudioBlock(block);
                                lapsPlayed = lapsPlayed && firstSample(buffer) == rampValue(2, at);
                            }
                        }
                        reader.failing.store(true);
                        std::ignore = buffered.fill(kSmallRing);
                        buffered.getNextAudioBlock(block);
                        const auto afterFailure = buffer.getMagnitude(0, kBlock);
                        report.check(lapsPlayed && afterFailure == 0.0f,
                            std::format("#151: a read that fails after the ring has gone round twice plays silence, not the lap before "
                                        "(laps played: {}, peak after the failure: {})",
                                lapsPlayed,
                                afterFailure));
                        buffered.releaseResources();
                    }
                }
            }

            // --- 8. Column configuration survives a save and a load (#80) ---
            //
            // addNew() named its items after the vector's key alone, so they were saved at the top level of the
            // file while load() looked under the parent section: a configured column layout never came back.
            // A scratch file, so the app's own config is not involved.
            {
                // #112: asString copies by length. It no longer appends a NUL to find the end, which on a full buffer
                // needed an allocation that could fail. By length, a NUL written into the content is kept, and a
                // buffer filled to the last byte of its built-in storage comes back whole.
                {
                    const std::string_view withNulContent{"before\0after", 12};
                    StringWriter withNul;
                    const bool appended = withNul.append(withNulContent);
                    const auto withNulText = withNul.asString();
                    StringWriter full;
                    bool filled = true;
                    for (int i = 0; i < 1024; ++i)
                    {
                        filled = full.append('x') && filled;
                    }
                    const auto fullText = full.asString();
                    // #174: a writer at exactly that size moves and copies whole; the old moves asserted on it.
                    StringWriter moved{std::move(full)};
                    StringWriter copied{moved};
                    StringWriter assigned;
                    assigned = std::move(copied);
                    report.check(moved.asString() == fullText && assigned.asString() == fullText,
                        std::format("#174: a 1024-byte writer survives a move, a copy and a move assignment ({} and {} bytes)",
                            moved.asString().size(),
                            assigned.asString().size()));
                    report.check(appended && withNulText == withNulContent && filled && fullText == std::string(1024, 'x'),
                        std::format("#112: asString returns every written character (NUL kept: {}, full buffer: {} of 1024)",
                            withNulText.size() == withNulContent.size(),
                            fullText.size()));
                }

                // #141: TransitionCalculator scores every pair of a second in A's outro and a second in B's intro.
                // A's contour is 0.9 except 0.6 at 25 s, which is on a phrase boundary; B's is 0.1 except 0.6 at 4 s,
                // also on one. The only pair with equal energy and both on a phrase is (25 s, 4 s), scoring 1.0.
                {
                    using jucyaudio::database::background_tasks::TransitionCalculator;
                    jucyaudio::database::background_tasks::EnergyAnalysisResult energyA{};
                    energyA.energyContour.assign(30, 0.9f);
                    energyA.energyContour[25] = 0.6f;
                    energyA.phraseBoundaries = {Duration_t{25000}};
                    energyA.outroStart = Duration_t{20000};
                    energyA.isValid = true;
                    jucyaudio::database::background_tasks::EnergyAnalysisResult energyB{};
                    energyB.energyContour.assign(20, 0.1f);
                    energyB.energyContour[4] = 0.6f;
                    energyB.phraseBoundaries = {Duration_t{4000}};
                    energyB.introEnd = Duration_t{10000};
                    energyB.isValid = true;
                    const auto transition = TransitionCalculator::calculate(energyA, Duration_t{30000}, energyB, Duration_t{20000}, Duration_t{2000});
                    report.check(transition.isValid && transition.attachToA == Duration_t{25000} && transition.attachFromB == Duration_t{4000} &&
                                     transition.score > 0.99f,
                        std::format("#141: the transition joins the two matching phrase points (A at {} ms, B at {} ms, score {:.2f})",
                            transition.attachToA.count(),
                            transition.attachFromB.count(),
                            transition.score));

                    // #178: an outro marker at the end of A (a track shortened by a rescan keeps its old marker) leaves no
                    // point in A to search. The result is then the fixed fallback with the crossfade the caller gave -
                    // 2 s here: the end of A over the start of B, score 0.5 - not an unscored pair with score -1.
                    auto endedA = energyA;
                    endedA.outroStart = Duration_t{30000};
                    const auto noSearch = TransitionCalculator::calculate(endedA, Duration_t{30000}, energyB, Duration_t{20000}, Duration_t{2000});
                    report.check(noSearch.isValid && noSearch.attachToA == Duration_t{28000} && noSearch.attachFromB == Duration_t{2000} &&
                                     noSearch.crossfadeDuration == Duration_t{2000} && noSearch.score == 0.5f,
                        std::format("#178: with no point in A to search, the transition is the fallback with the caller's crossfade (A at {} ms, B at {} "
                                    "ms, crossfade {} ms, score {:.2f})",
                            noSearch.attachToA.count(),
                            noSearch.attachFromB.count(),
                            noSearch.crossfadeDuration.count(),
                            noSearch.score));

                    // #178: a track B that starts at full energy has an intro of length 0. Its start is then the one
                    // candidate: A is attached where its outro matches B's opening energy (25 s, 0.6 against 0.6, both on
                    // a phrase boundary), not at its outro marker; the score is a real one and the crossfade the short
                    // one a good match gets (3 s), not the long one the unscored placeholders gave.
                    auto loudStartB = energyB;
                    loudStartB.energyContour.assign(20, 0.6f);
                    loudStartB.phraseBoundaries = {Duration_t{0}};
                    loudStartB.introEnd = Duration_t{0};
                    const auto loudStart = TransitionCalculator::calculate(energyA, Duration_t{30000}, loudStartB, Duration_t{20000}, Duration_t{2000});
                    report.check(loudStart.isValid && loudStart.attachToA == Duration_t{25000} && loudStart.attachFromB == Duration_t{0} &&
                                     loudStart.score > 0.99f && loudStart.score <= 1.0f && loudStart.energyDifference < 0.01f &&
                                     loudStart.crossfadeDuration == Duration_t{3000},
                        std::format("#178: a track that starts at full energy is joined at its start, where A's outro matches it (A at {} ms, B at {} "
                                    "ms, score {:.2f}, energy difference {:.2f}, crossfade {} ms)",
                            loudStart.attachToA.count(),
                            loudStart.attachFromB.count(),
                            loudStart.score,
                            loudStart.energyDifference,
                            loudStart.crossfadeDuration.count()));
                }

                // #166: a TOML integer that does not fit an int32_t is refused, not narrowed. The target keeps
                // the value it had, which for a setting is its default.
                {
                    const auto rangeFile = pathToString(selfTestRoot / "int-range.toml");
                    {
                        std::ofstream out{rangeFile, std::ios::trunc};
                        out << "[Range]\nTooLarge = 4294967296\nTooSmall = -2147483649\nFits = -2147483648\n";
                    }
                    config::TomlBackend backend{rangeFile};
                    int32_t tooLarge = 5;
                    int32_t tooSmall = 5;
                    int32_t fits = 5;
                    const bool loadedTooLarge = backend.load("Range/TooLarge", tooLarge);
                    const bool loadedTooSmall = backend.load("Range/TooSmall", tooSmall);
                    const bool loadedFits = backend.load("Range/Fits", fits);
                    report.check(!loadedTooLarge && tooLarge == 5 && !loadedTooSmall && tooSmall == 5 && loadedFits && fits == INT32_MIN,
                        std::format("#166: integers outside int32_t are refused and leave the value alone; the smallest int32_t loads "
                                    "(too large: {}/{}, too small: {}/{}, fits: {}/{})",
                            loadedTooLarge,
                            tooLarge,
                            loadedTooSmall,
                            tooSmall,
                            loadedFits,
                            fits));
                }

                const auto columnsFile = pathToString(selfTestRoot / "columns-roundtrip.toml");
                {
                    // What every config file written before #80 holds: the defaults, at the top level.
                    std::ofstream legacy{columnsFile, std::ios::trunc};
                    legacy << "[LibraryViewColumns.0]\nColumnName = 'Title'\nColumnWidth = 200\n";
                }

                const auto loadColumns = [&columnsFile]
                {
                    std::vector<std::pair<std::string, int>> found;
                    config::RootSettings settings;
                    config::TomlBackend backend{columnsFile};
                    settings.load(backend);
                    for (const auto &column : settings.uiSettings.libraryViewColumns.get())
                    {
                        found.emplace_back(column->columnName.get(), column->columnWidth.get());
                    }
                    return found;
                };
                const auto saveColumns = [&columnsFile](const std::vector<std::pair<std::string, int>> &columns)
                {
                    config::RootSettings settings;
                    config::TomlBackend backend{columnsFile};
                    settings.load(backend);
                    settings.uiSettings.libraryViewColumns.clear();
                    for (const auto &[name, width] : columns)
                    {
                        auto *item = settings.uiSettings.libraryViewColumns.addNew();
                        item->columnName.set(name);
                        item->columnWidth.set(width);
                    }
                    settings.save(backend);
                };
                const auto describe = [](const std::vector<std::pair<std::string, int>> &columns)
                {
                    std::string text;
                    for (const auto &[name, width] : columns)
                    {
                        text += std::format("{}{}:{}", text.empty() ? "" : ", ", name, width);
                    }
                    return text;
                };

                const auto legacyLoaded = loadColumns();
                report.check(legacyLoaded.empty(),
                    std::format("#80: the top-level entries an older version wrote are not read as columns ({} loaded)", legacyLoaded.size()));

                const std::vector<std::pair<std::string, int>> chosen{{"Artist", 210}, {"BPM", 55}, {"Title", 320}};
                saveColumns(chosen);
                const auto reloaded = loadColumns();
                report.check(reloaded == chosen,
                    std::format("#80: a saved column layout loads back, order and widths included ({})", describe(reloaded)));

                {
                    config::TomlBackend file{columnsFile};
                    report.check(file.sectionExists("UI/LibraryViewColumns/0"), "#80: it is stored under the UI section");
                    report.check(!file.sectionExists("LibraryViewColumns"), "#80: and the top-level entries an older version wrote are gone");
                }

                const std::vector<std::pair<std::string, int>> shorter{{"Title", 300}};
                saveColumns(shorter);
                const auto afterShrink = loadColumns();
                report.check(afterShrink == shorter,
                    std::format("#80: a shorter layout leaves no entries of the longer one behind ({})", describe(afterShrink)));
            }

            // --- 8b. Painting a row does not query the node for its tracks (#94) ---
            //
            // While a track played, DataViewComponent::paintRowBackground asked the node for each painted
            // row's tracks through getTrackInfosForOperation, to see whether the row was the playing one.
            // For a track row that copied a TrackInfo; for a folder row in a folder view it loaded every
            // track under the folder from the database - per row, per repaint - and lit the folder up if
            // its first track was the one playing. isPlayingRow asks for the row's track id instead
            // (INavigationNode::getTrackIdForRow, the same lookup rendering the row's cells makes).
            {
                // A folder row first, holding the playing track, then two track rows.
                struct FolderAndTracks final : BaseNode
                {
                    std::vector<TrackInfo> tracks;
                    mutable int bulkLookups{0};

                    FolderAndTracks()
                        : BaseNode{nullptr, "isPlayingRow probe", "track", "tracks"}
                    {
                        TrackInfo playing{};
                        playing.trackId = 501;
                        TrackInfo other{};
                        other.trackId = 502;
                        tracks = {playing, other};
                    }

                    const TrackInfo *getTrackInfoForRow(RowIndex_t row) const override
                    {
                        return row >= 1 && row <= static_cast<RowIndex_t>(tracks.size()) ? &tracks[static_cast<size_t>(row - 1)] : nullptr;
                    }

                    bool getNumberOfRows(int64_t &outCount) const override
                    {
                        outCount = static_cast<int64_t>(tracks.size()) + 1;
                        return true;
                    }

                    // What VirtualFolderNode does for a folder row: every track under it.
                    TrackInfosForOperationResult getTrackInfosForOperation(const std::vector<RowIndex_t> &rows) const override
                    {
                        ++bulkLookups;
                        TrackInfosForOperationResult result;
                        for (const auto row : rows)
                        {
                            if (row == 0)
                            {
                                result.trackInfos.insert(result.trackInfos.end(), tracks.begin(), tracks.end());
                            }
                            else if (const auto *track = getTrackInfoForRow(row))
                            {
                                result.trackInfos.push_back(*track);
                            }
                        }
                        return result;
                    }
                };

                auto *node = new FolderAndTracks{};
                report.check(ui::DataViewComponent::isPlayingRow(*node, 1, 501), "the row of the playing track is the playing row");
                report.check(!ui::DataViewComponent::isPlayingRow(*node, 2, 501), "another track's row is not");
                report.check(!ui::DataViewComponent::isPlayingRow(*node, 0, 501), "nor is a folder row, even when the folder holds the playing track");
                report.check(!ui::DataViewComponent::isPlayingRow(*node, 1, -1), "and with nothing playing no row is");
                // #143: the same node asked where a track is. A node that holds its rows walks them, by track id.
                const auto rowOfSecond = node->getRowForTrackId(502);
                report.check(node->getRowForTrackId(501) == RowIndex_t{1} && rowOfSecond == RowIndex_t{2} && !node->getRowForTrackId(999),
                    std::format("#143: a node that holds its rows finds a track's row and none for a track it does not show (502 is on row {})",
                        rowOfSecond ? std::to_string(*rowOfSecond) : std::string{"none"}));
                report.check(node->bulkLookups == 0, std::format("no row needed the node's bulk track lookup ({} lookups)", node->bulkLookups));
                node->release(REFCOUNT_DEBUG_ARGS);
            }

            // --- 8c. A selection change does not recompute the view's totals (#94) ---
            //
            // The status line recomputed the whole view's aggregate statistics - a query over the entire view -
            // on every click and arrow key. ViewTotals holds them until MainComponent invalidates them (data,
            // filter or node changed) or a different node is shown.
            {
                auto *first = new AlbumsNode{nullptr, "Albums A", "album", "albums"};
                EnsureNodeIsReleased releaseFirst{first};
                auto *second = new AlbumsNode{nullptr, "Albums B", "album", "albums"};
                EnsureNodeIsReleased releaseSecond{second};
                int computed = 0;
                const auto compute = [&computed](const INavigationNode &)
                {
                    ++computed;
                    ui::ViewTotals::Text text;
                    text.message = std::format("totals #{}", computed);
                    text.known = true;
                    return text;
                };
                ui::ViewTotals totals;
                std::ignore = totals.get(*first, compute);
                const auto again = totals.get(*first, compute).message;
                report.check(
                    computed == 1 && again == "totals #1", std::format("#94: asking again for the same view reuses its totals ({} computations)", computed));
                totals.invalidate();
                std::ignore = totals.get(*first, compute);
                report.check(computed == 2, std::format("#94: after an invalidation they are computed again ({} computations)", computed));
                std::ignore = totals.get(*second, compute);
                report.check(computed == 3, std::format("#94: and another view gets its own ({} computations)", computed));

                // A view whose totals could not be read is asked again, not shown without totals until the next
                // invalidation.
                int failed = 0;
                const auto failing = [&failed](const INavigationNode &)
                {
                    ++failed;
                    return ui::ViewTotals::Text{};
                };
                totals.invalidate();
                std::ignore = totals.get(*first, failing);
                std::ignore = totals.get(*first, failing);
                report.check(failed == 2, std::format("#94: a failed read is retried on the next update ({} attempts)", failed));
            }

            // --- 9. Each node opens where it was last left, and a new one at the top (#81) ---
            //
            // DataViewComponent needs a MainComponent, which the self test does not have, so this drives the
            // same NodeScrollPositions calls setCurrentNode makes, in the same order, against a real
            // TableListBox whose row count changes the way it does when the view switches nodes.
            {
                struct Rows : juce::TableListBoxModel
                {
                    int count{0};
                    int getNumRows() override
                    {
                        return count;
                    }
                    void paintRowBackground(juce::Graphics &, int, int, int, bool) override
                    {
                    }
                    void paintCell(juce::Graphics &, int, int, int, int, bool) override
                    {
                    }
                };

                Rows rows;
                juce::TableListBox list{{}, &rows};
                list.getHeader().addColumn("Title", 1, 200);
                list.setRowHeight(20);
                list.setSize(400, 300);
                ui::NodeScrollPositions positions;
                auto *viewport = list.getViewport();
                const auto show = [&](const std::string &leaving, const std::string &arriving, int rowCount)
                {
                    positions.remember(leaving, list);
                    rows.count = rowCount;
                    list.updateContent();
                    positions.restore(arriving, list);
                    return viewport->getViewPositionY();
                };

                rows.count = 2000;
                list.updateContent();
                viewport->setViewPosition(0, 6000);
                report.check(viewport->getViewPositionY() == 6000,
                    std::format("#81: the list scrolls, so the checks below are about something ({} px)", viewport->getViewPositionY()));

                const auto firstVisitB = show("Working Sets/A", "Working Sets/B", 500);
                report.check(firstVisitB == 0, std::format("#81: a working set not shown before opens at the top, not where the last one was ({} px)", firstVisitB));

                viewport->setViewPosition(0, 2000);
                const auto backToA = show("Working Sets/B", "Working Sets/A", 2000);
                report.check(backToA == 6000, std::format("#81: going back to a working set opens it where it was left ({} px, expected 6000)", backToA));

                const auto backToB = show("Working Sets/A", "Working Sets/B", 500);
                report.check(backToB == 2000, std::format("#81: and so does the other one ({} px, expected 2000)", backToB));

                // An export took most of B's tracks while the user was elsewhere.
                const auto shrunkB = show("Working Sets/B", "Working Sets/A", 2000);
                report.check(shrunkB == 6000, std::format("#81: A still opens where it was left ({} px, expected 6000)", shrunkB));
                const auto clampedB = show("Working Sets/A", "Working Sets/B", 20);
                const auto lastPosition = std::max(0, viewport->getViewedComponent()->getHeight() - viewport->getViewHeight());
                report.check(clampedB == lastPosition,
                    std::format("#81: a working set that shrank opens at its last row instead ({} px, expected {})", clampedB, lastPosition));

                report.check(ui::NodeScrollPositions::keyFor(nullptr).empty(), "#81: no node has no key, so nothing is remembered for it");

                // Keys from real parent chains. A node's parent is not retained by it, so each is released on its own.
                auto *workingSets = new database::LibraryNode{nullptr, "Working Sets", "Working Set", "Working Sets"};
                auto *folders = new database::LibraryNode{nullptr, "Folders", "Folder", "Folders"};
                auto *setA = new database::LibraryNode{workingSets, "A", "Working Set", "Working Sets"};
                auto *setARebuilt = new database::LibraryNode{workingSets, "A", "Working Set", "Working Sets"};
                auto *folderA = new database::LibraryNode{folders, "A", "Folder", "Folders"};
                const auto keyA = ui::NodeScrollPositions::keyFor(setA);
                report.check(keyA == "Working Sets/A", std::format("#81: a node's key is its name path, root first ('{}')", keyA));
                report.check(ui::NodeScrollPositions::keyFor(setARebuilt) == keyA,
                    "#81: a node re-created when the tree is rebuilt gets the same key, so its position is still found");
                report.check(ui::NodeScrollPositions::keyFor(folderA) != keyA,
                    std::format("#81: a node with the same name under another parent gets its own key ('{}')", ui::NodeScrollPositions::keyFor(folderA)));
                for (auto *node : std::initializer_list<database::INavigationNode *>{folderA, setARebuilt, setA, folders, workingSets})
                {
                    node->release(REFCOUNT_DEBUG_ARGS);
                }
            }

            // --- 9a. The drag marker follows the pointer across the middle of a row (#121) ---
            //
            // The drop inserts above a row from its upper half and below it from its lower half. Crossing the middle
            // of the same row changed the side the drop would use, but not the marker drawn for it.
            {
                struct Rows : juce::TableListBoxModel
                {
                    int getNumRows() override
                    {
                        return 5;
                    }
                    void paintRowBackground(juce::Graphics &, int, int, int, bool) override
                    {
                    }
                    void paintCell(juce::Graphics &, int, int, int, int, bool) override
                    {
                    }
                };

                Rows rows;
                ui::ScalableTableListBox list{{}, &rows};
                list.getHeader().addColumn("Title", 1, 200);
                list.setRowHeight(20);
                list.setSize(400, 300);
                list.updateContent();
                const auto row = list.getRowPosition(2, true);
                const auto dragTo = [&list](int y)
                {
                    list.itemDragMove(juce::DragAndDropTarget::SourceDetails{juce::var{"MixTrackDrag:0"}, nullptr, juce::Point<int>{50, y}});
                    return list.getDropOverlay().getDropPosition();
                };
                list.itemDragEnter(juce::DragAndDropTarget::SourceDetails{juce::var{"MixTrackDrag:0"}, nullptr, juce::Point<int>{50, row.getY() + 3}});
                const auto upper = dragTo(row.getY() + 3);
                const auto lower = dragTo(row.getBottom() - 3);
                const auto upperAgain = dragTo(row.getY() + 3);
                report.check(upper == row.getY() && lower == row.getBottom() && upperAgain == row.getY(),
                    std::format("#121: the marker moves to the edge the drop will use as the pointer crosses the middle of a row "
                                "({}, {}, {}; row edges {} and {})",
                        upper,
                        lower,
                        upperAgain,
                        row.getY(),
                        row.getBottom()));

                // #161: below the last row there is no row to drop at. The marker goes, and so does the target the
                // drop would have used: a release there moves nothing. The model has no mix, so a drop that did use
                // a target would only log; the target itself is what is checked.
                const auto lastRow = list.getRowPosition(rows.getNumRows() - 1, true);
                const auto overBlank = dragTo(lastRow.getBottom() + 40);
                report.check(lastRow.getBottom() + 40 < list.getHeight() && overBlank == -1 && ui::ScalableTableListBoxTestAccess::dropTargetRow(list) == -1,
                    std::format("#161: over the blank space below the last row there is no marker and no drop target (marker {}, target {})",
                        overBlank,
                        ui::ScalableTableListBoxTestAccess::dropTargetRow(list)));

                // And a release there, straight after a move over a row: JUCE calls itemDropped on mouse-up without
                // another move, so the drop itself must go by where the release is. Row 0 dragged; the reorders asked
                // for are recorded instead of applied.
                std::vector<std::pair<std::vector<int>, int>> reorders;
                ui::ScalableTableListBoxTestAccess::requestReorder(list) = [&reorders](const std::vector<int> &sourceRows, int targetRow)
                {
                    reorders.emplace_back(sourceRows, targetRow);
                };
                const auto dropAt = [&list](int y)
                {
                    list.itemDropped(juce::DragAndDropTarget::SourceDetails{juce::var{"MixTrackDrag:0"}, nullptr, juce::Point<int>{50, y}});
                };
                std::ignore = dragTo(row.getY() + 3);
                dropAt(lastRow.getBottom() + 40);
                const auto afterBlankDrop = reorders.size();
                // A release over the bottom of the column header, with no target from a move before it (the drag
                // came in from outside the table): the header is not a row, and the drop moves nothing.
                list.itemDragEnter(juce::DragAndDropTarget::SourceDetails{juce::var{"MixTrackDrag:0"}, nullptr, juce::Point<int>{50, 0}});
                const auto viewportTop = list.getViewport()->getY();
                dropAt(viewportTop - 2);
                const auto afterHeaderDrop = reorders.size();
                report.check(viewportTop > 2 && afterHeaderDrop == 0,
                    std::format("#161: a release over the bottom of the column header moves nothing (rows start at y={}, {} reorder(s))",
                        viewportTop,
                        afterHeaderDrop));

                // A release on the vertical scrollbar, again with no target from a move: the scrollbar is inside the
                // viewport but over no row. A list long enough to have one.
                {
                    struct ManyRows : juce::TableListBoxModel
                    {
                        int getNumRows() override
                        {
                            return 50;
                        }
                        void paintRowBackground(juce::Graphics &, int, int, int, bool) override
                        {
                        }
                        void paintCell(juce::Graphics &, int, int, int, int, bool) override
                        {
                        }
                    };
                    ManyRows manyRows;
                    ui::ScalableTableListBox longList{{}, &manyRows};
                    longList.getHeader().addColumn("Title", 1, 200);
                    longList.setRowHeight(20);
                    longList.setSize(400, 300);
                    longList.updateContent();
                    int scrollbarReorders = 0;
                    ui::ScalableTableListBoxTestAccess::requestReorder(longList) = [&scrollbarReorders](const std::vector<int> &, int)
                    {
                        ++scrollbarReorders;
                    };
                    auto *longViewport = longList.getViewport();
                    const auto &scrollbar = longViewport->getVerticalScrollBar();
                    const auto onScrollbar = scrollbar.getBounds().getCentre() + longViewport->getPosition();
                    longList.itemDragEnter(juce::DragAndDropTarget::SourceDetails{juce::var{"MixTrackDrag:0"}, nullptr, juce::Point<int>{50, 0}});
                    longList.itemDropped(juce::DragAndDropTarget::SourceDetails{juce::var{"MixTrackDrag:0"}, nullptr, onScrollbar});
                    report.check(scrollbar.isVisible() && longList.getRowContainingPosition(onScrollbar.x, onScrollbar.y) >= 0 && scrollbarReorders == 0,
                        std::format("#161: a release on the vertical scrollbar moves nothing (scrollbar visible={}, at ({}, {}), {} reorder(s))",
                            scrollbar.isVisible(),
                            onScrollbar.x,
                            onScrollbar.y,
                            scrollbarReorders));
                }

                std::ignore = dragTo(row.getY() + 3);
                dropAt(row.getY() + 3);
                // Row 0 dropped above row 2: index 2 with row 0 taken out is 1.
                report.check(afterBlankDrop == 0 && reorders.size() == 1 && reorders[0].first == std::vector<int>{0} && reorders[0].second == 1,
                    std::format("#161: a release over the blank space moves nothing, and a release over a row moves the dragged row there "
                                "({} reorder(s) after the blank drop, {} in all{})",
                        afterBlankDrop,
                        reorders.size(),
                        reorders.empty() ? std::string{} : std::format(", last to {}", reorders.back().second)));
            }

            // --- 9b. A track change asks the GL thread for a new preset and leaves its counter alone (#162) ---
            //
            // The auto-switch counter is read and written by renderOpenGL on the GL thread. onTrackChanged runs on the
            // message thread; resetting the counter there was a data race. The GL thread resets it itself when it
            // applies the queued preset change. No GL context is needed: nothing here renders.
            {
                ui::ProjectMComponent visualizer;
                ui::ProjectMComponentTestAccess::framesSinceLastSwitch(visualizer) = 77;
                visualizer.lockPreset(false);
                visualizer.onTrackChanged();
                const auto counter = ui::ProjectMComponentTestAccess::framesSinceLastSwitch(visualizer);
                const bool queued = ui::ProjectMComponentTestAccess::randomPresetPending(visualizer);
                const bool switchesOnTrackChange = config::theSettings.audioSettings.visualizerSwitchPresetOnTrackChange;
                report.check(!switchesOnTrackChange || (queued && counter == 77),
                    std::format("#162: a track change queues a preset change for the GL thread and does not write its counter "
                                "(queued={}, counter={}, switch on track change={})",
                        queued,
                        counter,
                        switchesOnTrackChange));
                report.check(switchesOnTrackChange, "#162: the setting that makes a track change switch presets is on, so the check above tested something");
            }

            // --- 9c. An auto-switch interval too large for the frame count is capped, not overflowed (#164) ---
            {
                auto &interval = config::theSettings.audioSettings.visualizerPresetAutoSwitchSeconds;
                const auto intervalBefore = interval.get();
                interval.set(100000000);
                int frames = 0;
                {
                    ui::ProjectMComponent visualizer;
                    frames = ui::ProjectMComponentTestAccess::framesPerAutoSwitch(visualizer);
                }
                interval.set(intervalBefore);
                report.check(frames == 30 * 24 * 60 * 60,
                    std::format("#164: an interval of 100000000 s is capped at a day, and the frame count is 30 fps times that ({} frames)", frames));
            }

            // --- 10. A timeline rebuilds itself when its mix's rows change under it (#37) ---
            //
            // Before, it found out only when an edit was refused as stale, so until then it showed rows the
            // loader no longer had. An in-memory removal changes the rows without telling anyone, the way
            // a reload from the data view does.
            {
                audio::MixProjectLoader watchedLoader;
                juce::AudioFormatManager watchedFormats;
                watchedFormats.registerBasicFormats();
                juce::AudioThumbnailCache watchedThumbnails{16};
                ui::TimelineComponent watching{watchedFormats, watchedThumbnails};
                watching.setSize(4000, 600);

                if (!watchedLoader.loadMix(mixId) || !watching.populateFrom(&watchedLoader))
                {
                    report.check(false, "#37: the fixture mix loads into a timeline");
                }
                else
                {
                    const auto shownBefore = watching.getNumChildComponents();
                    report.check(watchedLoader.removeTrackAtOrder(0), "#37: a row can be removed from the loader behind the timeline's back");
                    report.check(watching.getNumChildComponents() == shownBefore,
                        std::format("#37: (nothing has been delivered yet: {} track components)", watching.getNumChildComponents()));

                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                    report.check(watching.getNumChildComponents() + 1 == shownBefore,
                        std::format("#37: once the change is delivered the timeline shows the loader's rows ({} -> {} track components)",
                            shownBefore,
                            watching.getNumChildComponents()));

                    // Released, it stops listening: a later change neither rebuilds it nor reaches it.
                    watching.releaseMixLoader();
                    report.check(watchedLoader.removeTrackAtOrder(0), "#37: and another row can be removed after the timeline let go");
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                    report.check(watching.getNumChildComponents() == 0,
                        std::format("#37: a released timeline stays empty when the loader changes ({} track components)", watching.getNumChildComponents()));
                }

                // That a release unsubscribes, which the check above cannot see: its callback ignores a null
                // loader either way. This one counts deliveries instead of acting on them. A subscription left
                // behind is what would call into a destroyed timeline.
                struct CountingTimeline : ui::TimelineComponent
                {
                    using ui::TimelineComponent::TimelineComponent;
                    int deliveries{0};
                    void changeListenerCallback(juce::ChangeBroadcaster *) override
                    {
                        ++deliveries;
                    }
                };
                audio::MixProjectLoader countedLoader;
                CountingTimeline counting{watchedFormats, watchedThumbnails};
                counting.setSize(4000, 600);
                if (countedLoader.loadMix(mixId) && counting.populateFrom(&countedLoader))
                {
                    countedLoader.removeTrackAtOrder(0);
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                    report.check(counting.deliveries == 1, std::format("#37: a populated timeline is told when its loader changes ({} deliveries)", counting.deliveries));

                    counting.releaseMixLoader();
                    countedLoader.removeTrackAtOrder(0);
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                    report.check(counting.deliveries == 1, std::format("#37: and is not told any more once it has released the loader ({} deliveries)", counting.deliveries));
                }
                else
                {
                    report.check(false, "#37: the fixture mix loads into the counting timeline");
                }
            }

            // --- 11. Choosing a log level changes what is logged, and nothing else (#60) ---
            //
            // The flush threshold used to follow the level, so debug meant an fflush per record, and
            // spdlog::set_level re-enabled the Config logger that startup deliberately keeps at warn.
            {
                const auto levelBefore = spdlog::default_logger()->level();
                setLogLevelFromString("debug");
                const auto flushLevel = spdlog::default_logger()->flush_level();
                const auto configLevel = config::logger ? config::logger->level() : spdlog::level::off;
                setLogLevelFromString(std::string{spdlog::level::to_string_view(levelBefore).data()});

                report.check(flushLevel == spdlog::level::err,
                    std::format("#60: at debug, records are flushed from errors up, not each one ({})", spdlog::level::to_string_view(flushLevel).data()));
                report.check(configLevel == spdlog::level::warn,
                    std::format("#60: and the Config logger stays at warn ({})", spdlog::level::to_string_view(configLevel).data()));
                report.check(spdlog::default_logger()->level() == levelBefore,
                    std::format("#60: (the level is back to {} for the rest of the run)", spdlog::level::to_string_view(levelBefore).data()));
            }

            // --- 11b. A VU meter falls by time, not by the number of timer calls (#145) ---
            {
                using Meter = ui::VUMeterTestAccess;
                // Through update(), as the timer drives it: a reading of 1.0, then silence for half a second, in steps of
                // 50 ms and in steps of a 30th. The bar falls the same either way.
                const auto levelAfter = [](double step, int steps)
                {
                    ui::VUMeterComponent meter;
                    meter.update(1.0f, step);
                    for (int i = 0; i < steps; ++i)
                    {
                        meter.update(0.0f, step);
                    }
                    return Meter::level(meter);
                };
                const auto atTwenty = levelAfter(1.0 / 20.0, 10);
                const auto atThirty = levelAfter(1.0 / 30.0, 15);
                const auto expected = std::pow(0.7f, 10.0f);
                // The peak is held for two seconds of ticks at 30 Hz, the rate the multiplexer runs the meters at.
                ui::VUMeterComponent held;
                held.update(1.0f, 1.0 / 30.0);
                for (int i = 0; i < 57; ++i)
                {
                    held.update(0.0f, 1.0 / 30.0);
                }
                const auto peakAt1900ms = Meter::peak(held);
                for (int i = 0; i < 6; ++i)
                {
                    held.update(0.0f, 1.0 / 30.0);
                }
                const auto peakAt2100ms = Meter::peak(held);
                report.check(std::abs(atTwenty - expected) < 1e-4f && std::abs(atThirty - expected) < 1e-4f && peakAt1900ms == 1.0f && peakAt2100ms < 1.0f,
                    std::format("#145: a VU meter falls by elapsed time and holds its peak two seconds whatever the call rate (level after 0.5 s: {:.4f} "
                                "at 20 Hz, {:.4f} at 30 Hz, expected {:.4f}; peak at 1.9 s {:.3f}, at 2.1 s {:.3f})",
                        atTwenty,
                        atThirty,
                        expected,
                        peakAt1900ms,
                        peakAt2100ms));

                // A tick after a gap: the reading taken on it is shown as read, and a peak first seen on it is held two
                // seconds from then. The gap belongs to what was shown before.
                ui::VUMeterComponent late;
                late.update(0.2f, 1.0 / 30.0);
                late.update(1.0f, 0.25);
                const auto freshLevel = Meter::level(late);
                for (int i = 0; i < 57; ++i)
                {
                    late.update(0.0f, 1.0 / 30.0);
                }
                const auto latePeakAt1900ms = Meter::peak(late);
                report.check(freshLevel == 1.0f && latePeakAt1900ms == 1.0f,
                    std::format("#145: after a late tick the new reading is shown as read and its peak is held the full two seconds (shown {:.3f}, "
                                "peak 1.9 s later {:.3f})",
                        freshLevel,
                        latePeakAt1900ms));

                // A steady 1.0 until its hold runs out, then two seconds of a steady 0.6, or of silence. The lower
                // reading starts a new hold at its own level, not at the falling bar's; silence starts none.
                const auto afterExpiry = [](float reading)
                {
                    ui::VUMeterComponent meter;
                    for (int i = 0; i < 60; ++i)
                    {
                        meter.update(1.0f, 1.0 / 30.0);
                    }
                    for (int i = 0; i < 60; ++i)
                    {
                        meter.update(reading, 1.0 / 30.0);
                    }
                    return std::pair{Meter::peak(meter), Meter::peakHoldTime(meter)};
                };
                const auto [lowerPeak, lowerHold] = afterExpiry(0.6f);
                const auto [silentPeak, silentHold] = afterExpiry(0.0f);
                report.check(lowerPeak == 0.6f && lowerHold > 0.0f && silentPeak == 0.0f && silentHold == 0.0f,
                    std::format("#145: after a peak's hold runs out, a lower steady reading starts a new hold at its own level and silence starts "
                                "none (0.6: peak {:.3f}, hold {:.3f} s; silence: peak {:.3f}, hold {:.3f} s)",
                        lowerPeak,
                        lowerHold,
                        silentPeak,
                        silentHold));
            }

            // --- 11c. Playheads repaint when they move on screen, not at every timer tick (#146) ---
            {
                // Each is set at its timer's rate; a repaint is asked for only when a pixel changes, or the line appears or goes.
                ui::PlayheadOverlay overlay;
                overlay.setSize(1000, 100);
                // Pixel values half way between whole pixels, so that no product lands just below one.
                const std::vector<bool> overlayRepaints{overlay.setPlayheadPosition(1.02, 10.0),
                    overlay.setPlayheadPosition(1.08, 10.0),
                    overlay.setPlayheadPosition(1.15, 10.0),
                    overlay.setPlayheadPosition(1.15, 20.0),
                    overlay.setPlayheadPosition(-1.0, 20.0),
                    overlay.setPlayheadPosition(-1.0, 20.0)};

                ui::MarkerRulerComponent ruler;
                ruler.setSize(1000, ui::MarkerRulerComponent::RULER_HEIGHT);
                ruler.setMixDuration(std::chrono::milliseconds{100000});
                const std::vector<bool> rulerRepaints{ruler.setPlaybackPosition(1020.0),
                    ruler.setPlaybackPosition(1080.0),
                    ruler.setPlaybackPosition(1150.0),
                    ruler.setPlaybackPosition(0.0),
                    ruler.setPlaybackPosition(0.0)};

                // A position far past a duration that is out of date: 12 minutes on a ruler of 3,000 px that still
                // thinks the mix is 1 ms long. The line's pixel would be 2,160,000,000, which no int holds; it is off
                // the ruler, so no line is drawn and nothing is repainted. Paint it, too.
                ui::MarkerRulerComponent staleRuler;
                staleRuler.setSize(3000, ui::MarkerRulerComponent::RULER_HEIGHT);
                staleRuler.setMixDuration(std::chrono::milliseconds{1});
                const bool offRulerRepainted = staleRuler.setPlaybackPosition(12.0 * 60.0 * 1000.0);
                juce::Image staleImage{juce::Image::ARGB, 3000, ui::MarkerRulerComponent::RULER_HEIGHT, true};
                {
                    juce::Graphics staleGraphics{staleImage};
                    staleRuler.paint(staleGraphics);
                }
                report.check(!offRulerRepainted,
                    std::format(
                        "#146: a playback position far past the ruler's duration draws no line and asks for no repaint (repainted: {})", offRulerRepainted));

                // #205: the line follows a new duration without a new position, which only arrives while the mix
                // plays. 2 s into a mix of 4 s is half way across 1,000 px; once the mix is 6 s long, a third.
                ui::MarkerRulerComponent growingRuler;
                growingRuler.setSize(1000, ui::MarkerRulerComponent::RULER_HEIGHT);
                growingRuler.setMixDuration(std::chrono::milliseconds{4000});
                growingRuler.setPlaybackPosition(2000.0);
                const auto lineBefore = ui::MarkerRulerTestAccess::lineX(growingRuler);
                growingRuler.setMixDuration(std::chrono::milliseconds{6000});
                const auto lineAfter = ui::MarkerRulerTestAccess::lineX(growingRuler);
                report.check(lineBefore == 500 && lineAfter == 333,
                    std::format("#205: the ruler's playback line moves with a new mix length, without a new position (at {} px, then {} px)",
                        lineBefore.value_or(-1),
                        lineAfter.value_or(-1)));

                // #205: the ruler keeps its markers while the mix is shortened under them. A marker at 10 h on a mix of
                // 20 h is half way across; once the mix is 10 ms long its pixel would be 3,600,000,000, which no int
                // holds, and with no length at all it used to be 0, where it could still be clicked. Off the mix, it is
                // neither drawn nor found. Painted in each state.
                using Ruler = ui::MarkerRulerTestAccess;
                constexpr std::chrono::milliseconds tenHours{10LL * 3600 * 1000};
                ui::MarkerRulerComponent shrinkingRuler;
                shrinkingRuler.setSize(1000, ui::MarkerRulerComponent::RULER_HEIGHT);
                MixMarker farMarker{};
                farMarker.marker_id = 1;
                farMarker.position = tenHours;
                shrinkingRuler.setMarkers({farMarker});
                juce::Image shrinkingImage{juce::Image::ARGB, 1000, ui::MarkerRulerComponent::RULER_HEIGHT, true};
                const auto paintShrinking = [&]
                {
                    juce::Graphics shrinkingGraphics{shrinkingImage};
                    shrinkingRuler.paint(shrinkingGraphics);
                };
                shrinkingRuler.setMixDuration(2 * tenHours);
                paintShrinking();
                const auto xOnMix = Ruler::markerX(shrinkingRuler, tenHours);
                const bool foundOnMix = Ruler::markerAt(shrinkingRuler, 500);
                shrinkingRuler.setMixDuration(std::chrono::milliseconds{10});
                paintShrinking();
                const auto xShortened = Ruler::markerX(shrinkingRuler, tenHours);
                const bool foundShortened = Ruler::markerAt(shrinkingRuler, 0) || Ruler::markerAt(shrinkingRuler, 1000);
                shrinkingRuler.setMixDuration(std::chrono::milliseconds{0});
                paintShrinking();
                const auto xEmpty = Ruler::markerX(shrinkingRuler, tenHours);
                const bool foundEmpty = Ruler::markerAt(shrinkingRuler, 0);
                report.check(xOnMix == 500 && foundOnMix && !xShortened && !foundShortened && !xEmpty && !foundEmpty,
                    std::format("#205: a marker past the end of a shortened mix is neither drawn nor clicked (20 h: {} px, found {}; 10 ms: {}, "
                                "found {}; empty: {}, found {})",
                        xOnMix.value_or(-1),
                        foundOnMix,
                        xShortened ? std::to_string(*xShortened) + " px" : std::string{"off"},
                        foundShortened,
                        xEmpty ? std::to_string(*xEmpty) + " px" : std::string{"off"},
                        foundEmpty));

                // #220: the ruler's tooltip and labels take a comment as UTF-8 and times as 64-bit counts. Through
                // juce::String::formatted the comment was read as a wide string on Windows, and the counts as ints.
                const auto tooltip = ui::MarkerRulerComponent::formatMarkerTooltip(std::chrono::milliseconds{62345}, "Drop \xc3\xbc here");
                const auto farTime = ui::MarkerRulerComponent::formatMarkerTime(std::chrono::milliseconds{128849018880123LL});
                const auto farTick = ui::MarkerRulerComponent::formatTickLabel(std::chrono::milliseconds{128849018880123LL});
                report.check(tooltip == juce::String::fromUTF8("1:02.345 - Drop \xc3\xbc here") && farTime == "2147483648:00.123" && farTick == "2147483648:00",
                    std::format("#220: a marker's tooltip shows its comment, and times past an int's range format whole (tooltip '{}', "
                                "expected '1:02.345 - Drop \xc3\xbc here'; time {}, expected 2147483648:00.123; tick {}, expected 2147483648:00)",
                        tooltip.toStdString(),
                        farTime.toStdString(),
                        farTick.toStdString()));

                juce::AudioFormatManager formats;
                juce::AudioThumbnailCache thumbnails{1};
                ui::EnhancedPlayerTestAccess::Waveform waveform{formats, thumbnails};
                waveform.setSize(104, 40); // 100 px of waveform inside a 2 px margin
                const std::vector<bool> waveformRepaints{waveform.setPlaybackPosition(0.001),
                    waveform.setPlaybackPosition(0.005),
                    waveform.setPlaybackPosition(0.012),
                    waveform.setPlaybackPosition(1.0),
                    waveform.setPlaybackPosition(1.5),
                    waveform.setPlaybackPosition(0.0)};

                const auto asText = [](const std::vector<bool> &repaints)
                {
                    std::string text;
                    for (const auto repainted : repaints)
                    {
                        text += repainted ? '1' : '0';
                    }
                    return text;
                };
                const auto overlayText = asText(overlayRepaints);
                const auto rulerText = asText(rulerRepaints);
                const auto waveformText = asText(waveformRepaints);
                report.check(overlayText == "101110" && rulerText == "10110" && waveformText == "101101",
                    std::format("#146: the mix playhead, the ruler and the player waveform repaint only when the playhead moves on screen "
                                "(overlay {}, expected 101110; ruler {}, expected 10110; waveform {}, expected 101101)",
                        overlayText,
                        rulerText,
                        waveformText));

                // A playhead step repaints the columns between the old and the new position and the line at each, in
                // either direction, over the full height. 100 px of waveform from x 2: 10% is x 12, 12% is x 14; 99% is x 101,
                // and a position past the end is clamped to x 102.
                using Waveform = ui::EnhancedPlayerTestAccess::Waveform;
                const juce::Rectangle<int> waveformBounds{2, 2, 100, 36};
                const auto forward = Waveform::playbackRepaintArea(waveformBounds, 0.10, 0.12, 40);
                const auto backward = Waveform::playbackRepaintArea(waveformBounds, 0.12, 0.10, 40);
                const auto toEnd = Waveform::playbackRepaintArea(waveformBounds, 0.99, 1.5, 40);
                report.check(forward == juce::Rectangle<int>{11, 0, 5, 40} && backward == forward && toEnd == juce::Rectangle<int>{100, 0, 4, 40},
                    std::format("#146: a player playhead step repaints only the strip between its old and new line (forward {}, backward {}, "
                                "expected 11 0 5 40; to the end {}, expected 100 0 4 40)",
                        forward.toString().toStdString(),
                        backward.toString().toStdString(),
                        toEnd.toString().toStdString()));

                // A VU meter at the 30 Hz tick repaints only when a LED it shows changes: a steady reading lights the
                // same LEDs tick after tick, and a held peak sits on the same LED.
                ui::VUMeterComponent steady;
                steady.setSize(20, 200);
                std::string steadyText;
                for (int i = 0; i < 6; ++i)
                {
                    steadyText += steady.update(0.53f, 1.0 / 30.0) ? '1' : '0';
                }
                steadyText += steady.update(0.81f, 1.0 / 30.0) ? '1' : '0';
                steadyText += steady.update(0.81f, 1.0 / 30.0) ? '1' : '0';
                // Bar style: the bar's pixel height decides.
                ui::VUMeterComponent bar;
                bar.setSize(20, 200);
                bar.setLedStyle(false);
                std::string barText;
                barText += bar.update(0.5f, 1.0 / 30.0) ? '1' : '0';
                barText += bar.update(0.5f, 1.0 / 30.0) ? '1' : '0';
                barText += bar.update(0.0f, 1.0 / 30.0) ? '1' : '0';
                // Two readings within one pixel of bar: 0.501 and 0.504 leave 96.8 and 96.2 px of 194 unlit, which
                // the anti-aliased edge shows.
                ui::VUMeterComponent fineBar;
                fineBar.setSize(20, 200);
                fineBar.setLedStyle(false);
                barText += fineBar.update(0.501f, 1.0 / 30.0) ? '1' : '0';
                barText += fineBar.update(0.504f, 1.0 / 30.0) ? '1' : '0';
                report.check(steadyText == "10000010" && barText == "10111",
                    std::format("#146: a VU meter repaints only when its lit LEDs, its peak LED or its bar change (steady 0.53 then 0.81: {}, "
                                "expected 10000010; bar 0.5, 0.5, silence, then 0.501, 0.504: {}, expected 10111)",
                        steadyText,
                        barText));

                // The strip, painted over the display as it was, gives the same pixels as a whole paint at the new
                // position: forward, backward, onto the end and from the start, with a loaded waveform.
                ui::EnhancedPlayerTestAccess::Waveform loaded{formats, thumbnails};
                loaded.setSize(304, 60);
                ui::EnhancedPlayerTestAccess::loadSignal(loaded);
                const auto paintAt = [&loaded](double position, juce::Image &image, std::optional<juce::Rectangle<int>> clip)
                {
                    loaded.setPlaybackPosition(position);
                    // Cleared before the context is made on the image: cleared after it, the corners were drawn twice here.
                    if (clip)
                    {
                        image.clear(*clip);
                    }
                    juce::Graphics g{image};
                    if (clip)
                    {
                        g.reduceClipRegion(*clip);
                    }
                    loaded.paint(g);
                };
                std::string firstDiffering;
                const auto countDiffering = [&firstDiffering](const juce::Image &a, const juce::Image &b)
                {
                    int differing = 0;
                    firstDiffering.clear();
                    for (int y = 0; y < a.getHeight(); ++y)
                    {
                        for (int x = 0; x < a.getWidth(); ++x)
                        {
                            if (a.getPixelAt(x, y) != b.getPixelAt(x, y))
                            {
                                if (++differing <= 4)
                                {
                                    firstDiffering += std::format(" ({},{} {} vs {})",
                                        x,
                                        y,
                                        a.getPixelAt(x, y).toDisplayString(true).toStdString(),
                                        b.getPixelAt(x, y).toDisplayString(true).toStdString());
                                }
                            }
                        }
                    }
                    return differing;
                };
                std::string stripText;
                bool stripsMatch = true;
                for (const auto [from, to] : {std::pair{0.30, 0.37}, std::pair{0.37, 0.30}, std::pair{0.99, 1.0}, std::pair{0.0, 0.05}})
                {
                    juce::Image whole{juce::Image::ARGB, 304, 60, true};
                    paintAt(to, whole, std::nullopt);
                    juce::Image stepped{juce::Image::ARGB, 304, 60, true};
                    paintAt(from, stepped, std::nullopt);
                    const auto changed = countDiffering(whole, stepped);
                    const auto strip = Waveform::playbackRepaintArea(loaded.getLocalBounds().reduced(2), from, to, loaded.getHeight());
                    paintAt(to, stepped, strip);
                    const auto left = countDiffering(whole, stepped);
                    stripsMatch = stripsMatch && changed > 0 && left == 0;
                    stripText += std::format("{:.2f}->{:.2f}: {} px changed, {} differ{}; ", from, to, changed, left, firstDiffering);
                }
                report.check(stripsMatch,
                    std::format("#146: repainting only the playhead strip of a loaded waveform gives the pixels of a whole paint ({})", stripText));
            }

            // --- 12. The filter box takes the toolbar's free width, and clears with one click (#71) ---
            {
                using Toolbar = ui::DynamicToolbarTestAccess;
                ui::DynamicToolbarComponent toolbar;
                std::vector<std::string> applied;
                toolbar.m_onFilterTextChanged = [&applied](const juce::String &text)
                {
                    applied.push_back(text.toStdString());
                };

                toolbar.setSize(1800, 40);
                const auto wide = Toolbar::filter(toolbar).getWidth();
                toolbar.setSize(2200, 40);
                const auto wider = Toolbar::filter(toolbar).getWidth();
                report.check(wide > Toolbar::minimumWidth() && wider - wide == 400,
                    std::format("#71: the filter box grows with the window, by the width the window gained ({} px, then {} px)", wide, wider));

                toolbar.setSize(500, 40);
                const auto narrow = Toolbar::filter(toolbar).getWidth();
                report.check(narrow == Toolbar::minimumWidth(),
                    std::format("#71: and never gets narrower than {} px ({} px in a 500 px toolbar)", Toolbar::minimumWidth(), narrow));
                report.check(Toolbar::clear(toolbar).getX() >= Toolbar::filter(toolbar).getRight(), "#71: the clear button sits right of the box");

                // #84: shrinking the toolbar hides the action buttons that no longer fit, rather than leaving them at the
                // bounds the wider toolbar gave them, over the always-visible buttons. Widening it shows them again.
                {
                    const auto buttons = Toolbar::actionButtons(toolbar);
                    const auto countVisible = [&buttons]()
                    {
                        return std::ranges::count_if(buttons,
                            [](juce::Component *button)
                            {
                                return button->isVisible();
                            });
                    };
                    toolbar.setSize(1800, 40);
                    const auto visibleWhenWide = countVisible();
                    toolbar.setSize(500, 40);
                    const auto visibleWhenNarrow = countVisible();
                    const auto boundary = Toolbar::alwaysVisibleLeft(toolbar);
                    const bool noneOverlaps = std::ranges::none_of(buttons,
                        [boundary](juce::Component *button)
                        {
                            return button->isVisible() && button->getRight() > boundary;
                        });
                    // A width where some fit and some do not: the ones shown are the first ones, side by side, and
                    // none of them reaches the always-visible buttons.
                    int partialWidth = 0;
                    for (int width = 500; width <= 1800 && partialWidth == 0; width += 10)
                    {
                        toolbar.setSize(width, 40);
                        const auto visible = countVisible();
                        if (visible > 0 && visible < std::ssize(buttons))
                        {
                            partialWidth = width;
                        }
                    }
                    const auto visibleWhenPartial = countVisible();
                    const auto partialBoundary = Toolbar::alwaysVisibleLeft(toolbar);
                    // The first visibleWhenPartial buttons are shown, every later one is hidden.
                    bool shownArePrefix = true;
                    for (size_t i = 0; i < buttons.size(); ++i)
                    {
                        shownArePrefix = shownArePrefix && buttons[i]->isVisible() == (static_cast<std::ptrdiff_t>(i) < visibleWhenPartial);
                    }
                    const bool partialNoneOverlaps = std::ranges::none_of(buttons,
                        [partialBoundary](juce::Component *button)
                        {
                            return button->isVisible() && button->getRight() > partialBoundary;
                        });
                    report.check(partialWidth > 0 && shownArePrefix && partialNoneOverlaps,
                        std::format("#84: where only some fit, the first {} of {} are shown and none overlaps the always-visible ones ({} px)",
                            visibleWhenPartial,
                            buttons.size(),
                            partialWidth));

                    toolbar.setSize(1800, 40);
                    const auto visibleWhenWideAgain = countVisible();
                    report.check(!buttons.empty() && visibleWhenWide == std::ssize(buttons) && visibleWhenNarrow < visibleWhenWide && noneOverlaps &&
                                     visibleWhenWideAgain == visibleWhenWide,
                        std::format("#84: action buttons that do not fit are hidden, none overlaps the always-visible ones, and they come back "
                                    "(visible: {} of {} wide, {} narrow, {} wide again; overlap: {})",
                            visibleWhenWide,
                            buttons.size(),
                            visibleWhenNarrow,
                            visibleWhenWideAgain,
                            !noneOverlaps));
                }

                // #176: at the narrowest the main window can get, the toolbar's fixed controls still sit side by side:
                // the always-visible buttons start right of the help button. Below about 510 px they do not.
                {
                    using jucyaudio::ui::MainComponent;
                    toolbar.setSize(MainComponent::minimumWindowWidth, 40);
                    const auto helpRight = Toolbar::help(toolbar).getRight();
                    const auto fixedLeft = Toolbar::alwaysVisibleLeft(toolbar);
                    report.check(Toolbar::clear(toolbar).getRight() <= Toolbar::help(toolbar).getX() && helpRight <= fixedLeft,
                        std::format("#176: at the main window's minimum width ({} px) the always-visible buttons do not overlap the filter's clear "
                                    "and help buttons (help ends at {}, they start at {})",
                            MainComponent::minimumWindowWidth,
                            helpRight,
                            fixedLeft));

                    // The window gets that minimum as its resize limit. Asked of the constrainer, so that it does not
                    // depend on the display the test happens to run on.
                    juce::DocumentWindow limited{"selftest-176", juce::Colours::black, 0, false};
                    limited.setResizable(true, true);
                    MainComponent::applyMinimumWindowSize(limited);
                    const auto *constrainer = limited.getConstrainer();
                    const int limitWidth = constrainer != nullptr ? constrainer->getMinimumWidth() : -1;
                    const int limitHeight = constrainer != nullptr ? constrainer->getMinimumHeight() : -1;
                    report.check(limitWidth == MainComponent::minimumWindowWidth && limitHeight == MainComponent::minimumWindowHeight,
                        std::format("#176: the main window's resize limit is its minimum size ({} x {})", limitWidth, limitHeight));

                    // #180: a state saved below the minimum is grown inside the display it was saved on. Two displays
                    // side by side, picked as Displays::getDisplayForRect does, by the largest overlap.
                    const juce::Rectangle<int> left{0, 0, 1920, 1040};
                    const juce::Rectangle<int> right{1920, 0, 1920, 1040};
                    const auto userAreaFor = [&](juce::Rectangle<int> r)
                    {
                        return left.getIntersection(r).getWidth() * left.getIntersection(r).getHeight() >=
                                       right.getIntersection(r).getWidth() * right.getIntersection(r).getHeight()
                                   ? left
                                   : right;
                    };
                    const auto expectFitted =
                        [&](const juce::String &saved, const juce::String &expected, const std::string &what, juce::BorderSize<int> frame = {})
                    {
                        const auto got = MainComponent::fitWindowStateToMinimum(saved, frame, userAreaFor);
                        report.check(got == expected,
                            std::format("#180: {}: '{}' is restored as '{}' (got '{}')", what, saved.toStdString(), expected.toStdString(), got.toStdString()));
                    };
                    // 320 px flush with the right edge of the left display: grown to 800 x 500 and moved left, not
                    // onto the right display, which the grown rectangle overlaps more (480 px against 320).
                    expectFitted("1600 100 320 300", "1120 100 800 500", "a narrow window at a shared display edge stays on its display");
                    expectFitted("fs 1600 100 320 300", "fs 1120 100 800 500", "a maximised one gets the same size back when restored");
                    expectFitted("100 900 900 300", "100 540 900 500", "a short window at the bottom edge");
                    expectFitted("2000 50 1000 700", "2000 50 1000 700", "a state at the minimum or above is unchanged");
                    expectFitted("fs abc", "fs abc", "a malformed state is left to restoreWindowStateFromString");
                    expectFitted("fs 0 0 300 0",
                        "fs 0 0 300 0",
                        "an empty rectangle is left to restoreWindowStateFromString before the frame is added",
                        juce::BorderSize<int>{31, 8, 8, 8});
                    expectFitted("fs 0 0 2147483647 0", "", "an empty one no display could hold is no usable state either", juce::BorderSize<int>{31, 8, 8, 8});
                    // #242: and is no usable state at all, so that JUCE does not add its frame to it either.
                    expectFitted("0 0 2147483647 10", "", "a rectangle no display could hold is no usable state", juce::BorderSize<int>{31, 8, 8, 8});
                    // #243: nor is one whose coordinates an int cannot hold, refused before anything converts them.
                    expectFitted("0 0 2147483648 10", "", "a width beyond the range of an int is no usable state");
                    expectFitted("fs +99999999999999999999 0 900 600", "", "a signed x beyond any integer is no usable state");
                    expectFitted("-1000001 0 900 600", "", "an x just beyond any display is no usable state");
                    expectFitted("-1000000 0 900 600", "-1000000 0 900 600", "an x at the limit is still a state");
                    // A plus sign not followed by a digit makes the token no number for atoi, which reads it as 0.
                    expectFitted("+-1000001 0 900 600", "+-1000001 0 900 600", "a malformed signed x is read as JUCE reads it");
                    // Moved, not shrunk: a window wider than its display keeps its width and its x, and only grows.
                    expectFitted("100 100 2200 300", "100 100 2200 500", "a window spanning both displays keeps its width");
                    // The minimum includes the native frame, as the resize limit applies it, and the frame stays on the
                    // display too: 31 px of title bar and 8 px of border.
                    const juce::BorderSize<int> nativeFrame{31, 8, 8, 8};
                    expectFitted("100 100 784 461", "100 100 784 461", "a state at the minimum with its frame is unchanged", nativeFrame);
                    expectFitted("1600 100 320 300", "1128 100 784 461", "a narrow state is grown and moved with its frame", nativeFrame);

                    // The same through a real window with a native title bar, as the main window is restored: on the
                    // desktop and hidden, then shown. Its outer bounds have to be at least the minimum and on the
                    // display, for the state as saved and, on Windows, maximised once it is restored. On macOS a state
                    // saved maximised restores into native full screen, which animates into a Space of its own
                    // asynchronously, so there only the windowed state is restored. AppKit itself grows a restored window
                    // to its minimum and keeps it on the display, so on macOS this checks the outcome; it passes there
                    // without fitWindowStateToMinimum too. And only on a display that can hold the minimum with its
                    // frame, so that a small one is not reported as a defect.
#if JUCE_WINDOWS
                    constexpr std::array restoreMaximised{false, true};
#else
                    constexpr std::array restoreMaximised{false};
#endif
                    const auto *display = juce::Desktop::getInstance().getDisplays().getPrimaryDisplay();
                    juce::DocumentWindow native{"selftest-180", juce::Colours::black, juce::DocumentWindow::allButtons};
                    native.setUsingNativeTitleBar(true);
                    native.setResizable(true, true);
                    MainComponent::applyMinimumWindowSize(native);
                    juce::BorderSize<int> frame;
                    if (auto *peer = native.getPeer())
                    {
                        if (const auto frameSize = peer->getFrameSizeIfPresent())
                        {
                            frame = *frameSize;
                        }
                    }
                    const auto area = display != nullptr ? display->userBounds.toNearestInt() : juce::Rectangle<int>{};
                    if (area.getWidth() < MainComponent::minimumWindowWidth + 320 || area.getHeight() < MainComponent::minimumWindowHeight + 100)
                    {
                        report.note(std::format("#180: the primary display's work area ({}) is too small for the real-window restore check, "
                                                "which was not run",
                            area.toString().toStdString()));
                    }
                    else
                    {
                        for (const bool maximised : restoreMaximised)
                        {
                            // 320 x 300 inside the frame, flush with the display's right edge, as a version without a
                            // minimum could save it.
                            const juce::Rectangle<int> saved{area.getRight() - 320 - frame.getRight(), area.getY() + 100, 320, 300};
                            const auto state = juce::String{maximised ? "fs " : ""} + saved.toString();
                            const bool restored = MainComponent::restoreWindowState(native, state);
                            native.setVisible(true);
                            const bool wasMaximised = native.isFullScreen();
                            if (maximised)
                            {
                                native.setFullScreen(false);
                            }
                            const auto outer = frame.addedTo(native.getBounds());
                            report.check(restored && wasMaximised == maximised && !native.isFullScreen() &&
                                             outer.getWidth() >= MainComponent::minimumWindowWidth && outer.getHeight() >= MainComponent::minimumWindowHeight &&
                                             area.contains(outer),
                                std::format("#180: a real window restored from '{}'{} is at least the minimum and on its display "
                                            "(maximised after restore: {}, window with frame {}, display area {}, frame {} {} {} {})",
                                    state.toStdString(),
                                    maximised ? " and then un-maximised" : "",
                                    wasMaximised,
                                    outer.toString().toStdString(),
                                    area.toString().toStdString(),
                                    frame.getTop(),
                                    frame.getLeft(),
                                    frame.getBottom(),
                                    frame.getRight()));
                            native.setVisible(false);
                        }
                    }
                    // #242: a state no display could hold is refused, so the main window is centred instead, and
                    // JUCE never adds its frame to it.
                    report.check(!MainComponent::restoreWindowState(native, "0 0 2147483647 10"),
                        "#242: restoring the main window from a rectangle no display could hold is refused");
                }

                // #73: the splash decodes its logo from the embedded JPEG and takes the logo's size, 1024 x 800 as before
                // it was a PNG. A logo that does not decode leaves the base class's 400 x 300.
                {
                    const jucyaudio::ui::JucyAudioSplashScreen splash;
                    report.check(splash.getWidth() == 1024 && splash.getHeight() == 800,
                        std::format("#73: the splash screen's logo decodes and sets its size to 1024 x 800 ({} x {})", splash.getWidth(), splash.getHeight()));
                }

                // #150: a reorder drag step repaints what its feedback covers, before and after the move, not the whole
                // timeline. The area has to hold everything paint draws for it: the lifted original, the floating
                // rectangle, the target track and the insertion line across the timeline's width above it.
                {
                    using jucyaudio::ui::TimelineComponent;
                    const juce::Rectangle<int> original{10, 40, 200, 60};
                    const juce::Rectangle<int> floating{60, 140, 200, 60};
                    const juce::Rectangle<int> target{300, 240, 150, 60};
                    const auto area = TimelineComponent::reorderFeedbackArea(original, floating, target, 2000);
                    const auto band = TimelineComponent::insertionLineBounds(target, 2000);
                    const bool coversAll =
                        area.containsRectangle(original) && area.containsRectangle(floating) && area.containsRectangle(target) && area.containsRectangle(band);
                    const bool notEverything = !area.containsPoint({1500, 400}) && !area.containsPoint({1000, 100});
                    const auto withoutTarget = TimelineComponent::reorderFeedbackArea(original, floating, std::nullopt, 2000);
                    report.check(coversAll && notEverything && band == juce::Rectangle<int>{0, 238, 2000, 4} && !withoutTarget.intersectsRectangle(band),
                        std::format("#150: a reorder drag repaints the original, the floating rectangle, the target and its insertion line, and "
                                    "not the rest of the timeline (covers all {}, leaves the rest {}, band {} {} {} {})",
                            coversAll,
                            notEverything,
                            band.getX(),
                            band.getY(),
                            band.getWidth(),
                            band.getHeight()));

                    // The cue drag's dashed line at x = 100.7 is drawn antialiased across pixels 100 and 101.
                    const auto strip = TimelineComponent::cuePreviewStrip(std::chrono::milliseconds{1007}, 100.0, 300);
                    const bool stripCovers = strip.contains(juce::Rectangle<int>{100, 0, 2, 300});
                    const bool noTimeNoStrip = TimelineComponent::cuePreviewStrip(std::nullopt, 100.0, 300).isEmpty();
                    const bool hugeNoStrip = TimelineComponent::cuePreviewStrip(std::chrono::hours{100000}, 1.0e6, 300).isEmpty();
                    report.check(stripCovers && strip.getWidth() <= 8 && noTimeNoStrip && hugeNoStrip,
                        std::format("#150: a cue drag repaints a narrow strip around its preview line (x {} w {} h {}; none without a time {}, "
                                    "none for an x past an int {})",
                            strip.getX(),
                            strip.getWidth(),
                            strip.getHeight(),
                            noTimeNoStrip,
                            hugeNoStrip));
                }

                // #150: a narrow repaint through a grid label and not its line draws the label again. At the default
                // 2.5 px/s the 30 s line is at x 75 and its label at 79 to 179; the strip 95 to 115 crosses the text only.
                // Painted once whole, then the strip cleared and painted alone: the strip must come out as it did.
                {
                    juce::AudioFormatManager stripFormats;
                    juce::AudioThumbnailCache stripThumbnails{1};
                    jucyaudio::ui::TimelineComponent stripTimeline{stripFormats, stripThumbnails};
                    stripTimeline.setSize(1000, 200);
                    juce::Component &stripPainter = stripTimeline; // paint() is private in TimelineComponent, public in Component
                    const juce::Rectangle<int> strip{95, 0, 20, 200};
                    juce::Image whole{juce::Image::ARGB, 1000, 200, true};
                    {
                        juce::Graphics g{whole};
                        stripPainter.paint(g);
                    }
                    // Cleared to transparent, as the whole paint started: the timeline's background is not opaque.
                    juce::Image repainted = whole.createCopy();
                    repainted.clear(strip);
                    {
                        juce::Graphics g{repainted};
                        g.reduceClipRegion(strip);
                        stripPainter.paint(g);
                    }
                    int differing = 0;
                    int textPixels = 0;
                    const auto background = whole.getPixelAt(140, 150); // between the grid lines at 75 and 150
                    for (int y = strip.getY(); y < strip.getBottom(); ++y)
                    {
                        for (int x = strip.getX(); x < strip.getRight(); ++x)
                        {
                            differing += whole.getPixelAt(x, y) != repainted.getPixelAt(x, y) ? 1 : 0;
                            textPixels += (y < 30 && whole.getPixelAt(x, y) != background) ? 1 : 0;
                        }
                    }
                    report.check(differing == 0 && textPixels > 0,
                        std::format("#150: a repaint of a strip through a grid label and not its line draws the label again ({} of the strip's "
                                    "pixels differ from a whole paint; {} label pixels in the strip)",
                            differing,
                            textPixels));
                }

                Toolbar::filter(toolbar).setText("bpm:>120", false);
                Toolbar::clear(toolbar).triggerClick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                report.check(Toolbar::filter(toolbar).isEmpty(), "#71: the clear button empties the filter box");
                report.check(applied == std::vector<std::string>{""},
                    std::format("#71: and applies the empty filter once, as Return would ({} call(s))", applied.size()));

                // The text deleted by hand before the click: the click still drops the undo history, so Undo cannot
                // bring back a filter the view no longer applies.
                auto &filterBox = Toolbar::filter(toolbar);
                filterBox.setText("bpm:>120", false);
                filterBox.selectAll();
                filterBox.insertTextAtCaret({});
                const bool deletedByHand = filterBox.isEmpty();
                Toolbar::clear(toolbar).triggerClick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                std::ignore = filterBox.undo();
                const auto afterUndo = filterBox.getText().toStdString();
                report.check(deletedByHand && afterUndo.empty(),
                    std::format("#71: after the text was deleted by hand, the clear button still leaves nothing to undo (deleted: {}, after "
                                "Undo '{}')",
                        deletedByHand,
                        afterUndo));

                // #204: Show Track in Library clears the box with setFilterText(..., sendNotification) and looks for the
                // track at once. The filter has to be applied by then, not only the box emptied.
                applied.clear();
                toolbar.setFilterText("year:1991", juce::sendNotification);
                toolbar.setFilterText({}, juce::sendNotification);
                const auto appliedWhenNotifying = applied;
                toolbar.setFilterText("year:1991", juce::dontSendNotification);
                const auto textShown = Toolbar::filter(toolbar).getText().toStdString();
                report.check(appliedWhenNotifying == std::vector<std::string>{"year:1991", ""} && applied == appliedWhenNotifying && textShown == "year:1991",
                    std::format("#204: setting the filter text with a notification applies it at once, without one only shows it ({} applied with, "
                                "{} without, box '{}')",
                        appliedWhenNotifying.size(),
                        applied.size() - appliedWhenNotifying.size(),
                        textShown));
            }

            // --- 13. The scan dialog can back the database up first, and a failed backup stops the scan (#69) ---
            {
                using Roots = ui::LibraryRootsTestAccess;
                ui::LibraryRootsComponent roots;
                roots.setSize(900, 500);

                report.check(!Roots::backupFirst(roots).getToggleState(), "#69: the backup checkbox starts unticked");
                report.check(Roots::backupFirst(roots).getHeight() >= 20,
                    std::format("#69: and has room for readable text ({} px high)", Roots::backupFirst(roots).getHeight()));
                Roots::removeMissing(roots).triggerClick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                report.check(Roots::removeMissing(roots).getToggleState() && Roots::backupFirst(roots).getToggleState(),
                    "#69: ticking Remove Missing Files ticks it too, since that scan deletes rows");

                report.check(Roots::backupSource(roots) == theTrackLibrary.getDatabaseFilePath() && !Roots::backupSource(roots).empty(),
                    std::format("#69: it backs up the library's own database ({})", pathToString(Roots::backupSource(roots))));
                report.check(Roots::backUp(roots), "#69: and that backup succeeds");

                // A backup that fails must stop the scan from starting. Remove Missing is unticked first, so that if
                // the scan did start anyway it would at least not delete anything.
                const auto windowNamed = [](const juce::String &name)
                {
                    for (int i = 0; i < juce::TopLevelWindow::getNumTopLevelWindows(); ++i)
                    {
                        if (auto *window = juce::TopLevelWindow::getTopLevelWindow(i); window != nullptr && window->getName() == name)
                        {
                            return window;
                        }
                    }
                    return static_cast<juce::TopLevelWindow *>(nullptr);
                };
                Roots::removeMissing(roots).setToggleState(false, juce::dontSendNotification);
                Roots::backupSource(roots) = selfTestRoot / "no-such-database.db";
                Roots::table(roots).updateContent();
                const bool haveRoot = Roots::table(roots).getNumRows() > 0;
                report.check(haveRoot, std::format("#69: the dialog lists a library root to scan ({})", Roots::table(roots).getNumRows()));
                if (haveRoot)
                {
                    // The refusal is captured rather than shown: an alert provoked on purpose here would be left on the
                    // screen of whoever runs the self test.
                    std::vector<std::string> refusals;
                    Roots::reportScanNotStarted(roots) = [&refusals](const juce::String &message)
                    {
                        refusals.push_back(message.toStdString());
                    };
                    Roots::table(roots).selectRow(0);
                    Roots::scan(roots);
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(100);
                    report.check(refusals.size() == 1 && refusals.front().find("so the scan was not started") != std::string::npos,
                        std::format("#69: a failed backup says the scan was not started ({} message(s))", refusals.size()));
                    report.check(windowNamed("Scanning Library") == nullptr, "#69: and no scan was started");
                }
            }

            // --- #236: the Remove Track dialog does what its buttons say ---
            //
            // A mix made from a working set, with removal set to ask. While deleteSelectedTrack waits in the real
            // dialog's modal loop, a ModalBoxAnswerer clicks one of its buttons; afterwards the working set still
            // holds the removed track, or not.
            {
                std::vector<TrackInfo> setTracks;
                for (const auto &entry : tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId))
                {
                    setTracks.push_back(entry.second);
                }
                WorkingSetInfo sourceSet{};
                MixId askMixId{0};
                if (setTracks.size() >= 3 && theTrackLibrary.getWorkingSetManager().createWorkingSetFromTrackInfos(setTracks, "SelfTest #236 set", sourceSet) &&
                    sourceSet.id > 0)
                {
                    std::vector<MixTrack> rows;
                    for (const auto &info : setTracks)
                    {
                        MixTrack row{};
                        row.trackId = info.trackId;
                        row.orderInMix = static_cast<int>(rows.size());
                        row.cueEnd = Duration_t{kFixtureDurationMs};
                        rows.push_back(row);
                    }
                    MixInfo askMix{};
                    askMix.name = "SelfTest #236 mix";
                    askMix.source_ws_id = sourceSet.id;
                    if (theTrackLibrary.getMixManager().createOrUpdateMix(askMix, rows))
                    {
                        askMixId = askMix.mixId;
                    }
                }
                SqliteDatabase direct;
                const bool ready = askMixId > 0 && direct.open(pathToString(theTrackLibrary.getDatabaseFilePath()));
                report.check(ready, "#236: a mix made from a working set was set up");
                if (ready)
                {
                    auto &mixSettings = config::theSettings.mixEditingSettings;
                    const auto removeFromSetBefore = mixSettings.removeFromWorkingSetOnDelete.get();
                    const auto optionBefore = mixSettings.removeTrackOption.get();
                    mixSettings.removeFromWorkingSetOnDelete.set(true);
                    mixSettings.removeTrackOption.set(config::EnumConfigValue<config::RemoveTrackOption>{config::RemoveTrackOption::AskUser});

                    const auto inSet = [&direct, setId = sourceSet.id](TrackId trackId)
                    {
                        SqliteStatement stmt{direct, "SELECT COUNT(*) FROM WorkingSetTracks WHERE ws_id = ? AND track_id = ?;"};
                        stmt.addParam(setId);
                        stmt.addParam(trackId);
                        return stmt.getNextResult() && stmt.getInt64(0) > 0;
                    };

                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(askMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    ui::PlaybackController controller;
                    ui::MixEditorComponent editor;
                    editor.setSize(1200, 600);
                    editor.setPlaybackController(&controller);
                    ui::MixEditorTestAccess::loadMixNow(editor, node);
                    auto &timeline = ui::MixEditorTestAccess::timeline(editor);

                    struct Removal
                    {
                        bool found{false};
                        bool seen{false};
                        bool removed{false};
                        bool clicked{false};
                        TrackId trackId{0};

                        std::string describe() const
                        {
                            return std::format("track found {}, dialog seen {}, clicked {}, removed {}", found, seen, clicked, removed);
                        }
                    };
                    // Removes the first track of the mix, answering the dialog with the named button.
                    const auto removeFirstWith = [&](const juce::String &button)
                    {
                        Removal result;
                        ui::MixTrackComponent *first = nullptr;
                        for (int i = 0; first == nullptr && i < timeline.getNumChildComponents(); ++i)
                        {
                            auto *component = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(i));
                            if (component != nullptr && component->getOrderInMix() == 0)
                            {
                                first = component;
                            }
                        }
                        result.found = first != nullptr;
                        if (first == nullptr)
                        {
                            return result;
                        }
                        result.trackId = first->getTrackId();

                        ModalBoxAnswerer click{"Remove Track",
                            [&button](juce::AlertWindow &alert)
                            {
                                auto *target = alert.getButton(button);
                                if (target != nullptr)
                                {
                                    target->triggerClick();
                                }
                                return target != nullptr;
                            }};
                        timeline.setSelectedTrack(first);
                        result.removed = timeline.deleteSelectedTrack();
                        result.seen = click.seen;
                        result.clicked = click.acted && !click.closedByFallback;
                        return result;
                    };

                    const auto mixOnly = removeFirstWith("Remove from Mix Only");
                    report.check(mixOnly.clicked && mixOnly.removed && inSet(mixOnly.trackId),
                        std::format("#236: \"Remove from Mix Only\" removes the track from the mix and keeps it in the working set "
                                    "({}, still in the set {})",
                            mixOnly.describe(),
                            inSet(mixOnly.trackId)));
                    const auto both = removeFirstWith("Remove from Both");
                    report.check(both.clicked && both.removed && !inSet(both.trackId),
                        std::format(
                            "#236: \"Remove from Both\" removes it from the working set too ({}, still in the set {})", both.describe(), inSet(both.trackId)));

                    // #237: the working set refuses the deletion. The mix is saved first, so the track leaves the mix,
                    // stays in the set, and the user is told; the preset choice shows no Remove Track dialog.
                    mixSettings.removeTrackOption.set(config::EnumConfigValue<config::RemoveTrackOption>{config::RemoveTrackOption::RemoveFromBoth});
                    const bool armed = direct.execute(std::format("CREATE TRIGGER selftest_refuse_ws_removal BEFORE DELETE ON WorkingSetTracks "
                                                                  "WHEN OLD.ws_id = {} BEGIN SELECT RAISE(ABORT, 'selftest refuses the removal'); END;",
                        sourceSet.id));
                    const auto rowsBefore = node->getMixProjectLoader().getMixTracks().size();
                    ModalBoxAnswerer warning{"Working Set Update Failed",
                        [](juce::AlertWindow &alert)
                        {
                            alert.exitModalState(0);
                            return true;
                        }};
                    const auto refused = removeFirstWith("");
                    for (int i = 0; i < 100 && !warning.acted; ++i)
                    {
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(20);
                    }
                    const auto rowsAfter = node->getMixProjectLoader().getMixTracks().size();
                    report.check(armed && refused.found && !refused.seen && refused.removed && rowsAfter + 1 == rowsBefore && inSet(refused.trackId) &&
                                     warning.acted && !warning.closedByFallback,
                        std::format("#237: when the working set refuses, the track still leaves the mix, stays in the set, and a warning says so "
                                    "({}; mix rows {} -> {}; still in the set {}; warning shown {})",
                            refused.describe(),
                            rowsBefore,
                            rowsAfter,
                            inSet(refused.trackId),
                            warning.acted));
                    direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_ws_removal;");

                    mixSettings.removeFromWorkingSetOnDelete.set(removeFromSetBefore);
                    mixSettings.removeTrackOption.set(optionBefore);
                }
            }

            // --- 13a. A track removal the database refuses leaves playback running (#107) ---
            //
            // The timeline stopped playback before it saved the mix without the selected row, and on a failed save
            // called play(), which starts the mix from the beginning. A trigger refuses the save; a real
            // PlaybackController plays the mix (its state machine needs no audio device).
            {
                MixId playMixId{0};
                {
                    std::vector<MixTrack> playRows;
                    for (const auto &entry : tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId))
                    {
                        MixTrack row{};
                        row.trackId = entry.second.trackId;
                        row.orderInMix = static_cast<int>(playRows.size());
                        row.cueEnd = Duration_t{kFixtureDurationMs};
                        playRows.push_back(row);
                    }
                    MixInfo playMix{};
                    playMix.name = "SelfTest Refused Removal";
                    if (playRows.size() >= 2 && theTrackLibrary.getMixManager().createOrUpdateMix(playMix, playRows))
                    {
                        playMixId = playMix.mixId;
                    }
                }
                SqliteDatabase direct;
                const bool armed = playMixId > 0 && direct.open(pathToString(theTrackLibrary.getDatabaseFilePath())) &&
                                   direct.execute(std::format("CREATE TRIGGER selftest_refuse_removal BEFORE DELETE ON MixTracks WHEN OLD.mix_id = {} "
                                                              "BEGIN SELECT RAISE(ABORT, 'selftest refuses the removal'); END;",
                                       playMixId));
                report.check(armed, "#107: a mix whose rows cannot be deleted was set up");
                if (armed)
                {
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(playMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    ui::PlaybackController controller;
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        editor.setPlaybackController(&controller);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        auto &timeline = ui::MixEditorTestAccess::timeline(editor);
                        ui::MixTrackComponent *second = nullptr;
                        for (int i = 0; second == nullptr && i < timeline.getNumChildComponents(); ++i)
                        {
                            auto *component = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(i));
                            if (component != nullptr && component->getOrderInMix() == 1)
                            {
                                second = component;
                            }
                        }
                        // The engine applies a seek in its audio callback, and there is no audio device here,
                        // so the callback is called by hand: once to apply the start position, and once after
                        // the removal, to apply whatever seek the removal asked for.
                        controller.prepareToPlay(512, 44100.0);
                        juce::AudioBuffer<float> block{2, 512};
                        const auto runAudioBlock = [&controller, &block]()
                        {
                            controller.getNextAudioBlock(juce::AudioSourceChannelInfo{&block, 0, block.getNumSamples()});
                        };
                        const bool loaded = controller.loadMix(&node->getMixProjectLoader());
                        controller.playMixFrom(0.5);
                        runAudioBlock();
                        const bool playingBefore = controller.isPlaying();
                        report.check(second != nullptr && loaded && playingBefore,
                            std::format("#107: the mix is playing with its second track selected (track {}, loaded={}, playing={})",
                                second != nullptr ? "found" : "missing",
                                loaded,
                                playingBefore));
                        if (second != nullptr && playingBefore)
                        {
                            // Through TimelineComponent::deleteSelectedTrack, which Delete, Backspace and the track's
                            // context menu all call.
                            const auto positionBefore = controller.getCurrentPositionSeconds();
                            const auto storedBefore = theTrackLibrary.getMixManager().getMixTracks(playMixId).size();
                            const auto loadedBefore = node->getMixProjectLoader().getMixTracks().size();
                            timeline.setSelectedTrack(second);
                            const bool deleted = timeline.deleteSelectedTrack();
                            runAudioBlock();
                            const auto positionAfter = controller.getCurrentPositionSeconds();
                            const auto storedAfter = theTrackLibrary.getMixManager().getMixTracks(playMixId).size();
                            const auto loadedAfter = node->getMixProjectLoader().getMixTracks().size();
                            report.check(!deleted && controller.isPlaying() && positionBefore >= 0.5 && positionAfter >= positionBefore &&
                                             storedAfter == storedBefore && loadedAfter == loadedBefore,
                                std::format("#107: the refused removal leaves the mix playing where it was, its rows in place "
                                            "(deleted={}, playing={}, position {} -> {} s, {} -> {} rows stored, {} -> {} loaded)",
                                    deleted,
                                    controller.isPlaying(),
                                    positionBefore,
                                    positionAfter,
                                    storedBefore,
                                    storedAfter,
                                    loadedBefore,
                                    loadedAfter));

                            // And once the database lets it: the same row is removed while the mix plays - exactly
                            // that row, from storage and from the loader - and playback resumes where it was.
                            const auto trackIdsOf = [](const std::vector<MixTrack> &rows)
                            {
                                std::vector<TrackId> ids;
                                for (const auto &row : rows)
                                {
                                    ids.push_back(row.trackId);
                                }
                                return ids;
                            };
                            auto expectedIds = trackIdsOf(theTrackLibrary.getMixManager().getMixTracks(playMixId));
                            if (expectedIds.size() == 3)
                            {
                                expectedIds.erase(expectedIds.begin() + 1);
                            }
                            std::ignore = direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_removal;");
                            const auto resumeFrom = controller.getCurrentPositionSeconds();
                            const bool removed = timeline.deleteSelectedTrack();
                            runAudioBlock();
                            const auto positionResumed = controller.getCurrentPositionSeconds();
                            const auto storedIds = trackIdsOf(theTrackLibrary.getMixManager().getMixTracks(playMixId));
                            const auto loadedIds = trackIdsOf(node->getMixProjectLoader().getMixTracks());
                            report.check(removed && expectedIds.size() == 2 && storedIds == expectedIds && loadedIds == expectedIds,
                                std::format("#107: a removal the database accepts takes exactly the selected row, from storage and the loader "
                                            "(removed={}, {} stored, {} loaded)",
                                    removed,
                                    storedIds.size(),
                                    loadedIds.size()));
                            report.check(controller.isPlaying() && positionResumed >= resumeFrom && positionResumed < resumeFrom + 0.1,
                                std::format("#107: and playback resumes where it was (playing={}, position {} -> {} s)",
                                    controller.isPlaying(),
                                    resumeFrom,
                                    positionResumed));

                            // #217: the timeline's gain commit and the editor's envelope edit reach the playing mix
                            // without a rebuild. The real handlers: the one a gain slider's release calls, and the
                            // editor's onEnvelopeChanged. The fixture files are silent, so what is checked is the
                            // engine's state, which a reload replaces, and the gain table it plays from.
                            using EngineAccess = audio::MixPlaybackEngineTestAccess;
                            auto &engine = ui::PlaybackControllerTestAccess::engine(controller);
                            const auto *stateBefore = EngineAccess::currentState(engine);
                            ui::MixTrackComponent *firstRow = nullptr;
                            for (int i = 0; firstRow == nullptr && i < timeline.getNumChildComponents(); ++i)
                            {
                                auto *component = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(i));
                                if (component != nullptr && component->getOrderInMix() == 0)
                                {
                                    firstRow = component;
                                }
                            }
                            if (firstRow != nullptr && firstRow->onGainAdjustmentChanged)
                            {
                                firstRow->onGainAdjustmentChanged(0, 0.5f);
                            }
                            const auto afterGain = EngineAccess::rowGain(engine, 0);
                            const bool gainInPlace = EngineAccess::currentState(engine) == stateBefore;
                            const std::vector<EnvelopePoint> quarter{{Duration_t{0}, VOLUME_NORMALIZATION / 4}};
                            if (timeline.onEnvelopeChanged)
                            {
                                timeline.onEnvelopeChanged(0, quarter);
                            }
                            runAudioBlock();
                            const auto afterEnvelope = EngineAccess::rowGain(engine, 0);
                            const bool envelopeInPlace = EngineAccess::currentState(engine) == stateBefore;
                            report.check(firstRow != nullptr && gainInPlace && afterGain.gainAdjustment == 0.5f,
                                std::format(
                                    "#217: a gain commit during playback reaches the playing mix without a reload (row found: {}, same state: {}, gain {})",
                                    firstRow != nullptr,
                                    gainInPlace,
                                    afterGain.gainAdjustment));
                            report.check(
                                envelopeInPlace && afterEnvelope.envelopePoints == quarter && afterEnvelope.gainAdjustment == 0.5f && controller.isPlaying(),
                                std::format("#217: and so does an envelope edit (same state: {}, {} points, playing: {})",
                                    envelopeInPlace,
                                    afterEnvelope.envelopePoints.size(),
                                    controller.isPlaying()));

                            // #231: an envelope edit the database refuses is undone - in the loader, in the playing
                            // mix and in the track's view - rather than kept in memory and lost when the mix is opened
                            // again. As a drag does it: the view edits its own envelope, then reports it.
                            const bool refusing =
                                direct.execute(std::format("CREATE TRIGGER selftest_refuse_envelope BEFORE DELETE ON MixTracks "
                                                           "WHEN OLD.mix_id = {} BEGIN SELECT RAISE(ABORT, 'selftest refuses the save'); END;",
                                    playMixId));
                            const std::vector<EnvelopePoint> refused{{Duration_t{0}, VOLUME_NORMALIZATION / 2}};
                            if (firstRow != nullptr && firstRow->onEnvelopeChanged)
                            {
                                ui::MixTrackComponentTestAccess::envelope(*firstRow) = refused;
                                firstRow->onEnvelopeChanged(0, refused);
                            }
                            runAudioBlock();
                            std::ignore = direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_envelope;");
                            const auto storedRows = theTrackLibrary.getMixManager().getMixTracks(playMixId);
                            const bool loaderKept = node->getMixProjectLoader().getMixTracks().front().envelopePoints == quarter;
                            const bool playingKept = EngineAccess::rowGain(engine, 0).envelopePoints == quarter;
                            const bool viewKept = firstRow != nullptr && ui::MixTrackComponentTestAccess::envelope(*firstRow) == quarter;
                            const bool storedKept = !storedRows.empty() && storedRows.front().envelopePoints == quarter;
                            report.check(refusing && loaderKept && playingKept && viewKept && storedKept,
                                std::format("#231: an envelope edit the database refuses is undone (refusing: {}, loader: {}, playing mix: {}, view: {}, "
                                            "stored: {})",
                                    refusing,
                                    loaderKept,
                                    playingKept,
                                    viewKept,
                                    storedKept));
                        }
                        controller.stop();
                        controller.releaseResources();
                        editor.setPlaybackController(nullptr);
                    }
                }
                std::ignore = direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_removal;");
                if (playMixId > 0)
                {
                    theTrackLibrary.getMixManager().removeMix(playMixId);
                }
            }

            // --- 14. Remove All Following Tracks refreshes the editor the way the editor refreshes itself (#85) ---
            //
            // The removal could always be undone; Ctrl+Z just never arrived. Repopulating the timeline destroys the
            // track component whose menu started it, which had keyboard focus, and the editor's own refresh
            // (populateTimeline) is what gives the timeline focus back. Focus itself needs a window on screen, so
            // what is checked here is that the menu's handler, TimelineComponent::removeAllTracksAfterSelected, goes
            // through populateTimeline - the ruler's length, which nothing else updates, is set from the mix again -
            // and that the removal is undoable once Ctrl+Z gets there.
            {
                // A mix of its own, from tracks that all still exist, so its undo history starts here.
                MixId undoMixId{0};
                {
                    std::vector<MixTrack> undoRows;
                    for (const auto &entry : tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId))
                    {
                        MixTrack row{};
                        row.trackId = entry.second.trackId;
                        row.orderInMix = static_cast<int>(undoRows.size());
                        row.cueEnd = Duration_t{kFixtureDurationMs};
                        undoRows.push_back(row);
                    }
                    MixInfo undoMix{};
                    undoMix.name = "SelfTest Undo Following";
                    if (undoRows.size() >= 3 && theTrackLibrary.getMixManager().createOrUpdateMix(undoMix, undoRows))
                    {
                        undoMixId = undoMix.mixId;
                    }
                }
                report.check(undoMixId > 0, "#85: a mix of three or more tracks was created");
                if (undoMixId > 0)
                {
                    using Editor = ui::MixEditorTestAccess;
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(undoMixId)};
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        auto &loader = node->getMixProjectLoader();
                        auto &timeline = Editor::timeline(editor);
                        ui::MixTrackComponent *first = nullptr;
                        for (int i = 0; first == nullptr && i < timeline.getNumChildComponents(); ++i)
                        {
                            auto *component = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(i));
                            if (component != nullptr && component->getOrderInMix() == 0)
                            {
                                first = component;
                            }
                        }
                        report.check(first != nullptr, "#85: the timeline shows the mix's first track");

                        // #96: a mouse gesture on a track's gain slider commits once, on release. The handler
                        // writes the row, records an undo step and reloads the mix into the audio engine, and
                        // it used to run for every value a drag passed through. Real mouse events, through
                        // juce::Slider's own handlers, and the real handler for the first gesture.
                        if (first != nullptr)
                        {
                            const auto mouse = juce::Desktop::getInstance().getMainMouseSource();
                            const auto mouseEvent = [&mouse](juce::Slider &slider, float x, float downX, bool dragged)
                            {
                                const auto now = juce::Time::getCurrentTime();
                                const auto y = static_cast<float>(slider.getHeight()) / 2.0f;
                                return juce::MouseEvent{mouse,
                                    {x, y},
                                    juce::ModifierKeys{juce::ModifierKeys::leftButtonModifier},
                                    juce::MouseInputSource::defaultPressure,
                                    juce::MouseInputSource::defaultOrientation,
                                    juce::MouseInputSource::defaultRotation,
                                    juce::MouseInputSource::defaultTiltX,
                                    juce::MouseInputSource::defaultTiltY,
                                    &slider,
                                    &slider,
                                    now,
                                    {downX, y},
                                    now,
                                    1,
                                    dragged};
                            };
                            // Press at one value, drag through the others, and optionally release at the last.
                            const auto gesture = [&mouseEvent](juce::Slider &slider, std::initializer_list<double> values, bool release)
                            {
                                const auto downX = static_cast<float>(slider.getPositionOfValue(*values.begin()));
                                slider.mouseDown(mouseEvent(slider, downX, downX, false));
                                float x = downX;
                                for (auto it = std::next(values.begin()); it != values.end(); ++it)
                                {
                                    x = static_cast<float>(slider.getPositionOfValue(*it));
                                    slider.mouseDrag(mouseEvent(slider, x, downX, true));
                                }
                                if (release)
                                {
                                    slider.mouseUp(mouseEvent(slider, x, downX, true));
                                }
                            };
                            const auto storedGain = [undoMixId]()
                            {
                                const auto rows = theTrackLibrary.getMixManager().getMixTracks(undoMixId);
                                return rows.empty() ? -1.0f : rows.front().gainAdjustment;
                            };

                            // Widened for the gesture: a track view is as wide as the track is long at the
                            // timeline's zoom, which can leave the slider a few pixels across.
                            const auto boundsBefore = first->getBounds();
                            first->setSize(1000, first->getHeight());
                            auto &slider = ui::MixTrackComponentTestAccess::gainSlider(*first);
                            report.check(slider.getWidth() > 50, std::format("#96: the first track's gain slider is laid out ({} px)", slider.getWidth()));

                            // The real handler: a drag from 2.0 through 2.5 to 3.0.
                            const auto gainBefore = storedGain();
                            gesture(slider, {2.0, 2.5, 3.0}, false);
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                            const auto gainWhileHeld = storedGain();
                            report.check(gainWhileHeld == gainBefore,
                                std::format("#96: a gain drag writes nothing while the button is held (stored {}, was {})", gainWhileHeld, gainBefore));
                            // Released, and the message queue deliberately not run: what is stored is decided
                            // at release, not when juce::Slider's asynchronous listener message arrives.
                            slider.mouseUp(mouseEvent(slider, static_cast<float>(slider.getPositionOfValue(3.0)), 0.0f, true));
                            const auto gainAfterRelease = storedGain();
                            report.check(std::abs(gainAfterRelease - 3.0f) < 0.001f,
                                std::format("#96: and stores the value it ends on, at release ({}, slider {})", gainAfterRelease, slider.getValue()));

                            // A second gesture begun before the first one's message is delivered.
                            gesture(slider, {3.0, 3.5}, false);
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                            const auto gainDuringSecond = storedGain();
                            report.check(std::abs(gainDuringSecond - 3.0f) < 0.001f,
                                std::format("#96: a second gesture held after the first was released leaves the first's value stored ({})", gainDuringSecond));
                            slider.mouseUp(mouseEvent(slider, static_cast<float>(slider.getPositionOfValue(3.5)), 0.0f, true));
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                            const auto gainAfterSecond = storedGain();
                            report.check(
                                std::abs(gainAfterSecond - 3.5f) < 0.001f, std::format("#96: and its own release stores its value ({})", gainAfterSecond));

                            // One undo step per gesture.
                            const bool firstUndo = theUndoManager.canUndo(undoMixId) && theUndoManager.undo(undoMixId);
                            const auto gainAfterFirstUndo = storedGain();
                            const bool secondUndo = theUndoManager.canUndo(undoMixId) && theUndoManager.undo(undoMixId);
                            const auto gainAfterSecondUndo = storedGain();
                            report.check(firstUndo && std::abs(gainAfterFirstUndo - 3.0f) < 0.001f && secondUndo && gainAfterSecondUndo == gainBefore,
                                std::format(
                                    "#96: as one undo step each - undo gives {} then {} (was {})", gainAfterFirstUndo, gainAfterSecondUndo, gainBefore));

                            first->setBounds(boundsBefore);

                            // From here on a counter, so nothing else is written.
                            const auto *trackInfo = loader.getTrackInfoForRow(0);
                            report.check(trackInfo != nullptr, "#96: the first track's details are at hand for standalone track views");
                            if (trackInfo != nullptr)
                            {
                                juce::AudioFormatManager formats;
                                formats.registerBasicFormats();
                                juce::AudioThumbnailCache thumbnails{4};
                                int commits = 0;
                                const auto makeTrackView = [&](float gain)
                                {
                                    auto mixTrack = loader.getMixTracks().front();
                                    mixTrack.gainAdjustment = gain;
                                    auto view = std::make_unique<ui::MixTrackComponent>(mixTrack, *trackInfo, formats, thumbnails);
                                    view->setSize(1000, ui::MixTrackComponent::TOTAL_COMPONENT_HEIGHT);
                                    view->onGainAdjustmentChanged = [&commits](int, float)
                                    {
                                        ++commits;
                                    };
                                    return view;
                                };

                                // A gesture the view is destroyed in the middle of - the mix being unloaded
                                // under a held mouse button - commits nothing.
                                {
                                    auto view = makeTrackView(1.0f);
                                    gesture(ui::MixTrackComponentTestAccess::gainSlider(*view), {1.0, 2.0, 3.0}, false);
                                    view.reset();
                                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                                    report.check(
                                        commits == 0, std::format("#96: a gesture cut short by the view going away commits nothing ({} commits)", commits));
                                }

                                // A stored gain finer than the slider's steps survives a drag that returns to
                                // where it started.
                                {
                                    auto view = makeTrackView(1.234f);
                                    auto &fine = ui::MixTrackComponentTestAccess::gainSlider(*view);
                                    gesture(fine, {1.23, 2.0, 1.23}, true);
                                    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                                    report.check(commits == 0, std::format("#96: a drag back to where it started commits nothing ({} commits)", commits));
                                }

                                // A change that is not a mouse gesture - the text box, the keyboard - is one change.
                                {
                                    auto view = makeTrackView(1.0f);
                                    ui::MixTrackComponentTestAccess::gainSlider(*view).setValue(1.5, juce::sendNotificationSync);
                                    report.check(commits == 1, std::format("#96: a change that is not a gesture is committed at once ({} commits)", commits));
                                }

                                // #208: a cue end dragged to a point is stored as that point. Its marker is at the track's
                                // length plus the cue end, in the track's own time, which xToTime gives with the cue start
                                // included; the cue start used to be subtracted a second time. A 1 s cue start, the view
                                // 1,000 px wide, and the marker dragged 300 px past the view's right edge, where it starts.
                                {
                                    auto mixTrack = loader.getMixTracks().front();
                                    mixTrack.cueStart = Duration_t{1000};
                                    mixTrack.cueEnd = Duration_t{0};
                                    ui::MixTrackComponent view{mixTrack, *trackInfo, formats, thumbnails};
                                    view.setSize(1000, ui::MixTrackComponent::TOTAL_COMPONENT_HEIGHT);
                                    std::optional<Duration_t> storedCueEnd;
                                    view.onCueAttachChanged = [&storedCueEnd](int, const MixTrack &updated)
                                    {
                                        storedCueEnd = updated.cueEnd;
                                    };
                                    const auto cueMouse = [&mouse, &view](float x, float downX, bool dragged)
                                    {
                                        const auto now = juce::Time::getCurrentTime();
                                        const auto y = static_cast<float>(view.getHeight() - 10); // in the waveform area
                                        return juce::MouseEvent{mouse,
                                            {x, y},
                                            juce::ModifierKeys{juce::ModifierKeys::leftButtonModifier},
                                            juce::MouseInputSource::defaultPressure,
                                            juce::MouseInputSource::defaultOrientation,
                                            juce::MouseInputSource::defaultRotation,
                                            juce::MouseInputSource::defaultTiltX,
                                            juce::MouseInputSource::defaultTiltY,
                                            &view,
                                            &view,
                                            now,
                                            {downX, y},
                                            now,
                                            1,
                                            dragged};
                                    };
                                    // The handlers are private overrides; juce::Component's are public and dispatch to them.
                                    juce::Component &asComponent = view;
                                    asComponent.mouseDown(cueMouse(998.0f, 998.0f, false));
                                    asComponent.mouseUp(cueMouse(1300.0f, 998.0f, true));
                                    // The time xToTime gives at 1,300 px: the cue start plus 1.3 times the shown length.
                                    const auto shown = mixTrack.getEffectiveDuration(trackInfo->duration);
                                    const auto dropTime = mixTrack.cueStart + std::chrono::duration_cast<Duration_t>(std::chrono::duration<double>(
                                                                                  1.3 * std::chrono::duration<double>(shown).count()));
                                    const auto expected = dropTime - trackInfo->duration;
                                    report.check(storedCueEnd.has_value() && std::chrono::abs(*storedCueEnd - expected) <= Duration_t{1},
                                        std::format("#208: a cue end dragged with a cue start of 1 s is stored where it was dropped ({} ms, expected {} ms)",
                                            storedCueEnd ? std::to_string(storedCueEnd->count()) : std::string{"none"},
                                            expected.count()));
                                }

                                // #211: a click takes the nearest marker. An attach marker on top of a cue edge takes the
                                // click, and with Alt held the cue edge does; a cue edge a few pixels from an attach marker
                                // takes a click on itself, which the attach marker's wider reach used to take.
                                {
                                    auto mixTrack = loader.getMixTracks().front();
                                    mixTrack.cueStart = Duration_t{0};
                                    mixTrack.cueEnd = Duration_t{0};
                                    mixTrack.attachFrom = Duration_t{0};
                                    // 1,000 px for the track's length: 16 ms are 8 px at 2 s, inside the attach marker's 10 px.
                                    mixTrack.attachTo = trackInfo->duration - Duration_t{16};
                                    ui::MixTrackComponent view{mixTrack, *trackInfo, formats, thumbnails};
                                    view.setSize(1000, ui::MixTrackComponent::TOTAL_COMPONENT_HEIGHT);
                                    view.onCueAttachChanged = [](int, const MixTrack &) {};
                                    juce::Component &asComponent = view;
                                    // The marker a mouse-down at x takes, with or without Alt; released where it was pressed.
                                    const auto grabbed = [&](int x, bool alt)
                                    {
                                        const auto now = juce::Time::getCurrentTime();
                                        const juce::Point<float> at{static_cast<float>(x), static_cast<float>(view.getHeight() - 10)};
                                        const auto mods = juce::ModifierKeys{
                                            juce::ModifierKeys::leftButtonModifier | (alt ? juce::ModifierKeys::altModifier : juce::ModifierKeys::noModifiers)};
                                        const auto event = [&](bool up)
                                        {
                                            return juce::MouseEvent{mouse,
                                                at,
                                                up ? juce::ModifierKeys{} : mods,
                                                juce::MouseInputSource::defaultPressure,
                                                juce::MouseInputSource::defaultOrientation,
                                                juce::MouseInputSource::defaultRotation,
                                                juce::MouseInputSource::defaultTiltX,
                                                juce::MouseInputSource::defaultTiltY,
                                                &view,
                                                &view,
                                                now,
                                                at,
                                                now,
                                                1,
                                                false};
                                        };
                                        asComponent.mouseDown(event(false));
                                        const auto name = ui::MixTrackComponentTestAccess::draggedMarker(view);
                                        asComponent.mouseUp(event(true));
                                        return name;
                                    };
                                    const auto startX = ui::MixTrackComponentTestAccess::cueStartX(view);
                                    const auto endX = ui::MixTrackComponentTestAccess::cueEndX(view);
                                    const auto attachFromX = ui::MixTrackComponentTestAccess::attachFromX(view);
                                    const auto attachToX = ui::MixTrackComponentTestAccess::attachToX(view);
                                    const auto onStart = grabbed(startX, false);
                                    const auto onStartAlt = grabbed(startX, true);
                                    // The cue end's marker is drawn at the view's width, one pixel past the last one a click can
                                    // land on; that pixel is 1 px from the cue end and 7 px from the attach marker.
                                    const auto clickEndX = std::min(endX, view.getWidth() - 1);
                                    const auto onEnd = grabbed(clickEndX, false);
                                    const auto onAttachTo = grabbed(attachToX, false);
                                    // Halfway between the attach-to marker and the cue end, 4 px from each: Alt changes nothing,
                                    // because the two are not on top of each other.
                                    const auto halfwayX = (attachToX + endX) / 2;
                                    const auto halfwayAlt = grabbed(halfwayX, true);
                                    report.check(attachFromX == startX && onStart == "attach from" && onStartAlt == "cue start",
                                        std::format("#211: where an attach marker lies on a cue edge, a click takes the attach marker and an Alt-click the cue "
                                                    "edge (both at {} px and {} px: '{}', with Alt: '{}')",
                                            startX,
                                            attachFromX,
                                            onStart,
                                            onStartAlt));
                                    report.check(endX - attachToX >= 6 && endX - attachToX <= 10 && onEnd == "cue end" && onAttachTo == "attach to",
                                        std::format("#211: a cue edge {} px from an attach marker takes a click on itself, and the attach marker one on itself "
                                                    "(cue end at {} px, clicked at {} px: '{}', attach-to at {} px: '{}')",
                                            endX - attachToX,
                                            endX,
                                            clickEndX,
                                            onEnd,
                                            attachToX,
                                            onAttachTo));
                                    report.check(halfwayX - attachToX == endX - halfwayX && halfwayAlt == "attach to",
                                        std::format(
                                            "#211: Alt takes a cue edge only from an attach marker on top of it, not from one beside it with the pointer "
                                            "halfway between ({} px from each, at {} px: '{}')",
                                            halfwayX - attachToX,
                                            halfwayX,
                                            halfwayAlt));
                                }
                            }
                        }
                        // #205: an attach-point edit lays the tracks out again, and the ruler, which spans the whole
                        // mix, follows. It used to get its length only when the mix was loaded. The first row's edit
                        // moves every later track; the last row's moves no other track.
                        // The ruler is set to a length nothing would compute before each.
                        if (loader.getMixTracks().size() >= 3)
                        {
                            const auto attachEdit = [&](size_t row, Duration_t attachTo)
                            {
                                auto edited = loader.getMixTracks()[row];
                                edited.attachTo = attachTo;
                                Editor::setRulerLength(editor, std::chrono::milliseconds{1});
                                timeline.onCueAttachChanged(edited.orderInMix, edited);
                                return Editor::rulerLength(editor);
                            };
                            const auto lengthBefore = loader.calculateMixDuration();
                            const auto afterFirst = attachEdit(0, loader.getMixTracks()[0].attachTo + Duration_t{2000});
                            const auto lengthAfterFirst = loader.calculateMixDuration();
                            const auto lastRow = loader.getMixTracks().size() - 1;
                            const auto afterLast = attachEdit(lastRow, loader.getMixTracks()[lastRow].attachTo + Duration_t{1000});
                            const auto lengthAfterLast = loader.calculateMixDuration();
                            report.check(lengthAfterFirst != lengthBefore && afterFirst == lengthAfterFirst && afterLast == lengthAfterLast,
                                std::format("#205: an attach-point edit sets the ruler to the mix's new length (first row: mix {} -> {} ms, ruler {} ms; "
                                            "last row: mix {} ms, ruler {} ms)",
                                    lengthBefore.count(),
                                    lengthAfterFirst.count(),
                                    afterFirst.count(),
                                    lengthAfterLast.count(),
                                    afterLast.count()));

                            // #206: extending the last track's cue end past its audio makes it end after every other
                            // track. Its view takes the new bounds and the timeline grows to hold it.
                            auto extended = loader.getMixTracks()[lastRow];
                            extended.cueEnd += Duration_t{3000};
                            timeline.onCueAttachChanged(extended.orderInMix, extended);
                            const auto &lastRowNow = loader.getMixTracks()[lastRow];
                            const auto lastInfo = theTrackLibrary.getTrackById(lastRowNow.trackId);
                            const auto pps = timeline.getPixelsPerSecond();
                            const auto seconds = [](Duration_t d)
                            {
                                return std::chrono::duration<double>(d).count();
                            };
                            const auto lastStart = calculateMixTrackStarts(loader.getMixTracks())[lastRow] + lastRowNow.cueStart;
                            const auto expectedX = static_cast<int>(seconds(lastStart) * pps);
                            const auto expectedWidth = lastInfo ? static_cast<int>(seconds(lastRowNow.getEffectiveDuration(lastInfo->duration)) * pps) : -1;
                            const auto expectedTimelineWidth = static_cast<int>(seconds(loader.calculateMixDuration()) * pps) + 200;
                            ui::MixTrackComponent *lastView = nullptr;
                            for (int i = 0; lastView == nullptr && i < timeline.getNumChildComponents(); ++i)
                            {
                                auto *component = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(i));
                                if (component != nullptr && component->getOrderInMix() == static_cast<int>(lastRow))
                                {
                                    lastView = component;
                                }
                            }
                            const auto lastBounds = lastView ? lastView->getBounds() : juce::Rectangle<int>{};
                            report.check(lastView != nullptr && lastBounds.getX() == expectedX && lastBounds.getWidth() == expectedWidth &&
                                             timeline.getWidth() == expectedTimelineWidth,
                                std::format("#206: a cue edit on the last track moves its view and widens the timeline (view x {} w {}, expected {} {}; "
                                            "timeline {} px, expected {})",
                                    lastBounds.getX(),
                                    lastBounds.getWidth(),
                                    expectedX,
                                    expectedWidth,
                                    timeline.getWidth(),
                                    expectedTimelineWidth));
                        }

                        const auto rowsBefore = loader.getMixTracks().size();
                        // A value nothing would compute, so only a refresh can put the computed length back.
                        Editor::setRulerLength(editor, std::chrono::milliseconds{1});

                        if (first != nullptr)
                        {
                            // What the track's context menu item calls.
                            timeline.setSelectedTrack(first);
                            timeline.removeAllTracksAfterSelected();
                        }
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        const auto lengthAfter = Editor::rulerLength(editor);
                        report.check(loader.getMixTracks().size() == 1,
                            std::format("#85: Remove All Following Tracks keeps only the first of {} rows ({} left)", rowsBefore, loader.getMixTracks().size()));
                        report.check(lengthAfter == loader.calculateMixDuration(),
                            std::format("#85: and the editor refreshes itself as populateTimeline does: the ruler is set from the mix again ({} ms, mix {} ms)",
                                lengthAfter.count(),
                                loader.calculateMixDuration().count()));

                        const bool undone = theTrackLibrary.getMixManager().getMixTracks(undoMixId).size() == 1 && theUndoManager.canUndo(undoMixId) &&
                                            theUndoManager.undo(undoMixId);
                        report.check(undone && theTrackLibrary.getMixManager().getMixTracks(undoMixId).size() == rowsBefore,
                            std::format("#85: and the removal is undone once Undo is asked for ({} rows)", theTrackLibrary.getMixManager().getMixTracks(undoMixId).size()));
                    }
                    node->release(REFCOUNT_DEBUG_ARGS);
                }
            }

            // --- 14b. Removing a mix's last track sets the ruler to zero (#205) ---
            //
            // The timeline lays out no tracks then, and the ruler used to keep the length the mix had before.
            {
                MixId soloMixId{0};
                {
                    const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                    MixInfo soloMix{};
                    soloMix.name = "SelfTest Last Track Removed";
                    if (!tracks.empty())
                    {
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        row.cueEnd = Duration_t{kFixtureDurationMs};
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(soloMix, rows))
                        {
                            soloMixId = soloMix.mixId;
                        }
                    }
                }
                report.check(soloMixId > 0, "#205: a mix of one track was created");
                if (soloMixId > 0)
                {
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(soloMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        const auto lengthLoaded = ui::MixEditorTestAccess::rulerLength(editor);
                        // Cut (Ctrl+X) on the only track: what the timeline does with it is remove it from the mix.
                        auto &timeline = ui::MixEditorTestAccess::timeline(editor);
                        ui::MixTrackComponent *only = nullptr;
                        for (int i = 0; only == nullptr && i < timeline.getNumChildComponents(); ++i)
                        {
                            only = dynamic_cast<ui::MixTrackComponent *>(timeline.getChildComponent(i));
                        }
                        if (only != nullptr)
                        {
                            timeline.setSelectedTrack(only);
                            timeline.cutSelectedTrackToClipboard();
                        }
                        const auto lengthAfter = ui::MixEditorTestAccess::rulerLength(editor);
                        const auto rowsLeft = node->getMixProjectLoader().getMixTracks().size();
                        report.check(lengthLoaded.count() > 0 && only != nullptr && rowsLeft == 0 && lengthAfter.count() == 0,
                            std::format("#205: removing a mix's only track sets the ruler's length to zero (loaded {} ms, track shown: {}, {} rows "
                                        "left, then {} ms)",
                                lengthLoaded.count(),
                                only != nullptr,
                                rowsLeft,
                                lengthAfter.count()));
                    }
                    theTrackLibrary.getMixManager().removeMix(soloMixId);
                }
            }

            // --- 14c. A cue end edit reaches the playback engine (#207) ---
            //
            // The engine takes the mix's length when the mix is loaded, and the editor reloaded it after an attach edit
            // or a cue start edit on the first row only. A one-track mix is as long as its track plus the cue end, an
            // offset from the track's end, so extending that cue end has to make the loaded mix longer. A real PlaybackController, as in 13a.
            {
                MixId cueMixId{0};
                {
                    const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                    MixInfo cueMix{};
                    cueMix.name = "SelfTest Cue End Reload";
                    if (!tracks.empty())
                    {
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        row.cueEnd = Duration_t{kFixtureDurationMs};
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(cueMix, rows))
                        {
                            cueMixId = cueMix.mixId;
                        }
                    }
                }
                report.check(cueMixId > 0, "#207: a mix of one track was created");
                if (cueMixId > 0)
                {
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(cueMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    ui::PlaybackController controller;
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        editor.setPlaybackController(&controller);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        controller.prepareToPlay(512, 44100.0);
                        juce::AudioBuffer<float> block{2, 512};
                        const auto runAudioBlock = [&controller, &block]()
                        {
                            controller.getNextAudioBlock(juce::AudioSourceChannelInfo{&block, 0, block.getNumSamples()});
                        };
                        auto &loader = node->getMixProjectLoader();
                        auto &timeline = ui::MixEditorTestAccess::timeline(editor);
                        const auto rowTrack =
                            loader.getMixTracks().size() == 1 ? theTrackLibrary.getTrackById(loader.getMixTracks().front().trackId) : std::nullopt;
                        const bool hasRow = rowTrack.has_value();
                        report.check(hasRow, std::format("#207: the editor read the mix's one row and its track ({} rows)", loader.getMixTracks().size()));
                        const auto editCueEnd = [&](Duration_t cueEnd)
                        {
                            auto edited = loader.getMixTracks().front();
                            edited.cueEnd = cueEnd;
                            timeline.onCueAttachChanged(edited.orderInMix, edited);
                        };
                        if (hasRow)
                        {
                            // A library track is playing, not the mix: a cue end edit leaves it playing.
                            const auto trackFile = juce::File{pathToString(rowTrack->reconstructFullPath(theTrackLibrary.getTrackDatabase()))};
                            const bool trackPlaying = controller.loadAndPlayFile(trackFile);
                            editCueEnd(loader.getMixTracks().front().cueEnd + Duration_t{1000});
                            const bool stillTrack =
                                !controller.isMixMode() && controller.isPlaying() && controller.getCurrentFilepath() == trackFile.getFullPathName();
                            report.check(trackPlaying && stillTrack,
                                std::format("#207: a cue edit leaves a library track that is playing alone (loaded: {}, still that track: {})",
                                    trackPlaying,
                                    stillTrack));

                            // #209: a seek while the track is paused moves the position it reports, and leaves it paused.
                            controller.pause();
                            controller.seek(1.0);
                            const auto pausedTrackAt = controller.getCurrentPositionSeconds();
                            const bool trackStillPaused = !controller.isMixMode() && !controller.isPlaying();
                            report.check(std::abs(pausedTrackAt - 1.0) < 0.01 && trackStillPaused,
                                std::format(
                                    "#209: seeking a paused track moves the position it reports (at {:.3f} s, paused: {})", pausedTrackAt, trackStillPaused));
                            controller.stop();

                            // The mix loaded: extending its only track's cue end lengthens it by as much.
                            const bool loaded = controller.loadMix(&loader);
                            const auto lengthBefore = controller.getLengthInSeconds();
                            editCueEnd(loader.getMixTracks().front().cueEnd + Duration_t{3000});
                            const auto lengthAfter = controller.getLengthInSeconds();
                            report.check(loaded && std::abs(lengthAfter - (lengthBefore + 3.0)) < 0.01,
                                std::format("#207: extending the cue end of a mix's last track lengthens the loaded mix by as much (loaded: {}, {:.3f} s, "
                                            "then {:.3f} s)",
                                    loaded,
                                    lengthBefore,
                                    lengthAfter));

                            // Paused near the end, then shortened under the playhead to the track's own end (a cue end of
                            // 0): the mix stays paused, and the position it reports is inside the shorter mix.
                            controller.playMixFrom(lengthAfter - 0.5);
                            runAudioBlock();
                            controller.pause();
                            const auto pausedAt = controller.getCurrentPositionSeconds();
                            editCueEnd(Duration_t{0});
                            const auto trackSeconds = std::chrono::duration<double>(rowTrack->duration).count();
                            const auto shortLength = controller.getLengthInSeconds();
                            const auto positionNow = controller.getCurrentPositionSeconds();
                            const bool stillPaused = controller.isMixMode() && !controller.isPlaying();
                            // Paused at the new end, not stopped at 0.
                            const bool shortened = std::abs(shortLength - trackSeconds) < 0.01;
                            const bool atNewEnd = std::abs(positionNow - shortLength) < 0.01;
                            report.check(pausedAt > trackSeconds + 0.5 && shortened && atNewEnd && stillPaused,
                                std::format("#207: shortening a paused mix under its playhead keeps the position inside it (paused at {:.3f} s; "
                                            "{:.3f} s long, at {:.3f} s, paused: {})",
                                    pausedAt,
                                    shortLength,
                                    positionNow,
                                    stillPaused));
                        }
                        controller.stop();
                        controller.releaseResources();
                        editor.setPlaybackController(nullptr);
                    }
                    theTrackLibrary.getMixManager().removeMix(cueMixId);
                }
            }

            // --- 14d. A trim past an attach point carries the point with it (#210) ---
            //
            // Attach points have to lie within the track's segment, from its cue start to its cue end. A cue edit used
            // to keep them where they were, outside the trimmed track. Through the editor's handler, as a drag ends.
            // The row starts with attachTo past the track's end, as a mix saved before this could hold it.
            {
                MixId trimMixId{0};
                Duration_t trackLength{0};
                {
                    const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                    MixInfo trimMix{};
                    trimMix.name = "SelfTest Trim Past Attach";
                    if (!tracks.empty())
                    {
                        trackLength = tracks.begin()->second.duration;
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        row.attachTo = trackLength + Duration_t{1000};
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(trimMix, rows))
                        {
                            trimMixId = trimMix.mixId;
                        }
                    }
                }
                report.check(trimMixId > 0 && trackLength > Duration_t{1000}, "#210: a mix of one track was created");
                if (trimMixId > 0 && trackLength > Duration_t{1000})
                {
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(trimMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        auto &loader = node->getMixProjectLoader();
                        const bool hasRow = loader.getMixTracks().size() == 1 && loader.getTrackInfoForRow(0) != nullptr;
                        report.check(hasRow, std::format("#210: the editor read the mix's one row and its track ({} rows)", loader.getMixTracks().size()));
                        if (hasRow)
                        {
                            const auto end = trackLength; // a cue end of 0 is the track's own end
                            const auto edit = [&](const std::function<void(MixTrack &)> &change)
                            {
                                auto edited = loader.getMixTracks().front();
                                change(edited);
                                ui::MixEditorTestAccess::timeline(editor).onCueAttachChanged(edited.orderInMix, edited);
                                return loader.getMixTracks().front();
                            };

                            // An attach drop moves its own point and leaves the other, even where that one is out of
                            // place: only a cue edit carries attach points.
                            const auto attachDropped = edit(
                                [](MixTrack &t)
                                {
                                    t.attachFrom = Duration_t{100};
                                });
                            const bool otherLeft = attachDropped.attachFrom == Duration_t{100} && attachDropped.attachTo == end + Duration_t{1000};
                            report.check(otherLeft,
                                std::format("#210: an attach drop leaves the other attach point where it was (attachFrom {} ms, attachTo {} ms)",
                                    attachDropped.attachFrom.count(),
                                    attachDropped.attachTo.count()));

                            // The track is rescanned as 300 ms longer while the mix is open. The trim is laid out and
                            // played with the length the open mix has, and the attach point is kept to that.
                            edit(
                                [&](MixTrack &t)
                                {
                                    t.attachTo = end - Duration_t{200};
                                });
                            auto &trackDb = theTrackLibrary.getTrackDatabase();
                            auto rescanned = trackDb.getTrackById(attachDropped.trackId);
                            const bool lengthened = rescanned && (rescanned->duration = end + Duration_t{300}, trackDb.saveTrackInfo(*rescanned).isOk());
                            const auto endTrimmed = edit(
                                [](MixTrack &t)
                                {
                                    t.cueEnd = Duration_t{-500};
                                });
                            if (rescanned)
                            {
                                rescanned->duration = end;
                                trackDb.saveTrackInfo(*rescanned);
                            }
                            report.check(lengthened && endTrimmed.attachTo == end - Duration_t{500},
                                std::format("#210: trimming the end past attachTo moves it to the end the open mix shows (rescanned: {}, attachTo {} ms, "
                                            "expected {} ms)",
                                    lengthened,
                                    endTrimmed.attachTo.count(),
                                    (end - Duration_t{500}).count()));

                            const auto startTrimmed = edit(
                                [](MixTrack &t)
                                {
                                    t.cueStart = Duration_t{300};
                                });
                            report.check(startTrimmed.attachFrom == Duration_t{300} && startTrimmed.attachTo == end - Duration_t{500},
                                std::format("#210: trimming the start past attachFrom moves it to the start (attachFrom {} ms, attachTo {} ms)",
                                    startTrimmed.attachFrom.count(),
                                    startTrimmed.attachTo.count()));

                            // A cue start dragged past the end leaves no segment: refused, the row stays as it was.
                            const auto inverted = edit(
                                [&](MixTrack &t)
                                {
                                    t.cueStart = end;
                                });
                            const bool refused = inverted.cueStart == Duration_t{300} && inverted.cueEnd == Duration_t{-500};
                            const auto storedRows = theTrackLibrary.getMixManager().getMixTracks(trimMixId);
                            const bool storedMatches = storedRows.size() == 1 && storedRows.front().cueStart == Duration_t{300} &&
                                                       storedRows.front().attachFrom == Duration_t{300} && storedRows.front().attachTo == end - Duration_t{500};
                            report.check(refused && storedMatches,
                                std::format("#210: cues that leave no segment are refused, and the stored row is the last good one (cue start {} ms, "
                                            "stored as expected: {})",
                                    inverted.cueStart.count(),
                                    storedMatches));
                        }
                    }
                    theTrackLibrary.getMixManager().removeMix(trimMixId);
                }
            }

            // --- 14e. Shortening a track via cue points keeps attach + envelope points separated and editable ---
            {
                MixId envTrimMixId{0};
                Duration_t trackLength{0};
                {
                    const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                    MixInfo envMix{};
                    envMix.name = "SelfTest Trim Clamps Envelope";
                    if (!tracks.empty())
                    {
                        trackLength = tracks.begin()->second.duration;
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        row.attachFrom = Duration_t{200};
                        row.attachTo = trackLength - Duration_t{400};
                        row.envelopePoints = {
                            {Duration_t{0}, Volume_t{0}},
                            {Duration_t{200}, VOLUME_NORMALIZATION},
                            {trackLength - Duration_t{400}, VOLUME_NORMALIZATION},
                            {trackLength - Duration_t{200}, VOLUME_NORMALIZATION / 2},
                            {trackLength, Volume_t{0}}
                        };
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(envMix, rows))
                        {
                            envTrimMixId = envMix.mixId;
                        }
                    }
                }
                report.check(envTrimMixId > 0 && trackLength > Duration_t{1000}, "cue-trim envelope test: mix created");
                if (envTrimMixId > 0 && trackLength > Duration_t{1000})
                {
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(envTrimMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        auto &loader = node->getMixProjectLoader();
                        const bool hasRow = loader.getMixTracks().size() == 1 && loader.getTrackInfoForRow(0) != nullptr;
                        if (hasRow)
                        {
                            const auto edit = [&](const std::function<void(MixTrack &)> &change)
                            {
                                auto edited = loader.getMixTracks().front();
                                change(edited);
                                ui::MixEditorTestAccess::timeline(editor).onCueAttachChanged(edited.orderInMix, edited);
                                return loader.getMixTracks().front();
                            };

                            // 1) Shorten cueEnd inside [attachTo, oldEnd]: attachTo stays put, fade-out scales cleanly.
                            const auto scaledEnd = trackLength - Duration_t{200};
                            const auto afterPartialEndTrim = edit(
                                [](MixTrack &t)
                                {
                                    t.cueEnd = Duration_t{-200};
                                });
                            const bool endScaled = afterPartialEndTrim.attachTo == trackLength - Duration_t{400} &&
                                                   afterPartialEndTrim.envelopePoints.size() == 5 &&
                                                   afterPartialEndTrim.envelopePoints[2].time == trackLength - Duration_t{400} &&
                                                   afterPartialEndTrim.envelopePoints[3].time == trackLength - Duration_t{300} &&
                                                   afterPartialEndTrim.envelopePoints[4].time == scaledEnd;
                            report.check(endScaled,
                                "cue-trim envelope test: shortening cueEnd inside fade-out scales fade-out points proportionally");

                            // 2) Shorten cueEnd past attachTo: attachTo pulls inside newEnd and fade-out points stay separated.
                            const auto deepEnd = trackLength - Duration_t{600};
                            const auto afterDeepEndTrim = edit(
                                [](MixTrack &t)
                                {
                                    t.cueEnd = Duration_t{-600};
                                });
                            const bool deepEndSeparated = afterDeepEndTrim.attachTo < deepEnd &&
                                                          afterDeepEndTrim.attachTo >= afterDeepEndTrim.attachFrom &&
                                                          afterDeepEndTrim.envelopePoints.size() == 5 &&
                                                          afterDeepEndTrim.envelopePoints[2].time == afterDeepEndTrim.attachTo &&
                                                          afterDeepEndTrim.envelopePoints[3].time > afterDeepEndTrim.attachTo &&
                                                          afterDeepEndTrim.envelopePoints[3].time < deepEnd &&
                                                          afterDeepEndTrim.envelopePoints[4].time == deepEnd;
                            report.check(deepEndSeparated,
                                "cue-trim envelope test: shortening cueEnd past attachTo keeps attachTo inset and fade-out points separated");

                            // 3) Lengthening leaves attach and envelope points untouched and persisted.
                            const auto afterExtend = edit(
                                [](MixTrack &t)
                                {
                                    t.cueStart = Duration_t{0};
                                    t.cueEnd = Duration_t{0};
                                });
                            const bool extendUntouched = afterExtend.envelopePoints == afterDeepEndTrim.envelopePoints;
                            const auto storedRows = theTrackLibrary.getMixManager().getMixTracks(envTrimMixId);
                            const bool persisted = storedRows.size() == 1 && storedRows.front().envelopePoints == afterExtend.envelopePoints;
                            report.check(extendUntouched && persisted,
                                "cue-trim envelope test: lengthening leaves envelope points untouched and changes persist to DB");

                            // 4) Collapsed-region unstacking: dragging attachTo left from cueEndActual spreads collapsed points.
                            MixTrack collapsed{};
                            collapsed.cueStart = Duration_t{0};
                            collapsed.cueEnd = Duration_t{0};
                            collapsed.attachFrom = Duration_t{0};
                            collapsed.attachTo = Duration_t{10000};
                            collapsed.envelopePoints = {
                                {Duration_t{0}, Volume_t{0}},
                                {Duration_t{10000}, VOLUME_NORMALIZATION},
                                {Duration_t{10000}, VOLUME_NORMALIZATION / 2},
                                {Duration_t{10000}, Volume_t{0}}
                            };
                            collapsed.scaleEnvelopePointsForAttachChange(
                                Duration_t{0}, Duration_t{0}, Duration_t{10000}, Duration_t{4000}, Duration_t{10000});
                            const bool unstacked = collapsed.envelopePoints[1].time == Duration_t{4000} &&
                                                   collapsed.envelopePoints[2].time == Duration_t{7000} &&
                                                   collapsed.envelopePoints[3].time == Duration_t{10000};
                            report.check(unstacked,
                                "cue-trim envelope test: dragging attachTo left from a collapsed end spreads fade-out points evenly");
                        }
                    }
                    theTrackLibrary.getMixManager().removeMix(envTrimMixId);
                }
            }

            // --- 14e. An exported mix takes no marker edits (#222) ---
            //
            // Its timeline was read-only, but Alt+Click on the ruler added a marker, and clicking one offered Save and
            // Delete. Through the editor's handlers, as the ruler calls them.
            {
                MixId markedMixId{0};
                {
                    const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                    MixInfo markedMix{};
                    markedMix.name = "SelfTest Read-Only Markers";
                    if (!tracks.empty())
                    {
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(markedMix, rows))
                        {
                            markedMixId = markedMix.mixId;
                        }
                    }
                }
                auto &markers = theTrackLibrary.getTrackDatabase().getMixMarkerManager();
                MixMarker kept{};
                kept.mix_id = markedMixId;
                kept.position = std::chrono::milliseconds{1000};
                kept.comment = "kept";
                const bool setUp = markedMixId > 0 && markers.addMarker(kept).isOk() &&
                                   theTrackLibrary.getMixManager().setMixExported(markedMixId, "SelfTest Read-Only Export");
                const auto storedBefore = setUp ? markers.getMarkersForMix(markedMixId) : std::vector<MixMarker>{};
                report.check(setUp && storedBefore.size() == 1, "#222: an exported mix with one marker was created");
                if (setUp && storedBefore.size() == 1)
                {
                    using Editor = ui::MixEditorTestAccess;
                    auto *node = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(markedMixId)};
                    EnsureNodeIsReleased releaseNode{node};
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        ui::MixEditorTestAccess::loadMixNow(editor, node);
                        auto &modals = *juce::ModalComponentManager::getInstance();
                        const int modalBefore = modals.getNumModalComponents();
                        Editor::addMarker(editor, std::chrono::milliseconds{2000});
                        const int addDialogs = modals.getNumModalComponents() - modalBefore;
                        Editor::clickMarker(editor, storedBefore.front().marker_id);
                        const int clickDialogs = modals.getNumModalComponents() - modalBefore - addDialogs;
                        std::string clickButtons;
                        if (auto *dialog = dynamic_cast<juce::AlertWindow *>(modals.getModalComponent(0)); dialog != nullptr && clickDialogs == 1)
                        {
                            for (int i = 0; i < dialog->getNumButtons(); ++i)
                            {
                                clickButtons += (clickButtons.empty() ? "" : ",") + dialog->getButton(i)->getButtonText().toStdString();
                            }
                        }
                        // Every dialog closed as cancelled, and its callback run, before the editor goes.
                        for (int i = 0; i < 4 && modals.getNumModalComponents() > modalBefore; ++i)
                        {
                            modals.getModalComponent(0)->exitModalState(0);
                        }
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(100);
                        const auto storedAfter = markers.getMarkersForMix(markedMixId);
                        const bool unchanged = storedAfter.size() == 1 && storedAfter.front().comment == "kept";
                        report.check(addDialogs == 0 && clickDialogs == 1 && clickButtons == "Close" && unchanged,
                            std::format("#222: on an exported mix Alt+Click adds no marker and a marker opens without Save or Delete (add dialogs "
                                        "{}, expected 0; marker dialog buttons '{}', expected 'Close'; markers unchanged: {})",
                                addDialogs,
                                clickButtons,
                                unchanged));
                    }

                    // Exported while open: dialogs opened on the writable mix, then the mix is exported and each is
                    // submitted with its write. None may write. The editor is not refreshed: a batch export window closed
                    // early drops the completion that would refresh it, so what the database says has to be enough.
                    const bool movedBack = theTrackLibrary.getMixManager().moveBackToMixes(markedMixId);
                    auto *openNode = new MixNode{nullptr, theTrackLibrary.getMixManager().getMix(markedMixId)};
                    EnsureNodeIsReleased releaseOpenNode{openNode};
                    {
                        ui::MixEditorComponent editor;
                        editor.setSize(1200, 600);
                        ui::MixEditorTestAccess::loadMixNow(editor, openNode);
                        auto &modals = *juce::ModalComponentManager::getInstance();
                        const int modalBefore = modals.getNumModalComponents();
                        const auto markerId = storedBefore.front().marker_id;
                        Editor::clickMarker(editor, markerId); // submitted with Save
                        Editor::clickMarker(editor, markerId); // submitted with Delete
                        Editor::addMarker(editor, std::chrono::milliseconds{2000});
                        const int opened = modals.getNumModalComponents() - modalBefore;
                        // Topmost first: Add, then Delete, then Save.
                        auto *addDialog = dynamic_cast<juce::AlertWindow *>(modals.getModalComponent(0));
                        auto *deleteDialog = dynamic_cast<juce::AlertWindow *>(modals.getModalComponent(1));
                        auto *saveDialog = dynamic_cast<juce::AlertWindow *>(modals.getModalComponent(2));
                        const bool allOpen = opened == 3 && addDialog != nullptr && deleteDialog != nullptr && saveDialog != nullptr;
                        const bool exported = theTrackLibrary.getMixManager().setMixExported(markedMixId, "SelfTest Read-Only Export");
                        if (allOpen)
                        {
                            addDialog->getTextEditor("comment")->setText("added after export");
                            saveDialog->getTextEditor("comment")->setText("changed after export");
                            addDialog->exitModalState(1);
                            deleteDialog->exitModalState(2);
                            saveDialog->exitModalState(1);
                        }
                        for (int i = 0; i < 4 && modals.getNumModalComponents() > modalBefore; ++i)
                        {
                            modals.getModalComponent(0)->exitModalState(0);
                        }
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(100);
                        // And a new Alt+Click on the same, unrefreshed editor opens nothing.
                        const int modalBeforeLateAdd = modals.getNumModalComponents();
                        Editor::addMarker(editor, std::chrono::milliseconds{3000});
                        const int lateAddDialogs = modals.getNumModalComponents() - modalBeforeLateAdd;
                        for (int i = 0; i < 4 && modals.getNumModalComponents() > modalBeforeLateAdd; ++i)
                        {
                            modals.getModalComponent(0)->exitModalState(0);
                        }
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(100);
                        const auto storedAfter = markers.getMarkersForMix(markedMixId);
                        const bool unchanged = storedAfter.size() == 1 && storedAfter.front().comment == "kept";
                        report.check(movedBack && allOpen && exported && unchanged && lateAddDialogs == 0,
                            std::format("#222: a mix exported while its marker dialogs are open, without the editor being told, takes none of their "
                                        "Add, Save or Delete, nor a later Alt+Click (moved back: {}, dialogs open: {}, exported: {}; later add dialogs {}, "
                                        "expected 0; {} marker(s) after, first '{}', expected one 'kept')",
                                movedBack,
                                opened,
                                exported,
                                lateAddDialogs,
                                storedAfter.size(),
                                storedAfter.empty() ? std::string{} : storedAfter.front().comment));
                    }
                }
                if (markedMixId > 0)
                {
                    markers.deleteMarkersForMix(markedMixId);
                    theTrackLibrary.getMixManager().removeMix(markedMixId);
                }
            }

            // --- 14f. A batch export whose window is closed early still reports the mixes it exported (#223) ---
            //
            // Closing the progress window destroys the dialog, which cancels and joins its worker, and drops the
            // completion the worker queued for it. The mix the batch had already exported was then never refreshed
            // in the tree or an open editor. The per-mix notification does not go through the dialog. An exporter that
            // succeeds for the first mix and holds the second until it is cancelled.
            {
                struct GatedExporter final : audio::IMixExporter
                {
                    mutable std::atomic<int> calls{0};
                    mutable std::atomic<bool> secondRunning{false};
                    audio::ExportResult exportMixToFile(
                        MixId mixId, const audio::ActiveExportSettings &settings, audio::MixExporterProgressCallback progress) const override
                    {
                        if (calls.fetch_add(1) == 0)
                        {
                            // As MixExporter does for an audio file: the exporter records the mix, not the batch (#224).
                            auto result = audio::ExportResult::Success();
                            result.stateSaved = theTrackLibrary.getMixManager().setMixExported(mixId, settings.exportFolder);
                            return result;
                        }
                        secondRunning.store(true);
                        while (progress && progress(0.5f, "held"))
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds{1});
                        }
                        return audio::ExportResult::Failure("cancelled");
                    }
                };

                const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                std::vector<MixId> batchMixIds;
                for (const auto *name : {"SelfTest Batch Closed First", "SelfTest Batch Closed Second"})
                {
                    MixInfo mix{};
                    mix.name = name;
                    if (!tracks.empty())
                    {
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(mix, rows))
                        {
                            batchMixIds.push_back(mix.mixId);
                        }
                    }
                }
                report.check(batchMixIds.size() == 2, "#223: two mixes for a batch were created");
                if (batchMixIds.size() == 2)
                {
                    audio::ActiveExportSettings settings{};
                    settings.exportFolder = "SelfTest Batch Closed";
                    std::vector<IMixManager::ScheduledExport> batch;
                    for (const auto mixId : batchMixIds)
                    {
                        batch.push_back({theTrackLibrary.getMixManager().getMix(mixId), settings});
                    }
                    GatedExporter exporter;
                    std::atomic<int> notified{0};
                    std::atomic<int> completed{0};
                    bool secondSeen = false;
                    {
                        auto dialog = std::make_unique<ui::BatchExportProgressDialog>(
                            batch,
                            exporter,
                            [&completed](bool)
                            {
                                ++completed;
                            },
                            [&notified]
                            {
                                ++notified;
                            });
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
                        while (!exporter.secondRunning.load() && std::chrono::steady_clock::now() < deadline)
                        {
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(10);
                        }
                        secondSeen = exporter.secondRunning.load();
                        // What closing the window does to it.
                        dialog.reset();
                    }
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(200);
                    const bool firstExported = theTrackLibrary.getMixManager().isExported(batchMixIds[0]);
                    const bool secondExported = theTrackLibrary.getMixManager().isExported(batchMixIds[1]);
                    report.check(secondSeen && firstExported && !secondExported && notified.load() == 1,
                        std::format("#223: a batch closed while its second mix renders still reports the first as exported (second rendering: {}; "
                                    "exported: first {}, second {}; notified {} time(s), expected 1; completion ran {} time(s))",
                            secondSeen,
                            firstExported,
                            secondExported,
                            notified.load(),
                            completed.load()));

                    // The production exporter records the mix as exported itself, before it returns. A window closed
                    // in between cancels the batch while the mix is already recorded; the batch saw the cancel first
                    // and returned without a word. The second mix, unexported so far, through an exporter that records it
                    // and then holds until the cancel, and reports success.
                    struct RecordingExporter final : audio::IMixExporter
                    {
                        mutable std::atomic<bool> recorded{false};
                        audio::ExportResult exportMixToFile(
                            MixId mixId, const audio::ActiveExportSettings &settings, audio::MixExporterProgressCallback progress) const override
                        {
                            recorded.store(theTrackLibrary.getMixManager().setMixExported(mixId, settings.exportFolder));
                            while (progress && progress(1.0f, "recorded"))
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{1});
                            }
                            auto result = audio::ExportResult::Success();
                            result.stateSaved = recorded.load();
                            return result;
                        }
                    };
                    RecordingExporter recordingExporter;
                    std::atomic<int> notifiedRecorded{0};
                    bool recordedSeen = false;
                    {
                        auto dialog = std::make_unique<ui::BatchExportProgressDialog>(std::vector<IMixManager::ScheduledExport>{batch[1]},
                            recordingExporter,
                            nullptr,
                            [&notifiedRecorded]
                            {
                                ++notifiedRecorded;
                            });
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
                        while (!recordingExporter.recorded.load() && std::chrono::steady_clock::now() < deadline)
                        {
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(10);
                        }
                        recordedSeen = recordingExporter.recorded.load();
                        dialog.reset();
                    }
                    juce::MessageManager::getInstance()->runDispatchLoopUntil(200);
                    report.check(recordedSeen && theTrackLibrary.getMixManager().isExported(batchMixIds[1]) && notifiedRecorded.load() == 1,
                        std::format("#223: a batch closed after the exporter recorded its mix, before it returned, still reports it (recorded: {}; "
                                    "notified {} time(s), expected 1)",
                            recordedSeen,
                            notifiedRecorded.load()));
                }
                for (const auto mixId : batchMixIds)
                {
                    theTrackLibrary.getMixManager().removeMix(mixId);
                }
            }

            // --- 14g. A batch export writes no state of its own; the exporter does, and says whether it could (#224, #225) ---
            //
            // The batch used to mark every mix it exported, so a scheduled playlist (.m3u) export, which MixExporter
            // leaves editable on purpose, made the mix read-only (#224). And it cleared the scheduled entry and counted
            // success even when the exported state was not saved (#225). The real exporter throughout, each entry read
            // back from the queue as a batch gets it: a playlist; an audio file in an entry saved without a folder, as
            // older settings were; one with a folder; and one whose state write the database refuses, for a mix an
            // earlier export already marked.
            {
                struct Outcome
                {
                    bool queued{false};
                    bool completed{false};
                    bool succeeded{false};
                    bool fileWritten{false};
                    std::optional<std::string> exportFolder;
                    bool stillScheduled{false};
                    std::string status;
                    std::string resultText;
                    std::string describe() const
                    {
                        return std::format("queued: {}, completed: {}, succeeded: {}, file written: {}, export folder {}, still scheduled: {}, status '{}'",
                            queued,
                            completed,
                            succeeded,
                            fileWritten,
                            exportFolder.has_value() ? std::format("'{}'", *exportFolder) : std::string{"NULL"},
                            stillScheduled,
                            status);
                    }
                };
                const auto batchRoot = selfTestRoot / "timeline-batch";
                std::error_code batchEc;
                std::filesystem::remove_all(batchRoot, batchEc);
                std::filesystem::create_directories(batchRoot, batchEc);
                const audio::MixExporter realExporter{};
                // Runs whatever the queue holds for the mix through a real BatchExportProgressDialog.
                const auto runQueued = [&realExporter](MixId mixId)
                {
                    Outcome outcome;
                    std::vector<IMixManager::ScheduledExport> batch;
                    for (auto &entry : theTrackLibrary.getMixManager().getMixesScheduledForExport())
                    {
                        if (entry.mixInfo.mixId == mixId)
                        {
                            batch.push_back(std::move(entry));
                        }
                    }
                    outcome.queued = batch.size() == 1;
                    if (!outcome.queued)
                    {
                        return outcome;
                    }
                    const auto outputPath = batch.front().settings.outputPath;
                    std::atomic<int> completed{0};
                    std::atomic<bool> succeeded{false};
                    {
                        auto dialog = std::make_unique<ui::BatchExportProgressDialog>(
                            batch,
                            realExporter,
                            [&completed, &succeeded](bool success)
                            {
                                succeeded.store(success);
                                ++completed;
                            },
                            nullptr);
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
                        while (completed.load() == 0 && std::chrono::steady_clock::now() < deadline)
                        {
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(10);
                        }
                        // The summary the dialog shows when it is done: the one label that speaks of "mixes".
                        for (auto *child : dialog->getChildren())
                        {
                            if (const auto *label = dynamic_cast<juce::Label *>(child); label != nullptr && label->getText().contains("mixes"))
                            {
                                outcome.resultText = label->getText().toStdString();
                            }
                        }
                    }
                    const auto after = theTrackLibrary.getMixManager().getMix(mixId);
                    outcome.completed = completed.load() == 1;
                    outcome.succeeded = succeeded.load();
                    outcome.fileWritten = std::filesystem::exists(outputPath);
                    outcome.exportFolder = after.exportFolder;
                    outcome.stillScheduled = theTrackLibrary.getMixManager().getPendingExportSettings(mixId).has_value();
                    outcome.status = after.status;
                    return outcome;
                };
                const auto schedule = [&batchRoot](MixId mixId, const char *fileName, const char *exportFolder)
                {
                    audio::ActiveExportSettings settings{};
                    settings.outputPath = batchRoot / fileName;
                    settings.exportFolder = exportFolder;
                    return theTrackLibrary.getMixManager().setPendingExportSettings(mixId, settings);
                };
                const auto tracks = tracksUnder(theTrackLibrary.getTrackDatabase(), rootFolderId);
                std::vector<MixId> mixIds;
                for (const auto *name : {"SelfTest Batch Playlist",
                         "SelfTest Batch Folderless",
                         "SelfTest Batch Folder",
                         "SelfTest Batch Unsaved",
                         "SelfTest Batch Unscheduled",
                         "SelfTest Batch Removed"})
                {
                    MixInfo mix{};
                    mix.name = name;
                    if (!tracks.empty())
                    {
                        MixTrack row{};
                        row.trackId = tracks.begin()->second.trackId;
                        std::vector<MixTrack> rows{row};
                        if (theTrackLibrary.getMixManager().createOrUpdateMix(mix, rows))
                        {
                            mixIds.push_back(mix.mixId);
                        }
                    }
                }
                SqliteDatabase direct;
                const bool ready = mixIds.size() == 6 && !batchEc && direct.open(pathToString(theTrackLibrary.getDatabaseFilePath()));
                report.check(ready, "#224: six mixes, a folder and a second connection for batch exports were set up");
                if (ready)
                {
                    const bool playlistScheduled = schedule(mixIds[0], "batch-playlist.m3u", "SelfTest Batch Folder");
                    const auto playlist = runQueued(mixIds[0]);
                    report.check(playlistScheduled && playlist.queued && playlist.completed && playlist.succeeded && playlist.fileWritten &&
                                     !playlist.exportFolder.has_value() && playlist.status == "New" && !playlist.stillScheduled,
                        std::format("#224: a scheduled playlist export writes the playlist, leaves the mix editable, unschedules it and succeeds ({})",
                            playlist.describe()));

                    // Settings stored without an exportFolder key, as older entries were, which the reader takes as
                    // empty. Such an entry completes as a single export with the same settings does: the exporter sets
                    // the status and leaves the folder NULL, so the mix stays editable.
                    bool legacyScheduled = false;
                    {
                        SqliteStatement legacy{direct, "UPDATE Mixes SET pending_export_settings = json_object('outputPath', ?) WHERE mix_id = ?;"};
                        legacy.addParam(pathToString(batchRoot / "batch-folderless.wav"));
                        legacy.addParam(mixIds[1]);
                        legacyScheduled = legacy.execute();
                    }
                    const auto folderless = runQueued(mixIds[1]);
                    report.check(legacyScheduled && folderless.queued && folderless.completed && folderless.succeeded && folderless.fileWritten &&
                                     !folderless.exportFolder.has_value() && folderless.status == "Exported" && !folderless.stillScheduled,
                        std::format("#225: a queued audio export saved without a folder is marked Exported, stays editable, is unscheduled, and "
                                    "succeeds ({})",
                            folderless.describe()));

                    const bool folderScheduled = schedule(mixIds[2], "batch-folder.wav", "SelfTest Batch Folder");
                    const auto withFolder = runQueued(mixIds[2]);
                    report.check(folderScheduled && withFolder.queued && withFolder.completed && withFolder.succeeded && withFolder.fileWritten &&
                                     withFolder.exportFolder == std::optional<std::string>{"SelfTest Batch Folder"} && !withFolder.stillScheduled,
                        std::format(
                            "#225: a queued audio export with a folder is recorded by the exporter, unscheduled, and succeeds ({})", withFolder.describe()));

                    // Marked by an earlier export, so the mix reads as exported whatever this attempt does; then the
                    // database refuses this attempt's write of the exported state.
                    const bool markedBefore = theTrackLibrary.getMixManager().setMixExported(mixIds[3], "SelfTest Batch Earlier");
                    const bool unsavedScheduled = schedule(mixIds[3], "batch-unsaved.wav", "SelfTest Batch Folder");
                    const bool armed = direct.execute(std::format("CREATE TRIGGER selftest_refuse_export_state BEFORE UPDATE OF export_folder ON Mixes "
                                                                  "WHEN OLD.mix_id = {} BEGIN SELECT RAISE(ABORT, 'selftest refuses the export state'); END;",
                        mixIds[3]));
                    const auto unsaved = runQueued(mixIds[3]);
                    const bool disarmed = direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_export_state;");
                    report.check(markedBefore && unsavedScheduled && armed && disarmed && unsaved.queued && unsaved.completed && !unsaved.succeeded &&
                                     unsaved.fileWritten && unsaved.exportFolder == std::optional<std::string>{"SelfTest Batch Earlier"} &&
                                     unsaved.stillScheduled,
                        std::format("#225: an export whose state write the database refuses stays scheduled and counts as failed, even for a mix an "
                                    "earlier export marked (marked before: {}, trigger armed: {}, dropped: {}, {})",
                            markedBefore,
                            armed,
                            disarmed,
                            unsaved.describe()));

                    // Exported and recorded, but the database refuses to take it off the queue: the next batch would
                    // render it again and replace the file, so this one does not count as done (#227). Its recovery
                    // record is refused too, and the summary still says so.
                    const bool unscheduleScheduled = schedule(mixIds[4], "batch-unscheduled.wav", "SelfTest Batch Folder");
                    const bool recoveryArmed = direct.execute(std::format("CREATE TRIGGER selftest_refuse_recovery BEFORE INSERT ON MixRecovery "
                                                                          "WHEN NEW.mix_id = {} BEGIN SELECT RAISE(ABORT, 'selftest refuses the "
                                                                          "recovery record'); END;",
                        mixIds[4]));
                    const bool unscheduleArmed =
                        direct.execute(std::format("CREATE TRIGGER selftest_refuse_unschedule BEFORE UPDATE OF pending_export_settings ON Mixes "
                                                   "WHEN OLD.mix_id = {} AND NEW.pending_export_settings IS NULL BEGIN SELECT RAISE(ABORT, 'selftest "
                                                   "refuses the unscheduling'); END;",
                            mixIds[4]));
                    const auto unscheduled = runQueued(mixIds[4]);
                    const bool unscheduleDisarmed = direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_unschedule;") &&
                                                    direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_recovery;");
                    const bool recoveryReported = unscheduled.resultText.find("1 mix(es) exported without a recovery record") != std::string::npos;
                    report.check(unscheduleScheduled && unscheduleArmed && recoveryArmed && unscheduleDisarmed && recoveryReported && unscheduled.queued &&
                                     unscheduled.completed && !unscheduled.succeeded && unscheduled.fileWritten &&
                                     unscheduled.exportFolder == std::optional<std::string>{"SelfTest Batch Folder"} && unscheduled.stillScheduled,
                        std::format("#227: an export the database refuses to unschedule counts as failed, and its missing recovery record is "
                                    "still reported (triggers armed: {} {}, dropped: {}, {}; summary '{}')",
                            unscheduleArmed,
                            recoveryArmed,
                            unscheduleDisarmed,
                            unscheduled.describe(),
                            unscheduled.resultText));

                    // Removed from the queue by hand, through the scheduled-exports dialog, while the database refuses
                    // the clear: the log says the clear failed, not that the mix was unscheduled (#228).
                    const bool removeScheduled = schedule(mixIds[5], "batch-removed.wav", "SelfTest Batch Folder");
                    const bool removeArmed = direct.execute(std::format("CREATE TRIGGER selftest_refuse_remove BEFORE UPDATE OF pending_export_settings ON "
                                                                        "Mixes WHEN OLD.mix_id = {} AND NEW.pending_export_settings IS NULL BEGIN "
                                                                        "SELECT RAISE(ABORT, 'selftest refuses the removal'); END;",
                        mixIds[5]));
                    int removeRow = -1;
                    const auto queue = theTrackLibrary.getMixManager().getMixesScheduledForExport();
                    for (size_t i = 0; i < queue.size(); ++i)
                    {
                        if (queue[i].mixInfo.mixId == mixIds[5])
                        {
                            removeRow = static_cast<int>(i);
                        }
                    }
                    bool rowSelected = false;
                    bool removeClicked = false;
                    const auto previousLogger = spdlog::default_logger();
                    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(512);
                    auto captureSinks = previousLogger->sinks();
                    captureSinks.push_back(ring);
                    auto capture = std::make_shared<spdlog::logger>("selftest-capture", captureSinks.begin(), captureSinks.end());
                    capture->set_level(std::min(previousLogger->level(), spdlog::level::info));
                    spdlog::set_default_logger(capture);
                    {
                        ui::BatchExportDialog removeDialog{nullptr};
                        for (auto *child : removeDialog.getChildren())
                        {
                            if (auto *list = dynamic_cast<juce::ListBox *>(child); list != nullptr && removeRow >= 0)
                            {
                                list->selectRow(removeRow);
                                rowSelected = list->getSelectedRow() == removeRow;
                            }
                        }
                        for (auto *child : removeDialog.getChildren())
                        {
                            if (auto *button = dynamic_cast<juce::TextButton *>(child); button != nullptr && button->getButtonText() == "Remove" && rowSelected)
                            {
                                removeDialog.buttonClicked(button);
                                removeClicked = true;
                            }
                        }
                    }
                    spdlog::set_default_logger(previousLogger);
                    spdlog::drop("selftest-capture");
                    const bool removeDisarmed = direct.execute("DROP TRIGGER IF EXISTS selftest_refuse_remove;");
                    const auto removeLines = ring->last_formatted();
                    const auto logged = [&removeLines](std::string_view text)
                    {
                        return std::ranges::any_of(removeLines,
                            [text](const std::string &line)
                            {
                                return line.find(text) != std::string::npos && line.find("SelfTest Batch Removed") != std::string::npos;
                            });
                    };
                    const bool saidStays = logged("Could not unschedule");
                    const bool saidUnscheduled = logged("Unscheduled mix");
                    const bool stillQueued = theTrackLibrary.getMixManager().getPendingExportSettings(mixIds[5]).has_value();
                    report.check(
                        removeScheduled && removeArmed && removeDisarmed && rowSelected && removeClicked && stillQueued && saidStays && !saidUnscheduled,
                        std::format("#228: a Remove the database refuses logs that the clear failed, not that the mix was unscheduled (armed: {}, "
                                    "row {} selected: {}, clicked: {}, still queued: {}; logged 'could not': {}, 'unscheduled': {})",
                            removeArmed,
                            removeRow,
                            rowSelected,
                            removeClicked,
                            stillQueued,
                            saidStays,
                            saidUnscheduled));
                }
                for (const auto mixId : mixIds)
                {
                    theTrackLibrary.getMixManager().removeMix(mixId);
                }
                std::filesystem::remove_all(batchRoot, batchEc);
            }

            // --- 15. The process start is measurable, for the startup log lines (#73) ---
            {
                const auto first = millisecondsSinceProcessStart();
#if JUCE_WINDOWS
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
                const auto second = millisecondsSinceProcessStart();
                report.check(first.has_value() && second.has_value() && *first > 0 && *second >= *first + 15 && *second < 24LL * 3600 * 1000,
                    std::format("#73: the time since the process started is known and moves with the clock ({} ms, then {} ms)",
                        first.value_or(-1),
                        second.value_or(-1)));
#else
                report.check(!first.has_value(), "#73: where it is not implemented, the time since the process started is reported as unknown");
#endif
            }

            // Several checks above save every setting to the config file, so a preload value left changed by
            // loadMixNow would be written over the user's.
            const bool preloadAtEnd{config::theSettings.mixEditingSettings.preloadWaveformsOnMixOpen.get()};
            report.check(preloadAtEnd == preloadAtStart,
                std::format("the waveform preload setting is what it was when the suite started ({} -> {})", preloadAtStart, preloadAtEnd));

            writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
            spdlog::info("[SelfTest] Timeline test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

    } // namespace tests
} // namespace jucyaudio
