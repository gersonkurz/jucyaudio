#include <Config/toml_backend.h>
#include <UI/MainComponent.h>
#include <UI/Settings.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/spdlog.h>
#include <Database/Sqlite/SqliteTrackDatabase.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteTransaction.h>
#include <Utils/AssortedUtils.h>
#include <UI/SplashScreenComponent.h>
#include <Database/DatabaseBackupManager.h>
#include <Audio/Plugins/PluginManagerService.h>
#include <Audio/Plugins/PluginChain.h>
#include <Audio/Plugins/MasterPluginChainPersistence.h>
#include <UI/Plugins/PluginWindow.h>
#include <UI/SingletonDialog.h>
#include <UI/TaskDialog.h>
#include <Tests/MixDurationRepair.h>
#include <Tests/MixRecoveryBackfill.h>
#include <Tests/SelfTests.h>
#include <filesystem>
#include <fstream>
#include <tuple>
#include <unordered_map>
#include <functional>
#include <optional>
#include <stdexcept>
#include <cstdlib>
#include <string>
#include <vector>
#include "Utils/LoggingUtils.h"

namespace jucyaudio
{
    namespace ui
    {
        std::string g_strConfigFilename;

        //
        // ==============================================================================
        class jucyaudioApplication : public juce::JUCEApplication, private juce::Timer
        {
            class MainComponent;

        public:
            //==============================================================================
            jucyaudioApplication()
            {
            }

            const juce::String getApplicationName() override //-V839
            {
                return PROJECT_NAME;
            }

            const juce::String getApplicationVersion() override //-V839
            {
                return PROJECT_VERSION;
            }

            bool moreThanOneInstanceAllowed() override
            {
                return true;
            }

            juce::ApplicationCommandManager &getGlobalCommandManager()
            {
                return commandManager;
            }

            void shutdown() override
            {
                // Before anything is torn down, and before mainWindow goes: asking a destroyed
                // window where it was is too late.
                //
                // Only on a clean exit. A crash or a kill loses the last move, which is the trade
                // for not rewriting the config file on every drag.
                if (mainWindow != nullptr)
                {
                    config::theSettings.uiSettings.windowState.set(mainWindow->getWindowStateAsString().toStdString());
                    config::TomlBackend backend{g_strConfigFilename};
                    config::theSettings.save(backend);
                }

                // Before the main window: a task still running in its dialog borrows from components the
                // main window owns, and this is what waits for its worker (#196).
                TaskDialog::closeAll();
                // The album pass writes to the database, which outlives this object only until static
                // destruction. It takes about a second on a large library, so waiting is cheaper than
                // making it cancellable.
                theTrackLibrary.waitForAlbumDiscovery();
                SingletonComponentDialog::closeDialog("MasterEffects");
                PluginWindow::closeAllWindows();
                audio::theMasterPluginChain.clear();
                mainWindow = nullptr;
            }

            //==============================================================================
            void systemRequestedQuit() override
            {
                // This is called when the app is being asked to quit: you can ignore this
                // request and let the app carry on running, or call quit() to allow the app to close.
                quit();
            }

            void anotherInstanceStarted([[maybe_unused]] const juce::String &commandLine) override
            {
                // When another instance of the app is launched while this one is running,
                // this method is invoked, and the commandLine parameter tells you what
                // the other instance's command-line arguments were.
            }

            juce::LookAndFeel_V4 m_lookAndFeel; // Custom LookAndFeel for the app

