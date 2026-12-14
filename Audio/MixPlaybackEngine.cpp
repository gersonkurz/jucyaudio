#include <Audio/MixPlaybackEngine.h>
#include <Audio/AudioUtils.h>
#include <Utils/AssortedUtils.h>
#include <Utils/UiUtils.h>
#include <Database/Includes/Constants.h>
#include <spdlog/spdlog.h>
#include <chrono>
#include <thread>
#include <unordered_map>

namespace jucyaudio
{
    namespace audio
    {
        namespace
        {
            // How far ahead each prepared source is read, in seconds of its own audio. Long enough that a state
            // rebuilt during playback finds its buffers still valid where the audio thread places it.
            constexpr double kReadAheadSeconds{4.0};

            // How far ahead of the clock a source that has not started yet is prepared, in seconds. Every source
            // starting within it is, however many start together.
            constexpr double kLookaheadSeconds{2.0};

            // How long the message thread waits for the keeper to fill the window before it starts playback, or
            // publishes a rebuilt state, without it. Bounded, so a slow read does not hold the UI.
            constexpr int kWindowWaitMs{250};

            // How much the keeper reads per source per turn, in samples, so one turn does not keep a request
            // waiting for long.
            constexpr int kFillChunk{8192};

            std::shared_ptr<const PlaybackState::RowGains> makeRowGains(const std::vector<MixTrack> &mixTracks)
            {
                auto gains = std::make_shared<PlaybackState::RowGains>();
                gains->reserve(mixTracks.size());
                for (const auto &mixTrack : mixTracks)
                {
                    gains->push_back({mixTrack.gainAdjustment, mixTrack.envelopePoints});
                }
                return gains;
            }
        } // namespace

        std::shared_ptr<PlaybackState> MixPlaybackEngine::buildPlaybackState(MixProjectLoader* mixLoader)
        {
            if (!mixLoader)
            {
                spdlog::error("[PlaybackEngine] buildPlaybackState -> mixLoader is null");
                return nullptr;
            }

            // Create new PlaybackState wrapped in shared_ptr
            auto state = std::make_shared<PlaybackState>();
            spdlog::info("[PlaybackEngine] buildPlaybackState -> Created new PlaybackState");

            // Copy TrackInfo data from MixProjectLoader
            const auto& mixTracks = mixLoader->getMixTracks();
            state->trackInfos.reserve(mixTracks.size());

            for (const auto& mixTrack : mixTracks)
            {
                if (const auto* trackInfo = mixLoader->getTrackInfoForId(mixTrack.trackId))
                {
                    state->trackInfos.push_back(*trackInfo);  // Copy TrackInfo by value
                }
            }

            // Build O(1) lookup map for TrackInfo (avoids O(n²) linear searches)
            std::unordered_map<TrackId, const TrackInfo*> trackInfoMap;
            trackInfoMap.reserve(state->trackInfos.size());
            for (const auto& ti : state->trackInfos)
            {
                trackInfoMap[ti.trackId] = &ti;
            }

            // Calculate track start times using the ATTACH model. Through the shared walk in
            // MixInfo.h, so this agrees with the timeline, the exporters and the stored length by
            // there being one implementation rather than by five of them being written alike.
            state->trackStartTimes = database::calculateMixTrackStarts(mixTracks);
            state->rowGains.store(makeRowGains(mixTracks));

            // Calculate total duration using O(1) map lookups
            // Use effective duration from cue points
            Duration_t maxEndTime{0};
            for (size_t i = 0; i < mixTracks.size(); ++i)
            {
                const auto& mixTrack = mixTracks[i];
                auto it = trackInfoMap.find(mixTrack.trackId);
                if (it != trackInfoMap.end())
                {
                    Duration_t trackStartTime = state->trackStartTimes[i];
                    Duration_t trackEndTime = trackStartTime + mixTrack.getEffectiveDuration(it->second->duration);
                    maxEndTime = std::max(maxEndTime, trackEndTime);
                }
            }
            state->totalDuration = maxEndTime;

            // Build PlaybackTrackSource objects (only if engine is prepared)
            if (m_isPrepared)
            {
                spdlog::debug("[PlaybackEngine] buildPlaybackState -> Engine is prepared, creating track sources");
                state->trackSources.reserve(mixTracks.size());

                // Salvage already-warmed readers from the current state so a rebuild (attach
                // edit, track removal, ...) reuses their MP3 frame tables instead of creating
                // fresh readers that must re-scan on the audio thread. Only fully-warmed
                // readers are eligible: a still-warming reader would race the warm thread.
                // Safe: the audio thread never reaches a reader; a source's ReadAheadSource reads it, only on the
                // read-ahead thread, and copying the shared_ptr here just bumps its atomic refcount. A warm thread
                // never reads a reused reader: it warms only the readers not warmed yet.
                std::unordered_map<TrackId, std::shared_ptr<juce::AudioFormatReader>> reusableReaders;
                if (auto oldState = m_currentPlaybackState.load())
                {
                    for (const auto &s : oldState->trackSources)
                        if (s && s->reader && s->warmed.load(std::memory_order_acquire))
                            reusableReaders.emplace(s->trackId, s->reader);
                }

                for (size_t i = 0; i < mixTracks.size(); ++i)
                {
                    const auto& mixTrack = mixTracks[i];
                    auto it = trackInfoMap.find(mixTrack.trackId);
                    if (it == trackInfoMap.end())
                    {
                        spdlog::error("[PlaybackEngine] buildPlaybackState -> TrackInfo not found for trackId={}; this track will be silent", mixTrack.trackId);
                        continue;
                    }
                    const auto* trackInfo = it->second;

                    auto source = std::make_unique<PlaybackTrackSource>(mixTrack.trackId, i, trackInfo, mixTrack);

                    std::shared_ptr<juce::AudioFormatReader> reused;
                    if (auto rit = reusableReaders.find(mixTrack.trackId); rit != reusableReaders.end())
                        reused = rit->second;

                    if (source->prepare(m_formatManager, m_sampleRate, state->trackStartTimes[i], std::move(reused)))
                    {
                        state->trackSources.push_back(std::move(source));
                    }
                    else
                    {
                        spdlog::error("[PlaybackEngine] buildPlaybackState -> Failed to prepare track source for trackId={}", mixTrack.trackId);
                    }
                }
                state->indexSources();
            }

            // Pre-build MP3 seek indexes off the audio thread so scrubbing doesn't stall the
            // realtime callback. Reused readers are already warmed; this only touches new
            // (first-seen) readers, and only while paused. setPaused(false) asks the pool to stop and does not
            // wait: a warm thread reads only a reader it has claimed, and the keeper prepares a source only once
            // it has claimed its reader itself, so the two never read one at once (#151).
            //
            // Bounded on two axes so a huge mix (e.g. 1000+ tracks) can't explode: at most
            // kMaxEagerWarm tracks, in timeline order (you play from the start), via a pool of
            // at most hardware_concurrency workers. Un-warmed tracks simply pay JUCE's
            // forward-scan on their first seek - slower, but they always play.
            const bool warmInBackground = m_isPaused.load(std::memory_order_acquire);
            if (warmInBackground)
            {
                constexpr size_t kMaxEagerWarm = 32;
                auto toWarm = std::make_shared<std::vector<PlaybackTrackSource *>>();
                for (auto &s : state->trackSources)
                {
                    if (s && !s->warmed.load(std::memory_order_acquire))
                    {
                        toWarm->push_back(s.get());
                        if (toWarm->size() >= kMaxEagerWarm)
                            break;
                    }
                }

                if (!toWarm->empty())
                {
                    PlaybackState *raw = state.get();
                    auto nextIndex = std::make_shared<std::atomic<size_t>>(0);
                    state->inWarmForTest = m_inWarmForTest;
                    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
                    const unsigned workers = std::min<unsigned>(hw, static_cast<unsigned>(toWarm->size()));
                    state->warmActive.store(static_cast<int>(workers));
                    for (unsigned w = 0; w < workers; ++w)
                    {
                        state->warmThreads.emplace_back(
                            [raw, toWarm, nextIndex]
                            {
                                for (;;)
                                {
                                    if (raw->warmStop.load(std::memory_order_acquire))
                                        break;
                                    const size_t i = nextIndex->fetch_add(1, std::memory_order_relaxed);
                                    if (i >= toWarm->size())
                                        break;
                                    auto *source = (*toWarm)[i];
                                    // Taken by the keeper: it reads this reader now, and it plays unwarmed.
                                    if (!source->claimReader(PlaybackTrackSource::kReaderWarming))
                                        continue;
                                    if (raw->inWarmForTest)
                                        raw->inWarmForTest(source->mixTrackIndex);
                                    source->warmSeekIndex(raw->warmStop);
                                    source->readerUser.store(PlaybackTrackSource::kReaderFree);
                                }
                                // The last thing this thread does with the state.
                                raw->warmActive.fetch_sub(1);
                            });
                    }
                }
            }

            // While playing, the keeper prepares and fills the window of the new state before it is published, so
            // a rebuild (an edit during playback) does not leave a gap. The wait is bounded; while paused,
            // setPaused(false) waits instead.
            if (m_isPrepared && !warmInBackground)
            {
                m_pendingState.store(state);
                std::ignore = waitForWindow();
                m_pendingState.store(nullptr);
            }

            spdlog::debug("[PlaybackEngine] buildPlaybackState -> Exit (state created with {} tracks, {} sources)",
                         state->trackInfos.size(), state->trackSources.size());

            return state;
        }

