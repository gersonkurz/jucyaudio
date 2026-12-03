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

#include <Audio/ExportMixToM3U.h>
#include <Audio/ExportMixToMp3.h>
#include <Audio/ExportMixToWav.h>
#include <Audio/Includes/ActiveExportSettings.h>
#include <Audio/MixExporter.h>
#include <Audio/MixPlaybackEngine.h>
#include <Audio/MixRecoveryM3U.h>
#include <Config/toml_backend.h>
#include <Database/BackgroundTasks/BpmAnalysisTask.h>
#include <Database/BackgroundTasks/EnergyAnalyzer.h>
#include <Database/BackgroundTasks/Mp3QuickCheck.h>
#include <Database/BackgroundTasks/TransitionCalculator.h>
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
#include <Database/Nodes/VirtualFolderNode.h>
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
#include <UI/CreateWorkingSetDialogComponent.h>
#include <UI/DataViewComponent.h>
#include <UI/DatabaseRestoreTask.h>
#include <UI/DynamicColumnManager.h>
#include <UI/DynamicToolbarComponent.h>
#include <UI/EditMixMetaDataDialog.h>
#include <UI/ExportMixDialog.h>
#include <UI/LibraryRootsComponent.h>
#include <UI/MarkerEditDialog.h>
#include <UI/MixEditorComponent.h>
#include <UI/PlaybackController.h>
#include <UI/Settings.h>
#include <UI/SingletonDialog.h>
#include <UI/TaskDialog.h>
#include <UI/TimelineComponent.h>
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
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <future>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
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
                    [](unsigned, void *context, void *, void *) -> int
                    {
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
        };

        /// @brief The append step of the Create Mix dialog, which otherwise follows a choice made in its combo box.
        struct CreateMixDialogTestAccess
        {
            static void finishAppendToMix(CreateMixDialogComponent &dialog, const database::MixInfo &targetMix)
            {
                dialog.finishAppendToMix(targetMix);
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

        namespace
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
            bool writeSilentWav(const std::filesystem::path &path, uint32_t sampleCount, int16_t amplitude = 0)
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

            /// @brief Every track under a folder, keyed by filename, so checks can be written by name.
            std::map<std::string, TrackInfo> tracksUnder(ITrackDatabase &db, FolderId folderId)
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
            std::vector<TrackInfo> trackRowsUnder(ITrackDatabase &db, FolderId folderId)
            {
                TrackQueryArgs args{};
                args.folderIds = {folderId};
                args.recursive = true;
                args.usePaging = false;
                return db.getTracks(args);
            }

            int countMissing(const std::vector<TrackInfo> &tracks)
            {
                int n = 0;
                for (const auto &track : tracks)
                {
                    n += track.is_missing ? 1 : 0;
                }
                return n;
            }

            int countMissing(const std::map<std::string, TrackInfo> &tracks)
            {
                int n = 0;
                for (const auto &entry : tracks)
                {
                    n += entry.second.is_missing ? 1 : 0;
                }
                return n;
            }

            std::map<std::string, TrackId> idsOf(const std::map<std::string, TrackInfo> &tracks)
            {
                std::map<std::string, TrackId> ids;
                for (const auto &entry : tracks)
                {
                    ids[entry.first] = entry.second.trackId;
                }
                return ids;
            }

            std::map<std::string, TrackId> workingSetMembers(ITrackDatabase &db, WorkingSetId workingSetId)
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
            std::string idsToText(const std::vector<int> &values)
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
            int strayTempCount(const std::filesystem::path &directory)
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
            bool sameRecord(const std::vector<MixRecoveryEntry> &a, const std::vector<MixRecoveryEntry> &b)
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
            std::string injectUnknownFieldIntoMixData(const std::filesystem::path &databasePath, MixId mixId, int orderInMix)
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
            bool corruptMixData(const std::filesystem::path &databasePath, MixId mixId, int orderInMix)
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
            bool duplicateOrderInMix(const std::filesystem::path &databasePath, MixId mixId, int fromOrder, int toOrder)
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
            bool clearRecoveryData(const std::filesystem::path &databasePath, MixId mixId)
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
            bool setMixSummary(const std::filesystem::path &databasePath, MixId mixId, int64_t trackCount, int64_t totalLength)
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
            bool setRecoveryDurationToNull(const std::filesystem::path &databasePath, MixId mixId)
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
            bool runScan(std::vector<FolderId> folderIds,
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
            std::map<std::string, std::vector<std::string>> readSchemaStructure(const std::filesystem::path &path, Report &report)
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
            juce::TextEditor *firstTextEditor(juce::Component &component)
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
            bool setDirectoryListable(const std::filesystem::path &path, bool listable)
            {
#if JUCE_WINDOWS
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
            bool writeOddLengthWavWithoutFinalPadByte(const std::filesystem::path &path, uint32_t sampleCount)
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
            bool writeWavWithUnpaddedFinalListChunk(const std::filesystem::path &path, std::string &labelOut)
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
            bool writeWavWithOverclaimingDataChunk(const std::filesystem::path &path, uint32_t declaredSamples, uint32_t actualBytes)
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
            std::string encodeVbrMp3Frames(std::vector<unsigned char> &out)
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
            Mp3FixtureShape describeMp3Fixture(const std::filesystem::path &path, uint32_t skipBytes)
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

            /// @brief Writes frames behind an ID3v2 header that declares less padding than is there.
            ///
            /// The header says its body is @p declaredPadding bytes. After those, @p extraPadding more
            /// zero bytes follow before the first frame sync. A reader that resumes exactly where the
            /// declared tag ends lands on zeros rather than on a sync word, and has to scan forward to
            /// find the audio. Real encoders produce this; the extra bytes are usually the remains of a
            /// tag that was edited to be smaller without rewriting the file.
            bool writeMp3WithPaddingAfterId3v2(const std::filesystem::path &path,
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
            std::vector<unsigned char> deflateForId3(const std::vector<unsigned char> &bytes)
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
            std::vector<unsigned char> inflateThroughJuce(const std::vector<unsigned char> &compressed)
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
            bool writeMp3WithCompressedTitleFrame(const std::filesystem::path &path,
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
            void writeResultsFile(const std::filesystem::path &path, const std::string &title, const Report &report)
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
        } // namespace

        std::string prepareSelfTestEnvironment(std::filesystem::path &rootOut, std::filesystem::path &databasePathOut)
        {
            const char *const configured = std::getenv(kRootEnvVar);
            if (configured == nullptr || configured[0] == 0)
            {
                return std::format("{} is not set. This mode deletes and rewrites whatever it is pointed at, so it only runs"
                                   " against a directory named for that purpose - `just selftest` sets it up.",
                    kRootEnvVar);
            }

            /* Absolute from here on: a relative root does not survive the scan, and one check moves the working directory, from where a relative root would
             * name a different place. */
            std::error_code absoluteEc;
            const auto root = std::filesystem::absolute(expandPath(configured), absoluteEc);
            if (absoluteEc)
            {
                return std::format("Could not resolve {}: {}", configured, absoluteEc.message());
            }
            const auto sentinel = root / kSentinelFile;

            // Every filesystem call below gets its own error_code. Sharing one lets a later success
            // clear an earlier failure - a failed exists() followed by a working create_directories()
            // would report nothing at all.
            std::error_code rootExistsEc;
            const bool rootExists = std::filesystem::exists(root, rootExistsEc);
            if (rootExistsEc)
            {
                return std::format("Could not inspect {}: {}", pathToString(root), rootExistsEc.message());
            }

            std::error_code sentinelExistsEc;
            const bool hasSentinel = std::filesystem::exists(sentinel, sentinelExistsEc);
            if (sentinelExistsEc)
            {
                return std::format("Could not inspect {}: {}", pathToString(sentinel), sentinelExistsEc.message());
            }

            if (rootExists && !hasSentinel)
            {
                // Empty is fine - a fresh directory has nothing to lose. Anything else without our
                // sentinel is somebody's real directory, and the first thing this test does is empty it.
                std::error_code emptyEc;
                const bool empty = std::filesystem::is_empty(root, emptyEc);
                if (emptyEc)
                {
                    return std::format("Could not inspect {}: {}", pathToString(root), emptyEc.message());
                }
                if (!empty)
                {
                    return std::format("{} points at {}, which is not empty and carries no {} marker. Refusing to clear a"
                                       " directory this test did not create.",
                        kRootEnvVar, pathToString(root), kSentinelFile);
                }
            }

            std::error_code makeRootEc;
            std::filesystem::create_directories(root, makeRootEc);
            if (makeRootEc)
            {
                return std::format("Could not create the self test root {}: {}", pathToString(root), makeRootEc.message());
            }

            {
                std::ofstream marker{sentinel, std::ios::trunc};
                if (!marker)
                {
                    return std::format("Could not write the marker file {}", pathToString(sentinel));
                }
                marker << "Created by the jucyaudio scan self test. Everything in this directory is disposable." << std::endl;
            }

            // The database gets a directory of its own, removed whole. Deleting just the .db file would
            // leave selftest.db-wal and selftest.db-shm behind after an interrupted run - the database
            // runs in WAL mode (SqliteTrackDatabase.cpp:617) - and those carry committed pages, so the
            // "new" library would start with the previous run's tracks in it.
            //
            // Never the configured database either: settings may name a production path outright, and
            // opening one is not a read-only act, it can run schema migrations.
            const auto databaseDir = root / "db";

            std::error_code removeDbEc;
            std::filesystem::remove_all(databaseDir, removeDbEc);
            if (removeDbEc)
            {
                return std::format("Could not remove the previous self test database directory {}: {}", pathToString(databaseDir), removeDbEc.message());
            }

            std::error_code makeDbEc;
            std::filesystem::create_directories(databaseDir, makeDbEc);
            if (makeDbEc)
            {
                return std::format("Could not create the self test database directory {}: {}", pathToString(databaseDir), makeDbEc.message());
            }

            rootOut = root;
            databasePathOut = databaseDir / "selftest.db";
            return {};
        }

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
                    for (RowIndex_t row = 0; row < rows; ++row)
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
                const auto planFor = [&connection](const std::string &column)
                {
                    TrackQueryArgs args{};
                    args.sortBy = {SortOrderInfo{column, false}};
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
                // #117: an earlier, unrelated SQLite failure on the connection does not empty a folder search.
                const auto foldersBefore = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks({"selftest"});
                std::ignore = connection.execute("SELECT * FROM NoSuchTableForTheSelfTest;");
                const auto foldersAfter = theTrackLibrary.getTrackDatabase().getFoldersContainingMatchingTracks({"selftest"});
                report.check(!foldersBefore.empty() && foldersAfter == foldersBefore,
                    std::format("#117: a folder search after an unrelated SQLite error finds the same folders ({} before, {} after)",
                        foldersBefore.size(),
                        foldersAfter.size()));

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
                    for (RowIndex_t row = 0; row < std::min<int64_t>(rows, 8); ++row)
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

            writeResultsFile(resultsPath, "jucyaudio scan self test", report);
            spdlog::info("[SelfTest] Finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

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
                for (const auto *tag : {"#EXTMIX:", "#EXTMIXDURATION:", "#EXTINF:", "#JAALBUM:", "#JASTART:", "#JADURATION:", "#JASIZE:", "#JATRACKID:"})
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
                const auto outcome = manager.performBackupCheck(settings, dbPath, false, true, true);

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
                const auto backup = opened ? manager.performBackupCheck(settings, libraryPath, false, true, true) : BackupOutcome{};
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

        int runTimelineSelfTest(const std::filesystem::path &selfTestRoot, const std::filesystem::path &databasePath)
        {
            Report report;
            // Its own library again: this suite writes to the mix it builds, and the checks are about
            // what a second writer does to a timeline that is already showing it.
            const auto workRoot = selfTestRoot / "timeline-library";
            const auto resultsPath = selfTestRoot / "timeline-results.txt";

            spdlog::info("[SelfTest] Starting timeline self test. Root: {}", pathToString(selfTestRoot));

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
                    // The first branch deliberately withholds the last track, so what comes out before
                    // the failure is a genuine prefix - fewer rows than the clean read gave - and not
                    // the whole answer with an error stapled to the end. A check that could not tell
                    // those apart would pass on a read that had finished and then tripped.
                    const bool broken = saboteur.open(pathToString(partialDbPath)) &&
                        saboteur.execute("PRAGMA legacy_alter_table=ON;") &&
                        saboteur.execute("ALTER TABLE Tracks RENAME TO Tracks_real;") &&
                        saboteur.execute("CREATE VIEW Tracks AS SELECT * FROM Tracks_real WHERE track_id < 602 "
                                         "UNION ALL SELECT * FROM Tracks_real WHERE track_id = abs(-9223372036854775807 - 1);");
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
                constexpr double kRate = 44100.0;
                const auto blockMs = static_cast<int64_t>(kBlock * 1000.0 / kRate); // 11 ms, truncated as getPosition does
                const auto samplesAt = [kRate](int64_t ms)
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

                Toolbar::filter(toolbar).setText("bpm:>120", false);
                Toolbar::clear(toolbar).triggerClick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
                report.check(Toolbar::filter(toolbar).isEmpty(), "#71: the clear button empties the filter box");
                report.check(applied == std::vector<std::string>{""},
                    std::format("#71: and applies the empty filter once, as Return would ({} call(s))", applied.size()));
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
                        editor.loadMix(node);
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
                        editor.loadMix(node);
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
                            }
                        }
                        const auto rowsBefore = loader.getMixTracks().size();
                        // A value nothing would compute: the rows here all start at zero, so the mix is as long with
                        // one track as with three, and only a refresh can put the computed length back.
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

            // --- 15. The process start is measurable, for the startup log lines (#73) ---
            {
                const auto first = millisecondsSinceProcessStart();
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
                const auto second = millisecondsSinceProcessStart();
#if JUCE_WINDOWS
                report.check(first.has_value() && second.has_value() && *first > 0 && *second >= *first + 15 && *second < 24LL * 3600 * 1000,
                    std::format("#73: the time since the process started is known and moves with the clock ({} ms, then {} ms)",
                        first.value_or(-1),
                        second.value_or(-1)));
#else
                report.check(!first.has_value(), "#73: where it is not implemented, the time since the process started is reported as unknown");
#endif
            }

            writeResultsFile(resultsPath, "jucyaudio timeline self test", report);
            spdlog::info("[SelfTest] Timeline test finished with {} failure(s). Results: {}", report.failures(), pathToString(resultsPath));
            return report.failures() == 0 ? 0 : 1;
        }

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
                    folders.invalidateCache();
                    std::ignore = folders.getFolderById(1);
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

                    folders.invalidateCache();
                    std::ignore = folders.getFolderById(1);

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

                    folders.invalidateCache();
                    std::ignore = folders.getFolderById(1);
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

                    folders.invalidateCache();
                    std::ignore = folders.getFolderById(1);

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
                    report.check(albumCount("Albums") == 3, "and the complete read still leaves that folder alone");
                }
            }

            // --- The scanner's second guard: a root whose folders cannot be determined (#43) ---
            //
            // TrackScanner reads the folder tree twice: once for the scan scope and once per root, for
            // inspectedFolders. The first guard is covered above. The second fires only when the cache goes
            // invalid between the two and then cannot be rebuilt, which is staged here without timing:
            //   - the scanning database's cache is built, and then a folder under the first root is created
            //     through another connection, so the cache is valid but does not have it;
            //   - Albums loses the column the cache build reads, so every rebuild fails after the folders
            //     have been read - the maps hold them, so a root's path still resolves, but the cache never
            //     becomes valid again;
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
                    sabotaged = saboteur.open(pathToString(guardDbPath)) && saboteur.execute("ALTER TABLE Albums DROP COLUMN album_artist;");
                }
                report.check(rootAId > 0 && rootBId > 0 && behindItsBack > 0 && sabotaged,
                    std::format("#43: staged two roots, a folder the scanning cache does not have (id {}) and an album read that fails", behindItsBack));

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
                    node->release(REFCOUNT_DEBUG_ARGS);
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
