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
        // @brief This is the actual last-known view type, used internally
        ui::MainViewType lastKnownViewType{ui::MainViewType::DataView};

        // @brief This is the last-known view type FOR MIXES ONLY
        ui::MainViewType lastKnownViewTypeForMixes{ui::MainViewType::MixEditor};


    } // namespace

    namespace ui
    {
        MainViewType getLastKnownMainViewType()
        {
            return lastKnownViewType;
        }

        MainViewType determineMainViewType(const INavigationNode *node)
        {
            const auto nodePath{getNodePath(node)};
            if (nodePath.size() >= 3)
            {
                if (nodePath[1]->getName() == getMixesRootNodeName())
                {
                    lastKnownViewType = lastKnownViewTypeForMixes;
                    return lastKnownViewType;
                }
            }

            // Check if this is a MixNode anywhere in the tree (including under Exported)
            // MixNodes should always be able to show in MixEditor
            if (node)
            {
                // Try to cast to MixNode to check if this is a mix
                const auto* mixNode = dynamic_cast<const database::MixNode*>(node);
                if (mixNode)
                {
                    lastKnownViewType = lastKnownViewTypeForMixes;
                    return lastKnownViewType;
                }
            }

            // Add more types as needed
            lastKnownViewType = MainViewType::DataView; // Default to DataView if no specific type matches
            return lastKnownViewType;
        }

        MainComponent::MainComponent(juce::ApplicationCommandManager &commandManager)
            : MenuPresenter{commandManager},
              m_commandManager{commandManager},
              m_currentMainView{MainViewType::DataView},
              m_currentMainViewComponent{nullptr}, // Set after m_dataViewComponent is constructed
              m_dataViewComponent{*this},
              m_navigationPanel{},
              m_navigationTree{m_navigationPanel, m_dataViewComponent},
              m_verticalDivider{*this, true},
              m_playbackController{},
              m_enhancedPlayer{m_playbackController, m_audioFormatManager, m_audioThumbnailCache},
              m_statusPanel{*this},
              m_visualizerFIFO{config::theSettings.audioSettings.visualizerBufferSize}
        {
            // Initialize m_currentMainViewComponent now that m_dataViewComponent is constructed
            m_currentMainViewComponent = &m_dataViewComponent;

            // Load audio bypass states from config (inverted: bypassed = !enabled)
            m_equalizerEnabled = !config::theSettings.audioSettings.equalizerBypassed;
            m_reverbEnabled = !config::theSettings.audioSettings.reverbBypassed;

            // Load visualizer placement from config
            const int placementInt = config::theSettings.uiSettings.visualizerPlacement;
            m_visualizerPlacement = static_cast<config::VisualizerPlacement>(placementInt);

            // Set up visualizer
            m_visualizer.setVisualizerFIFO(&m_visualizerFIFO);
            m_visualizer.setPresetPath(ProjectMComponent::getDefaultPresetsDirectory());
            addChildComponent(m_visualizer);  // Not visible initially

            // Apply initial bypass states to the playback controller
            audio::model::EQSettings eqSettings;
            eqSettings.isActive = m_equalizerEnabled;
            m_playbackController.updateMasterEQ(eqSettings);

            audio::model::ReverbSettings reverbSettings;
            reverbSettings.isActive = m_reverbEnabled;
            m_playbackController.updateMasterReverb(reverbSettings);

            theThemeManager.applyCurrentTheme();

            // Register audio formats
            m_audioFormatManager.registerBasicFormats();

            // Set up state change callback
            m_playbackController.onStateChanged = [](PlaybackController::PlayerState state)
            {
                spdlog::info("[MainComponent] Player state changed to {}", static_cast<int>(state));
                // UI components will poll the state via timer
            };

            // Set up mix editor to use the unified playback controller
            m_mixEditorComponent.setPlaybackController(&m_playbackController);

            // Set up callback for navigation tree refresh when mix export status changes
            m_mixEditorComponent.setOnMixExportStatusChangedCallback([this]()
            {
                m_navigationTree.onMixExportStatusChanged();
            });
            m_mixEditorComponent.setOnMixSummaryChangedCallback([this]()
            {
                updateTrackCountStatus();
            });
            m_mixEditorComponent.setOnShowTrackInLibraryCallback([this](TrackId trackId)
            {
                showTrackInLibrary(trackId);
            });
            m_mixEditorComponent.setOnShowTrackDetailsCallback([this](TrackId trackId)
            {
                showTrackDetailsDialog(trackId);
            });
            // Point the genre cloud at whichever mix track is selected, so its album can be labelled.
            m_mixEditorComponent.getTimeline().onSelectedTrackChanged = [this](TrackId trackId)
            {
                m_statusPanel.getGenreCloud().setContextTrack(trackId);
            };
            // ...and follow playback too: whichever of the two moved last wins, which is what auditioning
            // through a mix actually looks like.
            m_mixEditorComponent.getTimeline().onPlayingTrackChanged = [this](TrackId trackId)
            {
                m_statusPanel.getGenreCloud().setContextTrack(trackId);
            };
            // Adding a genre can change how many rows the cloud needs, which changes the panel height.
            m_statusPanel.getGenreCloud().onLayoutNeeded = [this]()
            {
                resized();
            };
            m_statusPanel.getGenreCloud().onError = [this](const juce::String &message)
            {
                m_statusPanel.getStatusBar().postMessage(message, true);
            };

            // --- Add and make visible all child components ---
            addAndMakeVisible(m_dynamicToolbar);
            addAndMakeVisible(m_navigationPanel);
            addAndMakeVisible(m_verticalDivider);

            addAndMakeVisible(m_dataViewComponent);
            addChildComponent(m_mixEditorComponent); // also a child but not yet visible

            addAndMakeVisible(m_statusPanel);

            // --- Setup Callbacks from UI Components ---

            // Data View
            m_dataViewComponent.m_onRowActionRequested = [this](RowIndex_t rowIndex, DataAction action, const juce::Point<int> &screenPos)
            {
                handleRowActionFromDataView(rowIndex, action, screenPos);
            };

            // Dynamic Toolbar
            m_dynamicToolbar.m_onFilterTextChanged = [this](const juce::String &newFilterText)
            {
                handleFilterChange(newFilterText);
            };

            m_dynamicToolbar.m_onNodeActionClicked = [this](DataAction dataAction)
            {
                handleNodeActionFromToolbar(dataAction);
            };

            m_navigationPanel.m_onNodeSelected = [this](INavigationNode *selectedNode)
            {
                handleNodeSelection(selectedNode);
            };

            m_navigationPanel.m_onNodeAction = [this](INavigationNode *selectedNode, DataAction dataAction)
            {
                handleNodeActionFromNavigationPanel(selectedNode, dataAction);
            };

            // Enhanced Player callbacks
            m_enhancedPlayer.onMarkerAction = [this](TrackId trackId, std::chrono::milliseconds position, bool isNewMarker)
            {
                spdlog::info("Marker action requested: track={}, position={}ms, isNew={}", trackId, position.count(), isNewMarker);

                showMarkerDialog(trackId, position, isNewMarker);
            };

            m_enhancedPlayer.onNextTrack = [this]()
            {
                playNextTrack();
            };

            m_enhancedPlayer.onPreviousTrack = [this]()
            {
                playPreviousTrack();
            };

            // Track change callback for playlist mode - update UI when track changes
            m_playbackController.onCurrentTrackChanged = [this](TrackId trackId, [[maybe_unused]] size_t index)
            {
                // The controller has just written the track's last_played. Bring the view's rows up to date
                // before the highlight looks the track up, as playing a single row does; the node holds two
                // pages and scrolling between them reads neither again (#127).
                refreshViewAfterTrackPlayed(trackId);

                // Update track highlight in DataView
                m_dataViewComponent.setPlayingTrackId(trackId);

                // Notify visualizer of track change (for preset switching)
                m_visualizer.onTrackChanged();

                // Update waveform and track info in EnhancedPlayer
                if (const auto* trackInfo = m_playbackController.getCurrentTrackInfo())
                {
                    const auto trackPath = trackInfo->reconstructFullPath();
                    juce::File audioFile(jucePathFromFs(trackPath));

                    if (audioFile.existsAsFile())
                    {
                        m_enhancedPlayer.loadFile(
                            audioFile,
                            std::format("{} / {} / {}", trackInfo->artist_name, trackInfo->album_title, trackInfo->title),
                            trackInfo->trackId
                        );

                        // Load markers for this track
                        const auto markers = theTrackLibrary.getMarkerManager().getMarkersForTrack(trackInfo->trackId);
                        m_enhancedPlayer.setMarkers(markers);
                    }
                }
            };

            if (!m_navigationTree.initialize())
            {
                // TODO: have a way to crash here?
                m_statusPanel.getStatusBar().postMessage("Error: Could not load navigation.", true);
            }

            // --- Playback Controller Setup ---
            // Listen to changes from the transport source (e.g., when a track
            // finishes)
            m_playbackController.getTransportSource().addChangeListener(this);
            // PlaybackController itself is a ChangeBroadcaster, if we need more
            // general state changes
            // m_playbackController.addChangeListener(this); // Already done by
            // old main component for transport

            // Initialize playback UI
            // UI will update via timer in EnhancedPlayerComponent
            // Initialize volume slider in toolbar from controller's current
            // gain (Assuming PlaybackController has a getGain() or
            // PlaybackToolbarComponent fetches it on init) For now, let
            // PlaybackController::syncUIToPlaybackControllerState handle this
            // via toolbar reference.

            // Connect visualizer FIFO to playback controller
            m_playbackController.setVisualizerFIFO(&m_visualizerFIFO);

            // Enable keyboard focus for media keys
            setWantsKeyboardFocus(true);
            juce::Desktop::getInstance().addFocusChangeListener(&m_focusLogger);

            // --- Application Commands and Menu ---
            m_commandManager.registerAllCommandsForTarget(this); // Register commands defined in this class

            auto &menuManager = getManager();

            // Helper lambda to create menu items with DataAction support
            auto makeActionItem = [&](const std::string &name,
                                      const std::string &desc,
                                      DataAction action,
                                      int key = 0,
                                      juce::ModifierKeys mods = juce::ModifierKeys::noModifiers) -> MenuItem
            {
                MenuItem item;
                item.name = name;
                item.description = desc;
                item.action = [&, action]()
                {
                    if (m_currentNode)
                    {
                        handleNodeActionFromNavigationPanel(m_currentNode, action);
                    }
                };
                if (key != 0)
                {
                    item.keyPress = MenuItem::KeyPress{static_cast<char>(key), mods};
                }
                item.isEnabled = [this, action]()
                {
                    return isActionAvailable(action);
                };
                return item;
            };

            // Helper for static menu items (always enabled)
            auto makeStaticItem = [](const std::string &name,
                                      const std::string &desc,
                                      std::function<void()> action,
                                      char key = 0,
                                      juce::ModifierKeys mods = juce::ModifierKeys::noModifiers,
                                      std::function<bool()> isEnabled = nullptr) -> MenuItem
            {
                MenuItem item;
                item.name = name;
                item.description = desc;
                item.action = action;
                item.isEnabled = isEnabled;
                if (key != 0)
                {
                    item.keyPress = MenuItem::KeyPress{key, mods};
                }
                return item;
            };

            // 1. Define File menu with enhanced options
            menuManager.registerMenu("File",
                {makeActionItem("New Working Set...",
                     "Create a new working set from current selection",
                     DataAction::CreateWorkingSet,
                     'n',
                     juce::ModifierKeys::commandModifier),
                    makeActionItem("New Mix...",
                        "Create a new mix from current selection",
                        DataAction::CreateMix,
                        'm',
                        juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier),
                    {"-"},
                    makeActionItem("Export Mix...", "Export the selected mix to audio file", DataAction::ExportMix, 'e', juce::ModifierKeys::commandModifier),
                    makeStaticItem("Export Scheduled Mixes...",
                        "Export all mixes scheduled for batch export",
                        [&]() { onBatchExport(); }),
                    {"-"},
                    makeStaticItem(
                        "Scan Folders...",
                        "Scan library folders for new tracks",
                        [&]()
                        {
                            onShowScanDialog();
                        },
                        's',
                        juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier),
                    makeStaticItem("Database Maintenance...",
                        "Perform database maintenance tasks",
                        [&]()
                        {
                            onShowMaintenanceDialog();
                        }),
                    {"-"},
                    makeStaticItem(
                        "Settings...",
                        "Open application settings",
                        [&]()
                        {
                            SettingsDialog::showSettingsDialog(this,
                                [this]()
                                {
                                    applyThemeLive(theThemeManager.getCurrentThemeIndex());
                                });
                        },
                        ',',
                        juce::ModifierKeys::commandModifier),
                    {"-"},
                    makeStaticItem(
                        "Exit",
                        "Quit JucyAudio",
                        [&]()
                        {
                            juce::JUCEApplication::getInstance()->systemRequestedQuit();
                        },
                        'q',
                        juce::ModifierKeys::commandModifier)});

            // 2. Define Edit menu with DataActions
            menuManager.registerMenu("Edit",
                {makeStaticItem("Undo",
                    "Undo last action",
                    [&]()
                    {
                        // Get current mix from mix editor
                        if (auto* mixNode = m_mixEditorComponent.getCurrentMixNode())
                        {
                            auto mixId = mixNode->getMixInfo().mixId;
                            if (theUndoManager.undo(mixId))
                            {
                                // Reload the mix to reflect changes
                                m_mixEditorComponent.loadMix(mixNode);
                            }
                        }
                    },
                    'z',
                    juce::ModifierKeys::commandModifier,
                    [&]()
                    {
                        // Enabled only if we're in mix editor and can undo
                        if (m_currentMainView == MainViewType::MixEditor)
                        {
                            if (auto* mixNode = m_mixEditorComponent.getCurrentMixNode())
                            {
                                return theUndoManager.canUndo(mixNode->getMixInfo().mixId);
                            }
                        }
                        return false;
                    }),
                    makeStaticItem("Redo",
                        "Redo last undone action",
                        [&]()
                        {
                            // Get current mix from mix editor
                            if (auto* mixNode = m_mixEditorComponent.getCurrentMixNode())
                            {
                                auto mixId = mixNode->getMixInfo().mixId;
                                if (theUndoManager.redo(mixId))
                                {
                                    // Reload the mix to reflect changes
                                    m_mixEditorComponent.loadMix(mixNode);
                                }
                            }
                        },
                        'y',
                        juce::ModifierKeys::commandModifier,
                        [&]()
                        {
                            // Enabled only if we're in mix editor and can redo
                            if (m_currentMainView == MainViewType::MixEditor)
                            {
                                if (auto* mixNode = m_mixEditorComponent.getCurrentMixNode())
                                {
                                    return theUndoManager.canRedo(mixNode->getMixInfo().mixId);
                                }
                            }
                            return false;
                        }),
                    {"-"},
                    makeActionItem("Delete", "Delete selected items", DataAction::Delete, juce::KeyPress::deleteKey, juce::ModifierKeys::noModifiers),
                    makeActionItem(
                        "Remove Tracks", "Remove selected tracks from working set", DataAction::RemoveTracks, 'r', juce::ModifierKeys::commandModifier),
                    {"-"},
                    makeActionItem("Edit Working Set Metadata...", "Edit metadata for selected working set", DataAction::EditWorkingSetMetadata),
                    makeActionItem("Edit Mix Metadata...", "Edit metadata for selected mix", DataAction::EditMixMetadata),
                    {"-"},
                    makeActionItem("Remove Duplicates",
                        "Remove duplicate tracks from selection",
                        DataAction::RemoveDuplicates,
                        'd',
                        juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier)});

            // 3. Define Library menu
            menuManager.registerMenu("Library",
                {makeActionItem("Play", "Play selected tracks", DataAction::Play, ' ', juce::ModifierKeys::noModifiers), // Spacebar
                    {"-"},
                    makeActionItem(
                        "Run BPM Analysis...", "Analyze BPM for selected tracks", DataAction::RunBpmAnalysis, 'b', juce::ModifierKeys::commandModifier),
                    makeActionItem("Show in Folder",
                        "Show selected track in system file browser",
                        DataAction::ShowInFolder,
                        'f',
                        juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier)});

            menuManager.registerMenu("View",
                {makeActionItem("Show Mix Editor", "Switch to mix editor view", DataAction::ShowMixEditor, '1', juce::ModifierKeys::commandModifier),
                    makeActionItem("Show Track Editor", "Switch to track editor view", DataAction::ShowTrackEditor, '2', juce::ModifierKeys::commandModifier),
                    {"-"},
                    MenuItem{
                        "Configure Columns...",
                        "Configure columns for the current view",
                        [this]()
                        {
                            onShowConfigureColumnsDialog();
                        },
                        std::nullopt,
                        false,
                        {},
                        [this]()
                        {
                            return m_currentMainView != MainViewType::MixEditor && m_dataViewComponent.getCurrentNode() != nullptr;
                        }},
                    makeActionItem("Show Details", "Show detailed information", DataAction::ShowDetails, 'i', juce::ModifierKeys::commandModifier),
                    {"-"},
                    MenuItem{
                        "Toggle Visualizer",
                        "Show/hide music visualizer",
                        [this]()
                        {
                            toggleVisualizer();
                        },
                        MenuItem::KeyPress{'v', juce::ModifierKeys::commandModifier},
                        false, // not radio button
                        [this]()
                        {
                            return isVisualizerVisible();
                        }
                    },
                    MenuItem{
                        "Visualizer: Bottom",
                        "Place visualizer at bottom (full width)",
                        [this]() { setVisualizerPlacement(config::VisualizerPlacement::Bottom); },
                        std::nullopt,
                        true, // radio button
                        [this]() { return m_visualizerPlacement == config::VisualizerPlacement::Bottom; }
                    },
                    MenuItem{
                        "Visualizer: Left",
                        "Place visualizer on left side (full height)",
                        [this]() { setVisualizerPlacement(config::VisualizerPlacement::Left); },
                        std::nullopt,
                        true, // radio button
                        [this]() { return m_visualizerPlacement == config::VisualizerPlacement::Left; }
                    },
                    MenuItem{
                        "Visualizer: Right",
                        "Place visualizer on right side (full height)",
                        [this]() { setVisualizerPlacement(config::VisualizerPlacement::Right); },
                        std::nullopt,
                        true, // radio button
                        [this]() { return m_visualizerPlacement == config::VisualizerPlacement::Right; }
                    },
                    {"-"},
                    makeStaticItem(
                        "Refresh",
                        "Refresh current view",
                        [&]()
                        {
                            if (m_currentMainView == MainViewType::DataView)
                            {
                                m_dataViewComponent.refreshView(true); // with the node's rows read again, which is what is being asked for
                            }
                            else if (m_currentMainView == MainViewType::MixEditor)
                            {
                                // MixEditor refresh if needed
                            }
                        },
                        'r',
                        juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier),
                    {"-"},
                    // Theme picker dialog: Light/Dark columns with 16-colour swatches + live preview.
                    makeStaticItem("Theme...", "Choose a colour theme", [this]() { onShowThemeDialog(); })});

            menuManager.registerMenu("Tools",
                {
                    {"Scan VST3 Plugins...",
                        "Scan plugin folders for new or updated VST3 plugins",
                        [this]()
                        {
                            PluginScanDialog::launch(this);
                        }},
                    {"Master Effects...",
                        "Open the master effects chain editor",
                        [this]()
                        {
                            showMasterEffectsWindow();
                        }},
                    makeStaticItem(
                        "Bypass Master FX",
                        "Toggle global bypass for the master effects chain",
                        [this]()
                        {
                            toggleMasterEffectsBypass();
                        }),
                });

            menuManager.registerMenu("Help",
                {
                    {"About...",
                        "...",
                        [&]()
                        {
                            onShowAboutDialog();
                        }},
                });

            // 3. After defining everything, tell the presenter to register the commands with JUCE
            registerCommands();

#if JUCE_MAC
            juce::MenuBarModel::setMacMainMenu(getMenuBarModel());
#endif
            // --- Timer ---
            startTimerHz(60); // Unified 60Hz base timer for TimerMultiplexer

            // Register VU meter updates with TimerMultiplexer
            // Update VU meter levels at 25Hz
            m_timerMultiplexer.registerClient(&m_statusPanel,
                25.0f,
                [this]()
                {
                    m_statusPanel.updateVUMeters();
                });

            // Register EnhancedPlayer updates at 20Hz (was 50ms timer)
            m_timerMultiplexer.registerClient(&m_enhancedPlayer,
                20.0f,
                [this]()
                {
                    m_enhancedPlayer.updatePlaybackPosition();
                });

            // Register MixEditor playhead updates at 30Hz for better performance
            // This reduces rendering load during playback while maintaining smooth enough visuals
            m_timerMultiplexer.registerClient(&m_mixEditorComponent,
                30.0f,
                [this]()
                {
                    m_mixEditorComponent.updatePlayhead();
                });

            // Initial size
            setSize(1200, 800);

            // The audio device is opened by openAudioDevice(), once the window has painted (#73).
        }

        void MainComponent::openAudioDevice()
        {
            // Opening the device took about 400 ms on the owner's system (RME ADI-2 DAC), and the main window
            // waited for it while this ran in the constructor (#73). The first paint posts this call, and the
            // application calls it a second after the window shows, for a window that does not paint. It is still
            // message-thread work, so the window does not respond in that time, but it is up.
            if (m_audioDeviceOpened)
            {
                return;
            }
            m_audioDeviceOpened = true;
            const auto openStarted = millisecondsSinceProcessStart();
            if (openStarted)
            {
                spdlog::info("[Startup] Opening the audio device {} ms after the process started (first paint seen: {}).",
                    *openStarted,
                    m_audioDeviceOpenPosted);
            }

            // Required for AudioAppComponent
            setAudioChannels(0, 2); // Output only

            // Enable automatic device switching when the default device changes
            // deviceManager is inherited from AudioAppComponent
            deviceManager.addChangeListener(this);

            // On Windows, explicitly enable following the default device
#if JUCE_WINDOWS
            auto setup = deviceManager.getAudioDeviceSetup();
            setup.useDefaultInputChannels = false; // We don't use input
            setup.useDefaultOutputChannels = true; // Follow default output device
            if (const auto error = deviceManager.setAudioDeviceSetup(setup, true); error.isNotEmpty())
            {
                spdlog::error("Could not set the audio device to follow the default output: {}", error.toStdString());
            }
#endif
            // What the attempt left, not that it succeeded: setAudioChannels reports a failure only with a jassert.
            auto *device = deviceManager.getCurrentAudioDevice();
            const bool deviceOpen = device != nullptr && device->isOpen();
            if (const auto openEnded = millisecondsSinceProcessStart(); openStarted && openEnded)
            {
                spdlog::info("[Startup] Opening the audio device took {} ms; {}.",
                    *openEnded - *openStarted,
                    deviceOpen ? "open: " + device->getName().toStdString() : std::string{"no device is open"});
            }
            if (!deviceOpen)
            {
                spdlog::error("No audio device is open after startup; playback will be silent until one is chosen.");
            }
        }

        MainComponent::~MainComponent()
        {
            // Stop and clean up visualizer
            m_visualizer.stop();

            // Remove device change listener before shutting down
            deviceManager.removeChangeListener(this);

            shutdownAudio();
#if JUCE_MAC
            juce::MenuBarModel::setMacMainMenu(nullptr);
#endif

            stopTimer();

            // Sever callbacks that cross member lifetimes before any member is destroyed. Members die in
            // reverse declaration order, so m_statusPanel (declared after m_mixEditorComponent) goes first;
            // ~MixEditorComponent then unloads the mix, which clears the timeline selection and would fire
            // onSelectedTrackChanged into the already-destroyed panel.
            m_mixEditorComponent.getTimeline().onSelectedTrackChanged = nullptr;
            m_mixEditorComponent.getTimeline().onPlayingTrackChanged = nullptr;
            m_statusPanel.getGenreCloud().onLayoutNeeded = nullptr;
            m_statusPanel.getGenreCloud().onError = nullptr;

            // Unregister all components from timer multiplexer
            m_timerMultiplexer.unregisterComponent(&m_statusPanel);
            m_timerMultiplexer.unregisterComponent(&m_statusPanel.getVUMeterLeft());
            m_timerMultiplexer.unregisterComponent(&m_statusPanel.getVUMeterRight());
            m_timerMultiplexer.unregisterComponent(&m_enhancedPlayer);
            m_timerMultiplexer.unregisterComponent(&m_mixEditorComponent);

            CheckboxLookAndFeel::releaseMemory();

            m_navigationPanel.releaseRootNode();
            m_navigationTree.releaseRootNode();

#ifdef USE_REFCOUNT_DEBUGGING
            for (const auto item : theBaseNodes)
            {
                spdlog::error("MainComponent::~MainComponent - BaseNode still retained: {} at {}", item->getName(), (void *)item);
            }
#endif

            shutdownAudio(); // From AudioAppComponent
            juce::Desktop::getInstance().removeFocusChangeListener(&m_focusLogger);
            // Remove listeners
            if (juce::MessageManager::getInstanceWithoutCreating() != nullptr) // Check if MM still exists
            {
                m_playbackController.getTransportSource().removeChangeListener(this);
                // m_playbackController.removeChangeListener(this);
            }

            // Release retained INavigationNode pointers
            if (m_currentNode)
            {
                m_currentNode->dataNoLongerShowing(); // Good practice
                m_currentNode->release(REFCOUNT_DEBUG_ARGS);
                m_currentNode = nullptr;
            }
        }

        void MainComponent::FocusLogger::globalFocusChanged(juce::Component *focused)
        {
            if (focused == nullptr)
            {
                spdlog::info("[Focus] nothing has the keyboard focus");
                return;
            }
            const auto *parent = focused->getParentComponent();
            spdlog::info(
                "[Focus] {} '{}' (in {})", typeid(*focused).name(), focused->getName().toStdString(), parent != nullptr ? typeid(*parent).name() : "no parent");
        }

        bool MainComponent::keyPressed(const juce::KeyPress &key)
        {
            const auto keyCode = key.getKeyCode();

            // Ctrl/Cmd+F: the filter box, with its text selected.
            if (key == juce::KeyPress{'f', juce::ModifierKeys::commandModifier, 0})
            {
                m_dynamicToolbar.focusFilter();
                return true;
            }

// Windows media key virtual codes
#ifdef _WIN32
            constexpr int VK_MEDIA_PLAY_PAUSE = 0xB3;
            constexpr int VK_MEDIA_STOP = 0xB2;
            constexpr int VK_MEDIA_PREV_TRACK = 0xB1;
            constexpr int VK_MEDIA_NEXT_TRACK = 0xB0;
            constexpr int VK_VOLUME_MUTE = 0xAD;
            constexpr int VK_VOLUME_DOWN = 0xAE;
            constexpr int VK_VOLUME_UP = 0xAF;
#endif

            // Media keys (cross-platform)
            // Check both JUCE's cross-platform codes and Windows-specific virtual keys
            if (keyCode == juce::KeyPress::playKey || keyCode == juce::KeyPress::F8Key
#ifdef _WIN32
                || keyCode == VK_MEDIA_PLAY_PAUSE
#endif
            )
            {
                // Toggle play/pause
                if (m_playbackController.isPlaying())
                {
                    m_playbackController.pause();
                }
                else
                {
                    checkAndUpdateAudioDevice();
                    m_playbackController.play();
                }
                spdlog::info("[MainComponent] Media key: play/pause toggled");
                return true;
            }
            else if (keyCode == juce::KeyPress::stopKey
#ifdef _WIN32
                     || keyCode == VK_MEDIA_STOP
#endif
            )
            {
                // Stop playback
                m_playbackController.stop();
                spdlog::info("[MainComponent] Media key: stop");
                return true;
            }
            else if (keyCode == juce::KeyPress::fastForwardKey || keyCode == juce::KeyPress::F9Key
#ifdef _WIN32
                     || keyCode == VK_MEDIA_NEXT_TRACK
#endif
            )
            {
                // Next track
                playNextTrack();
                spdlog::info("[MainComponent] Media key: next track");
                return true;
            }
            else if (keyCode == juce::KeyPress::rewindKey || keyCode == juce::KeyPress::F7Key
#ifdef _WIN32
                     || keyCode == VK_MEDIA_PREV_TRACK
#endif
            )
            {
                // Previous track
                playPreviousTrack();
                spdlog::info("[MainComponent] Media key: previous track");
                return true;
            }
#ifdef _WIN32
            // Windows volume control keys
            else if (keyCode == VK_VOLUME_MUTE)
            {
                // Toggle mute (set gain to 0 or restore)
                static float previousGain = 1.0f;
                static bool isMuted = false;

                if (isMuted)
                {
                    m_playbackController.setGain(previousGain);
                    isMuted = false;
                    spdlog::info("[MainComponent] Volume unmuted (gain: {})", previousGain);
                }
                else
                {
                    previousGain = m_enhancedPlayer.getVolumeSliderValue();
                    m_playbackController.setGain(0.0f);
                    isMuted = true;
                    spdlog::info("[MainComponent] Volume muted");
                }
                return true;
            }
            else if (keyCode == VK_VOLUME_DOWN)
            {
                // Decrease volume by 10%
                const float currentGain = m_enhancedPlayer.getVolumeSliderValue();
                const float newGain = std::max(0.0f, currentGain - 0.1f);
                m_playbackController.setGain(newGain);
                m_enhancedPlayer.setVolumeSliderValue(newGain);
                spdlog::info("[MainComponent] Volume down: {}", newGain);
                return true;
            }
            else if (keyCode == VK_VOLUME_UP)
            {
                // Increase volume by 10%
                const float currentGain = m_enhancedPlayer.getVolumeSliderValue();
                const float newGain = std::min(1.0f, currentGain + 0.1f);
                m_playbackController.setGain(newGain);
                m_enhancedPlayer.setVolumeSliderValue(newGain);
                spdlog::info("[MainComponent] Volume up: {}", newGain);
                return true;
            }
#endif

            // Space bar for play/pause (common convention)
            if (keyCode == juce::KeyPress::spaceKey && !key.getModifiers().isAnyModifierKeyDown())
            {
                if (m_playbackController.isPlaying())
                {
                    m_playbackController.pause();
                }
                else
                {
                    checkAndUpdateAudioDevice();
                    m_playbackController.play();
                }
                spdlog::info("[MainComponent] Space key: play/pause toggled");
                return true;
            }

            // DEL key for deleting tracks from library
            if (keyCode == juce::KeyPress::deleteKey && !key.getModifiers().isAnyModifierKeyDown())
            {
                // Only trigger if we're in DataView with tracks selected
                if (m_currentMainView == MainViewType::DataView && m_currentNode)
                {
                    const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
                    if (!selectedRows.empty())
                    {
                        if (dynamic_cast<database::MixNode*>(m_currentNode) != nullptr ||
                            dynamic_cast<database::WorkingSetNode*>(m_currentNode) != nullptr)
                        {
                            onDataActionRemoveNamedObjects();
                        }
                        else
                        {
                            onDeleteTracksFromLibrary();
                        }
                        return true;
                    }
                }
            }

            return false; // Key not handled
        }

        void MainComponent::playNextTrack()
        {
            // If PlaybackController has a playlist, delegate to it
            if (m_playbackController.hasPlaylist())
            {
                m_playbackController.nextTrack();
                return;
            }

            if (m_currentMainView == MainViewType::DataView)
            {
                // In DataView mode - play next track in the current view (respects filters, sort order, etc.)
                const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
                const auto totalRows = m_dataViewComponent.getTotalRowCount();

                if (totalRows > 0)
                {
                    // Get the first selected row or default to -1 to start from beginning
                    const auto currentRow = selectedRows.empty() ? -1 : selectedRows.front();

                    int nextRow;
                    if (m_playbackController.getShuffleMode())
                    {
                        // Shuffle mode - pick a random track
                        std::random_device rd;
                        std::mt19937 gen(rd());
                        std::uniform_int_distribution<> dis(0, totalRows - 1);
                        nextRow = dis(gen);
                        spdlog::info("[MainComponent] Shuffle mode: picking random track {}", nextRow);
                    }
                    else
                    {
                        // Sequential mode
                        nextRow = currentRow + 1;

                        // Check if we're at the end of the playlist
                        if (nextRow >= totalRows)
                        {
                            if (m_playbackController.isRepeatEnabled())
                            {
                                // Repeat mode - wrap around to beginning
                                nextRow = 0;
                                spdlog::info("[MainComponent] Repeat mode: wrapping to beginning");
                            }
                            else
                            {
                                // No repeat - stop playback
                                spdlog::info("[MainComponent] End of playlist, stopping");
                                m_playbackController.stop();
                                return;
                            }
                        }
                    }

                    // Select and play the next row
                    m_dataViewComponent.selectSingleRow(nextRow);
                    playDataRow(nextRow);

                    spdlog::info("[MainComponent] Playing next track in DataView: row {}", nextRow);
                }
            }
            else if (m_currentMainView == MainViewType::MixEditor)
            {
                // In MixEditor mode - play next track in the mix
                if (m_playbackController.isMixMode())
                {
                    // Get current position and find which track is playing
                    const auto currentPos = m_playbackController.getCurrentPositionSeconds();

                    if (auto *mixNode = m_mixEditorComponent.getCurrentMixNode())
                    {
                        auto &mixLoader = mixNode->getMixProjectLoader();
                        const auto &mixTracks = mixLoader.getMixTracks();
                        if (!mixTracks.empty())
                        {
                            // Calculate track start times using the same algorithm as MixPlaybackEngine
                            std::vector<double> trackStartTimes;
                            trackStartTimes.reserve(mixTracks.size());

                            double previousAudioStartTime = 0.0;
                            for (size_t i = 0; i < mixTracks.size(); ++i)
                            {
                                const auto &mixTrack = mixTracks[i];
                                double audioStartTime;

                                if (i == 0)
                                {
                                    audioStartTime = 0.0;
                                }
                                else
                                {
                                    const auto &prevTrack = mixTracks[i - 1];
                                    audioStartTime = previousAudioStartTime + (prevTrack.attachTo.count() - mixTrack.attachFrom.count()) / 1000.0;
                                }

                                trackStartTimes.push_back(audioStartTime);
                                previousAudioStartTime = audioStartTime;
                            }

                            // Find the next track start time after current position
                            double nextTrackTime = -1.0;
                            bool foundNext = false;

                            for (const auto &startTime : trackStartTimes)
                            {
                                if (startTime > currentPos + 0.5) // Add small tolerance
                                {
                                    nextTrackTime = startTime;
                                    foundNext = true;
                                    break;
                                }
                            }

                            if (foundNext && nextTrackTime >= 0)
                            {
                                // Seek to the next track's start position
                                m_playbackController.seek(nextTrackTime);
                                spdlog::info("[MainComponent] Skipping to next track in mix at {}s", nextTrackTime);
                            }
                            else
                            {
                                // We're at the last track - wrap to beginning
                                m_playbackController.seek(0.0);
                                spdlog::info("[MainComponent] Wrapping to beginning of mix");
                            }
                        }
                    }
                }
                else
                {
                    spdlog::info("[MainComponent] No mix loaded in MixEditor mode");
                }
            }
        }

        void MainComponent::playPreviousTrack()
        {
            // If PlaybackController has a playlist, delegate to it
            if (m_playbackController.hasPlaylist())
            {
                m_playbackController.previousTrack();
                return;
            }

            if (m_currentMainView == MainViewType::DataView)
            {
                // In DataView mode - play previous track in the current view (respects filters, sort order, etc.)
                const auto selectedRows = m_dataViewComponent.getSelectedRowIndices();
                const auto totalRows = m_dataViewComponent.getTotalRowCount();

                if (totalRows > 0)
                {
                    int prevRow;
                    if (m_playbackController.getShuffleMode())
                    {
                        // Shuffle mode - pick a random track (going "back" in shuffle just picks another random)
                        std::random_device rd;
                        std::mt19937 gen(rd());
                        std::uniform_int_distribution<> dis(0, totalRows - 1);
                        prevRow = dis(gen);
                        spdlog::info("[MainComponent] Shuffle mode: picking random track {}", prevRow);
                    }
                    else
                    {
                        // Get the first selected row or default to 0
                        const auto currentRow = selectedRows.empty() ? 0 : selectedRows.front();

                        // Calculate previous row
                        if (currentRow > 0)
                        {
                            prevRow = currentRow - 1;
                        }
                        else if (m_playbackController.isRepeatEnabled())
                        {
                            // At beginning with repeat mode - wrap to end
                            prevRow = totalRows - 1;
                            spdlog::info("[MainComponent] Repeat mode: wrapping to end");
                        }
                        else
                        {
                            // At beginning without repeat - stay at beginning
                            prevRow = 0;
                        }
                    }

                    // Select and play the previous row
                    m_dataViewComponent.selectSingleRow(prevRow);
                    playDataRow(prevRow);

                    spdlog::info("[MainComponent] Playing previous track in DataView: row {}", prevRow);
                }
            }
            else if (m_currentMainView == MainViewType::MixEditor)
            {
                // In MixEditor mode - play previous track in the mix
                if (m_playbackController.isMixMode())
                {
                    // Get current position and find which track is playing
                    const auto currentPos = m_playbackController.getCurrentPositionSeconds();

                    if (auto *mixNode = m_mixEditorComponent.getCurrentMixNode())
                    {
                        auto &mixLoader = mixNode->getMixProjectLoader();
                        const auto &mixTracks = mixLoader.getMixTracks();
                        if (!mixTracks.empty())
                        {
                            // Calculate track start times using the same algorithm as MixPlaybackEngine
                            std::vector<double> trackStartTimes;
                            trackStartTimes.reserve(mixTracks.size());

                            double previousAudioStartTime = 0.0;
                            for (size_t i = 0; i < mixTracks.size(); ++i)
                            {
                                const auto &mixTrack = mixTracks[i];
                                double audioStartTime;

                                if (i == 0)
                                {
                                    audioStartTime = 0.0;
                                }
                                else
                                {
                                    const auto &prevTrack = mixTracks[i - 1];
                                    audioStartTime = previousAudioStartTime + (prevTrack.attachTo.count() - mixTrack.attachFrom.count()) / 1000.0;
                                }

                                trackStartTimes.push_back(audioStartTime);
                                previousAudioStartTime = audioStartTime;
                            }

                            // Find the previous track start time before current position
                            double prevTrackTime = 0.0;

                            for (auto it = trackStartTimes.rbegin(); it != trackStartTimes.rend(); ++it)
                            {
                                if (*it < currentPos - 1.0) // Subtract tolerance to avoid getting stuck
                                {
                                    prevTrackTime = *it;
                                    break;
                                }
                            }

                            // If we're very close to the start of current track, go to previous track
                            // Otherwise, restart current track
                            bool shouldGoToPrevious = false;
                            for (const auto &startTime : trackStartTimes)
                            {
                                if (std::abs(startTime - currentPos) < 3.0) // Within 3 seconds of track start
                                {
                                    shouldGoToPrevious = true;
                                    break;
                                }
                            }

                            if (shouldGoToPrevious || currentPos < 3.0)
                            {
                                // Go to actual previous track
                                m_playbackController.seek(prevTrackTime);
                                spdlog::info("[MainComponent] Going to previous track in mix at {}s", prevTrackTime);
                            }
                            else
                            {
                                // Restart current track - find the most recent track start
                                for (auto it = trackStartTimes.rbegin(); it != trackStartTimes.rend(); ++it)
                                {
                                    if (*it <= currentPos)
                                    {
                                        m_playbackController.seek(*it);
                                        spdlog::info("[MainComponent] Restarting current track in mix at {}s", *it);
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                else
                {
                    spdlog::info("[MainComponent] No mix loaded in MixEditor mode");
                }
            }
        }

        void MainComponent::applyMinimumWindowSize(juce::ResizableWindow &window)
        {
            window.setResizeLimits(minimumWindowWidth, minimumWindowHeight, std::numeric_limits<int>::max(), std::numeric_limits<int>::max());
        }

        bool MainComponent::restoreWindowState(juce::ResizableWindow &window, const juce::String &state)
        {
            juce::BorderSize<int> frame;
            if (auto *peer = window.getPeer())
            {
                if (const auto frameSize = peer->getFrameSizeIfPresent())
                {
                    frame = *frameSize;
                }
            }
            const auto fitted = fitWindowStateToMinimum(state,
                frame,
                [](juce::Rectangle<int> outer)
                {
                    const auto *display = juce::Desktop::getInstance().getDisplays().getDisplayForRect(outer);
                    return display != nullptr ? display->userBounds.toNearestInt() : juce::Rectangle<int>{};
                });
            return fitted.isNotEmpty() && window.restoreWindowStateFromString(fitted);
        }

        juce::String MainComponent::fitWindowStateToMinimum(
            const juce::String &state, juce::BorderSize<int> frame, const std::function<juce::Rectangle<int>(juce::Rectangle<int>)> &userAreaFor)
        {
            // Read as ResizableWindow::restoreWindowStateFromString reads it: an optional "fs", then x y w h, then
            // whatever else, which is kept.
            juce::StringArray tokens;
            tokens.addTokens(state, false);
            tokens.removeEmptyStrings();
            tokens.trim();
            const int first = tokens[0].startsWithIgnoreCase("fs") ? 1 : 0;
            if (tokens.size() < first + 4)
            {
                return state;
            }
            // A coordinate no display could hold makes the state unusable, and the window is centred as for any
            // other. Checked on the text, before anything converts it: JUCE converts with atoi, which is undefined
            // for a value an int cannot hold (#243), and adding the frame to an extreme value would overflow, here
            // and in restoreWindowStateFromString, which adds it too (#242). Text that is not a number at all is
            // left to getIntValue, which reads it as JUCE does.
            constexpr std::int64_t beyondAnyDisplay{1'000'000};
            for (int i = first; i < first + 4; ++i)
            {
                const auto text = tokens[i].toStdString();
                // A plus sign as atoi reads it: only directly before a digit. "+-5" is 0 there, as here.
                const bool plus = text.size() > 1 && text[0] == '+' && text[1] >= '0' && text[1] <= '9';
                const auto number = std::string_view{text}.substr(plus ? 1 : 0);
                std::int64_t value{};
                const auto [end, ec] = std::from_chars(number.data(), number.data() + number.size(), value);
                if (ec == std::errc::result_out_of_range || (ec == std::errc{} && (value > beyondAnyDisplay || value < -beyondAnyDisplay)))
                {
                    return {};
                }
            }
            const juce::Rectangle<int> saved{
                tokens[first].getIntValue(), tokens[first + 1].getIntValue(), tokens[first + 2].getIntValue(), tokens[first + 3].getIntValue()};
            // An empty rectangle is refused by restoreWindowStateFromString before it adds anything, and one at the
            // minimum without its frame is at the minimum with it.
            if (saved.isEmpty() || (saved.getWidth() >= minimumWindowWidth && saved.getHeight() >= minimumWindowHeight))
            {
                return state;
            }
            // The state holds the area inside the native frame; the minimum, as the resize limit applies it, is the
            // size of the window with its frame, and that is what has to fit on the display.
            const auto savedOuter = frame.addedTo(saved);
            if (savedOuter.getWidth() >= minimumWindowWidth && savedOuter.getHeight() >= minimumWindowHeight)
            {
                return state;
            }

            // The display is chosen by the rectangle as saved: the grown one can overlap a neighbouring display more.
            // The window is moved, never shrunk, and only along a dimension that fits: one wider or taller than the
            // display keeps its position along it, as it was saved.
            auto outer = savedOuter.withSize(std::max(savedOuter.getWidth(), minimumWindowWidth), std::max(savedOuter.getHeight(), minimumWindowHeight));
            if (const auto area = userAreaFor(savedOuter); !area.isEmpty())
            {
                if (outer.getWidth() <= area.getWidth())
                {
                    outer.setX(std::clamp(outer.getX(), area.getX(), area.getRight() - outer.getWidth()));
                }
                if (outer.getHeight() <= area.getHeight())
                {
                    outer.setY(std::clamp(outer.getY(), area.getY(), area.getBottom() - outer.getHeight()));
                }
            }
            const auto fitted = frame.subtractedFrom(outer);
            tokens.set(first, juce::String{fitted.getX()});
            tokens.set(first + 1, juce::String{fitted.getY()});
            tokens.set(first + 2, juce::String{fitted.getWidth()});
            tokens.set(first + 3, juce::String{fitted.getHeight()});
            return tokens.joinIntoString(" ");
        }

        void MainComponent::paint(juce::Graphics &g)
        {
            // Optionally fill the main background if child components don't
            // cover everything or if there are gaps.
            const auto backgroundColour = getLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId);
            // spdlog::info("MainComponent::paint - juce::ResizableWindow::backgroundColourId colour: '#{}'", backgroundColour.toString().toStdString());
            g.fillAll(backgroundColour);

            // The first paint posts the audio device's opening, so that it runs once a frame of the window has been
            // drawn rather than before (#73).
            if (!m_audioDeviceOpenPosted)
            {
                m_audioDeviceOpenPosted = true;
                if (const auto sinceStart = millisecondsSinceProcessStart())
                {
                    spdlog::info("[Startup] The main window paints for the first time {} ms after the process started.", *sinceStart);
                }
                juce::MessageManager::callAsync(
                    [safe = juce::Component::SafePointer<MainComponent>{this}]()
                    {
                        if (safe != nullptr)
                        {
                            safe->openAudioDevice();
                        }
                    });
            }
        }

        // Method called by DividerComponent's mouseDrag
        void MainComponent::updateNavPanelWidthFromDrag(int originalNavPanelWidthAtDragStart, int dragDeltaX)
        {
            int newNavPanelWidth = originalNavPanelWidthAtDragStart + dragDeltaX;

            // Get the bounds of the area available for navPanel, divider, and
            // dataView auto bounds = getLocalBounds();
            /* int toolbarHeight = */ m_dynamicToolbar.getHeight();  // Assuming toolbar is visible and has a height
            /* int bottomPanelHeight = */ m_statusPanel.getHeight(); // Assuming panel is visible

            // Adjust bounds for toolbar and bottom panel if they are part of
            // MainComponent's layout If they are laid out *within*
            // MainComponent's getLocalBounds():
            // bounds.removeFromTop(toolbarHeight);
            // bounds.removeFromBottom(bottomPanelHeight);
            // For now, assume centralArea in resized() gives us the correct
            // reference width. We need the width of the area that the navPanel
            // and dataView share.

            // Let's use the same logic as in resized() to get the available
            // central width
            auto tempBounds = getLocalBounds();
            tempBounds.removeFromTop(m_dynamicToolbar.getHeight());
            tempBounds.removeFromBottom(m_statusPanel.getHeight());
            int availableWidthForSplitPanes = tempBounds.getWidth();

            // Apply constraints
            int minNavWidth = 100;  // Minimum width for navigation panel
            int minDataWidth = 200; // Minimum width for data view

            // Maximum navigation panel width is the total available space minus
            // divider and min data view width
            int maxNavWidth = availableWidthForSplitPanes - m_dividerThickness - minDataWidth;
            if (maxNavWidth < minNavWidth) // Handle case where window is too small
            {
                maxNavWidth = minNavWidth; // Allow nav panel to be its min,
                                           // data view might get squeezed
                if (availableWidthForSplitPanes - m_dividerThickness - minNavWidth < 0)
                { // Not even space for minNav and divider
                  // degenerate case, perhaps set navPanel to a very small fixed
                  // value or hide data view
                }
            }

            m_navPanelWidth = juce::jlimit(minNavWidth, maxNavWidth, newNavPanelWidth);

            resized(); // Trigger re-layout of all components with the new
                       // m_navPanelWidth
        }

        void MainComponent::resized()
        {
            // Track resize frequency
            static int resizeCallCount = 0;
            static auto lastReportTime = std::chrono::high_resolution_clock::now();
            resizeCallCount++;
            
            const auto startTime = std::chrono::high_resolution_clock::now();
            
            // Report frequency every second
            auto now = std::chrono::high_resolution_clock::now();
            auto timeSinceReport = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastReportTime);
            if (timeSinceReport.count() >= 1000)
            {
                spdlog::debug("MainComponent::resized called {} times in last second", resizeCallCount);
                resizeCallCount = 0;
                lastReportTime = now;
            }
            
            auto bounds = getLocalBounds();
            // Get actual heights after components are potentially laid out once
            int toolbarHeight = m_dynamicToolbar.isVisible() ? m_dynamicToolbar.getHeight() : 0;
            if (toolbarHeight == 0 && m_dynamicToolbar.isVisible())
                toolbarHeight = 40; // Default if not yet sized

            int bottomPanelHeight = m_statusPanel.isVisible() ? m_statusPanel.getPreferredHeight(bounds.getWidth()) : 0;

            m_dynamicToolbar.setBounds(bounds.removeFromTop(toolbarHeight));
            m_statusPanel.setBounds(bounds.removeFromBottom(bottomPanelHeight));

            // Handle visualizer placement if visible
            constexpr int visualizerHeight = 300; // Height for bottom placement
            constexpr int visualizerWidth = 400;  // Width for left/right placement

            if (m_visualizerVisible)
            {
                if (m_visualizerPlacement == config::VisualizerPlacement::Bottom)
                {
                    // Bottom: full width, fixed height, above status panel
                    auto visualizerArea = bounds.removeFromBottom(visualizerHeight);
                    m_visualizer.setBounds(visualizerArea);
                }
                // Left and Right are handled below in the central area layout
            }

            auto centralArea = bounds; // This is now the area for nav, divider, data (and possibly visualizer)

            // Handle Left and Right visualizer placements
            if (m_visualizerVisible)
            {
                if (m_visualizerPlacement == config::VisualizerPlacement::Left)
                {
                    // Left: visualizer on the left side, full height
                    auto visualizerArea = centralArea.removeFromLeft(visualizerWidth);
                    m_visualizer.setBounds(visualizerArea);
                }
                else if (m_visualizerPlacement == config::VisualizerPlacement::Right)
                {
                    // Right: visualizer on the right side, full height
                    auto visualizerArea = centralArea.removeFromRight(visualizerWidth);
                    m_visualizer.setBounds(visualizerArea);
                }
            }

            // Constraints are now mostly handled in
            // updateNavPanelWidthFromDrag, but resized() should still respect
            // them for initial layout or window resize.
            int minNavWidth = 100;
            int minDataWidth = 200;

            int currentNavWidth = m_navPanelWidth; // Use the member variable

            // Ensure nav panel width is valid given current centralArea width
            int maxNavWidthForCurrentSize = centralArea.getWidth() - m_dividerThickness - minDataWidth;
            if (maxNavWidthForCurrentSize < minNavWidth)
                maxNavWidthForCurrentSize = minNavWidth;

            currentNavWidth = juce::jlimit(minNavWidth, maxNavWidthForCurrentSize, currentNavWidth);
            if (currentNavWidth != m_navPanelWidth)
            { // If window resize forced a change
                m_navPanelWidth = currentNavWidth;
            }

            // Layout based on m_navPanelWidth (which might have been adjusted)
            m_navigationPanel.setBounds(centralArea.getX(), centralArea.getY(), m_navPanelWidth, centralArea.getHeight());

            m_verticalDivider.setBounds(centralArea.getX() + m_navPanelWidth, centralArea.getY(), m_dividerThickness, centralArea.getHeight());

            int dataViewX = centralArea.getX() + m_navPanelWidth + m_dividerThickness;
            int dataViewWidth = centralArea.getWidth() - m_navPanelWidth - m_dividerThickness;
            if (dataViewWidth < 0)
                dataViewWidth = 0; // Prevent negative width

            // m_currentMainViewComponent->setBounds(dataViewX, centralArea.getY(), dataViewWidth, centralArea.getHeight());
            m_dataViewComponent.setBounds(dataViewX, centralArea.getY(), dataViewWidth, centralArea.getHeight());
            
            const auto mixEditorStart = std::chrono::high_resolution_clock::now();
            m_mixEditorComponent.setBounds(dataViewX, centralArea.getY(), dataViewWidth, centralArea.getHeight());
            const auto mixEditorEnd = std::chrono::high_resolution_clock::now();
            
            const auto endTime = std::chrono::high_resolution_clock::now();
            const auto mixEditorDuration = std::chrono::duration_cast<std::chrono::microseconds>(mixEditorEnd - mixEditorStart);
            const auto totalDuration = std::chrono::duration_cast<std::chrono::microseconds>(endTime - startTime);
            
            spdlog::debug("MainComponent::resized Performance:");
            spdlog::debug("  MixEditor.setBounds: {} µs", mixEditorDuration.count());
            spdlog::debug("  Total: {} µs ({} ms)", totalDuration.count(), totalDuration.count() / 1000);
        }

        void MainComponent::adjustSplitterPosition([[maybe_unused]] int desiredNewNavPanelLeftEdge) // Or pass delta
        {
            // For Step 2:
            // int newNavPanelWidth = desiredNewNavPanelLeftEdge -
            // getLocalBounds().getX(); // Assuming centralArea starts at getX()
            // int centralX = m_dynamicToolbar.getBounds().getBottom(); // Y of
            // central area start int centralAreaXOffset =
            // m_navigationPanel.getBounds().getX(); // X where nav panel starts
            // newNavPanelWidth = desiredNewNavPanelLeftEdge -
            // centralAreaXOffset;

            // // Apply constraints
            // int minNavWidth = 100;
            // int minDataWidth = 200;
            // auto centralAreaWidth = getLocalBounds().getWidth(); //
            // Simplified, assuming no side margins for centralArea if
            // (m_dynamicToolbar.isVisible()) centralAreaWidth = getWidth(); //
            // Use full component width as reference for central area calc

            // int maxNavWidth = centralAreaWidth - m_dividerThickness -
            // minDataWidth; if (maxNavWidth < minNavWidth) maxNavWidth =
            // minNavWidth;

            // m_navPanelWidth = juce::jlimit(minNavWidth, maxNavWidth,
            // newNavPanelWidth); resized(); // Trigger re-layout
        }

        // --- juce::AudioAppComponent Overrides ---
        void MainComponent::prepareToPlay(int samplesPerBlockExpected, double sampleRate)
        {
            // Log device information when prepareToPlay is called
            if (auto* currentDevice = deviceManager.getCurrentAudioDevice())
            {
                const auto deviceName = currentDevice->getName();
                spdlog::info("PrepareToPlay called - Device: {}, Sample Rate: {}, Block Size: {}", 
                            deviceName.toStdString(), sampleRate, samplesPerBlockExpected);
                
                m_statusPanel.getStatusBar().postMessage(
                    "Audio device: " + deviceName + juce::String::formatted(" (%.0f Hz)", sampleRate),
                    false);
            }
            else
            {
                spdlog::info("PrepareToPlay called - Sample Rate: {}, Block Size: {}", 
                            sampleRate, samplesPerBlockExpected);
                m_statusPanel.getStatusBar().postMessage("Audio device prepared.", false);
            }
            
            m_playbackController.prepareToPlay(samplesPerBlockExpected, sampleRate);
        }

        void MainComponent::getNextAudioBlock(const juce::AudioSourceChannelInfo &bufferToFill)
        {
            m_playbackController.getNextAudioBlock(bufferToFill);
            m_playbackController.processAudioBlock(*bufferToFill.buffer);
        }

        void MainComponent::releaseResources()
        {
            m_playbackController.releaseResources();
            m_statusPanel.getStatusBar().postMessage("Audio resources released.", false);
        }
        
        void MainComponent::checkAndUpdateAudioDevice()
        {
            // Check if the current audio device setup needs updating
            auto currentSetup = deviceManager.getAudioDeviceSetup();
            
            // Get the current default output device
            auto* deviceType = deviceManager.getCurrentDeviceTypeObject();
            if (deviceType)
            {
                const auto defaultOutputDevice = deviceType->getDefaultDeviceIndex(false);
                const auto deviceNames = deviceType->getDeviceNames(false);
                
                if (defaultOutputDevice >= 0 && defaultOutputDevice < deviceNames.size())
                {
                    const auto defaultDeviceName = deviceNames[defaultOutputDevice];
                    
                    // Check if we need to switch to the default device
                    if (currentSetup.outputDeviceName != defaultDeviceName)
                    {
                        spdlog::info("Switching to default audio device: {} (was: {})", 
                                    defaultDeviceName.toStdString(),
                                    currentSetup.outputDeviceName.toStdString());
                        
                        // Update to use the default device
                        currentSetup.outputDeviceName = defaultDeviceName;
                        currentSetup.useDefaultOutputChannels = true;
                        
                        // Apply the new setup
                        auto result = deviceManager.setAudioDeviceSetup(currentSetup, true);
                        if (result.isEmpty())
                        {
                            m_statusPanel.getStatusBar().postMessage(
                                "Switched to: " + defaultDeviceName,
                                false);
                        }
                        else
                        {
                            spdlog::error("Failed to switch audio device: {}", result.toStdString());
                        }
                    }
                }
            }
        }

        // --- juce::Timer Override ---
        void MainComponent::timerCallback()
        {
            // Tick the timer multiplexer at 60Hz
            m_timerMultiplexer.tick();

            // Plugin faults are recorded on the audio thread and logged here, because logging there
            // means an allocation, a sink mutex and an fflush inside the callback. This timer runs
            // whenever the window does, which is whenever there is playback to fault during.
            audio::theMasterPluginChain.reportPendingFaults();

            // Check for audio device changes periodically (every ~1 second at 60Hz)
            static int deviceCheckCounter = 0;
            if (++deviceCheckCounter >= 60)
            {
                deviceCheckCounter = 0;
                
                // Only check if we're playing
                if (m_playbackController.isPlaying())
                {
                    checkAndUpdateAudioDevice();
                }
            }
        }

        // --- juce::ChangeListener Override ---
        void MainComponent::changeListenerCallback(juce::ChangeBroadcaster *source)
        {
            if (source == &m_playbackController.getTransportSource())
            {
                // Check if the track has finished playing
                if (!m_playbackController.getTransportSource().isPlaying() && m_playbackController.getState() == PlaybackController::PlayerState::TrackPlaying)
                {
                    // Track just ended - auto-advance to next track
                    spdlog::info("[MainComponent] Track ended, auto-advancing to next");
                    playNextTrack();
                }
            }
            else if (source == &deviceManager)
            {
                // Audio device has changed
                spdlog::info("[MainComponent] Audio device change detected");
                
                // The AudioAppComponent will automatically handle the device switch,
                // but we can add any additional handling here if needed
                
                if (auto* currentDevice = deviceManager.getCurrentAudioDevice())
                {
                    const auto deviceName = currentDevice->getName();
                    spdlog::info("Switched to audio device: {}", deviceName.toStdString());
                    m_statusPanel.getStatusBar().postMessage(
                        "Audio device: " + deviceName,
                        false);
                }
            }
            // else if (source == &m_playbackController) { /* Handle other
            // general PlaybackController changes */ }
        }

        // --- UI State Synchronization ---
        void MainComponent::syncPlaybackUIToControllerState()
        {
            // No longer needed - EnhancedPlayerComponent handles UI updates via its timer
        }

        // --- Handler Method Stubs / Basic Logic ---
        void MainComponent::handleNodeSelection(
            INavigationNode *selectedNode, bool forceDisplaySwitch, bool syncNavigationTree) // selectedNode is retained by caller (NavPanel)
        {
            const auto start{std::chrono::high_resolution_clock::now()};
            const auto currentViewType{m_currentMainView};
            if (forceDisplaySwitch)
            {
                // don't change node:
                assert(selectedNode == nullptr);
            }
            else
            {
                if (m_currentNode == selectedNode)
                {
                    if (selectedNode)
                        selectedNode->release(REFCOUNT_DEBUG_ARGS); // Release the new one if it's same as old
                    return;
                }

                if (m_currentNode)
                {
                    m_currentNode->dataNoLongerShowing();
                    m_currentNode->release(REFCOUNT_DEBUG_ARGS);
                }
                m_currentNode = selectedNode; // Takes ownership of the retained selectedNode

                // Sync the navigation tree if requested (e.g., when navigating from data view)
                if (syncNavigationTree && selectedNode)
                {
                    spdlog::info("Syncing navigation tree to node: {}", selectedNode->getName());
                    m_navigationPanel.selectNode(selectedNode);
                }
            }

            if (m_currentNode)
            {
                const auto newViewType{determineMainViewType(m_currentNode)};
                if (currentViewType != newViewType)
                {
                    m_mixEditorComponent.unloadMix(); // Clear previous mix data
                    m_currentMainViewComponent->setVisible(false);
                    if (newViewType == MainViewType::MixEditor)
                    {
                        m_currentMainViewComponent = &m_mixEditorComponent;
                        m_currentMainView = MainViewType::MixEditor;
                        m_mixEditorComponent.setVisible(true);
                        // Hide the bottom-bar waveform: in the mix editor it would show whatever track the
                        // standalone player last loaded, which is rarely the track being edited or played
                        // back from the mix — confusing rather than informative.
                        m_enhancedPlayer.setWaveformVisible(false);
                        // The strip the waveform vacated is where the genre cloud goes.
                        m_statusPanel.setGenreCloudVisible(true);
                        resized();
                    }
                    else
                    {
                        m_currentMainViewComponent = &m_dataViewComponent;
                        m_currentMainView = MainViewType::DataView;
                        m_dataViewComponent.setVisible(true);
                        // Arriving in DataView from a different view (typically MixEditor): any preserved row selection
                        // is stale, because the node's tracks may have changed while we were away (e.g. a working set
                        // loses tracks after mix export). Row indices would otherwise highlight different songs.
                        m_dataViewComponent.clearSelection();
                        m_enhancedPlayer.setWaveformVisible(true);
                        m_statusPanel.setGenreCloudVisible(false);
                        resized();
                    }
                }

                // we should use a function to crate a string path here.
                const auto path{getNodePath(m_currentNode)};

                m_currentNode->prepareToShowData();
                m_dynamicToolbar.setCurrentNode(m_currentNode); // Toolbar updates its actions

                // Apply current global filter to the new node
                // Get the current filter text from the toolbar
                const auto currentFilterText = m_dynamicToolbar.getFilterText();
                std::vector<std::string> searchTerms;
                if (!currentFilterText.isEmpty())
                {
                    searchTerms.push_back(currentFilterText.toStdString());
                }
                // Always set search terms (even if empty) to clear any previous filter on the node
                const bool searched = m_currentNode->setSearchTerms(searchTerms);
                // The tree's shading follows the filter here too, not only when it is typed (#200). A node whose
                // search failed still holds the folders of its previous terms, so it hands on none.
                theTrackLibrary.setFolderFilter(searchTerms, searched ? m_currentNode->getFoldersMatchingSearch() : nullptr);
                m_navigationPanel.getTreeView().repaint();

                if (m_currentMainView == MainViewType::MixEditor)
                {
                    m_mixEditorComponent.loadMix(static_cast<MixNode *>(m_currentNode)); // Load the mix data

                    // MixEditorComponent now uses PlaybackController directly - no callbacks needed
                }
                else
                {
                    m_dataViewComponent.setCurrentNode(m_currentNode); // DataView updates its content source
                    m_dataViewComponent.refreshView();                 // Tell DataView to redraw
                }
                updateTrackCountStatus();
            }
            else
            {
                m_dynamicToolbar.setCurrentNode(nullptr);
                if (m_currentMainView == MainViewType::MixEditor)
                {
                    // in MixEditor view, there is no "current node" concept, so we can ignore this.
                }
                else
                {
                    m_dataViewComponent.setCurrentNode(nullptr);
                    m_dataViewComponent.refreshView();
                }
                updateTrackCountStatus();
            }
            // UI will update via timer in EnhancedPlayerComponent // Update play button enable
            // state
            const auto end{std::chrono::high_resolution_clock::now()};
            const auto duration{std::chrono::duration_cast<std::chrono::milliseconds>(end - start)};
            spdlog::info("MainComponent::handleNodeSelection took {} ms", duration.count());
        }

        void MainComponent::removeTrackFromMix(TrackId trackId)
        {
            if (!m_currentNode)
                return;

            MixId mixId = m_currentNode->getUniqueId();
            spdlog::info("Soft-deleting track {} from mix {}", trackId, mixId);

            auto *mixManager = &theTrackLibrary.getMixManager();
            if (mixManager->removeTrackFromMix(mixId, trackId))
            {
                m_statusPanel.getStatusBar().postMessage("Track removed from mix.", false);
                // Refresh the mix editor to show the change
                m_mixEditorComponent.loadMix(static_cast<MixNode *>(m_currentNode));
            }
            else
            {
                m_statusPanel.getStatusBar().postMessage("Failed to remove track from mix.", true);
                spdlog::error("Failed to soft-delete track {} from mix {}", trackId, mixId);
            }
        }

        void MainComponent::seekToTimelinePosition(double timePosition)
        {
            spdlog::info("seekToTimelinePosition called with time: {:.2f}", timePosition);
            spdlog::info("Current playback state: {}", static_cast<int>(m_playbackController.getState()));

            if (m_playbackController.isPlaying())
            {
                spdlog::info("Something is playing - switching to clicked track position");

                // We need to figure out which track was clicked and play that
                // For now, let's get the selected track and play it from the position
                auto &timeline = m_mixEditorComponent.getTimeline(); // You'll need to add this getter
                if (timeline.getSelectedTrack())
                {
                    // Play the selected track from the clicked position
                    timeline.playSelectedTrackFromPosition(timePosition);
                }
                else
                {
                    // Fallback: just seek within current track
                    m_playbackController.seek(timePosition);
                }
            }
            else
            {
                spdlog::info("Nothing playing - just updating visual position (no playback change)");
                // Just update the visual position - no playback starts
                m_statusPanel.getStatusBar().postMessage("Position set to " + juce::String(timePosition, 1) + "s", false);
            }
        }

        void MainComponent::handleFilterChange(const juce::String &newFilterText)
        {
            if (m_currentNode)
            {
                // For FTS5, we pass the entire search string as a single term.
                // The FTS engine will handle parsing quotes, AND/OR logic, etc.
                std::vector<std::string> searchTerms;
                if (!newFilterText.isEmpty())
                {
                    searchTerms.push_back(newFilterText.toStdString());
                }

                // The nodes of the Folders view keep the set of folders that hold a match; no other node does.
                // setSearchTerms() has just computed it, so it is handed on and not asked for a second time (#148).
                // Any other node, or a search that failed, clears shading made for other terms (#200).
                const bool searched = m_currentNode->setSearchTerms(searchTerms);
                theTrackLibrary.setFolderFilter(searchTerms, searched ? m_currentNode->getFoldersMatchingSearch() : nullptr);
                m_navigationPanel.getTreeView().repaint();
                if (searched)
                {
                    if (m_currentMainView == MainViewType::MixEditor)
                    {
                        // mix editor doesn't support filtering, so nothing to see here
                    }
                    else
                    {
                        m_dataViewComponent.refreshView(); // Tell DataView data has changed due to filter
                        updateTrackCountStatus();
                    }
                }
            }
        }

        void MainComponent::onShowMixEditor()
        {
            lastKnownViewTypeForMixes = MainViewType::MixEditor;
            handleNodeSelection(nullptr, true);
        }

        void MainComponent::onShowTrackEditor()
        {
            lastKnownViewTypeForMixes = MainViewType::DataView;
            handleNodeSelection(nullptr, true);
        }

    } // namespace ui
} // namespace jucyaudio