        void PlaybackState::indexSources()
        {
            sourcesByStart.clear();
            for (const auto &source : trackSources)
            {
                sourcesByStart.push_back(source.get());
            }
            // Attach points can start a later row before the rows ahead of it.
            std::ranges::stable_sort(sourcesByStart, {}, &PlaybackTrackSource::startSampleAtTargetRate);
            latestEndByStart.clear();
            juce::int64 latestEnd{std::numeric_limits<juce::int64>::min()};
            for (const auto *source : sourcesByStart)
            {
                latestEnd = std::max(latestEnd, source->endSampleAtTargetRate);
                latestEndByStart.push_back(latestEnd);
            }
        }

        std::span<PlaybackTrackSource *const> PlaybackState::sourcesAround(juce::int64 fromSample, juce::int64 toSample) const
        {
            // ponytail: a source that plays on past many later ones keeps them all in the range while it plays; an
            // interval tree if a mix like that has enough rows for it to matter.
            const auto first = static_cast<size_t>(std::ranges::upper_bound(latestEndByStart, fromSample) - latestEndByStart.begin());
            const auto last = static_cast<size_t>(std::ranges::partition_point(sourcesByStart,
                                                      [toSample](const PlaybackTrackSource *source)
                                                      {
                                                          return source->startSampleAtTargetRate < toSample;
                                                      }) -
                                                  sourcesByStart.begin());
            return std::span{sourcesByStart}.subspan(first, std::max(first, last) - first);
        }

        void MixPlaybackEngine::collectGarbage(bool wait)
        {
            // use_count() == 1: m_garbage is the only holder. Nothing can take a new reference to a retired state:
            // the audio thread and the keeper load only the current (or pending) one. warmActive == 0: its warm
            // threads have finished, so its destructor joins them without waiting for a read (#151).
            std::unique_lock garbageLock{m_garbageMutex, std::defer_lock};
            if (wait)
            {
                garbageLock.lock();
            }
            else if (!garbageLock.try_lock())
            {
                return;
            }
            std::erase_if(m_garbage,
                [](const std::shared_ptr<PlaybackState> &state)
                {
                    return state.use_count() == 1 && state->warmActive.load() == 0;
                });
        }

        void MixPlaybackEngine::retire(std::shared_ptr<PlaybackState> state)
        {
            if (state)
            {
                // Its warm threads stop after the read they are in; it is freed once they have.
                state->warmStop.store(true, std::memory_order_release);
                std::lock_guard garbageLock{m_garbageMutex};
                m_garbage.push_back(std::move(state));
            }
            // A callback still rendering it, or the keeper in a turn with it, keeps it; the keeper's next turn
            // frees it then.
            collectGarbage(true);
        }

        PlaybackTrackSource::PlaybackTrackSource(TrackId id, size_t index, const TrackInfo *ti, const MixTrack& mt)
            : trackId{id},
              mixTrackIndex{index},
              trackInfo{ti},
              mixTrack{mt}  // Copy MixTrack by value
        {
        }

