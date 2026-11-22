#pragma once

#include <Utils/AtomicSharedPtr.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>
#include <mutex>
#include <vector>

namespace jucyaudio
{
    namespace audio
    {
        struct PluginChainTestAccess;

        class PluginChain final
        {
        public:
            struct PreparationState
            {
                bool prepared{false};
                double sampleRate{0.0};
                int blockSize{0};
            };

            PluginChain();

            void setChain(const std::vector<std::shared_ptr<juce::AudioPluginInstance>> &plugins);
            void clear();

            void prepareToPlay(double sampleRate, int blockSize);
            void releaseResources();
            void processBlock(juce::AudioBuffer<float> &buffer);

            bool isEmpty() const;
            PreparationState getPreparationState() const;
            std::vector<std::shared_ptr<juce::AudioPluginInstance>> getChainSnapshot() const;
            void setGlobalBypassed(bool bypassed) noexcept;
            bool isGlobalBypassed() const noexcept;
            float getCpuLoad() const noexcept;

            /// @brief Logs the faults processBlock recorded, and forgets them.
            ///
            /// Call from any thread that is allowed to block; never from the audio callback. That is
            /// the whole point of the split - see recordFault below.
            void reportPendingFaults();

            /// @brief How many recorded faults are waiting to be reported.
            ///
            /// Exists so a check can see that processBlock recorded rather than reported. Cheap and
            /// safe to call from anywhere.
            size_t pendingFaultCount() const noexcept;

        private:
            // The self test reads the pending faults' names. reportPendingFaults writes them to the
            // log, and which name comes out is the property worth checking - an address-based lookup
            // at report time would name whatever plugin had been allocated over the dead one.
            friend struct PluginChainTestAccess;

            /// @brief A plugin name, captured when the chain is installed.
            ///
            /// Fixed and copyable, because the audio thread has to take one when a plugin throws.
            /// juce::AudioPluginInstance::getName returns a juce::String by value and allocates, so
            /// the name cannot be read there; and an address cannot stand in for identity, because a
            /// fault can still be pending when its plugin is destroyed and another is allocated over
            /// the top of it - which would report the innocent replacement as the one that threw.
            using PluginName = std::array<char, 128>;

            struct ChainState
            {
                std::vector<std::shared_ptr<juce::AudioPluginInstance>> plugins;
                /// Parallel to plugins, filled in setChain. See PluginName.
                std::vector<PluginName> pluginNames;

                /// @brief The plugins the host will not run, for its own reasons. Parallel to plugins.
                ///
                /// Two things set a flag here. processBlock sets one when a plugin throws: it cannot
                /// use juce::AudioProcessor::suspendProcessing for that, because that writes under
                /// callbackLock (juce_AudioProcessor.cpp:583) and the message thread takes the same
                /// lock from the bypass button (UI/Plugins/PluginChainEditor.cpp:170) and from
                /// MasterPluginChainPersistence, so the audio callback could wait on it. setChain and
                /// prepareToPlay set one when configurePlugin cannot give a plugin a stereo layout -
                /// both of them, so that a refused layout costs the plugin its turn in the loop and
                /// never its place in the chain.
                ///
                /// Host state, kept apart from user state. isSuspended is the user's bypass and
                /// nothing else: it is what MasterPluginChainPersistence saves as isEnabled
                /// (MasterPluginChainPersistence.cpp:103) and what the editor's toggle shows
                /// (UI/Plugins/PluginChainEditor.cpp:364), so anything the host writes there is a
                /// user setting silently overwritten and then persisted.
                ///
                /// Cleared by setChain, which builds a new ChainState, and at the top of
                /// prepareToPlay, which then recomputes the layout half - so a plugin that threw, or
                /// whose layout was refused, gets another chance at a new sample rate or block size.
                ///
                /// Sized in setChain to match plugins. std::atomic<bool> is neither copyable nor
                /// movable, so the vector is constructed at its final size rather than filled
                /// alongside the other two.
                std::vector<std::atomic<bool>> hostDisabled;