            //==============================================================================
            /*
                This class implements the desktop window that contains an instance of
                our MainComponent class.
            */
            class MainWindow : public juce::DocumentWindow
            { // Or whatever your main window class is
            public:
                MainWindow(const juce::String &name, juce::ApplicationCommandManager &commandManager, juce::LookAndFeel_V4 &lookAndFeel)
                    : DocumentWindow(name, lookAndFeel.findColour(ResizableWindow::backgroundColourId), DocumentWindow::allButtons)
                {
                    // Start with window hidden and small
                    setVisible(false); //-V1053
                    setSize(1, 1);
                    setTopLeftPosition(-100, -100); // Position off-screen
                    
                    setUsingNativeTitleBar(true);
                    theThemeManager.applyCurrentTheme(lookAndFeel, this);
                    m_pMainComponent = new jucyaudio::ui::MainComponent{commandManager}; // Create MainComponent
                    setContentOwned(m_pMainComponent, true);                             // Set as content
                    setMenuBar(m_pMainComponent);
                    theThemeManager.applyCurrentTheme(lookAndFeel, getMenuBarComponent());
                    // Apply theme to MainComponent after creation so all child components get the accent color
                    theThemeManager.applyCurrentTheme(lookAndFeel, m_pMainComponent);
                    setResizable(true, true);
                    jucyaudio::ui::MainComponent::applyMinimumWindowSize(*this); // #176

                    // Don't center or show yet - wait for explicit show
                    // centreWithSize(getWidth(), getHeight());
                    // setVisible(true);
                }

                auto getMainComponent() const
                {
                    return m_pMainComponent;
                }

                void closeButtonPressed() override
                {
                    JUCEApplication::getInstance()->systemRequestedQuit();
                }

            private:
                jucyaudio::ui::MainComponent *m_pMainComponent;
                juce::TooltipWindow m_tooltipWindow{this, 700}; // 700ms delay before showing
                JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MainWindow)
            };

            std::filesystem::path getThemesDirectoryPath() const
            {
                // This gets the directory containing the executable or the .app bundle
                auto appFile = juce::File::getSpecialLocation(juce::File::currentApplicationFile);

                juce::File themesDir;
#if JUCE_MAC
                // On macOS, it's in Contents/Resources inside the bundle
                themesDir = appFile.getChildFile("Contents").getChildFile("Resources").getChildFile("themes");
#elif JUCE_WINDOWS
                // On Windows, we placed it next to the executable's directory
                themesDir = appFile.getSiblingFile("themes");
#else
                // Linux fallback
                themesDir = appFile.getSiblingFile("themes");
#endif

                return themesDir.getFullPathName().toStdString();
            }

            //==============================================================================
            void initialise([[maybe_unused]] const juce::String &commandLine) override
            {
                // First: from here on every narrow string is UTF-8. The config root and file name below are made into
                // strings and read back later, and on Windows a string made before the switch is in the ANSI code page
                // and does not read back as the same path after it (#213). Logged once logging is set up.
                const auto localeError = setGlobalLocale("en_US.UTF-8");
                initializeConfigRoot();
                setupLogging();

                const auto arguments = juce::StringArray::fromTokens(commandLine, true);
                if (!utf8LocaleUsable(localeError))
                {
                    // Before anything reads the library. quit() needs a running message loop, so it is called from
                    // the message box's callback, or for a headless run, which shows nothing, from a posted call.
                    setApplicationReturnValue(1);
                    if (arguments.contains(kSelfTestScanFlag) || arguments.contains(kBackfillFlag) || arguments.contains(kBackfillPartialFlag) ||
                        arguments.contains(kDurationRepairFlag))
                    {
                        juce::MessageManager::callAsync(
                            []()
                            {
                                quit();
                            });
                    }
                    else
                    {
                        const juce::String message{"JucyAudio needs Windows 10 version 1803 or later.\n\nThis system cannot provide the "
                                                   "UTF-8 locale that the file names in the library are read in."};
                        juce::NativeMessageBox::showForOptionsAsync(
                            juce::MessageBoxOptions::makeOptionsOk(juce::MessageBoxIconType::WarningIcon, getApplicationName(), message),
                            [](int)
                            {
                                quit();
                            });
                    }
                    return;
                }
                generateSampleConfigIfNeeded();

                // Headless self test: no splash, no main window, no plugin scan. Deferred to the timer
                // like the normal startup path, because quit() needs a message loop that is running.
                // Matched as a whole argument: this mode writes to the database and moves files about,
                // so it must not switch on because some other argument happens to contain the text.
                if (arguments.contains(kSelfTestScanFlag))
                {
                    spdlog::info("Command line requested {}; starting headless.", kSelfTestScanFlag);
                    m_selfTestRequested = true;
                    m_initPhase = 1;
                    startTimer(50);
                    return;
                }

                // The backfill runs against the real library, unlike the self tests. Same deferral for
                // the same reason: quit() needs a message loop.
                if (arguments.contains(kBackfillFlag) || arguments.contains(kBackfillPartialFlag))
                {
                    // The partial form records what survives of a mix that has already lost rows.
                    // Its own flag rather than an option on the first, because it writes records
                    // that promise less than every other record in the table, and asking for that
                    // should look different from asking for the ordinary run.
                    m_backfillAllowsPartial = arguments.contains(kBackfillPartialFlag);
                    spdlog::info("Command line requested {}; starting headless.",
                        m_backfillAllowsPartial ? kBackfillPartialFlag : kBackfillFlag);
                    m_backfillRequested = true;
                    m_initPhase = 1;
                    startTimer(50);
                    return;
                }

                // Also against the real library, and for the same reasons handled the same way.
                if (arguments.contains(kDurationRepairFlag))
                {
                    spdlog::info("Command line requested {}; starting headless.", kDurationRepairFlag);
                    m_durationRepairRequested = true;
                    m_initPhase = 1;
                    startTimer(50);
                    return;
                }

                spdlog::info("Creating splash screen...");

                // Create splash screen
                splashScreen = std::make_unique<JucyAudioSplashScreen>();
                splashScreen->setAlwaysOnTop(true);
                splashScreen->addToDesktop(juce::ComponentPeer::windowHasDropShadow);
                splashScreen->setVisible(true);
                splashScreen->toFront(true);

                spdlog::info("Splash screen created, visible: {}, bounds: {},{},{},{}",
                    splashScreen->isVisible(),
                    splashScreen->getX(), splashScreen->getY(),
                    splashScreen->getWidth(), splashScreen->getHeight());

                // NOTE: Removed runDispatchLoopUntil - it causes beachball on macOS
                // The splash will be drawn when the event loop runs after initialise() returns

                // Start a one-shot timer for deferred initialization
                m_initPhase = 1;
                startTimer(50);  // Slightly longer delay to ensure splash is rendered
            }