        bool PlaybackTrackSource::prepare(
            juce::AudioFormatManager &formatManager, double targetSampleRate, Duration_t trackStartTime, std::shared_ptr<juce::AudioFormatReader> reusedReader)
        {
            const auto trackPath{trackInfo->reconstructFullPath()};
            juce::File sourceFile{ui::jucePathFromFs(trackPath)};

            // Check if filename has special characters
            const bool hasSpecialChars = trackInfo->filename.find('{') != std::string::npos ||
                                        trackInfo->filename.find('}') != std::string::npos;

            if (hasSpecialChars) {
                spdlog::debug("Track {} has special chars in filename: {}",
                            trackId, trackInfo->filename);
                spdlog::debug("Full reconstructed path: {}", trackPath.string());
                spdlog::debug("JUCE file path: {}", sourceFile.getFullPathName().toStdString());
            }

            spdlog::debug("Preparing track {} from file: {}",
                        trackId, trackPath.string());

            if (!sourceFile.exists())
            {
                spdlog::error("[AUDIO DEBUG] File does not exist: {}", trackPath.string());
                return false;
            }

            const bool didReuse = (reusedReader != nullptr);
            if (didReuse)
            {
                // Inherited from the previous PlaybackState: its MP3 frame table is already
                // built, so seeks stay fast and no re-warm is needed.
                reader = std::move(reusedReader);
                spdlog::info("[MP3-WARM] Reusing warmed reader for track {}", trackId);
            }
            else
            {
                reader.reset(formatManager.createReaderFor(sourceFile));
            }

            if (!reader)
            {
                spdlog::error("[AUDIO DEBUG] Failed to create reader for: {}", trackPath.string());
                return false;
            }

            // Log detailed audio format information
            spdlog::debug("Track {} audio format: channels={}, sampleRate={}, bitsPerSample={}, formatName={}",
                        trackId,
                        reader->numChannels,
                        reader->sampleRate,
                        reader->bitsPerSample,
                        reader->getFormatName().toStdString());

            const auto channels = static_cast<int>(reader->numChannels);
            buffered = std::make_unique<ReadAheadSource>(*reader, static_cast<int>(reader->sampleRate * kReadAheadSeconds));

            if (std::abs(reader->sampleRate - targetSampleRate) > 0.01)
            {
                spdlog::debug("Track {} needs resampling from {} to {} Hz",
                            trackId, reader->sampleRate, targetSampleRate);
                resampler = std::make_unique<juce::ResamplingAudioSource>(buffered.get(), false, channels);
                resampler->setResamplingRatio(reader->sampleRate / targetSampleRate);
            }
            else
            {
                spdlog::debug("Track {} no resampling needed (rate={})",
                            trackId, reader->sampleRate);
            }

            // Pre-calculate sample positions at target sample rate (avoids per-block math)
            // Use effective duration from cue points
            startSampleAtTargetRate = static_cast<juce::int64>((trackStartTime.count() / 1000.0) * targetSampleRate);
            const auto effectiveDuration = mixTrack.getEffectiveDuration(trackInfo->duration);
            const auto durationSamples = static_cast<juce::int64>((effectiveDuration.count() / 1000.0) * targetSampleRate);
            endSampleAtTargetRate = startSampleAtTargetRate + durationSamples;

            // Store cueStart in SOURCE sample rate (reader's rate) for file read offset calculations
            cueStartSamples = static_cast<juce::int64>((mixTrack.cueStart.count() / 1000.0) * reader->sampleRate);

            // MP3 seeks are O(n) forward-decodes until the frame table is built; defer that
            // to a background warm-up. Other formats seek instantly. A reused reader is
            // already warmed, so leave it marked warmed.
            if (!didReuse && reader->getFormatName().containsIgnoreCase("mp3"))
                warmed.store(false, std::memory_order_release);

            return true;
        }

        void PlaybackTrackSource::warmSeekIndex(const std::atomic<bool> &stopFlag)
        {
            if (!reader || reader->lengthInSamples <= 1152)
            {
                warmed.store(true, std::memory_order_release);
                return;
            }

            const auto startMs = juce::Time::getMillisecondCounterHiRes();

            // Reading at an advancing position drives the same forward frame scan the audio
            // thread would otherwise hit on the first seek - but off the realtime thread. Small
            // (~10s) chunks keep a stop request (play pressed, state teardown) responsive: a
            // pending stop is noticed within roughly one chunk's decode.
            juce::AudioBuffer<float> scratch(std::max(1, static_cast<int>(reader->numChannels)), 1152);
            const juce::int64 len = reader->lengthInSamples;
            const juce::int64 step = std::max<juce::int64>(1, static_cast<juce::int64>(reader->sampleRate) * 10);

            for (juce::int64 pos = step; pos < len; pos += step)
            {
                if (stopFlag.load(std::memory_order_acquire))
                    return;  // aborted; leave warmed=false, this reader won't be reused
                reader->read(&scratch, 0, 1152, pos, true, true);
            }
            // A stop that comes after the last step skips the tail as well, and the index is not complete: a rebuild
            // must not reuse this reader as warmed, or a seek into the tail scans forward on the read-ahead thread (#216).
            if (stopFlag.load(std::memory_order_acquire))
                return;
            reader->read(&scratch, 0, 1152, len - 1152, true, true);

            warmed.store(true, std::memory_order_release);
            spdlog::info("[MP3-WARM] Built seek index for track {} ({} samples) in {:.1f} ms",
                        trackId, len, juce::Time::getMillisecondCounterHiRes() - startMs);
        }

        ReadAheadSource::ReadAheadSource(juce::AudioFormatReader &reader, int capacitySamples)
            : m_reader{reader},
              m_capacity{std::max(capacitySamples, 1)}
        {
        }

        void ReadAheadSource::prepareToPlay(int, double)
        {
            m_ring.setSize(static_cast<int>(std::max(m_reader.numChannels, 1u)), m_capacity);
            m_ring.clear();
            // The consumer copies through these, never through m_ring: AudioBuffer keeps a flag that a write to it
            // (the producer's) updates, which a copy from it (the consumer's) would read.
            m_channels.clear();
            for (int channel = 0; channel < m_ring.getNumChannels(); ++channel)
            {
                m_channels.push_back(m_ring.getWritePointer(channel));
            }
            // A new epoch, so nothing filled before a release counts as buffered.
            m_epoch.store((m_epoch.load() + 1) & kEpochMask);
        }

        void ReadAheadSource::releaseResources()
        {
            m_channels.clear();
            m_ring.setSize(0, 0);
        }

        void ReadAheadSource::getNextAudioBlock(const juce::AudioSourceChannelInfo &info)
        {
            const int wanted = info.numSamples;
            if (wanted <= 0)
            {
                return;
            }
            const auto position = m_readPosition.load(std::memory_order_relaxed);
            const auto published = m_published.load(std::memory_order_acquire);
            int available = 0;
            if (static_cast<std::uint32_t>(published >> kEndBits) == m_epoch.load(std::memory_order_relaxed) && !m_channels.empty())
            {
                const auto end = static_cast<juce::int64>(published & kEndMask);
                available = static_cast<int>(std::clamp(end - position, juce::int64{0}, juce::int64{wanted}));
            }

            const int ringChannels = static_cast<int>(m_channels.size());
            const int first = static_cast<int>(position % m_capacity);
            const int head = std::min(available, m_capacity - first);
            for (int channel = 0; channel < info.buffer->getNumChannels(); ++channel)
            {
                // A mono file is read into every output channel, as AudioFormatReader::read does.
                if (ringChannels > 0)
                {
                    const float *from = m_channels[static_cast<size_t>(std::min(channel, ringChannels - 1))];
                    float *to = info.buffer->getWritePointer(channel, info.startSample);
                    juce::FloatVectorOperations::copy(to, from + first, head);
                    juce::FloatVectorOperations::copy(to + head, from, available - head);
                }
                if (available < wanted)
                {
                    info.buffer->clear(channel, info.startSample + available, wanted - available);
                }
            }

            // On, in the same epoch, whether or not anything was there: the mix keeps time, and a fill that is
            // under way for this position is still valid for the next block when it is published. Release: the
            // producer may now overwrite the slots just read.
            m_readPosition.store(position + wanted, std::memory_order_release);
        }

        void ReadAheadSource::setReadPosition(juce::int64 position)
        {
            const auto current = m_readPosition.load(std::memory_order_relaxed);
            const auto published = m_published.load(std::memory_order_acquire);
            const auto epoch = m_epoch.load(std::memory_order_relaxed);
            const bool sameEpoch = static_cast<std::uint32_t>(published >> kEndBits) == epoch;
            if (sameEpoch && position >= current && position <= static_cast<juce::int64>(published & kEndMask))
            {
                // Forward within what is buffered, or the same position: keep it.
                m_readPosition.store(position, std::memory_order_release);
                return;
            }
            // The position before the epoch: a producer that sees the new epoch also sees where it starts.
            m_readPosition.store(position, std::memory_order_release);
            m_epoch.store((epoch + 1) & kEpochMask, std::memory_order_release);
        }