                /// @brief Whether processBlock may run these plugins. See quiesce.
                ///
                /// False while setChain, prepareToPlay or releaseResources is preparing or releasing
                /// the plugins, so the audio thread passes the buffer through unprocessed instead of
                /// calling processBlock on a plugin that another thread is reconfiguring.
                std::atomic<bool> live{true};

                bool prepared{false};
                double sampleRate{0.0};
                int blockSize{0};
            };

            bool configurePlugin(juce::AudioPluginInstance &plugin, double sampleRate, int blockSize) const;

            /// @brief Waits until no processBlock call is still running. Not for the audio thread.
            ///
            /// After a state has been replaced in m_state, or had its live flag cleared, this is what
            /// makes it safe to release, prepare or destroy its plugins: every processBlock that could
            /// still be using them has returned, and each later one sees the new state or the cleared
            /// flag. It also means the last reference to a replaced state is dropped by the caller,
            /// never by the audio thread, so plugins are not destroyed in the audio callback.
            void waitForProcessBlocksToFinish() const noexcept;

            /// @brief Stops the audio thread from using a state's plugins until the caller sets live again.
            void quiesce(ChainState &state) const noexcept;

            /// @brief One plugin that threw out of processBlock, in a form the audio thread can write.
            ///
            /// The name is a copy of the one ChainState captured when the chain was installed, not a
            /// pointer to the plugin: juce::AudioPluginInstance::getName returns a juce::String by
            /// value, which allocates, and this is filled in on the audio thread; and an address is
            /// not an identity, since the plugin can be destroyed and another allocated over the top
            /// of it before the fault is reported. The detail is a fixed buffer for the same reason -
            /// what() hands back a const char* and copying it into a std::string would allocate.
            struct PluginFault
            {
                PluginName name{};
                char detail[192]{};
                bool hasDetail{false};
            };

            /// @brief Records a fault without logging it. Safe on the audio thread.
            ///
            /// processBlock used to call spdlog::error here, and processBlock is reached from
            /// PlaybackController::getNextAudioBlock - so a plugin throwing meant a juce::String
            /// allocation, spdlog formatting, a sink mutex and, because the flush threshold equals the
            /// log threshold (Utils/LoggingUtils.cpp:18), an fflush, all on the audio thread at the
            /// moment the user is listening. Once per offending plugin, since the host's fault flag is
            /// set immediately after - but once is a dropout.
            ///
            /// An atomic_flag, tried once, rather than a mutex. try_lock does not block on the way
            /// in - but the matching unlock does not get off that lightly: if another thread has
            /// since blocked on the mutex, the unlocking thread has to wake it, and a contended
            /// unlock goes through the kernel. So holding a mutex on the audio callback at all is
            /// enough, and contention needs only playback and the 60 Hz timer that drains this, not
            /// two plugins throwing at once. test_and_set and clear are plain atomic operations with
            /// no wake path.
            ///
            /// Tried once and never spun on, by either side. The audio thread counts a drop and
            /// carries on; the drain gives up and comes back on the next tick, because nothing here
            /// is urgent.
            void recordFault(const PluginName &name, const char *detail) noexcept;

            static constexpr size_t kMaxRecordedFaults = 8;

            util::AtomicSharedPtr<ChainState> m_state;

            mutable std::mutex m_stateMutex;

            /// @brief How many processBlock calls are running. See waitForProcessBlocksToFinish.
            ///
            /// Counted rather than flagged because the export threads call processBlock as well as
            /// the audio callback.
            mutable std::atomic<int> m_processBlocksRunning{0};
            std::atomic<bool> m_globalBypassed{false};
            std::atomic<float> m_cpuLoad{0.0f};

            mutable std::atomic_flag m_faultGuard = ATOMIC_FLAG_INIT;
            std::array<PluginFault, kMaxRecordedFaults> m_faults{};
            size_t m_faultCount{0};
            std::atomic<size_t> m_faultsDropped{0};
        };

        extern PluginChain theMasterPluginChain;
    } // namespace audio
} // namespace jucyaudio