            void timerCallback() override
            {
                spdlog::info("Begin timerCallback");
                stopTimer();

                if (m_selfTestRequested)
                {
                    runSelfTestAndQuit();
                    return;
                }

                if (m_backfillRequested)
                {
                    runBackfillAndQuit();
                    return;
                }

                if (m_durationRepairRequested)
                {
                    runDurationRepairAndQuit();
                    return;
                }

                // Load settings first to get backup configuration
                config::TomlBackend backend{g_strConfigFilename};
                config::theSettings.load(backend);

                audio::thePluginManagerService.initialize(m_configRoot);

                const auto dbPath = resolveDatabasePath();

                // Perform database backup check before the database is opened
                {
                    database::DatabaseBackupManager backupManager;
                    // dryRunPruning is the inverse of enablePruning setting
                    const bool dryRunPruning = !config::theSettings.backupSettings.enablePruning.get();
                    backupManager.performBackupCheck(config::theSettings, dbPath, false, dryRunPruning);
                }

                theThemeManager.initialize(getThemesDirectoryPath(), config::theSettings.uiSettings.theme.get());
                
                if (theTrackLibrary.initialise(dbPath))
                {
                    spdlog::info("TrackLibrary initialised successfully");
                    audio::MasterPluginChainPersistence::loadFromDatabase();
                }
                else
                {
                    spdlog::error("TrackLibrary FAILED to initialise: {}", theTrackLibrary.getLastError());
                }
                
                // Create main window but DON'T add to desktop yet
                spdlog::info("Creating main window...");
                juce::String windowTitle = getApplicationName() + " " + getApplicationVersion();
                mainWindow = std::make_unique<MainWindow>(windowTitle, commandManager, m_lookAndFeel);
                
                if (auto *mainComp = mainWindow->getMainComponent())
                {
                    commandManager.registerAllCommandsForTarget(mainComp);
                }

                // Where it was last time, or centred on first run. restoreWindowStateFromString
                // returns false for a string it cannot use - an empty setting, a truncated one, a
                // zero-sized rectangle - so a damaged config gives a centred window rather than an
                // unusable one. A window saved on a monitor that is no longer attached is pulled
                // back onto a real display by JUCE, not by us.
                const auto savedWindowState{config::theSettings.uiSettings.windowState.get()};
                if (savedWindowState.empty() || !mainWindow->restoreWindowStateFromString(savedWindowState))
                {
                    mainWindow->centreWithSize(1200, 800);
                }

                // Now switch windows
                spdlog::info("Switching from splash to main...");
                splashScreen->setVisible(false);
                mainWindow->setVisible(true);
                mainWindow->toFront(true);

#if JUCE_WINDOWS
                if (auto* peer = mainWindow->getPeer())
                {
                    const auto engines = peer->getAvailableRenderingEngines();
                    spdlog::info("Available rendering engines: {}", engines.joinIntoString(", ").toStdString());

                    const int32_t rendererIndex = 1;
                    spdlog::info("Applying renderer override JUCYAUDIO_RENDERER={} ({})",
                                    rendererIndex,
                                    engines[rendererIndex].toStdString());
                    peer->setCurrentRenderingEngine(rendererIndex);
                }
#endif

                // The main component's first paint opens the audio device (#73). This is for a window that cannot
                // paint, because it is not showing or is minimised; a window that shows is left to its first paint,
                // however late it comes. A second call does nothing.
                if (auto *mainComp = mainWindow->getMainComponent())
                {
                    juce::Timer::callAfterDelay(1000,
                        [safe = juce::Component::SafePointer<jucyaudio::ui::MainComponent>{mainComp}]()
                        {
                            if (safe == nullptr)
                            {
                                return;
                            }
                            const auto *peer = safe->getPeer();
                            if (!safe->isShowing() || peer == nullptr || peer->isMinimised())
                            {
                                safe->openAudioDevice();
                            }
                        });
                }

                splashScreen = nullptr;
                spdlog::info("Initialization complete");
                if (const auto sinceStart = millisecondsSinceProcessStart())
                {
                    spdlog::info("[Startup] The main window is up {} ms after the process started.", *sinceStart);
                }

                // After the window, not before it: the pass reads every track, and the folder tree does
                // not need it (#73). It holds the database mutex while it runs, so a view that reads the
                // database in that second waits for it.
                theTrackLibrary.startAlbumDiscovery();
            }
        private:
            std::filesystem::path m_configRoot;  // Cached config root path
            bool m_selfTestRequested = false;
            bool m_backfillRequested = false;
            bool m_backfillAllowsPartial = false;
            bool m_durationRepairRequested = false;

