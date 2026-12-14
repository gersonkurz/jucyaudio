#include <Config/toml_backend.h>
#include <Database/BackgroundTasks/BpmAnalysisTask.h>
#include <Database/BackgroundTasks/MissingFileCheckTask.h>
#include <Database/DatabaseBackupManager.h>
#include <Database/Includes/MixInfo.h>
#include <Database/Nodes/AlbumsNode.h>
#include <Database/Nodes/MixNode.h>
#include <Database/Nodes/RootNode.h>
#include <Database/Nodes/TypedOverviewNode.h>
#include <Database/Nodes/VirtualFolderNode.h>
#include <Database/Nodes/VirtualFoldersOverview.h>
#include <Database/Nodes/WorkingSetNode.h>
#include <Database/Sqlite/SqliteEQPresetManager.h>
#include <Database/Sqlite/SqliteReverbPresetManager.h>
#include <Database/Sqlite/SqliteTrackDatabase.h>
#include <Database/UndoManager.h>
#include <UI/ConfirmBox.h>
#include <UI/AboutDialog.h>
#include <UI/BatchExportDialog.h>
#include <UI/BatchExportProgressDialog.h>
#include <UI/CheckboxLookAndFeel.h>
#include <UI/ColumnConfiguratorDialog.h>
#include <UI/CreateMixDialogComponent.h>
#include <UI/CreateWorkingSetDialogComponent.h>
#include <UI/DatabaseMaintenanceDialog.h>
#include <UI/DatabaseRestoreTask.h>
#include <UI/EditMixMetaDataDialog.h>
#include <UI/EditWorkingSetMetaDataDialog.h>
#include <UI/EqualizerDialog.h>
#include <UI/ExportMixDialog.h>
#include <UI/ILongRunningTask.h>
#include <UI/LibraryRootsComponent.h>
#include <UI/MainComponent.h>
#include <UI/MarkerEditDialog.h>
#include <UI/Plugins/PluginChainEditor.h>
#include <UI/Plugins/PluginScanDialog.h>
#include <UI/ReverbDialog.h>
#include <UI/Settings.h>
#include <UI/SettingsDialog.h>
#include <UI/SingletonDialog.h>
#include <UI/SkippedTracksDialog.h>
#include <UI/TaskDialog.h>
#include <UI/ThemeBrowserDialog.h>
#include <UI/TrackDetailsDialog.h>
#include <Utils/AssortedUtils.h>
#include <Utils/LoggingUtils.h>
#include <Utils/UiUtils.h>
#include <algorithm>
#include <charconv>
#include <format>
#include <random>
#include <spdlog/spdlog.h>
#ifndef JUCE_WINDOWS
#include <unistd.h>
#endif


namespace jucyaudio
{
    using namespace database;

    namespace // anonymous
    {
        juce::String formatTrackDetails(const database::TrackInfo& trackInfo)
        {
            const auto& trackDb = theTrackLibrary.getTrackDatabase();
            const auto fullPath = trackInfo.reconstructFullPath(trackDb);
            const juce::String bitrateText = trackInfo.bitrate > 0 ? juce::String(trackInfo.bitrate) + " kbps" : "Unknown";
            const juce::String sampleRateText = trackInfo.samplerate > 0 ? juce::String(trackInfo.samplerate) + " Hz" : "Unknown";
            const juce::String channelsText = trackInfo.channels > 0 ? juce::String(trackInfo.channels) : "Unknown";
            const juce::String codecText = trackInfo.codec_name.empty() ? "Unknown" : juce::String(trackInfo.codec_name);
            const juce::String titleText = trackInfo.title.empty() ? juce::String(trackInfo.filename) : juce::String(trackInfo.title);
            const juce::String artistText = trackInfo.artist_name.empty() ? "Unknown" : juce::String(trackInfo.artist_name);
            const juce::String albumText = trackInfo.album_title.empty() ? "Unknown" : juce::String(trackInfo.album_title);
            const juce::String bpmText =
                trackInfo.bpm.has_value() ? juce::String(static_cast<double>(*trackInfo.bpm) / database::BPM_NORMALIZATION, 1) : "Unknown";
            const juce::String yearText = trackInfo.year > 0 ? juce::String(trackInfo.year) : "Unknown";

            juce::String details;
            details << "Title: " << titleText
                    << "\nArtist: " << artistText
                    << "\nAlbum: " << albumText
                    << "\nYear: " << yearText
                    << "\nTrack ID: " << juce::String(trackInfo.trackId)
                    << "\n\nFile: " << juce::String(trackInfo.filename)
                    << "\nPath: " << ui::jucePathFromFs(fullPath)
                    << "\n\nDuration: " << juce::String(durationToString(trackInfo.duration))
                    << "\nFormat: " << codecText
                    << "\nBitrate: " << bitrateText
                    << "\nSample Rate: " << sampleRateText
                    << "\nChannels: " << channelsText
                    << "\nBPM: " << bpmText
                    << "\nFile Size: " << juce::File::descriptionOfSizeInBytes(static_cast<juce::int64>(trackInfo.filesize_bytes));
            return details;
        }
    } // namespace

    namespace ui
    {
        void MainComponent::handleNodeActionFromToolbar(DataAction action)
        {
            if (!m_currentNode)
                return;
            handleNodeActionFromNavigationPanel(m_currentNode, action);
        }

        void MainComponent::handleNodeActionFromNavigationPanel(INavigationNode *node, DataAction action)
        {
            m_statusPanel.getStatusBar().postMessage("Node action: " + juce::String(dataActionToString(action, m_currentNode)), false);

            switch (action)
            {
            case DataAction::CreateWorkingSet:
                createWorkingSet();
                break;
            case DataAction::RemoveDuplicates:
                onRemoveDuplicates(m_currentNode);
                break;
            case DataAction::CreateMix:
                createMix();
                break;
            case DataAction::Delete:
                onDataActionDelete(m_currentNode);
                break;
            case DataAction::ExportMix:
                onExportMix(node);
                break;
            case DataAction::EditWorkingSetMetadata:
                onEditWorkingSetMetadata(node);
                break;
            case DataAction::EditMixMetadata:
                onEditMixMetadata(node);
                break;
            case DataAction::RunBpmAnalysis:
                onRunBpmAnalysis(node);
                break;
            case DataAction::ShowMixEditor:
                onShowMixEditor();
                break;
            case DataAction::ShowTrackEditor:
                onShowTrackEditor();
                break;
            case DataAction::Settings:
                SettingsDialog::showSettingsDialog(this,
                    [this]()
                    {
                        applyThemeLive(theThemeManager.getCurrentThemeIndex());
                    });
                break;
            case DataAction::ScanFolders:
                onShowScanDialog();
                break;
            case DataAction::ShowEqualizer:
                toggleEqualizerWindow();
                break;
            case DataAction::ShowReverb:
                toggleReverbWindow();
                break;
            case DataAction::ShowMasterEffects:
                showMasterEffectsWindow();
                break;
            case DataAction::ToggleMasterEffectsBypass:
                toggleMasterEffectsBypass();
                break;
            case DataAction::UnlockMixForEditing:
                onUnlockMixForEditing(node);
                break;
            default:
                spdlog::error("Unsupported action '{}' for node '{}' in MainComponent::handleNodeActionFromNavigationPanel. This should not happen.",
                    dataActionToString(action, m_currentNode).toStdString(),
                    node->getName());
                break;
            }
        }

        void MainComponent::handleRowActionFromDataView(RowIndex_t rowIndex, DataAction action, const juce::Point<int> & /*screenPos*/)
        {
            switch (action)
            {
            case DataAction::Play:
                playDataRow(rowIndex);
                break;
            case DataAction::CreateWorkingSet:
                createWorkingSet();
                break;
            case DataAction::CreateMix:
                createMix();
                break;
            case DataAction::Delete:
                onDataActionRemoveNamedObjects(); //-V1037
                break;
            case DataAction::RunBpmAnalysis:
                onRunBpmAnalysisForSelectedRows();
                break;
            case DataAction::CheckFilesOnDisk:
                onCheckFilesForSelectedRows();
                break;
            case DataAction::ShuffleSelection:
                onShuffleSelection(rowIndex);
                break;
            case DataAction::ShowDetails:
            {
                if (!m_currentNode)
                    break;
                auto rows = m_dataViewComponent.getSelectedRowIndices();
                if (rows.empty())
                    rows = {rowIndex};
                launchTrackDetailsDialog(m_currentNode->getTrackInfosForOperation(rows).trackInfos);
                break;
            }
            case DataAction::ShowInFolder:
                onShowInFolder(rowIndex);
                break;
            case DataAction::CopyToClipboard:
                onCopyToClipboard(rowIndex);
                break;
            case DataAction::RemoveTracks: // TODO: we should do this only from the data View
                onDataActionRemoveNamedObjects();
                break;
            case DataAction::DeleteTracksFromLibrary:
                onDeleteTracksFromLibrary();
                break;
            case DataAction::None:
            default:
                break;
            }
        }

        void MainComponent::onRunBpmAnalysis(INavigationNode *node)
        {
            if (!node)
                return;

            // Use the Node-Centric method to get all track IDs
            const auto trackResult = node->getAllTrackInfosForOperation();
            if (trackResult.trackInfos.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No tracks to analyze.", true);
                return;
            }

            // Taken now, not when the report is shown: by then the user may have navigated elsewhere, and
            // the report's Remove applies to the set the analysis ran on.
            const auto workingSetId = node->getWorkingSetId();
            const auto workingSetName = node->getName();

            auto *task = new background_tasks::BpmAnalysisTask{std::move(trackResult.trackInfos)};
            TaskDialog::launch("BPM Analysis",
                task,
                TaskDialog::AutoCloseMode::NoAutoClose,
                500,
                this,
                [this, task, workingSetId, workingSetName](bool /*success*/)
                {
                    // With the node's rows read again: the analysis wrote BPM values, and in a view sorted
                    // or filtered by BPM that moves rows. The node holds two pages, and neither is read
                    // again by scrolling between them (#127).
                    m_dataViewComponent.refreshView(true);
                    if (!task->getSkippedTracks().empty())
                    {
                        showSkippedTracksReport(task->getSkippedTracks(), workingSetId, workingSetName);
                    }
                });
            task->release(REFCOUNT_DEBUG_ARGS);
        }

