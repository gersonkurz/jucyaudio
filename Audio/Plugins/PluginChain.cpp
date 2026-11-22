#include <Audio/Plugins/PluginChain.h>
#include <cstring>
#include <spdlog/spdlog.h>

#include <chrono>
#include <thread>

namespace jucyaudio
{
    namespace audio
    {
        PluginChain theMasterPluginChain;

        PluginChain::PluginChain()
            : m_state{std::make_shared<ChainState>()}
        {
        }

        void PluginChain::setChain(const std::vector<std::shared_ptr<juce::AudioPluginInstance>> &plugins)
        {
            std::lock_guard<std::mutex> lock{m_stateMutex};
            auto current = m_state.load();

            auto newState = std::make_shared<ChainState>();
            if (current)
            {
                newState->prepared = current->prepared;
                newState->sampleRate = current->sampleRate;
                newState->blockSize = current->blockSize;
            }

            newState->plugins.reserve(plugins.size());
            newState->pluginNames.reserve(plugins.size());
            for (const auto &plugin : plugins)
            {
                if (!plugin)
                {
                    continue;
                }
                newState->plugins.emplace_back(plugin);

                // The name, taken here rather than when a fault happens: this is the message
                // thread, where getName() may allocate. See PluginName.
                PluginName name{};
                const auto text = plugin->getName().toStdString();
                std::strncpy(name.data(), text.c_str(), name.size() - 1);
                newState->pluginNames.emplace_back(name);
            }

            // Sized here rather than filled in the loop: std::atomic<bool> is not movable, so the
            // vector cannot be emplaced into alongside the other two. Every flag starts false, which
            // is what makes a new chain a clean slate for a plugin the host stopped in the old one.
            newState->hostDisabled = std::vector<std::atomic<bool>>(newState->plugins.size());

            // Published before its plugins are prepared, but not live, and the old chain is retired
            // before anything touches its plugins. Both chains usually hold the same instances - the
            // editor rebuilds the chain from the one it has - and releasing or preparing a plugin
            // while the audio thread is inside its processBlock is a data race in the plugin (#97).
            newState->live.store(false);
            m_state.store(newState);
            waitForProcessBlocksToFinish();

            if (current && current->prepared)
            {
                for (const auto &plugin : current->plugins)
                {
                    if (plugin)
                    {
                        plugin->releaseResources();
                    }
                }
                current->prepared = false;
            }

            for (size_t index = 0; index < newState->plugins.size(); ++index)
            {
                const auto &plugin = newState->plugins[index];
                if (newState->prepared)
                {
                    if (configurePlugin(*plugin, newState->sampleRate, newState->blockSize))
                    {
                        // No suspendProcessing(false) here. It used to un-bypass every plugin
                        // whenever the chain was rebuilt, and PluginChainEditor::updateChain saves
                        // the chain in the same call - so adding one plugin discarded the user's
                        // bypass choices and persisted the loss. See ChainState::hostDisabled.
                        plugin->prepareToPlay(newState->sampleRate, newState->blockSize);
                    }
                    else
                    {
                        // Kept, not dropped. This used to `continue`, so whether a plugin was in the
                        // chain at all depended on whether the chain happened to be prepared at that
                        // moment - and the editor, which holds its own list and rebuilds it from
                        // getChainSnapshot, would show a plugin the chain did not have and then lose
                        // it on the next reopen. Recorded the way prepareToPlay records it instead,
                        // so the two agree and the plugin is tried again at the next prepare.
                        spdlog::warn("PluginChain: Plugin '{}' does not support stereo layout", plugin->getName().toStdString());
                        newState->hostDisabled[index].store(true, std::memory_order_release);
                    }
                }
            }

            newState->live.store(true);

            // current goes out of scope here, on this thread. waitForProcessBlocksToFinish is what
            // guarantees the audio thread no longer holds it, so a plugin that was only in the old
            // chain is destroyed here and not in the audio callback.
        }

        void PluginChain::clear()
        {
            std::lock_guard<std::mutex> lock{m_stateMutex};
            const auto current = m_state.exchange(std::make_shared<ChainState>());
            waitForProcessBlocksToFinish();
            if (current && current->prepared)
            {
                for (const auto &plugin : current->plugins)
                {
                    if (plugin)
                    {
                        plugin->releaseResources();
                    }
                }
                current->prepared = false;
            }
        }

        void PluginChain::waitForProcessBlocksToFinish() const noexcept
        {
            // ponytail: a yield loop. It runs only when the chain changes or is prepared, never in
            // steady playback; a condition variable would need the audio thread to notify it, which it
            // must not do. With one processing thread it waits about one processBlock call; the
            // counter also counts calls that start during the wait (they pass through dry), so with
            // the audio callback and an export processing at once their overlap can stretch it.
            while (m_processBlocksRunning.load() != 0)
            {
                std::this_thread::yield();
            }
        }

        void PluginChain::quiesce(ChainState &state) const noexcept
        {
            // seq_cst on both sides: a processBlock that registered itself after the wait saw zero
            // also sees live == false. See processBlock.
            state.live.store(false);
            waitForProcessBlocksToFinish();
        }