            static constexpr const char *kSelfTestScanFlag = "--selftest-scan";
            static constexpr const char *kBackfillFlag = "--export-mix-recovery";
            static constexpr const char *kBackfillPartialFlag = "--export-mix-recovery-partial";
            static constexpr const char *kDurationRepairFlag = "--repair-mix-durations";

            /// @brief Opens the database, runs the scan self test, and ends the process with its result.
            /// Deliberately skips the plugin manager, the backup check and the theme manager: none of
            /// them is under test, and the backup check in particular has no business running against a
            /// scratch database that is about to be scribbled on.
            /// @brief Where the database lives: the configured path if there is one, else the default
            /// name under the config root.
            ///
            /// Extracted again. It was inlined when the self test stopped using it and left a helper with
            /// one caller; the backfill genuinely has to open the same database normal startup does, so
            /// there are two again - and two copies of this would be two chances to disagree about which
            /// file is the library.
            std::filesystem::path resolveDatabasePath() const
            {
                const auto &configuredDbFilename = config::theSettings.database.filename.get();
                if (!configuredDbFilename.empty())
                {
                    // Expand environment variables in configured path
                    const auto dbPath = expandPath(configuredDbFilename);
                    spdlog::info("Using configured database path: {}", pathToString(dbPath));
                    return dbPath;
                }

                // Default database filename in config root
                const auto dbPath = m_configRoot / "jucyaudio.db";
                spdlog::info("Using default database path: {}", pathToString(dbPath));
                return dbPath;
            }