        void MainComponent::onRemoveDuplicates(INavigationNode *node)
        {
            if (!node)
                return;

            const auto workingSetId = node->getWorkingSetId();
            if (workingSetId <= 0)
            {
                m_statusPanel.getStatusBar().postMessage("No working set to analyze.", true);
                return;
            }

            class RemoveDuplicatesFromWorkingSet : public ILongRunningTask
            {
            public:
                RemoveDuplicatesFromWorkingSet(WorkingSetId workingSetId)
                    : ILongRunningTask{"Remove duplicates from working set", true},
                      m_workingSetId{workingSetId}
                {
                }

            private:
                ~RemoveDuplicatesFromWorkingSet() override
                {
                }

                static std::string createUniqueTrackKey(const TrackInfo &ti)
                {
                    return std::format("{}/{}/{}/{}/{}", ti.artist_name, ti.album_title, ti.title, ti.bpm.has_value() ? *ti.bpm : 0, ti.duration);
                }

                void run(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel) override
                {
                    // Step 1: Finalize the mix (prune working set, update status)
                    progressCb(-1, "Removing tracks from working set");
                    if (shouldCancel)
                    {
                        completionCb(false, "Cancelled before finalization.");
                        return;
                    }

                    TrackQueryArgs tqa{};
                    tqa.workingSetId = m_workingSetId;
                    tqa.usePaging = false;
                    const auto allTracks{theTrackLibrary.getTrackDatabase().getTracks(tqa)};
                    spdlog::info("Found a total of {} tracks in working set {}", allTracks.size(), m_workingSetId);

                    std::vector<TrackId> trackIdsToRemove;

                    std::unordered_set<std::string> uniqueTrackKeys;
                    for (const auto &track : allTracks)
                    {
                        const auto uniqueTrackKey{createUniqueTrackKey(track)};
                        if (uniqueTrackKeys.contains(uniqueTrackKey))
                        {
                            // Duplicate found, remove it
                            trackIdsToRemove.push_back(track.trackId);
                        }
                        else
                        {
                            // Track is unique, keep it
                            uniqueTrackKeys.insert(uniqueTrackKey);
                        }
                    }
                    spdlog::info("Found {} duplicates in working set {}", trackIdsToRemove.size(), m_workingSetId);
                    if (!trackIdsToRemove.empty())
                    {
                        theTrackLibrary.getWorkingSetManager().removeTracksFromWorkingSet(m_workingSetId, trackIdsToRemove);
                    }
                }

            private:
                const WorkingSetId m_workingSetId;
            };

            auto *task = new RemoveDuplicatesFromWorkingSet{workingSetId};
            TaskDialog::launch("Removing Duplicates",
                task,
                TaskDialog::AutoCloseMode::NoAutoClose,
                500,
                this,
                [this](bool /*success*/)
                {
                    m_dataViewComponent.refreshView(true); // rows were removed; the node's pages are read again
                });
            task->release(REFCOUNT_DEBUG_ARGS);
        }

        void MainComponent::onShuffleSelection(RowIndex_t clickedRow)
        {
            if (!m_currentNode)
                return;

            const auto workingSetId = m_currentNode->getWorkingSetId();
            if (workingSetId <= 0)
                return;

            auto rows = m_dataViewComponent.getSelectedRowIndices();
            if (rows.empty())
                rows = {clickedRow};

            std::vector<TrackId> trackIds;
            for (const auto &trackInfo : m_currentNode->getTrackInfosForOperation(rows).trackInfos)
            {
                trackIds.push_back(trackInfo.trackId);
            }

            if (!theTrackLibrary.getWorkingSetManager().shuffleTracks(workingSetId, trackIds))
            {
                m_statusPanel.getStatusBar().postMessage("Failed to shuffle the selected tracks.", true);
                return;
            }

            // Flush: the node is still holding the rows it fetched in the old order. The selection stays
            // as it is, and still covers the same tracks, because they only traded rows among themselves.
            m_dataViewComponent.refreshView(true, SelectionOnRefresh::Keep);
            m_statusPanel.getStatusBar().postMessage(juce::String(trackIds.size()) + " tracks shuffled.", false);
        }

        void MainComponent::onCheckFilesForSelectedRows()
        {
            if (!m_currentNode)
            {
                return;
            }

            const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            if (selectedRows.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No rows selected to check.", true);
                return;
            }

            auto trackResult = m_currentNode->getTrackInfosForOperation(selectedRows);
            if (trackResult.trackInfos.empty())
            {
                m_statusPanel.getStatusBar().postMessage(trackResult.nonApplicableCount > 0 ? "The selected items are not tracks." : "No tracks selected to check.",
                    true);
                return;
            }

            checkFilesForTracks(std::move(trackResult.trackInfos));
        }

        void MainComponent::checkFilesForTracks(std::vector<TrackInfo> tracks)
        {
            // Paths are resolved here, on the message thread: reconstructFullPath() reads the library's
            // folder cache, which a worker has no business touching. The worker gets plain values and
            // only stats and updates.
            std::vector<background_tasks::MissingFileCheckTask::WorkItem> items;
            items.reserve(tracks.size());
            for (const auto &track : tracks)
            {
                items.push_back({track.trackId, track.reconstructFullPath(), track.filename, track.is_missing});
            }

            const auto trackCount = items.size();

            // Refreshing is driven by the task rather than by the dialog's completion callback, because
            // that callback is discarded if the window is closed with its title-bar button - and changes
            // are committed as the check goes, so an abandoned run still leaves rows corrected in the
            // database and stale on screen.
            juce::Component::SafePointer<MainComponent> safeThis{this};
            auto *task = new background_tasks::MissingFileCheckTask{std::move(items),
                [safeThis]()
                {
                    // Called on the worker thread; the view belongs to the message thread.
                    juce::MessageManager::callAsync(
                        [safeThis]()
                        {
                            if (safeThis != nullptr)
                            {
                                safeThis->m_dataViewComponent.refreshView(true);
                            }
                        });
                }};

            TaskDialog::launch("Checking Files",
                task,
                TaskDialog::AutoCloseMode::Immediate,
                0,
                this,
                [this, task](bool success)
                {
                    // Only the summary message lives here. The refresh above happens either way; losing
                    // this line when the user dismisses the dialog is no loss.
                    if (!success)
                    {
                        return;
                    }

                    const auto recovered = task->getRecoveredCount();
                    const auto newlyMissing = task->getNewlyMissingCount();
                    const auto stillMissing = task->getStillMissingCount();
                    // Files the check could not ask about are said in every message: their flags were not touched.
                    const auto unchecked = task->getUncheckedCount();
                    const auto uncheckedNote = unchecked > 0 ? std::format(" {} track(s) could not be checked; see the log.", unchecked) : std::string{};

                    if (recovered == 0 && newlyMissing == 0)
                    {
                        const std::string nothingChanged = stillMissing > 0 ? std::format("Nothing changed; {} track(s) are still missing.", stillMissing)
                                                           : unchecked > 0  ? "Nothing changed."
                                                                            : "All files are where they should be.";
                        m_statusPanel.getStatusBar().postMessage(nothingChanged + uncheckedNote, stillMissing > 0 || unchecked > 0);
                        return;
                    }

                    std::string message;
                    if (recovered > 0)
                    {
                        message = std::format("{} track(s) found again", recovered);
                    }
                    if (newlyMissing > 0)
                    {
                        message += message.empty() ? "" : ", ";
                        message += std::format("{} track(s) now missing", newlyMissing);
                    }
                    m_statusPanel.getStatusBar().postMessage(message + "." + uncheckedNote, newlyMissing > 0 || unchecked > 0);
                });

            task->release(REFCOUNT_DEBUG_ARGS);
            spdlog::info("Checking {} track(s) for missing files.", trackCount);
        }

        void MainComponent::onRunBpmAnalysisForSelectedRows()
        {
            // Get selected rows
            const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            if (selectedRows.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No rows selected for analysis.", true);
                return;
            }

            // Use the new Node-Centric method to get track IDs
            const auto trackResult = m_currentNode->getTrackInfosForOperation(selectedRows);

            if (trackResult.trackInfos.empty())
            {
                if (trackResult.nonApplicableCount > 0)
                {
                    m_statusPanel.getStatusBar().postMessage(std::format("The selected items are not tracks and cannot be analyzed."), true);
                }
                else
                {
                    m_statusPanel.getStatusBar().postMessage("No tracks selected for analysis.", true);
                }
                return;
            }

            // Show a note if some selections were skipped
            if (trackResult.nonApplicableCount > 0)
            {
                m_statusPanel.getStatusBar().postMessage(
                    std::format("Analyzing {} tracks ({} non-track items skipped)", trackResult.trackInfos.size(), trackResult.nonApplicableCount), false);
            }

            // As in onRunBpmAnalysis: the set the analysis runs on, not whatever is current when it ends.
            const auto workingSetId = m_currentNode->getWorkingSetId();
            const auto workingSetName = m_currentNode->getName();

            auto *task = new background_tasks::BpmAnalysisTask{std::move(trackResult.trackInfos)};
            TaskDialog::launch("BPM Analysis",
                task,
                TaskDialog::AutoCloseMode::WithDelay,
                500, // Show success briefly
                this,
                [this, task, workingSetId, workingSetName](bool /*success*/)
                {
                    // With the node's rows read again: the analysis wrote BPM values, and in a view sorted
                    // or filtered by BPM that moves rows. The node holds two pages, and neither is read
                    // again by scrolling between them (#127).
                    m_dataViewComponent.refreshView(true);
                    if (!task->getSkippedTracks().empty())
                    {
                        showSkippedTracksReport(task->getSkippedTracks(), workingSetId, workingSetName);
                    }
                });
            task->release(REFCOUNT_DEBUG_ARGS);
        }