        bool ReadAheadSource::fill(int maxSamples)
        {
            if (m_channels.empty() || maxSamples <= 0)
            {
                return false;
            }
            const auto publish = [this](std::uint32_t epoch)
            {
                m_published.store((std::uint64_t{epoch} << kEndBits) | (static_cast<std::uint64_t>(m_fillEnd) & kEndMask), std::memory_order_release);
            };

            const auto epoch = m_epoch.load(std::memory_order_acquire);
            if (epoch != m_fillEpoch)
            {
                // Restart where the consumer now reads. Nothing is buffered for this epoch until it is filled.
                m_fillEpoch = epoch;
                m_fillEnd = m_readPosition.load(std::memory_order_acquire);
                publish(epoch);
            }
            const auto readPosition = m_readPosition.load(std::memory_order_acquire);
            // The consumer is past the filled end after blocks it found nothing for; the samples in between are
            // never read, so the fill goes on from where it is read.
            m_fillEnd = std::max(m_fillEnd, readPosition);
            const auto room = readPosition + m_capacity - m_fillEnd;
            const int count = static_cast<int>(std::min<juce::int64>(room, maxSamples));
            if (count <= 0)
            {
                return false;
            }

            // In at most two pieces, around the end of the ring. A piece the reader could not read is silence:
            // a reader that fails may leave the slots as they were, holding audio from a lap before.
            const int first = static_cast<int>(m_fillEnd % m_capacity);
            const int head = std::min(count, m_capacity - first);
            const auto readPiece = [this](int slot, int samples, juce::int64 from)
            {
                if (samples > 0 && !m_reader.read(&m_ring, slot, samples, from, true, true))
                {
                    m_ring.clear(slot, samples);
                }
            };
            readPiece(first, head, m_fillEnd);
            readPiece(0, count - head, m_fillEnd + head);
            m_fillEnd += count;
            publish(epoch);
            return room > count;
        }

        bool ReadAheadSource::isBuffered(int samples) const
        {
            return isBufferedAt(m_readPosition.load(), samples);
        }

        bool ReadAheadSource::isBufferedAt(juce::int64 position, int samples) const
        {
            const auto published = m_published.load(std::memory_order_acquire);
            return static_cast<std::uint32_t>(published >> kEndBits) == m_epoch.load() && position >= m_readPosition.load() &&
                   static_cast<juce::int64>(published & kEndMask) - position >= samples;
        }

        MixPlaybackEngine::MixPlaybackEngine()
        {
            m_formatManager.registerBasicFormats();
            m_isPaused = true;
            m_readAheadThread.startThread();
            m_readAheadThread.addTimeSliceClient(&m_windowKeeper);
        }

        MixPlaybackEngine::~MixPlaybackEngine()
        {
            // The keeper first, so it does not reach for a state while they go. This waits for a turn under way,
            // and so for a read it is in: the reader belongs to a state, which must outlive the read.
            m_readAheadThread.removeTimeSliceClient(&m_windowKeeper);
            unloadMix();
            {
                std::lock_guard garbageLock{m_garbageMutex};
                m_garbage.clear();
            }
            m_readAheadThread.stopThread(2000);
        }

        int MixPlaybackEngine::WindowKeeper::useTimeSlice()
        {
            // Retired states first, while this thread holds no reference to one.
            engine.collectGarbage(false);

            // The window is chosen, and buffers are prepared, placed and released, under m_windowMutex. The reads
            // that fill them are not: a read that takes long holds up neither a device call nor a control call.
            std::shared_ptr<PlaybackState> pending;
            std::shared_ptr<PlaybackState> current;
            std::vector<PlaybackTrackSource *> toFill;
            std::uint64_t ticket{0};
            bool requested{false};
            std::function<void()> inReadForTest;
            // Whether the window of the state checked for readiness has every source prepared.
            bool complete{true};
            {
                // Only tried: this turn is skipped while releaseResources or prepareToPlay holds it.
                std::unique_lock windowLock{engine.m_windowMutex, std::try_to_lock};
                if (!windowLock.owns_lock() || !engine.m_isPrepared.load())
                {
                    return 20;
                }
                ticket = engine.m_windowRequested.load();
                requested = ticket > engine.m_windowServed.load();
                if (engine.m_isPaused.load() && !requested)
                {
                    return 20;
                }

                // A pending state is one being built during playback; it is filled before it is published, and is
                // what a request waits for. Both are held until the end of the turn, so the sources filled outside
                // the lock outlive their fill.
                pending = engine.m_pendingState.load();
                current = engine.m_currentPlaybackState.load();
                if (engine.m_inTurnForTest)
                {
                    engine.m_inTurnForTest();
                }
                inReadForTest = engine.m_inReadForTest;
                if (pending)
                {
                    complete = engine.keepWindow(*pending, engine.clockToRenderFrom(*pending), false, toFill);
                }
                if (current)
                {
                    const bool currentComplete = engine.keepWindow(*current, engine.clockToRenderFrom(*current), true, toFill);
                    complete = pending ? complete : currentComplete;
                }
            }

            // No lock held. Nothing else prepares or releases a source: releaseResources leaves one marked
            // `filling` prepared, and this turn releases it below. The audio thread may place a source it can read,
            // which the ring allows during a fill.
            if (inReadForTest)
            {
                inReadForTest();
            }
            bool more = false;
            for (auto *source : toFill)
            {
                more = source->buffered->fill(kFillChunk) || more;
            }

            std::lock_guard windowLock{engine.m_windowMutex};
            for (auto *source : toFill)
            {
                source->filling = false;
                if (!engine.m_isPrepared.load() && source->chainPrepared)
                {
                    // The device was released during the fill.
                    engine.releaseChain(*source);
                }
            }
            bool ready = false;
            if (complete && engine.m_isPrepared.load())
            {
                // At the clock now, which has moved on since the window was chosen if the mix is playing.
                ready = pending ? engine.windowReady(*pending, engine.clockToRenderFrom(*pending))
                                : current && engine.windowReady(*current, engine.clockToRenderFrom(*current));
            }
            if (ready && requested)
            {
                engine.m_windowServed.store(ticket);
            }
            return more || (requested && !ready) ? 1 : 20;
        }

        juce::int64 MixPlaybackEngine::sourcePositionAt(const PlaybackTrackSource &source, juce::int64 clockSamples) const
        {
            if (!source.reader)
            {
                return 0;
            }
            if (clockSamples >= source.startSampleAtTargetRate)
            {
                // Account for cueStart when calculating file position
                const auto positionInTrack = clockSamples - source.startSampleAtTargetRate;
                const auto positionInSource = static_cast<juce::int64>(positionInTrack * source.reader->sampleRate / m_sampleRate);
                return std::max(juce::int64{0}, positionInSource + source.cueStartSamples);
            }
            // Before this track starts - position at cueStart (or 0 if negative cueStart)
            return std::max(juce::int64{0}, source.cueStartSamples);
        }