            /// @brief Records every mix that has no recovery data yet, then ends the process.
            ///
            /// Unlike the self test this opens the configured database - the real library, which is the
            /// whole point. So it takes a backup first and refuses to continue without a confirmed one:
            /// opening a database is not a read-only act, it can run a schema migration, and doing that
            /// to a multi-gigabyte library on the strength of a backup nobody checked is not a trade
            /// worth making quietly.
            void runBackfillAndQuit()
            {
                const auto dbPath = resolveDatabasePath();

                int result = 1;

                // Forced, because the schedule is beside the point here: what matters is that a good copy
                // exists before this touches anything, not whether one happens to be recent enough.
                database::DatabaseBackupManager backupManager;
                // Pruning deliberately off. This backup exists so the state before the backfill can be
                // examined afterwards if the results are ever questioned - and pruning to the retention
                // limit could delete exactly the older snapshots that question would need. Housekeeping
                // is not this command's business.
                const auto backup = backupManager.performBackupCheck(config::theSettings, dbPath, false, true, true);

                if (!backup.succeeded)
                {
                    spdlog::error("[Backfill] Refusing to continue: the backup did not succeed. {}",
                        backup.errorMessage.empty() ? "No reason was reported." : backup.errorMessage);
                }
                else
                {
                    spdlog::info("[Backfill] Backed up to {} before opening the library.", pathToString(backup.backupFile));
                    if (!backup.warningMessage.empty())
                    {
                        spdlog::warn("[Backfill] {}", backup.warningMessage);
                    }

                    if (theTrackLibrary.initialise(dbPath))
                    {
                        result = tests::runMixRecoveryBackfill(m_configRoot,
                            m_backfillAllowsPartial ? database::RecoveryCaptureMode::AllowIncomplete
                                                    : database::RecoveryCaptureMode::IntactOnly);
                    }
                    else
                    {
                        spdlog::error("[Backfill] TrackLibrary FAILED to initialise: {}", theTrackLibrary.getLastError());
                    }
                }

                spdlog::info("[Backfill] Exiting with code {}.", result);
                setApplicationReturnValue(result);
                quit();
            }

            /// @brief Recomputes every mix's stored length, then ends the process.
            ///
            /// Same shape as runBackfillAndQuit, and for the same reason: this opens the real
            /// library and writes to it, so it takes a forced backup first and refuses to continue
            /// without a confirmed one. Pruning stays off - the point of the backup is that the
            /// state before the repair can still be examined afterwards, and pruning could delete
            /// exactly the snapshot that would be needed.
            void runDurationRepairAndQuit()
            {
                const auto dbPath = resolveDatabasePath();

                int result = 1;

                database::DatabaseBackupManager backupManager;
                const auto backup = backupManager.performBackupCheck(config::theSettings, dbPath, false, true, true);

                if (!backup.succeeded)
                {
                    spdlog::error("[DurationRepair] Refusing to continue: the backup did not succeed. {}",
                        backup.errorMessage.empty() ? "No reason was reported." : backup.errorMessage);
                }
                else
                {
                    spdlog::info("[DurationRepair] Backed up to {} before opening the library.", pathToString(backup.backupFile));
                    if (!backup.warningMessage.empty())
                    {
                        spdlog::warn("[DurationRepair] {}", backup.warningMessage);
                    }

                    if (theTrackLibrary.initialise(dbPath))
                    {
                        result = tests::runMixDurationRepair(m_configRoot);
                    }
                    else
                    {
                        spdlog::error("[DurationRepair] TrackLibrary FAILED to initialise: {}", theTrackLibrary.getLastError());
                    }
                }

                spdlog::info("[DurationRepair] Exiting with code {}.", result);
                setApplicationReturnValue(result);
                quit();
            }