        void PluginChain::prepareToPlay(double sampleRate, int blockSize)
        {
            std::lock_guard<std::mutex> lock{m_stateMutex};
            auto state = m_state.load();
            if (!state)
            {
                return;
            }
            quiesce(*state);
            state->sampleRate = sampleRate;
            state->blockSize = blockSize;
            state->prepared = true;

            // Everything the host decided about this chain is recomputed below, at the sample rate
            // and block size it is being prepared for. A plugin that threw, or whose layout was
            // refused last time, gets another chance.
            for (auto &flag : state->hostDisabled)
            {
                flag.store(false, std::memory_order_release);
            }

            for (size_t index = 0; index < state->plugins.size(); ++index)
            {
                const auto &plugin = state->plugins[index];
                if (!plugin)
                {
                    continue;
                }

                if (!configurePlugin(*plugin, sampleRate, blockSize))
                {
                    spdlog::warn("PluginChain: Plugin '{}' does not support stereo layout", plugin->getName().toStdString());

                    // The host's own flag, not suspendProcessing: that field is the user's bypass,
                    // and a layout this chain cannot drive is not something the user asked for. See
                    // ChainState::hostDisabled.
                    state->hostDisabled[index].store(true, std::memory_order_release);
                    continue;
                }

                // And no suspendProcessing(false) either. Preparing the chain - which happens when
                // the audio device starts and around every export - used to un-bypass every plugin
                // the user had turned off.
                plugin->prepareToPlay(sampleRate, blockSize);
            }
            state->live.store(true);
        }

        void PluginChain::releaseResources()
        {
            std::lock_guard<std::mutex> lock{m_stateMutex};
            auto state = m_state.load();
            if (!state)
            {
                return;
            }

            quiesce(*state);
            for (const auto &plugin : state->plugins)
            {
                if (plugin)
                {
                    plugin->releaseResources();
                }
            }
            state->prepared = false;
            state->live.store(true);
        }