        void MixPlaybackEngine::placeSource(PlaybackTrackSource &source, juce::int64 clockSamples)
        {
            const auto position = sourcePositionAt(source, clockSamples);
            source.currentPositionInSourceSamples = position;
            if (source.buffered)
            {
                // A buffer already holding this position stays valid.
                source.buffered->setReadPosition(position);
            }
            // Note: ResamplingAudioSource's internal buffer is not reset here.
            // prepareToPlay() would reset it but is not RT-safe (allocates).
            // This may cause brief interpolation artifacts (~one block) on seek.
        }

        bool MixPlaybackEngine::keepWindow(PlaybackState &state, juce::int64 clockSamples, bool published, std::vector<PlaybackTrackSource *> &toFill)
        {
            bool complete{true};

            // Every source playing at the clock or starting within kLookaheadSeconds of it, however many start
            // together, in whatever row order.
            const auto horizon = clockSamples + static_cast<juce::int64>(kLookaheadSeconds * m_sampleRate);
            // The audio thread places every source at clockSamples before it reads this state again: a seek it has
            // not applied yet, or a state it has not rendered. A prepared source of the published state is placed
            // there first by this thread while paused, so it is filled where it will be read. A pending state's are
            // not: it may be published while this turn runs, and the audio thread places them itself at its first
            // block. (Preparing and releasing are safe either way: the audio thread reads no source whose
            // bufferReady is false.)
            const bool placing = hasPendingSeek() || !state.positioned.load();
            const bool mayMove = published && m_isPaused.load();
            for (auto &source : state.trackSources)
            {
                if (!source || !source->buffered)
                {
                    continue;
                }
                const bool inWindow = source->endSampleAtTargetRate > clockSamples && source->startSampleAtTargetRate <= horizon;
                if (inWindow && !source->chainPrepared && !source->claimReader(PlaybackTrackSource::kReaderInChain))
                {
                    // A warm thread is reading its file. Asked to stop once playback starts, it lets go within one
                    // read; a later turn prepares the source then.
                    complete = false;
                }
                else if (inWindow && !source->chainPrepared)
                {
                    // Not readable by the audio thread yet, so this thread may place it. The audio thread places it
                    // again at its own clock before reading it: the same position keeps the buffer, a later one
                    // within it skips ahead.
                    source->getAudioSource()->prepareToPlay(m_blockSize, m_sampleRate);
                    source->chainPrepared = true;
                    placeSource(*source, clockSamples);
                    source->needsPlacement.store(true);
                    source->bufferReady.store(true);
                }
                else if (!inWindow && source->chainPrepared)
                {
                    releaseChain(*source);
                }
                else if (inWindow && placing && mayMove && source->buffered->getReadPosition() != sourcePositionAt(*source, clockSamples))
                {
                    // Prepared, and about to be placed somewhere else, such as a seek back within the same source
                    // while paused: placed now, so it is filled where it will be read. Taken out of the audio
                    // thread's reach first, as for a release, in case a callback from before the pause is in flight
                    // or the pause has just ended.
                    source->bufferReady.store(false);
                    waitForAudioThreadToLeave();
                    placeSource(*source, clockSamples);
                    source->needsPlacement.store(true);
                    source->bufferReady.store(true);
                }

                if (source->chainPrepared)
                {
                    source->filling = true;
                    toFill.push_back(source.get());
                }
            }
            return complete;
        }

        bool MixPlaybackEngine::windowReady(const PlaybackState &state, juce::int64 clockSamples) const
        {
            // A state the audio thread has not rendered yet: it places each source at its clock at the first block,
            // and during playback that clock moves on while a rebuild waits, past where the source entered the
            // window. So the block is counted from there, with one more block as a scheduling margin: one configured
            // block of samples the old state may render between this check and the new state being published (a
            // device callback can render several), not a longer delay there. A rendered state is read on from the
            // read position, where keepWindow has also placed a paused seek's sources.
            const bool unrendered = !state.positioned.load();
            for (const auto &source : state.trackSources)
            {
                if (!source || !source->chainPrepared)
                {
                    continue;
                }
                const int block = sourceSamplesPerBlock(*source);
                const bool buffered =
                    unrendered ? source->buffered->isBufferedAt(sourcePositionAt(*source, clockSamples), 2 * block) : source->buffered->isBuffered(block);
                if (!buffered)
                {
                    return false;
                }
            }
            return true;
        }

        int MixPlaybackEngine::sourceSamplesPerBlock(const PlaybackTrackSource &source) const
        {
            if (!source.resampler || !source.reader)
            {
                return m_blockSize;
            }
            // What juce::ResamplingAudioSource::getNextAudioBlock asks its input for, with the ratio prepare() set.
            return juce::roundToInt(m_blockSize * source.reader->sampleRate / m_sampleRate) + 3;
        }

        void MixPlaybackEngine::releaseChain(PlaybackTrackSource &source)
        {
            source.bufferReady.store(false);
            waitForAudioThreadToLeave();
            source.getAudioSource()->releaseResources();
            source.chainPrepared = false;
            source.needsPlacement.store(false);
            source.readerUser.store(PlaybackTrackSource::kReaderFree);
        }