            void runSelfTestAndQuit()
            {
                // Settings are already loaded by setupLogging(); nothing here needs them again. Note what
                // is deliberately absent: the configured database path is never consulted, because it may
                // name the real library and opening a database is not a read-only act - it can run schema
                // migrations. The self test decides its own location, and refuses to run without one.
                std::filesystem::path selfTestRoot;
                std::filesystem::path databasePath;
                const auto refusal = tests::prepareSelfTestEnvironment(selfTestRoot, databasePath);

                int result = 1;
                if (!refusal.empty())
                {
                    spdlog::error("[SelfTest] Refusing to run: {}", refusal);
                }
                else if (theTrackLibrary.initialise(databasePath))
                {
                    // In this order. Each suite is named after its results file, except "scan", whose file is
                    // selftest-results.txt.
                    const std::vector<std::pair<std::string, std::function<int()>>> suites{
                        {"scan",
                            [&]
                            {
                                return tests::runScanSelfTest(selfTestRoot, databasePath);
                            }},
                        {"mixrecovery",
                            [&]
                            {
                                return tests::runMixRecoverySelfTest(selfTestRoot, databasePath);
                            }},
                        {"backup",
                            [&]
                            {
                                return tests::runBackupSelfTest(selfTestRoot);
                            }},
                        {"migration",
                            [&]
                            {
                                return tests::runMigrationSelfTest(selfTestRoot);
                            }},
                        {"timeline",
                            [&]
                            {
                                return tests::runTimelineSelfTest(selfTestRoot, databasePath);
                            }},
                        {"foldercache",
                            [&]
                            {
                                return tests::runFolderCacheSelfTest(selfTestRoot);
                            }},
                        {"transaction",
                            [&]
                            {
                                return tests::runTransactionSelfTest(selfTestRoot);
                            }},
                        {"audioformat",
                            [&]
                            {
                                return tests::runAudioFormatSelfTest(selfTestRoot);
                            }},
                        {"wsorder",
                            [&]
                            {
                                return tests::runWorkingSetOrderSelfTest(selfTestRoot, databasePath);
                            }},
                        {"bpmskip",
                            [&]
                            {
                                return tests::runBpmSkipReportSelfTest(selfTestRoot, databasePath);
                            }},
                    };

                    // JUCYAUDIO_SELFTEST_SUITES names the suites to run, separated by commas; unset or empty
                    // means all of them. A value that names no suite, or names one that does not exist, fails
                    // the run before anything is run: a typing mistake must not come back as a self test that
                    // ran nothing, or everything, and passed.
                    const auto requested = juce::SystemStats::getEnvironmentVariable("JUCYAUDIO_SELFTEST_SUITES", {});
                    auto selected = juce::StringArray::fromTokens(requested, ",", "");
                    selected.trim();
                    selected.removeEmptyStrings();
                    juce::StringArray unknown;
                    for (const auto &name : selected)
                    {
                        if (std::ranges::none_of(suites,
                                [&name](const auto &suite)
                                {
                                    return name == juce::String{suite.first};
                                }))
                        {
                            unknown.add(name);
                        }
                    }

                    if (!unknown.isEmpty() || (requested.isNotEmpty() && selected.isEmpty()))
                    {
                        juce::StringArray known;
                        for (const auto &suite : suites)
                        {
                            known.add(suite.first);
                        }
                        const auto problem = unknown.isEmpty() ? std::format("the selection '{}' names no self test suite", requested.toStdString())
                                                               : std::format("no such self test suite: {}", unknown.joinIntoString(", ").toStdString());
                        const auto message = std::format("FAIL  {} (the suites are: {})", problem, known.joinIntoString(", ").toStdString());
                        spdlog::error("[SelfTest] {}", message);
                        std::ofstream{selfTestRoot / "suites-results.txt"} << message << "\n";
                    }
                    else
                    {
                        // Every selected suite runs, and the exit code is the worst of them. Stopping after
                        // the first failure would hide whatever the others had to say, and on a run nobody
                        // is watching that is the report you wanted.
                        result = 0;
                        for (const auto &[name, run] : suites)
                        {
                            if ((selected.isEmpty() || selected.contains(juce::String{name})) && run() != 0)
                            {
                                result = 1;
                            }
                        }
                    }
                }
                else
                {
                    spdlog::error("[SelfTest] TrackLibrary FAILED to initialise: {}", theTrackLibrary.getLastError());
                }

                spdlog::info("[SelfTest] Exiting with code {}.", result);
                setApplicationReturnValue(result);
                quit();
            }