        void MainComponent::showSkippedTracksReport(const std::vector<background_tasks::SkippedTrack> &skipped,
            WorkingSetId workingSetId,
            const std::string &workingSetName)
        {
            std::vector<SkippedTracksDialog::Entry> entries;
            entries.reserve(skipped.size());
            for (const auto &entry : skipped)
            {
                auto reason = std::string{background_tasks::describe(entry.reason)};
                if (!entry.detail.empty())
                {
                    reason += ": " + entry.detail;
                }
                entries.push_back(SkippedTracksDialog::Entry{entry.track.filename, entry.track.reconstructFullPath(), std::move(reason)});
            }

            juce::String summary{juce::String::fromUTF8(background_tasks::summarizeSkippedTracks(skipped).c_str())};
            summary << " None of them has a BPM. The ones that could not be read are marked as bad format, so background analysis leaves them alone.";

            const auto removable = background_tasks::removableTrackIds(skipped);
            if (workingSetId <= 0 || removable.empty())
            {
                SkippedTracksDialog::show("Tracks Not Analyzed", summary, entries, this);
                return;
            }

            // Only the tracks known to be broken. Those skipped by the MP3 size/bitrate rule are fine,
            // so they stay in the set.
            const auto keptCount = skipped.size() - removable.size();
            summary << " Remove the " << static_cast<int>(removable.size()) << " that could not be read from \""
                    << juce::String::fromUTF8(workingSetName.c_str()) << "\"?";
            if (keptCount > 0)
            {
                summary << " The " << static_cast<int>(keptCount) << " skipped by the size/bitrate rule stay.";
            }

            juce::Component::SafePointer<MainComponent> safeThis{this};
            SkippedTracksDialog::showConfirm("Tracks Not Analyzed",
                summary,
                entries,
                "Remove " + juce::String{static_cast<int>(removable.size())} + " from Working Set",
                "Keep All",
                this,
                [safeThis, workingSetId, workingSetName, skipped](bool confirmed)
                {
                    if (safeThis == nullptr)
                    {
                        return;
                    }
                    // Both answers go through applySkippedTracksChoice, so the self test executes what Keep
                    // All does as well as what Remove does.
                    const auto removed = background_tasks::applySkippedTracksChoice(theTrackLibrary.getWorkingSetManager(), workingSetId, skipped, confirmed);
                    if (!confirmed)
                    {
                        return;
                    }
                    auto *self = safeThis.getComponent();
                    if (removed)
                    {
                        self->m_statusPanel.getStatusBar().postMessage(
                            std::format("Removed {} unreadable track(s) from working set '{}'.", *removed, workingSetName), false);
                    }
                    else
                    {
                        self->m_statusPanel.getStatusBar().postMessage(
                            std::format("Could not remove the unreadable tracks from working set '{}'.", workingSetName), true);
                    }
                    // Flush: the node is still holding the rows it fetched before the removal.
                    self->m_dataViewComponent.refreshView(true);
                });
        }

        void MainComponent::refreshViewAfterTrackPlayed(TrackId trackId)
        {
            if (!m_currentNode)
            {
                return;
            }
            // A node that only replaced the track's row has the same rows in the same order, and the same
            // totals: the view paints again and reads nothing (#144).
            if (m_currentNode->refreshAfterTrackPlayed(trackId))
            {
                // Kept: Next, Previous and the move to the next track at the end of one take the selected row as
                // where playback is in the view, and dropping it would start them again at row 0 (owner's
                // decision on #186). Only the played track moved, and the rows between its old and new place by one.
                m_dataViewComponent.refreshView(false, SelectionOnRefresh::Keep);
            }
            else
            {
                m_dataViewComponent.repaint();
            }
        }

        // --- Action Execution Method Stubs ---
        void MainComponent::playDataRow(RowIndex_t rowIndex)
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No node selected for playback.", true);
                return;
            }

            // Use the Node-Centric method with a single row
            const auto trackResult = m_currentNode->getTrackInfosForOperation({rowIndex});
            if (trackResult.trackInfos.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No track info available for row: " + std::to_string(rowIndex), true);
                return;
            }

            const auto &track = trackResult.trackInfos[0];

            spdlog::info("playDataRow: trackId={}, filename={}, folderId={}", track.trackId, track.filename, track.folderId);

            const auto trackPath{track.reconstructFullPath()};

            spdlog::info("playDataRow: reconstructed path = '{}'", trackPath.string());

            juce::File audioFile{jucePathFromFs(trackPath)};

            spdlog::info("playDataRow: juce::File path = '{}', exists = {}", audioFile.getFullPathName().toStdString(), audioFile.existsAsFile());