        bool MixPlaybackEngine::waitForWindow()
        {
            const auto ticket = m_windowRequested.fetch_add(1) + 1;
            m_readAheadThread.moveToFrontOfQueue(&m_windowKeeper);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{kWindowWaitMs};
            while (m_windowServed.load() < ticket)
            {
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    spdlog::warn("[PlaybackEngine] The read-ahead window was not ready within {} ms; playback starts without it", kWindowWaitMs);
                    m_windowWaitsTimedOutForTest.fetch_add(1);
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            return true;
        }

        void MixPlaybackEngine::waitForAudioThreadToLeave() const
        {
            // A callback that started before bufferReady was cleared may still be reading; one that starts after
            // cannot, because it reads bufferReady after setting m_inCallback (both sequentially consistent).
            if (!m_inCallback.load())
            {
                return;
            }
            const auto seen = m_callbacksCompleted.load();
            while (m_inCallback.load() && m_callbacksCompleted.load() == seen)
            {
                std::this_thread::sleep_for(std::chrono::microseconds{200});
            }
        }

        juce::int64 MixPlaybackEngine::clockToRenderFrom(const PlaybackState &state) const
        {
            if (hasPendingSeek())
            {
                const auto target = std::clamp(Duration_t{m_targetPositionMs.load(std::memory_order_relaxed)}, Duration_t{0}, state.totalDuration);
                return static_cast<juce::int64>((target.count() / 1000.0) * m_sampleRate);
            }
            return m_currentPositionSamples.load(std::memory_order_acquire);
        }

        bool MixPlaybackEngine::loadMix(MixProjectLoader *mixLoader)
        {
            if (!mixLoader)
            {
                spdlog::error("[PlaybackEngine] loadMix -> mixLoader is null");
                return false;
            }

            m_mixLoader = mixLoader;

            // Build new PlaybackState (shared_ptr)
            auto newState = buildPlaybackState(mixLoader);
            if (!newState)
            {
                spdlog::error("[PlaybackEngine] loadMix -> Failed to build PlaybackState");
                return false;
            }

            // Swap in the new state; the old one is freed once nothing renders it.
            retire(m_currentPlaybackState.exchange(newState));

            spdlog::info("[PlaybackEngine] loadMix -> Exit (success)");
            return true;
        }

        bool MixPlaybackEngine::updateRowGains(const MixProjectLoader &mixLoader)
        {
            const auto state = m_currentPlaybackState.load();
            const auto &mixTracks = mixLoader.getMixTracks();
            // Every row has its source: a row whose file could not be opened when the state was built gets another
            // try only from a rebuild, and a row without a source has nothing here to compare its cues with.
            if (!state || &mixLoader != m_mixLoader || mixTracks.size() != state->trackStartTimes.size() || state->trackSources.size() != mixTracks.size() ||
                database::calculateMixTrackStarts(mixTracks) != state->trackStartTimes)
            {
                return false;
            }
            // Every source still plays what it was built to play. A row without a source is silent whatever its gain.
            for (const auto &source : state->trackSources)
            {
                const auto &row = mixTracks[source->mixTrackIndex];
                const auto *trackInfo = mixLoader.getTrackInfoForId(row.trackId);
                if (row.trackId != source->trackId || row.cueStart != source->mixTrack.cueStart || row.cueEnd != source->mixTrack.cueEnd || !trackInfo ||
                    trackInfo->duration != source->trackInfo->duration)
                {
                    return false;
                }
            }

            // A callback may still hold a table this replaced; it is freed here once none does.
            std::erase_if(state->retiredRowGains,
                [](const auto &gains)
                {
                    return gains.use_count() == 1;
                });
            // Everything that can throw comes before the exchange, so the replaced table always reaches the list and
            // is never left to a callback to free.
            auto gains = makeRowGains(mixTracks);
            state->retiredRowGains.reserve(state->retiredRowGains.size() + 1);
            state->retiredRowGains.push_back(state->rowGains.exchange(std::move(gains)));
            spdlog::debug("[PlaybackEngine] updateRowGains -> new gains for {} rows", mixTracks.size());
            return true;
        }

        void MixPlaybackEngine::unloadMix()
        {
            const juce::ScopedLock lock(m_critSec);
            unloadMixInternal();
        }

        void MixPlaybackEngine::unloadMixInternal()
        {
            spdlog::debug("[PlaybackEngine] unloadMixInternal -> Entry");
            m_isPaused = true;

            retire(m_currentPlaybackState.exchange(std::shared_ptr<PlaybackState>{nullptr}));

            m_mixLoader = nullptr;
            m_currentPositionSamples = 0;

            spdlog::debug("[PlaybackEngine] unloadMixInternal -> Exit");
        }
        
        void MixPlaybackEngine::recalculateTrackPositions()
        {
            if (!m_mixLoader)
            {
                return;
            }

            const juce::ScopedLock lock(m_critSec);

            // Rebuild PlaybackState with updated track positions. Its sources are not placed here: the audio
            // thread places them at its own clock when it first renders the state, so a seek it applies while
            // this rebuild runs is not overwritten by a position read before it.
            auto newState = buildPlaybackState(m_mixLoader);
            if (newState)
            {
                retire(m_currentPlaybackState.exchange(newState));
            }
        }

        void MixPlaybackEngine::setPositionInternal(PlaybackState &state, juce::int64 positionSamples)
        {
            m_currentPositionSamples = positionSamples;

            for (auto &source : state.trackSources)
            {
                if (!source)
                {
                    continue;
                }
                if (source->bufferReady.load())
                {
                    placeSource(*source, positionSamples);
                    source->needsPlacement.store(false);
                }
                else
                {
                    // Not readable yet: recorded, and placed by the audio thread when it enters the window.
                    source->currentPositionInSourceSamples = sourcePositionAt(*source, positionSamples);
                }
            }
        }
        
        void MixPlaybackEngine::setPosition(Duration_t positionMs)
        {
            // Lock-free seek: store target then bump m_seekGeneration (release) so readers seeing the new
            // generation also see the new target.
            m_targetPositionMs.store(positionMs.count(), std::memory_order_relaxed);
            m_seekGeneration.fetch_add(1, std::memory_order_release);
            // The window keeper runs now rather than at its next turn, to prepare the sources around the target.
            m_readAheadThread.moveToFrontOfQueue(&m_windowKeeper);
        }

        Duration_t MixPlaybackEngine::getPosition() const
        {
            double positionSeconds = m_currentPositionSamples.load() / m_sampleRate;
            return Duration_t{static_cast<int64_t>(positionSeconds * 1000.0)};
        }

        void MixPlaybackEngine::setPaused(bool shouldPause)
        {
            spdlog::debug("MixPlaybackEngine::setPaused -> {}", shouldPause);

            // Warm-up runs only while paused. Asked to stop, not waited for (#151): a thread may be in the middle
            // of a read of several seconds of an MP3. The keeper prepares no source whose reader a warm thread
            // still holds, and the window wait below waits for it, bounded.
            if (!shouldPause)
            {
                if (auto state = m_currentPlaybackState.load())
                {
                    state->warmStop.store(true, std::memory_order_release);
                    // The keeper fills the window where the first blocks read it, so playback does not start with a
                    // gap; this waits for it, bounded. Sources already ready keep their place, also when this is an
                    // unpause while playing (a seek through playMixFrom): only the audio thread moves those.
                    if (m_isPrepared.load())
                    {
                        std::ignore = waitForWindow();
                    }
                }
            }

            m_isPaused = shouldPause;
        }

        void MixPlaybackEngine::prepareToPlay(int samplesPerBlockExpected, double sampleRate)
        {
            const juce::ScopedLock lock(m_critSec);

            auto currentPos = m_currentPositionSamples.load();

            {
                // The window keeper reads both under this mutex.
                std::lock_guard windowLock{m_windowMutex};
                m_sampleRate = sampleRate;
                m_blockSize = samplesPerBlockExpected;
            }
            m_isPrepared = true;

            // Pre-allocate scratch buffer for audio callback (stereo, block size)
            // Note: getNextAudioBlock handles larger blocks by chunking, but we allocate
            // the expected size here. The chunking ensures we never exceed this.
            m_scratchBuffer.setSize(2, samplesPerBlockExpected);

            if (m_mixLoader)
            {
                // Rebuild PlaybackState now that we're prepared (creates track sources)
                auto newState = buildPlaybackState(m_mixLoader);
                if (newState)
                {
                    retire(m_currentPlaybackState.exchange(newState));
                }

                if (currentPos > 0)
                {
                    m_currentPositionSamples = currentPos;
                }
            }
        }

        void MixPlaybackEngine::releaseResources()
        {
            const juce::ScopedLock lock(m_critSec);

            {
                std::lock_guard windowLock{m_windowMutex};
                // Under the lock, so the keeper cannot prepare a source again between this loop and the flag.
                m_isPrepared = false;
                if (const auto state = m_currentPlaybackState.load())
                {
                    for (auto &source : state->trackSources)
                    {
                        if (source && source->chainPrepared)
                        {
                            if (source->filling)
                            {
                                // The keeper is reading into it with no lock held; it releases it when the read
                                // returns. Waiting here would hold the device call for as long as the read takes.
                                source->bufferReady.store(false);
                                continue;
                            }
                            releaseChain(*source);
                        }
                    }
                }
            }
            // And the retired states, which hold their buffers until they are freed.
            collectGarbage(true);
        }

        void MixPlaybackEngine::getNextAudioBlock(const juce::AudioSourceChannelInfo &bufferToFill)
        {
            // For the window keeper, which must not release a buffer this callback may be reading.
            struct CallbackScope
            {
                MixPlaybackEngine &engine;
                explicit CallbackScope(MixPlaybackEngine &e)
                    : engine{e}
                {
                    engine.m_inCallback.store(true);
                }
                ~CallbackScope()
                {
                    engine.m_inCallback.store(false);
                    engine.m_callbacksCompleted.fetch_add(1);
                }
            } callbackScope{*this};

            // No m_mixLoader check here: it is a plain pointer the message thread writes, and reading it
            // on this thread was a data race (#102). The published state answers the same question - it
            // is null exactly when no mix is loaded (unloadMixInternal swaps it out before clearing the
            // loader, loadMix sets the loader before publishing it) - and is checked below.
            if (!m_isPrepared || m_isPaused)
            {
                bufferToFill.clearActiveBufferRegion();
                return;
            }

            // Atomic load gets a shared_ptr, incrementing refcount.
            // This prevents deletion even if main thread swaps it out.
            auto state = m_currentPlaybackState.load();
            if (!state)
            {
                bufferToFill.clearActiveBufferRegion();
                return;
            }
            if (m_inCallbackForTest)
            {
                m_inCallbackForTest();
            }

            bufferToFill.clearActiveBufferRegion();

            // Only this thread moves the sources of a published state, so this takes no lock. A state rendered for
            // the first time is placed at the clock, or at a pending seek's target if there is one: placed once, so
            // a buffer filled at the target (setPaused, a rebuild) is not first moved away from it.
            // m_appliedSeekGeneration is updated AFTER setPositionInternal writes m_currentPositionSamples so the
            // keeper thread's clockToRenderFrom() never sees "no pending seek" with the stale pre-seek clock (#232),
            // and any concurrent setPosition() that bumped m_seekGeneration meanwhile is not lost.
            const auto seekGen = m_seekGeneration.load(std::memory_order_acquire);
            const bool seek = seekGen != m_appliedSeekGeneration.load(std::memory_order_relaxed);
            if (!state->positioned.load() || seek)
            {
                state->positioned.store(true);
                auto clock = m_currentPositionSamples.load();
                if (seek)
                {
                    const auto target = std::clamp(Duration_t{m_targetPositionMs.load(std::memory_order_relaxed)}, Duration_t{0}, state->totalDuration);
                    clock = static_cast<juce::int64>((target.count() / 1000.0) * m_sampleRate);
                }
                setPositionInternal(*state, clock);
                if (seek)
                {
                    m_appliedSeekGeneration.store(seekGen, std::memory_order_release);
                }
            }

            juce::int64 startSample = m_currentPositionSamples.load();

            // SAFETY: Process in chunks if host requests more samples than our scratch buffer can handle.
            // This avoids buffer overflow while remaining fully real-time safe (no allocations).
            const int totalSamples = bufferToFill.numSamples;
            int samplesRemaining = totalSamples;
            int outputOffset = 0;

            // Defensive check: prevent infinite loop if m_blockSize is somehow invalid
            if (m_blockSize <= 0)
            {
                return;
            }

            while (samplesRemaining > 0)
            {
                const int chunkSize = std::min(samplesRemaining, m_blockSize);

                // Create a sub-buffer view for this chunk using raw pointers
                // Cap to stereo - this engine only supports up to 2 channels
                const int numChannels = std::min(bufferToFill.buffer->getNumChannels(), 2);
                float* channelPtrs[2];
                for (int ch = 0; ch < numChannels; ++ch)
                {
                    channelPtrs[ch] = bufferToFill.buffer->getWritePointer(ch) + bufferToFill.startSample + outputOffset;
                }
                juce::AudioBuffer<float> chunkBuffer(channelPtrs, numChannels, chunkSize);

                mixActiveTracksForBlock(state, chunkBuffer, startSample, chunkSize);

                startSample += chunkSize;
                outputOffset += chunkSize;
                samplesRemaining -= chunkSize;
            }

            // Note: Visualizer FIFO is now fed by PlaybackController after EQ/Reverb
            // (unified tap point for both single-track and mix playback)

            // Update position using the already-incremented startSample (cleaner than re-loading atomic)
            m_currentPositionSamples = startSample;

            Duration_t currentPosMs = getPosition();
            Duration_t totalDuration = state->totalDuration;
            if (currentPosMs >= totalDuration)
            {
                m_currentPositionSamples = static_cast<juce::int64>((totalDuration.count() / 1000.0) * m_sampleRate);
            }
        }

        void MixPlaybackEngine::mixActiveTracksForBlock(const std::shared_ptr<PlaybackState>& state, juce::AudioBuffer<float> &buffer, juce::int64 startSample, int numSamples)
        {
            // CRITICAL: Audio callback - NO LOCKS, NO ALLOCATION, NO LOGGING
            // State is passed from caller to avoid redundant atomic load and ensure consistency

            if (!state)
            {
                return;  // No mix loaded
            }

            const int numChannels = buffer.getNumChannels();

            // Only the sources around this block, not every source of the mix (safe: the shared_ptr keeps the state,
            // and with it the sources, alive for the duration of this callback). They are added in start order, not
            // row order, so where three or more overlap the float sum can round differently in its last bit.
            const auto sources = state->sourcesAround(startSample, startSample + numSamples);
            m_sourcesVisitedForTest.store(static_cast<int>(sources.size()), std::memory_order_relaxed);
            // Once a block: an edit may publish a new table meanwhile (#217), and this callback keeps the one it took.
            const auto rowGains = state->rowGains.load();
            for (auto *source : sources)
            {
                if (!source->trackInfo || !source->reader)
                {
                    continue;
                }

                // Outside the window, or not yet prepared: nothing to read, and nothing read from the file here.
                if (!source->bufferReady.load())
                {
                    continue;
                }
                if (source->needsPlacement.exchange(false))
                {
                    placeSource(*source, startSample);
                }

                if (!rowGains || source->mixTrackIndex >= rowGains->size())
                {
                    continue;
                }
                const auto &rowGain = (*rowGains)[source->mixTrackIndex];
                const Duration_t cueStart{source->mixTrack.cueStart};

                // Use pre-calculated sample positions (avoids per-block ms-to-samples math)
                const auto trackStartSamples = source->startSampleAtTargetRate;
                const auto trackEndSamples = source->endSampleAtTargetRate;
                const auto trackDurationSamples = trackEndSamples - trackStartSamples;

                const auto blockEndSample = startSample + numSamples;

                if (trackEndSamples <= startSample || trackStartSamples >= blockEndSample)
                {
                    continue;
                }

                const auto trackReadStart = std::max(startSample - trackStartSamples, juce::int64(0));
                const auto trackReadEnd = std::min(blockEndSample - trackStartSamples, trackDurationSamples);
                int samplesToRead = static_cast<int>(trackReadEnd - trackReadStart);

                if (samplesToRead <= 0)
                    continue;

                int outputOffset = static_cast<int>(std::max(trackStartSamples - startSample, juce::int64(0)));

                // Handle pre-silence region (negative cueStart)
                // cueStartSamples is in source rate; convert to target rate for comparison
                juce::int64 preSilenceSamplesAtTargetRate = 0;
                if (source->cueStartSamples < 0 && source->reader)
                {
                    preSilenceSamplesAtTargetRate = static_cast<juce::int64>(
                        (-source->cueStartSamples) * m_sampleRate / source->reader->sampleRate);
                }

                // Calculate how much of this block is pre-silence vs actual audio
                int silenceSamples = 0;
                int audioSamples = samplesToRead;
                if (preSilenceSamplesAtTargetRate > 0 && trackReadStart < preSilenceSamplesAtTargetRate)
                {
                    juce::int64 silenceEnd = std::min(preSilenceSamplesAtTargetRate, trackReadStart + samplesToRead);
                    silenceSamples = static_cast<int>(silenceEnd - trackReadStart);
                    audioSamples = samplesToRead - silenceSamples;
                }

                // Use pre-allocated scratch buffer - just clear the portion we need (no resize)
                const int sourceChannels = source->reader ? source->reader->numChannels : numChannels;
                m_scratchBuffer.clear(0, samplesToRead);

                // Only read audio if we have non-silence samples
                if (audioSamples > 0)
                {
                    // Read into scratch buffer starting after the silence portion
                    juce::AudioSourceChannelInfo trackInfo(&m_scratchBuffer, silenceSamples, audioSamples);

                    if (auto *audioSource = source->getAudioSource())
                    {
                        audioSource->getNextAudioBlock(trackInfo);

                        // Handle mono-to-stereo conversion if needed
                        if (sourceChannels == 1 && numChannels == 2) {
                            // Source is mono but output is stereo - duplicate mono channel to right channel
                            const float* monoIn = m_scratchBuffer.getReadPointer(0) + silenceSamples;
                            float* rightOut = m_scratchBuffer.getWritePointer(1) + silenceSamples;
                            for (int sample = 0; sample < audioSamples; ++sample) {
                                rightOut[sample] = monoIn[sample];
                            }
                        }
                    }
                }

                // The block's part this source covers: outputOffset + samplesToRead <= numSamples by the two
                // clamps above (a source starting inside the block reads at most up to its end; one that started
                // before reads at most numSamples from offset 0), so no sample needs a bounds check (#217).
                jassert(outputOffset >= 0 && outputOffset + samplesToRead <= numSamples);
                const float masterGain = m_masterGain.load();
                const float trackGain = masterGain * rowGain.gainAdjustment;
                float *outLeft = buffer.getWritePointer(0) + outputOffset;
                float *outRight = (numChannels > 1) ? buffer.getWritePointer(1) + outputOffset : nullptr;
                const float *srcLeft = m_scratchBuffer.getReadPointer(0);
                const float *srcRight = (numChannels > 1) ? m_scratchBuffer.getReadPointer(1) : nullptr;

                // Calculate envelope gain at block boundaries (avoids per-sample envelope calls)
                // Envelope times count from the start of the file, and the row starts at its cueStart in it (#229).
                const auto timeInTrack = [&](int sample)
                {
                    return cueStart + Duration_t{static_cast<int64_t>(((trackReadStart + sample) * 1000.0) / m_sampleRate)};
                };
                const Duration_t startTimeInTrack{timeInTrack(0)};
                const Duration_t endTimeInTrack{timeInTrack(samplesToRead - 1)};
                const float startEnvGain = interpolateVolumeFromEnvelope(rowGain.envelopePoints, startTimeInTrack);
                const float endEnvGain = interpolateVolumeFromEnvelope(rowGain.envelopePoints, endTimeInTrack);

                // Between its endpoints the gain is linear only if no envelope point falls between them. A block that
                // holds one - a dip or peak shorter than the block among them - takes the gain sample by sample, as
                // the export does, so the two agree there (#230). A point at the end time counts: the block's last
                // millisecond can start well before its last sample. One at the start time is where the ramp starts, unless
                // the next point has the same time: the envelope steps there, from the first point's volume to the next one's.
                const auto &points = rowGain.envelopePoints;
                bool pointInside = false;
                for (size_t p = 0; p < points.size() && !pointInside; ++p)
                {
                    const auto time = points[p].time;
                    pointInside = (time > startTimeInTrack && time <= endTimeInTrack) ||
                                  (time == startTimeInTrack && p + 1 < points.size() && points[p + 1].time == time);
                }

                // Check if gain is constant across the block (within tolerance)
                const bool constantGain = std::abs(startEnvGain - endEnvGain) < 0.0001f;

                if (pointInside)
                {
                    for (int sample = 0; sample < samplesToRead; ++sample)
                    {
                        const float gain = interpolateVolumeFromEnvelope(rowGain.envelopePoints, timeInTrack(sample)) * trackGain;
                        outLeft[sample] += srcLeft[sample] * gain;
                        if (outRight && srcRight) //-V1051
                        {
                            outRight[sample] += srcRight[sample] * gain;
                        }
                    }
                }
                else if (constantGain)
                {
                    // Constant gain: a vectorised multiply-add.
                    const float gain = startEnvGain * trackGain;
                    juce::FloatVectorOperations::addWithMultiply(outLeft, srcLeft, gain, samplesToRead);
                    if (outRight && srcRight) //-V1051
                    {
                        juce::FloatVectorOperations::addWithMultiply(outRight, srcRight, gain, samplesToRead);
                    }
                }
                else
                {
                    // Gain is changing (fade): linear interpolation, stepped per sample exactly as before.
                    const float gainDelta = (endEnvGain - startEnvGain) / static_cast<float>(samplesToRead - 1);
                    float envGain = startEnvGain;
                    for (int sample = 0; sample < samplesToRead; ++sample)
                    {
                        const float gain = envGain * trackGain;
                        outLeft[sample] += srcLeft[sample] * gain;
                        if (outRight && srcRight) //-V1051
                        {
                            outRight[sample] += srcRight[sample] * gain;
                        }
                        envGain += gainDelta;
                    }
                }
            }
        }

        void MixPlaybackEngine::audioDeviceIOCallbackWithContext(const float *const *inputChannelData,
                                                                 int numInputChannels,
                                                                 float *const *outputChannelData,
                                                                 int numOutputChannels,
                                                                 int numSamples,
                                                                 const juce::AudioIODeviceCallbackContext &context)
        {
            juce::ignoreUnused(inputChannelData, numInputChannels, context);

            juce::AudioBuffer<float> buffer(outputChannelData, numOutputChannels, numSamples);
            
            buffer.clear();
            
            juce::AudioSourceChannelInfo info(&buffer, 0, numSamples);
            getNextAudioBlock(info);
        }

        void MixPlaybackEngine::audioDeviceAboutToStart(juce::AudioIODevice *device)
        {
            if (device)
            {
                prepareToPlay(device->getCurrentBufferSizeSamples(), device->getCurrentSampleRate());
            }
        }

        void MixPlaybackEngine::audioDeviceStopped()
        {
            releaseResources();
        }

    } // namespace audio
} // namespace jucyaudio