            void initializeConfigRoot()
            {
                // Get the config root directory (from JUCYAUDIO_CONFIG env var or platform default)
                m_configRoot = getConfigRoot();

                // Create the directory if it doesn't exist
                if (!std::filesystem::exists(m_configRoot))
                {
                    std::error_code ec;
                    std::filesystem::create_directories(m_configRoot, ec);
                    if (ec)
                    {
                        std::cerr << "FATAL: Could not create config directory: " << m_configRoot.string()
                                  << " Error: " << ec.message() << std::endl;
                    }
                }

                // Set JUCYAUDIO_CONFIG environment variable so ${JUCYAUDIO_CONFIG} expands in config files
                // This ensures expandPath() can resolve ${JUCYAUDIO_CONFIG} references
                setEnvironmentVariable("JUCYAUDIO_CONFIG", pathToString(m_configRoot));

                // Set the config filename
                g_strConfigFilename = pathToString(m_configRoot / "jucyaudio.toml");
            }

            void generateSampleConfigIfNeeded()
            {
                std::filesystem::path configPath{g_strConfigFilename};
                if (std::filesystem::exists(configPath))
                {
                    return;  // Config already exists
                }

                spdlog::info("Generating sample configuration file: {}", g_strConfigFilename);

                // Generate sample config with documented defaults
                std::ofstream configFile(configPath);
                if (!configFile)
                {
                    spdlog::error("Failed to create sample config file: {}", g_strConfigFilename);
                    return;
                }

                configFile << "# JucyAudio Configuration File\n";
                configFile << "# Generated automatically on first run\n";
                configFile << "# Paths use ${VAR} syntax for environment variables\n";
                configFile << "# Forward slashes (/) work on all platforms\n";
                configFile << "#\n";
                configFile << "# Config root: " << getDefaultConfigRootTemplate() << "\n";
                configFile << "# Override with JUCYAUDIO_CONFIG environment variable\n";
                configFile << "\n";
                configFile << "[Database]\n";
                configFile << "# Database file path (relative to config root or absolute)\n";
                configFile << "Filename = \"${JUCYAUDIO_CONFIG}/jucyaudio.db\"\n";
                configFile << "\n";
                configFile << "[UI]\n";
                configFile << "Theme = \"light\"\n";
                configFile << "ShowOfflineTracks = false\n";
                configFile << "\n";
                configFile << "[Export]\n";
                configFile << "DefaultArtist = \"Unknown Artist\"\n";
                configFile << "DefaultAlbum = \"Unknown Album\"\n";
                configFile << "DefaultYear = \"2025\"\n";
                configFile << "DefaultGenre = \"Electronic\"\n";
                configFile << "\n";
                configFile << "[MixEditing]\n";
                configFile << "RemoveFromWorkingSetOnDelete = true\n";
                configFile << "AskBeforeRemovingFromWorkingSet = true\n";
                configFile << "ClearWorkingSetAfterExport = true\n";
                configFile << "PreloadWaveformsOnMixOpen = true\n";
                configFile << "DrawStereoWaveforms = false\n";
                configFile << "LinkEnvelopePointsToAttachPoints = true\n";
                configFile << "\n";
                configFile << "[Logging]\n";
                configFile << "# Log levels: trace, debug, info, warn, error, critical, off\n";
                configFile << "log_level = \"info\"\n";
                configFile << "\n";
                configFile << "[Backup]\n";
                configFile << "NumberOfBackups = 5\n";
                configFile << "\n";
                configFile << "[Audio]\n";
                configFile << "EqualizerBypassed = true\n";
                configFile << "ReverbBypassed = true\n";
                configFile << "\n";
                configFile << "[TileRendering]\n";
                configFile << "TileCacheSizeMB = 512\n";
                configFile << "WaveformVerticalZoomPercent = 90\n";
                configFile << "EnableTileCache = true\n";
                configFile << "DebugTileRendering = false\n";

                configFile.close();
                spdlog::info("Sample configuration file created successfully");
            }

