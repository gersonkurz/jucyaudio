#pragma once

/*
 * This file is part of jucyaudio.
 * Copyright (C) 2025 Gerson Kurz <not@p-nand-q.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include <Tests/SchemaV12Fixture.h>
#include <Tests/SelfTests.h>

#include <Audio/AudioUtils.h>
#include <Audio/ExportMixToM3U.h>
#include <Audio/ExportMixToMp3.h>
#include <Audio/ExportMixToWav.h>
#include <Audio/Includes/ActiveExportSettings.h>
#include <Audio/MixExporter.h>
#include <Audio/MixPlaybackEngine.h>
#include <Audio/MixRecoveryM3U.h>
#include <Config/toml_backend.h>
#include <Database/BackgroundTasks/BpmAnalysisTask.h>
#include <Database/BackgroundTasks/EnergyAnalysisTask.h>
#include <Database/BackgroundTasks/EnergyAnalyzer.h>
#include <Database/BackgroundTasks/MissingFileCheckTask.h>
#include <Database/BackgroundTasks/Mp3QuickCheck.h>
#include <Database/BackgroundTasks/TransitionCalculator.h>
#include <Database/BackgroundTasks/WaveformLoadingTask.h>
#include <Database/DatabaseBackupManager.h>
#include <Database/Includes/AlbumInfo.h>
#include <Database/Includes/IAlbumManager.h>
#include <Database/Includes/MixInfo.h>
#include <Database/Includes/MixRecoveryEntry.h>
#include <Database/Includes/TrackQueryArgs.h>
#include <Database/Nodes/AlbumsNode.h>
#include <Database/Nodes/BaseNode.h>
#include <Database/Nodes/LibraryNode.h>
#include <Database/Nodes/MixNode.h>
#include <Database/Nodes/RootNode.h>
#include <Database/Nodes/VirtualFolderNode.h>
#include <Database/Nodes/VirtualFoldersOverview.h>
#include <Database/Nodes/WorkingSetNode.h>
#include <Database/Scanners/Id3TagScanner.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteFolderDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteStatementConstruction.h>
#include <Database/Sqlite/SqliteTrackDatabase.h>
#include <Database/Sqlite/SqliteTransaction.h>
#include <Database/Sqlite/SqliteWorkingSetManager.h>
#include <Database/TrackLibrary.h>
#include <Database/TrackScanner.h>
#include <Database/UndoManager.h>
#include <UI/CreateMixDialogComponent.h>

#include <Audio/Equalizer.h>
#include <Audio/Plugins/MasterPluginChainPersistence.h>
#include <Audio/Plugins/PluginChain.h>
#include <Audio/Reverb.h>
#include <UI/ConfirmBox.h>
#include <UI/ThemeManager.h>
#include <UI/CreateWorkingSetDialogComponent.h>
#include <UI/DataViewComponent.h>
#include <UI/DatabaseRestoreTask.h>
#include <UI/DynamicColumnManager.h>
#include <UI/DynamicToolbarComponent.h>
#include <UI/EditMixMetaDataDialog.h>
#include <UI/EnhancedPlayerComponent.h>
#include <UI/ExportMixDialog.h>
#include <UI/LibraryRootsComponent.h>
#include <UI/BatchExportDialog.h>
#include <UI/BatchExportProgressDialog.h>
#include <UI/MainComponent.h>
#include <UI/MarkerEditDialog.h>
#include <UI/MarkerRulerComponent.h>
#include <UI/MixEditorComponent.h>
#include <UI/NavigationPanelComponent.h>
#include <UI/PlaybackController.h>
#include <UI/Settings.h>
#include <UI/SingletonDialog.h>
#include <UI/SplashScreenComponent.h>
#include <UI/TaskDialog.h>
#include <UI/TimelineComponent.h>
#include <UI/VUMeterComponent.h>
#include <UI/ViewTotals.h>
#include <UI/Visualizer/ProjectMComponent.h>
#include <Utils/AssortedUtils.h>
#include <Utils/LoggingUtils.h>
#include <Utils/StringWriter.h>

#include <nlohmann/json.hpp>

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <lame.h>

// TagLib, for the compressed-frame fixture: read the way the scanner reads, then ask the tag what it
// parsed. tzlib.h is not part of TagLib's public API, but the build already puts the toolkit
// directory on the include path for exactly this kind of internal header, and it is the only place
// TagLib says whether it was built with a zlib at all.
#include "id3v2frame.h"
#include "id3v2tag.h"
#include "mpegfile.h"
#include "tzlib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <future>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace jucyaudio
{
    namespace util
    {
        /// @brief Takes and gives back a SettingsHandoff's guard, as the message thread does mid-write.
        struct SettingsHandoffTestAccess
        {
            template <typename T> static bool hold(SettingsHandoff<T> &handoff)
            {
                return !handoff.m_guard.test_and_set(std::memory_order_acquire);
            }

            template <typename T> static void release(SettingsHandoff<T> &handoff)
            {
                handoff.m_guard.clear(std::memory_order_release);
            }
        };
    } // namespace util

    namespace database
    {
        /// @brief How many prepared statements are still open on a connection.
        ///
        /// sqlite3_close refuses to close a connection while any are, so a leaked statement keeps the
        /// connection open for good. Counting them is the only way to see the leak from outside.
        struct SqliteDatabaseTestAccess
        {
            /// @brief The SQL a statement was prepared with.
            static std::string sqlOf(const SqliteStatement &stmt)
            {
                const char *text = stmt.m_statement != nullptr ? sqlite3_sql(stmt.m_statement) : nullptr;
                return text != nullptr ? std::string{text} : std::string{};
            }

            /// @brief Runs `between` inside discoverAlbums, after its reads and before its writes (#73).
            static void setAfterAlbumReads(SqliteFolderDatabase &folders, std::function<void()> between)
            {
                folders.m_afterAlbumReadsForTest = std::move(between);
            }

            /// @brief Runs `before` on the library's album worker before its pass (#73).
            static void setBeforeAlbumDiscovery(TrackLibrary &library, std::function<void()> before)
            {
                library.m_beforeAlbumDiscoveryForTest = std::move(before);
            }

            /// @brief The library's own connection, for counting what a node runs on it.
            static SqliteDatabase &connectionOf(SqliteTrackDatabase &tracks)
            {
                return tracks.m_db;
            }

            /// @brief Counts the statements run on a connection while `work` runs; -1 if counting could not start.
            ///
            /// The trace callback points at a local, so it is removed on every way out of here, an exception
            /// included - a later statement on this shared connection would otherwise write through it.
            template <typename Work> static int statementsRunBy(SqliteDatabase &db, Work &&work)
            {
                int count = 0;
                const auto traced = sqlite3_trace_v2(
                    db.m_db,
                    SQLITE_TRACE_STMT,
                    [](unsigned, void *context, void *, void *sql) -> int
                    {
                        // A statement SQLite runs inside another - a trigger's, or the reads FTS5 makes in its
                        // own index tables for a MATCH - is reported with text that begins with "--". Those are
                        // part of the statement that was asked for, not statements the code under test ran.
                        const auto *text = static_cast<const char *>(sql);
                        if (text != nullptr && text[0] == '-' && text[1] == '-')
                        {
                            return 0;
                        }
                        ++*static_cast<int *>(context);
                        return 0;
                    },
                    &count);
                if (traced != SQLITE_OK)
                {
                    return -1;
                }
                struct Untrace
                {
                    sqlite3 *connection;
                    ~Untrace()
                    {
                        sqlite3_trace_v2(connection, 0, nullptr, nullptr);
                    }
                } untrace{db.m_db};
                work();
                return count;
            }

            /// @brief The text of every statement run on a connection while `work` runs, nested ones left out as
            ///        statementsRunBy leaves them out.
            template <typename Work> static std::vector<std::string> sqlRunBy(SqliteDatabase &db, Work &&work)
            {
                std::vector<std::string> statements;
                sqlite3_trace_v2(
                    db.m_db,
                    SQLITE_TRACE_STMT,
                    [](unsigned, void *context, void *, void *sql) -> int
                    {
                        const auto *text = static_cast<const char *>(sql);
                        if (text != nullptr && !(text[0] == '-' && text[1] == '-'))
                        {
                            static_cast<std::vector<std::string> *>(context)->emplace_back(text);
                        }
                        return 0;
                    },
                    &statements);
                struct Untrace
                {
                    sqlite3 *connection;
                    ~Untrace()
                    {
                        sqlite3_trace_v2(connection, 0, nullptr, nullptr);
                    }
                } untrace{db.m_db};
                work();
                return statements;
            }

            /// @brief Counts the transactions committed on a connection while `work` runs, autocommits included.
            template <typename Work> static int commitsRunBy(SqliteDatabase &db, Work &&work)
            {
                int count = 0;
                sqlite3_commit_hook(
                    db.m_db,
                    [](void *context) -> int
                    {
                        ++*static_cast<int *>(context);
                        return 0; // let the commit go ahead
                    },
                    &count);
                struct Unhook
                {
                    sqlite3 *connection;
                    ~Unhook()
                    {
                        sqlite3_commit_hook(connection, nullptr, nullptr);
                    }
                } unhook{db.m_db};
                work();
                return count;
            }

            static int openStatements(SqliteDatabase &db)
            {
                int count = 0;
                for (auto *stmt = sqlite3_next_stmt(db.m_db, nullptr); stmt != nullptr; stmt = sqlite3_next_stmt(db.m_db, stmt))
                {
                    ++count;
                }
                return count;
            }
        };

        /// @brief LC_CTYPE set to the given locale while this lives, and put back however the scope is left.
        ///
        /// LC_CTYPE only: it is what decides the code page a std::string is read in when it is made into a path.
        /// "C" gives the state the app is in when it could not set its UTF-8 locale.
        class ScopedCTypeLocale final
        {
        public:
            explicit ScopedCTypeLocale(const char *name)
                : m_before{std::setlocale(LC_CTYPE, nullptr)}
            {
                std::setlocale(LC_CTYPE, name);
            }
            ~ScopedCTypeLocale()
            {
                std::setlocale(LC_CTYPE, m_before.c_str());
            }
            ScopedCTypeLocale(const ScopedCTypeLocale &) = delete;
            ScopedCTypeLocale &operator=(const ScopedCTypeLocale &) = delete;

        private:
            std::string m_before;
        };

        /// @brief A root manager that reports the roots it is given, for rebuildOfflineFoldersTable.
        class FixedRootManager final : public ILibraryRootManager
        {
        public:
            explicit FixedRootManager(std::vector<LibraryRootInfo> roots)
                : m_roots{std::move(roots)}
            {
            }

            std::vector<LibraryRootInfo> getAllRoots() const override
            {
                return m_roots;
            }
            DbResult getRootPaths(std::vector<std::string> &paths) const override
            {
                paths.clear();
                for (const auto &root : m_roots)
                {
                    paths.push_back(root.path);
                }
                return DbResult::success();
            }
            std::optional<LibraryRootInfo> addRoot(std::string_view) override
            {
                return std::nullopt;
            }
            bool updateRootPath(LibraryRootId, std::string_view) override
            {
                return false;
            }
            bool removeRoot(LibraryRootId) override
            {
                return false;
            }
            bool updateScanStats(LibraryRootId, std::optional<std::chrono::system_clock::time_point>) override
            {
                return false;
            }
            void refreshRootStatuses() override
            {
            }
            bool isRootOnline(LibraryRootId) const override
            {
                return false;
            }

        private:
            std::vector<LibraryRootInfo> m_roots;
        };
    } // namespace database

    namespace audio
    {
        /// @brief The names on the faults PluginChain has recorded but not yet reported.
        ///
        /// What reportPendingFaults puts in the log, before it puts it there. Reading it is the only
        /// way to check *which* plugin a fault is attributed to, which is the half of the recording
        /// that a count cannot see.
    } // namespace audio

    namespace database
    {
        /// @brief Runs a TrackScanner with a file read, a reader count and reader starts the check chooses.
        struct TrackScannerTestAccess
        {
            static void setReadFile(
                TrackScanner &scanner, std::function<ScannedFields(TrackInfo &, const std::filesystem::path &, std::vector<std::string> &)> readFile)
            {
                scanner.m_readFile = std::move(readFile);
            }

            static void setReadThreads(TrackScanner &scanner, unsigned int threads)
            {
                scanner.m_readThreads = threads;
            }

            static void setBeforeReaderStart(TrackScanner &scanner, std::function<void(size_t)> hook)
            {
                scanner.m_beforeReaderStart = std::move(hook);
            }
        };
    } // namespace database

    namespace database::background_tasks
    {
        /// @brief Runs a BpmAnalysisTask on a clock and with a worker count the check chooses.
        struct BpmAnalysisTaskTestAccess
        {
            static void setClock(BpmAnalysisTask &task, std::function<BatchClock::Clock::time_point()> now)
            {
                task.m_now = std::move(now);
            }

            static void setWorkerCount(BpmAnalysisTask &task, unsigned int workers)
            {
                task.m_workerCount = workers;
            }

            static void setBeforeWorkerStart(BpmAnalysisTask &task, std::function<void(size_t)> hook)
            {
                task.m_beforeWorkerStart = std::move(hook);
            }
        };

        /// @brief Runs an EnergyAnalysisTask with an analysis, a worker count and worker starts the check chooses.
        struct EnergyAnalysisTaskTestAccess
        {
            static void setAnalyze(EnergyAnalysisTask &task,
                std::function<EnergyAnalysisResult(const std::filesystem::path &, std::vector<unsigned char> *, const std::atomic<bool> *)> analyze)
            {
                task.m_analyze = std::move(analyze);
            }

            static void setWorkerCount(EnergyAnalysisTask &task, unsigned int workers)
            {
                task.m_workerCount = workers;
            }

            static void setBeforeWorkerStart(EnergyAnalysisTask &task, std::function<void(size_t)> hook)
            {
                task.m_beforeWorkerStart = std::move(hook);
            }
        };
    } // namespace database::background_tasks

    namespace ui
    {
        /// @brief The visualizer's GL-thread state, so a check can see which thread a call writes it from.
        struct ProjectMComponentTestAccess
        {
            static int &framesSinceLastSwitch(ProjectMComponent &component)
            {
                return component.m_framesSinceLastSwitch;
            }
            static bool randomPresetPending(const ProjectMComponent &component)
            {
                return component.m_pendingRandomPreset.load();
            }
            static int framesPerAutoSwitch(const ProjectMComponent &component)
            {
                return component.m_framesPerAutoSwitch;
            }
        };

        /// @brief The row a drop on the mix view would insert at, for the #161 check.
        struct ScalableTableListBoxTestAccess
        {
            static int dropTargetRow(const ScalableTableListBox &list)
            {
                return list.m_dropTargetRow;
            }
            static std::function<void(const std::vector<int> &, int)> &requestReorder(ScalableTableListBox &list)
            {
                return list.m_requestReorder;
            }
        };

        /// @brief A track's gain slider, so a check can drive it the way a mouse drag does.
        struct MixTrackComponentTestAccess
        {
            static juce::Slider &gainSlider(MixTrackComponent &component)
            {
                return component.m_gainSlider;
            }

            /// The envelope the view holds and draws, which an envelope drag edits before it reports (#231).
            static std::vector<EnvelopePoint> &envelope(MixTrackComponent &component)
            {
                return component.m_mixTrack.envelopePoints;
            }

            /// The marker a mouse-down took for dragging, by name ("none" if it took none), and a marker's x.
            static std::string draggedMarker(const MixTrackComponent &component)
            {
                using enum MixTrackComponent::MarkerType;
                switch (component.m_draggedMarker)
                {
                case CueStart:
                    return "cue start";
                case CueEnd:
                    return "cue end";
                case AttachFrom:
                    return "attach from";
                case AttachTo:
                    return "attach to";
                default:
                    return "none";
                }
            }
            static int cueStartX(const MixTrackComponent &component)
            {
                return component.getMarkerXPosition(MixTrackComponent::MarkerType::CueStart);
            }
            static int cueEndX(const MixTrackComponent &component)
            {
                return component.getMarkerXPosition(MixTrackComponent::MarkerType::CueEnd);
            }
            static int attachFromX(const MixTrackComponent &component)
            {
                return component.getMarkerXPosition(MixTrackComponent::MarkerType::AttachFrom);
            }
            static int attachToX(const MixTrackComponent &component)
            {
                return component.getMarkerXPosition(MixTrackComponent::MarkerType::AttachTo);
            }
        };
    } // namespace ui

    namespace audio
    {
        /// @brief Where each Equalizer band keeps its coefficients, and which bands process() runs.
        struct EqualizerTestAccess
        {
            static std::array<const float *, 10> coefficientStorage(Equalizer &eq)
            {
                auto &chain = eq.processorChain;
                return {chain.get<Equalizer::Band0Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band1Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band2Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band3Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band4Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band5Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band6Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band7Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band8Index>().state->coefficients.begin(),
                    chain.get<Equalizer::Band9Index>().state->coefficients.begin()};
            }

            static std::array<bool, 10> bandRuns(const Equalizer &eq)
            {
                return eq.m_bandRuns;
            }
        };

        /// @brief Reverb's settings handoff, so a check can hold it, and the settings it runs with.
        struct ReverbTestAccess
        {
            static util::SettingsHandoff<model::ReverbSettings> &pending(Reverb &reverb)
            {
                return reverb.pendingSettings;
            }

            static model::ReverbSettings current(const Reverb &reverb)
            {
                return reverb.currentSettings;
            }
        };

        struct PluginChainTestAccess
        {
            static std::vector<std::string> pendingFaultNames(const PluginChain &chain)
            {
                std::vector<std::string> names;
                for (size_t i = 0; i < chain.m_faultCount; ++i)
                {
                    names.emplace_back(chain.m_faults[i].name.data());
                }
                return names;
            }

            static size_t droppedFaults(const PluginChain &chain)
            {
                return chain.m_faultsDropped.load(std::memory_order_relaxed);
            }

            /// @brief The plugins the host has decided not to run, in chain order.
            static std::vector<bool> hostDisabledFlags(const PluginChain &chain)
            {
                std::vector<bool> flags;
                const auto state = chain.m_state.load();
                if (state)
                {
                    for (const auto &flag : state->hostDisabled)
                    {
                        flags.push_back(flag.load(std::memory_order_acquire));
                    }
                }
                return flags;
            }

            /// @brief Takes the guard, so the next record or drain finds it busy.
            ///
            /// This is how the failed-acquisition branches are reached without a second thread: they
            /// do not care who holds the flag, only that somebody does.
            static bool holdGuard(PluginChain &chain)
            {
                return !chain.m_faultGuard.test_and_set(std::memory_order_acquire);
            }

            static void releaseGuard(PluginChain &chain)
            {
                chain.m_faultGuard.clear(std::memory_order_release);
            }
        };

        /// @brief Where the engine's published state has placed its sources, and where they belong.
        ///
        /// The self-test fixtures are silent, so a source read from the wrong place sounds the same as one
        /// read from the right place. currentPositionInSourceSamples is written only when a source is
        /// placed, never while rendering, so it is a direct record of the last placement.
        struct MixPlaybackEngineTestAccess
        {
            static juce::int64 clock(const MixPlaybackEngine &engine)
            {
                return engine.m_currentPositionSamples.load();
            }

            /// @brief How many sources are placed differently from where `clock` puts them; -1 for no state.
            static int misplacedSources(const MixPlaybackEngine &engine, juce::int64 clock)
            {
                const auto state = engine.m_currentPlaybackState.load();
                if (!state || state->trackSources.empty())
                {
                    return -1;
                }
                int misplaced = 0;
                for (const auto &source : state->trackSources)
                {
                    const auto startMs = state->trackStartTimes[source->mixTrackIndex].count();
                    const auto start = static_cast<juce::int64>((startMs / 1000.0) * engine.m_sampleRate);
                    auto expected = std::max(juce::int64{0}, source->cueStartSamples);
                    if (clock >= start)
                    {
                        const auto inTrack = static_cast<juce::int64>((clock - start) * source->reader->sampleRate / engine.m_sampleRate);
                        expected = std::max(juce::int64{0}, inTrack + source->cueStartSamples);
                    }
                    misplaced += source->currentPositionInSourceSamples == expected ? 0 : 1;
                }
                return misplaced;
            }

            /// @brief The mix rows whose buffers are prepared, comma separated, in mix order (#151).
            static std::string preparedSources(MixPlaybackEngine &engine)
            {
                std::lock_guard windowLock{engine.m_windowMutex};
                std::string rows;
                if (const auto state = engine.m_currentPlaybackState.load())
                {
                    for (const auto &source : state->trackSources)
                    {
                        if (source && source->chainPrepared)
                        {
                            rows += std::format("{}{}", rows.empty() ? "" : ",", source->mixTrackIndex);
                        }
                    }
                }
                return rows;
            }

            /// @brief Where each ready source reads next in its file, as row:position, in mix order (#151).
            static std::string readPositions(const MixPlaybackEngine &engine)
            {
                std::string rows;
                if (const auto state = engine.m_currentPlaybackState.load())
                {
                    for (const auto &source : state->trackSources)
                    {
                        if (source && source->bufferReady.load())
                        {
                            rows += std::format("{}{}:{}", rows.empty() ? "" : ",", source->mixTrackIndex, source->buffered->getReadPosition());
                        }
                    }
                }
                return rows;
            }

            /// @brief Each source of the current state as row:ready/placement/placed at/reads at/block buffered, for
            /// the message of a failed check (#232). Reads atomics only; a snapshot, not a consistent one.
            static std::string windowSnapshot(const MixPlaybackEngine &engine, int blockSamples)
            {
                struct Row
                {
                    size_t row;
                    bool ready;
                    bool toPlace;
                    juce::int64 placedAt;
                    juce::int64 readsAt;
                    bool blockBuffered;
                };
                std::vector<Row> read;
                const auto state = engine.m_currentPlaybackState.load();
                if (state)
                {
                    read.reserve(state->trackSources.size());
                    for (const auto &source : state->trackSources)
                    {
                        if (source)
                        {
                            const bool ready = source->bufferReady.load();
                            read.push_back({source->mixTrackIndex,
                                ready,
                                source->needsPlacement.load(),
                                source->currentPositionInSourceSamples.load(),
                                ready && source->buffered ? source->buffered->getReadPosition() : -1,
                                ready && source->buffered && source->buffered->isBuffered(blockSamples)});
                        }
                    }
                }
                std::string rows;
                for (const auto &r : read)
                {
                    rows += std::format("{}{}:{}/{}/{}/{}/{}",
                        rows.empty() ? "" : " ",
                        r.row,
                        r.ready ? "ready" : "not-ready",
                        r.toPlace ? "to-place" : "placed",
                        r.placedAt,
                        r.readsAt,
                        r.blockBuffered);
                }
                return rows.empty() ? std::string{"no state"} : rows;
            }

            /// @brief Whether a state being built during playback waits to be published (#151). Takes no lock.
            static bool hasPending(const MixPlaybackEngine &engine)
            {
                return engine.m_pendingState.load() != nullptr;
            }

            /// @brief Runs `hook` on each warm-up thread for the row it has claimed, in states built from now on
            /// (#151). Message thread, before the mix is loaded.
            static void setInWarm(MixPlaybackEngine &engine, std::function<void(size_t)> hook)
            {
                engine.m_inWarmForTest = std::move(hook);
            }

            /// @brief How many sources the audio thread visited for the last block it mixed (#151).
            static int sourcesVisited(const MixPlaybackEngine &engine)
            {
                return engine.m_sourcesVisitedForTest.load();
            }

            /// @brief Opens MP3s with JUCE's own reader only, as on Windows, for states built from now on (#151).
            /// On macOS CoreAudio is registered first and opens them under another format name, which is not warmed.
            static void openMp3WithJuceOnly(MixPlaybackEngine &engine)
            {
                engine.m_formatManager.clearFormats();
                engine.m_formatManager.registerFormat(new juce::MP3AudioFormat(), true);
            }

            /// @brief How many retired states the engine still holds (#151). Under m_garbageMutex: the keeper sweeps
            /// them on its own thread.
            static size_t retiredStates(MixPlaybackEngine &engine)
            {
                std::lock_guard garbageLock{engine.m_garbageMutex};
                return engine.m_garbage.size();
            }

            /// @brief The state the engine plays, to tell an update in place from a rebuild (#217). Message thread.
            static const PlaybackState *currentState(const MixPlaybackEngine &engine)
            {
                return engine.m_currentPlaybackState.load().get();
            }

            /// @brief How many replaced gain tables the current state still holds (#217). Message thread.
            static size_t retiredRowGains(const MixPlaybackEngine &engine)
            {
                const auto state = engine.m_currentPlaybackState.load();
                return state ? state->retiredRowGains.size() : 0;
            }

            /// @brief A copy of row `row`'s entry in the current gain table, a default one if there is none (#217).
            static PlaybackState::RowGain rowGain(const MixPlaybackEngine &engine, size_t row)
            {
                const auto state = engine.m_currentPlaybackState.load();
                const auto gains = state ? state->rowGains.load() : nullptr;
                return gains && row < gains->size() ? (*gains)[row] : PlaybackState::RowGain{};
            }

            /// @brief How often a wait for the window gave up (#221).
            static int windowWaitsTimedOut(const MixPlaybackEngine &engine)
            {
                return engine.m_windowWaitsTimedOutForTest.load();
            }

            /// @brief Runs `hook` in the keeper's turn, under m_windowMutex, before it chooses the window; empty to clear.
            static void setInTurn(MixPlaybackEngine &engine, std::function<void()> hook)
            {
                std::lock_guard windowLock{engine.m_windowMutex};
                engine.m_inTurnForTest = std::move(hook);
            }

            /// @brief Runs `hook` where the keeper reads, without m_windowMutex, before it fills; empty to clear.
            /// The keeper takes it under the lock, so it applies from the next turn.
            static void setInRead(MixPlaybackEngine &engine, std::function<void()> hook)
            {
                std::lock_guard windowLock{engine.m_windowMutex};
                engine.m_inReadForTest = std::move(hook);
            }

            /// @brief Runs `hook` in the audio callback once it is in flight. Only while no callback runs.
            static void setInCallback(MixPlaybackEngine &engine, std::function<void()> hook)
            {
                engine.m_inCallbackForTest = std::move(hook);
            }
        };
    } // namespace audio

    namespace ui
    {
        extern std::string g_strConfigFilename;

        /// @brief The scan dialog's backup checkbox and what it drives, for the #69 checks.
        struct LibraryRootsTestAccess
        {
            static juce::ToggleButton &backupFirst(LibraryRootsComponent &roots)
            {
                return roots.m_backupFirstToggle;
            }
            static juce::ToggleButton &removeMissing(LibraryRootsComponent &roots)
            {
                return roots.m_removeMissingFilesToggle;
            }
            static juce::TableListBox &table(LibraryRootsComponent &roots)
            {
                return roots.m_rootFoldersTable;
            }
            static std::filesystem::path &backupSource(LibraryRootsComponent &roots)
            {
                return roots.m_backupSource;
            }
            static bool backUp(LibraryRootsComponent &roots)
            {
                return roots.backUpBeforeScan();
            }
            static void scan(LibraryRootsComponent &roots)
            {
                roots.scanSelectedRoots();
            }
            static std::function<void(const juce::String &)> &reportScanNotStarted(LibraryRootsComponent &roots)
            {
                return roots.m_reportScanNotStarted;
            }
        };

        /// @brief The engine a playback controller plays a mix through (#217).
        struct PlaybackControllerTestAccess
        {
            static audio::MixPlaybackEngine &engine(PlaybackController &controller)
            {
                return *controller.m_mixPlaybackEngine;
            }
        };

        /// @brief What the #85 checks need of the mix editor: its confirmation, its ruler and the handler.
        struct MixEditorTestAccess
        {
            static std::chrono::milliseconds rulerLength(MixEditorComponent &editor)
            {
                return editor.m_markerRuler.getMixDuration();
            }
            static void setRulerLength(MixEditorComponent &editor, std::chrono::milliseconds length)
            {
                editor.m_markerRuler.setMixDuration(length);
            }
            static TimelineComponent &timeline(MixEditorComponent &editor)
            {
                return editor.m_timeline;
            }
            static void addMarker(MixEditorComponent &editor, std::chrono::milliseconds position)
            {
                editor.handleMarkerAdd(position);
            }
            static void clickMarker(MixEditorComponent &editor, MarkerId markerId)
            {
                editor.handleMarkerClick(markerId);
            }
            /// With preloading on and the waveforms not cached, loadMix fills the timeline only when a waveform task
            /// finishes, which under load came after checks that look at the timeline right after loadMix. Off, it
            /// fills it before returning. The setting is off for this call only: TypedValue::set does not save, and
            /// nothing in loadMix does, so the user's value never reaches a config file another check writes.
            static void loadMixNow(MixEditorComponent &editor, database::MixNode *node)
            {
                auto &preload = config::theSettings.mixEditingSettings.preloadWaveformsOnMixOpen;
                const bool before{preload.get()};
                preload.set(false);
                editor.loadMix(node);
                preload.set(before);
            }
        };

        /// @brief The append step of the Create Mix dialog, which otherwise follows a choice made in its combo box.
        struct CreateMixDialogTestAccess
        {
            static void finishAppendToMix(CreateMixDialogComponent &dialog, const database::MixInfo &targetMix)
            {
                dialog.finishAppendToMix(targetMix);
            }
        };

        /// @brief The player's waveform display, for the #146 checks.
        struct EnhancedPlayerTestAccess
        {
            using Waveform = EnhancedPlayerComponent::WaveformDisplay;

            /// Fills the thumbnail with one second of a signal whose level varies, as a loaded file would, without a file.
            static void loadSignal(Waveform &waveform)
            {
                constexpr int samples = 44100;
                juce::AudioBuffer<float> buffer{1, samples};
                for (int i = 0; i < samples; ++i)
                {
                    buffer.setSample(0, i, std::sin(i * 0.05f) * (0.2f + 0.8f * std::abs(std::sin(i * 0.0007f))));
                }
                waveform.m_thumbnail.reset(1, samples, samples);
                waveform.m_thumbnail.addBlock(0, buffer, 0, samples);
                waveform.m_fileLoaded = true;
            }
        };

        /// @brief Where the marker ruler draws its playback line, for the #205 checks.
        struct MarkerRulerTestAccess
        {
            static std::optional<int> lineX(const MarkerRulerComponent &ruler)
            {
                return ruler.playbackLineX(ruler.m_playbackPositionMs);
            }
            static std::optional<int> markerX(const MarkerRulerComponent &ruler, std::chrono::milliseconds time)
            {
                return ruler.getXForTime(time);
            }
            static bool markerAt(const MarkerRulerComponent &ruler, int x)
            {
                return ruler.findMarkerAtPosition(x).has_value();
            }
        };

        /// @brief A VU meter's level and peak, for the #145 checks.
        struct VUMeterTestAccess
        {
            static float level(const VUMeterComponent &meter)
            {
                return meter.m_level;
            }
            static float peak(const VUMeterComponent &meter)
            {
                return meter.m_peak;
            }
            static float peakHoldTime(const VUMeterComponent &meter)
            {
                return meter.m_peakHoldTime;
            }
        };

        /// @brief The toolbar's filter box and its clear button, for the #71 checks.
        struct DynamicToolbarTestAccess
        {
            static juce::TextEditor &filter(DynamicToolbarComponent &toolbar)
            {
                return toolbar.m_filterTextEditor;
            }
            static juce::TextButton &clear(DynamicToolbarComponent &toolbar)
            {
                return toolbar.m_filterClearButton;
            }
            static juce::TextButton &help(DynamicToolbarComponent &toolbar)
            {
                return toolbar.m_filterHelpButton;
            }
            static constexpr int minimumWidth()
            {
                return DynamicToolbarComponent::minimumFilterWidth;
            }
            static std::vector<juce::Component *> actionButtons(DynamicToolbarComponent &toolbar)
            {
                std::vector<juce::Component *> buttons;
                for (const auto &info : toolbar.m_allActionButtons)
                {
                    if (info.button)
                    {
                        buttons.push_back(info.button.get());
                    }
                }
                return buttons;
            }
            /// The left edge of the leftmost always-visible button.
            static int alwaysVisibleLeft(DynamicToolbarComponent &toolbar)
            {
                int left = toolbar.getWidth();
                for (const auto &info : toolbar.m_alwaysVisibleButtons)
                {
                    if (info.button)
                    {
                        left = std::min(left, info.button->getX());
                    }
                }
                return left;
            }
        };

        /// @brief A plugin that refuses every bus layout, for the prepareToPlay checks.
        ///
        /// PluginChain::configurePlugin asks for stereo in and stereo out and gives up if
        /// setBusesLayout says no, which is what isBusesLayoutSupported decides. Everything else is
        /// the minimum juce::AudioPluginInstance demands.
        class LayoutRefusingPlugin final : public juce::AudioPluginInstance
        {
        public:
            explicit LayoutRefusingPlugin(juce::String name)
                : m_name{std::move(name)}
            {
            }

            int blocksProcessed() const noexcept
            {
                return m_blocksProcessed;
            }

            const juce::String getName() const override
            {
                return m_name;
            }

            bool isBusesLayoutSupported(const BusesLayout &) const override
            {
                return false;
            }

            void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override
            {
                ++m_blocksProcessed;
            }

            void prepareToPlay(double, int) override
            {
            }
            void releaseResources() override
            {
            }
            double getTailLengthSeconds() const override
            {
                return 0.0;
            }
            bool acceptsMidi() const override
            {
                return false;
            }
            bool producesMidi() const override
            {
                return false;
            }
            juce::AudioProcessorEditor *createEditor() override
            {
                return nullptr;
            }
            bool hasEditor() const override
            {
                return false;
            }
            int getNumPrograms() override
            {
                return 1;
            }
            int getCurrentProgram() override
            {
                return 0;
            }
            void setCurrentProgram(int) override
            {
            }
            const juce::String getProgramName(int) override
            {
                return {};
            }
            void changeProgramName(int, const juce::String &) override
            {
            }
            void getStateInformation(juce::MemoryBlock &) override
            {
            }
            void setStateInformation(const void *data, int size) override
            {
                const auto *bytes = static_cast<const unsigned char *>(data);
                m_restoredState.assign(bytes, bytes + size);
            }
            void fillInPluginDescription(juce::PluginDescription &) const override
            {
            }

            const std::vector<unsigned char> &restoredState() const noexcept
            {
                return m_restoredState;
            }

        private:
            juce::String m_name;
            int m_blocksProcessed{0};
            std::vector<unsigned char> m_restoredState;
        };

        /// @brief A plugin that throws out of processBlock, for the audio-thread fault checks.
        ///
        /// Everything but processBlock is the minimum juce::AudioPluginInstance demands. The chain
        /// only ever calls processBlock, isSuspended, suspendProcessing and getName on it.
        class ThrowingPlugin final : public juce::AudioPluginInstance
        {
        public:
            explicit ThrowingPlugin(juce::String name, bool throwKnown)
                : m_name{std::move(name)},
                  m_throwKnown{throwKnown}
            {
            }

            int blocksProcessed() const noexcept
            {
                return m_blocksProcessed;
            }

            const juce::String getName() const override
            {
                return m_name;
            }

            void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override
            {
                ++m_blocksProcessed;
                if (m_throwKnown)
                {
                    throw std::runtime_error("the plugin said no");
                }
                throw 42; // not derived from std::exception, so the other handler takes it
            }

            void prepareToPlay(double, int) override
            {
            }
            void releaseResources() override
            {
            }
            double getTailLengthSeconds() const override
            {
                return 0.0;
            }
            bool acceptsMidi() const override
            {
                return false;
            }
            bool producesMidi() const override
            {
                return false;
            }
            juce::AudioProcessorEditor *createEditor() override
            {
                return nullptr;
            }
            bool hasEditor() const override
            {
                return false;
            }
            int getNumPrograms() override
            {
                return 1;
            }
            int getCurrentProgram() override
            {
                return 0;
            }
            void setCurrentProgram(int) override
            {
            }
            const juce::String getProgramName(int) override
            {
                return {};
            }
            void changeProgramName(int, const juce::String &) override
            {
            }
            void getStateInformation(juce::MemoryBlock &) override
            {
            }
            void setStateInformation(const void *, int) override
            {
            }
            void fillInPluginDescription(juce::PluginDescription &) const override
            {
            }

        private:
            juce::String m_name;
            bool m_throwKnown;
            int m_blocksProcessed{0};
        };

        /// @brief What ConcurrencyProbePlugin saw, kept outside the plugins so it outlives them.
        struct ConcurrencyProbeLog
        {
            std::atomic<std::thread::id> audioThread{};
            std::atomic<int> overlaps{0};
            std::atomic<int> destroyedOnAudioThread{0};
            std::atomic<int> destroyed{0};
        };

        /// @brief A plugin that notices being prepared or released while it is inside processBlock.
        ///
        /// processBlock holds an "inside" flag for a while, so a host that reconfigures a plugin the
        /// audio thread is still running is caught almost every time rather than by luck. The
        /// destructor records which thread ran it.
        class ConcurrencyProbePlugin final : public juce::AudioPluginInstance
        {
        public:
            ConcurrencyProbePlugin(juce::String name, ConcurrencyProbeLog &log)
                : m_name{std::move(name)},
                  m_log{log}
            {
            }

            ~ConcurrencyProbePlugin() override
            {
                m_log.destroyed.fetch_add(1);
                if (std::this_thread::get_id() == m_log.audioThread.load())
                {
                    m_log.destroyedOnAudioThread.fetch_add(1);
                }
            }

            int blocksProcessed() const noexcept
            {
                return m_blocksProcessed.load();
            }

            const juce::String getName() const override
            {
                return m_name;
            }

            void processBlock(juce::AudioBuffer<float> &, juce::MidiBuffer &) override
            {
                m_inside.store(true);
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{200};
                while (std::chrono::steady_clock::now() < until)
                {
                }
                m_inside.store(false);
                m_blocksProcessed.fetch_add(1);
            }

            void prepareToPlay(double, int) override
            {
                noteHostCall();
            }
            void releaseResources() override
            {
                noteHostCall();
            }
            double getTailLengthSeconds() const override
            {
                return 0.0;
            }
            bool acceptsMidi() const override
            {
                return false;
            }
            bool producesMidi() const override
            {
                return false;
            }
            juce::AudioProcessorEditor *createEditor() override
            {
                return nullptr;
            }
            bool hasEditor() const override
            {
                return false;
            }
            int getNumPrograms() override
            {
                return 1;
            }
            int getCurrentProgram() override
            {
                return 0;
            }
            void setCurrentProgram(int) override
            {
            }
            const juce::String getProgramName(int) override
            {
                return {};
            }
            void changeProgramName(int, const juce::String &) override
            {
            }
            void getStateInformation(juce::MemoryBlock &) override
            {
            }
            void setStateInformation(const void *, int) override
            {
            }
            void fillInPluginDescription(juce::PluginDescription &) const override
            {
            }

        private:
            /// Checked before and after a short wait, so a processBlock that starts while the host
            /// is in here is caught too.
            void noteHostCall()
            {
                auto overlapped = m_inside.load();
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{50};
                while (std::chrono::steady_clock::now() < until)
                {
                }
                overlapped = overlapped || m_inside.load();
                if (overlapped)
                {
                    m_log.overlaps.fetch_add(1);
                }
            }

            juce::String m_name;
            ConcurrencyProbeLog &m_log;
            std::atomic<bool> m_inside{false};
            std::atomic<int> m_blocksProcessed{0};
        };

        /// @brief The registry behind SingletonComponentDialog, read without validating it.
        ///
        /// getValidDialogWindow erases a dead entry as a side effect of being asked, so through it an
        /// eager unregister and a lazy clean-up are the same answer. The check this serves is about
        /// *when* the entry goes, so it has to see the map as it is.
        struct SingletonComponentDialogTestAccess
        {
            static bool registered(const juce::String &dialogId)
            {
                const juce::ScopedLock lock{SingletonComponentDialog::s_dialogLock};
                return SingletonComponentDialog::s_openDialogs.find(dialogId) != SingletonComponentDialog::s_openDialogs.end();
            }

            static juce::DialogWindow *window(const juce::String &dialogId)
            {
                const juce::ScopedLock lock{SingletonComponentDialog::s_dialogLock};
                const auto it = SingletonComponentDialog::s_openDialogs.find(dialogId);
                return it != SingletonComponentDialog::s_openDialogs.end() ? it->second.getComponent() : nullptr;
            }
        };

        /// @brief What the export dialog checks below reach through.
        ///
        /// Everything here is a getter or a simulated user action; no test logic lives in it.
        struct ExportMixDialogTestAccess
        {
            static juce::TextEditor &mixName(ExportMixDialog &d)
            {
                return d.m_mixNameEditor;
            }
            static juce::TextEditor &title(ExportMixDialog &d)
            {
                return d.m_trackTitleEditor;
            }
            static juce::TextEditor &trackNumber(ExportMixDialog &d)
            {
                return d.m_trackNumberEditor;
            }
            static juce::File outputFile(const ExportMixDialog &d)
            {
                return d.m_filenameComponent != nullptr ? d.m_filenameComponent->getCurrentFile() : juce::File{};
            }
            static const database::MixInfo &mixInfo(const ExportMixDialog &d)
            {
                return d.m_mixInfo;
            }
            static bool commit(ExportMixDialog &d)
            {
                std::string ignored;
                return d.commitMixNameIfChanged(ignored);
            }

            /// @brief The same, keeping what it would have told the user.
            static bool commit(ExportMixDialog &d, std::string &errorOut)
            {
                return d.commitMixNameIfChanged(errorOut);
            }

            // The three static helpers are private again now that this exists; these keep them
            // reachable without widening the dialog's own interface for a test.
            static juce::String leadingTrackNumber(const juce::String &name)
            {
                return ExportMixDialog::leadingTrackNumber(name);
            }
            static juce::String effectiveMixName(const juce::String &text)
            {
                return ExportMixDialog::effectiveMixName(text);
            }

            /// @brief The Export button, through the code it actually runs.
            static void pressExport(ExportMixDialog &d)
            {
                d.handleExport();
            }

            /// @brief The Cancel button, likewise.
            static void pressCancel(ExportMixDialog &d)
            {
                d.handleCancel();
            }

            static void setSchedule(ExportMixDialog &d, bool scheduled)
            {
                d.m_scheduleCheckbox.setToggleState(scheduled, juce::dontSendNotification);
            }

            static bool isScheduled(const ExportMixDialog &d)
            {
                return d.m_scheduleCheckbox.getToggleState();
            }

            static juce::String exportButtonText(const ExportMixDialog &d)
            {
                return d.m_exportButton.getButtonText();
            }

            /// @brief Picks the first export folder, which handleExport refuses to proceed without.
            static bool selectAnExportFolder(ExportMixDialog &d)
            {
                if (d.m_exportFolderCombo.getNumItems() == 0)
                {
                    return false;
                }
                d.m_exportFolderCombo.setSelectedItemIndex(0, juce::sendNotification);
                return d.m_exportFolderCombo.getSelectedId() != 0;
            }

            static void setOutputFile(ExportMixDialog &d, const juce::File &file)
            {
                d.m_filenameComponent->setCurrentFile(file, false, juce::dontSendNotification);
            }

            /// @brief What picking a file in the component does, including the notification.
            ///
            /// The one above deliberately does not notify - it is for arranging a starting state. This
            /// one is the user choosing, which is what makes the dialog stop renaming the file.
            static void chooseOutputFile(ExportMixDialog &d, const juce::File &file)
            {
                d.m_filenameComponent->setCurrentFile(file, false, juce::dontSendNotification);
                d.filenameComponentChanged(d.m_filenameComponent.get());
            }

            /// @brief What JUCE does when the user types, minus the wait.
            ///
            /// TextEditor posts textEditorTextChanged with postCommandMessage rather than calling it,
            /// so this sets the text without a notification and then makes the call JUCE would have
            /// delivered. Same order, same argument, no message loop.
            static void type(ExportMixDialog &d, juce::TextEditor &editor, const juce::String &text)
            {
                editor.setText(text, juce::dontSendNotification);
                d.textEditorTextChanged(editor);
            }
        };
    } // namespace ui

    namespace tests
    {
        using namespace database;
        using json = nlohmann::json;

#if JUCE_WINDOWS
        bool disableBackupPrivilege(); // SelfTestsWindows.cpp
#endif

        namespace detail
        {
            constexpr const char *kAlbumFolder = "AlbumOne";
            constexpr int kTrackCount = 4;
            // Whole seconds, and at least one. TagLib reports length through lengthInSeconds(), so
            // anything under a second scans as a duration of zero - which is what every fixture used
            // to be. Nothing noticed until a test needed the scanned value rather than this constant.
            constexpr int kFixtureDurationMs = 2000;
            constexpr const char *kMixName = "SelfTest Mix";
            constexpr const char *kRootEnvVar = "JUCYAUDIO_SELFTEST_ROOT";
            constexpr const char *kSentinelFile = ".jucyaudio-selftest";
            constexpr const char *kWorkingSetName = "SelfTest Working Set";

            /// @brief Answers the modal AlertWindow named `name`, which a call blocked in its modal loop has put up.
            ///
            /// A timer on the message thread, which that modal loop runs: every 20 ms it looks for the box, and once
            /// it is up calls `act` on it until `act` reports that it did what it does. A fixed delay is not enough:
            /// under load the box came up after it, the box was never answered, and the check failed. A box still up
            /// `giveUp` after construction is closed as Cancel, so a failure is reported rather than hanging the
            /// run. It keeps looking until it is destroyed: a box that comes up, or comes back on top, after the
            /// deadline is closed then. Constructed before the blocking call, in the same scope, so it outlives the
            /// modal loop and cannot touch a box a later check opens.
            class ModalBoxAnswerer final : private juce::Timer
            {
            public:
                ModalBoxAnswerer(juce::String name, std::function<bool(juce::AlertWindow &)> act, std::chrono::milliseconds giveUp = std::chrono::seconds{5})
                    : m_name{std::move(name)},
                      m_act{std::move(act)},
                      m_deadline{std::chrono::steady_clock::now() + giveUp}
                {
                    startTimer(20);
                }

                ~ModalBoxAnswerer() override
                {
                    stopTimer();
                }

                bool seen{false};
                bool acted{false};
                bool closedByFallback{false};

            private:
                void timerCallback() override
                {
                    auto *alert = dynamic_cast<juce::AlertWindow *>(juce::ModalComponentManager::getInstance()->getModalComponent(0));
                    if (alert == nullptr || alert->getName() != m_name)
                    {
                        return;
                    }
                    seen = true;
                    if (std::chrono::steady_clock::now() > m_deadline)
                    {
                        closedByFallback = true;
                        alert->exitModalState(0);
                    }
                    else if (!acted)
                    {
                        acted = m_act(*alert);
                    }
                }

                juce::String m_name;
                std::function<bool(juce::AlertWindow &)> m_act;
                std::chrono::steady_clock::time_point m_deadline;
            };

            /// @brief Collects check results so a failure does not stop the run - later checks usually
            /// explain the earlier one, and a single pass should say everything it can.
            class Report final
            {
            public:
                void check(bool passed, const std::string &what)
                {
                    m_lines.push_back(std::format("{}  {}", passed ? "PASS" : "FAIL", what));
                    if (passed)
                    {
                        spdlog::info("[SelfTest] PASS  {}", what);
                    }
                    else
                    {
                        ++m_failures;
                        spdlog::error("[SelfTest] FAIL  {}", what);
                    }
                }

                void note(const std::string &text)
                {
                    m_lines.push_back(std::format("....  {}", text));
                    spdlog::info("[SelfTest] {}", text);
                }

                /// @brief Record why the run stopped early. Used only where continuing would test
                /// nothing - the caller returns straight after.
                void abort(const std::string &why)
                {
                    ++m_failures;
                    m_lines.push_back(std::format("STOP  {}", why));
                    spdlog::error("[SelfTest] STOP  {}", why);
                }

                int failures() const
                {
                    return m_failures;
                }

                const std::vector<std::string> &lines() const
                {
                    return m_lines;
                }

            private:
                std::vector<std::string> m_lines;
                int m_failures{0};
            };

            /// @brief Writes a small but structurally valid 16-bit mono WAV of silence.
            ///
            /// Generated rather than copied so the test carries its own fixtures and depends on nothing
            /// in the user's library. WAV rather than MP3 because a correct file can be written by hand
            /// in a few lines - the scanner accepts *.wav, and TagLib reads it without complaint.
            /// @brief Writes a mono 16-bit 44.1 kHz WAV fixture.
            /// @param amplitude Zero for silence, which is what most fixtures want - they are scanned,
            ///        not listened to. Non-zero writes a square wave, for the one check that reads an
            ///        exported file back and asks where a track's audio starts.
            inline bool writeSilentWav(const std::filesystem::path &path, uint32_t sampleCount, int16_t amplitude = 0)
            {
                const uint32_t sampleRate = 44100;
                const uint16_t channels = 1;
                const uint16_t bitsPerSample = 16;
                const uint32_t byteRate = sampleRate * channels * (bitsPerSample / 8);
                const uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);

                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }

                const auto u32 = [&out](uint32_t v)
                {
                    // Written byte-by-byte rather than by dumping the struct: WAV is little-endian by
                    // definition, and this keeps that true regardless of the host.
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
                u32(36 + dataBytes);
                out.write("WAVE", 4);
                out.write("fmt ", 4);
                u32(16);       // PCM chunk size
                u16(1);        // PCM
                u16(channels);
                u32(sampleRate);
                u32(byteRate);
                u16(static_cast<uint16_t>(channels * (bitsPerSample / 8))); // block align
                u16(bitsPerSample);
                out.write("data", 4);
                u32(dataBytes);

                if (amplitude == 0)
                {
                    const std::vector<char> silence(dataBytes, 0);
                    out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
                }
                else
                {
                    // A square wave at 441 Hz - a hundred samples up, a hundred down. Square rather
                    // than sine because the only thing read back is "is this sample loud", and a
                    // square wave is loud from its very first sample, so an onset found in the
                    // exported file is the track's start and not the first audible part of a ramp.
                    for (uint32_t i = 0; i < sampleCount; ++i)
                    {
                        const int16_t sample = ((i / 50) % 2 == 0) ? amplitude : static_cast<int16_t>(-amplitude);
                        u16(static_cast<uint16_t>(sample));
                    }
                }

                return out.good();
            }

            /// @brief Writes a mono 16-bit WAV holding a sine, at any sample rate.
            ///
            /// For the check that compares exported samples with what they should be (#197): a sine has a
            /// value at every position, also between two samples, which a square wave does not.
            inline bool writeSineWav(
                const std::filesystem::path &path, uint32_t sampleRate, uint32_t sampleCount, double frequency, double amplitude, double phase = 0.0)
            {
                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }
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

                const uint32_t dataBytes = sampleCount * 2;
                out.write("RIFF", 4);
                u32(36 + dataBytes);
                out.write("WAVE", 4);
                out.write("fmt ", 4);
                u32(16); // PCM chunk size
                u16(1);  // PCM
                u16(1);  // mono
                u32(sampleRate);
                u32(sampleRate * 2); // byte rate
                u16(2);              // block align
                u16(16);             // bits per sample
                out.write("data", 4);
                u32(dataBytes);
                for (uint32_t i = 0; i < sampleCount; ++i)
                {
                    const double value = amplitude * std::sin(2.0 * std::numbers::pi * frequency * i / sampleRate + phase);
                    u16(static_cast<uint16_t>(static_cast<int16_t>(std::lround(value))));
                }
                return out.good();
            }

            /// @brief Writes a mono constant-bitrate MP3 holding two tones (997 Hz and 3301 Hz), at any MPEG sample rate.
            ///
            /// For the check that an export decodes compressed input correctly when it does not read it
            /// strictly in sequence (#197). Two tones that are not multiples of each other, so that a
            /// decode that is off by a few samples anywhere does not line up with the right one.
            inline bool writeTwoToneMp3(const std::filesystem::path &path, int sampleRate, int sampleCount)
            {
                lame_t flags = lame_init();
                if (flags == nullptr)
                {
                    return false;
                }
                lame_set_in_samplerate(flags, sampleRate);
                lame_set_out_samplerate(flags, sampleRate);
                lame_set_num_channels(flags, 1);
                lame_set_mode(flags, MONO);
                lame_set_brate(flags, 128);
                lame_set_bWriteVbrTag(flags, 0);
                lame_set_quality(flags, 5);
                if (lame_init_params(flags) < 0)
                {
                    lame_close(flags);
                    return false;
                }

                std::vector<short> pcm(static_cast<size_t>(sampleCount));
                for (int i = 0; i < sampleCount; ++i)
                {
                    const double t = static_cast<double>(i) / sampleRate;
                    pcm[static_cast<size_t>(i)] =
                        static_cast<short>(7000.0 * std::sin(2.0 * std::numbers::pi * 997.0 * t) + 5000.0 * std::sin(2.0 * std::numbers::pi * 3301.0 * t));
                }

                // LAME's own guidance for the worst case: 1.25x the sample count plus 7200.
                std::vector<unsigned char> buffer(static_cast<size_t>(sampleCount * 1.25) + 7200);
                const int encoded = lame_encode_buffer(flags, pcm.data(), pcm.data(), sampleCount, buffer.data(), static_cast<int>(buffer.size()));
                const int flushed = encoded < 0 ? -1 : lame_encode_flush(flags, buffer.data() + encoded, static_cast<int>(buffer.size()) - encoded);
                lame_close(flags);
                if (flushed < 0)
                {
                    return false;
                }

                std::ofstream out{path, std::ios::binary};
                out.write(reinterpret_cast<const char *>(buffer.data()), encoded + flushed);
                return out.good();
            }

            /// @brief Every track under a folder, keyed by filename, so checks can be written by name.
            inline std::map<std::string, TrackInfo> tracksUnder(ITrackDatabase &db, FolderId folderId)
            {
                TrackQueryArgs args{};
                args.folderIds = {folderId};
                args.recursive = true;
                args.usePaging = false;

                std::map<std::string, TrackInfo> byName;
                for (auto &track : db.getTracks(args))
                {
                    byName[track.filename] = track;
                }
                return byName;
            }

            /// @brief Every track row under a folder, unkeyed.
            ///
            /// tracksUnder keys by filename, which is right for comparing identity across a scan and
            /// wrong for counting: two files of the same name in different folders collapse into one
            /// entry, so a check that a duplicate row was inserted would read as though it had not been.
            inline std::vector<TrackInfo> trackRowsUnder(ITrackDatabase &db, FolderId folderId)
            {
                TrackQueryArgs args{};
                args.folderIds = {folderId};
                args.recursive = true;
                args.usePaging = false;
                return db.getTracks(args);
            }

            inline int countMissing(const std::vector<TrackInfo> &tracks)
            {
                int n = 0;
                for (const auto &track : tracks)
                {
                    n += track.is_missing ? 1 : 0;
                }
                return n;
            }

            inline int countMissing(const std::map<std::string, TrackInfo> &tracks)
            {
                int n = 0;
                for (const auto &entry : tracks)
                {
                    n += entry.second.is_missing ? 1 : 0;
                }
                return n;
            }

            inline std::map<std::string, TrackId> idsOf(const std::map<std::string, TrackInfo> &tracks)
            {
                std::map<std::string, TrackId> ids;
                for (const auto &entry : tracks)
                {
                    ids[entry.first] = entry.second.trackId;
                }
                return ids;
            }

            inline std::map<std::string, TrackId> workingSetMembers(ITrackDatabase &db, WorkingSetId workingSetId)
            {
                TrackQueryArgs args{};
                args.workingSetId = workingSetId;
                args.usePaging = false;

                std::map<std::string, TrackId> ids;
                for (const auto &track : db.getTracks(args))
                {
                    ids[track.filename] = track.trackId;
                }
                return ids;
            }

            /// @brief "0, 2, 3" - so a failing position check says what it actually found.
            inline std::string idsToText(const std::vector<int> &values)
            {
                std::string text;
                for (const auto value : values)
                {
                    text += (text.empty() ? "" : ", ") + std::to_string(value);
                }
                return text;
            }

            /// @brief How many playlist temporaries are lying about in a directory.
            ///
            /// The temporary is named uniquely per attempt, so no single path can be tested for. A
            /// leftover is worse than untidy: after the link it is a second name for the published
            /// playlist, and opening it for writing truncates what was published.
            inline int strayTempCount(const std::filesystem::path &directory)
            {
                // Advanced by hand for the same reason the backfill does it: a range-for calls the
                // throwing operator++, and a construction error would otherwise report zero strays -
                // a clean answer from a check that never ran.
                int strays = 0;
                std::error_code listEc;
                std::filesystem::directory_iterator entry{directory, listEc};
                const std::filesystem::directory_iterator end;

                while (!listEc && entry != end)
                {
                    if (entry->path().extension() == ".m3utmp")
                    {
                        ++strays;
                    }
                    entry.increment(listEc);
                }

                // A failure to look is not the same as nothing being there, and this feeds an assertion
                // that something is absent. Reported as one stray so that check fails rather than passes.
                return listEc ? strays + 1 : strays;
            }

            /// @brief Are these two recovery records identical in every field?
            ///
            /// Row counts are not enough: a rewrite that happens to produce the same number of rows would
            /// pass a size check while having replaced everything. capturedAt is the giveaway - it is
            /// stamped fresh on every capture, so any rewrite at all changes it.
            inline bool sameRecord(const std::vector<MixRecoveryEntry> &a, const std::vector<MixRecoveryEntry> &b)
            {
                if (a.size() != b.size())
                {
                    return false;
                }
                for (size_t i = 0; i < a.size(); ++i)
                {
                    if (a[i].mixId != b[i].mixId || a[i].orderInMix != b[i].orderInMix || a[i].capturedAt != b[i].capturedAt ||
                        a[i].mixName != b[i].mixName || a[i].mixTotalDuration != b[i].mixTotalDuration ||
                        a[i].trackId != b[i].trackId || a[i].artistName != b[i].artistName ||
                        a[i].albumTitle != b[i].albumTitle || a[i].title != b[i].title || a[i].filename != b[i].filename ||
                        a[i].folderPath != b[i].folderPath || a[i].duration != b[i].duration || a[i].filesizeBytes != b[i].filesizeBytes ||
                        a[i].bpm != b[i].bpm || a[i].mixData != b[i].mixData || a[i].isComplete != b[i].isComplete ||
                        a[i].sourceOrderInMix != b[i].sourceOrderInMix)
                    {
                        return false;
                    }
                }
                return true;
            }

            /// @brief Writes a JSON field the MixTrack parser knows nothing about into one mix_data row.
            ///
            /// The whole point of storing mix_data verbatim is that a field nobody understands today
            /// still survives. Nothing reachable through the public interfaces can produce such a field -
            /// mix_data only ever gets written by createOrUpdateMix, which serialises with the same
            /// to_json a re-serialising implementation would use, so both would emit identical bytes and
            /// no assertion could tell them apart.
            ///
            /// So the fixture is staged over the test's own connection to the scratch database, opened
            /// and closed here and used for nothing else. This touches no production code, and the
            /// assertion that follows goes entirely through public interfaces.
            ///
            /// @return The exact text written, to compare the recovery row against, or empty on failure.
            inline std::string injectUnknownFieldIntoMixData(const std::filesystem::path &databasePath, MixId mixId, int orderInMix)
            {
                // Scoped: the destructor closes it, so the fixture connection is gone before anything
                // else in the test runs.
                SqliteDatabase fixtureDb;
                if (!fixtureDb.open(pathToString(databasePath)))
                {
                    return {};
                }

                std::string original;
                {
                    SqliteStatement read{fixtureDb};
                    if (!read.query(
                            [&original, &read]() -> bool
                            {
                                original = read.getText(0);
                                return true;
                            },
                            "SELECT mix_data FROM MixTracks WHERE mix_id=? AND order_in_mix=?",
                            mixId,
                            orderInMix))
                    {
                        return {};
                    }
                }

                if (original.empty())
                {
                    return {};
                }

                std::string doctored;
                try
                {
                    auto parsed = json::parse(original);
                    parsed["selfTestUnknownField"] = "kept verbatim or not at all";
                    doctored = parsed.dump();
                }
                catch (const std::exception &)
                {
                    return {};
                }

                {
                    SqliteStatement write{fixtureDb, "UPDATE MixTracks SET mix_data=? WHERE mix_id=? AND order_in_mix=?"};
                    if (!write.isValid() || !write.addParam(doctored) || !write.addParam(mixId) || !write.addParam(orderInMix) || !write.execute())
                    {
                        return {};
                    }
                }

                return doctored;
            }

            /// @brief Puts unparseable text into one row's mix_data.
            ///
            /// The row stays, the mix keeps its shape, and only that one row becomes unreadable - which
            /// is the shape of real corruption and the one case a partial read turns into data loss.
            inline bool corruptMixData(const std::filesystem::path &databasePath, MixId mixId, int orderInMix)
            {
                SqliteDatabase fixtureDb;
                if (!fixtureDb.open(pathToString(databasePath)))
                {
                    return false;
                }

                SqliteStatement stmt{fixtureDb, "UPDATE MixTracks SET mix_data = ? WHERE mix_id = ? AND order_in_mix = ?"};
                if (!stmt.isValid() || !stmt.addParam(std::string{"{not json at all"}) || !stmt.addParam(mixId) || !stmt.addParam(orderInMix) ||
                    !stmt.execute())
                {
                    return false;
                }

                // execute() succeeds whether or not any row matched, and a fixture that quietly
                // changes nothing is worse than one that fails: every check built on it then passes
                // by describing a mix that was never corrupted. This one did exactly that.
                return fixtureDb.getChangesCount() == 1;
            }

            /// @brief Moves one mix row on top of another, so two share a position.
            ///
            /// MixTracks has only an index on (mix_id, order_in_mix), not a unique constraint, so this
            /// is a state the table genuinely allows and two mixes in the real library are in. Nothing
            /// reachable through the interfaces produces it - removeTracksFromMix renumbers - which is
            /// why it went unnoticed until a capture tried to copy those positions into MixRecovery,
            /// where they are the primary key.
            inline bool duplicateOrderInMix(const std::filesystem::path &databasePath, MixId mixId, int fromOrder, int toOrder)
            {
                SqliteDatabase fixtureDb;
                if (!fixtureDb.open(pathToString(databasePath)))
                {
                    return false;
                }

                SqliteStatement stmt{fixtureDb, "UPDATE MixTracks SET order_in_mix = ? WHERE mix_id = ? AND order_in_mix = ?"};
                if (!stmt.isValid() || !stmt.addParam(toOrder) || !stmt.addParam(mixId) || !stmt.addParam(fromOrder) || !stmt.execute())
                {
                    return false;
                }
                return fixtureDb.getChangesCount() == 1;
            }

            /// @brief Removes a mix's recovery record, so the mix looks like one that never had one.
            ///
            /// Over the test's own connection: nothing in the interface deletes a record on its own,
            /// which is deliberate - a record is meant to outlive the mix data it describes.
            inline bool clearRecoveryData(const std::filesystem::path &databasePath, MixId mixId)
            {
                SqliteDatabase fixtureDb;
                if (!fixtureDb.open(pathToString(databasePath)))
                {
                    return false;
                }

                SqliteStatement stmt{fixtureDb, "DELETE FROM MixRecovery WHERE mix_id = ?"};
                return stmt.isValid() && stmt.addParam(mixId) && stmt.execute();
            }

            /// @brief Writes deliberately wrong summary columns for one mix.
            ///
            /// Over the test's own connection because nothing reachable through the public interfaces
            /// can do this any more: the columns are derived on every write and there is no setter. That
            /// is the fix, and it is also why the repair that corrects such a row cannot be exercised
            /// without reaching past the interfaces to create one.
            inline bool setMixSummary(const std::filesystem::path &databasePath, MixId mixId, int64_t trackCount, int64_t totalLength)
            {
                SqliteDatabase fixtureDb;
                if (!fixtureDb.open(pathToString(databasePath)))
                {
                    return false;
                }

                SqliteStatement stmt{fixtureDb, "UPDATE Mixes SET track_count = ?, total_length = ? WHERE mix_id = ?"};
                return stmt.isValid() && stmt.addParam(trackCount) && stmt.addParam(totalLength) && stmt.addParam(mixId) && stmt.execute();
            }

            /// @brief Clears total_duration on a mix's recovery rows, as a v27 record would have it.
            ///
            /// Staged over the test's own connection for the same reason the unknown JSON field is:
            /// nothing reachable through the public interfaces can produce a NULL there any more, and the
            /// case still has to be exercised because the database on disk is full of rows that will.
            inline bool setRecoveryDurationToNull(const std::filesystem::path &databasePath, MixId mixId)
            {
                SqliteDatabase fixtureDb;
                if (!fixtureDb.open(pathToString(databasePath)))
                {
                    return false;
                }

                SqliteStatement stmt{fixtureDb, "UPDATE MixRecovery SET total_duration = NULL WHERE mix_id = ?"};
                return stmt.isValid() && stmt.addParam(mixId) && stmt.execute();
            }

            /// @brief Runs one scan to completion. Synchronous - there is no task thread here.
            inline bool runScan(std::vector<FolderId> folderIds,
                bool removeMissingFiles,
                Report &report,
                const std::string &label,
                bool forceRescanAllFiles = false)
            {
                report.note(std::format("scan: {}", label));
                bool scanReportedSuccess = false;
                theTrackLibrary.scanLibrary(
                    folderIds,
                    forceRescanAllFiles,
                    removeMissingFiles,
                    nullptr, // no progress reporting; nothing is watching
                    [&scanReportedSuccess](bool success, const std::string &message)
                    {
                        scanReportedSuccess = success;
                        spdlog::info("[SelfTest] scan finished: success={}, message='{}'", success, message);
                    },
                    nullptr);
                return scanReportedSuccess;
            }

            /// @brief Reads a database's structure as comparable facts, one sorted list per object.
            ///
            /// Text is the wrong thing to compare two schemas by. SQLite stores a CREATE statement
            /// exactly as it was written, and ALTER TABLE ADD COLUMN appends to that stored text - so a
            /// table the ladder built carries its old wording plus a tail of appended columns, while the
            /// same table in a new database carries whatever initialSqlStatements says today. Those two
            /// never match as strings, and the difference means nothing. What has to match is the
            /// structure: the same columns with the same types, nullability, defaults and primary key
            /// membership, the same foreign keys, and the same indexes over the same columns.
            ///
            /// Column ordinal position is deliberately not compared, and no longer needs to be. It used
            /// to matter for Tracks and MixTracks, which were read with `SELECT *` and decoded by a
            /// running index, so a column one path appended and the other declared earlier would land
            /// every following value in the wrong field. Those queries now name their columns -
            /// trackColumnsForDecoding and mixTrackColumnsForDecoding, each sitting beside the decoder it
            /// serves - so the order a table declares its columns in is no longer a behaviour anywhere.
            ///
            /// Which is just as well, because two tables genuinely disagree about it: the ladder appends
            /// Albums.bitrate and MixRecovery.total_duration where the fresh schema declares them
            /// mid-table. Neither reordering is safe to make - changing the fresh schema would hand every
            /// database already stamped at the latest version a different order from a new one, and
            /// changing the ladder means rebuilding two tables to renumber columns nobody addresses by
            /// number. Removing the dependency was the way out, so the difference is now genuinely
            /// without consequence rather than merely unnoticed.
            ///
            /// The facts are sorted before comparing, so the report reads in a stable order.
            ///
            /// Indexes come from PRAGMA index_xinfo rather than index_info, for the collation: Tags.name
            /// is UNIQUE COLLATE NOCASE, and an index that lost the NOCASE would compare equal on its
            /// columns alone while letting case-variant duplicates in.
            ///
            /// A virtual table's definition lives in its SQL and nowhere else - PRAGMA table_info shows
            /// the columns of TracksSearchFTS but not its tokenizer, its content table or its content
            /// rowid - so for those the normalized SQL is a fact of its own.
            ///
            /// Triggers and views have no pragma to interrogate either, so they are compared as SQL with
            /// whitespace collapsed and IF NOT EXISTS removed. The IF NOT EXISTS matters: the v12 rung
            /// wrote these objects without it and convergenceSqlStatements writes them with it, and that
            /// difference in the stored text says nothing about behaviour.
            ///
            /// @return Each object, keyed by kind and name, to its sorted facts. Empty on failure.
            inline std::map<std::string, std::vector<std::string>> readSchemaStructure(const std::filesystem::path &path, Report &report)
            {
                std::map<std::string, std::vector<std::string>> structure;

                SqliteDatabase db;
                if (!db.open(pathToString(path)))
                {
                    report.abort(std::format("Could not open {} to read its structure.", pathToString(path)));
                    return {};
                }

                // Identifiers come out of sqlite_master, so they are this project's own names rather
                // than anything a user typed - but a pragma takes no parameters, so they have to be
                // pasted into the SQL, and quoting them properly costs one line.
                const auto quoted = [](const std::string &name)
                {
                    std::string out{"\""};
                    for (const auto ch : name)
                    {
                        if (ch == '"')
                        {
                            out.push_back('"');
                        }
                        out.push_back(ch);
                    }
                    out.push_back('"');
                    return out;
                };

                // Whitespace outside a literal is formatting; whitespace inside one is data. These
                // triggers build search_content by concatenating with ' ' separators, so collapsing
                // runs of spaces indiscriminately would make a trigger that joins fields with two
                // spaces compare equal to one that joins them with one - a change to what gets stored,
                // reported as no change at all.
                const auto collapsed = [](const std::string &text)
                {
                    std::string out;
                    bool pendingSpace = false;
                    char quote = '\0';
                    for (const auto ch : text)
                    {
                        if (quote != '\0')
                        {
                            // Inside a literal or a quoted identifier: copied through exactly. A
                            // doubled quote closes and immediately reopens, which changes nothing here
                            // because either way every character is kept.
                            out.push_back(ch);
                            if (ch == quote)
                            {
                                quote = '\0';
                            }
                            continue;
                        }

                        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')
                        {
                            pendingSpace = true;
                            continue;
                        }
                        if (pendingSpace && !out.empty())
                        {
                            out.push_back(' ');
                        }
                        pendingSpace = false;
                        out.push_back(ch);

                        if (ch == '\'' || ch == '"' || ch == '`')
                        {
                            quote = ch;
                        }
                    }

                    // "IF NOT EXISTS" is not part of what an object is, and the two creation paths
                    // disagree about writing it - so it goes, rather than being reported as a
                    // difference. Only where it can be the real thing though: ahead of the first
                    // literal, which is where a CREATE puts it. A trigger body that happens to contain
                    // the words inside a string keeps them.
                    constexpr std::string_view noise{"IF NOT EXISTS "};
                    const auto firstQuote = out.find_first_of("'\"`");
                    if (const auto at = out.find(noise); at != std::string::npos && (firstQuote == std::string::npos || at < firstQuote))
                    {
                        out.erase(at, noise.size());
                    }
                    return out;
                };

                // The ANALYZE tables are left out: they describe what each database happened to be
                // asked, not how it was built.
                std::vector<std::string> tables;
                std::map<std::string, std::string> virtualTableSql;
                {
                    SqliteStatement stmt{db,
                        "SELECT type, name, COALESCE(sql, '') FROM sqlite_master "
                        "WHERE name NOT LIKE 'sqlite_stat%' ORDER BY type, name;"};
                    if (!stmt.isValid())
                    {
                        report.abort(std::format("Could not read sqlite_master of {}.", pathToString(path)));
                        return {};
                    }

                    while (stmt.getNextResult())
                    {
                        const auto kind{stmt.getText(0)};
                        const auto name{stmt.getText(1)};
                        if (kind == "table")
                        {
                            tables.push_back(name);
                            structure[std::format("table {}", name)] = {};

                            // Its options - tokenizer, content table, content rowid - are in the SQL and
                            // in no pragma, so they are kept and compared.
                            const auto sql{collapsed(stmt.getText(2))};
                            if (sql.starts_with("CREATE VIRTUAL TABLE"))
                            {
                                virtualTableSql[name] = sql;
                            }
                        }
                        else if (kind == "trigger" || kind == "view")
                        {
                            structure[std::format("{} {}", kind, name)] = {collapsed(stmt.getText(2))};
                        }
                        // Indexes are picked up per table below, where their uniqueness is visible.
                    }

                    if (stmt.hasError())
                    {
                        report.abort(std::format("The read of sqlite_master of {} stopped early.", pathToString(path)));
                        return {};
                    }
                }

                for (const auto &table : tables)
                {
                    auto &facts = structure[std::format("table {}", table)];

                    {
                        SqliteStatement stmt{db, std::format("PRAGMA table_info({});", quoted(table))};
                        while (stmt.getNextResult())
                        {
                            facts.push_back(std::format("column {} type={} notnull={} default={} pk={}",
                                stmt.getText(1),
                                stmt.getText(2),
                                stmt.getInt32(3),
                                stmt.isNull(4) ? std::string{"<none>"} : stmt.getText(4),
                                stmt.getInt32(5)));
                        }
                    }

                    if (const auto it = virtualTableSql.find(table); it != virtualTableSql.end())
                    {
                        facts.push_back("definition " + it->second);
                    }

                    {
                        SqliteStatement stmt{db, std::format("PRAGMA foreign_key_list({});", quoted(table))};
                        while (stmt.getNextResult())
                        {
                            facts.push_back(std::format("foreign-key {} -> {}({}) on_update={} on_delete={}",
                                stmt.getText(3),
                                stmt.getText(2),
                                stmt.isNull(4) ? std::string{"<primary key>"} : stmt.getText(4),
                                stmt.getText(5),
                                stmt.getText(6)));
                        }
                    }

                    // Collected before they are interrogated: one statement at a time is easier to
                    // follow than a nested pair, and index_info needs the name index_list just gave.
                    std::vector<std::pair<std::string, std::string>> indexes;
                    {
                        SqliteStatement stmt{db, std::format("PRAGMA index_list({});", quoted(table))};
                        while (stmt.getNextResult())
                        {
                            indexes.emplace_back(stmt.getText(1),
                                std::format("unique={} origin={} partial={}", stmt.getInt32(2), stmt.getText(3), stmt.getInt32(4)));
                        }
                    }

                    for (const auto &[name, properties] : indexes)
                    {
                        auto &indexFacts = structure[std::format("index {}", name)];
                        indexFacts.push_back(std::format("on {}", table));
                        indexFacts.push_back(properties);

                        // Position matters for an index, so the column list is one fact in order rather
                        // than one fact per column: an index on (a, b) is not an index on (b, a). Each
                        // column carries its collation and direction, which is why this is index_xinfo -
                        // index_info does not report the collation, and an index that quietly lost a
                        // COLLATE NOCASE stops refusing the duplicates it was created to refuse.
                        std::string columns;
                        SqliteStatement stmt{db, std::format("PRAGMA index_xinfo({});", quoted(name))};
                        while (stmt.getNextResult())
                        {
                            // key=0 rows are the rowid SQLite appends to every index; they say nothing
                            // about how the index was declared.
                            if (stmt.getInt32(5) == 0)
                            {
                                continue;
                            }
                            if (!columns.empty())
                            {
                                columns.append(", ");
                            }
                            columns.append(stmt.isNull(2) ? std::string{"<expression>"} : stmt.getText(2));
                            columns.append(std::format(" collate={} desc={}", stmt.getText(4), stmt.getInt32(3)));
                        }
                        indexFacts.push_back(std::format("columns ({})", columns));
                    }
                }

                for (auto &[name, facts] : structure)
                {
                    std::ranges::sort(facts);
                }
                return structure;
            }

            /// @brief Writes through to a file for a while, then refuses everything.
            ///
            /// The header and the first blocks land, so the render is genuinely under way before it
            /// fails - a stream that refused from the first byte would fail createWriterFor instead and
            /// test the setup path that is already covered. What it accepted and how often it refused
            /// are recorded outside it, because the writer takes ownership of the stream and destroys
            /// it before the test can ask.
            struct WriteRefusalLog
            {
                int64_t bytesAccepted{0};
                int refusals{0};
                // Only the MP3 exporter seeks: once to the LAME info frame, once back to the end for the
                // ID3v1 footer. So this doubles as "the render finished and finalisation began".
                int seeks{0};
                // Set by a check's progress callback, for RefusalTrigger::WhenArmed.
                bool armed{false};
            };

            class RefusingOutputStream final : public juce::OutputStream
            {
            public:
                RefusingOutputStream(std::unique_ptr<juce::FileOutputStream> inner, int64_t refuseAfterBytes, WriteRefusalLog &log)
                    : m_inner{std::move(inner)},
                      m_refuseAfterBytes{refuseAfterBytes},
                      m_log{log}
                {
                }

                void flush() override
                {
                    m_inner->flush();
                }

                bool setPosition(juce::int64 newPosition) override
                {
                    // Delegated rather than refused: destroying a WavAudioFormatWriter seeks back to
                    // patch the RIFF header, and a seek that failed would be a different fault from the
                    // one being injected.
                    return m_inner->setPosition(newPosition);
                }

                juce::int64 getPosition() override
                {
                    return m_inner->getPosition();
                }

                bool write(const void *data, size_t numBytes) override
                {
                    if (m_log.bytesAccepted >= m_refuseAfterBytes)
                    {
                        ++m_log.refusals;
                        return false;
                    }
                    if (!m_inner->write(data, numBytes))
                    {
                        return false;
                    }
                    m_log.bytesAccepted += static_cast<int64_t>(numBytes);
                    return true;
                }

            private:
                std::unique_ptr<juce::FileOutputStream> m_inner;
                const int64_t m_refuseAfterBytes;
                WriteRefusalLog &m_log;
            };

            /// @brief The real WAV export, writing to a stream that starts refusing mid-render.
            ///
            /// Only the writer's stream is substituted. onRunMixingLoop, releaseOutput and run() are
            /// the shipping implementations, so what this exercises is their handling of a write that
            /// comes back false.
            class WriteRefusingWavExport final : public audio::ExportWavMixImplementation
            {
            public:
                WriteRefusingWavExport(MixId mixId, const audio::ActiveExportSettings &settings, int64_t refuseAfterBytes, WriteRefusalLog &log)
                    : audio::ExportWavMixImplementation{mixId, settings, nullptr},
                      m_refuseAfterBytes{refuseAfterBytes},
                      m_log{log}
                {
                }

            protected:
                bool onSetupAudioFormatManagerAndWriter() override
                {
                    // Registered for reading the input tracks, exactly as the shipping override does.
                    m_formatManager.registerBasicFormats();

                    juce::File partial{juce::String{pathToString(renderTargetPath())}};
                    if (partial.existsAsFile())
                    {
                        partial.deleteFile();
                    }

                    std::unique_ptr<juce::FileOutputStream> file{partial.createOutputStream()};
                    if (!file)
                    {
                        return false;
                    }

                    const auto options = juce::AudioFormatWriterOptions{}
                                             .withSampleRate(outputSampleRate())
                                             .withNumChannels(static_cast<int>(outputNumChannels()))
                                             .withBitsPerSample(static_cast<int>(outputBitDepth()))
                                             .withQualityOptionIndex(0);

                    std::unique_ptr<juce::OutputStream> stream{std::make_unique<RefusingOutputStream>(std::move(file), m_refuseAfterBytes, m_log)};
                    juce::WavAudioFormat wavFormat;
                    m_writer = wavFormat.createWriterFor(stream, options);
                    return m_writer != nullptr;
                }

            private:
                const int64_t m_refuseAfterBytes;
                WriteRefusalLog &m_log;
            };

            /// @brief The same idea as RefusingOutputStream, as a juce::FileOutputStream.
            ///
            /// It has to be one: ExportMp3MixImplementation::releaseOutput calls getStatus() on its
            /// stream, which juce::OutputStream does not have, so a plain OutputStream cannot stand in
            /// here the way it can for the WAV writer. Writing through to the real file keeps
            /// getStatus meaningful - the refusal is this class's, not the file system's, which is the
            /// point: what is under test is the exporter's handling of a write that comes back false,
            /// not its handling of a broken disk.
            /// @brief When the stream starts refusing.
            ///
            /// Two triggers rather than one because the five writes are not equally easy to reach. A
            /// byte count lands in the middle of the render, where the per-block write is. It cannot
            /// reach the finalisation writes, which come after an unknown number of encoded bytes - so
            /// those are reached by the seek instead: this exporter seeks exactly once, to put the
            /// finished LAME info frame over the placeholder, so "after the first seek" names that
            /// moment exactly and does not move when the fixture's length changes.
            ///
            /// Two more for the writes those cannot name (#53). The ID3v1 footer is the write after the
            /// second seek, back to the end of the audio. The flush write is the first write after the
            /// render's last progress report, which the stream cannot see but the check's progress
            /// callback can: it arms the stream at 100%, so the trigger does not depend on how many bytes
            /// the fixture encodes to.
            enum class RefusalTrigger
            {
                AfterBytes,
                AfterSeek,
                AfterSecondSeek,
                WhenArmed,
            };

            class RefusingFileOutputStream final : public juce::FileOutputStream
            {
            public:
                RefusingFileOutputStream(const juce::File &target, RefusalTrigger trigger, int64_t refuseAfterBytes, WriteRefusalLog &log)
                    : juce::FileOutputStream{target},
                      m_trigger{trigger},
                      m_refuseAfterBytes{refuseAfterBytes},
                      m_log{log}
                {
                }

                /// Counted, not refused. The seek has to succeed for the write after it to be the
                /// thing under test - a refused seek fails at its own check, one line earlier.
                bool setPosition(juce::int64 newPosition) override
                {
                    ++m_log.seeks;
                    return juce::FileOutputStream::setPosition(newPosition);
                }

                bool write(const void *data, size_t numBytes) override
                {
                    bool refusing{false};
                    switch (m_trigger)
                    {
                    case RefusalTrigger::AfterBytes:
                        refusing = m_log.bytesAccepted >= m_refuseAfterBytes;
                        break;
                    case RefusalTrigger::AfterSeek:
                        refusing = m_log.seeks > 0;
                        break;
                    case RefusalTrigger::AfterSecondSeek:
                        refusing = m_log.seeks > 1;
                        break;
                    case RefusalTrigger::WhenArmed:
                        refusing = m_log.armed;
                        break;
                    }
                    if (refusing)
                    {
                        ++m_log.refusals;
                        return false;
                    }

                    if (!juce::FileOutputStream::write(data, numBytes))
                    {
                        return false;
                    }

                    m_log.bytesAccepted += static_cast<int64_t>(numBytes);
                    return true;
                }

            private:
                const RefusalTrigger m_trigger;
                const int64_t m_refuseAfterBytes;
                WriteRefusalLog &m_log;
            };

            /// @brief The real MP3 export, writing to a stream that starts refusing mid-render.
            ///
            /// Only createRenderStream is replaced. LAME's initialisation, the ID3v2 tag write, the
            /// tag-frame bookkeeping, onRunMixingLoop, every write check in it, releaseOutput and
            /// run() are the shipping implementations.
            class WriteRefusingMp3Export final : public audio::ExportMp3MixImplementation
            {
            public:
                WriteRefusingMp3Export(MixId mixId,
                    const audio::ActiveExportSettings &settings,
                    RefusalTrigger trigger,
                    int64_t refuseAfterBytes,
                    WriteRefusalLog &log,
                    audio::MixExporterProgressCallback progressCallback)
                    : audio::ExportMp3MixImplementation{mixId, settings, progressCallback},
                      m_trigger{trigger},
                      m_refuseAfterBytes{refuseAfterBytes},
                      m_log{log}
                {
                }

            protected:
                std::unique_ptr<juce::FileOutputStream> createRenderStream(const juce::File &target) override
                {
                    return std::make_unique<RefusingFileOutputStream>(target, m_trigger, m_refuseAfterBytes, m_log);
                }

            private:
                const RefusalTrigger m_trigger;
                const int64_t m_refuseAfterBytes;
                WriteRefusalLog &m_log;
            };

            /// @brief The first juce::TextEditor inside a component, wherever it sits.
            ///
            /// The dialogs below keep their editors private, and the property under test is about the
            /// key reaching the dialog rather than about any particular field, so walking the child
            /// tree asks the question without friending anything or widening an API for a test.
            inline juce::TextEditor *firstTextEditor(juce::Component &component)
            {
                for (int i = 0; i < component.getNumChildComponents(); ++i)
                {
                    auto *child = component.getChildComponent(i);
                    if (auto *editor = dynamic_cast<juce::TextEditor *>(child))
                    {
                        return editor;
                    }
                    if (auto *nested = firstTextEditor(*child))
                    {
                        return nested;
                    }
                }
                return nullptr;
            }

            // The audio format suite's fixtures. Both are deliberately malformed in one specific
            // way each, because that is the point: a decoder that only handles well-formed input
            // passes every other check in this project.
            constexpr uint32_t kOddSampleCount = 101;        // odd, so the data chunk needs a pad byte
            constexpr uint32_t kId3HeaderBytes = 10;
            constexpr uint32_t kDeclaredId3Padding = 1024;   // the tag body the ID3v2 header declares
            constexpr uint32_t kExtraPaddingAfterId3 = 2048; // bytes past it, before the first sync
            constexpr int kMp3SamplesToRead = 4096;
            constexpr uint32_t kListFixtureSampleCount = 6;
            // The fixed buffer the MP3 exporter used to read the ID3v2 tag into, and a comment long
            // enough to make a tag that does not fit in it.
            constexpr uint32_t kOldId3v2BufferBytes = 10 * 1024;
            constexpr size_t kOversizedCommentBytes = 12 * 1024;
            // The over-claiming fixture: the header says this many samples, the file holds six bytes.
            constexpr uint32_t kOverclaimedSampleCount = 1000;
            // One second in at 44.1 kHz. MP3 frames hold 1152 samples, and the encoder adds its own
            // delay and padding, so the decoded length is a little over this - never under it, which
            // is what the check asserts.
            constexpr int64_t kMp3EncodedSamples = 44100;

            /// @brief Makes a directory refuse to be listed, and puts it back.
            ///
            /// Needed because "cannot be read" has two shapes and only one of them is a missing path.
            /// A directory whose permissions deny listing is still a directory: `is_directory` says
            /// yes, and enumerating it yields nothing. That is the shape a scan must not read as "the
            /// files are gone", and removing the directory - which is what the rest of this section
            /// does - cannot produce it.
            ///
            /// The only platform-specific code in this file, and it is here rather than in a shared
            /// seam because nothing outside this check wants it. Windows has no portable way to do
            /// this: `std::filesystem::permissions` only toggles the read-only attribute there and
            /// leaves listing untouched, so it has to be an ACL, and the cheapest way to set one
            /// without dragging in the security APIs is the tool Windows ships for it. Elsewhere the
            /// portable call does work.
            ///
            /// @return False if the denial could not be applied, so a caller can say the check did not
            ///         run instead of reporting a pass it did not earn.
            inline bool setDirectoryListable(const std::filesystem::path &path, bool listable)
            {
#if JUCE_WINDOWS
                // With backup privilege enabled the deny would not stop std::filesystem from listing (#240).
                if (!listable && !disableBackupPrivilege())
                {
                    return false;
                }
                // *S-1-1-0 is Everyone, by SID so it does not depend on the machine's language.
                const auto command = std::format("icacls \"{}\" {} >nul 2>&1", pathToString(path), listable ? "/remove:d *S-1-1-0" : "/deny *S-1-1-0:(RX)");
                if (std::system(command.c_str()) != 0)
                {
                    return false;
                }
#else
                std::error_code ec;
                std::filesystem::permissions(
                    path, listable ? std::filesystem::perms::owner_all : std::filesystem::perms::none, std::filesystem::perm_options::replace, ec);
                if (ec)
                {
                    return false;
                }
#endif
                // Asked rather than assumed: the command can report success and leave the directory
                // readable anyway - an administrator with backup privilege bypasses the deny.
                std::error_code checkEc;
                const std::filesystem::directory_iterator probe{path, checkEc};
                return listable ? !checkEc : static_cast<bool>(checkEc);
            }

            /// @brief Writes an 8-bit mono WAV whose data chunk has an odd length and is not padded.
            ///
            /// RIFF requires every chunk to occupy an even number of bytes, with a pad byte added when
            /// the payload is odd. Files in the wild routinely omit the final one, because nothing
            /// follows it - the writer had no next chunk to align. A reader that adds the pad
            /// unconditionally then looks for the next chunk one byte past the end of the file.
            ///
            /// 8-bit rather than 16-bit because an odd byte count is the point, and 16-bit samples
            /// cannot produce one. The audio is a square wave rather than silence so that a decode
            /// which quietly returns nothing can be told apart from one that works.
            inline bool writeOddLengthWavWithoutFinalPadByte(const std::filesystem::path &path, uint32_t sampleCount)
            {
                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }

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

                const uint32_t sampleRate = 44100;
                out.write("RIFF", 4);
                u32(36 + sampleCount); // odd, because sampleCount is
                out.write("WAVE", 4);
                out.write("fmt ", 4);
                u32(16);
                u16(1); // PCM
                u16(1); // mono
                u32(sampleRate);
                u32(sampleRate); // byte rate: one channel, one byte per sample
                u16(1);          // block align
                u16(8);          // bits per sample
                out.write("data", 4);
                u32(sampleCount);

                // 8-bit PCM is unsigned, so 128 is silence. This alternates either side of it.
                for (uint32_t i = 0; i < sampleCount; ++i)
                {
                    const unsigned char sample = (i % 2) == 0 ? static_cast<unsigned char>(200) : static_cast<unsigned char>(56);
                    out.write(reinterpret_cast<const char *>(&sample), 1);
                }

                // And here the file ends. No pad byte, which is the malformation under test.
                return out.good();
            }

            /// @brief Writes a WAV whose final chunk is an odd-length LIST that is not padded.
            ///
            /// An unpadded odd chunk at the very end is common - nothing follows it, so nothing needed
            /// the alignment - and a parser that adds the pad unconditionally computes a chunk end one
            /// byte past the file, then reads the last chunk against a boundary that is not there.
            ///
            /// Deliberately the same construction JUCE's own regression test uses, down to the cue
            /// label, so this suite checks the case upstream describes rather than one of its own
            /// invention. The data chunk here is even-length; the odd one is the LIST.
            ///
            /// This one does NOT discriminate between JUCE 9.0.0 and 9.0.2: it was run on both and
            /// passed on both. On a file stream an over-read past the end already returns nothing, so
            /// the clamp the upstream fix adds changes no outcome here. It is kept as a regression
            /// guard for a shape that currently works, not as evidence for the upgrade.
            ///
            /// @param labelOut Receives the cue label the fixture carries, so the check does not have
            ///        to repeat the literal.
            inline bool writeWavWithUnpaddedFinalListChunk(const std::filesystem::path &path, std::string &labelOut)
            {
                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }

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

                // WAVE(4) + fmt (8+16) + data (8+6) + LIST (8+19) = 69 bytes of body.
                constexpr uint32_t bodyBytes = 4 + 24 + 14 + 27;
                out.write("RIFF", 4);
                u32(bodyBytes);
                out.write("WAVE", 4);

                out.write("fmt ", 4);
                u32(16);
                u16(1);     // PCM
                u16(1);     // mono
                u32(44100); // sample rate
                u32(44100); // byte rate
                u16(1);     // block align
                u16(8);     // bits per sample

                out.write("data", 4);
                u32(kListFixtureSampleCount);
                for (uint32_t i = 0; i < kListFixtureSampleCount; ++i)
                {
                    // Either side of 128, which is silence for unsigned 8-bit.
                    const unsigned char sample = (i % 2) == 0 ? static_cast<unsigned char>(200) : static_cast<unsigned char>(56);
                    out.write(reinterpret_cast<const char *>(&sample), 1);
                }

                // 4 + 8 + 7 = 19: odd, and the file ends straight after it.
                out.write("LIST", 4);
                u32(19);
                out.write("adtl", 4);
                out.write("labl", 4);
                u32(7); // a cue id plus three bytes of text
                u32(1); // the cue id
                out.write("ab\0", 3);

                labelOut = "ab";
                return out.good();
            }

            /// @brief Writes a WAV whose data chunk declares far more bytes than the file contains.
            ///
            /// Truncation is the ordinary way an audio file goes wrong: an interrupted copy, a full
            /// disk, a download that stopped. The header still says how long the audio was meant to be.
            /// A reader that believes it hands back a length it cannot supply, and whatever reads those
            /// samples gets whatever was after the end of the file.
            ///
            /// This matters here more than the shape of any one chunk, because the scanner opens
            /// whatever is in the user's folders and has no say in how it was produced.
            inline bool writeWavWithOverclaimingDataChunk(const std::filesystem::path &path, uint32_t declaredSamples, uint32_t actualBytes)
            {
                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }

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

                // The RIFF size describes what is really here, so only the data chunk lies.
                const uint32_t bodyBytes = 4 + 24 + 8 + actualBytes;
                out.write("RIFF", 4);
                u32(bodyBytes);
                out.write("WAVE", 4);

                out.write("fmt ", 4);
                u32(16);
                u16(1);     // PCM
                u16(1);     // mono
                u32(44100); // sample rate
                u32(44100); // byte rate
                u16(1);     // block align
                u16(8);     // bits per sample

                out.write("data", 4);
                u32(declaredSamples); // the lie
                for (uint32_t i = 0; i < actualBytes; ++i)
                {
                    const unsigned char sample = (i % 2) == 0 ? static_cast<unsigned char>(200) : static_cast<unsigned char>(56);
                    out.write(reinterpret_cast<const char *>(&sample), 1);
                }

                return out.good();
            }

            /// @brief Encodes a second of a 440 Hz tone as a VBR MP3, Xing header first.
            ///
            /// LAME is already linked for the MP3 export, so the fixture is generated rather than
            /// checked in - the test carries its own input and depends on nothing in the user's
            /// library, which is how every other fixture here works.
            ///
            /// The Xing/LAME header frame matters: it is what makes a reader treat the file as VBR at
            /// all, and it is the frame whose discovery the padding is meant to disturb. Encoding
            /// emits a PLACEHOLDER for it at the head of the stream, and the finished frame - which
            /// only exists once the whole stream has been encoded and its frame and byte counts are
            /// known - is fetched afterwards and written OVER that placeholder. It does not go in
            /// front of it: doing that leaves the unfinished placeholder in the file as a second
            /// frame, and the fixture then carries a malformation nobody asked for on top of the ID3
            /// padding it is supposed to isolate. That is not hypothetical - it is what this function
            /// did until a reviewer parsed the output and found 42 frames behind a header declaring
            /// 40.
            ///
            /// @return An empty string on success, otherwise what went wrong.
            inline std::string encodeVbrMp3Frames(std::vector<unsigned char> &out)
            {
                lame_t flags = lame_init();
                if (flags == nullptr)
                {
                    return "lame_init() failed";
                }

                const auto closeAnd = [&flags](std::string why) -> std::string
                {
                    lame_close(flags);
                    return why;
                };

                constexpr int sampleRate = 44100;
                lame_set_in_samplerate(flags, sampleRate);
                lame_set_num_channels(flags, 1);
                lame_set_mode(flags, MONO);
                lame_set_VBR(flags, vbr_default);
                lame_set_VBR_q(flags, 4);
                lame_set_bWriteVbrTag(flags, 1);
                lame_set_quality(flags, 5);

                if (lame_init_params(flags) < 0)
                {
                    return closeAnd("lame_init_params() failed");
                }

                std::vector<short> pcm(sampleRate);
                for (int i = 0; i < sampleRate; ++i)
                {
                    constexpr double pi = 3.14159265358979323846;
                    pcm[static_cast<size_t>(i)] = static_cast<short>(std::sin(2.0 * pi * 440.0 * i / sampleRate) * 12000.0);
                }

                // LAME's own guidance for the worst case: 1.25x the sample count plus 7200.
                std::vector<unsigned char> buffer(static_cast<size_t>(sampleRate * 1.25) + 7200);
                // Mono still wants both pointers; LAME reads the right channel only when it was told
                // there are two.
                const int encoded = lame_encode_buffer(flags, pcm.data(), pcm.data(), sampleRate, buffer.data(), static_cast<int>(buffer.size()));
                if (encoded < 0)
                {
                    return closeAnd(std::format("lame_encode_buffer() returned {}", encoded));
                }
                out.assign(buffer.begin(), buffer.begin() + encoded);

                std::vector<unsigned char> flushBuffer(7200);
                const int flushed = lame_encode_flush(flags, flushBuffer.data(), static_cast<int>(flushBuffer.size()));
                if (flushed < 0)
                {
                    return closeAnd(std::format("lame_encode_flush() returned {}", flushed));
                }
                out.insert(out.end(), flushBuffer.begin(), flushBuffer.begin() + flushed);

                // The finished Xing/LAME header REPLACES the placeholder frame that encoding already
                // emitted at the head of the stream. Inserting it instead leaves the placeholder in
                // place, and the fixture then carries two malformations rather than the one it is
                // supposed to isolate - an unfinished leading frame as well as the ID3 padding.
                const size_t tagSize = lame_get_lametag_frame(flags, nullptr, 0);
                if (tagSize == 0)
                {
                    return closeAnd("lame_get_lametag_frame() reported no tag frame, so the fixture would not be VBR");
                }
                if (out.size() < tagSize)
                {
                    return closeAnd(std::format("the encoder produced {} bytes, too few to hold the {}-byte tag frame it reserved", out.size(), tagSize));
                }

                std::vector<unsigned char> tag(tagSize);
                if (lame_get_lametag_frame(flags, tag.data(), tag.size()) != tagSize)
                {
                    return closeAnd("lame_get_lametag_frame() would not write the Xing header");
                }
                std::copy(tag.begin(), tag.end(), out.begin());

                lame_close(flags);
                if (out.empty())
                {
                    return "the encoder produced no frames";
                }
                return {};
            }

            /// @brief What the MP3 fixture actually turned out to be, read back off the bytes.
            struct Mp3FixtureShape
            {
                bool firstFrameCarriesVbrTag{false};
                bool startsWithId3v2{false};    // an ID3v2 tag at offset zero
                uint32_t id3v2Bytes{0};         // its length, header included, as the tag declares it
                uint32_t firstSyncAt{0};        // where the audio actually starts
                bool id3v2WrittenTwice{false};  // and a second one straight after it
                int id3v1Footers{0};            // 0, 1, or - if both LAME and the caller wrote one - 2
                uint32_t declaredBytes{0};  // what the Xing header says the audio occupies
                uint32_t presentBytes{0};   // what is really there from the first sync to the end
                uint32_t declaredFrames{0}; // audio frames, per the Xing header - the tag frame is extra
                uint32_t parsedFrames{0};   // frames actually walked, the tag frame included
                std::string problem;        // empty when the walk succeeded
            };

            /// @brief Walks the frames of a generated MP3 and reports what shape it came out.
            ///
            /// Exists because a fixture can be malformed in a way its author did not intend, and then
            /// a check built on it proves something other than what it claims. This one was: the
            /// finished Xing frame was inserted in front of the placeholder rather than over it, so the
            /// file carried a stray unfinished frame as well as the ID3 padding under test, and 42
            /// frames sat behind a header declaring 40. Nothing caught it, because nothing looked.
            ///
            /// Only enough of the MPEG header is decoded to step from one frame to the next: version,
            /// layer, bitrate, sample rate and the padding bit.
            ///
            /// @param skipBytes Where to start looking for the first frame. A leading ID3v2 tag is
            ///        stepped over whether or not it is included here, so a caller with no reason to
            ///        know the layout can pass 0; the generated fixture passes more, because it has
            ///        padding past its tag that a search would otherwise walk into.
            inline Mp3FixtureShape describeMp3Fixture(const std::filesystem::path &path, uint32_t skipBytes)
            {
                Mp3FixtureShape shape;

                std::ifstream in{path, std::ios::binary};
                if (!in)
                {
                    shape.problem = "the fixture could not be reopened";
                    return shape;
                }
                const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};

                // A real exported file ends with a 128-byte ID3v1 footer. It is not audio, and counting
                // it would make the frame walk stop short of the end and report that as damage. Two of
                // them means LAME wrote one during its flush and the caller wrote another, which is
                // what happens when nobody turned the automatic tags off.
                const auto footerAt = [&bytes](size_t end)
                {
                    return end >= 128 && std::equal(bytes.begin() + static_cast<std::ptrdiff_t>(end - 128),
                                             bytes.begin() + static_cast<std::ptrdiff_t>(end - 125),
                                             "TAG");
                };
                size_t audioEnd = bytes.size();
                while (footerAt(audioEnd))
                {
                    ++shape.id3v1Footers;
                    audioEnd -= 128;
                }

                // Step over a leading ID3v2 tag. Its length is a syncsafe integer - seven bits per
                // byte - so the size field itself can never look like a frame sync, but the tag's
                // contents can, which is why this is decoded rather than searched past.
                const auto id3v2LengthAt = [&bytes](size_t at) -> size_t
                {
                    if (at + 10 > bytes.size() || bytes[at] != 'I' || bytes[at + 1] != 'D' || bytes[at + 2] != '3')
                    {
                        return 0;
                    }
                    size_t declared = 0;
                    for (size_t i = at + 6; i < at + 10; ++i)
                    {
                        declared = (declared << 7) | (bytes[i] & 0x7Fu);
                    }
                    return declared + 10;
                };

                size_t floorOffset = skipBytes;
                if (const auto firstTag = id3v2LengthAt(0); firstTag > 0)
                {
                    shape.startsWithId3v2 = true;
                    shape.id3v2Bytes = static_cast<uint32_t>(firstTag);
                    // A second tag straight after the first is the signature of LAME having queued its
                    // own copy in front of the placeholder frame.
                    if (const auto secondTag = id3v2LengthAt(firstTag); secondTag > 0)
                    {
                        shape.id3v2WrittenTwice = true;
                        floorOffset = std::max(floorOffset, firstTag + secondTag);
                    }
                    else
                    {
                        floorOffset = std::max(floorOffset, firstTag);
                    }
                }

                // Find the first frame sync at or after that point.
                size_t offset = floorOffset;
                while (offset + 1 < audioEnd && !(bytes[offset] == 0xFF && (bytes[offset + 1] & 0xE0) == 0xE0))
                {
                    ++offset;
                }
                if (offset + 4 > audioEnd)
                {
                    shape.problem = "no frame sync was found";
                    return shape;
                }

                const size_t firstSync = offset;
                shape.firstSyncAt = static_cast<uint32_t>(firstSync);
                shape.presentBytes = static_cast<uint32_t>(audioEnd - firstSync);

                static constexpr int bitrates[16]{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
                static constexpr int sampleRates[4]{44100, 48000, 32000, 0};

                while (offset + 4 <= audioEnd)
                {
                    const uint32_t header = (static_cast<uint32_t>(bytes[offset]) << 24) | (static_cast<uint32_t>(bytes[offset + 1]) << 16) |
                        (static_cast<uint32_t>(bytes[offset + 2]) << 8) | static_cast<uint32_t>(bytes[offset + 3]);

                    // The sync bits are checked at every frame, not only at the one that was searched
                    // for. Without this the walk accepts any eleven bits it happens to land on as long
                    // as the fields after them read plausibly, so a fixture whose frame lengths are
                    // subtly wrong could still walk to the end of the file and look consistent.
                    if ((header & 0xFFE00000u) != 0xFFE00000u)
                    {
                        break;
                    }

                    const auto version = (header >> 19) & 3u;   // 3 is MPEG 1
                    const auto layer = (header >> 17) & 3u;     // 1 is Layer III
                    const auto bitrateIndex = (header >> 12) & 0xFu;
                    const auto sampleRateIndex = (header >> 10) & 3u;
                    const auto padding = (header >> 9) & 1u;

                    if (version != 3 || layer != 1 || bitrateIndex == 0 || bitrateIndex == 15 || sampleRateIndex == 3)
                    {
                        break;
                    }

                    const auto frameBytes = static_cast<size_t>(144 * (bitrates[bitrateIndex] * 1000) / sampleRates[sampleRateIndex]) + padding;
                    if (frameBytes == 0 || offset + frameBytes > audioEnd)
                    {
                        break;
                    }

                    if (shape.parsedFrames == 0)
                    {
                        // The Xing or Info identifier sits at a fixed offset from the header, after the
                        // side information, and which offset depends on the channel mode. Searching the
                        // frame is enough here and does not need that table.
                        const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(offset);
                        const auto end = begin + static_cast<std::ptrdiff_t>(frameBytes);
                        for (const char *needle : {"Xing", "Info"})
                        {
                            const auto found = std::search(begin, end, needle, needle + 4);
                            if (found != end)
                            {
                                shape.firstFrameCarriesVbrTag = true;
                                const auto flagsAt = found + 4;
                                if (flagsAt + 4 <= end)
                                {
                                    const auto read32 = [](std::vector<unsigned char>::const_iterator at)
                                    {
                                        return (static_cast<uint32_t>(*at) << 24) | (static_cast<uint32_t>(*(at + 1)) << 16) |
                                            (static_cast<uint32_t>(*(at + 2)) << 8) | static_cast<uint32_t>(*(at + 3));
                                    };
                                    const auto flags = read32(flagsAt);
                                    auto field = flagsAt + 4;
                                    if ((flags & 1u) != 0 && field + 4 <= end)
                                    {
                                        shape.declaredFrames = read32(field);
                                        field += 4;
                                    }
                                    if ((flags & 2u) != 0 && field + 4 <= end)
                                    {
                                        shape.declaredBytes = read32(field);
                                    }
                                }
                                break;
                            }
                        }
                    }

                    ++shape.parsedFrames;
                    offset += frameBytes;
                }

                if (offset != audioEnd)
                {
                    shape.problem = std::format("the frame walk stopped at byte {} of {}", offset, audioEnd);
                }
                return shape;
            }

            /// @brief A format whose reader opens every file with its extension and then fails every read.
            ///
            /// The shape of a file a decoder accepts and then cannot decode. No real file is known to
            /// produce it reliably, so the BPM skip report suite registers this instead, to execute the
            /// branch that must not hand a half-read buffer to the analyzer.
            class FailingReadFormat final : public juce::AudioFormat
            {
            public:
                FailingReadFormat()
                    : juce::AudioFormat{juce::StringRef{"Failing read"}, juce::StringRef{".failread"}}
                {
                }

                juce::Array<int> getPossibleSampleRates() override
                {
                    return {44100};
                }

                juce::Array<int> getPossibleBitDepths() override
                {
                    return {16};
                }

                bool canDoStereo() override
                {
                    return false;
                }

                bool canDoMono() override
                {
                    return true;
                }

                juce::AudioFormatReader *createReaderFor(juce::InputStream *sourceStream, [[maybe_unused]] bool deleteStreamIfOpeningFails) override
                {
                    return new Reader{sourceStream};
                }

                std::unique_ptr<juce::AudioFormatWriter> createWriterFor(std::unique_ptr<juce::OutputStream> &,
                    const juce::AudioFormatWriterOptions &) override
                {
                    return nullptr;
                }

            private:
                struct Reader final : juce::AudioFormatReader
                {
                    explicit Reader(juce::InputStream *sourceStream)
                        : juce::AudioFormatReader{sourceStream, "Failing read"}
                    {
                        sampleRate = 44100;
                        bitsPerSample = 16;
                        lengthInSamples = 44100;
                        numChannels = 1;
                    }

                    bool readSamples(int *const *, int, int, juce::int64, int) override
                    {
                        return false;
                    }
                };
            };

            /// @brief What a SlowReadFormat reader does and what it saw; shared with the test that owns it.
            struct SlowReadState
            {
                juce::int64 lengthInSamples{0};
                double sampleRate{44100.0};
                unsigned int numChannels{1};
                /// Samples from this position on are reported as read and not written, the way a reader
                /// does that reaches the end of the audio before the length it advertised. -1 for none.
                juce::int64 writesStopAt{-1};
                /// Slept in every read call; 0 for a reader that is only long, not slow.
                int sleepMs{1};
                /// The sample value of each second of the file, full scale being the int range; the last
                /// one goes on to the end. Empty for silence.
                std::vector<int> levelPerSecond;
                std::atomic<int> largestRead{0};
                std::atomic<bool> *cancelOnFirstRead{nullptr};
                std::atomic<bool> *cancelWhenDestroyed{nullptr};
                std::atomic<juce::int64> furthestSampleRead{0};
                std::atomic<int> readersDestroyed{0};
                /// Every read throws std::runtime_error.
                bool throwOnRead{false};
            };

            /// @brief A format that reads any file as a signal of a chosen length, by default silence at a
            ///        millisecond per read call.
            ///
            /// For the waveform task: a decode that takes long enough to be interrupted, and that can set the
            /// task's cancel flag at a known point - on its first read, which is inside the decode, or when
            /// its reader is destroyed, which is after the task has stored the waveform.
            ///
            /// For the energy analyzer, which takes a reader: a signal whose level per second is known, a file
            /// longer than could be held in memory, and a record of how much was asked for at a time.
            class SlowReadFormat final : public juce::AudioFormat
            {
            public:
                explicit SlowReadFormat(SlowReadState &state)
                    : juce::AudioFormat{juce::StringRef{"Slow read"}, juce::StringRef{".slowread"}},
                      m_state{state}
                {
                }

                juce::Array<int> getPossibleSampleRates() override
                {
                    return {44100};
                }

                juce::Array<int> getPossibleBitDepths() override
                {
                    return {16};
                }

                bool canDoStereo() override
                {
                    return false;
                }

                bool canDoMono() override
                {
                    return true;
                }

                juce::AudioFormatReader *createReaderFor(juce::InputStream *sourceStream, [[maybe_unused]] bool deleteStreamIfOpeningFails) override
                {
                    return new Reader{sourceStream, m_state};
                }

                std::unique_ptr<juce::AudioFormatWriter> createWriterFor(std::unique_ptr<juce::OutputStream> &, const juce::AudioFormatWriterOptions &) override
                {
                    return nullptr;
                }

            private:
                struct Reader final : juce::AudioFormatReader
                {
                    Reader(juce::InputStream *sourceStream, SlowReadState &state)
                        : juce::AudioFormatReader{sourceStream, "Slow read"},
                          m_state{state}
                    {
                        sampleRate = state.sampleRate;
                        bitsPerSample = 16;
                        lengthInSamples = state.lengthInSamples;
                        numChannels = state.numChannels;
                    }

                    ~Reader() override
                    {
                        if (m_state.cancelWhenDestroyed != nullptr)
                        {
                            *m_state.cancelWhenDestroyed = true;
                        }
                        ++m_state.readersDestroyed;
                    }

                    bool readSamples(
                        int *const *destChannels, int numDestChannels, int startOffsetInDestBuffer, juce::int64 startSampleInFile, int numSamples) override
                    {
                        if (m_state.cancelOnFirstRead != nullptr)
                        {
                            *m_state.cancelOnFirstRead = true;
                        }
                        if (m_state.throwOnRead)
                        {
                            throw std::runtime_error{"thrown by the test reader"};
                        }
                        const auto &levels = m_state.levelPerSecond;
                        for (int channel = 0; channel < numDestChannels; ++channel)
                        {
                            if (destChannels[channel] == nullptr)
                            {
                                continue;
                            }
                            int *dest = destChannels[channel] + startOffsetInDestBuffer;
                            for (int i = 0; i < numSamples; ++i)
                            {
                                if (m_state.writesStopAt >= 0 && startSampleInFile + i >= m_state.writesStopAt)
                                {
                                    break;
                                }
                                const auto second = static_cast<size_t>((startSampleInFile + i) / 44100);
                                dest[i] = levels.empty() ? 0 : levels[std::min(second, levels.size() - 1)];
                            }
                        }
                        const auto end = startSampleInFile + numSamples;
                        if (end > m_state.furthestSampleRead.load())
                        {
                            m_state.furthestSampleRead = end;
                        }
                        if (numSamples > m_state.largestRead.load())
                        {
                            m_state.largestRead = numSamples;
                        }
                        if (m_state.sleepMs > 0)
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(m_state.sleepMs));
                        }
                        return true;
                    }

                    SlowReadState &m_state;
                };

                SlowReadState &m_state;
            };

            /// @brief Writes frames behind an ID3v2 header that declares less padding than is there.
            ///
            /// The header says its body is @p declaredPadding bytes. After those, @p extraPadding more
            /// zero bytes follow before the first frame sync. A reader that resumes exactly where the
            /// declared tag ends lands on zeros rather than on a sync word, and has to scan forward to
            /// find the audio. Real encoders produce this; the extra bytes are usually the remains of a
            /// tag that was edited to be smaller without rewriting the file.
            inline bool writeMp3WithPaddingAfterId3v2(const std::filesystem::path &path,
                const std::vector<unsigned char> &frames,
                uint32_t declaredPadding,
                uint32_t extraPadding)
            {
                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }

                unsigned char header[kId3HeaderBytes]{'I', 'D', '3', 3, 0, 0, 0, 0, 0, 0};
                // ID3v2 sizes are syncsafe: seven bits per byte, so no byte can look like a frame sync.
                header[6] = static_cast<unsigned char>((declaredPadding >> 21) & 0x7F);
                header[7] = static_cast<unsigned char>((declaredPadding >> 14) & 0x7F);
                header[8] = static_cast<unsigned char>((declaredPadding >> 7) & 0x7F);
                header[9] = static_cast<unsigned char>(declaredPadding & 0x7F);
                out.write(reinterpret_cast<const char *>(header), kId3HeaderBytes);

                const std::vector<char> zeros(static_cast<size_t>(declaredPadding) + extraPadding, 0);
                out.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
                out.write(reinterpret_cast<const char *>(frames.data()), static_cast<std::streamsize>(frames.size()));
                return out.good();
            }

            /// @brief Deflates @p bytes into a zlib stream, the way an ID3v2 writer compresses a frame.
            ///
            /// Through JUCE's deflate rather than zlib's API directly, so the fixture is written by one
            /// of the two zlib users in this binary and read back by the other. On macOS both are meant
            /// to be the SDK's libz; a fixture deflated and inflated by TagLib alone would say nothing
            /// about the copy JUCE calls, and the other way round nothing about TagLib's.
            inline std::vector<unsigned char> deflateForId3(const std::vector<unsigned char> &bytes)
            {
                juce::MemoryOutputStream compressed;
                {
                    // windowBits 0 is zlib's MAX_WBITS: a zlib-wrapped stream, which is what
                    // inflateInit() expects and TagLib's decoder calls. The stream is finished when the
                    // compressor goes out of scope.
                    juce::GZIPCompressorOutputStream deflater{compressed, 9, 0};
                    deflater.write(bytes.data(), bytes.size());
                }
                const auto *data = static_cast<const unsigned char *>(compressed.getData());
                return {data, data + compressed.getDataSize()};
            }

            /// @brief Inflates a zlib stream through JUCE, for the round trip within JUCE alone.
            inline std::vector<unsigned char> inflateThroughJuce(const std::vector<unsigned char> &compressed)
            {
                juce::MemoryInputStream source{compressed.data(), compressed.size(), false};
                juce::GZIPDecompressorInputStream inflater{&source, false, juce::GZIPDecompressorInputStream::zlibFormat};
                juce::MemoryOutputStream inflated;
                inflated.writeFromInputStream(inflater, -1);
                const auto *data = static_cast<const unsigned char *>(inflated.getData());
                return {data, data + inflated.getDataSize()};
            }

            /// @brief Writes an ID3v2.4 tag whose title frame is zlib-compressed, then the frames.
            ///
            /// The shape a v2.4 writer produces with compression on: the frame header's second flag
            /// byte carries the compression bit (0x08) and the data length indicator (0x01) the spec
            /// requires next to it, the four syncsafe bytes after the header give the uncompressed
            /// length, and the body is a zlib stream over the text field - its encoding byte first, 3
            /// for UTF-8, then the title. TagLib is the only reader of this in the project; JUCE's MP3
            /// reader steps over the whole tag by the size in its header and never looks inside.
            ///
            /// @param compressed Receives the zlib stream that went into the frame, for the JUCE-only
            ///        round trip beside the TagLib one.
            inline bool writeMp3WithCompressedTitleFrame(const std::filesystem::path &path,
                const std::vector<unsigned char> &frames,
                const std::string &title,
                std::vector<unsigned char> &compressed)
            {
                std::vector<unsigned char> field{3}; // UTF-8
                field.insert(field.end(), title.begin(), title.end());
                compressed = deflateForId3(field);

                const auto appendSyncsafe = [](std::vector<unsigned char> &out, uint32_t value)
                {
                    out.push_back(static_cast<unsigned char>((value >> 21) & 0x7F));
                    out.push_back(static_cast<unsigned char>((value >> 14) & 0x7F));
                    out.push_back(static_cast<unsigned char>((value >> 7) & 0x7F));
                    out.push_back(static_cast<unsigned char>(value & 0x7F));
                };

                std::vector<unsigned char> frame{'T', 'I', 'T', '2'};
                appendSyncsafe(frame, static_cast<uint32_t>(4 + compressed.size())); // body: indicator + stream
                frame.push_back(0);
                frame.push_back(0x08 | 0x01); // compression, data length indicator
                appendSyncsafe(frame, static_cast<uint32_t>(field.size()));
                frame.insert(frame.end(), compressed.begin(), compressed.end());

                std::vector<unsigned char> tag{'I', 'D', '3', 4, 0, 0};
                appendSyncsafe(tag, static_cast<uint32_t>(frame.size()));
                tag.insert(tag.end(), frame.begin(), frame.end());

                std::ofstream out{path, std::ios::binary};
                if (!out)
                {
                    return false;
                }
                out.write(reinterpret_cast<const char *>(tag.data()), static_cast<std::streamsize>(tag.size()));
                out.write(reinterpret_cast<const char *>(frames.data()), static_cast<std::streamsize>(frames.size()));
                return out.good();
            }

            /// @brief A tag manager that knows no tags. The scanner asks it about genres; the fixture
            /// carries none, so it is never reached, but the scanner needs one to be constructed.
            class NoTagManager final : public database::ITagManager
            {
            public:
                std::optional<TagId> getOrCreateTagId(const std::string &, bool) override
                {
                    return std::nullopt;
                }

                std::optional<std::string> getTagNameById(TagId) const override
                {
                    return std::nullopt;
                }

                std::vector<database::TagInfo> getAllTags(const std::optional<std::string> &) const override
                {
                    return {};
                }
            };

            /// @param title Names the suite. Passed in rather than fixed, because two suites write two
            /// files and a results file that misnames itself is worse than one with no title at all.
            inline void writeResultsFile(const std::filesystem::path &path, const std::string &title, const Report &report)
            {
                std::ofstream out{path, std::ios::trunc};
                if (!out)
                {
                    spdlog::error("[SelfTest] Could not write results to {}", pathToString(path));
                    return;
                }

                out << title << "\n";
                out << (report.failures() == 0 ? "RESULT: PASS\n" : std::format("RESULT: FAIL ({} failed)\n", report.failures()));
                out << "\n";
                for (const auto &line : report.lines())
                {
                    out << line << "\n";
                }
            }
        } // namespace detail
        using namespace detail;
    } // namespace tests
} // namespace jucyaudio