        void PluginChain::recordFault(const PluginName &name, const char *detail) noexcept
        {
            if (m_faultGuard.test_and_set(std::memory_order_acquire))
            {
                // Somebody else has it. Not waited for - see the header - and not lost either: the
                // report says how many went unrecorded.
                m_faultsDropped.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            if (m_faultCount >= kMaxRecordedFaults)
            {
                m_faultsDropped.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                auto &fault = m_faults[m_faultCount];
                fault.name = name;
                fault.hasDetail = detail != nullptr;
                fault.detail[0] = '\0';
                if (detail != nullptr)
                {
                    // Truncating rather than allocating. what() is whatever the plugin's exception
                    // says and there is no bound on it.
                    std::strncpy(fault.detail, detail, sizeof(fault.detail) - 1);
                    fault.detail[sizeof(fault.detail) - 1] = '\0';
                }
                ++m_faultCount;
            }

            m_faultGuard.clear(std::memory_order_release);
        }

        size_t PluginChain::pendingFaultCount() const noexcept
        {
            if (m_faultGuard.test_and_set(std::memory_order_acquire))
            {
                return 0;
            }
            const auto count = m_faultCount;
            m_faultGuard.clear(std::memory_order_release);
            return count;
        }

        void PluginChain::reportPendingFaults()
        {
            std::array<PluginFault, kMaxRecordedFaults> taken{};
            size_t count = 0;
            size_t dropped = 0;

            if (m_faultGuard.test_and_set(std::memory_order_acquire))
            {
                // The audio thread is mid-record. Left for the next tick rather than waited for -
                // waiting is the thing this whole arrangement exists to avoid, on either side.
                return;
            }

            if (m_faultCount == 0 && m_faultsDropped.load(std::memory_order_relaxed) == 0)
            {
                m_faultGuard.clear(std::memory_order_release);
                return;
            }

            taken = m_faults;
            count = m_faultCount;
            m_faultCount = 0;
            dropped = m_faultsDropped.exchange(0, std::memory_order_relaxed);
            m_faultGuard.clear(std::memory_order_release);

            for (size_t i = 0; i < count; ++i)
            {
                const auto &fault = taken[i];

                // The name travelled with the fault, captured when the chain was installed. Looking
                // it up here by address would misattribute: a fault can still be pending when its
                // plugin is destroyed and another is allocated at the same address, and the lookup
                // would name the replacement as the one that threw.
                const std::string name{fault.name.data()};

                if (fault.hasDetail)
                {
                    spdlog::error("PluginChain: Plugin '{}' threw in processBlock and was disabled by the host: {}", name, fault.detail);
                }
                else
                {
                    spdlog::error("PluginChain: Plugin '{}' threw an unknown exception in processBlock and was disabled by the host", name);
                }
            }

            if (dropped > 0)
            {
                spdlog::error("PluginChain: {} further plugin fault(s) were not recorded", dropped);
            }
        }

        void PluginChain::processBlock(juce::AudioBuffer<float> &buffer)
        {
            if (m_globalBypassed.load(std::memory_order_acquire))
            {
                return;
            }

            // Registered before the state is loaded, and unregistered after the local copy of it is
            // gone: that is what lets waitForProcessBlocksToFinish promise that no call still uses an
            // old state, and that this thread never drops the last reference to one.
            m_processBlocksRunning.fetch_add(1);
            struct Unregister
            {
                std::atomic<int> &running;
                ~Unregister()
                {
                    running.fetch_sub(1);
                }
            } unregister{m_processBlocksRunning};

            const auto state = m_state.load();
            if (!state || state->plugins.empty() || !state->live.load())
            {
                return;
            }

            if (buffer.getNumChannels() < 2)
            {
                return;
            }

            const auto startTime = std::chrono::steady_clock::now();
            juce::MidiBuffer midiBuffer;
            for (size_t index = 0; index < state->plugins.size(); ++index)
            {
                const auto &plugin = state->plugins[index];
                if (plugin && !state->hostDisabled[index].load(std::memory_order_acquire) && !plugin->isSuspended())
                {
                    try
                    {
                        plugin->processBlock(buffer, midiBuffer);
                    }
                    catch (const std::exception &ex)
                    {
                        // Recorded, not logged: this runs on the audio thread. See recordFault. The
                        // name comes from the chain, where it was captured off this thread.
                        recordFault(state->pluginNames[index], ex.what());

                        // And stopped by the host's own flag, not by suspendProcessing: that writes
                        // under callbackLock, which the message thread holds whenever the bypass
                        // button or MasterPluginChainPersistence touches this plugin. See
                        // ChainState::hostDisabled.
                        state->hostDisabled[index].store(true, std::memory_order_release);
                    }
                    catch (...)
                    {
                        recordFault(state->pluginNames[index], nullptr);
                        state->hostDisabled[index].store(true, std::memory_order_release);
                    }
                }
            }

            const auto endTime = std::chrono::steady_clock::now();
            const auto sampleRate = state->sampleRate;
            const auto blockSize = state->blockSize;
            if (sampleRate > 0.0 && blockSize > 0)
            {
                const std::chrono::duration<double> elapsed = endTime - startTime;
                const auto blockDurationSeconds = static_cast<double>(blockSize) / sampleRate;
                if (blockDurationSeconds > 0.0)
                {
                    const auto load = static_cast<float>(elapsed.count() / blockDurationSeconds);
                    const auto previous = m_cpuLoad.load(std::memory_order_relaxed);
                    const auto smoothed = previous * 0.9f + load * 0.1f;
                    m_cpuLoad.store(smoothed, std::memory_order_relaxed);
                }
            }
        }

        bool PluginChain::isEmpty() const
        {
            auto state = m_state.load();
            return !state || state->plugins.empty();
        }

        PluginChain::PreparationState PluginChain::getPreparationState() const
        {
            // Locked because prepareToPlay and releaseResources write these fields in place, and
            // this is read from the export threads as well as the message thread.
            std::lock_guard<std::mutex> lock{m_stateMutex};
            PreparationState result{};
            const auto state = m_state.load();
            if (state)
            {
                result.prepared = state->prepared;
                result.sampleRate = state->sampleRate;
                result.blockSize = state->blockSize;
            }
            return result;
        }

        std::vector<std::shared_ptr<juce::AudioPluginInstance>> PluginChain::getChainSnapshot() const
        {
            const auto state = m_state.load();
            if (!state)
            {
                return {};
            }
            return state->plugins;
        }

        void PluginChain::setGlobalBypassed(bool bypassed) noexcept
        {
            m_globalBypassed.store(bypassed, std::memory_order_release);
        }

        bool PluginChain::isGlobalBypassed() const noexcept
        {
            return m_globalBypassed.load(std::memory_order_acquire);
        }

        float PluginChain::getCpuLoad() const noexcept
        {
            return m_cpuLoad.load(std::memory_order_relaxed);
        }

        bool PluginChain::configurePlugin(juce::AudioPluginInstance &plugin, double sampleRate, int blockSize) const
        {
            juce::AudioProcessor::BusesLayout layout;
            const auto inputBusCount = plugin.getBusCount(true);
            const auto outputBusCount = plugin.getBusCount(false);
            layout.inputBuses.clearQuick();
            layout.outputBuses.clearQuick();
            for (int i = 0; i < inputBusCount; ++i)
            {
                layout.inputBuses.add(juce::AudioChannelSet::disabled());
            }
            for (int i = 0; i < outputBusCount; ++i)
            {
                layout.outputBuses.add(juce::AudioChannelSet::disabled());
            }

            if (inputBusCount > 0)
            {
                layout.inputBuses.set(0, juce::AudioChannelSet::stereo());
            }
            if (outputBusCount > 0)
            {
                layout.outputBuses.set(0, juce::AudioChannelSet::stereo());
            }

            if (!plugin.setBusesLayout(layout))
            {
                return false;
            }

            plugin.setPlayConfigDetails(2, 2, sampleRate, blockSize);
            return true;
        }
    } // namespace audio
} // namespace jucyaudio
