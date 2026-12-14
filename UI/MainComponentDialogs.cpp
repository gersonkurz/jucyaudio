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
        /// Format duration as DDD:HH:MM:SS
        std::string formatDuration(int64_t totalMs)
        {
            const int64_t totalSecs = totalMs / 1000;
            const int days = static_cast<int>(totalSecs / 86400);
            const int hours = static_cast<int>((totalSecs % 86400) / 3600);
            const int mins = static_cast<int>((totalSecs % 3600) / 60);
            const int secs = static_cast<int>(totalSecs % 60);

            return std::format("{}:{:02}:{:02}:{:02}", days, hours, mins, secs);
        }

        /// Format file size in GB with one decimal place
        std::string formatSize(uint64_t bytes)
        {
            const double gb = bytes / 1073741824.0;
            return std::format("{:.1f} GB", gb);
        }

        /// Format aggregate stats as "N Tracks, X GB, D:HH:MM:SS"
        std::string formatAggregateStats(const database::AggregateStats& stats)
        {
            return std::format("{:L} Tracks, {}, {}",
                stats.totalTracks,
                formatSize(stats.totalBytes),
                formatDuration(stats.totalDurationMs));
        }

        /// Format album aggregate stats as "N Albums, T Tracks, D:HH:MM:SS"
        std::string formatAlbumAggregateStats(const database::AlbumAggregateStats& stats)
        {
            return std::format("{:L} Albums, {:L} Tracks, {}",
                stats.totalAlbums,
                stats.totalTracks,
                formatDuration(stats.totalDurationMs));
        }

        /// @brief What the status bar says about the mix being edited.
        ///
        /// The mix, and nothing else. This used to add the source working set's size to the mix's
        /// track count and present the sum as a total to work through - "112/20455 tracks mixed,
        /// 20343 remaining". A working set is a library of candidates, not a queue: those 20343
        /// tracks were never going into this mix, so the total and the remainder were both numbers
        /// that had never meant anything.
        std::string formatMixProgressStatus(const database::MixInfo& mixInfo)
        {
            return std::format("{:L} tracks in mix, {} total mix length",
                mixInfo.numberOfTracks,
                durationToString(mixInfo.totalDuration));
        }
    } // namespace

    namespace ui
    {
        bool MainComponent::onShowScanDialog()
        {
            auto *scanDialog = new LibraryRootsComponent{};

            scanDialog->onScanCompleted = [this]()
            {
                spdlog::info("MainComponent: Scan completed. Refreshing views.");

                m_navigationPanel.refreshAfterLibraryChange();

                // Also refresh the data view of the currently selected node. The panel refresh above flushes
                // the root's immediate children, which covers the Library node but not a nested working set
                // or virtual folder the user happens to be sitting in - and a scan is exactly when
                // is_missing changes underneath them.
                if (m_currentMainView == MainViewType::DataView)
                {
                    m_dataViewComponent.refreshView(true);
                }
            };

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(scanDialog);
            launchOptions.dialogTitle = "Scan Folders";
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = true;
            scanDialog->onDialogClosed = [this]()
            {
                spdlog::info("MainComponent: ScanDialogComponent closed");
                m_navigationPanel.refreshAfterLibraryChange();
                // If we are in DataView, we refresh it. Flushing for the same reason as on scan
                // completion: a scan may have run while the dialog was open.
                if (m_currentMainView == MainViewType::DataView)
                {
                    m_dataViewComponent.refreshView(true);
                }

                m_statusPanel.getStatusBar().postMessage("Scan dialog closed.", false);
            };

            launchOptions.launchAsync();
            m_statusPanel.getStatusBar().postMessage("Folder management dialog opened.", false);
            return true;
        }

        bool MainComponent::onShowAboutDialog()
        {
            auto *dialog = new AboutDialog{};

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(dialog);
            launchOptions.dialogTitle = "About JucyAudio";
            launchOptions.componentToCentreAround = this;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = true;
            launchOptions.launchAsync();

            return true;
        }

        bool MainComponent::onShowConfigureColumnsDialog()
        {
            using namespace config;

            if (m_currentMainView == MainViewType::MixEditor)
            {
                m_statusPanel.getStatusBar().postMessage("Column configuration not available in Mix Editor view.", true);
                return false;
            }
            TypedValueVector<DataViewColumnSection> *pConfigSection = nullptr;
            const auto currentNode = m_dataViewComponent.getCurrentNode();
            if (!currentNode)
            {
                m_statusPanel.getStatusBar().postMessage("No node selected at all.", true);
                return false;
            }
            const auto currentNodeName = currentNode->getName();
            if (currentNodeName.starts_with(getWorkingSetsRootNodeName()))
            {
                pConfigSection = &config::theSettings.uiSettings.workingSetsViewColumns;
            }
            else if (currentNodeName.starts_with(getFoldersRootNodeName()))
            {
                pConfigSection = &config::theSettings.uiSettings.foldersViewColumns;
            }
            else if (currentNodeName.starts_with(getMixesRootNodeName()))
            {
                pConfigSection = &config::theSettings.uiSettings.mixesViewColumns;
            }
            else if (currentNodeName.starts_with(getLibraryRootNodeName()))
            {
                pConfigSection = &config::theSettings.uiSettings.libraryViewColumns;
            }
            else
            {
                m_statusPanel.getStatusBar().postMessage("No valid node selected for column configuration.", true);
                return false;
            }

            const auto &availableCols = currentNode->getColumns();

            auto *columnDialog = new ColumnConfigurationDialogComponent{currentNodeName,
                availableCols,
                *pConfigSection,
                [this](bool changesMade)
                {
                    if (changesMade)
                    {
                        spdlog::info("Column configuration changed. Refreshing DataView.");
                        config::TomlBackend backend{g_strConfigFilename};
                        theSettings.save(backend); // Save changes to config
                        if (auto *liveNode = m_dataViewComponent.getCurrentNode())
                        {
                            m_dataViewComponent.setCurrentNode(liveNode, true); // Refresh the current node
                        }
                    }
                }};
            // Launch columnDialog modally
            juce::DialogWindow::LaunchOptions lo;
            lo.content.setOwned(columnDialog);
            lo.dialogTitle = "Configure Columns";
            lo.componentToCentreAround = this;
            lo.escapeKeyTriggersCloseButton = true;
            lo.resizable = true; // Maybe allow resize for this one
            lo.launchAsync();
            return true;
        }

        bool MainComponent::isActionAvailable(DataAction action) const
        {
            if (!m_currentNode)
                return false;

            const auto availableActions = m_currentNode->getNodeActions();
            return std::find(availableActions.begin(), availableActions.end(), action) != availableActions.end();
        }

        std::string MainComponent::applyThemeLive(size_t themeIndex)
        {
            // Apply a theme to the whole UI WITHOUT persisting it — used for live preview as well
            // as the persisting path below. Returns the applied theme's name.
            const auto selectedThemeName = theThemeManager.applyTheme(themeIndex);
            const float globalScale = dialogStyle::globalUiScale();
            if (std::abs(juce::Desktop::getInstance().getGlobalScaleFactor() - globalScale) > 0.001f)
            {
                juce::Desktop::getInstance().setGlobalScaleFactor(globalScale);
            }
            if (auto *docWin = findParentComponentOfClass<juce::DocumentWindow>())
            {
                docWin->setMenuBar(this, static_cast<int>(std::round(24.0f * dialogStyle::uiFontScale())));
                if (auto *menuBar = docWin->getMenuBarComponent())
                {
                    menuBar->sendLookAndFeelChange();
                    menuBar->repaint();
                }
            }
            m_navigationPanel.sendLookAndFeelChange();
            if (auto *rootItem = m_navigationPanel.getTreeView().getRootItem())
            {
                rootItem->treeHasChanged();
            }
            m_navigationPanel.getTreeView().repaint();
            m_dataViewComponent.sendLookAndFeelChange();
            m_mixEditorComponent.sendLookAndFeelChange();
            m_enhancedPlayer.sendLookAndFeelChange();
            m_statusPanel.sendLookAndFeelChange();
            m_dynamicToolbar.sendLookAndFeelChange();
            CheckboxLookAndFeel::getInstance()->setDefaultLookAndFeel(&theThemeManager.getLookAndFeel());
            resized();
            repaint();
            return selectedThemeName;
        }

        bool MainComponent::onApplyThemeByIndex(size_t themeIndex)
        {
            const auto &availableThemes = theThemeManager.getAvailableThemes();
            if (themeIndex < availableThemes.size())
            {
                const auto selectedThemeName = applyThemeLive(themeIndex);

                config::TomlBackend backend{g_strConfigFilename};
                config::theSettings.uiSettings.theme.set(selectedThemeName);
                config::theSettings.save(backend);
                return true;
            }
            spdlog::error("Invalid theme index: {}", themeIndex);
            return false;
        }

        void MainComponent::onShowThemeDialog()
        {
            const auto openingIndex = theThemeManager.getCurrentThemeIndex();
            ThemeBrowserDialog::launch(this,
                theThemeManager.getAvailableThemes(),
                openingIndex,
                [this](size_t i) { applyThemeLive(i); },     // preview (no persist)
                [this](size_t i) { onApplyThemeByIndex(i); }, // commit (apply + persist)
                [this](size_t i) { applyThemeLive(i); });    // restore opening theme (no persist)
        }

        bool MainComponent::onShowMaintenanceDialog()
        {
            // Show options dialog first
            DatabaseMaintenanceDialog::show(this, [this](bool accepted, const DatabaseMaintenanceDialog::Options& options)
            {
                if (!accepted)
                {
                    return;  // User cancelled
                }

                // Handle restore from backup (exclusive operation)
                if (options.restoreFromBackup && !options.backupToRestore.empty())
                {
                    performDatabaseRestore(options.backupToRestore);
                    return;
                }

                // Nothing to do if no options selected
                if (!options.backupBeforeMaintenance && !options.runPerformanceOperations)
                {
                    return;
                }

                // Create maintenance task with selected options
                class DatabaseMaintenanceTask final : public ILongRunningTask
                {
                public:
                    DatabaseMaintenanceTask(bool doBackup, bool doPerformance)
                        : ILongRunningTask{"Performing Database Maintenance", true}
                        , m_doBackup{doBackup}
                        , m_doPerformance{doPerformance}
                    {
                    }

                    void run(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel) override
                    {
                        // Step 1: Backup if requested
                        if (m_doBackup)
                        {
                            progressCb(0, "Creating database backup...");
                            spdlog::info("Creating database backup before maintenance...");

                            auto dbPath = expandPath(config::theSettings.database.filename.get());
                            database::DatabaseBackupManager backupManager;
                            // Force create a backup (user explicitly requested it)
                            // dryRunPruning is the inverse of enablePruning setting
                            const bool dryRunPruning = !config::theSettings.backupSettings.enablePruning.get();
                            backupManager.performBackupCheck(config::theSettings.backupSettings.numberOfBackups.get(), dbPath, false, dryRunPruning, true);

                            if (shouldCancel)
                            {
                                completionCb(false, "Database maintenance cancelled.");
                                return;
                            }
                        }

                        // Step 2: Run performance operations if requested
                        if (m_doPerformance)
                        {
                            auto maintenanceProgressCb = [&progressCb, this](int percentComplete, const std::string &statusMessage)
                            {
                                // Adjust progress if we did backup first
                                const int adjustedPercent = m_doBackup ? (10 + (percentComplete * 90 / 100)) : percentComplete;
                                progressCb(adjustedPercent, statusMessage);
                            };

                            const bool success = theTrackLibrary.runMaintenanceTasks(shouldCancel, maintenanceProgressCb);

                            if (shouldCancel)
                            {
                                completionCb(false, "Database maintenance cancelled.");
                            }
                            else if (success)
                            {
                                completionCb(true, "Database maintenance completed successfully.");
                            }
                            else
                            {
                                completionCb(false, "Database maintenance failed.");
                            }
                        }
                        else
                        {
                            completionCb(true, "Database backup completed successfully.");
                        }
                    }

                private:
                    bool m_doBackup;
                    bool m_doPerformance;
                };

                auto *task = new DatabaseMaintenanceTask{options.backupBeforeMaintenance, options.runPerformanceOperations};
                TaskDialog::launch("Database Maintenance", task, TaskDialog::AutoCloseMode::NoAutoClose, 500, this);
                task->release(REFCOUNT_DEBUG_ARGS);
            });

            return true;
        }

        void MainComponent::performDatabaseRestore(const std::filesystem::path& backupPath)
        {
            // Nothing may resolve a next track through the library while it is being replaced and reopened: the
            // transport's end-of-track callback would, on this thread, between the worker's write and the reopen
            // (#158). With playback stopped and no playlist there is nothing for it to advance to.
            m_playbackController.stop();
            m_playbackController.clearPlaylist();

            // The reopen and the UI reinitialization follow the write whether or not the dialog is still there.
            juce::Component::SafePointer<MainComponent> safeThis = this;
            auto *task = new DatabaseRestoreTask{theTrackLibrary,
                backupPath,
                [safeThis]()
                {
                    if (safeThis)
                    {
                        safeThis->reinitializeAfterRestore();
                    }
                }};
            TaskDialog::launch("Database Restore", task, TaskDialog::AutoCloseMode::NoAutoClose, 400, this);
            task->release(REFCOUNT_DEBUG_ARGS);
        }

        void MainComponent::reinitializeAfterRestore()
        {
            spdlog::info("Reopening the library and reinitializing the UI after database restore...");

            // 1. Stop any playback
            m_playbackController.stop();
            m_playbackController.clearPlaylist();

            // 2. Clear the current node reference
            if (m_currentNode)
            {
                m_currentNode->release(REFCOUNT_DEBUG_ARGS);
                m_currentNode = nullptr;
            }

            // 3. Clear the DataViewComponent's current node
            m_dataViewComponent.setCurrentNode(nullptr);

            // 4. Reopen the library, whose caches still describe the database it had. Here, on the message
            // thread and after the UI has let go of its nodes, not on the restore's worker thread (#158).
            if (std::string error; !theTrackLibrary.reopenAfterRestore(error))
            {
                m_statusPanel.getStatusBar().postMessage(error + " Please restart.", true);
                return;
            }

            // 5. Reinitialize the navigation tree (this releases old root and creates new one)
            if (!m_navigationTree.initialize())
            {
                spdlog::error("Failed to reinitialize navigation tree after restore");
                m_statusPanel.getStatusBar().postMessage("Failed to reinitialize navigation - please restart", true);
                return;
            }

            // 6. Update track count status
            updateTrackCountStatus();

            // 7. Post success message
            m_statusPanel.getStatusBar().postMessage("Database restored successfully", false);
            spdlog::info("UI reinitialized after database restore");
        }

        void MainComponent::showMarkerDialog(TrackId trackId, std::chrono::milliseconds position, bool isNewMarker)
        {
            auto &markerManager = theTrackLibrary.getMarkerManager();

            // markerManager is a reference, so it's always valid

            auto *dialog = new MarkerEditDialog{};

            if (isNewMarker)
            {
                // Set up for new marker
                dialog->setupForNewMarker(position);

                dialog->onSave = [this, dialog, &markerManager, trackId, position]()
                {
                    const auto comment = dialog->getComment().toStdString();
                    if (comment.empty())
                    {
                        m_statusPanel.getStatusBar().postMessage("Marker comment cannot be empty", true);
                        return;
                    }

                    MarkerId newMarkerId;
                    const auto result = markerManager.createMarker(trackId, position, comment, newMarkerId);

                    if (result == MarkerResult::Success)
                    {
                        spdlog::info("Created marker {} for track {} at {}ms", newMarkerId, trackId, position.count());
                        m_statusPanel.getStatusBar().postMessage("Marker created", false);

                        // Reload markers in the player
                        const auto markers = markerManager.getMarkersForTrack(trackId);
                        m_enhancedPlayer.setMarkers(markers);

                        // Close the dialog
                        if (auto *window = dialog->findParentComponentOfClass<juce::DialogWindow>())
                        {
                            window->exitModalState(0);
                        }
                    }
                    else
                    {
                        spdlog::error("Failed to create marker: result={}", static_cast<int>(result));
                        m_statusPanel.getStatusBar().postMessage("Failed to create marker", true);
                    }
                };
            }
            else
            {
                // Find existing marker at this position
                const auto markers = markerManager.getMarkersForTrack(trackId);
                const auto markerIt = std::find_if(markers.begin(),
                    markers.end(),
                    [position](const auto &m)
                    {
                        return m.position == position;
                    });

                if (markerIt == markers.end())
                {
                    spdlog::error("No marker found at position {}ms", position.count());
                    delete dialog;
                    return;
                }

                const auto marker = *markerIt;
                dialog->setupForExistingMarker(marker);

                // Save callback
                dialog->onSave = [this, dialog, &markerManager, marker, trackId]()
                {
                    const auto newComment = dialog->getComment().toStdString();
                    if (newComment.empty())
                    {
                        m_statusPanel.getStatusBar().postMessage("Marker comment cannot be empty", true);
                        return;
                    }

                    const auto result = markerManager.updateMarker(marker.markerId, newComment);

                    if (result == MarkerResult::Success)
                    {
                        spdlog::info("Updated marker {}", marker.markerId);
                        m_statusPanel.getStatusBar().postMessage("Marker updated", false);

                        // Reload markers in the player
                        const auto markers = markerManager.getMarkersForTrack(trackId);
                        m_enhancedPlayer.setMarkers(markers);

                        // Close the dialog
                        if (auto *window = dialog->findParentComponentOfClass<juce::DialogWindow>())
                        {
                            window->exitModalState(0);
                        }
                    }
                    else
                    {
                        spdlog::error("Failed to update marker: result={}", static_cast<int>(result));
                        m_statusPanel.getStatusBar().postMessage("Failed to update marker", true);
                    }
                };

                // Delete callback
                dialog->onDelete = [this, dialog, &markerManager, marker, trackId]()
                {
                    const auto result = markerManager.deleteMarker(marker.markerId);

                    if (result == MarkerResult::Success)
                    {
                        spdlog::info("Deleted marker {}", marker.markerId);
                        m_statusPanel.getStatusBar().postMessage("Marker deleted", false);

                        // Reload markers in the player
                        const auto markers = markerManager.getMarkersForTrack(trackId);
                        m_enhancedPlayer.setMarkers(markers);

                        // Close the dialog
                        if (auto *window = dialog->findParentComponentOfClass<juce::DialogWindow>())
                        {
                            window->exitModalState(0);
                        }
                    }
                    else
                    {
                        spdlog::error("Failed to delete marker: result={}", static_cast<int>(result));
                        m_statusPanel.getStatusBar().postMessage("Failed to delete marker", true);
                    }
                };
            }

            // Cancel callback (common for both new and existing)
            dialog->onCancel = [dialog]()
            {
                if (auto *window = dialog->findParentComponentOfClass<juce::DialogWindow>())
                {
                    window->exitModalState(0);
                }
            };

            // Show the dialog
            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(dialog);
            launchOptions.dialogTitle = isNewMarker ? "New Marker" : "Edit Marker";
            launchOptions.componentToCentreAround = this;
            launchOptions.escapeKeyTriggersCloseButton = true;
            launchOptions.resizable = false;
            launchOptions.launchAsync();
        }

        void MainComponent::stopMixPlayback()
        {
            if (m_playbackController.isPlaying())
            {
                m_playbackController.stop();
            }
        }

        bool MainComponent::isTrackEditorInMixView() const
        {
            // We're in track editor view for a mix if:
            // 1. We're in DataView mode (not MixEditor)
            // 2. The current node is a specific mix (3rd level under Mixes root)
            if (m_currentMainView != MainViewType::DataView || m_currentNode == nullptr)
            {
                return false;
            }

            const auto nodePath = getNodePath(m_currentNode);
            // Path should be: [0] = Root, [1] = Mixes, [2] = Specific Mix
            return nodePath.size() == 3 && nodePath[1]->getName() == getMixesRootNodeName();
        }

        void MainComponent::updateTrackCountStatus()
        {
            m_viewTotals.invalidate();
            updateSelectionStatus();
        }

        void MainComponent::updateSelectionStatus()
        {
            if (!m_currentNode)
            {
                m_statusPanel.getStatusBar().setInfoMessage("");
                return;
            }

            if (m_currentMainView == MainViewType::MixEditor)
            {
                if (const auto* mixNode = dynamic_cast<const database::MixNode*>(m_currentNode))
                {
                    m_statusPanel.getStatusBar().setInfoMessage(formatMixProgressStatus(mixNode->getMixInfo()));
                    return;
                }
            }

            // The view's totals: album totals for the Albums node, track totals for most others. Held between
            // calls - see ViewTotals.
            const auto &totals = m_viewTotals.get(*m_currentNode,
                [](const INavigationNode &node)
                {
                    ViewTotals::Text text;
                    database::AlbumAggregateStats albumStats;
                    if (node.getAlbumAggregateStats(albumStats))
                    {
                        text.message = formatAlbumAggregateStats(albumStats);
                        text.albums = true;
                        text.known = true;
                        return text;
                    }
                    database::AggregateStats trackStats;
                    if (node.getAggregateStats(trackStats))
                    {
                        text.message = formatAggregateStats(trackStats);
                        text.known = true;
                    }
                    return text;
                });

            if (!totals.known)
            {
                // Fallback to just showing node name
                m_statusPanel.getStatusBar().setInfoMessage(m_currentNode->getName());
                return;
            }

            std::string statusMessage = totals.message;
            if (m_currentMainView == MainViewType::DataView)
            {
                if (totals.albums)
                {
                    database::AlbumAggregateStats selectionStats;
                    if (m_dataViewComponent.getAlbumSelectionStats(selectionStats))
                    {
                        statusMessage += std::format(" ({} SELECTED)", formatAlbumAggregateStats(selectionStats));
                    }
                }
                else
                {
                    database::AggregateStats selectionStats;
                    if (m_dataViewComponent.getSelectionStats(selectionStats))
                    {
                        statusMessage += std::format(" ({} SELECTED)", formatAggregateStats(selectionStats));
                    }
                }
            }
            m_statusPanel.getStatusBar().setInfoMessage(statusMessage);
        }

        void MainComponent::showEqualizerWindow()
        {
            // Get current settings from playback controller
            auto currentSettings = m_playbackController.getCurrentEQSettings();

            EqualizerDialog::showEqualizerDialog(
                this,
               [this](const audio::model::EQSettings &settings)
                {
                    // Update the playback controller when settings change
                    m_playbackController.updateMasterEQ(settings);

                    // Update our enabled state and save to config
                    m_equalizerEnabled = settings.isActive;
                    config::theSettings.audioSettings.equalizerBypassed.set(!settings.isActive);
                },
                currentSettings);
        }

        void MainComponent::toggleEqualizerWindow()
        {
            // SingletonDialog handles visibility toggling automatically
            showEqualizerWindow();
        }

        void MainComponent::toggleEqualizerEnabled()
        {
            m_equalizerEnabled = !m_equalizerEnabled;

            // Save to config (inverted: bypassed = !enabled)
            config::theSettings.audioSettings.equalizerBypassed.set(!m_equalizerEnabled);

            // Get current EQ settings from the dialog if it exists
            audio::model::EQSettings settings;
            // The dialog will handle its own settings, we just need to update the bypass state
            settings.isActive = m_equalizerEnabled;
            m_playbackController.updateMasterEQ(settings);

            // Update status bar
            m_statusPanel.getStatusBar().setInfoMessage(m_equalizerEnabled ? "Equalizer enabled" : "Equalizer bypassed");
        }

        void MainComponent::showReverbWindow()
        {
            // Get current settings from playback controller
            auto currentSettings = m_playbackController.getCurrentReverbSettings();

            ReverbDialog::showReverbDialog(
                this,
                [this](const audio::model::ReverbSettings &settings)
                {
                    // Update the playback controller when settings change
                    m_playbackController.updateMasterReverb(settings);

                    // Update our enabled state and save to config
                    m_reverbEnabled = settings.isActive;
                    config::theSettings.audioSettings.reverbBypassed.set(!settings.isActive);
                },
                currentSettings);
        }

        void MainComponent::toggleReverbWindow()
        {
            // SingletonDialog handles visibility toggling automatically
            showReverbWindow();
        }

        void MainComponent::toggleReverbEnabled()
        {
            m_reverbEnabled = !m_reverbEnabled;

            // Save to config (inverted: bypassed = !enabled)
            config::theSettings.audioSettings.reverbBypassed.set(!m_reverbEnabled);

            // Get current reverb settings from the dialog if it exists
            audio::model::ReverbSettings settings;
            // The dialog will handle its own settings, we just need to update the bypass state
            settings.isActive = m_reverbEnabled;
            m_playbackController.updateMasterReverb(settings);

            // Update status bar
            m_statusPanel.getStatusBar().setInfoMessage(m_reverbEnabled ? "Reverb enabled" : "Reverb bypassed");
        }

        void MainComponent::showMasterEffectsWindow()
        {
            auto *component = new PluginChainEditor{};
            SingletonComponentDialog::showComponent("MasterEffects",
                "Master Effects",
                component,
                this,
                false);
        }

        void MainComponent::toggleMasterEffectsBypass()
        {
            const auto bypassed = !audio::theMasterPluginChain.isGlobalBypassed();
            audio::theMasterPluginChain.setGlobalBypassed(bypassed);
            m_statusPanel.getStatusBar().setInfoMessage(bypassed ? "Master effects bypassed" : "Master effects enabled");
        }

        void MainComponent::toggleVisualizer()
        {
            m_visualizerVisible = !m_visualizerVisible;
            spdlog::info("toggleVisualizer: setting visible to {}", m_visualizerVisible);

            m_visualizer.setVisible(m_visualizerVisible);

            if (m_visualizerVisible)
            {
                spdlog::info("toggleVisualizer: starting visualizer");
                m_visualizer.start();
            }
            else
            {
                spdlog::info("toggleVisualizer: stopping visualizer");
                m_visualizer.stop();
            }

            // Trigger relayout
            resized();
        }

        void MainComponent::setVisualizerPlacement(config::VisualizerPlacement placement)
        {
            if (m_visualizerPlacement != placement)
            {
                m_visualizerPlacement = placement;

                // Save to config
                config::theSettings.uiSettings.visualizerPlacement.set(static_cast<int>(placement));
                config::TomlBackend backend{g_strConfigFilename};
                config::theSettings.save(backend);

                spdlog::info("Visualizer placement changed to {}", static_cast<int>(placement));

                // Trigger relayout
                resized();
            }
        }

    } // namespace ui
} // namespace jucyaudio
