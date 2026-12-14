#include <Tests/SelfTestsCommon.h>

namespace jucyaudio
{
    namespace tests
    {
        int runMixRecoverySelfTest(const std::filesystem::path &selfTestRoot, const std::filesystem::path &databasePath)
        {
            Report report;
            // Its own library, separate from the scan suite's: this one deletes tracks and a mix as part
            // of what it asserts, and the two must not be able to disturb each other.
            const auto workRoot = selfTestRoot / "recovery-library";
            const auto exportPath = selfTestRoot / "recovery-export.wav";
            const auto resultsPath = selfTestRoot / "mixrecovery-results.txt";

            spdlog::info("[SelfTest] Starting mix recovery self test. Root: {}", pathToString(selfTestRoot));

            std::error_code ec;
            std::filesystem::remove_all(workRoot, ec);
            if (ec)
            {
                report.abort(std::format("Could not clear {}: {}", pathToString(workRoot), ec.message()));
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }
            std::filesystem::remove(exportPath, ec);

            const auto albumPath = workRoot / kAlbumFolder;
            std::filesystem::create_directories(albumPath, ec);
            if (ec)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(albumPath), ec.message()));
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }

            for (int i = 1; i <= kTrackCount; ++i)
            {
                const auto file = albumPath / std::format("rec{:02}.wav", i);
                if (!writeSilentWav(file, static_cast<uint32_t>(44100 * kFixtureDurationMs / 1000)))
                {
                    report.abort(std::format("Could not write the fixture {}", pathToString(file)));
                    writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                    return 1;
                }
            }

            auto &db = theTrackLibrary.getTrackDatabase();
            auto &mixManager = theTrackLibrary.getMixManager();

            if (!db.getLibraryRootManager().addRoot(pathToString(workRoot)).has_value())
            {
                report.abort("Could not add the recovery scratch library as a library root.");
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }

            const auto rootFolderId = db.getFolderDatabase().findOrCreateFolderByPath(workRoot);
            if (rootFolderId <= 0 || !runScan({rootFolderId}, false, report, "recovery fixture discovery"))
            {
                report.abort("Could not discover the recovery scratch library.");
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }

            const auto tracks = tracksUnder(db, rootFolderId);
            if (static_cast<int>(tracks.size()) != kTrackCount)
            {
                report.abort(std::format("Expected {} fixture tracks, found {}.", kTrackCount, tracks.size()));
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }

            // --- 1. A mix with settings worth losing ---

            // Non-default cue points and gain, so mix_data is something specific rather than an empty
            // shell. A verbatim-copy assertion against defaults would pass even if the copy were wrong.
            std::vector<MixTrack> mixTracks;
            std::vector<TrackId> orderedTrackIds;
            for (const auto &entry : tracks)
            {
                MixTrack mixTrack{};
                mixTrack.trackId = entry.second.trackId;
                mixTrack.orderInMix = static_cast<int>(mixTracks.size());
                mixTrack.cueStart = Duration_t{10 * (mixTrack.orderInMix + 1)};
                mixTrack.cueEnd = Duration_t{kFixtureDurationMs};
                mixTrack.gainAdjustment = 0.5f + (0.1f * static_cast<float>(mixTrack.orderInMix));
                orderedTrackIds.push_back(mixTrack.trackId);
                mixTracks.push_back(mixTrack);
            }

            MixInfo mixInfo{};
            mixInfo.name = "SelfTest Recovery Mix";
            mixInfo.totalDuration = Duration_t{kTrackCount * kFixtureDurationMs};
            if (!mixManager.createOrUpdateMix(mixInfo, mixTracks) || mixInfo.mixId <= 0)
            {
                report.abort("Could not create the recovery test mix.");
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }
            report.note(std::format("created mix {} with {} tracks", mixInfo.mixId, mixTracks.size()));

            const auto liveMixTracks = mixManager.getMixTracks(mixInfo.mixId);

            // --- 2. Export it for real, and check nothing complained ---

            audio::ActiveExportSettings settings{};
            settings.outputPath = exportPath;

            const audio::MixExporter exporter{};
            const auto exportResult = exporter.exportMixToFile(mixInfo.mixId, settings, nullptr);

            report.check(exportResult.success, "exporting the mix to WAV succeeds");
            report.check(exportResult.recoveryWarning.empty(),
                std::format("the export reports no recovery warning (got: '{}')", exportResult.recoveryWarning));
            report.check(std::filesystem::exists(exportPath, ec), "the WAV file was written");

            // --- 3. What was recorded matches what was exported ---

            std::vector<MixRecoveryEntry> recorded;
            report.check(mixManager.getRecoveryData(mixInfo.mixId, recorded).isOk(), "recovery data reads back without error");
            report.check(static_cast<int>(recorded.size()) == kTrackCount,
                std::format("{} recovery rows were written (found {})", kTrackCount, recorded.size()));

            // Asserted in its own right rather than used as a silent gate. It is a separate prerequisite,
            // and letting it skip the position and id checks would turn one failure into no failures.
            report.check(static_cast<int>(liveMixTracks.size()) == kTrackCount,
                std::format("the live mix still lists {} tracks (found {})", kTrackCount, liveMixTracks.size()));

            if (static_cast<int>(recorded.size()) == kTrackCount)
            {
                bool positionsOk = true;
                bool idsOk = true;
                for (size_t i = 0; i < recorded.size(); ++i)
                {
                    positionsOk = positionsOk && recorded[i].orderInMix == static_cast<int>(i) && recorded[i].mixId == mixInfo.mixId;
                    idsOk = idsOk && recorded[i].trackId == orderedTrackIds[i];
                }
                report.check(positionsOk, "recovery rows carry contiguous positions and the right mix id");
                report.check(idsOk, "recovery rows carry the same track ids, in the same order, as the mix");

                // Stored with the record rather than fetched from the live mix when needed. A playlist
                // whose tracks come from the record and whose length comes from the current mix would be
                // describing two different mixes at once.
                const bool durationOk = std::all_of(recorded.begin(),
                    recorded.end(),
                    [&mixInfo](const MixRecoveryEntry &entry)
                    {
                        return entry.mixTotalDuration == mixInfo.totalDuration;
                    });
                report.check(durationOk, "every recovery row remembers how long the whole mix was");
            }

            if (recorded.size() == liveMixTracks.size())
            {
                bool settingsOk = true;
                for (size_t i = 0; i < recorded.size(); ++i)
                {
                    MixTrack fromRecord{};
                    if (!recorded[i].mixData.empty())
                    {
                        try
                        {
                            json::parse(recorded[i].mixData).get_to(fromRecord);
                        }
                        catch (const std::exception &e)
                        {
                            report.note(std::format("recovery row {} has unparseable mix_data: {}", i, e.what()));
                            settingsOk = false;
                            continue;
                        }
                    }

                    const auto &live = liveMixTracks[i];
                    settingsOk = settingsOk && fromRecord.cueStart == live.cueStart && fromRecord.cueEnd == live.cueEnd &&
                                 fromRecord.attachFrom == live.attachFrom && fromRecord.attachTo == live.attachTo &&
                                 fromRecord.gainAdjustment == live.gainAdjustment && fromRecord.envelopePoints == live.envelopePoints;
                }
                report.check(settingsOk, "recorded mix_data round-trips to the same cue points, attach points, gain and envelope");
            }

            // --- 3b. mix_data is stored verbatim, not re-serialised ---

            {
                // An unknown field is staged directly into MixTracks, then the mix is exported again
                // through the public API. A capture that parsed and re-serialised on the way in would
                // drop the field, because to_json does not know about it; a verbatim copy keeps it.
                const auto injected = injectUnknownFieldIntoMixData(databasePath, mixInfo.mixId, 0);
                report.check(!injected.empty(), "an unknown JSON field could be staged into the live mix_data");

                if (!injected.empty())
                {
                    const auto reExport = exporter.exportMixToFile(mixInfo.mixId, settings, nullptr);
                    report.check(reExport.success && reExport.recoveryWarning.empty(),
                        std::format("re-exporting after the injection succeeds and records cleanly (warning: '{}')", reExport.recoveryWarning));

                    std::vector<MixRecoveryEntry> afterInjection;
                    std::ignore = mixManager.getRecoveryData(mixInfo.mixId, afterInjection);
                    report.check(!afterInjection.empty() && afterInjection.front().mixData == injected,
                        "mix_data was stored byte for byte, keeping a field the parser does not know");
                }
            }

            // Re-read: the record now describes the injected state, and later checks compare against it.
            recorded.clear();
            std::ignore = mixManager.getRecoveryData(mixInfo.mixId, recorded);

            // --- 3c. The companion m3u sits beside the audio and says what it should ---

            {
                const auto companionPath = audio::companionM3UPathFor(exportPath);

                report.check(std::filesystem::exists(companionPath, ec), "a companion m3u was written beside the audio file");
                // A stray temporary next to the real file looks like a half-written recovery artefact,
                // which is worse than none because someone would trust it.
                report.check(strayTempCount(companionPath.parent_path()) == 0, "no temporary was left behind");

                // Scoped so the handle is closed before the re-export below. Windows ReplaceFile refuses
                // to replace a file that anyone still has open, so a reader left dangling here makes the
                // production code look broken when it is behaving correctly.
                std::string text;
                {
                    std::ifstream in{companionPath, std::ios::binary};
                    text.assign(std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{});
                }

                report.check(text.starts_with("#EXTM3U\n"), "the companion starts with the standard header");
                for (const auto *tag :
                    {"#EXTMIX:", "#EXTMIXDURATION:", "# Total Duration: ", "# Duration: ", ", From Start: ", "#EXTINF:", "#JAALBUM:", "#JASTART:", "#JADURATION:", "#JASIZE:", "#JATRACKID:"})
                {
                    report.check(text.find(tag) != std::string::npos, std::format("the companion carries {}", tag));
                }

                // Presence is not enough. The application sets a global locale with thousands
                // separators, so a value that goes out through operator<< instead of std::format comes
                // out as "20,757" - present, well-formed to the eye, and parsed as 20 by anything
                // reading it as a number. Every field below is a bare integer by definition, so the
                // whole value up to the newline must be digits.
                for (const auto *tag : {"#EXTMIXDURATION:", "#JASTART:", "#JADURATION:", "#JASIZE:", "#JATRACKID:"})
                {
                    const std::string tagText{tag};
                    bool allNumeric = true;
                    std::string offender;
                    for (size_t at = text.find(tagText); at != std::string::npos; at = text.find(tagText, at + 1))
                    {
                        const auto valueAt = at + tagText.size();
                        const auto lineEnd = text.find('\n', valueAt);
                        auto value = text.substr(valueAt, lineEnd - valueAt);

                        // #JASTART alone may be negative, and one mix in the library is: its first
                        // track cues 482 ms before the file begins, so its audible content starts
                        // before the mix does. A sign is part of the number here; a comma is not.
                        if (tagText == "#JASTART:" && value.starts_with('-'))
                        {
                            value.erase(0, 1);
                        }

                        if (value.empty() || !std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
                        {
                            allNumeric = false;
                            offender = value;
                            break;
                        }
                    }
                    report.check(allNumeric, std::format("every {} value is digits only (found \"{}\")", tag, offender));
                }

                // One #EXTINF per track, so nothing was dropped or duplicated.
                size_t extinfCount = 0;
                for (size_t at = text.find("#EXTINF:"); at != std::string::npos; at = text.find("#EXTINF:", at + 1))
                {
                    ++extinfCount;
                }
                report.check(extinfCount == static_cast<size_t>(kTrackCount),
                    std::format("the companion lists {} tracks (found {})", kTrackCount, extinfCount));

                // Written binary, so the bytes are the bytes: no CRLF translation on the way out.
                report.check(text.find("\r\n") == std::string::npos, "the companion has no CRLF - it was written as raw bytes");

                // Re-export replaces it rather than appending to or corrupting it. The result is checked
                // rather than discarded: a failed export would leave the previous file untouched, so the
                // size comparison below would pass while proving nothing.
                const auto sizeBefore = std::filesystem::file_size(companionPath, ec);
                const auto replaceExport = exporter.exportMixToFile(mixInfo.mixId, settings, nullptr);
                report.check(replaceExport.success && replaceExport.recoveryWarning.empty(),
                    std::format("the replacement re-export succeeds and records cleanly (warning: '{}')", replaceExport.recoveryWarning));

                // Only meaningful because the export above was asserted to have succeeded: a failed
                // replacement leaves the previous file untouched, so this comparison would pass while
                // proving the opposite of what it claims.
                const auto sizeAfter = std::filesystem::file_size(companionPath, ec);
                report.check(sizeBefore == sizeAfter, "re-exporting replaces the companion rather than growing it");
                report.check(strayTempCount(companionPath.parent_path()) == 0, "re-exporting leaves no temporary behind either");
            }

            // That export captured again, so the rows carry a fresh capturedAt. Everything below compares
            // against `recorded` to prove nothing changed it, so it has to describe the state as of now -
            // otherwise those checks would be comparing against a record this test itself superseded.
            recorded.clear();
            report.check(mixManager.getRecoveryData(mixInfo.mixId, recorded).isOk(), "the record re-reads after the replacement export");
            report.check(static_cast<int>(recorded.size()) == kTrackCount,
                std::format("the record still has {} rows after re-export (found {})", kTrackCount, recorded.size()));

            // --- 3d. A record from before the mix length was stored ---

            {
                // Rows written under v27 have no total_duration, and the migration correctly leaves them
                // NULL. Staged here the same way the unknown JSON field was, because nothing reachable
                // through the public interfaces can produce a NULL any more.
                //
                // The failure this guards against is a confident nought: reading NULL as zero and then
                // printing #EXTMIXDURATION:0 would tell a reader that a two-hour mix is empty.
                const bool nulled = setRecoveryDurationToNull(databasePath, mixInfo.mixId);
                report.check(nulled, "a v27-style row with no recorded mix length could be staged");

                if (nulled)
                {
                    std::vector<MixRecoveryEntry> legacy;
                    report.check(mixManager.getRecoveryData(mixInfo.mixId, legacy).isOk(), "a record with no mix length still reads");
                    report.check(!legacy.empty() && !legacy.front().mixTotalDuration.has_value(),
                        "an unrecorded mix length reads back as unknown, not as zero");

                    if (!legacy.empty())
                    {
                        const auto legacyPath = selfTestRoot / "legacy-duration.m3u";
                        report.check(audio::writeMixRecoveryM3U(legacyPath, legacy, legacy.front().mixTotalDuration).empty(),
                            "a playlist can still be written from a record with no mix length");

                        std::string legacyText;
                        {
                            std::ifstream in{legacyPath, std::ios::binary};
                            legacyText.assign(std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{});
                        }
                        report.check(legacyText.find("#EXTMIXDURATION") == std::string::npos,
                            "the playlist omits the duration line rather than claiming zero");
                        report.check(legacyText.find("#EXTINF:") != std::string::npos, "the playlist is otherwise complete");
                    }
                }
            }

            // Put the mix back the way it was, so the checks below compare against a full record.
            {
                const auto reExport = exporter.exportMixToFile(mixInfo.mixId, settings, nullptr);
                report.check(reExport.success && reExport.recoveryWarning.empty(), "re-exporting restores a record with a known mix length");
                recorded.clear();
                std::ignore = mixManager.getRecoveryData(mixInfo.mixId, recorded);
            }

            // --- 4. A capture that does not match what was rendered is refused ---

            {
                auto doctored = liveMixTracks;
                if (!doctored.empty())
                {
                    doctored.front().cueStart += Duration_t{500};
                }

                MixRecoveryCapture capture;
                const auto captureResult = mixManager.captureRecoveryData(mixInfo.mixId, capture, &doctored);
                report.check(captureResult.isOk(), "a mismatched capture completes without error");
                report.check(!capture.captured, "a capture is refused when the mix no longer matches what was rendered");
                report.note(std::format("refusal said: {}", capture.skipReason));

                std::vector<MixRecoveryEntry> afterRefusal;
                std::ignore = mixManager.getRecoveryData(mixInfo.mixId, afterRefusal);
                // Every field, not just the count: a rewrite producing the same number of rows would slip
                // past a size check. capturedAt alone would catch it, since it is stamped afresh on every
                // capture, but comparing the lot costs nothing and says what is meant.
                report.check(sameRecord(recorded, afterRefusal), "a refused capture leaves the previous record identical, field for field");
            }

            // --- 5. Losing a track: the record survives, and cannot be overwritten by the damage ---

            // Deleting the track cascades its MixTracks row away, which is the exact damage that started
            // all of this. It leaves a gap in order_in_mix, because nothing renumbers on this path.
            const auto victimId = orderedTrackIds.front();
            if (!db.removeTracks({victimId}).isOk())
            {
                report.abort(std::format("Could not delete track {} to simulate the damage.", victimId));
                writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
                return 1;
            }
            report.note(std::format("deleted track {} from the library", victimId));

            report.check(mixManager.getMixTracks(mixInfo.mixId).size() == static_cast<size_t>(kTrackCount - 1),
                "deleting a track cascades its row out of the mix");

            std::vector<MixRecoveryEntry> afterTrackDelete;
            report.check(mixManager.getRecoveryData(mixInfo.mixId, afterTrackDelete).isOk(), "recovery data still reads after a track was deleted");
            report.check(sameRecord(recorded, afterTrackDelete),
                std::format("the recovery record survives the deletion of its tracks unchanged (expected {} rows, found {})",
                    recorded.size(),
                    afterTrackDelete.size()));

            {
                MixRecoveryCapture capture;
                const auto captureResult = mixManager.captureRecoveryData(mixInfo.mixId, capture);
                report.check(captureResult.isOk(), "capturing a damaged mix completes without error");
                report.check(!capture.captured, "a damaged mix is refused rather than captured");
                report.note(std::format("refusal said: {}", capture.skipReason));

                std::vector<MixRecoveryEntry> afterRefusal;
                std::ignore = mixManager.getRecoveryData(mixInfo.mixId, afterRefusal);
                report.check(sameRecord(recorded, afterRefusal),
                    "the complete record survives the damaged mix unchanged, field for field - this is the whole point");
            }

            // --- 5b. A damaged mix may be recorded as partial, but never over a good record ---
            //
            // The mixes this exists for lost rows before recovery data existed, and their missing
            // tracks are in no surviving backup. Refusing them forever left the mixes most at risk
            // as the only ones with nothing written down at all.
            //
            // The order of these two checks is the point. Allowing a partial capture must not weaken
            // the rule it sits next to: a mix that has already lost tracks must not be able to
            // overwrite a complete description of itself with a shorter one.
            {
                MixRecoveryCapture overwrite;
                const auto blocked = mixManager.captureRecoveryData(mixInfo.mixId, overwrite, nullptr, RecoveryCaptureMode::AllowIncomplete);
                report.check(blocked.isOk(), "a partial capture over an existing record completes without error");
                report.check(!overwrite.captured, "a partial capture is refused when a complete record already exists");
                report.note(std::format("refusal said: {}", overwrite.skipReason));

                std::vector<MixRecoveryEntry> stillThere;
                std::ignore = mixManager.getRecoveryData(mixInfo.mixId, stillThere);
                report.check(sameRecord(recorded, stillThere), "the complete record is untouched by the refused partial capture");

                // With no record in the way, the same mix records what survives.
                report.check(clearRecoveryData(databasePath, mixInfo.mixId), "the record could be cleared to leave the mix unprotected");

                // A second deletion, from the middle of what is left. The first victim was the track
                // at position 0, so the survivors run 1, 2, 3 - a gap at the front only, which never
                // falls between two recorded tracks. Removing the one at position 2 leaves 1 and 3,
                // and a hole between two rows that are both in the record is what the playlist note
                // below has to describe.
                report.check(db.removeTracks({orderedTrackIds[2]}).isOk(), "a second track could be deleted, from the middle");

                MixRecoveryCapture partial;
                const auto partialResult = mixManager.captureRecoveryData(mixInfo.mixId, partial, nullptr, RecoveryCaptureMode::AllowIncomplete);
                report.check(partialResult.isOk() && partial.captured, "a damaged mix with no record is captured when partial records are allowed");
                report.check(partial.incomplete, "the capture reports itself as partial");
                report.check(partial.entries.size() == static_cast<size_t>(kTrackCount - 2),
                    std::format("it records the {} rows that survived (recorded {})", kTrackCount - 2, partial.entries.size()));

                std::vector<MixRecoveryEntry> partialRead;
                report.check(mixManager.getRecoveryData(mixInfo.mixId, partialRead).isOk(), "the partial record reads back");
                report.check(!partialRead.empty() && std::none_of(partialRead.begin(),
                                                        partialRead.end(),
                                                        [](const MixRecoveryEntry &entry) { return entry.isComplete; }),
                    "every row of it is marked incomplete, so nothing reading it can mistake it for the whole mix");

                // Both positions, because they are different things and only one of them can be
                // reconstructed later. The record position is where the row sits here; the source
                // position is where the mix said the track was, and the jumps in it are the only
                // surviving evidence of what went missing and whereabouts.
                bool recordPositionsRun = !partialRead.empty();
                for (size_t i = 0; recordPositionsRun && i < partialRead.size(); ++i)
                {
                    recordPositionsRun = partialRead[i].orderInMix == static_cast<int>(i);
                }
                report.check(recordPositionsRun, "the record positions run 0..N-1");

                // Positions 0 and 2 were deleted, so the survivors sat at 1 and 3 in the mix. Both
                // gaps have to still be visible in the record: one before the first survivor, one
                // between the two.
                std::vector<int> sourcePositions;
                for (const auto &entry : partialRead)
                {
                    sourcePositions.push_back(entry.sourceOrderInMix.value_or(-1));
                }
                report.check(sourcePositions == std::vector<int>{1, 3},
                    std::format("the mix's own positions are kept, gaps and all (found {})", idsToText(sourcePositions)));

                // And the artefact meant to be read by a person says so too.
                //
                // Guarded, because front() on an empty vector is undefined behaviour and a test that
                // crashes is worse than one that fails: the run dies here and every check after this
                // point goes unreported, including the export refusal below.
                if (!partialRead.empty())
                {
                    const auto partialPath = selfTestRoot / "partial-record.m3u";
                    report.check(audio::writeMixRecoveryM3U(partialPath, partialRead, partialRead.front().mixTotalDuration).empty(),
                        "a playlist can be written from a partial record");

                    std::ifstream in{partialPath, std::ios::binary};
                    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
                    report.check(text.find("#EXTMIXINCOMPLETE:1") != std::string::npos, "the playlist declares itself incomplete");
                    report.check(text.find("WARNING") != std::string::npos, "and says so in words, for whoever opens it in an editor");

                    // The point of keeping the source positions: not "a track is missing" but where.
                    // Both holes, and by exact range - a substring that only proves some annotation
                    // exists would pass with one of the two missing, and the leading one is precisely
                    // the one a neighbour comparison cannot see.
                    report.check(text.find("1 track(s) missing here, at position(s) 0..0") != std::string::npos,
                        "the playlist names the hole before the first surviving track");
                    report.check(text.find("1 track(s) missing here, at position(s) 2..2") != std::string::npos,
                        "and the hole between the two surviving tracks");
                }

                // An export must never carry a partial record, whatever mode is asked for: the audio
                // file is finished, and a record beside it claims to list what is in it.
                const auto rendered = mixManager.getMixTracks(mixInfo.mixId);
                MixRecoveryCapture exportAttempt;
                const auto exportResult =
                    mixManager.captureRecoveryData(mixInfo.mixId, exportAttempt, &rendered, RecoveryCaptureMode::AllowIncomplete);
                report.check(exportResult.isOk(), "an export-time partial capture completes without error");
                report.check(!exportAttempt.captured, "a partial record is refused against a rendered export even when partials are allowed");
            }

            // --- 5c. A damaged mix can also hold two rows at the same position ---
            //
            // MixRecovery keys on (mix_id, order_in_mix); MixTracks does not, so a mix that lost rows
            // may also have repeats. Copying those positions across fails on the primary key, which
            // is exactly what happened to two mixes on the first real run of this. The record
            // renumbers instead: order_in_mix is the position within the record, which for an intact
            // mix it always was.
            {
                report.check(clearRecoveryData(databasePath, mixInfo.mixId), "the record could be cleared again");

                const auto before = mixManager.getMixTracks(mixInfo.mixId);
                report.check(before.size() >= 2, "the damaged mix still has rows to duplicate a position with");
                if (before.size() >= 2)
                {
                    report.check(duplicateOrderInMix(databasePath, mixInfo.mixId, before.back().orderInMix, before.front().orderInMix),
                        "two rows could be put at the same position");

                    MixRecoveryCapture repeated;
                    const auto repeatedResult =
                        mixManager.captureRecoveryData(mixInfo.mixId, repeated, nullptr, RecoveryCaptureMode::AllowIncomplete);
                    report.check(repeatedResult.isOk(), std::format("capturing a mix with a repeated position succeeds (said: '{}')", repeatedResult.errorMessage));
                    report.check(repeated.captured, "and it is captured rather than refused");
                    report.check(repeated.entries.size() == before.size(),
                        std::format("every surviving row is recorded ({} of {})", repeated.entries.size(), before.size()));

                    std::vector<MixRecoveryEntry> repeatedRead;
                    report.check(mixManager.getRecoveryData(mixInfo.mixId, repeatedRead).isOk(), "the record reads back");
                    bool numbered = repeatedRead.size() == before.size();
                    for (size_t i = 0; numbered && i < repeatedRead.size(); ++i)
                    {
                        numbered = repeatedRead[i].orderInMix == static_cast<int>(i);
                    }
                    report.check(numbered, "the recorded positions run 0..N-1, whatever the mix had stored");

                    // And the positions the mix held - including the repeat - are still there.
                    std::vector<int> heldPositions;
                    for (const auto &entry : repeatedRead)
                    {
                        heldPositions.push_back(entry.sourceOrderInMix.value_or(-1));
                    }
                    std::vector<int> expectedHeld;
                    for (const auto &row : before)
                    {
                        expectedHeld.push_back(row.orderInMix);
                    }
                    expectedHeld.back() = before.front().orderInMix; // the row that was moved on top
                    std::sort(expectedHeld.begin(), expectedHeld.end());
                    std::sort(heldPositions.begin(), heldPositions.end());
                    report.check(heldPositions == expectedHeld,
                        std::format("the duplicated source positions survive the renumbering (found {})", idsToText(heldPositions)));
                }
            }

            // --- 6. Deleting the mix does take its record with it ---

            report.check(mixManager.removeMix(mixInfo.mixId), "the test mix can be deleted");

            std::vector<MixRecoveryEntry> afterMixDelete;
            report.check(mixManager.getRecoveryData(mixInfo.mixId, afterMixDelete).isOk(), "recovery data reads without error after the mix was deleted");
            report.check(afterMixDelete.empty(), "deleting the mix removes its recovery rows");

            // --- 7. What the writer is allowed to overwrite ---
            //
            // Export-time writing replaces: the audio has just been rendered and the playlist beside
            // it has to describe that render. The maintenance pass must not, because the file it would
            // replace may be one somebody has been writing notes on while rebuilding a mix.
            {
                const auto occupied = selfTestRoot / "occupied.m3u";

                const std::string staged{"notes I made while putting this mix back together\nsecond line\n"};
                {
                    std::ofstream existing{occupied, std::ios::binary | std::ios::trunc};
                    existing << staged;
                }

                std::vector<MixRecoveryEntry> rows;
                std::ignore = mixManager.getRecoveryData(mixInfo.mixId, rows);
                if (rows.empty())
                {
                    // The mix was deleted just above, so build the one row this needs by hand.
                    MixRecoveryEntry entry;
                    entry.mixName = "a mix";
                    entry.filename = "track.mp3";
                    entry.folderPath = "D:\\music";
                    entry.duration = Duration_t{1000};
                    rows.push_back(entry);
                }

                bool existed = false;
                const auto refused = audio::writeMixRecoveryM3U(occupied, rows, std::nullopt, audio::M3UWriteMode::NeverReplace, &existed);
                // Every check below carries this, rather than relying on the ones above it. report.check
                // records a result; it does not stop the run, so a later line saying "and ..." is not
                // conditional on the earlier ones having held. Without it, each of them is separately true
                // of a writer that did nothing at all.
                const bool refusedCorrectly{refused.empty() && existed};
                report.check(refused.empty(), std::format("NeverReplace over an existing file is not an error (said: '{}')", refused));
                report.check(existed, "and it reports that the name was taken");

                {
                    std::ifstream in{occupied, std::ios::binary};
                    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
                    // The whole file, byte for byte. A prefix check passes for a writer that appended
                    // to it, or replaced everything after the first line - which is not "untouched".
                    report.check(refusedCorrectly && text == staged, "the file that was there is untouched, byte for byte - this is the whole point");
                }

                // No leftovers: a temporary beside it is a second name for whatever was published,
                // and the next thing to open that name truncates the file it points at.
                report.check(refusedCorrectly && strayTempCount(selfTestRoot) == 0, "and no temporary was left beside it");

                // A free name is claimed normally.
                const auto freeName = selfTestRoot / "unoccupied.m3u";
                existed = true;
                const auto written = audio::writeMixRecoveryM3U(freeName, rows, std::nullopt, audio::M3UWriteMode::NeverReplace, &existed);
                const bool published{written.empty() && !existed && std::filesystem::exists(freeName, ec)};
                report.check(written.empty() && !existed, "NeverReplace writes when the name is free");
                report.check(std::filesystem::exists(freeName, ec), "and the file is there afterwards");

                // This is the branch that publishes by hard link, so the temporary is a second name for
                // the file that was just published and has to be gone.
                //
                // !existed belongs in the gate as much as the rest: the already-there fast path also
                // returns no error, leaves the file in place and creates no temporary, so without it this
                // is green for a writer that took the branch this check is not about.
                report.check(published && strayTempCount(selfTestRoot) == 0, "and the temporary that became its second name is unlinked");

                // A name that is taken by something other than a usable file is a different answer from
                // "there is already a playlist here": no playlist can be written for that mix at all, so
                // it must be a failure rather than a quiet nothing-to-do.
                const auto blocked = selfTestRoot / "blocked.m3u";
                std::filesystem::create_directories(blocked, ec);
                report.check(std::filesystem::is_directory(blocked, ec), "a directory could be put where a playlist would go");
                report.check(audio::mixRecoveryM3UTargetState(blocked) == audio::M3UTargetState::Blocked,
                    "a directory under a playlist name reads as blocked, not as a playlist");

                existed = true;
                const auto refusedBlocked = audio::writeMixRecoveryM3U(blocked, rows, std::nullopt, audio::M3UWriteMode::NeverReplace, &existed);
                report.check(!refusedBlocked.empty(), "writing to a blocked name is an error, not a silent success");
                report.check(!existed, "and it is not reported as an ordinary already-there");

                report.check(audio::mixRecoveryM3UTargetState(freeName) == audio::M3UTargetState::HoldsFile,
                    "the playlist just written reads as a usable file");
                report.check(audio::mixRecoveryM3UTargetState(selfTestRoot / "never-written.m3u") == audio::M3UTargetState::Free,
                    "and a name nothing occupies reads as free");

                // Replace mode still replaces, which is what an export needs.
                const auto replaced = audio::writeMixRecoveryM3U(occupied, rows, std::nullopt, audio::M3UWriteMode::ReplaceExisting);
                report.check(replaced.empty(), "ReplaceExisting still replaces");
                {
                    std::ifstream in{occupied, std::ios::binary};
                    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
                    report.check(text.starts_with("#EXTM3U"), "and the replacement really is the playlist");
                }
            }

            // --- A track that comes back goes back into the mix it was recorded in (#35) ---
            //
            // Deleting a track deletes its MixTracks rows. Its file returning makes it a new row with a new id,
            // which no mix refers to. Every scan now goes through the MixRecovery records and puts such a track
            // back - matched by filename, size and folder, and only if it was added after the record was
            // captured - after the nearest earlier entry of the record that the mix still holds. Each original
            // row carries its own cue start, so the order of the mix can be read from those alone.
            {
                // Offline tracks shown for the whole fixture, as elsewhere in this file: the offline filter reads a
                // temp table that only the library-root machinery builds, and this scratch library has no roots. The
                // scan's own scope query goes through the same filter.
                const auto offlineShownBefore = config::theSettings.uiSettings.showOfflineTracks.get();
                config::theSettings.uiSettings.showOfflineTracks.set(true);

                const auto returnRoot = selfTestRoot / "mixrecovery-returns";
                const auto returnDb = returnRoot / "jucyaudio.db";
                std::error_code returnEc;
                std::filesystem::remove_all(returnRoot, returnEc);
                std::filesystem::create_directories(returnRoot / "music", returnEc);
                std::filesystem::create_directories(returnRoot / "elsewhere", returnEc);
                const auto file = [&returnRoot](int n, const char *folder = "music")
                {
                    return returnRoot / folder / std::format("t{}.wav", n);
                };
                bool written = true;
                for (int n = 1; n <= 4; ++n)
                {
                    written = written && writeSilentWav(file(n), 44100);
                }

                SqliteTrackDatabase returns;
                const bool connected = written && returns.connect(returnDb).isOk();
                const auto rootId = connected ? returns.getFolderDatabase().findOrCreateFolderByPath(returnRoot) : FolderId{-1};
                std::atomic<bool> neverCancel{false};
                const auto scan = [&returns, rootId, &neverCancel]()
                {
                    TrackScanner scanner{returns};
                    return scanner.scan({rootId}, false, true, nullptr, nullptr, &neverCancel);
                };
                const auto cueOrder = [&returns](MixId mixId)
                {
                    std::vector<int64_t> cues;
                    for (const auto &track : returns.getMixManager().getMixTracks(mixId))
                    {
                        cues.push_back(track.cueStart.count());
                    }
                    return cues;
                };
                const auto describe = [](const std::vector<int64_t> &cues)
                {
                    std::string text;
                    for (const auto cue : cues)
                    {
                        text += std::format("{}{}", text.empty() ? "" : " ", cue);
                    }
                    return text;
                };

                const bool scanned = rootId > 0 && scan();
                const auto musicId = scanned ? returns.getFolderDatabase().findOrCreateFolderByPath(returnRoot / "music") : FolderId{-1};
                std::vector<TrackInfo> found;
                if (musicId > 0)
                {
                    TrackQueryArgs args{};
                    args.folderIds = {musicId};
                    found = returns.getTracks(args);
                    std::sort(found.begin(),
                        found.end(),
                        [](const TrackInfo &a, const TrackInfo &b)
                        {
                            return a.filename < b.filename;
                        });
                }
                report.check(found.size() == 4, std::format("#35: four tracks were scanned into a scratch library ({})", found.size()));

                if (found.size() == 4)
                {
                    auto &mixes = returns.getMixManager();
                    std::vector<MixTrack> rows;
                    for (int i = 0; i < 4; ++i)
                    {
                        MixTrack row{};
                        row.trackId = found[static_cast<size_t>(i)].trackId;
                        row.orderInMix = i;
                        row.cueStart = Duration_t{11 * (i + 1)};
                        row.cueEnd = Duration_t{900};
                        rows.push_back(row);
                    }
                    MixInfo mix{};
                    mix.name = "Returns";
                    const bool created = mixes.createOrUpdateMix(mix, rows) && mix.mixId > 0;
                    MixRecoveryCapture capture{};
                    const bool captured = created && mixes.captureRecoveryData(mix.mixId, capture).isOk() && capture.captured;
                    report.check(captured, "#35: a four-track mix was created and recorded");

                    // date_added is stored to the millisecond and compared against captured_at with '>': a track
                    // inserted in the same millisecond as the capture would not count as having come back.
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});

                    // t2 and t3 are deleted from disk, and the scan deletes their rows - and with them their
                    // places in the mix, leaving t1 at position 0 and t4 at 3: deleting renumbers nothing.
                    std::filesystem::remove(file(2), returnEc);
                    std::filesystem::remove(file(3), returnEc);
                    const bool removedScan = captured && scan();
                    report.check(removedScan && cueOrder(mix.mixId) == std::vector<int64_t>{11, 44},
                        std::format("#35: deleting two files took them out of the mix ({})", describe(cueOrder(mix.mixId))));

                    // A file with t3's name and size turns up in another folder. Not the file the record describes,
                    // as far as anyone can tell, so it is not attached.
                    writeSilentWav(file(3, "elsewhere"), 44100);
                    report.check(scan(), "#35: the scan that finds a t3.wav in another folder succeeds");
                    report.check(cueOrder(mix.mixId) == std::vector<int64_t>{11, 44},
                        std::format("#35: and a file of the same name and size in another folder is not put into the mix ({})", describe(cueOrder(mix.mixId))));

                    // Moved to where the record says it was. The scan keeps its row (a move), and the row is newer
                    // than the record, so it goes back - into the slot it had, 2, which is still free and between t1
                    // at 0 and t4 at 3. Then the mix is numbered contiguously again.
                    std::filesystem::rename(file(3, "elsewhere"), file(3), returnEc);
                    report.check(!returnEc && scan(), "#35: the scan that finds it moved into the recorded folder succeeds");
                    report.check(cueOrder(mix.mixId) == std::vector<int64_t>{11, 33, 44},
                        std::format("#35: then t3 is back, with its own settings, after the nearest earlier track the mix still has ({})",
                            describe(cueOrder(mix.mixId))));
                    std::vector<int> positions;
                    for (const auto &track : mixes.getMixTracks(mix.mixId))
                    {
                        positions.push_back(track.orderInMix);
                    }
                    report.check(positions == std::vector<int>{0, 1, 2}, "#35: and the mix is numbered 0, 1, 2 again");

                    // Still missing t2, so it must not be recorded as whole - which would replace the record that still
                    // knows t2. The record itself says so: t2 is in neither the mix nor the library.
                    MixRecoveryCapture stillDamaged{};
                    const bool askedToCapture = mixes.captureRecoveryData(mix.mixId, stillDamaged).isOk();
                    report.check(askedToCapture && !stillDamaged.captured,
                        std::format("#35: so a mix that got only some tracks back is still refused as a whole record ({})", stillDamaged.skipReason));

                    // Then the mix is edited: t4 moves to the front.
                    const bool edited = mixes.reorderTrackInMix(mix.mixId, 2, 0);
                    report.check(edited && cueOrder(mix.mixId) == std::vector<int64_t>{44, 11, 33},
                        std::format("#35: the mix is edited afterwards ({})", describe(cueOrder(mix.mixId))));

                    // t2 comes back, and the scan that inserts it stops before the restore, which is what a
                    // cancelled scan leaves behind: the row, and a mix still without it.
                    writeSilentWav(file(2), 44100);
                    TrackInfo returned{};
                    returned.trackId = -1;
                    returned.folderId = musicId;
                    returned.filename = "t2.wav";
                    returned.filesize_bytes = static_cast<int64_t>(std::filesystem::file_size(file(2), returnEc));
                    returned.date_added = std::chrono::system_clock::now();
                    returned.last_scanned = returned.date_added;
                    report.check(returns.saveTrackInfo(returned).isOk() && returned.trackId > 0, "#35: t2's row is back, as a cancelled scan would leave it");

                    // Back in the library but not yet in the mix: recording the mix now would forget the entry the next
                    // scan is about to restore.
                    MixRecoveryCapture beforeRetry{};
                    const bool askedBeforeRetry = mixes.captureRecoveryData(mix.mixId, beforeRetry).isOk();
                    report.check(askedBeforeRetry && !beforeRetry.captured,
                        std::format("#82: a mix whose returned track is waiting to be restored is refused as a whole record ({})", beforeRetry.skipReason));

                    // A read that fails is a failure, and the mix is left as it was. Tracks is hidden, so the
                    // restore cannot tell which files the mix holds.
                    const auto hideTracks = [&returnDb](bool hide)
                    {
                        SqliteDatabase saboteur;
                        return saboteur.open(pathToString(returnDb)) && saboteur.execute("PRAGMA legacy_alter_table=ON;") &&
                               saboteur.execute(hide ? "ALTER TABLE Tracks RENAME TO Tracks_hidden;" : "ALTER TABLE Tracks_hidden RENAME TO Tracks;");
                    };
                    if (hideTracks(true))
                    {
                        int duringFailure = -1;
                        const auto failed = mixes.restoreReturnedTracks(duringFailure);
                        const bool putBack = hideTracks(false);
                        report.check(!failed.isOk(), std::format("#35: a restore that cannot read the tracks says so (said: '{}')", failed.errorMessage));
                        report.check(putBack && cueOrder(mix.mixId) == std::vector<int64_t>{44, 11, 33},
                            std::format("#35: and leaves the mix as it was ({})", describe(cueOrder(mix.mixId))));
                    }
                    else
                    {
                        report.check(false, "#35: the Tracks table could be hidden");
                    }

                    // The next scan inserts nothing - the row is there - and still puts t2 back, after t1 wherever
                    // the edit has put t1.
                    report.check(scan(), "#35: the next scan succeeds");
                    report.check(cueOrder(mix.mixId) == std::vector<int64_t>{44, 11, 22, 33},
                        std::format("#35: and makes good what the cancelled one did not: t2 is back after t1 ({})", describe(cueOrder(mix.mixId))));
                    report.check(mixes.getMix(mix.mixId).numberOfTracks == 4,
                        std::format("#35: and the mix's summary counts it ({} tracks)", mixes.getMix(mix.mixId).numberOfTracks));

                    // Nothing is lost any more, so nothing is added: not a second copy of a track the mix holds.
                    int again = -1;
                    const bool askedAgain = mixes.restoreReturnedTracks(again).isOk();
                    report.check(askedAgain && again == 0, std::format("#35: asking again restores nothing ({} rows)", again));
                    report.check(cueOrder(mix.mixId).size() == 4, std::format("#35: and the mix still has four tracks ({})", cueOrder(mix.mixId).size()));

                    // A track the user takes out of the mix themselves stays out: its row is older than the record,
                    // so it is not a file that came back. t1 is at position 1 after the edit above.
                    const bool removedByHand = mixes.removeTrackFromMixAtOrder(mix.mixId, 1);
                    report.check(removedByHand && cueOrder(mix.mixId) == std::vector<int64_t>{44, 22, 33},
                        std::format("#35: t1 is taken out of the mix by hand ({})", describe(cueOrder(mix.mixId))));
                    report.check(scan(), "#35: and the next scan succeeds");
                    report.check(cueOrder(mix.mixId) == std::vector<int64_t>{44, 22, 33},
                        std::format("#35: without putting back a track the user removed, whose file never went away ({})", describe(cueOrder(mix.mixId))));

                    // Nor one that was restored and then taken out: its row is newer than the record, but the
                    // record remembers that it was put back once.
                    const bool restoredRemoved = mixes.removeTrackFromMixAtOrder(mix.mixId, 1);
                    report.check(restoredRemoved && cueOrder(mix.mixId) == std::vector<int64_t>{44, 33},
                        std::format("#35: t2, restored earlier, is taken out of the mix by hand ({})", describe(cueOrder(mix.mixId))));
                    report.check(scan(), "#35: and the next scan succeeds");
                    report.check(cueOrder(mix.mixId) == std::vector<int64_t>{44, 33},
                        std::format("#35: without putting back a restored track the user removed ({})", describe(cueOrder(mix.mixId))));

                    // Deleted again and back again: the track it was restored as is gone, so the entry is
                    // pending once more. Nothing it followed in the record is left, so it goes to the start.
                    std::filesystem::remove(file(2), returnEc);
                    report.check(scan(), "#35: t2's file is deleted, and the scan removes its row");
                    writeSilentWav(file(2), 44100);
                    report.check(scan(), "#35: the scan that finds it a second time succeeds");
                    report.check(cueOrder(mix.mixId) == std::vector<int64_t>{22, 44, 33},
                        std::format("#35: and a track deleted and returned a second time is restored again ({})", describe(cueOrder(mix.mixId))));

                    // t1 is out of the mix but its file is still in the library: removed by hand, not lost. That must
                    // not stop the mix being recorded as it now is.
                    MixRecoveryCapture asItIs{};
                    const bool recordedAsItIs = mixes.captureRecoveryData(mix.mixId, asItIs).isOk() && asItIs.captured;
                    report.check(recordedAsItIs,
                        std::format("#82: a track taken out by hand, whose file is still in the library, does not count as lost ({})", asItIs.skipReason));
                }

                // Two more mixes of four, each from its own folder, for what a gap cannot show.
                auto &recordedMixes = returns.getMixManager();
                const auto recordedMix = [&](const char *folder, const char *name) -> MixId
                {
                    std::filesystem::create_directories(returnRoot / folder, returnEc);
                    for (int n = 1; n <= 4; ++n)
                    {
                        writeSilentWav(file(n, folder), 44100);
                    }
                    if (!scan())
                    {
                        return 0;
                    }
                    TrackQueryArgs args{};
                    args.folderIds = {returns.getFolderDatabase().findOrCreateFolderByPath(returnRoot / folder)};
                    auto tracks = returns.getTracks(args);
                    std::sort(tracks.begin(),
                        tracks.end(),
                        [](const TrackInfo &a, const TrackInfo &b)
                        {
                            return a.filename < b.filename;
                        });
                    if (tracks.size() != 4)
                    {
                        return 0;
                    }
                    std::vector<MixTrack> rows;
                    for (int i = 0; i < 4; ++i)
                    {
                        MixTrack row{};
                        row.trackId = tracks[static_cast<size_t>(i)].trackId;
                        row.orderInMix = i;
                        row.cueStart = Duration_t{11 * (i + 1)};
                        row.cueEnd = Duration_t{900};
                        rows.push_back(row);
                    }
                    MixInfo info{};
                    info.name = name;
                    MixRecoveryCapture recorded{};
                    if (!recordedMixes.createOrUpdateMix(info, rows) || info.mixId <= 0 || !recordedMixes.captureRecoveryData(info.mixId, recorded).isOk() ||
                        !recorded.captured)
                    {
                        return 0;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                    return info.mixId;
                };
                const auto positionsOf = [&recordedMixes](MixId mixId)
                {
                    std::vector<int> positions;
                    for (const auto &track : recordedMixes.getMixTracks(mixId))
                    {
                        positions.push_back(track.orderInMix);
                    }
                    return positions;
                };
                const auto recordable = [&recordedMixes](MixId mixId)
                {
                    MixRecoveryCapture capture{};
                    return recordedMixes.captureRecoveryData(mixId, capture).isOk() && capture.captured;
                };

                // A partial restore, then an edit: the edit refreshes the summary and nothing about the positions
                // shows a loss any more. The record still does. t2 and t4 go; t2 comes back alone; the mix is reordered.
                const auto suffixMix = recordedMix("suffix", "Lost Last Track");
                report.check(suffixMix > 0, "#82: a second recorded mix of four was created");
                if (suffixMix > 0)
                {
                    std::filesystem::remove(file(2, "suffix"), returnEc);
                    std::filesystem::remove(file(4, "suffix"), returnEc);
                    {
                        const bool done = scan();
                        report.check(done && cueOrder(suffixMix) == std::vector<int64_t>{11, 33},
                            std::format("#82: losing its second and last track leaves two ({})", describe(cueOrder(suffixMix))));
                    }
                    writeSilentWav(file(2, "suffix"), 44100);
                    {
                        const bool done = scan();
                        report.check(done && cueOrder(suffixMix) == std::vector<int64_t>{11, 22, 33},
                            std::format("#82: t2 comes back alone ({})", describe(cueOrder(suffixMix))));
                    }
                    {
                        const bool done = recordedMixes.reorderTrackInMix(suffixMix, 0, 2);
                        report.check(done && cueOrder(suffixMix) == std::vector<int64_t>{22, 33, 11},
                            std::format("#82: the mix is reordered, which refreshes its summary ({})", describe(cueOrder(suffixMix))));
                    }
                    report.check(!recordable(suffixMix), "#82: and is still refused as a whole record, because t4 is recorded and lost");

                    writeSilentWav(file(4, "suffix"), 44100);
                    {
                        const bool done = scan();
                        report.check(done && cueOrder(suffixMix) == std::vector<int64_t>{22, 33, 11, 44},
                            std::format("#82: t4 comes back later, from the record that still knew it ({})", describe(cueOrder(suffixMix))));
                    }
                    report.check(recordable(suffixMix), "#82: whole again, the mix can be recorded");
                }

                // Only the last track lost: no gap, and the deletion refreshed the count, so before this nothing said
                // the mix was short (#83).
                const auto lastMix = recordedMix("last", "Lost Only Last");
                report.check(lastMix > 0, "#83: a recorded mix of four was created");
                if (lastMix > 0)
                {
                    std::filesystem::remove(file(4, "last"), returnEc);
                    {
                        const bool done = scan();
                        report.check(done && cueOrder(lastMix) == std::vector<int64_t>{11, 22, 33} && positionsOf(lastMix) == std::vector<int>{0, 1, 2},
                            std::format("#83: losing only its last track leaves three, numbered 0 to 2 ({})", describe(cueOrder(lastMix))));
                    }
                    report.check(!recordable(lastMix), "#83: and the mix is refused as a whole record, from what its record lists");
                    writeSilentWav(file(4, "last"), 44100);
                    {
                        const bool done = scan();
                        report.check(done && cueOrder(lastMix) == std::vector<int64_t>{11, 22, 33, 44},
                            std::format("#83: t4 comes back ({})", describe(cueOrder(lastMix))));
                    }
                    report.check(recordable(lastMix), "#83: and the mix can be recorded again");
                }

                // Reordered while it was short, then everything comes back: whole, so it must not stay marked damaged.
                const auto reorderedMix = recordedMix("reorder", "Reordered While Short");
                report.check(reorderedMix > 0, "#82: a third recorded mix of four was created");
                if (reorderedMix > 0)
                {
                    std::filesystem::remove(file(2, "reorder"), returnEc);
                    {
                        const bool done = scan();
                        report.check(done && positionsOf(reorderedMix) == std::vector<int>{0, 2, 3},
                            std::format("#82: losing t2 leaves a gap ({})", describe(cueOrder(reorderedMix))));
                    }
                    {
                        // To position 3, in a mix of three rows - which reorderTrackInMix refused while it measured
                        // positions against the row count (#82).
                        const bool done = recordedMixes.reorderTrackInMix(reorderedMix, 0, 3);
                        report.check(done && cueOrder(reorderedMix) == std::vector<int64_t>{33, 44, 11},
                            std::format("#82: a mix with a gap in its positions can be reordered: t1 to the end ({})", describe(cueOrder(reorderedMix))));
                    }
                    writeSilentWav(file(2, "reorder"), 44100);
                    {
                        const bool done = scan();
                        report.check(done && cueOrder(reorderedMix) == std::vector<int64_t>{33, 44, 11, 22},
                            std::format("#82: t2 comes back after t1, its slot being taken ({})", describe(cueOrder(reorderedMix))));
                    }
                    report.check(positionsOf(reorderedMix) == std::vector<int>{0, 1, 2, 3}, "#82: and the mix, whole again, is numbered 0 to 3 in its edited order");
                    report.check(recordable(reorderedMix), "#82: so it can be recorded again");
                }

                config::theSettings.uiSettings.showOfflineTracks.set(offlineShownBefore);
            }

            writeResultsFile(resultsPath, "jucyaudio mix recovery self test", report);
            spdlog::info("[SelfTest] Mix recovery finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

        int runMigrationSelfTest(const std::filesystem::path &selfTestRoot)
        {
            Report report;
            const auto workRoot = selfTestRoot / "migration";
            const auto resultsPath = selfTestRoot / "migration-results.txt";
            const auto dbPath = workRoot / "v29.db";

            spdlog::info("[SelfTest] Starting migration self test. Root: {}", pathToString(selfTestRoot));

            std::error_code ec;
            std::filesystem::remove_all(workRoot, ec);
            std::filesystem::create_directories(workRoot, ec);
            if (ec)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(workRoot), ec.message()));
                writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                return 1;
            }

            // A database shaped the way v29 left one.
            //
            // Built by letting the application create a complete current schema and then putting one
            // table back the way it was, rather than hand-writing the two tables the migration reads.
            // A database containing only those two is not a database this code can open: connect()
            // initialises the folder cache afterwards, which queries Folders and fails - quietly, since
            // connect() does not look at the result. The test would then have reported a successful
            // migration of a database that could not really be opened at all.
            //
            // This is the one migration in the project that rewrites primary keys, and it does so to
            // records that cannot be regenerated - the mixes they describe have already lost the rows
            // in question. It gets a test of its own for that reason.
            {
                SqliteTrackDatabase fresh;
                const auto created = fresh.connect(dbPath);
                report.check(created.isOk(), std::format("a complete scratch schema could be created (said: '{}')", created.errorMessage));
                if (!created.isOk())
                {
                    writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                    return 1;
                }
            }

            // What a brand-new database is stamped at, read rather than written down: this suite asserts
            // that an aged database climbs all the way back, and hard-coding the number means editing a
            // test every time a rung is added, which is how a check ends up being edited to agree with
            // whatever happened.
            std::string latestVersion;

            {
                SqliteDatabase seed;
                if (!seed.open(pathToString(dbPath)))
                {
                    report.abort("Could not reopen the scratch database to age it.");
                    writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                    return 1;
                }

                {
                    SqliteStatement stmt{seed, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
                    if (stmt.isValid() && stmt.getNextResult())
                    {
                        latestVersion = stmt.getText(0);
                    }
                }
                report.check(!latestVersion.empty(), std::format("a new database says what version it is stamped at (said: '{}')", latestVersion));

                // Only MixRecovery goes back: it is the only table the v30 rung touches. Dropping it
                // takes its indexes with it, which the migration neither reads nor recreates.
                //
                // The foreign key on mix_id is kept, so the fixture is the shape v29 really had, and
                // the two mixes it points at are created first. Enforcement is switched on
                // explicitly: SqliteDatabase::open does not set PRAGMA foreign_keys, so without this
                // the key would be recorded and ignored, and a seeding mistake that invented mixes
                // would go through unnoticed.
                //
                // Three statements rather than one, because that is how the shape came about: the v27
                // rung created the table, the v28 rung appended total_duration and the v29 rung appended
                // is_complete. Writing the finished column list out in a single CREATE is what made this
                // fixture wrong - it had total_duration fifth, where initialSqlStatements declares it,
                // rather than second to last, where ALTER TABLE put it in every database that really
                // migrated. Adding the columns the way the rungs added them makes the order a
                // consequence of the same operations instead of a transcription that can drift again.
                const bool built =
                    seed.execute("PRAGMA foreign_keys = ON;") &&
                    seed.execute("INSERT INTO Mixes (mix_id, name) VALUES (1, 'Seed One'), (2, 'Seed Two');") &&
                    seed.execute("DROP TABLE MixRecovery;") &&
                    seed.execute("CREATE TABLE MixRecovery(mix_id INTEGER NOT NULL, order_in_mix INTEGER NOT NULL, "
                                 "captured_at INTEGER NOT NULL, mix_name TEXT NOT NULL, track_id INTEGER, "
                                 "artist_name TEXT, album_title TEXT, title TEXT, filename TEXT, folder_path TEXT, duration INTEGER, "
                                 "filesize_bytes INTEGER, bpm INTEGER, mix_data TEXT, "
                                 "PRIMARY KEY (mix_id, order_in_mix), "
                                 "FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE);") &&
                    seed.execute("ALTER TABLE MixRecovery ADD COLUMN total_duration INTEGER;") &&
                    seed.execute("ALTER TABLE MixRecovery ADD COLUMN is_complete INTEGER NOT NULL DEFAULT 1;") &&
                    // The indexes go back too. Dropping the table took them with it, and a fixture
                    // without them cannot show that the migration leaves them standing - which is
                    // worth showing, because renumbering a primary key is exactly the kind of work
                    // that gets done by rebuilding a table and losing whatever hung off it.
                    seed.execute("CREATE INDEX idx_mixrecovery_track ON MixRecovery(track_id);") &&
                    seed.execute("CREATE INDEX idx_mixrecovery_fileident ON MixRecovery(filename, filesize_bytes);") &&
                    seed.execute("UPDATE SchemaInfo SET value = '29' WHERE key = 'schema_version';");
                report.check(built, "the scratch database could be put back into its v29 shape");
                if (!built)
                {
                    writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                    return 1;
                }

                // The fixture's own column order, checked rather than assumed. Every other assertion in
                // this suite names the field it reads, so a fixture in the wrong order passes all of
                // them and nothing says a word - which is exactly how it sat wrong. The list is the v27
                // rung's CREATE TABLE followed by what the v28 and v29 rungs appended, and can be read
                // straight off runMigrations.
                {
                    constexpr const char *v29Columns[]{"mix_id",
                        "order_in_mix",
                        "captured_at",
                        "mix_name",
                        "track_id",
                        "artist_name",
                        "album_title",
                        "title",
                        "filename",
                        "folder_path",
                        "duration",
                        "filesize_bytes",
                        "bpm",
                        "mix_data",
                        "total_duration",
                        "is_complete"};

                    std::vector<std::string> columns;
                    {
                        SqliteStatement stmt{seed, "PRAGMA table_info(MixRecovery);"};
                        while (stmt.getNextResult())
                        {
                            columns.push_back(stmt.getText(1));
                        }
                    }

                    std::string found;
                    for (const auto &column : columns)
                    {
                        if (!found.empty())
                        {
                            found.append(", ");
                        }
                        found.append(column);
                    }

                    report.check(std::ranges::equal(columns, v29Columns),
                        std::format("the v29 fixture holds the columns v29 really had, in that order (found: {})", found));
                }

                // Mix 1 is intact: positions 0, 1, 2, and must come through completely unchanged.
                // Mix 2 is one of the damaged ones: positions 0, 3, 7 with is_complete = 0, exactly as
                // v29 wrote them. Its record positions have to become 0, 1, 2 while 0, 3, 7 survive as
                // the source positions - that is the whole point of the migration.
                const char *insert = "INSERT INTO MixRecovery (mix_id, order_in_mix, captured_at, mix_name, total_duration, track_id, "
                                     "artist_name, album_title, title, filename, folder_path, duration, filesize_bytes, bpm, mix_data, "
                                     "is_complete) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
                // Every value is distinct per row and derived from the mix and position it belongs to.
                // Identical payloads would let a field move from one row to another unnoticed, which is
                // exactly the mistake a renumbering migration is capable of making.
                const auto seedRow = [&seed, insert](int64_t mixId, int order, int complete)
                {
                    const auto tag = [mixId, order](std::string_view field)
                    {
                        return std::format("{}-{}-{}", field, mixId, order);
                    };
                    const auto number = [mixId, order](int64_t base)
                    {
                        return base + mixId * 1000 + order;
                    };

                    SqliteStatement stmt{seed, insert};
                    return stmt.isValid() && stmt.addParam(mixId) && stmt.addParam(order) && stmt.addParam(number(700000)) &&
                           stmt.addParam(tag("mix")) && stmt.addParam(number(400000)) && stmt.addParam(number(100)) &&
                           stmt.addParam(tag("artist")) && stmt.addParam(tag("album")) && stmt.addParam(tag("title")) &&
                           stmt.addParam(tag("file")) && stmt.addParam(tag("folder")) && stmt.addParam(number(1000)) &&
                           stmt.addParam(number(2000)) && stmt.addParam(number(120)) && stmt.addParam(tag("data")) &&
                           stmt.addParam(int64_t{complete}) && stmt.execute();
                };

                bool seeded = true;
                for (const auto order : {0, 1, 2})
                {
                    seeded = seeded && seedRow(1, order, 1);
                }
                for (const auto order : {0, 3, 7})
                {
                    seeded = seeded && seedRow(2, order, 0);
                }
                report.check(seeded, "an intact record and a gapped partial one could be seeded");
            }

            // Opening it runs the ladder. Nothing else in this test asks the database for anything, so
            // whatever comes back afterwards is the migration's doing.
            {
                SqliteTrackDatabase migrated;
                const auto connected = migrated.connect(dbPath);
                report.check(connected.isOk(), std::format("the v29 database migrates on open (said: '{}')", connected.errorMessage));
            }

            SqliteDatabase check;
            if (!check.open(pathToString(dbPath)))
            {
                report.abort("Could not reopen the migrated database.");
                writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                return 1;
            }

            {
                SqliteStatement stmt{check, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
                // The latest version, not 30: opening a v29 database runs every rung above it, and this
                // fixture is only shaped for the v30 one. The checks below are what say v30 did its job.
                report.check(stmt.getNextResult() && stmt.getText(0) == latestVersion,
                    std::format("the schema is stamped at the latest version ({})", latestVersion));
            }

            // Read back whole rows, compared as text with NULL spelled out.
            //
            // Not a SELECT COUNT(*) ... WHERE field <> 'expected': in SQL, NULL <> anything is unknown
            // rather than true, so the WHERE discards it and a migration that had blanked every title
            // in the table would have been reported as leaving them all alone.
            const auto rowsOf = [&check](MixId mixId)
            {
                std::vector<std::string> rows;
                SqliteStatement stmt{check,
                    "SELECT order_in_mix, source_order_in_mix, captured_at, mix_name, total_duration, track_id, artist_name, "
                    "album_title, title, filename, folder_path, duration, filesize_bytes, bpm, mix_data, is_complete "
                    "FROM MixRecovery WHERE mix_id = ? ORDER BY order_in_mix"};
                if (!stmt.isValid() || !stmt.addParam(mixId))
                {
                    return rows;
                }

                while (stmt.getNextResult())
                {
                    std::string row;
                    for (int col = 0; col < 16; ++col)
                    {
                        // "<null>" rather than an empty string, so a field that was blanked cannot
                        // read as a field that was always empty.
                        row += (col == 0 ? "" : "|") + (stmt.isNull(col) ? std::string{"<null>"} : stmt.getText(col));
                    }
                    rows.push_back(std::move(row));
                }
                return rows;
            };

            const auto expectedRow = [](int64_t mixId, int recordOrder, int sourceOrder, int complete)
            {
                const auto tag = [mixId, sourceOrder](std::string_view field)
                {
                    return std::format("{}-{}-{}", field, mixId, sourceOrder);
                };
                const auto number = [mixId, sourceOrder](int64_t base)
                {
                    return base + mixId * 1000 + sourceOrder;
                };

                return std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
                    recordOrder,
                    sourceOrder,
                    number(700000),
                    tag("mix"),
                    number(400000),
                    number(100),
                    tag("artist"),
                    tag("album"),
                    tag("title"),
                    tag("file"),
                    tag("folder"),
                    number(1000),
                    number(2000),
                    number(120),
                    tag("data"),
                    complete);
            };

            // The intact record: positions unchanged, because rank and stored position already agreed,
            // and every field still attached to the row it was seeded on.
            const std::vector<std::string> expectedIntact{expectedRow(1, 0, 0, 1), expectedRow(1, 1, 1, 1), expectedRow(1, 2, 2, 1)};
            report.check(rowsOf(1) == expectedIntact, "an intact record comes through the migration unchanged, field for field");

            // The damaged one: renumbered to 0, 1, 2 while 0, 3, 7 survive beside it - and each row's
            // payload still names the position it originally held, so nothing was shuffled.
            const std::vector<std::string> expectedGapped{expectedRow(2, 0, 0, 0), expectedRow(2, 1, 3, 0), expectedRow(2, 2, 7, 0)};
            report.check(rowsOf(2) == expectedGapped, "a gapped record is renumbered 0..N-1 with its source positions and payload intact");

            if (rowsOf(2) != expectedGapped)
            {
                for (const auto &row : rowsOf(2))
                {
                    report.note("gapped row: " + row);
                }
            }

            {
                SqliteStatement stmt{check, "SELECT COUNT(*) FROM MixRecovery"};
                report.check(stmt.getNextResult() && stmt.getInt64(0) == 6, "no row was lost or duplicated");
            }

            {
                SqliteStatement stmt{check,
                    "SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND tbl_name = 'MixRecovery' "
                    "AND name IN ('idx_mixrecovery_track', 'idx_mixrecovery_fileident')"};
                report.check(stmt.getNextResult() && stmt.getInt64(0) == 2, "both MixRecovery indexes are still there afterwards");
            }

            // --- v30 to v31: one Folders row per path ---
            //
            // Its own database, because the fixture is a library that already carries the damage the
            // index exists to prevent: two Folders rows for one path, tracks under both, one filename
            // present in both, a child folder hanging off the row that is about to go, and a mix
            // pointing at a track in it.
            //
            // The merge is what needs the test, not the index. Folding two folders onto one moves
            // tracks into a folder that may already hold a row for the same filename, and the obvious
            // way to get there - delete the duplicate and let ON DELETE CASCADE tidy up - takes those
            // tracks and the MixTracks rows referencing them with it, silently.
            {
                const auto folderDbPath = workRoot / "v30-folders.db";

                {
                    SqliteTrackDatabase fresh;
                    const auto created = fresh.connect(folderDbPath);
                    report.check(created.isOk(), std::format("a scratch schema for the folder migration could be created (said: '{}')", created.errorMessage));
                    if (!created.isOk())
                    {
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }
                }

                {
                    SqliteDatabase seed;
                    if (!seed.open(pathToString(folderDbPath)))
                    {
                        report.abort("Could not reopen the folder scratch database to age it.");
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }

                    // Dropping the index is what puts the database back into its v30 shape - it is the
                    // only thing v31 adds, and the duplicate rows below cannot be inserted while it
                    // stands. Foreign keys stay off here on purpose: the fixture is written by hand and
                    // is consistent, and the migration is what has to keep it that way.
                    const bool aged =
                        seed.execute("DROP INDEX idx_folders_root_path;") &&
                        // Rows 20 and 21 are the other kind of duplicate: neither has a computed path,
                        // so a unique index on root_path cannot see them (NULLs are distinct) and the
                        // migration has to reconstruct their paths before it looks for duplicates.
                        // Their names differ only in case, which is a duplicate to normalizeForCache
                        // and therefore to the cache - the reconstruction has to use the same rule.
                        // Three rows for c:\dup, not two: with only two, a title collision always has
                        // one album on the keeper, and the case where neither is - two losers holding
                        // the same title and the keeper holding none - never arises. That is the case
                        // where "whichever the UPDATE reached first" would be the answer if the merge
                        // did not pick one itself.
                        seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path, actual_path) VALUES "
                                     "(10, NULL, 'dup', 'c:\\dup', 'C:\\Dup'), "
                                     "(11, NULL, 'dup', 'c:\\dup', 'C:\\Dup'), "
                                     "(12, 11, 'sub', 'c:\\dup\\sub', 'C:\\Dup\\Sub'), "
                                     "(13, NULL, 'dup', 'c:\\dup', 'C:\\Dup'), "
                                     "(20, NULL, 'Orphan', NULL, NULL), "
                                     "(21, NULL, 'ORPHAN', '', NULL), "
                                     "(22, 20, 'Deep', NULL, NULL), "
                                     "(23, 21, 'DEEP', NULL, NULL);") &&
                        seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, title) VALUES "
                                     "(100, 10, 'both.mp3', 'kept'), "
                                     "(101, 11, 'both.mp3', 'collapsed'), "
                                     "(102, 11, 'only-here.mp3', 'moved'), "
                                     "(103, 12, 'child.mp3', 'reparented'), "
                                     "(104, 20, 'a.mp3', 'under the surviving pathless row'), "
                                     "(105, 21, 'b.mp3', 'under the other pathless row'), "
                                     "(106, 13, 'c.mp3', 'under the third row for one path'), "
                                     "(107, 11, 'd.mp3', 'on the album that wins a two-loser collision'), "
                                     "(108, 22, 'e.mp3', 'under the surviving pathless child'), "
                                     "(109, 23, 'f.mp3', 'under the other pathless child'), "
                                     "(110, 11, 'g.mp3', 'on the album that has no counterpart');") &&
                        // Albums, covering the three shapes the merge has to tell apart. genres, moods
                        // and tags are JSON arrays - that is what vectorToJsonArray writes and what
                        // jsonArrayToVector expects - so the fixture stores them that way.
                        //
                        // 200 and 201 collide by title with one of them on the keeper: 201 gives way to
                        // 200 (lower id) rather than cascading away with folder 11. 200 carries no
                        // genres, tags, bandcamp link or year; 201 carries all four, and an
                        // album_artist that 200 also has, so the survivor keeps its own there.
                        //
                        // 204 and 205 collide by title with neither on the keeper - one on each of the
                        // two loser rows. 204 wins by id, and has to be moved to folder 10 afterwards.
                        //
                        // 202 has no counterpart at all and simply moves, landing beside 200 in folder
                        // 10. A folder holding two albums of different titles is a layout the schema
                        // allows and the fixture is deliberately built to produce.
                        seed.execute("INSERT INTO Albums (album_id, album_artist, title, year, folder_id, genres, moods, tags, bandcamp_url) VALUES "
                                     "(200, 'Keeper Artist', 'Shared', NULL, 10, '[]', NULL, NULL, NULL), "
                                     "(201, 'Loser Artist', 'Shared', 1999, 11, '[\"downtempo\"]', '[\"calm\"]', '[\"mine\"]', 'https://example.test/album'), "
                                     "(202, 'Solo Artist', 'Only There', 2001, 11, '[\"ambient\"]', NULL, NULL, NULL), "
                                     "(204, 'Loser One', 'Two Losers', NULL, 11, '[]', NULL, '[\"from-204\"]', NULL), "
                                     "(205, 'Loser Two', 'Two Losers', 1990, 13, '[\"acid\"]', NULL, '[\"from-205\"]', NULL);") &&
                        seed.execute("UPDATE Tracks SET album_id = 200 WHERE track_id = 100;") &&
                        seed.execute("UPDATE Tracks SET album_id = 201 WHERE track_id IN (101, 102);") &&
                        seed.execute("UPDATE Tracks SET album_id = 202 WHERE track_id = 110;") &&
                        seed.execute("UPDATE Tracks SET album_id = 204 WHERE track_id = 107;") &&
                        seed.execute("UPDATE Tracks SET album_id = 205 WHERE track_id = 106;") &&
                        // Every track that ends up in folder 10, describing album 200 - and every one
                        // of them, because the album pass gives up on a folder the moment it reads a
                        // row with no artist or no album title, and the lookup it is here to exercise
                        // sits behind that. The album named is deliberately not the one a lookup
                        // keeping a single album per folder would have kept: 204 is read last.
                        seed.execute("UPDATE Tracks SET artist_name = 'Keeper Artist', album_title = 'Shared' "
                                     "WHERE track_id IN (100, 101, 102, 106, 107, 110);") &&
                        seed.execute("INSERT INTO Mixes (mix_id, name) VALUES (7, 'Folder Seed Mix');") &&
                        seed.execute("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES "
                                     "(7, 101, 0, '{}'), (7, 102, 1, '{}');") &&
                        // A marker on the row that gets collapsed, to cover the step that remaps them.
                        // TrackMarkers is part of the schema a new database is built from since v32, so
                        // the fixture no longer has to put the table back by hand.
                        seed.execute("INSERT INTO TrackMarkers (marker_id, track_id, position_ms, comment, created_at, updated_at) VALUES "
                                     "(1, 101, 5000, 'on the collapsed row', 1, 1);") &&
                        // The search tables go, which is what a v30 database created from scratch really
                        // looked like - and keeps both sides of the "skip a step whose table is not
                        // there" check in the v31 rung covered, now that TrackMarkers is present.
                        seed.execute("DROP TRIGGER IF EXISTS tracksdata_fts_ai;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracksdata_fts_ad;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracksdata_fts_au;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracks_search_insert;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracks_search_update;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracks_search_delete;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracktags_search_insert;") &&
                        seed.execute("DROP TRIGGER IF EXISTS tracktags_search_delete;") &&
                        seed.execute("DROP TABLE IF EXISTS TracksSearchFTS;") &&
                        seed.execute("DROP TABLE IF EXISTS TracksSearchData;") &&
                        seed.execute("UPDATE SchemaInfo SET value = '30' WHERE key = 'schema_version';");
                    report.check(aged, "a v30-shaped database holding duplicate folder rows could be seeded");
                    if (!aged)
                    {
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }
                }

                {
                    SqliteTrackDatabase migrated;
                    const auto connected = migrated.connect(folderDbPath);
                    report.check(connected.isOk(), std::format("the v30 database migrates on open (said: '{}')", connected.errorMessage));

                    // Reading a folder back through the cache, which is what makes the album pass run
                    // over folder 10 - three albums, every track in it describing one of them, which is
                    // the layout that used to abort here in Debug.
                    //
                    // Deliberately not called a check that the cache *built*: no accessor can say. Each
                    // one calls buildCacheIfNeeded and then reads m_folderInfoFromId whatever it
                    // returned, and that map is filled before every path that returns false - so a
                    // folder comes back from a build that failed exactly as it does from one that
                    // worked. Tracked as issue #32.
                    report.check(migrated.getFolderDatabase().getFolderById(10).has_value(),
                        "the migrated folder rows read back through the cache");
                    // The album pass, which reading through the cache ran until #73.
                    report.check(migrated.getFolderDatabase().discoverAlbums(), "the album pass over the merged folders runs to the end");
                }

                SqliteDatabase check;
                if (!check.open(pathToString(folderDbPath)))
                {
                    report.abort("Could not reopen the migrated folder database.");
                    writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                    return 1;
                }

                // One value per query, as text with NULL spelled out, so a column that was blanked
                // cannot read as one that was always empty.
                const auto scalar = [&check](const char *sql)
                {
                    SqliteStatement stmt{check, sql};
                    if (!stmt.isValid() || !stmt.getNextResult())
                    {
                        return std::string{"<query failed>"};
                    }
                    return stmt.isNull(0) ? std::string{"<null>"} : stmt.getText(0);
                };

                report.check(scalar("SELECT value FROM SchemaInfo WHERE key = 'schema_version'") == latestVersion,
                    std::format("the schema is stamped at the latest version ({})", latestVersion));
                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_folders_root_path'") == "1",
                    "the unique folder path index is there afterwards");
                report.check(scalar("SELECT COUNT(*) FROM Folders WHERE root_path = 'c:\\dup'") == "1", "one row is left for the duplicated path");
                report.check(scalar("SELECT folder_id FROM Folders WHERE root_path = 'c:\\dup'") == "10", "and it is the lowest of the two ids");
                report.check(scalar("SELECT parent_id FROM Folders WHERE folder_id = 12") == "10", "the child of the row that went is re-parented onto the survivor");

                // The tracks that must still be there, and where. 101 is the collapsed one: same folder
                // path and same filename as 100, so it is the same file described twice.
                report.check(scalar("SELECT COUNT(*) FROM Tracks") == "10", "the merge lost no track it could not prove was a duplicate");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 100") == "10", "the surviving copy of the shared filename stayed put");
                report.check(scalar("SELECT COUNT(*) FROM Tracks WHERE track_id = 101") == "0", "its duplicate was collapsed away");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 102") == "10", "a track with no counterpart moved to the survivor");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 103") == "12", "a track in the re-parented child did not move");

                // The point of merging rather than cascading. MixTracks.track_id cascades on delete, so
                // a migration that removed 101 without remapping would have silently shortened this mix.
                report.check(scalar("SELECT COUNT(*) FROM MixTracks WHERE mix_id = 7") == "2", "the mix still has both of its rows");
                report.check(scalar("SELECT track_id FROM MixTracks WHERE mix_id = 7 AND order_in_mix = 0") == "100",
                    "the row that pointed at the collapsed track now points at the one it kept");
                report.check(scalar("SELECT track_id FROM MixTracks WHERE mix_id = 7 AND order_in_mix = 1") == "102", "the other row is untouched");
                report.check(scalar("SELECT track_id FROM TrackMarkers WHERE marker_id = 1") == "100", "a marker on the collapsed track followed it to the one it kept");

                // Two rows that never had a path. Nothing in the schema can see them as duplicates, so
                // the migration has to reconstruct what they name before it looks - and reconstruct it
                // with normalizeForCache, or 'Orphan' and 'ORPHAN' stay two folders forever.
                report.check(scalar("SELECT COUNT(*) FROM Folders WHERE root_path = 'orphan'") == "1",
                    "two rows that never had a computed path are reconstructed and merged into one");
                report.check(scalar("SELECT folder_id FROM Folders WHERE root_path = 'orphan'") == "20", "and the survivor is the lowest of the two ids");
                report.check(scalar("SELECT COUNT(*) FROM Folders WHERE root_path IS NULL OR root_path = ''") == "0",
                    "no row is left with a path the index cannot see");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 104") == "20", "the track under the survivor stayed there");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 105") == "20", "the track under the other one came across");

                // The same thing one level down, which is the branch that reconstructs a path from a
                // parent rather than from a name alone: two pathless children under the two pathless
                // roots, whose names also differ only in case.
                report.check(scalar("SELECT COUNT(*) FROM Folders WHERE root_path = 'orphan\\deep'") == "1",
                    "two pathless children under two pathless parents reconstruct to one path and merge");
                report.check(scalar("SELECT folder_id FROM Folders WHERE root_path = 'orphan\\deep'") == "22", "the survivor is the lowest of the two ids");
                report.check(scalar("SELECT parent_id FROM Folders WHERE folder_id = 22") == "20", "and hangs off the folder its parent was merged into");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 108") == "22", "the track under the surviving child stayed there");
                report.check(scalar("SELECT folder_id FROM Tracks WHERE track_id = 109") == "22", "the track under the other child came across");
                report.check(scalar("SELECT COUNT(*) FROM Folders") == "4", "four folders are left, one per distinct path");

                // The albums. 201 could not move - 200 holds that title on the keeper folder - and had
                // to be merged rather than left to cascade away with folder 11.
                report.check(scalar("SELECT COUNT(*) FROM Albums") == "3", "the two colliding albums were merged away and three survive");
                report.check(scalar("SELECT folder_id FROM Albums WHERE album_id = 200") == "10", "the survivor of the collision with the keeper is the keeper's");
                report.check(scalar("SELECT COUNT(*) FROM Albums WHERE album_id = 201") == "0", "the album that could not move is gone");
                report.check(scalar("SELECT genres FROM Albums WHERE album_id = 200") == "[\"downtempo\"]", "the survivor took the genres it had none of");
                report.check(scalar("SELECT moods FROM Albums WHERE album_id = 200") == "[\"calm\"]", "and the moods");
                report.check(scalar("SELECT tags FROM Albums WHERE album_id = 200") == "[\"mine\"]", "and the tags");
                report.check(scalar("SELECT bandcamp_url FROM Albums WHERE album_id = 200") == "https://example.test/album", "and the bandcamp link");
                report.check(scalar("SELECT year FROM Albums WHERE album_id = 200") == "1999", "and the year");
                report.check(scalar("SELECT album_artist FROM Albums WHERE album_id = 200") == "Keeper Artist",
                    "but kept its own value where it had one");
                report.check(scalar("SELECT album_id FROM Tracks WHERE track_id = 100") == "200", "the track already on the survivor still points at it");
                report.check(scalar("SELECT album_id FROM Tracks WHERE track_id = 102") == "200",
                    "and the track on the merged-away album was moved onto it, not orphaned");

                // Two losers, no album of that title on the keeper. Which one survives is decided by
                // id, not by the order the statements happened to reach them.
                report.check(scalar("SELECT COUNT(*) FROM Albums WHERE title = 'Two Losers'") == "1", "a collision between two losers leaves one album");
                report.check(scalar("SELECT album_id FROM Albums WHERE title = 'Two Losers'") == "204", "and it is the lower of the two ids, whichever was reached first");
                report.check(scalar("SELECT folder_id FROM Albums WHERE album_id = 204") == "10", "the survivor was moved onto the keeper folder");
                report.check(scalar("SELECT genres FROM Albums WHERE album_id = 204") == "[\"acid\"]", "it took the genres it had none of from the other loser");
                report.check(scalar("SELECT year FROM Albums WHERE album_id = 204") == "1990", "and the year");
                report.check(scalar("SELECT tags FROM Albums WHERE album_id = 204") == "[\"from-204\"]", "and kept its own tags");
                report.check(scalar("SELECT album_id FROM Tracks WHERE track_id = 107") == "204", "its own track still points at it");
                report.check(scalar("SELECT album_id FROM Tracks WHERE track_id = 106") == "204", "and the other loser's track was moved onto it");

                // The album with no counterpart moves with its folder, id, metadata and tracks intact -
                // landing beside 200 in folder 10, which is a folder holding two albums of different
                // titles. The schema allows that, so the migration must not treat it as a collision.
                report.check(scalar("SELECT folder_id FROM Albums WHERE album_id = 202") == "10", "an album with no counterpart moved to the survivor");
                report.check(scalar("SELECT genres FROM Albums WHERE album_id = 202") == "[\"ambient\"]", "keeping what was on it");
                report.check(scalar("SELECT album_id FROM Tracks WHERE track_id = 110") == "202", "and the track that pointed at it still does");
                report.check(scalar("SELECT COUNT(*) FROM Albums WHERE folder_id = 10") == "3",
                    "one folder holds three albums of different titles afterwards, which is a layout the schema allows");
                report.check(scalar("SELECT COUNT(*) FROM Albums") == "3",
                    "and the album pass added none of its own for a folder whose tracks describe one it already has");

                // And the index actually refuses, rather than merely existing.
                {
                    SqliteStatement stmt{check, "INSERT INTO Folders (parent_id, name, root_path) VALUES (NULL, 'dup', 'c:\\dup');"};
                    report.check(stmt.isValid() && !stmt.execute(), "a second row for a path the table already has is refused");
                }
            }

            // --- The v32 rung leaves a database that already has everything alone ---
            //
            // Scope, stated because the first version of this check claimed more than it does: both
            // databases are built from the current schema, so sending one back through the ladder can
            // only exercise rungs that are idempotent. v32 is - it is all IF NOT EXISTS. An ordinary
            // ALTER TABLE ADD COLUMN rung is not, and would fail with a duplicate column against a
            // database that already has it.
            //
            // So this is not a whole-ladder convergence test and must not be read as one. It cannot
            // see structural differences from v4-v31: the MixTracks primary key the v6 rung creates
            // and the current schema does not was sitting right under it and it said nothing. What it
            // does check is that the repair is safe against the databases most people have - the ones
            // that are already complete - and that is worth having on its own.
            //
            // A real convergence check needs a frozen old-schema fixture run up the whole ladder.
            // There is one, at the end of this suite.
            {
                const auto freshPath = workRoot / "convergence-fresh.db";
                const auto laddered = workRoot / "convergence-laddered.db";

                const auto createFresh = [&report](const std::filesystem::path &path, const char *what)
                {
                    SqliteTrackDatabase db;
                    const auto created = db.connect(path);
                    report.check(created.isOk(), std::format("{} could be created (said: '{}')", what, created.errorMessage));
                    return created.isOk();
                };

                // Reads the schema as text, one line per object, ignoring the ANALYZE tables: those
                // depend on what each database happened to be asked, not on how it was built.
                const auto schemaOf = [&report](const std::filesystem::path &path)
                {
                    std::vector<std::string> objects;
                    SqliteDatabase db;
                    if (!db.open(pathToString(path)))
                    {
                        report.abort(std::format("Could not open {} to read its schema.", pathToString(path)));
                        return objects;
                    }

                    SqliteStatement stmt{db,
                        "SELECT type, name, COALESCE(sql, '') FROM sqlite_master "
                        "WHERE name NOT LIKE 'sqlite_stat%' ORDER BY type, name;"};
                    if (!stmt.isValid())
                    {
                        report.abort("Could not read sqlite_master.");
                        return objects;
                    }

                    while (stmt.getNextResult())
                    {
                        objects.push_back(stmt.getText(0) + " " + stmt.getText(1) + " " + stmt.getText(2));
                    }
                    return objects;
                };

                if (createFresh(freshPath, "a fresh database for the convergence check") &&
                    createFresh(laddered, "a second one to send back through the ladder"))
                {
                    {
                        SqliteDatabase age;
                        const bool stamped = age.open(pathToString(laddered)) &&
                            age.execute("UPDATE SchemaInfo SET value = '31' WHERE key = 'schema_version';");
                        report.check(stamped, "the second database could be stamped back to version 31");
                    }

                    {
                        SqliteTrackDatabase reopened;
                        const auto connected = reopened.connect(laddered);
                        report.check(connected.isOk(), std::format("it migrates back up to the latest version (said: '{}')", connected.errorMessage));
                    }

                    const auto freshSchema = schemaOf(freshPath);
                    const auto ladderedSchema = schemaOf(laddered);

                    report.check(!freshSchema.empty(), std::format("the fresh database has a schema to compare ({} objects)", freshSchema.size()));
                    report.check(freshSchema == ladderedSchema,
                        std::format("the v32 rung changes nothing in a database that already has everything ({} vs {} objects)",
                            freshSchema.size(),
                            ladderedSchema.size()));

                    // Name what differs, because "two lists are not equal" is not a bug report.
                    if (freshSchema != ladderedSchema)
                    {
                        for (const auto &object : freshSchema)
                        {
                            if (std::ranges::find(ladderedSchema, object) == ladderedSchema.end())
                            {
                                report.note("only in the fresh database: " + object);
                            }
                        }
                        for (const auto &object : ladderedSchema)
                        {
                            if (std::ranges::find(freshSchema, object) == freshSchema.end())
                            {
                                report.note("only after the ladder: " + object);
                            }
                        }
                    }
                }
            }

            // --- And the repair itself, against a database that really is missing all of it ---
            //
            // The convergence check above compares two databases that both start complete. This one
            // strips a v31 database back to the state every library created from scratch was actually
            // in - no search tables, no markers, no presets - and requires the v32 rung to put them
            // back and to fill the search content from the tracks that are already there.
            {
                const auto strippedPath = workRoot / "v31-stripped.db";

                {
                    SqliteTrackDatabase fresh;
                    const auto created = fresh.connect(strippedPath);
                    report.check(created.isOk(), std::format("a database to strip could be created (said: '{}')", created.errorMessage));
                    if (!created.isOk())
                    {
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }
                }

                {
                    SqliteDatabase strip;
                    if (!strip.open(pathToString(strippedPath)))
                    {
                        report.abort("Could not reopen the database to strip it.");
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }

                    // A folder and two tracks first, so the search backfill has something to find - a
                    // library created without the search tables was scanned without them too, and the
                    // triggers only maintain the content table from the moment they exist.
                    const bool stripped =
                        strip.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path, actual_path) VALUES "
                                      "(30, NULL, 'stripped', 'c:\\stripped', 'C:\\Stripped');") &&
                        strip.execute("INSERT INTO Tracks (track_id, folder_id, filename, title, artist_name, album_title) VALUES "
                                      "(300, 30, 'findme.mp3', 'Findable Title', 'Findable Artist', 'Findable Album'), "
                                      "(301, 30, 'other.mp3', 'Other Title', 'Other Artist', 'Other Album');") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracksdata_fts_ai;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracksdata_fts_ad;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracksdata_fts_au;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracks_search_insert;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracks_search_update;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracks_search_delete;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracktags_search_insert;") &&
                        strip.execute("DROP TRIGGER IF EXISTS tracktags_search_delete;") &&
                        strip.execute("DROP TABLE IF EXISTS TracksSearchFTS;") &&
                        strip.execute("DROP TABLE IF EXISTS TracksSearchData;") &&
                        strip.execute("DROP TABLE IF EXISTS TrackMarkers;") &&
                        strip.execute("DROP TABLE IF EXISTS MixMarkers;") &&
                        strip.execute("DROP TABLE IF EXISTS EQPresets;") &&
                        strip.execute("DROP TABLE IF EXISTS ReverbPresets;") &&
                        strip.execute("DROP INDEX IF EXISTS idx_tracks_status;") &&
                        // The name a migrated library carries instead of idx_mixtracks_mix_order.
                        strip.execute("DROP INDEX IF EXISTS idx_mixtracks_mix_order;") &&
                        strip.execute("DROP INDEX IF EXISTS idx_mixtracks_track;") &&
                        strip.execute("CREATE INDEX idx_mixtracks_order ON MixTracks(mix_id, order_in_mix);") &&
                        strip.execute("UPDATE SchemaInfo SET value = '31' WHERE key = 'schema_version';");
                    report.check(stripped, "a v31 database could be stripped back to what a fresh one used to hold");
                    if (!stripped)
                    {
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }
                }

                {
                    SqliteTrackDatabase repaired;
                    const auto connected = repaired.connect(strippedPath);
                    report.check(connected.isOk(), std::format("the stripped database migrates on open (said: '{}')", connected.errorMessage));
                }

                SqliteDatabase check;
                if (!check.open(pathToString(strippedPath)))
                {
                    report.abort("Could not reopen the repaired database.");
                    writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                    return 1;
                }

                const auto scalar = [&check](const char *sql)
                {
                    SqliteStatement stmt{check, sql};
                    if (!stmt.isValid() || !stmt.getNextResult())
                    {
                        return std::string{"<query failed>"};
                    }
                    return stmt.isNull(0) ? std::string{"<null>"} : stmt.getText(0);
                };

                report.check(scalar("SELECT value FROM SchemaInfo WHERE key = 'schema_version'") == latestVersion,
                    std::format("the repaired schema is stamped at the latest version ({})", latestVersion));

                for (const auto *table : {"TrackMarkers", "MixMarkers", "EQPresets", "ReverbPresets", "TracksSearchData", "TracksSearchFTS"})
                {
                    const auto sql{std::format("SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = '{}'", table)};
                    report.check(scalar(sql.c_str()) == "1", std::format("{} is back", table));
                }

                for (const auto *trigger : {"tracks_search_insert",
                         "tracks_search_update",
                         "tracks_search_delete",
                         "tracktags_search_insert",
                         "tracktags_search_delete",
                         "tracksdata_fts_ai",
                         "tracksdata_fts_ad",
                         "tracksdata_fts_au"})
                {
                    const auto sql{std::format("SELECT COUNT(*) FROM sqlite_master WHERE type = 'trigger' AND name = '{}'", trigger)};
                    report.check(scalar(sql.c_str()) == "1", std::format("the {} trigger is back", trigger));
                }

                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_tracks_status'") == "1",
                    "the status index is back");
                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_mixtracks_mix_order'") == "1",
                    "the MixTracks order index is there under the name the schema uses");
                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_mixtracks_track'") == "1",
                    "and the one a migrated library never had");
                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_mixtracks_order'") == "0",
                    "the old name it carried instead is gone");

                report.check(scalar("SELECT COUNT(*) FROM EQPresets") == "6", "the six factory EQ presets are there");
                report.check(scalar("SELECT COUNT(*) FROM ReverbPresets") == "7", "and the seven factory reverb presets");
                report.check(scalar("SELECT is_deletable FROM EQPresets WHERE name = 'Flat'") == "0", "a factory preset is not deletable");

                // The tracks that were already in the library have to be searchable, not just the ones
                // added from here on - which is the difference between creating the tables and
                // repairing the database.
                report.check(scalar("SELECT COUNT(*) FROM TracksSearchData") == "2", "the search content table was filled from the tracks already there");
                report.check(scalar("SELECT COUNT(*) FROM TracksSearchFTS WHERE TracksSearchFTS MATCH 'Findable'") == "1",
                    "and a track that was in the library before the repair can be found through the index");
            }

            // --- MixTracks, shaped the way the v6 rung really leaves it ---
            //
            // A version-shaped fixture, because the check above cannot see this: the v6 rung gives
            // MixTracks PRIMARY KEY(mix_id, track_id) and the schema a new database is built from has
            // no uniqueness on those columns at all. A mix may legitimately hold the same track twice
            // - MissingFileScanTask returns indices rather than track ids for exactly that reason -
            // and saveMix inserts each row with a plain INSERT. So on a library that migrated up the
            // ladder, saving such a mix fails its second row and rolls the whole save back, while on
            // a library created from scratch it works.
            //
            // The table is put back into its v6 shape by hand, the way the v29 fixture above does for
            // MixRecovery: nothing produces that shape any more.
            {
                const auto v6Path = workRoot / "v6-mixtracks.db";

                {
                    SqliteTrackDatabase fresh;
                    const auto created = fresh.connect(v6Path);
                    report.check(created.isOk(), std::format("a database for the MixTracks fixture could be created (said: '{}')", created.errorMessage));
                    if (!created.isOk())
                    {
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }
                }

                {
                    SqliteDatabase seed;
                    if (!seed.open(pathToString(v6Path)))
                    {
                        report.abort("Could not reopen the MixTracks fixture to age it.");
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }

                    // Foreign keys on, so the rows the fixture seeds are ones the real schema would
                    // have accepted - a mix and two tracks that exist, not invented ids.
                    const bool aged =
                        seed.execute("PRAGMA foreign_keys = ON;") &&
                        seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path, actual_path) VALUES "
                                     "(40, NULL, 'mixtracks', 'c:\\mixtracks', 'C:\\MixTracks');") &&
                        seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, title) VALUES "
                                     "(400, 40, 'one.mp3', 'One'), (401, 40, 'two.mp3', 'Two');") &&
                        seed.execute("INSERT INTO Mixes (mix_id, name) VALUES (9, 'MixTracks Fixture');") &&
                        seed.execute("DROP TABLE MixTracks;") &&
                        seed.execute("CREATE TABLE MixTracks(mix_id INTEGER NOT NULL, track_id INTEGER NOT NULL, "
                                     "order_in_mix INTEGER NOT NULL, mix_data TEXT NOT NULL, "
                                     "PRIMARY KEY(mix_id, track_id), "
                                     "FOREIGN KEY(mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE, "
                                     "FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE);") &&
                        seed.execute("CREATE INDEX idx_mixtracks_order ON MixTracks(mix_id, order_in_mix);") &&
                        seed.execute("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES "
                                     "(9, 400, 0, '{\"first\":true}'), (9, 401, 1, '{\"second\":true}');") &&
                        seed.execute("UPDATE SchemaInfo SET value = '31' WHERE key = 'schema_version';");
                    report.check(aged, "MixTracks could be put back into its v6 shape with rows in it");
                    if (!aged)
                    {
                        writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                        return 1;
                    }

                    // The fixture is only worth anything if the old shape really does refuse the second
                    // row, so that is established here rather than assumed.
                    SqliteStatement duplicate{seed, "INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (9, 400, 2, '{}');"};
                    report.check(duplicate.isValid() && !duplicate.execute(), "the v6 shape refuses a mix that holds the same track twice");
                }

                {
                    SqliteTrackDatabase migrated;
                    const auto connected = migrated.connect(v6Path);
                    report.check(connected.isOk(), std::format("the v6-shaped database migrates on open (said: '{}')", connected.errorMessage));
                }

                SqliteDatabase check;
                if (!check.open(pathToString(v6Path)))
                {
                    report.abort("Could not reopen the rebuilt MixTracks database.");
                    writeResultsFile(resultsPath, "jucyaudio migration self test", report);
                    return 1;
                }

                const auto scalar = [&check](const char *sql)
                {
                    SqliteStatement stmt{check, sql};
                    if (!stmt.isValid() || !stmt.getNextResult())
                    {
                        return std::string{"<query failed>"};
                    }
                    return stmt.isNull(0) ? std::string{"<null>"} : stmt.getText(0);
                };

                report.check(scalar("SELECT COUNT(*) FROM pragma_index_list('MixTracks') WHERE origin = 'pk'") == "0",
                    "the rebuilt MixTracks has no primary key on (mix_id, track_id)");

                // The rows, whole and in order - a rebuild that loses or reorders them would be worse
                // than the constraint it removes.
                report.check(scalar("SELECT COUNT(*) FROM MixTracks") == "2", "both rows survived the rebuild");
                report.check(scalar("SELECT track_id FROM MixTracks WHERE mix_id = 9 AND order_in_mix = 0") == "400", "the first row is intact");
                report.check(scalar("SELECT mix_data FROM MixTracks WHERE mix_id = 9 AND order_in_mix = 0") == "{\"first\":true}",
                    "and carries the data it was seeded with");
                report.check(scalar("SELECT track_id FROM MixTracks WHERE mix_id = 9 AND order_in_mix = 1") == "401", "so is the second");
                report.check(scalar("SELECT mix_data FROM MixTracks WHERE mix_id = 9 AND order_in_mix = 1") == "{\"second\":true}",
                    "with its own data, not the other row's");

                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_mixtracks_mix_order'") == "1",
                    "the indexes the drop took with it are back");
                report.check(scalar("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'idx_mixtracks_track'") == "1",
                    "including the one only a fresh schema used to have");

                {
                    // The point of the whole exercise: the second copy of a track now goes in.
                    SqliteStatement duplicate{check, "INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (9, 400, 2, '{}');"};
                    report.check(duplicate.isValid() && duplicate.execute(), "a mix can now hold the same track twice");
                }

                {
                    // And the foreign keys came through the rebuild. Enforcement is switched on
                    // explicitly: SqliteDatabase::open does not, so without this the key would be
                    // recorded and ignored and this check would pass on a table that had lost it.
                    report.check(check.execute("PRAGMA foreign_keys = ON;"), "foreign key enforcement could be switched on");
                    SqliteStatement orphan{check, "INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) VALUES (9, 99999, 3, '{}');"};
                    report.check(orphan.isValid() && !orphan.execute(), "the rebuilt table still refuses a row pointing at a track that does not exist");
                }
            }

            // --- The databases that really were version 12, run all the way up the ladder ---
            //
            // This is the check the block above cannot be. The fixture is not built from the current
            // schema and then aged by a stamp: it is the initialSqlStatements array copied out of commit
            // d34e3bc, whose latestSchemaVersion is 12, so every rung from 13 to 32 runs against the
            // shape a library created at that version really had. See Tests/SchemaV12Fixture.h.
            //
            // Two shapes are climbed, because they are missing different things and take different
            // branches. They are not every shape a version-12 database could have - one migrated from
            // below v11 carries other rung-only objects, and rungs 2 to 12 are not exercised by either
            // of these; that is the same limit as the fixture's own. Not tracked anywhere: the task
            // that asked for a frozen old-schema fixture was closed by the work this comment sits in,
            // and the residual limit was accepted with it rather than carried forward:
            //  - created from scratch, which never got the search tables (the v12 rung made those, and
            //    initialSqlStatements did not) - the divergence v32 exists to repair, frozen as it was;
            //  - migrated up from an earlier version, which ran that rung and does have them. It is the
            //    only one of the two that reaches the v25 rung with something to sync.
            //
            // The comparison is structural rather than textual, because text cannot work here: SQLite
            // keeps a CREATE statement as written and ALTER TABLE ADD COLUMN appends to it, so a table
            // twenty rungs old never spells itself the way today's initialSqlStatements does even when
            // the two are the same table. readSchemaStructure says what the difference is.
            {
                const auto freshPath = workRoot / "v32-fresh.db";

                SqliteTrackDatabase freshDb;
                const auto createdFresh = freshDb.connect(freshPath);
                report.check(createdFresh.isOk(),
                    std::format("a new database to compare the aged ones against could be created (said: '{}')", createdFresh.errorMessage));

                const auto freshStructure = readSchemaStructure(freshPath, report);
                report.check(!freshStructure.empty(), std::format("the new database has a structure to compare ({} objects)", freshStructure.size()));

                // @param withSearch Whether the fixture also runs the search objects the v12 rung
                //        created, which is what tells the two real v12 shapes apart.
                const auto climbAndCompare = [&](const std::string &label, const std::filesystem::path &agedPath, bool withSearch)
                {
                    bool built = false;
                    {
                        SqliteDatabase seed;
                        if (!seed.open(pathToString(agedPath)))
                        {
                            report.check(false, std::format("the {} fixture database could be created", label));
                            return;
                        }

                        built = true;
                        for (const auto *sql : schemaV12Statements)
                        {
                            if (!seed.execute(sql))
                            {
                                report.check(false, std::format("the {} fixture schema could be built (failed on: {})", label, seed.getLastError()));
                                built = false;
                                break;
                            }
                        }

                        if (built && withSearch)
                        {
                            for (const auto *sql : schemaV12SearchStatements)
                            {
                                if (!seed.execute(sql))
                                {
                                    report.check(false,
                                        std::format("the {} fixture's search objects could be built (failed on: {})", label, seed.getLastError()));
                                    built = false;
                                    break;
                                }
                            }
                        }

                        if (built)
                        {
                            // Rows, not just tables. A rung that rebuilds a table can lose what was in
                            // it, and an empty database is the one case where that never shows. The mix
                            // holds the same track twice on purpose: at 12 nothing stopped it, and it is
                            // what the v6 primary key - which v32 removes - made impossible to save.
                            const bool seeded =
                                seed.execute("INSERT INTO SchemaInfo (key, value) VALUES ('schema_version', '12');") &&
                                seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'aged', 'c:\\aged');") &&
                                seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, title, artist_name, album_title) "
                                             "VALUES (1, 1, 'one.mp3', 'One', 'Aged Artist', 'Aged Album'), "
                                             "(2, 1, 'two.mp3', 'Two', 'Aged Artist', 'Aged Album');") &&
                                seed.execute("INSERT INTO Tags (tag_id, name) VALUES (1, 'aged-tag');") &&
                                seed.execute("INSERT INTO TrackTags (track_id, tag_id) VALUES (1, 1);") &&
                                seed.execute("INSERT INTO WorkingSets (ws_id, name) VALUES (1, 'Aged Working Set');") &&
                                seed.execute("INSERT INTO WorkingSetTracks (ws_id, track_id) VALUES (1, 1), (1, 2);") &&
                                seed.execute("INSERT INTO Mixes (mix_id, name) VALUES (1, 'Aged Mix');") &&
                                seed.execute("INSERT INTO MixTracks (mix_id, track_id, order_in_mix, mix_data) "
                                             "VALUES (1, 1, 0, '{}'), (1, 2, 1, '{}'), (1, 1, 2, '{}');") &&
                                seed.execute("INSERT INTO LibraryRoots (root_id, path) VALUES (1, 'c:\\aged');");
                            report.check(seeded,
                                std::format("the {} fixture could be given something to migrate (said: '{}')", label, seed.getLastError()));
                            built = seeded;
                        }
                    }

                    if (!built)
                    {
                        return;
                    }

                    // The same version-12 file, kept as it is, to be restored as a backup below.
                    auto asBackup = agedPath;
                    asBackup += ".as-backup";
                    std::error_code backupEc;
                    std::filesystem::copy_file(agedPath, asBackup, std::filesystem::copy_options::overwrite_existing, backupEc);

                    {
                        SqliteTrackDatabase aged;
                        const auto climbed = aged.connect(agedPath);
                        report.check(climbed.isOk(), std::format("the {} database climbs the whole ladder (said: '{}')", label, climbed.errorMessage));
                    }

                    {
                        SqliteDatabase reopened;
                        std::string reached;
                        if (reopened.open(pathToString(agedPath)))
                        {
                            SqliteStatement stmt{reopened, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
                            if (stmt.isValid() && stmt.getNextResult())
                            {
                                reached = stmt.getText(0);
                            }
                        }
                        report.check(!reached.empty() && reached == latestVersion,
                            std::format("the {} database ends up stamped at the version a new one is (said '{}', expected '{}')",
                                label,
                                reached,
                                latestVersion));

                        // The rows are still there. Twenty rungs, two of which rebuild a table.
                        const auto scalar = [&reopened](const char *sql)
                        {
                            SqliteStatement stmt{reopened, sql};
                            return (stmt.isValid() && stmt.getNextResult()) ? stmt.getText(0) : std::string{"<query failed>"};
                        };
                        report.check(scalar("SELECT COUNT(*) FROM Tracks") == "2", std::format("{}: both tracks came up the ladder", label));
                        report.check(scalar("SELECT COUNT(*) FROM MixTracks WHERE mix_id = 1") == "3",
                            std::format("{}: so did all three mix rows, including the second copy of the same track", label));
                        report.check(scalar("SELECT COUNT(*) FROM WorkingSetTracks WHERE ws_id = 1") == "2",
                            std::format("{}: and the working set kept its tracks", label));
                        report.check(scalar("SELECT COUNT(*) FROM WorkingSetTracks WHERE position IS NULL") == "0",
                            std::format("{}: each with a position, from the v33 rung", label));
                        report.check(parseSortOrderJson(scalar("SELECT sort_order FROM WorkingSets WHERE ws_id = 1")) == defaultWorkingSetSortOrder(),
                            std::format("{}: and the set, which had no sort, is saved as sorted by BPM ascending", label));
                        report.check(scalar("SELECT COUNT(*) FROM TracksSearchData") == "2",
                            std::format("{}: the search content is there for both tracks", label));
                    }

                    const auto agedStructure = readSchemaStructure(agedPath, report);
                    report.check(agedStructure == freshStructure,
                        std::format("the {} database ends up structurally identical to a new one ({} vs {} objects)",
                            label,
                            agedStructure.size(),
                            freshStructure.size()));

                    // Name what differs. "Two maps are not equal" is not a bug report, and the whole
                    // value of this check is in what it says when it fails.
                    if (agedStructure != freshStructure)
                    {
                        for (const auto &[name, facts] : freshStructure)
                        {
                            const auto it = agedStructure.find(name);
                            if (it == agedStructure.end())
                            {
                                report.note(std::format("{}: only in a new database: {}", label, name));
                                continue;
                            }
                            for (const auto &fact : facts)
                            {
                                if (std::ranges::find(it->second, fact) == it->second.end())
                                {
                                    report.note(std::format("{}: {}: only a new database has [{}]", label, name, fact));
                                }
                            }
                        }
                        for (const auto &[name, facts] : agedStructure)
                        {
                            const auto it = freshStructure.find(name);
                            if (it == freshStructure.end())
                            {
                                report.note(std::format("{}: only after the ladder: {}", label, name));
                                continue;
                            }
                            for (const auto &fact : facts)
                            {
                                if (std::ranges::find(it->second, fact) == it->second.end())
                                {
                                    report.note(std::format("{}: {}: only the ladder produces [{}]", label, name, fact));
                                }
                            }
                        }
                    }

                    // And as a backup (#113): a restore migrates a copy of it and compares what that holds, by name
                    // and with the indexes SQLite makes for constraints, against a new library. Twenty-four rungs of
                    // ALTER TABLE and rebuilt tables must not make an honest old backup look incomplete.
                    {
                        auto targetPath = agedPath;
                        targetPath += ".restore-target";
                        TrackLibrary target;
                        std::string error;
                        const bool restored = !backupEc && target.initialise(targetPath) && target.restoreFromBackup(asBackup, error);
                        std::vector<MixInfo> mixes;
                        if (restored)
                        {
                            target.getMixManager().getAllMixes(mixes);
                        }
                        report.check(restored && mixes.size() == 1 && mixes[0].name == "Aged Mix",
                            std::format("#113: the {} database is accepted as a backup and restored into a new library ({} mix(es), said '{}')",
                                label,
                                mixes.size(),
                                error));
                        target.shutdown();
                    }
                };

                if (!freshStructure.empty())
                {
                    climbAndCompare("v12-created-fresh", workRoot / "v12-aged.db", false);
                    climbAndCompare("v12-migrated-up", workRoot / "v12-with-search.db", true);
                }
            }

            // --- v36 (#124): three indexes, in a new database and in one that comes from 35, and the queries use them ---
            {
                const auto v35Path = workRoot / "v35.db";
                const auto freshPath = workRoot / "v36-fresh.db";
                {
                    SqliteTrackDatabase fresh;
                    SqliteTrackDatabase toAge;
                    report.check(fresh.connect(freshPath).isOk() && toAge.connect(v35Path).isOk(), "v36: two scratch databases could be created");
                }
                {
                    SqliteDatabase seed;
                    const bool seeded = seed.open(pathToString(v35Path)) && seed.execute("DROP INDEX idx_workingsettracks_track;") &&
                                        seed.execute("DROP INDEX idx_albums_folder;") && seed.execute("DROP INDEX idx_tracks_stats;") &&
                                        seed.execute("UPDATE SchemaInfo SET value = '35' WHERE key = 'schema_version';");
                    report.check(seeded, std::format("v36: a v35 database without the three indexes could be seeded ({})", seed.getLastError()));
                }
                {
                    SqliteTrackDatabase migrated;
                    report.check(migrated.connect(v35Path).isOk(), "v36: it migrates");
                }
                for (const auto &[label, path] : {std::pair{"new", freshPath}, std::pair{"migrated", v35Path}})
                {
                    SqliteDatabase check;
                    const bool opened = check.open(pathToString(path));
                    // The plan of a statement, its detail lines joined.
                    const auto plan = [&check](const std::string &sql)
                    {
                        std::string lines;
                        SqliteStatement stmt{check, "EXPLAIN QUERY PLAN " + sql};
                        while (stmt.isValid() && stmt.getNextResult())
                        {
                            lines += (lines.empty() ? "" : " | ") + stmt.getText(3);
                        }
                        return lines;
                    };
                    const auto uses = [&](const std::string &sql, const std::string &index, const std::string &what)
                    {
                        const auto lines = opened ? plan(sql) : std::string{"<not opened>"};
                        report.check(lines.find(index) != std::string::npos, std::format("v36: in a {} database {} uses {} ({})", label, what, index, lines));
                    };
                    uses("DELETE FROM WorkingSetTracks WHERE track_id = 1;", "idx_workingsettracks_track", "removing a track's working-set rows");
                    uses("SELECT album_id, title FROM Albums WHERE folder_id = 1 ORDER BY title COLLATE NOCASE;", "idx_albums_folder", "albums by folder");
                    uses("SELECT COUNT(*), COALESCE(SUM(filesize_bytes), 0), COALESCE(SUM(duration), 0) FROM Tracks", "idx_tracks_stats", "the library totals");
                }
            }

            // --- v37 (#202): the date-added index, in a new database and in one that comes from 36, and a page sorted
            // newest first walks it backwards instead of sorting the table ---
            {
                const auto v36Path = workRoot / "v36.db";
                const auto freshPath = workRoot / "v37-fresh.db";
                {
                    SqliteTrackDatabase fresh;
                    SqliteTrackDatabase toAge;
                    report.check(fresh.connect(freshPath).isOk() && toAge.connect(v36Path).isOk(), "v37: two scratch databases could be created");
                }
                {
                    SqliteDatabase seed;
                    const bool seeded = seed.open(pathToString(v36Path)) && seed.execute("DROP INDEX idx_tracks_date_added;") &&
                                        seed.execute("UPDATE SchemaInfo SET value = '36' WHERE key = 'schema_version';");
                    report.check(seeded, std::format("v37: a v36 database without the index could be seeded ({})", seed.getLastError()));
                }
                {
                    SqliteTrackDatabase migrated;
                    report.check(migrated.connect(v36Path).isOk(), "v37: it migrates");
                }
                for (const auto &[label, path] : {std::pair{"new", freshPath}, std::pair{"migrated", v36Path}})
                {
                    SqliteDatabase check;
                    std::string lines{"<not opened>"};
                    std::string version;
                    if (check.open(pathToString(path)))
                    {
                        lines.clear();
                        SqliteStatement stmt{check, "EXPLAIN QUERY PLAN SELECT track_id FROM Tracks ORDER BY date_added DESC, track_id DESC LIMIT 1024"};
                        while (stmt.isValid() && stmt.getNextResult())
                        {
                            lines += (lines.empty() ? "" : " | ") + stmt.getText(3);
                        }
                        SqliteStatement versionStmt{check, "SELECT value FROM SchemaInfo WHERE key = 'schema_version'"};
                        if (versionStmt.getNextResult())
                        {
                            version = versionStmt.getText(0);
                        }
                    }
                    report.check(version == "37" && lines.find("idx_tracks_date_added") != std::string::npos && lines.find("TEMP B-TREE") == std::string::npos,
                        std::format("v37: in a {} database at version {} a page sorted by date added, newest first, walks idx_tracks_date_added ({})",
                            label,
                            version,
                            lines));
                }
            }

            writeResultsFile(resultsPath, "jucyaudio migration self test", report);
            spdlog::info("[SelfTest] Migration finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

        int runBackupSelfTest(const std::filesystem::path &selfTestRoot)
        {
            Report report;
            const auto workRoot = selfTestRoot / "backup";
            const auto resultsPath = selfTestRoot / "backup-results.txt";
            const auto dbPath = workRoot / "walcheck.db";

            spdlog::info("[SelfTest] Starting backup self test. Root: {}", pathToString(selfTestRoot));

            std::error_code ec;
            std::filesystem::remove_all(workRoot, ec);
            std::filesystem::create_directories(workRoot, ec);
            if (ec)
            {
                report.abort(std::format("Could not create {}: {}", pathToString(workRoot), ec.message()));
                writeResultsFile(resultsPath, "jucyaudio backup self test", report);
                return 1;
            }

            // A row that exists only in the -wal file. The connection stays open across the backup, so
            // nothing checkpoints it into the main database - which is precisely the state a copy of that
            // main file would fail to capture, and the state a real library is in most of the time.
            constexpr const char *kMarker = "only-in-the-wal";
            {
                SqliteDatabase db;
                if (!db.open(pathToString(dbPath)))
                {
                    report.abort(std::format("Could not create the scratch database {}", pathToString(dbPath)));
                    writeResultsFile(resultsPath, "jucyaudio backup self test", report);
                    return 1;
                }

                const bool prepared = db.execute("PRAGMA journal_mode=WAL;") && db.execute("CREATE TABLE WalCheck (marker TEXT NOT NULL);") &&
                                      db.execute("INSERT INTO WalCheck (marker) VALUES ('only-in-the-wal');");
                report.check(prepared, "a WAL-mode scratch database was created with a committed row");
                if (!prepared)
                {
                    writeResultsFile(resultsPath, "jucyaudio backup self test", report);
                    return 1;
                }

                // Appended to the path rather than rebuilt from a string: pathToString hands back UTF-8,
                // and feeding that to the narrow path constructor puts it straight back through the
                // active code page - the very conversion this codebase uses pathToString to avoid.
                auto walPath = dbPath;
                walPath += "-wal";
                const auto walSize = std::filesystem::exists(walPath, ec) ? std::filesystem::file_size(walPath, ec) : 0;
                report.check(walSize > 0, std::format("the committed row is still in the -wal file ({} bytes), not the database", walSize));

                // Backed up while that connection is still open, exactly as it would be with the app
                // running. Forced, because there are no existing backups to age out and this test is
                // about the mechanism rather than the schedule.
                config::RootSettings settings;
                DatabaseBackupManager manager;
                const auto outcome = manager.performBackupCheck(settings.backupSettings.numberOfBackups.get(), dbPath, false, true, true);

                report.check(outcome.attempted, "the backup manager attempted a backup when forced");
                report.check(outcome.succeeded, std::format("the backup reports success (error: '{}')", outcome.errorMessage));
                report.check(!outcome.backupFile.empty() && std::filesystem::exists(outcome.backupFile, ec), "the backup file exists");

                // Nothing half-finished left lying around under a name that would later be counted,
                // pruned against, and one day restored from.
                // Any .partial at all, not one predicted name: temporaries carry a unique per-attempt
                // suffix now, so checking a computed path would be checking one that never existed.
                size_t partials = 0;
                for (const auto &entry : std::filesystem::directory_iterator{workRoot, ec})
                {
                    partials += (entry.path().extension() == ".partial") ? 1 : 0;
                }
                report.check(partials == 0, std::format("no .partial file was left behind (found {})", partials));
                // Distinct from succeeded: a backup can be published correctly and still leave a
                // temporary behind if something held a handle on it. That is a warning, not a failure,
                // and the two should not be conflated here either.
                report.check(outcome.warningMessage.empty(), std::format("the backup reports no housekeeping warning (got: '{}')", outcome.warningMessage));

                if (outcome.succeeded)
                {
                    // The check the whole item exists for. A copy_file backup opens, has a WalCheck
                    // table, and has no rows in it.
                    SqliteDatabase restored;
                    if (restored.open(pathToString(outcome.backupFile)))
                    {
                        std::string found;
                        SqliteStatement stmt{restored};
                        const bool queried = stmt.query(
                            [&found, &stmt]() -> bool
                            {
                                found = stmt.getText(0);
                                return true;
                            },
                            "SELECT marker FROM WalCheck;");
                        report.check(queried && found == kMarker,
                            std::format("the backup contains the row that was only in the WAL (found '{}')", found));
                    }
                    else
                    {
                        report.check(false, "the backup file could be opened as a database");
                    }
                }
            }

            // #113: restoring from a backup. A restore that fails leaves the library open on the database it had;
            // one that succeeds opens the backup. Which database is open is told by the mixes it holds.
            {
                TrackLibrary library;
                const auto libraryPath = workRoot / "restore-library.db";
                const auto mixNames = [&library]()
                {
                    std::vector<MixInfo> mixes;
                    library.getMixManager().getAllMixes(mixes);
                    std::vector<std::string> names;
                    for (const auto &mix : mixes)
                    {
                        names.push_back(mix.name);
                    }
                    std::ranges::sort(names);
                    return names;
                };
                const auto addMix = [](const TrackLibrary &into, const std::string &name)
                {
                    MixInfo mix{};
                    mix.name = name;
                    std::vector<MixTrack> none;
                    return into.getMixManager().createOrUpdateMix(mix, none);
                };
                // Staging copies are named per attempt; any one left over is a leak - on Windows, typically a
                // connection to it that was never closed.
                const auto leftovers = [&workRoot]()
                {
                    size_t found = 0;
                    std::error_code ignored;
                    for (const auto &entry : std::filesystem::directory_iterator{workRoot, ignored})
                    {
                        found += pathToString(entry.path().filename()).find(".restoring") != std::string::npos ? 1 : 0;
                    }
                    return found;
                };

                const bool opened = library.initialise(libraryPath) && addMix(library, "before");
                config::RootSettings settings;
                DatabaseBackupManager manager;
                const auto backup = opened ? manager.performBackupCheck(settings.backupSettings.numberOfBackups.get(), libraryPath, false, true, true) : BackupOutcome{};
                const bool prepared = opened && backup.succeeded && addMix(library, "after");
                report.check(prepared, "#113: a scratch library with mix 'before', backed up, then given mix 'after'");
                if (prepared)
                {
                    const std::vector<std::string> current{"after", "before"};
                    const auto refused = [&](const std::filesystem::path &from, const std::string &what)
                    {
                        std::string error;
                        const bool restored = library.restoreFromBackup(from, error, std::chrono::milliseconds{300});
                        const auto left = leftovers();
                        report.check(!restored && !error.empty() && library.isInitialised() && mixNames() == current && left == 0,
                            std::format("#113: {} is refused, and the library is open on its own database, with nothing left beside it ({}; {} left)",
                                what,
                                error,
                                left));
                    };

                    refused(workRoot / "no-such-backup.db", "a missing backup");

                    const auto garbage = workRoot / "not-a-database.db";
                    {
                        std::ofstream out{garbage, std::ios::binary};
                        out << std::string(8192, 'x');
                    }
                    refused(garbage, "a backup that is not a database");

                    // Opens as an empty database; connect() would have made a new, empty library of it.
                    const auto empty = workRoot / "empty.db";
                    {
                        std::ofstream out{empty, std::ios::binary};
                    }
                    refused(empty, "an empty backup file");

                    // Real SQLite files that say they are a library and are not: SchemaInfo and nothing else. At an
                    // old version, migrating it fails, and connect() must close its connection doing so. At today's
                    // version nothing is created or migrated and connect() accepts it; the schema check refuses it.
                    std::string currentVersion;
                    {
                        SqliteDatabase live;
                        if (live.open(pathToString(libraryPath)))
                        {
                            SqliteStatement version{live, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
                            currentVersion = version.getNextResult() ? version.getText(0) : std::string{};
                        }
                    }
                    for (const auto &version : {std::string{"20"}, currentVersion})
                    {
                        const auto broken = workRoot / std::format("schema-info-only-v{}.db", version);
                        {
                            SqliteDatabase seed;
                            const bool seeded = !version.empty() && seed.open(pathToString(broken)) &&
                                                seed.execute("CREATE TABLE SchemaInfo (key TEXT PRIMARY KEY, value TEXT);") &&
                                                seed.execute(std::format("INSERT INTO SchemaInfo (key, value) VALUES ('schema_version', '{}');", version));
                            report.check(seeded, std::format("#113: a SQLite file holding only SchemaInfo, at version '{}', was made", version));
                        }
                        refused(broken, std::format("a file holding only SchemaInfo at version {}", version));
                    }

                    // The good backup, altered. Stamped at today's version, nothing creates or migrates it, so what
                    // it lacks it goes on lacking: one column, one index or one trigger short of a new library is
                    // refused, each named in the message. A table more than a new library has is not a reason.
                    const auto altered = [&](const std::string &name, const std::vector<std::string> &statements)
                    {
                        const auto file = workRoot / name;
                        std::error_code copyEc;
                        std::filesystem::copy_file(backup.backupFile, file, std::filesystem::copy_options::overwrite_existing, copyEc);
                        SqliteDatabase alter;
                        bool made = !copyEc && alter.open(pathToString(file));
                        for (const auto &statement : statements)
                        {
                            made = made && alter.execute(statement);
                        }
                        report.check(made, std::format("#113: the backup was copied to {} and altered ({})", name, alter.getLastError()));
                        return file;
                    };
                    const auto refusedNaming = [&](const std::filesystem::path &from, const std::string &what, const std::string &named)
                    {
                        // Whatever the library holds by now: earlier restores in this section have replaced it.
                        const auto before = mixNames();
                        std::string error;
                        const bool restored = library.restoreFromBackup(from, error, std::chrono::milliseconds{300});
                        report.check(!restored && error.find(named) != std::string::npos && library.isInitialised() && mixNames() == before && leftovers() == 0,
                            std::format("#113: {} is refused, naming '{}', and the library is open on its own database ({})", what, named, error));
                    };
                    refusedNaming(altered("no-column.db", {"ALTER TABLE MixRecovery DROP COLUMN restored_at;"}),
                        "a backup at today's version without MixRecovery.restored_at",
                        "column MixRecovery.restored_at");
                    refusedNaming(
                        altered("no-index.db", {"DROP INDEX idx_tracks_bpm;"}), "a backup at today's version without idx_tracks_bpm", "index idx_tracks_bpm");
                    refusedNaming(altered("no-trigger.db", {"DROP TRIGGER tracks_search_insert;"}),
                        "a backup at today's version without the tracks_search_insert trigger",
                        "trigger tracks_search_insert");

                    // Another connection holds the library's write lock for longer than the restore waits: the write
                    // fails, and the library - never closed while it waited - is unchanged.
                    {
                        SqliteDatabase holder;
                        const bool locked = holder.open(pathToString(libraryPath)) && holder.execute("BEGIN IMMEDIATE;");
                        report.check(locked, "#113: a second connection holds the library's write lock");
                        refused(backup.backupFile, "a restore while another connection holds the write lock");
                        holder.execute("ROLLBACK;");
                    }

                    // A good library with a different page size: SQLite will not copy into a WAL database with other
                    // pages, so the copy is converted first, and the restore succeeds.
                    const auto otherPageSize = workRoot / "page-size-8192.db";
                    {
                        SqliteDatabase seed;
                        const bool sized = seed.open(pathToString(otherPageSize)) && seed.execute("PRAGMA page_size=8192;") && seed.execute("VACUUM;");
                        seed.close();
                        TrackLibrary other;
                        const bool made = sized && other.initialise(otherPageSize) && addMix(other, "other");
                        other.shutdown();
                        report.check(made, "#113: a library with 8192-byte pages was made");
                    }
                    {
                        std::string error;
                        const bool restored = library.restoreFromBackup(otherPageSize, error);
                        report.check(restored && library.isInitialised() && mixNames() == std::vector<std::string>{"other"} && leftovers() == 0,
                            std::format("#113: a library with 8192-byte pages is restored into this one, and nothing is left beside it ({})", error));
                    }

                    // A table rebuilt without its constraints: every column is there, and the index SQLite keeps for
                    // UNIQUE(name) is not, so two presets could share a name.
                    refusedNaming(altered("no-unique.db",
                                      {"CREATE TABLE EQPresetsRebuilt AS SELECT * FROM EQPresets;",
                                          "DROP TABLE EQPresets;",
                                          "ALTER TABLE EQPresetsRebuilt RENAME TO EQPresets;"}),
                        "a backup whose EQPresets lost its UNIQUE constraint",
                        "index sqlite_autoindex_EQPresets_1");

                    // The schema whole and the content not: the first page of Mixes overwritten. It opens, answers
                    // for its version, and compares equal to a new library; the backup API would copy it as it is.
                    {
                        const auto damagedFile = altered("damaged-page.db", {});
                        int64_t rootPage = 0;
                        int64_t pageBytes = 0;
                        {
                            SqliteDatabase look;
                            if (look.open(pathToString(damagedFile)))
                            {
                                SqliteStatement stmt{
                                    look, "SELECT (SELECT rootpage FROM sqlite_master WHERE name = 'Mixes'), (SELECT page_size FROM pragma_page_size);"};
                                if (stmt.getNextResult())
                                {
                                    rootPage = stmt.getInt64(0);
                                    pageBytes = stmt.getInt64(1);
                                }
                            }
                        }
                        bool overwritten = false;
                        if (rootPage > 1 && pageBytes > 0)
                        {
                            std::fstream file{damagedFile, std::ios::in | std::ios::out | std::ios::binary};
                            file.seekp((rootPage - 1) * pageBytes);
                            const std::string garbage(static_cast<size_t>(pageBytes), '\xff');
                            file.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
                            overwritten = file.good();
                        }
                        report.check(overwritten, std::format("#113: page {} of a copy of the backup, where Mixes starts, was overwritten", rootPage));
                        refusedNaming(damagedFile, "a backup with a damaged data page", "is damaged");
                    }

                    // An older backup: at 35 and without the indexes v36 adds. The copy is migrated before it is
                    // compared, so it is complete, and it is restored. With a table of its own, which is allowed.
                    {
                        const auto older = altered("older-with-extra.db",
                            {"DROP INDEX idx_workingsettracks_track;",
                                "DROP INDEX idx_albums_folder;",
                                "DROP INDEX idx_tracks_stats;",
                                "UPDATE SchemaInfo SET value = '35' WHERE key = 'schema_version';",
                                "CREATE TABLE SomethingOfItsOwn (x INTEGER);",
                                "INSERT INTO Mixes (name) VALUES ('older');"});
                        std::string error;
                        const bool restored = library.restoreFromBackup(older, error);
                        std::string version;
                        std::string indexes;
                        {
                            SqliteDatabase after;
                            if (after.open(pathToString(libraryPath)))
                            {
                                SqliteStatement stmt{after,
                                    "SELECT (SELECT value FROM SchemaInfo WHERE key = 'schema_version'), (SELECT COUNT(*) FROM sqlite_master WHERE name IN "
                                    "('idx_workingsettracks_track', 'idx_albums_folder', 'idx_tracks_stats', 'SomethingOfItsOwn'));"};
                                if (stmt.getNextResult())
                                {
                                    version = stmt.getText(0);
                                    indexes = stmt.getText(1);
                                }
                            }
                        }
                        report.check(restored && library.isInitialised() && mixNames() == std::vector<std::string>{"before", "older"} &&
                                         version == currentVersion && indexes == "4" && leftovers() == 0,
                            std::format("#113: a version-35 backup with a table of its own is migrated and restored (version {}, {} of 4 objects, said '{}')",
                                version,
                                indexes,
                                error));
                    }

                    // A restored library's albums (#73, round 2). Opening a library ran the album pass as part of
                    // the folder cache until #73; a restore reopens the library, so it runs the pass itself.
                    {
                        const auto albumSource = workRoot / "album-source.db";
                        const auto albumTarget = workRoot / "album-target.db";
                        bool seeded = false;
                        {
                            SqliteTrackDatabase source;
                            SqliteDatabase seed;
                            seeded = source.connect(albumSource).isOk() && seed.open(pathToString(albumSource)) &&
                                     seed.execute("INSERT INTO Folders (folder_id, parent_id, name, root_path) VALUES (1, NULL, 'kept', 'c:\\kept');") &&
                                     seed.execute("INSERT INTO Tracks (track_id, folder_id, filename, artist_name, album_title) VALUES "
                                                  "(1, 1, 'k1.mp3', 'Kept Artist', 'Kept Album'), "
                                                  "(2, 1, 'k2.mp3', 'Kept Artist', 'Kept Album');");
                        }
                        TrackLibrary target;
                        std::string albumError;
                        const bool albumRestored = seeded && target.initialise(albumTarget) && target.restoreFromBackup(albumSource, albumError);
                        std::string albums{"?"};
                        {
                            SqliteDatabase file;
                            if (file.open(pathToString(albumTarget)))
                            {
                                SqliteStatement stmt{file, "SELECT COUNT(*) FROM Albums WHERE album_artist = 'Kept Artist' AND title = 'Kept Album';"};
                                albums = stmt.isValid() && stmt.getNextResult() ? stmt.getText(0) : std::string{"?"};
                            }
                        }
                        report.check(seeded && albumRestored && target.isInitialised() && albums == "1",
                            std::format("#73: a restored library has the album of a folder whose tracks name one (seeded: {}, restored: {}, {} album(s), "
                                        "said '{}')",
                                seeded,
                                albumRestored,
                                albums,
                                albumError));
                        target.shutdown();
                    }

                    // The startup album pass and a reopen (#73, round 3). The pass runs on a worker the library
                    // starts once the main window is up, and a restore closes and reopens the library on the
                    // message thread. A pass that arrived in between would run on a connection being closed, or
                    // reopened and not yet set up: foreign keys are off until connect() turns them on. shutdown()
                    // waits for the worker first. Forced here: the worker is held until the reopen has begun and
                    // then a second longer, which without that wait would put its pass after the reopen returned.
                    {
                        TrackLibrary raced;
                        const bool raceStarted = raced.initialise(workRoot / "album-race.db");
                        const auto testThread = std::this_thread::get_id();
                        std::atomic<bool> reopening{false};
                        std::atomic<bool> workerPassRan{false};
                        bool reopenedRace = false;
                        std::string raceError;
                        if (raceStarted)
                        {
                            auto &racedFolders = dynamic_cast<SqliteFolderDatabase &>(raced.getFolderDatabase());
                            SqliteDatabaseTestAccess::setBeforeAlbumDiscovery(raced,
                                [&reopening]
                                {
                                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
                                    while (!reopening && std::chrono::steady_clock::now() < deadline)
                                    {
                                        std::this_thread::sleep_for(std::chrono::milliseconds{1});
                                    }
                                    std::this_thread::sleep_for(std::chrono::seconds{1});
                                });
                            // The reopen runs the pass itself, on this thread; only the worker's counts here.
                            SqliteDatabaseTestAccess::setAfterAlbumReads(racedFolders,
                                [&workerPassRan, testThread]
                                {
                                    if (std::this_thread::get_id() != testThread)
                                    {
                                        workerPassRan = true;
                                    }
                                });
                            raced.startAlbumDiscovery();
                            reopening = true;
                            reopenedRace = raced.reopenAfterRestore(raceError);
                        }
                        const bool ranBeforeReopenReturned = workerPassRan.load();
                        raced.waitForAlbumDiscovery();
                        if (raceStarted)
                        {
                            SqliteDatabaseTestAccess::setAfterAlbumReads(dynamic_cast<SqliteFolderDatabase &>(raced.getFolderDatabase()), {});
                            SqliteDatabaseTestAccess::setBeforeAlbumDiscovery(raced, {});
                        }
                        report.check(raceStarted && reopenedRace && ranBeforeReopenReturned,
                            std::format("#73: a reopen waits for the startup album pass, which therefore runs before the library is closed "
                                        "(opened: {}, reopened: {}, worker's pass done before the reopen returned: {}, said '{}')",
                                raceStarted,
                                reopenedRace,
                                ranBeforeReopenReturned,
                                raceError));
                        raced.shutdown();
                    }

                    // The two halves, as the application runs them (#158): the write, which leaves the library
                    // object alone - it is const - and after which the library is still open; then the reopen.
                    // A folder the backup does not hold tells them apart: the write leaves it in the folder cache,
                    // which still describes the database that was there, and the reopen rebuilds the cache.
                    const auto onlyNow = library.getFolderDatabase().findOrCreateFolderByPath(workRoot / "a-folder-the-backup-does-not-hold");
                    const auto cached = [&library, onlyNow]()
                    {
                        // By name: the id may be given to another folder later.
                        const auto folder = library.getFolderDatabase().getFolderById(onlyNow);
                        return folder.has_value() && folder->name == "a-folder-the-backup-does-not-hold";
                    };
                    const auto folderRows = [&libraryPath]()
                    {
                        SqliteDatabase file;
                        if (!file.open(pathToString(libraryPath)))
                        {
                            return std::string{"?"};
                        }
                        SqliteStatement stmt{file, "SELECT COUNT(*) FROM Folders WHERE name = 'a-folder-the-backup-does-not-hold';"};
                        return stmt.isValid() && stmt.getNextResult() ? stmt.getText(0) : std::string{"?"};
                    };
                    const bool cachedBefore = onlyNow > 0 && cached();
                    std::string error;
                    const TrackLibrary &asWorker = library;
                    const bool written = asWorker.writeBackupIntoLibrary(backup.backupFile, error);
                    report.check(cachedBefore && written && library.isInitialised() && cached() && leftovers() == 0,
                        std::format("#158: writing a good backup into the library leaves it open and its caches as they were, with nothing left beside it "
                                    "(folder cached before: {}, after the write: {}; said '{}')",
                            cachedBefore,
                            cached(),
                            error));
                    const bool reopened = written && library.reopenAfterRestore(error);
                    report.check(reopened && library.isInitialised() && !cached() && mixNames() == std::vector<std::string>{"before"},
                        std::format("#158: and reopened, the library is the backup and its caches are rebuilt (folder still cached: {}, rows in the "
                                    "file: {}; said '{}')",
                            cached(),
                            folderRows(),
                            error));

                    // The restore as the application runs it, in a TaskDialog, and the dialog closed by its title bar
                    // while the write is still waiting for another connection's lock. The dialog's own completion
                    // callback dies with it; the write commits all the same, and the reopen has to follow.
                    {
                        const bool changed = addMix(library, "during");
                        const auto another = library.getFolderDatabase().findOrCreateFolderByPath(workRoot / "another-folder-the-backup-does-not-hold");
                        const auto anotherCached = [&library, another]()
                        {
                            const auto folder = library.getFolderDatabase().getFolderById(another);
                            return folder.has_value() && folder->name == "another-folder-the-backup-does-not-hold";
                        };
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

                        SqliteDatabase holder;
                        const bool locked = holder.open(pathToString(libraryPath)) && holder.execute("BEGIN IMMEDIATE;");

                        // What the posted call does, and whether this block is still there for it to do it to.
                        struct AfterWrite
                        {
                            bool alive{true};
                            int calls{0};
                            bool reopened{false};
                            std::string error;
                        };
                        const auto afterWrite = std::make_shared<AfterWrite>();
                        auto *task = new jucyaudio::ui::DatabaseRestoreTask{library,
                            backup.backupFile,
                            [afterWrite, &library]()
                            {
                                if (afterWrite->alive)
                                {
                                    ++afterWrite->calls;
                                    afterWrite->reopened = library.reopenAfterRestore(afterWrite->error);
                                }
                            }};
                        const juce::String dialogTitle{"SelfTest Restore"};
                        jucyaudio::ui::TaskDialog::launch(dialogTitle, task);
                        task->release(REFCOUNT_DEBUG_ARGS);
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(300);

                        auto *dialog = dynamic_cast<juce::DocumentWindow *>(windowNamed(dialogTitle));
                        const bool stillWaiting = changed && locked && another > 0 && anotherCached() && dialog != nullptr && afterWrite->calls == 0 &&
                                                  mixNames() == std::vector<std::string>{"before", "during"};
                        report.check(stillWaiting,
                            std::format("#113: a restore runs in its dialog and waits for a lock another connection holds (dialog: {}, posted calls: {})",
                                dialog != nullptr,
                                afterWrite->calls));

                        // The lock goes shortly after the close: the dialog's destructor is by then waiting for the
                        // worker, which is waiting for the lock.
                        std::thread releaser{[&holder]()
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds{500});
                                holder.execute("ROLLBACK;");
                            }};
                        if (dialog != nullptr)
                        {
                            dialog->closeButtonPressed();
                        }
                        for (int waited = 0; waited < 300 && afterWrite->calls == 0; ++waited)
                        {
                            juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                        }
                        releaser.join();
                        juce::MessageManager::getInstance()->runDispatchLoopUntil(50);

                        report.check(afterWrite->calls == 1 && afterWrite->reopened && windowNamed(dialogTitle) == nullptr && library.isInitialised() &&
                                         !anotherCached() && mixNames() == std::vector<std::string>{"before"} && leftovers() == 0,
                            std::format("#113: closed by its title bar while it waited, the restore still commits and the library is reopened on it "
                                        "(posted calls: {}, reopened: {}, dialog gone: {}, folder still cached: {}, said '{}')",
                                afterWrite->calls,
                                afterWrite->reopened,
                                windowNamed(dialogTitle) == nullptr,
                                anotherCached(),
                                afterWrite->error));
                        afterWrite->alive = false;
                    }
                }
                library.shutdown();
            }

            writeResultsFile(resultsPath, "jucyaudio backup self test", report);
            spdlog::info("[SelfTest] Backup test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

    } // namespace tests
} // namespace jucyaudio
