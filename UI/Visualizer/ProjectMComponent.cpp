#include "ProjectMComponent.h"
#include "GlewInitializer.h"
#include <UI/Settings.h>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {

        ProjectMComponent::ProjectMComponent()
            : m_audioBuffer(kAudioBufferSize)
        {
            // Request OpenGL 4.1 Core Profile (projectM v4 requires GLSL 330, which needs OpenGL 3.3+).
            // Two calls where JUCE 9.0.2's deprecated setOpenGLVersionRequired(openGL4_1) made one:
            // that overload maps the enum to exactly this version and this profile.
            m_openGLContext.setPreferredVersion({4, 1});
            m_openGLContext.setPreferredProfile(juce::OpenGLProfile::core);
            m_openGLContext.setRenderer(this);
            m_openGLContext.setContinuousRepainting(false);  // We use Timer instead
            // Note: attachTo() is deferred to start() when component is visible

            // Enable keyboard focus for preset controls
            setWantsKeyboardFocus(true);

            // Load auto-switch settings from config
            // At most a day, so that fps * seconds fits an int at any frame rate setTargetFrameRate allows (120):
            // the setting comes from a hand-editable file, and 100000000 overflowed the product (#164). 0 or less
            // still turns auto-switching off.
            m_autoSwitchIntervalSeconds = std::clamp(config::theSettings.audioSettings.visualizerPresetAutoSwitchSeconds.get(), 0, kMaxAutoSwitchSeconds);
            m_switchOnTrackChange = config::theSettings.audioSettings.visualizerSwitchPresetOnTrackChange;
            m_framesPerAutoSwitch = m_targetFps * m_autoSwitchIntervalSeconds;

            spdlog::info("ProjectMComponent created (auto-switch: {}s, switch on track change: {})",
                        m_autoSwitchIntervalSeconds, m_switchOnTrackChange);
        }

        ProjectMComponent::~ProjectMComponent()
        {
            stop();
            if (m_openGLContext.isAttached())
            {
                m_openGLContext.detach();
            }
            spdlog::info("ProjectMComponent destroyed");
        }

        void ProjectMComponent::setPresetPath(const juce::File& presetDirectory)
        {
            m_presetDirectory = presetDirectory;
            loadPresetsFromDirectory(presetDirectory);
        }

        void ProjectMComponent::start()
        {
            if (!m_isRunning)
            {
                spdlog::info("ProjectMComponent::start() - attaching OpenGL context");

                // Attach OpenGL context now that we're visible
                if (!m_openGLContext.isAttached())
                {
                    m_openGLContext.attachTo(*this);
                }

                m_isRunning = true;
                startTimer(1000 / m_targetFps);
                spdlog::info("Visualizer started at {} fps", m_targetFps);
            }
        }

        void ProjectMComponent::stop()
        {
            if (m_isRunning)
            {
                m_isRunning = false;
                stopTimer();
                spdlog::info("Visualizer stopped");
            }
        }

        void ProjectMComponent::nextPreset()
        {
            m_pendingNextPreset = true;
        }

        void ProjectMComponent::previousPreset()
        {
            m_pendingPrevPreset = true;
        }

        void ProjectMComponent::randomPreset()
        {
            m_pendingRandomPreset = true;
        }

        void ProjectMComponent::lockPreset(bool locked)
        {
            // Only the flag: renderOpenGL hands it to projectM on the GL thread, like the other preset commands.
            // Calling projectM from here read m_projectM while newOpenGLContextCreated could be assigning it, and
            // changed projectM's preset state while the GL thread was loading a preset (#122).
            m_presetLocked = locked;
        }

        bool ProjectMComponent::isPresetLocked() const
        {
            return m_presetLocked;
        }

        juce::String ProjectMComponent::getCurrentPresetName() const
        {
            if (m_currentPresetIndex >= 0 && m_currentPresetIndex < m_presetFiles.size())
            {
                return juce::File(m_presetFiles[m_currentPresetIndex]).getFileNameWithoutExtension();
            }
            return "No preset";
        }

        void ProjectMComponent::setTargetFrameRate(int fps)
        {
            m_targetFps = juce::jlimit(1, 120, fps);
            m_framesPerAutoSwitch = m_targetFps * m_autoSwitchIntervalSeconds;
            if (m_isRunning)
            {
                stopTimer();
                startTimer(1000 / m_targetFps);
            }
        }

        void ProjectMComponent::onTrackChanged()
        {
            if (m_switchOnTrackChange && !m_presetLocked)
            {
                spdlog::info("Track changed - switching to random preset");
                // The auto-switch counter belongs to the GL thread, which resets it when it applies this preset
                // change. Resetting it here wrote it from the message thread while renderOpenGL counted (#162).
                randomPreset();
            }
        }

        void ProjectMComponent::paint(juce::Graphics& g)
        {
            // OpenGL renders directly, but paint black if context not ready
            if (!m_contextReady)
            {
                g.fillAll(juce::Colours::black);
            }
        }

        void ProjectMComponent::resized()
        {
            // Store pending resize for GL thread
            m_pendingWidth = getWidth();
            m_pendingHeight = getHeight();
        }

        bool ProjectMComponent::keyPressed(const juce::KeyPress& key)
        {
            if (key == juce::KeyPress('n') || key == juce::KeyPress('N'))
            {
                nextPreset();
                spdlog::info("Next preset requested via keyboard");
                return true;
            }
            if (key == juce::KeyPress('p') || key == juce::KeyPress('P'))
            {
                previousPreset();
                spdlog::info("Previous preset requested via keyboard");
                return true;
            }
            if (key == juce::KeyPress('r') || key == juce::KeyPress('R'))
            {
                randomPreset();
                spdlog::info("Random preset requested via keyboard");
                return true;
            }
            if (key == juce::KeyPress('l') || key == juce::KeyPress('L'))
            {
                lockPreset(!isPresetLocked());
                spdlog::info("Preset lock toggled via keyboard: {}", isPresetLocked());
                return true;
            }
            return false;
        }

        void ProjectMComponent::newOpenGLContextCreated()
        {
            spdlog::info("newOpenGLContextCreated called");
            m_glErrorChecksLeft = kGlErrorCheckFrames;

            // Log GL version using our wrapper
            logOpenGLInfo();

            if (initializeProjectM())
            {
                // A new projectM instance starts unlocked; renderOpenGL applies m_presetLocked to it.
                m_presetLockApplied = false;
                m_contextReady = true;

                // Set initial size with DPI awareness
                const double scale = m_openGLContext.getRenderingScale();
                const int width = juce::roundToInt(getWidth() * scale);
                const int height = juce::roundToInt(getHeight() * scale);
                
                if (width > 0 && height > 0)
                {
                    projectm_set_window_size(m_projectM, static_cast<size_t>(width), static_cast<size_t>(height));
                }

                // Load first non-transition preset if available
                if (!m_presetFiles.isEmpty())
                {
                    // Find first preset that isn't a transition preset
                    m_currentPresetIndex = 0;
                    for (int i = 0; i < m_presetFiles.size(); ++i)
                    {
                        if (!m_presetFiles[i].containsIgnoreCase("Transition"))
                        {
                            m_currentPresetIndex = i;
                            break;
                        }
                    }
                    const auto presetPath = m_presetFiles[m_currentPresetIndex].toStdString();
                    projectm_load_preset_file(m_projectM, presetPath.c_str(), true);
                    spdlog::info("Loaded initial preset: {}", presetPath);
                }
            }
        }

        void ProjectMComponent::renderOpenGL()
        {
            static int renderCount = 0;
            if (renderCount++ < 5)
            {
                spdlog::info("renderOpenGL called, projectM={}, contextReady={}, size={}x{}",
                    (m_projectM != nullptr), m_contextReady.load(), getWidth(), getHeight());
            }

            if (!m_projectM || !m_contextReady)
                return;

            const double scale = m_openGLContext.getRenderingScale();
            
            // Handle pending resize
            const int pendingW = m_pendingWidth.exchange(0);
            const int pendingH = m_pendingHeight.exchange(0);
            if (pendingW > 0 && pendingH > 0)
            {
                const int physicalW = juce::roundToInt(pendingW * scale);
                const int physicalH = juce::roundToInt(pendingH * scale);
                projectm_set_window_size(m_projectM, static_cast<size_t>(physicalW), static_cast<size_t>(physicalH));
            }

            // The preset lock, as last set on the message thread.
            if (const bool locked = m_presetLocked; locked != m_presetLockApplied)
            {
                projectm_set_preset_locked(m_projectM, locked);
                m_presetLockApplied = locked;
            }

            // Handle pending preset changes
            bool presetChanged = false;
            if (m_pendingNextPreset.exchange(false))
            {
                if (!m_presetFiles.isEmpty())
                {
                    m_currentPresetIndex = (m_currentPresetIndex + 1) % m_presetFiles.size();
                    const auto presetPath = m_presetFiles[m_currentPresetIndex].toStdString();
                    projectm_load_preset_file(m_projectM, presetPath.c_str(), true);
                    presetChanged = true;
                }
            }
            if (m_pendingPrevPreset.exchange(false))
            {
                if (!m_presetFiles.isEmpty())
                {
                    m_currentPresetIndex = (m_currentPresetIndex - 1 + m_presetFiles.size()) % m_presetFiles.size();
                    const auto presetPath = m_presetFiles[m_currentPresetIndex].toStdString();
                    projectm_load_preset_file(m_projectM, presetPath.c_str(), true);
                    presetChanged = true;
                }
            }
            if (m_pendingRandomPreset.exchange(false))
            {
                if (!m_presetFiles.isEmpty())
                {
                    juce::Random random;
                    m_currentPresetIndex = random.nextInt(m_presetFiles.size());
                    const auto presetPath = m_presetFiles[m_currentPresetIndex].toStdString();
                    projectm_load_preset_file(m_projectM, presetPath.c_str(), true);
                    presetChanged = true;
                }
            }

            // Reset auto-switch counter if preset was manually changed
            if (presetChanged)
            {
                m_framesSinceLastSwitch = 0;
            }

            // Auto-switch logic: switch to random preset after configured interval
            if (m_autoSwitchIntervalSeconds > 0 && !m_presetLocked && !m_presetFiles.isEmpty())
            {
                m_framesSinceLastSwitch++;
                if (m_framesSinceLastSwitch >= m_framesPerAutoSwitch)
                {
                    juce::Random random;
                    m_currentPresetIndex = random.nextInt(m_presetFiles.size());
                    const auto presetPath = m_presetFiles[m_currentPresetIndex].toStdString();
                    projectm_load_preset_file(m_projectM, presetPath.c_str(), true);
                    m_framesSinceLastSwitch = 0;
                    spdlog::info("Auto-switched to random preset: {}", presetPath);
                }
            }

            // Set viewport to match physical size
            const int width = juce::roundToInt(getWidth() * scale);
            const int height = juce::roundToInt(getHeight() * scale);
            setGLViewport(0, 0, width, height);

            // Feed audio data from FIFO before rendering
            static int audioLogCount = 0;
            if (m_visualizerFIFO != nullptr)
            {
                const int samplesRead = m_visualizerFIFO->read(m_audioBuffer.data(), kAudioBufferSize);
                if (samplesRead > 0)
                {
                    if (audioLogCount++ < 10)
                    {
                        // Calculate peak level for debugging
                        float peak = 0.0f;
                        for (int i = 0; i < samplesRead; ++i)
                        {
                            peak = std::max(peak, std::abs(m_audioBuffer[static_cast<size_t>(i)]));
                        }
                        spdlog::info("Fed {} audio samples to projectM, peak level: {:.4f}", samplesRead, peak);
                    }
                    projectm_pcm_add_float(m_projectM, m_audioBuffer.data(),
                                           static_cast<unsigned int>(samplesRead),
                                           PROJECTM_MONO);
                }
            }

            // Render the frame
            projectm_opengl_render_frame(m_projectM);

            // Check for errors
            // Only for the first frames after the context is created. The query ran on every frame for as long
            // as the visualizer ran, because the counter meant to stop it only counted frames that had an
            // error (#95); on a driver that queues GL calls on its own thread each glGetError can wait for that
            // queue. A setup problem shows in the first frames. At most ten errors are logged over the
            // component's lifetime, as before, so once ten have been logged a new context checks nothing.
            if (m_glErrorChecksLeft > 0)
            {
                --m_glErrorChecksLeft;
                if (m_glErrorsLogged < 10 && checkGLError("renderOpenGL"))
                {
                    ++m_glErrorsLogged;
                }
            }
        }

        void ProjectMComponent::openGLContextClosing()
        {
            spdlog::info("OpenGL context closing");
            m_contextReady = false;
            shutdownProjectM();
        }

        void ProjectMComponent::timerCallback()
        {
            if (m_isRunning && m_contextReady)
            {
                static int triggerCount = 0;
                if (triggerCount++ < 5)
                {
                    spdlog::info("timerCallback: triggering repaint, bounds={}x{}, visible={}, attached={}",
                        getWidth(), getHeight(), isVisible(), m_openGLContext.isAttached());
                }
                m_openGLContext.triggerRepaint();
            }
            else
            {
                static int logCount = 0;
                if (logCount++ < 5)
                {
                    spdlog::info("timerCallback: isRunning={}, contextReady={}",
                        m_isRunning.load(), m_contextReady.load());
                }
            }
        }

        bool ProjectMComponent::initializeProjectM()
        {
            // Initialize GLEW for OpenGL function loading (required by projectM on Windows)
            if (!initializeGlew())
            {
                spdlog::error("Failed to initialize GLEW");
                return false;
            }
            spdlog::info("GLEW initialized successfully, version: {}", getGlewVersionString());

            m_projectM = projectm_create();
            if (!m_projectM)
            {
                spdlog::error("Failed to create projectM instance");
                return false;
            }

            // Configure projectM
            projectm_set_fps(m_projectM, static_cast<unsigned int>(m_targetFps));
            projectm_set_preset_duration(m_projectM, 30.0);  // 30 seconds per preset
            projectm_set_soft_cut_duration(m_projectM, 3.0); // 3 second transitions
            projectm_set_hard_cut_duration(m_projectM, 20.0);
            projectm_set_beat_sensitivity(m_projectM, 2.0f);  // Higher = more responsive to audio
            projectm_set_aspect_correction(m_projectM, true);

            spdlog::info("projectM initialized successfully");
            return true;
        }

        void ProjectMComponent::shutdownProjectM()
        {
            if (m_projectM)
            {
                projectm_destroy(m_projectM);
                m_projectM = nullptr;
                spdlog::info("projectM destroyed");
            }
        }

        void ProjectMComponent::loadPresetsFromDirectory(const juce::File& directory)
        {
            m_presetFiles.clear();

            if (!directory.isDirectory())
            {
                spdlog::warn("Preset directory does not exist: {}", directory.getFullPathName().toStdString());
                return;
            }

            // Recursively find all .milk and .prjm preset files
            for (const auto& entry : juce::RangedDirectoryIterator(directory, true, "*.milk;*.prjm"))
            {
                m_presetFiles.add(entry.getFile().getFullPathName());
            }

            // Sort alphabetically
            m_presetFiles.sort(true);

            spdlog::info("Loaded {} presets from {}", m_presetFiles.size(), directory.getFullPathName().toStdString());
        }

        juce::File ProjectMComponent::getDefaultPresetsDirectory()
        {
            auto appFile = juce::File::getSpecialLocation(juce::File::currentApplicationFile);

#if JUCE_MAC
            // On macOS, presets are in Contents/Resources inside the bundle
            return appFile.getChildFile("Contents").getChildFile("Resources").getChildFile("presets");
#else
            // On Windows and Linux, presets are next to the executable
            return appFile.getParentDirectory().getChildFile("presets");
#endif
        }

    } // namespace ui
} // namespace jucyaudio