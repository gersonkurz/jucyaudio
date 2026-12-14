#pragma once

#include <Audio/MixProjectLoader.h>
#include <Database/Includes/MixInfo.h>
#include <Database/Includes/TrackInfo.h>
#include <Database/Includes/Constants.h>
#include <Utils/AtomicSharedPtr.h>
#include <atomic>
#include <functional>
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace jucyaudio
{
    namespace audio
    {
        using namespace database;

        // Forward declaration
        struct PlaybackTrackSource;

        /**
         * @brief Refcounted container holding all data needed for mix playback.
         *
         * This struct owns copies of TrackInfo data and the PlaybackTrackSource objects.
         *
         * Thread-safety: Managed via util::AtomicSharedPtr wrapper.
         *
         * Ownership model (Garbage Collection Pattern):
         * - m_currentPlaybackState is an AtomicSharedPtr<PlaybackState> (thread-safe wrapper).
         * - Audio thread loads a local shared_ptr, ensuring the state stays alive during the callback.
         * - Main thread swaps m_currentPlaybackState with a new state.
         * - The old state is moved to m_garbage list.
         * - The main thread when it retires a state, and the window keeper on every turn, scan m_garbage.
         *   If use_count() == 1 (only held by garbage), it is safe to delete; the destructor runs on
         *   whichever of the two found it.
         */
        struct PlaybackState
        {
            std::vector<database::TrackInfo> trackInfos;  // Owned copies from MixProjectLoader
            std::vector<std::unique_ptr<PlaybackTrackSource>> trackSources;
            std::vector<Duration_t> trackStartTimes;
            Duration_t totalDuration{0};

            // The gain and envelope of every row, by row index: the one part of a state that an edit replaces
            // without a rebuild (#217). updateRowGains publishes a new table; the audio thread loads it once a
            // block and reads gain and envelope only from it, never from a source's mixTrack.
            struct RowGain
            {
                float gainAdjustment{1.0f};
                std::vector<EnvelopePoint> envelopePoints;
            };
            using RowGains = std::vector<RowGain>;
            util::AtomicSharedPtr<const RowGains> rowGains{nullptr};
            // Tables updateRowGains replaced, held until no callback holds them, so the audio thread never frees
            // one. Message thread only; freed with the state.
            std::vector<std::shared_ptr<const RowGains>> retiredRowGains;

            // The sources ordered by where they start in the mix, and for each of them the latest end of it and of
            // every source before it in that order. Built with the sources, and not changed after (#151).
            std::vector<PlaybackTrackSource *> sourcesByStart;
            std::vector<juce::int64> latestEndByStart;

            // Orders the sources into sourcesByStart and fills latestEndByStart. Once, after the sources are prepared.
            void indexSources();

            // The sources of sourcesByStart that can play in [fromSample, toSample): from the first whose latest end
            // is after fromSample to the last that starts before toSample. Two binary searches, so the audio thread
            // visits the sources around the block rather than every source of the mix. Every source that plays in
            // the range is in it; one that has ended before it can be, where a source ahead of it in the order
            // plays on past it.
            std::span<PlaybackTrackSource *const> sourcesAround(juce::int64 fromSample, juce::int64 toSample) const;

            // Whether the audio thread has placed every source at the playback clock. A state is built and
            // published with its sources unplaced; the audio thread places them the first time it renders the
            // state, so the clock it uses is the one it is rendering from. After publication only the audio
            // thread reads or writes this.
            std::atomic<bool> positioned{false};

            // Background pre-warming of MP3 seek indexes (see buildPlaybackState). A bounded
            // pool warms the first tracks in timeline order while paused. Starting playback asks it to stop and
            // does not wait for it (#151): a warm thread reads only a reader it has claimed, which the keeper does
            // not prepare until the thread lets it go. Threads are owned by this state and joined when it is
            // destroyed, so the sources they touch always outlive them.
            std::atomic<bool> warmStop{false};
            std::vector<std::thread> warmThreads;
            // How many warm threads have not finished. A retired state is freed only once it is zero, so the join in
            // the destructor never waits for a read in progress, on the message thread or the keeper.
            std::atomic<int> warmActive{0};
            // Self test only (#151): run by a warm thread for the row it has claimed, before it warms it.
            std::function<void(size_t row)> inWarmForTest;

            void stopWarm()
            {
                warmStop.store(true, std::memory_order_release);
                for (auto &t : warmThreads)
                    if (t.joinable())
                        t.join();
            }

            ~PlaybackState()
            {
                stopWarm();
            }

            // Helper to find TrackInfo by ID (returns pointer into trackInfos vector)
            const TrackInfo* getTrackInfo(TrackId trackId) const
            {
                auto it = std::find_if(trackInfos.begin(), trackInfos.end(),
                    [trackId](const auto& ti) { return ti.trackId == trackId; });
                return (it != trackInfos.end()) ? &(*it) : nullptr;
            }
        };

        // Reads one file ahead of the audio thread, into a ring the audio thread copies from without a lock (#151).
        //
        // One producer and one consumer. The producer (fill) reads the file into the ring; MixPlaybackEngine runs it
        // only on its read-ahead thread, so the message thread never decodes. The consumer (getNextAudioBlock, setReadPosition) is
        // the audio thread while the source is ready, or the thread preparing it while the audio thread cannot
        // read it. JUCE's BufferingAudioSource was the first choice and is not usable here: it holds one lock while
        // its background thread decodes and while the audio thread copies, so a cache hit could wait for a disk read.
        //
        // The consumer owns the read position and a seek epoch; the producer publishes, as one atomic, the epoch it
        // is filling for and how far it has filled. Within one epoch the read position only moves forward and the
        // filled range starts at or before it, so samples in [read position, filled end) are valid, and the producer
        // only writes positions at or past the filled end and less than the read position plus the capacity: slots
        // the consumer has already left. A seek outside the filled range starts a new epoch; the consumer reads
        // nothing until the producer has restarted at the new position and published it.
        class ReadAheadSource final : public juce::AudioSource
        {
        public:
            ReadAheadSource(juce::AudioFormatReader &reader, int capacitySamples);

            // Allocate and free the ring. Not on the audio thread, and only while the audio thread cannot read this.
            void prepareToPlay(int samplesPerBlockExpected, double sampleRate) override;
            void releaseResources() override;

            // Consumer. Copies what is buffered and clears the rest, and moves the read position on by the block
            // either way, in the same epoch, so a fill under way stays valid and the producer reads from where the
            // mix now is.
            void getNextAudioBlock(const juce::AudioSourceChannelInfo &info) override;

            // Consumer. Within the filled range and forward, this keeps what is buffered; anything else starts a
            // new epoch. The same position again changes nothing.
            void setReadPosition(juce::int64 position);
            juce::int64 getReadPosition() const
            {
                return m_readPosition.load();
            }

            // Producer. Reads up to maxSamples more into the ring. Returns whether there is room for more.
            bool fill(int maxSamples);

            // Whether `samples` from the read position are buffered for the current epoch.
            bool isBuffered(int samples) const;
            // Whether `samples` from `position` are buffered for the current epoch: `position` at or after the read
            // position, so the consumer would keep the buffer if it were placed there.
            bool isBufferedAt(juce::int64 position, int samples) const;

        private:
            // 40 bits of position (about 250 days at 48 kHz) and 24 of epoch. Only a seek starts an epoch.
            static constexpr int kEndBits{40};
            static constexpr std::uint64_t kEndMask{(std::uint64_t{1} << kEndBits) - 1};
            static constexpr std::uint32_t kEpochMask{0xFFFFFF};

            juce::AudioFormatReader &m_reader;
            const int m_capacity;
            // Written by the producer through the AudioBuffer; read by the consumer only through m_channels.
            juce::AudioBuffer<float> m_ring;
            std::vector<float *> m_channels;

            // Written by the consumer.
            std::atomic<juce::int64> m_readPosition{0};
            std::atomic<std::uint32_t> m_epoch{0};

            // Written by the producer: (epoch << kEndBits) | filled end.
            std::atomic<std::uint64_t> m_published{0};
            std::uint32_t m_fillEpoch{0};
            juce::int64 m_fillEnd{0};
        };

        // Structure to hold information about an active track during playback
        struct PlaybackTrackSource
        {
            TrackId trackId;
            size_t mixTrackIndex;        // Original index into mixTracks/trackStartTimes (for correct timing lookup)
            const TrackInfo *trackInfo;  // SAFE: Points into PlaybackState->trackInfos (owned by PlaybackState)
            MixTrack mixTrack;           // OWNED copy. Its gain and envelope are not read: see PlaybackState::rowGains

            // shared_ptr so a rebuilt PlaybackState can inherit an already-warmed reader
            // from the previous state (see buildPlaybackState). buffered/resampler wrap
            // reader.get() and are always rebuilt per source.
            std::shared_ptr<juce::AudioFormatReader> reader;
            // Reads the reader ahead on the engine's read-ahead thread, so the audio thread copies decoded
            // samples instead of reading and decoding the file (#151). Prepared only while this source is in
            // the window around the playhead; see MixPlaybackEngine::keepWindow.
            std::unique_ptr<ReadAheadSource> buffered;
            std::unique_ptr<juce::ResamplingAudioSource> resampler;

            // Whether `buffered` is prepared and may be read by the audio thread. Set last when a source enters
            // the window, cleared first when it leaves, before its buffer is released.
            std::atomic<bool> bufferReady{false};
            // Set when a source enters the window: the audio thread places it at its own clock the first time it
            // sees it ready, so it starts exactly in step with the other sources.
            std::atomic<bool> needsPlacement{false};
            // Whether the chain is prepared. Read and written only under MixPlaybackEngine::m_windowMutex.
            bool chainPrepared{false};
            // Whether the keeper is reading into `buffered` with m_windowMutex let go, so only it may release it.
            // Read and written only under m_windowMutex.
            bool filling{false};

            // Current playback position in samples (in source file's sample rate)
            std::atomic<juce::int64> currentPositionInSourceSamples{0};

            // True once this source's MP3 seek index is fully built (or for formats that
            // don't need one). Used only to decide whether a rebuilt state can inherit this
            // reader: a warm thread never reads a warmed reader, so a reused one is read by the keeper only.
            std::atomic<bool> warmed{true};

            // Who may read `reader`: nobody, a warm thread warming it, or the keeper through the prepared chain.
            // Taken from kReaderFree with a compare-exchange and given back by its holder, so a warm thread and
            // the keeper never read it at once (#151).
            enum : int
            {
                kReaderFree,
                kReaderWarming,
                kReaderInChain
            };
            std::atomic<int> readerUser{kReaderFree};
            bool claimReader(int user)
            {
                int expected{kReaderFree};
                return readerUser.compare_exchange_strong(expected, user);
            }

            // Pre-calculated sample positions at target sample rate (avoids per-block math)
            juce::int64 startSampleAtTargetRate{0};
            juce::int64 endSampleAtTargetRate{0};
            juce::int64 cueStartSamples{0};  // File read offset for cueStart (in SOURCE sample rate)

            PlaybackTrackSource(TrackId id, size_t index, const TrackInfo *ti, const MixTrack& mt);
            ~PlaybackTrackSource() = default;

            // If reusedReader is non-null it is adopted as-is (already warmed); otherwise a
            // fresh reader is created for the file. trackStartTime comes from trackStartTimes.
            // The chain is built, not prepared: no buffer is allocated and nothing is read until the source
            // enters the window.
            bool prepare(juce::AudioFormatManager &formatManager,
                double targetSampleRate,
                Duration_t trackStartTime,
                std::shared_ptr<juce::AudioFormatReader> reusedReader);

            // Forces JUCE's MP3 reader to build its frame-position table by scanning
            // forward in chunks, then sets `ready`. Runs on a background thread; bails
            // out early when stopFlag is set. No-op cost for already-fast formats.
            void warmSeekIndex(const std::atomic<bool> &stopFlag);
            juce::AudioSource *getAudioSource()
            {
                return resampler ? static_cast<juce::AudioSource *>(resampler.get()) : static_cast<juce::AudioSource *>(buffered.get());
            }
        };

        /// @brief The self test's way in. Declared here, defined in Tests/SelfTests.cpp. Where a state's sources
        /// were placed is private and not audible in the silent fixtures, so this is how a check can see it.
        struct MixPlaybackEngineTestAccess;

        /**
         * MixPlaybackEngine - Real-time playback engine for mix previews
         *
         * This class handles the real-time mixing of multiple tracks with overlaps,
         * crossfades, and envelope-based volume control. It's designed to give an
         * accurate preview of what the exported mix will sound like.
         */
        class MixPlaybackEngine : public juce::AudioIODeviceCallback, public juce::AudioSource
        {
        public:
            MixPlaybackEngine();
            ~MixPlaybackEngine() override;

            // Load a mix for playback
            bool loadMix(MixProjectLoader *mixLoader);

            // Unload the current mix
            void unloadMix();

            // Gives the loaded mix the gains and envelopes of mixLoader's rows without rebuilding it, so playback
            // goes on without a gap (#217). Returns false, and changes nothing, unless the rows are otherwise the
            // ones the mix was loaded from: same tracks, durations, cues and start times. The caller then loads it.
            bool updateRowGains(const MixProjectLoader &mixLoader);

            // Seek to a specific position in the mix (in milliseconds)
            void setPosition(Duration_t positionMs);

            // Get current playback position (in milliseconds)
            Duration_t getPosition() const;

            // Get total mix duration (in milliseconds)
            Duration_t getTotalDuration() const
            {
                auto state = m_currentPlaybackState.load();
                return state ? state->totalDuration : Duration_t{0};
            }

            // Check if a mix is loaded
            bool isMixLoaded() const
            {
                return m_mixLoader != nullptr;
            }
            
            // Pause/resume playback
            void setPaused(bool shouldPause);  // Moved to implementation for logging
            
            // Volume control
            void setGain(float gain) { m_masterGain = gain; }
            float getGain() const { return m_masterGain; }

            // Get the current mix loader
            MixProjectLoader* getMixLoader() const
            {
                return m_mixLoader;
            }

            // Expose the critical section for external locking
            juce::CriticalSection& getLock() { return m_critSec; }
            
            // Recalculate track positions after attach points change
            // This should be called when cue/attach points are modified
            void recalculateTrackPositions();

            // AudioSource interface
            void prepareToPlay(int samplesPerBlockExpected, double sampleRate) override;
            void releaseResources() override;
            void getNextAudioBlock(const juce::AudioSourceChannelInfo &bufferToFill) override;

            // AudioIODeviceCallback interface
            void audioDeviceIOCallbackWithContext(const float *const *inputChannelData,
                                                  int numInputChannels,
                                                  float *const *outputChannelData,
                                                  int numOutputChannels,
                                                  int numSamples,
                                                  const juce::AudioIODeviceCallbackContext &context) override;
            void audioDeviceAboutToStart(juce::AudioIODevice *device) override;
            void audioDeviceStopped() override;

        private:
            // Runs the window keeper, which prepares, fills and releases the sources' buffers. Declared first so
            // it is destroyed last.
            juce::TimeSliceThread m_readAheadThread{"Mix read-ahead"};

            // Mix data
            MixProjectLoader *m_mixLoader{nullptr};

            // Thread-safe state management via AtomicSharedPtr wrapper.
            // Uses std::atomic<std::shared_ptr<T>> on MSVC, falls back to C++11 free functions on Mac.
            // This means the audio thread may briefly contend with loadMix(). Acceptable tradeoff
            // since loadMix() is infrequent. If glitches occur, consider SeqLock or intrusive refcount.
            util::AtomicSharedPtr<PlaybackState> m_currentPlaybackState{nullptr};

            // Garbage collection for old states.
            // Old states are held here until nothing else holds them (use_count() == 1): not the audio thread,
            // not the keeper. Swept by the message thread when it retires one and by the keeper every turn, so a
            // state still held at retirement is freed within a turn of being let go (#151).
            std::vector<std::shared_ptr<PlaybackState>> m_garbage;
            std::mutex m_garbageMutex;

            // A state being built during playback, which the keeper fills before buildPlaybackState publishes it.
            util::AtomicSharedPtr<PlaybackState> m_pendingState{nullptr};

            // A message-thread wait for the window: it takes a ticket from m_windowRequested; the keeper stores the
            // ticket it started a turn with in m_windowServed once the window of the pending state (or, without
            // one, the current state) is prepared and holds a block for every source.
            std::atomic<std::uint64_t> m_windowRequested{0};
            std::atomic<std::uint64_t> m_windowServed{0};

            // Playback state
            std::atomic<juce::int64> m_currentPositionSamples{0};
            std::atomic<bool> m_isPrepared{false};
            std::atomic<bool> m_isPaused{false};

            // Lock-free seek support
            // Monotonic seek sequence: setPosition() increments m_seekGeneration; getNextAudioBlock() updates
            // m_currentPositionSamples BEFORE storing m_appliedSeekGeneration = seekGen, so clockToRenderFrom()
            // never observes "no pending seek" together with the stale pre-seek clock (#232).
            std::atomic<std::uint64_t> m_seekGeneration{0};
            std::atomic<std::uint64_t> m_appliedSeekGeneration{0};
            bool hasPendingSeek() const
            {
                const auto applied = m_appliedSeekGeneration.load(std::memory_order_acquire);
                return m_seekGeneration.load(std::memory_order_acquire) != applied;
            }
            std::atomic<int64_t> m_targetPositionMs{0};

            // Audio format management
            juce::AudioFormatManager m_formatManager;

            // Playback parameters
            double m_sampleRate{44100.0};
            int m_blockSize{512};
            std::atomic<float> m_masterGain{1.0f};

            // Pre-allocated scratch buffer for audio callback (avoids allocation in real-time thread)
            juce::AudioBuffer<float> m_scratchBuffer;

            // Thread safety
            mutable juce::CriticalSection m_critSec;

            // Held by the keeper while it chooses the window and prepares, places and releases buffers, but not while
            // it reads into them. Taken elsewhere only by releaseResources (to release them) and prepareToPlay
            // (m_sampleRate/m_blockSize, which the keeper reads); never by the audio thread, and not by the message
            // thread's control calls.
            // Lock order: m_critSec first where both are held.
            std::mutex m_windowMutex;

            // How the window keeper knows the audio thread has stopped reading a buffer it is about to release:
            // either no callback is running, or one has finished since the buffer was taken out of the window.
            std::atomic<bool> m_inCallback{false};
            std::atomic<std::uint64_t> m_callbacksCompleted{0};

            // Keeps the window of prepared buffers around the playhead while playing, every 20 ms.
            struct WindowKeeper final : juce::TimeSliceClient
            {
                explicit WindowKeeper(MixPlaybackEngine &e)
                    : engine{e}
                {
                }
                int useTimeSlice() override;
                MixPlaybackEngine &engine;
            };
            WindowKeeper m_windowKeeper{*this};

            // Self test only (#151), so a test can stall a thread there: run by the keeper in its turn holding
            // m_windowMutex, before it chooses the window; by the keeper where it reads, without the lock, before it
            // fills; and by the audio callback once it has passed the pause check.
            std::function<void()> m_inTurnForTest;
            std::function<void()> m_inReadForTest;
            std::function<void()> m_inCallbackForTest;
            // Self test only (#151): copied into each state built while paused, for its warm threads.
            std::function<void(size_t row)> m_inWarmForTest;
            // Self test only (#151): how many sources the audio thread visited for the last block it mixed.
            std::atomic<int> m_sourcesVisitedForTest{0};
            // Self test only (#221): how often waitForWindow gave up and playback started without the window. A check
            // that expects sound at once can tell a busy machine, which this logs, from a wrong result.
            std::atomic<int> m_windowWaitsTimedOutForTest{0};

            // Helper methods
            std::shared_ptr<PlaybackState> buildPlaybackState(MixProjectLoader* mixLoader);
            // Frees the retired states nothing else holds. `wait` false only tries m_garbageMutex (the keeper).
            void collectGarbage(bool wait);
            // Moves a state swapped out of m_currentPlaybackState to m_garbage and sweeps.
            void retire(std::shared_ptr<PlaybackState> state);
            void mixActiveTracksForBlock(const std::shared_ptr<PlaybackState>& state, juce::AudioBuffer<float> &buffer, juce::int64 startSample, int numSamples);
            void unloadMixInternal(); // Internal version that doesn't lock

            // Moves the playback clock and every source of `state` to positionSamples. Audio thread only, on the
            // state it is rendering: once a state is published, nothing else moves its sources, so this takes no lock.
            void setPositionInternal(PlaybackState &state, juce::int64 positionSamples);

            // Where in its file `source` is when the mix clock is at `clockSamples`. The one formula for placing a
            // source, so a buffer filled ahead on one thread is valid where the audio thread then places it.
            juce::int64 sourcePositionAt(const PlaybackTrackSource &source, juce::int64 clockSamples) const;

            // Moves `source` to `clockSamples` and records where it went. Audio thread, or before the state is read.
            void placeSource(PlaybackTrackSource &source, juce::int64 clockSamples);

            // The keeper's choice of window in one state: prepares the buffers of the sources that play at
            // `clockSamples` or start within kLookaheadSeconds of it, releases the others, and adds each prepared one
            // to `toFill`, marked `filling`. A source entering the window is placed at `clockSamples` before the
            // audio thread may read it. While paused, a prepared source of the published state that the audio thread
            // will place there before reading (a seek not applied yet) is placed there now, out of the audio
            // thread's reach while it moves. A pending state's prepared sources are never moved: `published` is
            // false for it, and it may be published during the turn. Read-ahead thread, with m_windowMutex held.
            // Returns false if a source of the window was left unprepared because a warm thread holds its reader.
            bool keepWindow(PlaybackState &state, juce::int64 clockSamples, bool published, std::vector<PlaybackTrackSource *> &toFill);

            // Whether every prepared source of `state` holds the first block the audio thread will read from it,
            // counted in the source's own samples: from the read position, or for a state not rendered yet from
            // where `clockSamples` places it, with one more block as a scheduling margin. Read-ahead thread, with m_windowMutex held.
            bool windowReady(const PlaybackState &state, juce::int64 clockSamples) const;

            // How many samples of its file one block takes from `source`'s buffer: more than the block at a device
            // rate below the file's.
            int sourceSamplesPerBlock(const PlaybackTrackSource &source) const;

            // Takes `source` out of the audio thread's reach, waits for a callback that may still read it, and
            // releases its chain. With m_windowMutex held, and not while the keeper fills it.
            void releaseChain(PlaybackTrackSource &source);

            // Asks the keeper for the window and waits for it, at most kWindowWaitMs. Message thread; takes no lock.
            bool waitForWindow();

            // Returns once the audio thread cannot still be reading a buffer whose bufferReady it saw before.
            void waitForAudioThreadToLeave() const;

            // The clock the audio thread will render the current state from: a pending seek's target, or the clock.
            juce::int64 clockToRenderFrom(const PlaybackState &state) const;

            friend struct MixPlaybackEngineTestAccess;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MixPlaybackEngine)
        };

    } // namespace audio
} // namespace jucyaudio