            /// @brief Sets the UTF-8 locale that stored paths are read in.
            /// @return false when the app cannot run on this system.
            ///
            /// The library stores paths as UTF-8, and on Windows a std::string becomes a std::filesystem::path in the
            /// C locale's code page, which is UTF-8 only once this succeeds. The C runtime has UTF-8 locales from
            /// Windows 10 1803, the minimum supported version; on an older system the stored paths would be read in
            /// the ANSI code page, and a library written on one side of that line would not match itself on the other
            /// (#192). On macOS a path is its bytes, so a failure there is logged and the app goes on, as before.
            // Whether the UTF-8 locale initialise() set first is in place; logs the outcome.
            bool utf8LocaleUsable(const std::optional<std::string> &localeError)
            {
                if (localeError)
                {
                    spdlog::error("Locale error: {}", *localeError);
#if JUCE_WINDOWS
                    spdlog::error("The UTF-8 locale is not available: JucyAudio needs Windows 10 version 1803 or later.");
                    return false;
#else
                    return true;
#endif
                }
                spdlog::info("Locale set to: {}", std::locale{}.name());
                spdlog::info("info: {:L}", 1234567); // Test formatting with thousands separators
                return true;
            }

            void setupLogging()
            {
                // --- Setup Logging ---
                try
                {
                    // 1. Determine Log File Path (uses config root from initializeConfigRoot)
                    auto logDir = m_configRoot / "Logs";
                    if (!std::filesystem::exists(logDir))
                    {
                        std::error_code ec;
                        std::filesystem::create_directories(logDir, ec);
                        if (ec)
                        {
                            std::cerr << "FATAL: Could not create log directory: " << logDir.string()
                                      << " Error: " << ec.message() << std::endl;
                        }
                    }

                    auto logFile = logDir / "jucyaudio.log";
                    const std::string logFilePath_std = logFile.string();

                    // 2. Create Sinks
                    std::vector<spdlog::sink_ptr> sinks;
                    auto fileSink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logFilePath_std, true); // true = truncate if exists
                    sinks.push_back(fileSink);

#if JUCE_WINDOWS
                    auto debugSink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
                    sinks.push_back(debugSink);
#endif

                    // 3. Create loggers
                    auto combined_logger = std::make_shared<spdlog::logger>("jucyaudio_logger", begin(sinks), end(sinks));
                    auto conf_logger = std::make_shared<spdlog::logger>("conf", sinks.begin(), sinks.end());
                    conf_logger->set_level(spdlog::level::warn); // Disable config logger by default
                    config::logger = conf_logger;
                    // Not registered: spdlog::set_level applies to every registered logger, so the log level
                    // setting re-enabled the Config diagnostics this line keeps off (#60). It shares the sinks,
                    // so the default logger's flushes cover its output too.
                    spdlog::set_default_logger(combined_logger);

                    // What is not an error reaches the file within a second, rather than on every record
                    // (flush_on in setLogLevelFromString) or only when the buffer fills.
                    spdlog::flush_every(std::chrono::seconds{1});

                    // 4. Set Log Level from config file
                    config::TomlBackend backend{g_strConfigFilename};
                    config::theSettings.load(backend);
                    setLogLevelFromString(config::theSettings.loggingSettings.logLevel);

                    // 5. Test log message
                    spdlog::info("---------------------------------------------------------");
                    spdlog::info("jucyaudio Application Started. Logging initialised.");
                    // Everything before this line - loading the executable and its DLLs, static initialisation - has
                    // no timestamps of its own (#73).
                    if (const auto sinceStart = millisecondsSinceProcessStart())
                    {
                        spdlog::info("[Startup] Logging began {} ms after the process started.", *sinceStart);
                    }
                }
                catch (const spdlog::spdlog_ex &ex)
                {
                    std::cerr << "Log initialisation failed: " << ex.what() << std::endl;
                }
            }

            std::unique_ptr<MainWindow> mainWindow;
            std::unique_ptr<JucyAudioSplashScreen> splashScreen;
            juce::ApplicationCommandManager commandManager;
            int m_initPhase = 0;
        };

        juce::ApplicationCommandManager &getGlobalCommandManager()
        {
            // this is safe because jucyaudioApplication is a singleton
            return dynamic_cast<jucyaudioApplication *>(juce::JUCEApplication::getInstance())->getGlobalCommandManager(); // -V522
        }
    } // namespace ui
} // namespace jucyaudio

//==============================================================================
// This macro generates the main() routine that launches the app.
START_JUCE_APPLICATION(jucyaudio::ui::jucyaudioApplication)