            if (audioFile.existsAsFile())
            {
                // Stop any mix playback before starting single track
                if (m_playbackController.isPlaying())
                {
                    m_playbackController.stop();
                }

                // uncomment this line, and you get the exceptio
                m_statusPanel.getStatusBar().postMessage(getSafeDisplayText("Playing: " + audioFile.getFileName()), false);
                checkAndUpdateAudioDevice();
                if (!m_playbackController.loadAndPlayFile(audioFile))
                {
                    m_statusPanel.getStatusBar().postMessage(getSafeDisplayText("Error playing: " + audioFile.getFileName()), true);
                    juce::AlertWindow::showMessageBoxAsync(
                        juce::AlertWindow::WarningIcon, "Playback Error", "Cannot play file:\n" + audioFile.getFullPathName());

                    // Update track status to bad_format if it wasn't already marked
                    if (track.status != database::TrackStatus::BadFormat)
                    {
                        theTrackLibrary.getTrackDatabase().updateTrackStatus(track.trackId, database::TrackStatus::BadFormat);
                    }
                }
                else
                {
                    // Update track status to ok if it wasn't already marked
                    if (track.status != database::TrackStatus::Ok)
                    {
                        theTrackLibrary.getTrackDatabase().updateTrackStatus(track.trackId, database::TrackStatus::Ok);
                    }

                    // Update play count and last_played timestamp
                    theTrackLibrary.getTrackDatabase().incrementTrackPlayCount(track.trackId);

                    // Refresh the data view so play count / last_played are visible immediately
                    refreshViewAfterTrackPlayed(track.trackId);

                    // Load waveform when playback starts successfully
                    m_enhancedPlayer.loadFile(audioFile, std::format("{} / {} / {}", track.artist_name, track.album_title, track.title), track.trackId);

                    // Load markers for this track
                    const auto markers = theTrackLibrary.getMarkerManager().getMarkersForTrack(track.trackId);
                    m_enhancedPlayer.setMarkers(markers);

                    // Update DataView to highlight the now-playing track
                    m_dataViewComponent.setPlayingTrackId(track.trackId);
                }
            }
            else
            {
                m_statusPanel.getStatusBar().postMessage("Cannot play: " + std::to_string(track.trackId) + " (No path)", true);
                juce::AlertWindow::showMessageBoxAsync(
                    juce::AlertWindow::WarningIcon, "Playback Error", "Cannot find audio file for: " + std::to_string(track.trackId));
            }
            // UI will update via timer in EnhancedPlayerComponent
        }

        void MainComponent::playAllFromRow(RowIndex_t startRow)
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No node selected for playlist playback.", true);
                return;
            }

            // Get the track at the clicked row (handles folder rows correctly via virtual dispatch)
            const auto clickedTrackResult = m_currentNode->getTrackInfosForOperation({startRow});
            if (clickedTrackResult.trackInfos.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No track at selected row.", true);
                return;
            }
            const auto& clickedTrack = clickedTrackResult.trackInfos[0];

            // Get all tracks from the current view (this returns only tracks, no folder rows)
            const auto allTracks = m_currentNode->getAllTrackInfosForOperation();
            if (allTracks.trackInfos.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No tracks available for playlist.", true);
                return;
            }

            // Find the index of the clicked track in the track array by matching trackId
            size_t startIndex = 0;
            for (size_t i = 0; i < allTracks.trackInfos.size(); ++i)
            {
                if (allTracks.trackInfos[i].trackId == clickedTrack.trackId)
                {
                    startIndex = i;
                    break;
                }
            }

            // Set up the playlist in PlaybackController
            m_playbackController.setPlaylist(
                allTracks.trackInfos,
                startIndex,
                PlaylistSource::Folder,
                m_currentNode->getName()  // Use node name as source context
            );

            spdlog::info("[MainComponent] Started playlist with {} tracks from row {} (track ID {}, playlist index {})",
                        allTracks.trackInfos.size(), startRow, clickedTrack.trackId, startIndex);
        }

        void MainComponent::onDataActionRemoveNamedObjects()
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No data node selected.", true);
                return;
            }
            if (m_currentMainView == MainViewType::MixEditor)
            {
                m_statusPanel.getStatusBar().postMessage("Cannot delete rows in Mix Editor view.", true);
                return;
            }

            const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            if (selectedRows.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No rows selected for removal.", true);
                return;
            }

            // Use the new analyzeDeletionRequest method to get structured deletion information
            const auto analysisResult = m_currentNode->analyzeDeletionRequest(selectedRows);

            // Check if anything can actually be deleted
            if (analysisResult.deletableObjectIds.empty())
            {
                if (analysisResult.nonDeletableCount > 0)
                {
                    m_statusPanel.getStatusBar().postMessage(
                        std::format("The selected {} cannot be removed.",
                            analysisResult.nonDeletableCount == 1 ? analysisResult.itemTypeSingular : analysisResult.itemTypePlural),
                        true);
                }
                else
                {
                    m_statusPanel.getStatusBar().postMessage("Nothing to remove.", true);
                }
                return;
            }

            // Build the warning message using the analysis result
            std::string warningMessage;
            std::string okButtonText;
            const auto nodeName{m_currentNode->getName()};
            const auto deletableCount = analysisResult.deletableObjectIds.size();

            if (deletableCount == 1 && !analysisResult.singleItemName.empty())
            {
                warningMessage = std::format("Do you want to remove the {} \"{}\" from the {} \"{}\"?",
                    analysisResult.itemTypeSingular,
                    analysisResult.singleItemName,
                    m_currentNode->m_refTypeNameForSingleObject,
                    nodeName);
                okButtonText = std::format("Remove {}", analysisResult.itemTypeSingular);
            }
            else
            {
                warningMessage = std::format("Do you want to remove {} {} from the {} \"{}\"?",
                    deletableCount,
                    analysisResult.itemTypePlural,
                    m_currentNode->m_refTypeNameForSingleObject,
                    nodeName);
                okButtonText = std::format("Remove {} {}", deletableCount, analysisResult.itemTypePlural);
            }

            // Add note about non-deletable items if any
            if (analysisResult.nonDeletableCount > 0)
            {
                warningMessage += std::format("\n\nNote: {} {} cannot be removed and will be skipped.",
                    analysisResult.nonDeletableCount,
                    analysisResult.nonDeletableCount == 1 ? "item" : "items");
            }

            // Capture the node and the list of safe object IDs for the callback
            m_currentNode->retain(REFCOUNT_DEBUG_ARGS); // Ensure node stays alive during async operation

            juce::AlertWindow::showAsync(okCancelOptions(juce::MessageBoxIconType::WarningIcon, "Confirm Removal", warningMessage, okButtonText),
                juce::ModalCallbackFunction::create(
                    [this, node = m_currentNode, analysisResult](int result)
                    {
                        if (result == 1) // OK button clicked
                        {
                            // Stop playback before modifying data to prevent audio thread issues
                            stopMixPlayback();

                            // Use the safe list of object IDs
                            bool removalSuccess = node->removeObjects(analysisResult.deletableObjectIds);

                            if (removalSuccess)
                            {
                                // Refresh the node's cache
                                node->refreshCache(true);

                                // If in mix editor view and this is a mix node, reload the mix editor
                                if (m_currentMainView == MainViewType::MixEditor)
                                {
                                    if (auto *mixNode = dynamic_cast<database::MixNode *>(node))
                                    {
                                        m_mixEditorComponent.loadMix(mixNode);
                                    }
                                }

                                // Refresh the data view. Clear selection too: the removed rows are gone and rows
                                // below them have shifted up, so the old row indices no longer mean anything.
                                m_dataViewComponent.clearSelection();
                                m_dataViewComponent.refreshView();
                                // The view's totals changed with the rows. Clearing the selection already
                                // updated the status line, but from the totals held from before (#94).
                                updateTrackCountStatus();

                                // Show success message
                                const auto itemCount = analysisResult.deletableObjectIds.size();
                                const auto itemType = itemCount == 1 ? analysisResult.itemTypeSingular : analysisResult.itemTypePlural;
                                m_statusPanel.getStatusBar().postMessage(std::format("Removed {} {} from {}", itemCount, itemType, node->getName()), false);
                            }
                            else
                            {
                                m_statusPanel.getStatusBar().postMessage(std::format("Failed to remove items from {}", node->getName()), true);
                            }
                        }

                        // Release the node reference we retained earlier
                        node->release(REFCOUNT_DEBUG_ARGS);
                    }));
        }

        void MainComponent::onDeleteTracksFromLibrary()
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No data node selected.", true);
                return;
            }

            const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            if (selectedRows.empty())
            {
                m_statusPanel.getStatusBar().postMessage("No tracks selected for deletion.", true);
                return;
            }

            // Get track IDs from selected rows using the public API
            const auto trackResult = m_currentNode->getTrackInfosForOperation(selectedRows);
            if (trackResult.trackInfos.empty())
            {
                if (trackResult.nonApplicableCount > 0)
                {
                    m_statusPanel.getStatusBar().postMessage("The selected items are not tracks and cannot be deleted from the library.", true);
                }
                else
                {
                    m_statusPanel.getStatusBar().postMessage("No valid tracks selected for deletion.", true);
                }
                return;
            }

            // Extract track IDs
            std::vector<TrackId> trackIds;
            trackIds.reserve(trackResult.trackInfos.size());
            for (const auto& trackInfo : trackResult.trackInfos)
            {
                trackIds.push_back(trackInfo.trackId);
            }

            // Build the confirmation message
            const std::string message = std::format("Are you sure you want to delete {} track(s) from the library?", trackIds.size());

            // Create a custom dialog with three buttons
            auto* alertWindow = new juce::AlertWindow("Delete Tracks from Library",
                message,
                juce::AlertWindow::WarningIcon);

            alertWindow->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
            alertWindow->addButton("Remove from Library", 1);
            alertWindow->addButton("Remove from Library and Hard Drive", 2);

            // Capture necessary data for the modal callback
            m_currentNode->retain(REFCOUNT_DEBUG_ARGS);

            alertWindow->enterModalState(true,
                juce::ModalCallbackFunction::create(
                    [this, node = m_currentNode, trackIds](int result)
                    {
                        if (result == 1 || result == 2) // Remove from Library OR Remove from Library and Hard Drive
                        {
                            const bool deleteFiles = (result == 2);

                            // Stop playback before modifying data
                            stopMixPlayback();

                            // Call the node's deletion method
                            size_t filesNotDeleted = 0;
                            const bool success = node->deleteTracksFromLibrary(trackIds, deleteFiles, filesNotDeleted);

                            if (success)
                            {
                                // Refresh the data view; clear selection because deleted rows are gone and the
                                // row indices below them have shifted.
                                m_dataViewComponent.clearSelection();
                                m_dataViewComponent.refreshView();
                                // The view's totals changed with the rows. Clearing the selection already
                                // updated the status line, but from the totals held from before (#94).
                                updateTrackCountStatus();

                                // The tracks are gone from the library either way; files that are still on disk are
                                // said so, as an error, rather than reported as deleted (#177).
                                if (filesNotDeleted > 0)
                                {
                                    m_statusPanel.getStatusBar().postMessage(
                                        std::format("Deleted {} track(s) from library. {} file(s) could not be deleted - see the log.",
                                            trackIds.size(),
                                            filesNotDeleted),
                                        true);
                                }
                                else
                                {
                                    const std::string fileInfo = deleteFiles ? " and files" : "";
                                    m_statusPanel.getStatusBar().postMessage(
                                        std::format("Deleted {} track(s) from library{}", trackIds.size(), fileInfo), false);
                                }
                            }
                            else
                            {
                                m_statusPanel.getStatusBar().postMessage("Failed to delete tracks from library", true);
                            }
                        }

                        // Release the node reference
                        node->release(REFCOUNT_DEBUG_ARGS);
                    }),
                true);
        }

        bool MainComponent::createWorkingSet()
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No data node selected to create working set from.", true);
                return false;
            }

            if (m_currentMainView == MainViewType::MixEditor)
            {
                m_statusPanel.getStatusBar().postMessage("Cannot create working set in Mix Editor view.", true);
                return false;
            }

            // Check if there are selected rows
            const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            if (!selectedRows.empty())
            {
                // Use the new Node-Centric method to get track IDs
                const auto trackResult = m_currentNode->getTrackInfosForOperation(selectedRows);

                if (trackResult.trackInfos.empty())
                {
                    if (trackResult.nonApplicableCount > 0)
                    {
                        m_statusPanel.getStatusBar().postMessage("The selected items are not tracks and cannot be added to a working set.", true);
                    }
                    else
                    {
                        m_statusPanel.getStatusBar().postMessage("No tracks selected for working set.", true);
                    }
                    return false;
                }

                // Show a note if some selections were skipped
                if (trackResult.nonApplicableCount > 0)
                {
                    m_statusPanel.getStatusBar().postMessage(
                        std::format(
                            "Creating working set from {} tracks ({} non-track items skipped)", trackResult.trackInfos.size(), trackResult.nonApplicableCount),
                        false);
                }

                return createWorkingSetFromTrackInfos(trackResult.trackInfos);
            }
            else // if (m_currentNode)
            {
                assert(m_currentNode != nullptr);
                return createWorkingSetFromNode(m_currentNode);
            }
            // PVS-Studio detected this as unreadable code: we're returning early if m_currentNode is null at the entry of the method
            //m_statusPanel.getStatusBar().postMessage("Internal error: no selection, and no current node?", true);
            //return false;
        }

        bool MainComponent::createWorkingSetFromTrackInfos(std::vector<TrackInfo> trackInfos)
        {
            return onHandleCreateWorkingSetDialog(static_cast<int64_t>(trackInfos.size()),
                [this, trackInfos](const juce::String &name, WorkingSetId targetWsId)
                {
                    onCreateWorkingSetFromTrackInfosCallback(name, targetWsId, trackInfos);
                });
        }

        void MainComponent::onCommonCreateWorkingSetCallback(bool success, const WorkingSetInfo &workingSetInfo)
        {
            if (success)
            {
                m_statusPanel.getStatusBar().postMessage("Working set '" + workingSetInfo.name + "' created successfully.", false);
                m_navigationTree.onWorkingSetCreated(workingSetInfo.id);
            }
            else
            {
                m_statusPanel.getStatusBar().postMessage("Failed to create working set: " + workingSetInfo.name, true);
            }
        }

        void MainComponent::onCreateWorkingSetFromTrackInfosCallback(const juce::String &name, WorkingSetId targetWsId, std::vector<TrackInfo> trackInfos)
        {
            WorkingSetInfo workingSetInfo;

            if (targetWsId == -1)
            {
                // Create new working set
                onCommonCreateWorkingSetCallback(
                    theTrackLibrary.getWorkingSetManager().createWorkingSetFromTrackInfos(trackInfos, name.toStdString(), workingSetInfo), workingSetInfo);
            }
            else
            {
                // Append to existing working set
                bool success = theTrackLibrary.getWorkingSetManager().addToWorkingSet(targetWsId, trackInfos);
                if (success)
                {
                    // Get the working set name for the success message
                    auto workingSets = theTrackLibrary.getWorkingSetManager().getWorkingSets({});
                    auto it = std::find_if(workingSets.begin(),
                        workingSets.end(),
                        [targetWsId](const WorkingSetInfo &ws)
                        {
                            return ws.id == targetWsId;
                        });

                    if (it != workingSets.end())
                    {
                        workingSetInfo = *it;
                        m_statusPanel.getStatusBar().postMessage(
                            std::format("Added {} tracks to working set '{}'", trackInfos.size(), workingSetInfo.name), false);
                        // Refresh the working set node to show the new track count
                        m_navigationTree.onWorkingSetCreated(targetWsId);
                    }
                }
                else
                {
                    m_statusPanel.getStatusBar().postMessage("Failed to append tracks to working set", true);
                }
            }
        }

        bool MainComponent::createWorkingSetFromNode(const INavigationNode *node)
        {
            int64_t trackCount;
            if (!node->getTotalTrackCount(trackCount))
            {
                m_statusPanel.getStatusBar().postMessage("Error retrieving track count from node.", true);
                return false;
            }
            // Same shape as the two metadata dialogs: this one reaches the same
            // DefaultDialogWindow through SingletonComponentDialog::showComponent, whose modal path
            // is launchOptions.launchAsync().
            node->retain(REFCOUNT_DEBUG_ARGS);
            const std::shared_ptr<const INavigationNode> nodeRef{node,
                [](const INavigationNode *released)
                {
                    released->release(REFCOUNT_DEBUG_ARGS);
                }};

            return onHandleCreateWorkingSetDialog(trackCount,
                [this, nodeRef](const juce::String &name, WorkingSetId targetWsId)
                {
                    onCreateWorkingSetFromNodeCallback(name, targetWsId, nodeRef.get());
                });
        }

        bool MainComponent::onHandleCreateWorkingSetDialog(int64_t trackCount, OnCreateWorkingSetCallback callback)
        {
            if (trackCount <= 0)
            {
                m_statusPanel.getStatusBar().postMessage("No tracks available for working-set creation", true);
                return false;
            }
            auto *dialog = new CreateWorkingSetDialogComponent{trackCount, callback};

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = false;
            launchOptions.componentToCentreAround = this;

            SingletonComponentDialog::showComponent("CreateWorkingSet", "Create Working Set", dialog, launchOptions,
                true); // modal-style
            return true;
        }

        void MainComponent::onCreateWorkingSetFromNodeCallback(const juce::String &name, WorkingSetId targetWsId, const INavigationNode *node)
        {
            assert(node != nullptr);
            WorkingSetInfo workingSetInfo;

            if (targetWsId == -1)
            {
                // Create new working set
                // Check if this is a VirtualFolderNode
                if (const auto *virtualFolderNode = dynamic_cast<const VirtualFolderNode *>(node))
                {
                    // Use the new recursive method for virtual folders
                    onCommonCreateWorkingSetCallback(theTrackLibrary.getWorkingSetManager().createWorkingSetFromVirtualFolder(
                                                         virtualFolderNode->getFolderId(), name.toStdString(), workingSetInfo, true),
                        workingSetInfo);
                }
                else
                {
                    // Use the standard query-based method for other nodes
                    onCommonCreateWorkingSetCallback(
                        theTrackLibrary.getWorkingSetManager().createWorkingSetFromQuery(*node->getQueryArgs(), name.toStdString(), workingSetInfo),
                        workingSetInfo);
                }
            }
            else
            {
                // Append to existing working set
                bool success = false;
                int64_t addedTrackCount = 0;

                if (const auto *virtualFolderNode = dynamic_cast<const VirtualFolderNode *>(node))
                {
                    success = theTrackLibrary.getWorkingSetManager().addVirtualFolderToWorkingSet(targetWsId, virtualFolderNode->getFolderId(), true);
                    if (success)
                    {
                        TrackQueryArgs args;
                        const auto &folderDb = theTrackLibrary.getFolderDatabase();
                        const auto allChildFolders = folderDb.getAllChildFolders({virtualFolderNode->getFolderId()});
                        args.folderIds = std::vector<FolderId>{allChildFolders.begin(), allChildFolders.end()};
                        args.usePaging = false;
                        addedTrackCount = static_cast<int64_t>(theTrackLibrary.getTracks(args).size());
                    }
                }
                else
                {
                    const auto trackResult = node->getAllTrackInfosForOperation();
                    success = theTrackLibrary.getWorkingSetManager().addToWorkingSet(targetWsId, trackResult.trackInfos);
                    addedTrackCount = static_cast<int64_t>(trackResult.trackInfos.size());
                }

                if (success)
                {
                    // Get the working set name for the success message
                    auto workingSets = theTrackLibrary.getWorkingSetManager().getWorkingSets({});
                    auto it = std::find_if(workingSets.begin(),
                        workingSets.end(),
                        [targetWsId](const WorkingSetInfo &ws)
                        {
                            return ws.id == targetWsId;
                        });

                    if (it != workingSets.end())
                    {
                        workingSetInfo = *it;
                        m_statusPanel.getStatusBar().postMessage(
                            std::format("Added {} tracks to working set '{}'", addedTrackCount, workingSetInfo.name), false);
                        // Refresh the working set node to show the new track count
                        m_navigationTree.onWorkingSetCreated(targetWsId);
                    }
                }
                else
                {
                    m_statusPanel.getStatusBar().postMessage("Failed to append tracks to working set", true);
                }
            }
        }

        // helper method to get all tracks from a node using the Node-Centric architecture
        std::vector<TrackInfo> getAllTracks(const INavigationNode *node)
        {
            if (node)
            {
                // Use the Node-Centric method to get all valid tracks
                const auto trackResult = node->getAllTrackInfosForOperation();
                return trackResult.trackInfos;
            }
            return {};
        }

        void MainComponent::onExportMix(INavigationNode *selectedNode)
        {
            assert(selectedNode != nullptr && "Selected node should not be null in onExportMix()");

            const auto mixNode{static_cast<MixNode *>(selectedNode)};
            const auto mixInfo{mixNode->getMixInfo()};

            // Retained across the dialog, because it can rename the mix now and the node has to still
            // be there afterwards to be told about it.
            //
            // Released by the lifetime of this handle rather than by a line in the callback, and that
            // distinction is the whole point. Two dismissals reach neither: the title-bar button,
            // through DefaultDialogWindow::closeButtonPressed, and window-level Escape, which
            // DialogWindow::escapeKeyPressed handles itself. They are separate paths - Escape does not
            // go through the close button - but both are setVisible(false) and nothing else. The
            // content's callback is never invoked, the owned dialog is destroyed, and a release
            // written inside that callback simply does not happen. A shared_ptr captured by the
            // callback is destroyed with it on every one of those paths, and exactly once.
            selectedNode->retain(REFCOUNT_DEBUG_ARGS);
            const std::shared_ptr<INavigationNode> nodeRef{selectedNode,
                [](INavigationNode *node)
                {
                    node->release(REFCOUNT_DEBUG_ARGS);
                }};

            // Create and show the export dialog instead of just a file chooser
            auto *dialog = new ExportMixDialog{mixInfo,
                [this, nodeRef, originalName = mixInfo.name](
                    ExportMixDialog::Result result, const database::MixInfo &finalMixInfo, const audio::ActiveExportSettings &settings)
                {
                    // Before anything else, because whatever happens next should say the new name.
                    // The dialog has already written it to the database; this is the tree catching up,
                    // which otherwise waits for a refresh that may not come.
                    if (finalMixInfo.name != originalName)
                    {
                        m_navigationTree.onNodeRenamed(nodeRef.get(), finalMixInfo.name);
                    }

                    if (result == ExportMixDialog::Result::ExportNow)
                    {
                        this->onExportMixSettingsReceived(finalMixInfo, settings);
                    }
                    else if (result == ExportMixDialog::Result::ScheduleForLater)
                    {
                        if (theTrackLibrary.getMixManager().scheduleMixForExport(finalMixInfo.mixId, settings))
                        {
                            spdlog::info("Mix '{}' scheduled for export", finalMixInfo.name);
                            m_navigationTree.onMixExportStatusChanged();
                        }
                        else
                        {
                            spdlog::error("Failed to schedule mix '{}' for export", finalMixInfo.name);
                        }
                    }
                }};

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(dialog);
            launchOptions.dialogTitle = "Export Mix";
            launchOptions.componentToCentreAround = this;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = true;
            launchOptions.launchAsync();
        }

        void MainComponent::onBatchExport()
        {
            auto *dialog = new BatchExportDialog{
                [this](std::vector<IMixManager::ScheduledExport> mixesToExport)
                {
                    if (mixesToExport.empty())
                        return;

                    stopMixPlayback();

                    BatchExportProgressDialog::launch(
                        std::move(mixesToExport),
                        m_audioLibrary.getMixExporter(),
                        this,
                        [this](bool /*success*/)
                        {
                            m_navigationTree.onMixExportStatusChanged();
                        },
                        makeExportedNotifier());
                }};

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(dialog);
            launchOptions.dialogTitle = "Export Scheduled Mixes";
            launchOptions.componentToCentreAround = this;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = true;
            launchOptions.launchAsync();
        }

        class FinalizeAndExportTask : public ILongRunningTask
        {
        public:
            /// @p onExported is called on the task's thread once the exporter has recorded the mix as exported (#223).
            FinalizeAndExportTask(
                const MixInfo &mixInfo, const audio::IMixExporter &exporter, const audio::ActiveExportSettings &settings, std::function<void()> onExported)
                : ILongRunningTask{"Finalizing and Exporting Mix", true},
                  m_mixInfo{mixInfo},
                  m_exporter{exporter},
                  m_settings{settings},
                  m_onExported{std::move(onExported)}
            {
            }

            ~FinalizeAndExportTask() override
            {
            }

            void run(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel) override
            {
                // Step 1: Finalize the mix (prune working set, update status)
                progressCb(-1, "Finalizing mix...");
                if (shouldCancel)
                {
                    completionCb(false, "Cancelled before finalization.");
                    return;
                }

                if (!theTrackLibrary.getMixManager().finalizeMix(m_mixInfo.mixId))
                {
                    completionCb(false, "Failed to finalize the mix in the database.");
                    return;
                }

                // Step 2: Export the audio (using existing logic)
                progressCb(-1, "Exporting audio...");
                if (shouldCancel)
                {
                    completionCb(false, "Cancelled before export.");
                    return;
                }
                const auto exportResult = m_exporter.exportMixToFile(m_mixInfo.mixId,
                        m_settings,
                        [&](float progress, const std::string &message)
                        {
                            progressCb(static_cast<int>(progress * 100.0f), message);
                            return !shouldCancel.load();
                        });

                if (exportResult.success)
                {
                    // exportMixToFile records the mix as exported, for an audio file; the editor and the tree follow
                    // it whether or not this task's window is still open to report the completion. Asked, not assumed:
                    // a playlist export records nothing, and the record can fail.
                    if (m_onExported && theTrackLibrary.getMixManager().isExported(m_mixInfo.mixId))
                    {
                        m_onExported();
                    }

                    // Step 3: Post-export cleanup if configured
                    if (config::theSettings.mixEditingSettings.clearWorkingSetAfterExport.get())
                    {
                        progressCb(-1, "Cleaning up working set...");

                        // Get the mix info again to check source_ws_id
                        if (m_mixInfo.source_ws_id > 0)
                        {
                            // Get all tracks in this mix
                            const auto mixTracks = theTrackLibrary.getMixManager().getMixTracks(m_mixInfo.mixId);

                            // Remove each track from the working set
                            for (const auto &mixTrack : mixTracks)
                            {
                                if (!theTrackLibrary.getWorkingSetManager().removeTrackFromWorkingSet(m_mixInfo.source_ws_id, mixTrack.trackId))
                                {
                                    spdlog::warn("Failed to remove track {} from working set {} after export", mixTrack.trackId, m_mixInfo.source_ws_id);
                                }
                            }

                            spdlog::info("Removed {} tracks from working set {} after export", mixTracks.size(), m_mixInfo.source_ws_id);

                            // Set the mix's working_set_id to NULL
                            if (!theTrackLibrary.getMixManager().clearMixWorkingSetId(m_mixInfo.mixId))
                            {
                                spdlog::warn("Failed to clear working_set_id for mix {} after export", m_mixInfo.mixId);
                            }
                            else
                            {
                                spdlog::info("Cleared working_set_id for mix {} after export", m_mixInfo.mixId);
                            }
                        }
                    }

                    const auto filename = pathToString(m_settings.outputPath.filename());

                    // Build completion message with warning info if applicable
                    std::string successMsg;
                    if (exportResult.warningCount > 0)
                    {
                        successMsg = std::format("Mix '{}' exported to:\n{}\n\nWarning: {} track(s) had read errors during export. Some audio may be missing or silent. Check the log for details.",
                            m_mixInfo.name, filename, exportResult.warningCount);
                    }
                    else
                    {
                        successMsg = std::format("Mix '{}' successfully exported to:\n{}", m_mixInfo.name, filename);
                    }

                    // Appended rather than replacing the message above, and kept separate from
                    // warningCount: that counts tracks that failed to read while rendering, which means
                    // part of the audio is silent. This means the audio is fine but nothing was written
                    // down about how it was made. Both can be true at once and they need different fixes.
                    if (!exportResult.recoveryWarning.empty())
                    {
                        successMsg += std::format("\n\n{}", exportResult.recoveryWarning);
                    }

                    completionCb(true, successMsg);
                }
                else if (shouldCancel)
                {
                    // Asked for rather than gone wrong, and the render now actually stops when asked -
                    // so it arrives here as a failure and would otherwise be reported as one. The
                    // partial file is already discarded and whatever was at the target is untouched.
                    completionCb(false, "Cancelled during export.");
                }
                else
                {
                    // Use detailed failure message if available, otherwise generic message
                    std::string failureMsg = exportResult.message.empty()
                        ? "Unable to export mix to file: " + pathToString(m_settings.outputPath)
                        : "Export failed: " + exportResult.message;
                    completionCb(false, failureMsg);
                }
            }

        private:
            MixInfo m_mixInfo;
            const audio::IMixExporter &m_exporter;
            const audio::ActiveExportSettings m_settings;
            const std::function<void()> m_onExported;
        };

        void MainComponent::onExportMixSettingsReceived(const MixInfo &mixInfo, const audio::ActiveExportSettings &settings)
        {
            // Stop any ongoing playback before starting export
            stopMixPlayback();

            spdlog::info("Finalizing and exporting mix ID: {} (Name: '{}') to: {}", mixInfo.mixId, mixInfo.name, pathToString(settings.outputPath));

            auto *task = new FinalizeAndExportTask{mixInfo, m_audioLibrary.getMixExporter(), settings, makeExportedNotifier()};
            TaskDialog::launch("Finalize & Export", task, TaskDialog::AutoCloseMode::NoAutoClose, 500, this,
                [this](bool /*success*/)
                {
                    // Refresh navigation tree after export completes
                    m_navigationTree.onMixExportStatusChanged();
                });
            task->release(REFCOUNT_DEBUG_ARGS);
            // Note: tags will be deleted by FinalizeAndExportTask destructor
        }

        std::function<void()> MainComponent::makeExportedNotifier()
        {
            // The SafePointer is made here, on the message thread; the worker only copies it and posts.
            return [safeThis = juce::Component::SafePointer<MainComponent>{this}]
            {
                juce::MessageManager::callAsync(
                    [safeThis]
                    {
                        if (safeThis != nullptr)
                        {
                            safeThis->m_navigationTree.onMixExportStatusChanged();
                            // The open mix, if it is the one exported, is read-only now (#222, #223).
                            safeThis->m_mixEditorComponent.forceRefresh();
                        }
                    });
            };
        }

        void MainComponent::onEditWorkingSetMetadata(INavigationNode *node)
        {
            if (auto *wsNode = dynamic_cast<WorkingSetNode *>(node))
            {
                const auto wsInfo = wsNode->getWorkingSetInfo();

                // Released by this handle going out of scope with the callback, not by a line inside
                // it. See onExportMix for the whole reason; in short, the title-bar button
                // (DefaultDialogWindow::closeButtonPressed) and window-level Escape
                // (DialogWindow::escapeKeyPressed) are two separate paths that both end at
                // setVisible(false) and nothing else, so the callback below never runs on either.
                node->retain(REFCOUNT_DEBUG_ARGS);
                const std::shared_ptr<INavigationNode> nodeRef{node,
                    [](INavigationNode *released)
                    {
                        released->release(REFCOUNT_DEBUG_ARGS);
                    }};

                auto *dialog = new EditWorkingSetMetaDataDialog{wsInfo,
                    [this, nodeRef](bool nameChanged, std::string_view newName)
                    {
                        if (nameChanged)
                        {
                            m_navigationTree.onNodeRenamed(nodeRef.get(), newName);
                        }
                    }};

                juce::DialogWindow::LaunchOptions launchOptions;
                launchOptions.content.setOwned(dialog);
                launchOptions.dialogTitle = "Working Set Details";
                launchOptions.componentToCentreAround = this;
                launchOptions.escapeKeyTriggersCloseButton = true;
                launchOptions.resizable = false;
                launchOptions.launchAsync();
            }
            else
            {
                // Handle other node types here if needed in the future
                m_statusPanel.getStatusBar().postMessage("Details not available for this item.", true);
            }
        }

        void MainComponent::onEditMixMetadata(INavigationNode *node)
        {
            if (auto *mixNode = dynamic_cast<MixNode *>(node))
            {
                auto mixInfo = mixNode->getMixInfo();

                // Verify the cached metadata against the database and refresh if needed
                auto& mixManager = database::theTrackLibrary.getMixManager();
                const int actualTrackCount = mixManager.getTrackCountForMix(mixInfo.mixId);

                if (actualTrackCount != mixInfo.numberOfTracks)
                {
                    spdlog::warn("[MainComponent] Metadata mismatch detected for mix {}: cached={} tracks, actual={} tracks. Refreshing metadata...",
                                mixInfo.mixId, mixInfo.numberOfTracks, actualTrackCount);

                    // Force reload the mix to recalculate the correct duration
                    // This ensures the MixProjectLoader has the correct data
                    mixNode->refreshCache(true); // true = flush cache and reload

                    // The reload replaced the loader's track vector, and the timeline holds pointers
                    // into it. Without this the editor goes on painting and dragging TrackViews that
                    // point at freed memory.
                    m_mixEditorComponent.onNodeCacheReloaded(mixNode);

                    // Get the refreshed metadata (which now has the correct track count and duration)
                    mixInfo = mixNode->getMixInfo();

                    spdlog::info("[MainComponent] Metadata refreshed: {} tracks, {} duration",
                                mixInfo.numberOfTracks, mixInfo.totalDuration.count());
                }

                // Same shape as onEditWorkingSetMetadata above, and for the same reason.
                node->retain(REFCOUNT_DEBUG_ARGS);
                const std::shared_ptr<INavigationNode> nodeRef{node,
                    [](INavigationNode *released)
                    {
                        released->release(REFCOUNT_DEBUG_ARGS);
                    }};

                auto *dialog = new EditMixMetaDataDialog{mixInfo,
                    [this, nodeRef](bool nameChanged, std::string_view newName)
                    {
                        if (nameChanged)
                        {
                            m_navigationTree.onNodeRenamed(nodeRef.get(), newName);
                        }
                    }};

                juce::DialogWindow::LaunchOptions launchOptions;
                launchOptions.content.setOwned(dialog);
                launchOptions.dialogTitle = "Mix Details";
                launchOptions.componentToCentreAround = this;
                launchOptions.escapeKeyTriggersCloseButton = true;
                launchOptions.resizable = false;
                launchOptions.launchAsync();
            }
            else
            {
                // Handle other node types here if needed in the future
                m_statusPanel.getStatusBar().postMessage("Details not available for this item.", true);
            }
        }
        
        void MainComponent::onUnlockMixForEditing(INavigationNode *node)
        {
            if (auto *mixNode = dynamic_cast<MixNode *>(node))
            {
                const auto mixInfo = mixNode->getMixInfo();

                // Show dialog with three options
                const auto options = juce::MessageBoxOptions()
                                         .withIconType(juce::MessageBoxIconType::QuestionIcon)
                                         .withTitle("Edit Exported Mix")
                                         .withMessage("This mix has been exported. How would you like to edit it?")
                                         .withButton("Move Back to Mixes", 1)
                                         .withButton("Clone as New Mix", 2)
                                         .withButton(juce::MessageBoxButtonOptions{"Cancel", 0}.withRole(juce::MessageBoxButtonRole::cancel));

                juce::AlertWindow::showAsync(options, [mixNode, mixInfo, this](int result)
                {
                    if (result == 1) // Move Back to Mixes
                    {
                        const auto& mixManager = database::theTrackLibrary.getMixManager();
                        if (mixManager.moveBackToMixes(mixInfo.mixId))
                        {
                            spdlog::info("Unlocked mix {} for editing", mixInfo.mixId);
                            m_statusPanel.getStatusBar().postMessage("Mix moved back to Mixes for editing", false);

                            // Refresh the MixNode to update its cached MixInfo
                            mixNode->refreshMixInfo();

                            // Refresh navigation tree to show the change immediately
                            m_navigationTree.onMixExportStatusChanged();

                            // If the mix is currently loaded in the editor, reload it to update read-only state
                            if (m_mixEditorComponent.getCurrentMixNode() &&
                                m_mixEditorComponent.getCurrentMixNode()->getMixInfo().mixId == mixInfo.mixId)
                            {
                                m_mixEditorComponent.forceRefresh();
                            }
                        }
                        else
                        {
                            spdlog::error("Failed to unlock mix {} for editing", mixInfo.mixId);
                            m_statusPanel.getStatusBar().postMessage("Failed to unlock mix", true);
                        }
                    }
                    else if (result == 2) // Clone as New Mix
                    {
                        this->handleCloneMix(mixInfo);
                    }
                });
            }
        }

        juce::String MainComponent::generateCloneName(const std::string& originalName)
        {
            // Generate a clone name similar to CreateMixDialogComponent style
            auto now = std::time(nullptr);
#ifdef _MSC_VER // Use localtime_s on Windows
            std::tm tm_s;
            localtime_s(&tm_s, &now);
            auto tm = tm_s;
#else // Use localtime on other platforms
            auto tm = *std::localtime(&now);
#endif

            std::ostringstream oss;
            oss << originalName << " (Copy " << std::put_time(&tm, "%Y-%m-%d %H-%M-%S") << ")";
            return juce::String(oss.str());
        }

        void MainComponent::handleCloneMix(const database::MixInfo& mixInfo)
        {
            // Get all tracks from the original mix
            const auto& mixManager = database::theTrackLibrary.getMixManager();
            const auto mixTracks = mixManager.getMixTracks(mixInfo.mixId);

            if (mixTracks.empty())
            {
                m_statusPanel.getStatusBar().postMessage("Cannot clone empty mix", true);
                return;
            }

            // Show dialog to let user customize the clone name
            auto defaultCloneName = generateCloneName(mixInfo.name);

            // Create the alert window for clone name input
            auto* alertWindow = new juce::AlertWindow("Clone Mix",
                                                      "Enter name for the cloned mix:",
                                                      juce::AlertWindow::NoIcon);
            alertWindow->addTextEditor("cloneName", defaultCloneName, "Mix Name:");
            alertWindow->addButton("Create Clone", 1, juce::KeyPress(juce::KeyPress::returnKey));
            alertWindow->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
            focusTextEditorOnOpen(*alertWindow, "cloneName");

            // Select all text in the editor for easy replacement
            if (auto* editor = alertWindow->getTextEditor("cloneName"))
            {
                editor->selectAll();
            }

            alertWindow->enterModalState(true,
                juce::ModalCallbackFunction::create(
                    [this, mixInfo, mixTracks, alertWindow](int result)
                    {
                        std::unique_ptr<juce::AlertWindow> windowDeleter{alertWindow}; // Auto-delete on scope exit //-V824

                        if (result == 1) // Create Clone was clicked
                        {
                            const auto cloneName = alertWindow->getTextEditorContents("cloneName").trim();

                            if (cloneName.isEmpty())
                            {
                                m_statusPanel.getStatusBar().postMessage("Clone name cannot be empty", true);
                            }
                            else
                            {
                                // Create new MixInfo for the clone
                                database::MixInfo cloneMixInfo;
                                assert(cloneMixInfo.mixId == 0); // New mix (use 0, not -1)
                                cloneMixInfo.name = cloneName.toStdString();
                                cloneMixInfo.status = "New"; // Clone starts as editable
                                assert(cloneMixInfo.source_ws_id == 0); // No source working set
                                cloneMixInfo.exportFolder = {}; // Not exported
                                cloneMixInfo.totalDuration = mixInfo.totalDuration; // Copy duration from original
                                cloneMixInfo.numberOfTracks = mixInfo.numberOfTracks; // Copy track count

                                // Create a mutable copy of the tracks with cleared IDs
                                std::vector<database::MixTrack> cloneTracks;
                                cloneTracks.reserve(mixTracks.size());

                                for (const auto& originalTrack : mixTracks)
                                {
                                    database::MixTrack clonedTrack;
                                    assert(clonedTrack.mixId == 0); // Will be set by createOrUpdateMix (use 0, not -1)
                                    clonedTrack.trackId = originalTrack.trackId; // Keep the actual track reference
                                    clonedTrack.orderInMix = originalTrack.orderInMix;
                                    clonedTrack.cueStart = originalTrack.cueStart;
                                    clonedTrack.cueEnd = originalTrack.cueEnd;
                                    clonedTrack.attachFrom = originalTrack.attachFrom;
                                    clonedTrack.attachTo = originalTrack.attachTo;
                                    clonedTrack.envelopePoints = originalTrack.envelopePoints;
                                    clonedTrack.gainAdjustment = originalTrack.gainAdjustment;
                                    cloneTracks.push_back(clonedTrack);
                                }

                                const auto& mixManager = database::theTrackLibrary.getMixManager();
                                if (mixManager.createOrUpdateMix(cloneMixInfo, cloneTracks))
                                {
                                    spdlog::info("Successfully cloned mix {} as new mix '{}' (ID: {})",
                                                 mixInfo.mixId, cloneMixInfo.name, cloneMixInfo.mixId);
                                    m_statusPanel.getStatusBar().postMessage("Mix cloned successfully", false);

                                    // Refresh navigation tree to show the new mix
                                    m_navigationTree.onMixCreated(cloneMixInfo.mixId);
                                }
                                else
                                {
                                    spdlog::error("Failed to clone mix {} with name '{}'",
                                                 mixInfo.mixId, cloneMixInfo.name);
                                    m_statusPanel.getStatusBar().postMessage("Failed to clone mix", true);
                                }
                            }
                        }
                    }),
                true);
        }

        bool MainComponent::navigateToFolder(FolderId folderId)
        {
            auto rootNode{m_navigationTree.getRootNode()};
            auto foldersRootNode = rootNode->getFoldersRootNode();
            rootNode->release(REFCOUNT_DEBUG_ARGS); // Release the root node reference, we don't own it
            if (!foldersRootNode)
            {
                spdlog::error("No folders found in navigation tree root node.");
                return false;
            }
            const EnsureNodeIsReleased enirFolderNodesRoot{foldersRootNode};

            auto &folderDb{theTrackLibrary.getFolderDatabase()};
            const auto parents{folderDb.getParentSet(folderId)};

            const auto underlyingFolder{folderDb.getFolderById(folderId)};
            if (!underlyingFolder)
            {
                spdlog::error("Folder ID {} not found in database.", folderId);
                m_statusPanel.getStatusBar().postMessage("Folder not found in database.", true);
                return false;
            }

            spdlog::info("Navigating to folder ID {}: {}", folderId, underlyingFolder.value().path);

            // Build the path from root to target folder
            std::vector<INavigationNode *> pathToTarget;
            // Don't add foldersRootNode to pathToTarget since we don't own it
            // It's owned by the navigation tree

            auto currentParent = foldersRootNode;
            bool foundTarget = false;

            // Build the complete path
            while (currentParent && currentParent->canExpand())
            {
                std::vector<INavigationNode *> children;
                if (!currentParent->expand(children))
                {
                    spdlog::error("Failed to expand node: {}", currentParent->getName());
                    break;
                }

                INavigationNode *nextInPath = nullptr;
                for (auto childNode : children)
                {
                    const auto childFolderId{childNode->getUniqueId()};
                    if (childFolderId == folderId)
                    {
                        // Found the target folder!
                        pathToTarget.push_back(childNode);
                        // Note: childNode already has refcount 1 from expand(), so we keep it
                        foundTarget = true;
                        spdlog::info("Found target folder: {} (ID: {})", childNode->getName(), childFolderId);
                    }
                    else if (parents.contains(childFolderId))
                    {
                        // This is on the path to our target
                        if (!nextInPath) // Only keep the first matching parent
                        {
                            nextInPath = childNode;
                            // Note: childNode already has refcount 1 from expand(), so we keep it
                            spdlog::info("node {} ({}) is a valid parent", childNode->getName(), childFolderId);
                        }
                        else
                        {
                            // Release any additional matching parents (shouldn't happen but be safe)
                            childNode->release(REFCOUNT_DEBUG_ARGS);
                        }
                    }
                    else
                    {
                        // Not needed, release it
                        childNode->release(REFCOUNT_DEBUG_ARGS);
                    }
                }

                if (foundTarget)
                {
                    // We found the target, but need to release any remaining children we haven't processed yet
                    // Actually, the for loop above processes all children, so we're good
                    break;
                }

                if (nextInPath)
                {
                    pathToTarget.push_back(nextInPath);
                    currentParent = nextInPath;
                }
                else
                {
                    spdlog::warn("Could not find next node in path to target folder");
                    break;
                }
            }

            // Now expand the UI tree along the path
            if (foundTarget && !pathToTarget.empty())
            {
                // pathToTarget now contains only the actual folder nodes (no foldersRootNode)
                // so we can use it directly

                // Use the new method to expand and navigate
                if (m_navigationPanel.expandPathAndSelectTarget(pathToTarget))
                {
                    m_statusPanel.getStatusBar().postMessage("Navigated to folder", false);
                }
                else
                {
                    m_statusPanel.getStatusBar().postMessage("Failed to navigate to folder", true);
                    spdlog::error("Failed to navigate to folder in tree");
                }
            }

            // Clean up - release all retained nodes
            for (auto node : pathToTarget)
            {
                node->release(REFCOUNT_DEBUG_ARGS);
            }

            return foundTarget;
        }

        void MainComponent::onShowInFolder(RowIndex_t rowIndex)
        {
            spdlog::info("onShowInFolder called for row {}", rowIndex);

            // Check if we're viewing albums
            if (const auto *albumsNode = dynamic_cast<database::AlbumsNode *>(m_currentNode))
            {
                // Get the folder ID for the selected album
                const auto folderId = albumsNode->getFolderIdForRow(rowIndex);
                spdlog::info("Album folder ID: {}", folderId);

                if (folderId < 0)
                {
                    m_statusPanel.getStatusBar().postMessage("Cannot navigate to folder", true);
                    return;
                }
                navigateToFolder(folderId);
            }
            else
            {
                m_statusPanel.getStatusBar().postMessage("Show in folder is only available for albums", true);
            }
        }

        void MainComponent::onCopyToClipboard(RowIndex_t rowIndex)
        {
            if (!m_currentNode)
            {
                return;
            }

            auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            if (selectedRows.empty())
            {
                selectedRows = {rowIndex};
            }

            // Folder-backed rows (albums): copy the underlying filesystem folder path(s).
            if (const auto *albumsNode = dynamic_cast<const database::AlbumsNode *>(m_currentNode))
            {
                juce::StringArray paths;
                for (const auto row : selectedRows)
                {
                    const auto folderId = albumsNode->getFolderIdForRow(row);
                    if (folderId < 0)
                        continue;
                    if (const auto folder = theTrackLibrary.getFolderDatabase().getFolderById(folderId))
                    {
                        const auto &path = folder->actualPath.empty() ? folder->path : folder->actualPath;
                        if (!path.empty())
                            paths.add(juce::String(path));
                    }
                }
                if (paths.isEmpty())
                {
                    m_statusPanel.getStatusBar().postMessage("No folder path available to copy.", true);
                    return;
                }
                copyTextToClipboard(paths.joinIntoString("\n"));
                m_statusPanel.getStatusBar().postMessage(std::format("Copied {} folder path(s) to clipboard.", paths.size()), false);
                return;
            }

            // Track rows: copy a tab-separated table of exactly the columns currently shown
            // (pastes cleanly into a text editor or spreadsheet). Show/hide the Path column to
            // control whether the full path is included.
            const auto table = m_dataViewComponent.getRowsAsTable(selectedRows);
            if (table.isEmpty())
            {
                m_statusPanel.getStatusBar().postMessage("Nothing to copy.", true);
                return;
            }
            copyTextToClipboard(table);
            m_statusPanel.getStatusBar().postMessage(std::format("Copied {} row(s) to clipboard.", selectedRows.size()), false);
        }

        bool MainComponent::showTrackInLibrary(TrackId trackId)
        {
            if (trackId < 0)
            {
                return false;
            }

            auto rootNode{m_navigationTree.getRootNode()};
            if (!rootNode)
            {
                m_statusPanel.getStatusBar().postMessage("Library navigation is unavailable.", true);
                return false;
            }

            auto* libraryNode = rootNode->get(getLibraryRootNodeName());
            rootNode->release(REFCOUNT_DEBUG_ARGS);

            if (!libraryNode)
            {
                m_statusPanel.getStatusBar().postMessage("Library node not found.", true);
                return false;
            }

            navigateToNode(libraryNode);

            if (m_dataViewComponent.selectTrackById(trackId))
            {
                m_statusPanel.getStatusBar().postMessage("Track selected in library.", false);
                return true;
            }

            if (!m_dynamicToolbar.getFilterText().isEmpty())
            {
                m_dynamicToolbar.setFilterText({}, juce::sendNotification);
                if (m_dataViewComponent.selectTrackById(trackId))
                {
                    m_statusPanel.getStatusBar().postMessage("Track selected in library.", false);
                    return true;
                }
            }

            m_statusPanel.getStatusBar().postMessage("Track could not be located in the current library view.", true);
            return false;
        }

        void MainComponent::showTrackDetailsDialog(TrackId trackId)
        {
            const auto trackInfo = theTrackLibrary.getTrackById(trackId);
            if (!trackInfo.has_value())
            {
                m_statusPanel.getStatusBar().postMessage("Track details are unavailable.", true);
                return;
            }
            launchTrackDetailsDialog({*trackInfo});
        }

        void MainComponent::launchTrackDetailsDialog(std::vector<database::TrackInfo> tracks)
        {
            if (tracks.empty())
            {
                m_statusPanel.getStatusBar().postMessage("Track details are unavailable.", true);
                return;
            }

            // Cap how many tracks the (paged) dialog will show; bulk data is what
            // Copy to Clipboard is for. The cap is configurable.
            const auto totalSelected = tracks.size();
            const int maxPages = std::max(1, config::theSettings.uiSettings.maxTrackDetailsPages.get());
            if (totalSelected > static_cast<size_t>(maxPages))
                tracks.resize(static_cast<size_t>(maxPages));

            std::vector<juce::String> pages;
            pages.reserve(tracks.size());
            for (const auto &t : tracks)
                pages.push_back(formatTrackDetails(t));

            auto *dialog = new TrackDetailsDialog{std::move(pages)};
            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(dialog);
            launchOptions.dialogTitle = "Track Details";
            launchOptions.componentToCentreAround = this;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = true;
            launchOptions.launchAsync();

            if (totalSelected > static_cast<size_t>(maxPages))
            {
                m_statusPanel.getStatusBar().postMessage(
                    std::format("Showing details for the first {} of {} selected tracks.", maxPages, totalSelected), false);
            }
        }

        void MainComponent::onDataActionDelete(INavigationNode *node)
        {
            assert(node != nullptr && "Selected node should not be null in onDataActionDelete()");

            const auto name{node->getName()};
            const auto message{std::format("Are you sure you want to delete the {} {}?", node->m_refTypeNameForSingleObject, name)};
            const auto caption{std::format("Delete {}", node->m_refTypeNameForSingleObject)};

            node->retain(REFCOUNT_DEBUG_ARGS); // Retain the node to ensure it stays valid during deletion
            juce::AlertWindow::showAsync(okCancelOptions(juce::MessageBoxIconType::WarningIcon, "Question", message, caption),
                juce::ModalCallbackFunction::create( // Callback
                    [this, node](int result)         // Capture necessary data
                    {
                        onDataActionDeleteConfirmed(node, result);
                        node->release(REFCOUNT_DEBUG_ARGS); // Release the node after deletion
                    }));
        }

        void MainComponent::onDataActionDeleteConfirmed(INavigationNode *node, int result)
        {
            if (result == 1)
            {
                const std::string typeName{node->m_refTypeNameForSingleObject};
                const std::string nodeName{node->getName()};
                if (m_navigationTree.deleteObject(node))
                {
                    m_statusPanel.getStatusBar().postMessage(std::format("{} {} successfully removed.", typeName, nodeName));
                    updateTrackCountStatus();
                }
                else
                {
                    juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                        "Deletion Failed",
                        std::format("Could not remove the {} {} from the database.", node->m_refTypeNameForSingleObject, node->getName()));
                }
            }
            else // User clicked "Cancel" (result == 0) or closed the dialog
            {
                m_statusPanel.getStatusBar().postMessage(std::format("{} deletion cancelled.", node->m_refTypeNameForSingleObject), false);
            }
        }

        void MainComponent::createMix()
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No data node selected.", true);
                return;
            }
            if (m_currentMainView == MainViewType::MixEditor)
            {
                m_statusPanel.getStatusBar().postMessage("Cannot create mix in Mix Editor view.", true);
                return;
            }

            // Capture the source working set ID from the current node (only if it's a WorkingSet)
            const WorkingSetId source_ws_id = m_currentNode->getWorkingSetId();

            // Get selected rows to check what's selected
            const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
            std::vector<TrackInfo> selectedTracks;

            if (!selectedRows.empty())
            {
                // Use the new Node-Centric method to get full track information
                const auto trackResult = m_currentNode->getTrackInfosForOperation(selectedRows);

                if (trackResult.trackInfos.empty())
                {
                    // Only non-track items selected or no valid tracks
                    if (trackResult.nonApplicableCount > 0)
                    {
                        m_statusPanel.getStatusBar().postMessage("The selected items are not tracks and cannot be added to a mix.", true);
                    }
                    else
                    {
                        m_statusPanel.getStatusBar().postMessage("No valid tracks selected.", true);
                    }
                    return;
                }

                // Use the validated track information
                selectedTracks = trackResult.trackInfos;

                // Show a note if some selections were skipped
                if (trackResult.nonApplicableCount > 0)
                {
                    m_statusPanel.getStatusBar().postMessage(
                        std::format("Creating mix from {} tracks ({} non-track items skipped)", selectedTracks.size(), trackResult.nonApplicableCount), false);
                }
            }

            // If we have 0 or 1 track selected, use all tracks from the node
            if (selectedTracks.size() <= 1)
            {
                selectedTracks = getAllTracks(m_currentNode);
            }

            if (selectedTracks.empty())
            {
                m_statusPanel.getStatusBar().postMessage("Not enough tracks selected to create a mix.", true);
                return;
            }
            auto *dialog = new ui::CreateMixDialogComponent{selectedTracks,
                source_ws_id,
                [this](bool success, const MixInfo &mixInfo)
                {
                    onMixCreatedCallback(success, mixInfo);
                }};

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = false;
            launchOptions.componentToCentreAround = this;

            SingletonComponentDialog::showComponent("CreateMix", "Create Auto-Mix", dialog, launchOptions,
                true); // modal-style
        }

        void MainComponent::onMixCreatedCallback(bool success, const MixInfo &mixInfo)
        {
            if (success)
            {
                m_statusPanel.getStatusBar().postMessage("Mix '" + mixInfo.name + "' created or updated successfully.", false);

                // Check if this mix was already selected BEFORE we call onMixCreated
                bool wasAlreadySelected = false;
                if (m_currentNode)
                {
                    if (auto *mixNode = dynamic_cast<MixNode *>(m_currentNode))
                    {
                        wasAlreadySelected = (mixNode->getUniqueId() == mixInfo.mixId);
                        spdlog::info("onMixCreatedCallback: current node is mix {}, target mix is {}, wasAlreadySelected={}",
                            mixNode->getUniqueId(), mixInfo.mixId, wasAlreadySelected);
                    }
                }

                // This will select the node if it's new, or just refresh the tree if it exists
                m_navigationTree.onMixCreated(mixInfo.mixId);

                // Only force a refresh if the mix was ALREADY selected (meaning it's an update, not a new creation)
                // If it wasn't selected before, onMixCreated->selectNode will handle loading it
                if (wasAlreadySelected)
                {
                    spdlog::info("Mix was already selected, forcing refresh...");
                    if (auto *mixNode = dynamic_cast<MixNode *>(m_currentNode))
                    {
                        spdlog::info("Currently selected mix (ID: {}) was updated, forcing view refresh.", mixInfo.mixId);

                        // Invalidate the node's internal cache to pick up the new tracks
                        mixNode->refreshCache(true);

                        if (m_currentMainView == MainViewType::MixEditor)
                        {
                            spdlog::info("Reloading mix editor...");
                            m_mixEditorComponent.loadMix(mixNode);
                        }
                        else // DataView showing the mix's tracks
                        {
                            spdlog::info("Refreshing data view...");
                            m_dataViewComponent.refreshView();
                        }
                    }
                }
                else
                {
                    spdlog::info("Mix was NOT already selected, onMixCreated will handle selection");
                }
            }
            else
            {
                m_statusPanel.getStatusBar().postMessage("Failed to create mix: " + mixInfo.name, true);
            }
        }

        void MainComponent::requestPlayOrPlaySelection()
        {
            // Always try to play the currently selected track
            if (m_currentMainView == MainViewType::DataView && m_dataViewComponent.getNumSelectedRows() > 0)
            {
                // Get the first selected row and play it
                auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
                if (!selectedRows.empty())
                {
                    playDataRow(selectedRows[0]); // This loads and plays the new track
                    return;
                }
            }
            if (m_currentMainView == MainViewType::MixEditor)
            {
                // In Mix Editor, play from current playhead position
                auto *timeline = &m_mixEditorComponent.getTimeline(); // You'll need to add this getter
                timeline->playFromPosition(timeline->getCurrentTimePosition());
                return;
            }

            // Fallback: if nothing selected, resume current playback if paused
            if (m_playbackController.getState() == PlaybackController::PlayerState::TrackPaused ||
                m_playbackController.getState() == PlaybackController::PlayerState::MixPaused)
            {
                checkAndUpdateAudioDevice();
                m_playbackController.play();
                return;
            }

            // No selection and nothing to resume
            m_statusPanel.getStatusBar().postMessage("No track selected to play.", true);
        }
    } // namespace ui
} // namespace jucyaudio
