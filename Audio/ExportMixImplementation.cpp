/*
  ==============================================================================

    MixExporter.cpp
    Created: 1 Jun 2025 8:08:15pm
    Author:  GersonKurz

  ==============================================================================
*/

#include <Audio/ExportMixImplementation.h>
#include <Audio/AudioUtils.h>
#include <Utils/AssortedUtils.h>
#include <Database/Includes/Constants.h>
#include <Utils/UiUtils.h>

namespace
{
    /// @brief The file a render writes to before it has earned the name the user asked for.
    ///
    /// Beside the target and not in a temporary directory: the two then resolve through the same
    /// parent and are on one filesystem whatever that parent is, so committing is a replace in place
    /// and never a copy. A system temp directory is routinely on another volume, where it would be.
    ///
    /// The suffix is appended to the whole name rather than replacing the extension, so "mix.wav"
    /// renders to "mix.wav.jucyaudio-part" and a stray one after a crash still says what it was going
    /// to be.
    std::filesystem::path partialExportPathFor(const std::filesystem::path &target)
    {
        auto partial{target};
        partial += ".jucyaudio-part";
        return partial;
    }
} // namespace

namespace jucyaudio
{
    namespace audio
    {
        using namespace database;

        ActiveTrackSource::ActiveTrackSource(TrackId id, const TrackInfo *ti, const MixTrack *mtd, juce::AudioFormatManager &formatManager,
                                             [[maybe_unused]] double targetSampleRate, [[maybe_unused]] int targetNumChannels)
            : trackId{id},
              trackInfoPtr{ti},
              mixTrackDefPtr{mtd}
        {
            const auto trackPath{trackInfoPtr->reconstructFullPath()};
            juce::File sourceFile{pathToString(trackPath)};
            reader.reset(formatManager.createReaderFor(sourceFile));
            if (reader)
            {
                readerSource = std::make_unique<juce::AudioFormatReaderSource>(reader.get(), false /*don't delete reader*/);

                // TODO: Setup resampling if reader->sampleRate != targetSampleRate or reader->numChannels != targetNumChannels
                // if (reader->sampleRate != targetSampleRate || reader->numChannels != targetNumChannels) {
                //    resamplerSource = std::make_unique<juce::ResamplingAudioSource>(readerSource.get(), false, targetNumChannels);
                //    resamplerSource->setResamplingRatio(reader->sampleRate / targetSampleRate);
                //    // The 'source' to call getNextAudioBlock on would then be resamplerSource.get()
                // }
                // For now, assume readerSource is what we use.
                // Prepare readerSource for reading
                // readerSource->prepareToPlay(processingBlockSize, targetSampleRate); // Example block size
            }
            else
            {
                spdlog::error("MTE: Failed to create reader for track ID {} ({})", id, pathToString(trackPath));
            }
        }

        ExportMixImplementation::ExportMixImplementation(MixId mixId, const ActiveExportSettings &settings,
                                                         MixExporterProgressCallback progressCallback)
            : MixProjectLoader{},
              m_progressCallback{progressCallback},
              m_settings{settings},
              m_renderTargetPath{partialExportPathFor(settings.outputPath)},
              m_totalMixDurationMs{Duration_t::zero()},
              m_totalOutputSamples{0}
        {
            std::ignore = reportProgress(0.0f, "Starting export...");

            loadMix(mixId);
        }

        ExportResult ExportMixImplementation::run()
        {
            using OperationStep = bool (ExportMixImplementation::*)();

            struct OperationDefinition
            {
                std::string_view name;
                OperationStep step;
            };

            const std::array<OperationDefinition, 5> steps{{
                {"Calculate Mix Duration", &ExportMixImplementation::calculateMixDuration},
                {"Calculate Total Output Samples", &ExportMixImplementation::calculateTotalOutputSamples},
                {"Setup Juce AudioFormatManage & Writer", &ExportMixImplementation::setupAudioFormatManagerAndWriter},
                {"Preparing active track sources", &ExportMixImplementation::prepareActiveTrackSources},
                {"Run Mixing Loop", &ExportMixImplementation::runMixingLoop},
            }};

            // The constructor reports "Starting export..." before any of this, and a caller may refuse
            // it. Nothing has been written yet, so there is nothing to discard - but the export must
            // not go on to write the first block after being told to stop.
            if (m_cancelRequested)
            {
                const auto errorMsg{std::string{"The export was cancelled before it began."}};
                fail(errorMsg);
                return ExportResult::Failure(errorMsg);
            }

            using clock = std::chrono::steady_clock;
            for (const auto &opdef : steps)
            {
                const auto start = clock::now();
                spdlog::info("MTE: beginning operation '{}'", opdef.name);
                bool success = (this->*(opdef.step))();
                const auto end = clock::now();
                const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
                if (!success)
                {
                    auto errorMsg = std::format("Operation '{}' failed after {} ms ({}).", opdef.name, duration, durationToString((Duration_t)duration));
                    std::ignore = reportProgress(1.0f, "Error: " + errorMsg);
                    fail(errorMsg);

                    // Whatever was rendered goes, and the file the user already had is untouched
                    // because nothing has been written to it - see renderTargetPath.
                    releaseOutput();
                    discardRenderTarget();
                    return ExportResult::Failure(errorMsg);
                }
                else
                {
                    spdlog::info("MTE: Operation '{}' completed successfully in {} ms ({}).", opdef.name, duration, durationToString((Duration_t)duration));
                }
            }

            // Closed before it is moved: the writer holds the stream, and on Windows a file cannot be
            // renamed while it is open. Closing is also where the last buffered bytes are written, so
            // it can fail - and a render that could not be finished must not replace a complete file.
            if (!releaseOutput())
            {
                const auto errorMsg{std::format("The mix could not be written out completely to {}.", pathToString(m_renderTargetPath))};
                std::ignore = reportProgress(1.0f, "Error: " + errorMsg);
                fail(errorMsg);
                discardRenderTarget();
                return ExportResult::Failure(errorMsg);
            }

            // The last gate, and the one that makes the contract true rather than nearly true. The
            // mixing loops stop the moment they are refused, but the format's own "export complete"
            // notification comes after the last block, where there is nothing left to return an answer
            // to. A refusal there still has to stop the rendered file replacing what the user had.
            //
            // Asked here rather than only read here. releaseOutput() above patches and re-reads a WAV
            // header, or flushes and closes an MP3 stream - real work, and on a large file not
            // instant. A cancel during it would be invisible to a gate that only consulted what the
            // last report happened to leave behind, and the file would replace the user's on the
            // strength of an answer given before the question was current. So the caller is asked once
            // more, immediately before the commit, and this is the last moment at which stopping still
            // costs the user nothing.
            if (!reportProgress(1.0f, "Saving the exported file..."))
            {
                const auto errorMsg{std::string{"The export was cancelled; the rendered file was discarded."}};
                fail(errorMsg);
                discardRenderTarget();
                return ExportResult::Failure(errorMsg);
            }

            if (!commitRenderTarget())
            {
                const auto errorMsg{std::format("The mix rendered but could not be moved to {}.", pathToString(m_settings.outputPath))};
                std::ignore = reportProgress(1.0f, "Error: " + errorMsg);
                fail(errorMsg);
                return ExportResult::Failure(errorMsg);
            }

            return ExportResult::Success(static_cast<int>(m_failedTracks.size()));
        }

        bool ExportMixImplementation::reportProgress(float progress, const std::string &message)
        {
            if (m_progressCallback && !m_progressCallback(progress, message))
            {
                m_cancelRequested = true;
            }
            return !m_cancelRequested;
        }

        bool ExportMixImplementation::blockReportDue(bool lastBlock)
        {
            const auto now{std::chrono::steady_clock::now()};
            if (!lastBlock && m_lastBlockReport && now - *m_lastBlockReport < std::chrono::milliseconds{50})
            {
                return false;
            }
            m_lastBlockReport = now;
            return true;
        }

        bool ExportMixImplementation::commitRenderTarget()
        {
            // JUCE rather than std::filesystem::rename, and the same reason MixRecoveryM3U gives for
            // the same choice: rename does not reliably replace an existing destination on Windows.
            // replaceFileIn uses Win32 ReplaceFile where the target exists and a plain move where it
            // does not, so the previous file survives a failure either way.
            //
            // No copy-and-delete fallback. An earlier version had one for a cross-device rename, which
            // cannot arise here - the partial sits beside the target, so both resolve through the same
            // parent and are on one filesystem whatever that parent is - and a copy that truncates the
            // destination and then fails would destroy exactly the file this exists to preserve. If the
            // replacement cannot be done, the previous export is left alone and the export says so.
            const juce::File partial{ui::jucePathFromFs(m_renderTargetPath)};
            const juce::File target{ui::jucePathFromFs(m_settings.outputPath)};
            if (!partial.replaceFileIn(target))
            {
                spdlog::error("MTE: could not put {} in place; the file that was already there is untouched.", pathToString(m_settings.outputPath));
                discardRenderTarget();
                return false;
            }

            return true;
        }

        void ExportMixImplementation::discardRenderTarget()
        {
            std::error_code ec;
            if (std::filesystem::remove(m_renderTargetPath, ec); ec)
            {
                // Worth saying, not worth failing over: the export has already reported what happened
                // to it, and a leftover .jucyaudio-part names what it was going to be.
                spdlog::warn("MTE: could not remove {}: {}", pathToString(m_renderTargetPath), ec.message());
            }
        }
        void ExportMixImplementation::calculateTrackPositions()
        {
            m_trackPositions.clear();
            m_trackPositions.resize(m_mixTracks.size());

            // Through the shared walk in MixInfo.h. Every row is positioned, including one whose track
            // cannot be resolved: its position comes from the mix's own attach points, so it holds its
            // place rather than pulling everything after it earlier.
            //
            // Not because this exporter ever renders such a mix - prepareActiveTrackSources refuses
            // the whole export when a row has no TrackInfo, so the unresolved case never reaches the
            // renderer. It is so that the total this class reports, the length the editor shows, the
            // M3U export, playback and the timeline are one answer computed once, rather than five
            // that happen to agree while every track resolves.
            const auto starts{database::calculateMixTrackStarts(m_mixTracks)};

            for (size_t i = 0; i < m_mixTracks.size(); ++i)
            {
                const auto &mixTrack = m_mixTracks[i];
                const auto *trackInfo = getTrackInfoForId(mixTrack.trackId);

                TrackTimelinePosition pos;
                pos.startTime = starts[i];

                if (trackInfo)
                {
                    pos.resolved = true;
                    pos.endTime = pos.startTime + mixTrack.getEffectiveDuration(trackInfo->duration);
                }
                else
                {
                    // No audio to place, so nothing to end. Left unresolved rather than given a
                    // zero-length end, because the mix's total is the maximum of these and a row that
                    // sits past the last audible sample would stretch it.
                    spdlog::warn("Track info not found for track ID {} during position calculation", mixTrack.trackId);
                    pos.endTime = pos.startTime;
                }

                m_trackPositions[i] = pos;

                spdlog::debug("Track at index {} (ID {}) positioned at [{}, {}]{}",
                    i,
                    mixTrack.trackId,
                    durationToString(pos.startTime),
                    durationToString(pos.endTime),
                    pos.resolved ? "" : " (unresolved)");
            }
        }

        bool ExportMixImplementation::calculateMixDuration()
        {
            assert(m_totalMixDurationMs == Duration_t::zero());
            if (m_mixTracks.empty())
            {
                return fail("MTE: No mix tracks found for mix ID " + std::to_string(m_mixId));
            }

            // Calculate timeline positions for all tracks using ATTACH model
            calculateTrackPositions();

            // The total through the shared walk rather than a maximum over the positions above. Same
            // rule, one implementation - and the maximum would have had to know to ignore a row that
            // could not be resolved, whose endTime is only a placeholder.
            m_totalMixDurationMs = database::calculateMixDuration(m_mixTracks,
                [this](TrackId trackId) -> std::optional<Duration_t>
                {
                    const auto *trackInfo = getTrackInfoForId(trackId);
                    if (!trackInfo)
                    {
                        return std::nullopt;
                    }
                    return trackInfo->duration;
                });

            if (m_totalMixDurationMs <= Duration_t::zero())
            {
                return fail("MTE: Total mix duration is zero or negative for mix ID " + std::to_string(m_mixId));
            }
            spdlog::info("MTE: Total mix duration is {} ms ({})", m_totalMixDurationMs.count(), durationToString(m_totalMixDurationMs));
            return true;
        }

        // @brief Calculate the total number of output samples based on the mix duration and output sample rate.
        // Analyze tracks to determine actual max SR/Channels or if resampling is needed.
        // For now, we'll assume sources will be resampled/mixed to outputSampleRate()/outputNumChannels() by JUCE if needed.
        bool ExportMixImplementation::calculateTotalOutputSamples()
        {
            m_totalOutputSamples = static_cast<juce::int64>((m_totalMixDurationMs.count() / 1000.0) * outputSampleRate());
            spdlog::info("MTE: Total estimated output samples: {}", m_totalOutputSamples);
            return true;
        }

        // @brief Setup the JUCE AudioFormatManager and create an AudioFormatWriter for the target file.
        bool ExportMixImplementation::setupAudioFormatManagerAndWriter()
        {
            return onSetupAudioFormatManagerAndWriter();
        }

        // @brief This is more complex than the A/B stitch. We need to manage multiple sources
        // potentially active at the same time, placed correctly on the output timeline.
        bool ExportMixImplementation::runMixingLoop()
        {
            return onRunMixingLoop();
        }

        // @brief Apply MixTrack's internal fades, volume, and crossfade logic
        bool ExportMixImplementation::applyMixTrackSpecs(const MixTrack &mixTrackDef, const SampleContext &context, juce::AudioBuffer<float> &masterOutputBlock,
                                                         const juce::AudioBuffer<float> &sourceTrackBlock)
        {
            for (juce::int64 s_idx_in_block = 0; s_idx_in_block < context.numSamplesToReadFromSource; ++s_idx_in_block)
            {
                const juce::int64 currentSampleInOutputTimeline = context.readStartInOutputTimeline + s_idx_in_block;
                const juce::int64 currentSampleInThisMixTrack =
                    currentSampleInOutputTimeline - context.trackMixStartSamples; // 0 to trackFileEffectiveDurationSamples

                // Back to a time in the file, which is what envelope times count from: the row starts at its
                // cueStart in it (#229).
                const Duration_t timeInTrack{
                    mixTrackDef.cueStart + Duration_t{static_cast<int64_t>((currentSampleInThisMixTrack * 1000.0) / outputSampleRate())}};

                // Get volume from envelope interpolation
                float envelopeGain = interpolateVolumeFromEnvelope(mixTrackDef.envelopePoints, timeInTrack);

                // Apply per-track gain adjustment.
                // Note: No clamping here - intentional design choice to match real-time playback.
                // Gains > 1.0 are allowed; clipping prevention is the user's responsibility.
                envelopeGain *= mixTrackDef.gainAdjustment;

                // Add to master output block
                const juce::int64 targetSampleInMasterBlock = currentSampleInOutputTimeline - context.currentBlockStartTimeSamples;
                if (targetSampleInMasterBlock >= 0 && targetSampleInMasterBlock < context.samplesToProcessInThisBlock)
                {
                    if (s_idx_in_block < 5 && context.samplesWrittenTotal < 8192)
                    {
                        spdlog::debug("MTE DEBUG: s_idx_in_block: {}, timeInTrack: {}ms, envelopeGain: {}", s_idx_in_block, timeInTrack.count(), envelopeGain);
                        if (sourceTrackBlock.getNumChannels() > 0)
                        {
                            spdlog::debug("MTE DEBUG: sourceSample[0]: {}", sourceTrackBlock.getSample(0, (int)s_idx_in_block));
                        }
                    }

                    // sourceTrackBlock was filled starting at destStartOffset in contributeFromActiveSource
                    // destStartOffset = readStartInOutputTimeline - currentBlockStartTimeSamples
                    for (unsigned int chan = 0; chan < outputNumChannels(); ++chan)
                    {
                        const int actualSourceIndex = (int)(context.readStartInOutputTimeline - context.currentBlockStartTimeSamples) + (int)s_idx_in_block;
                        masterOutputBlock.addSample(chan, (int)targetSampleInMasterBlock, sourceTrackBlock.getSample(chan, actualSourceIndex) * envelopeGain);
                    }
                }
            }
            return true; // Successfully processed this mix track
        }


        bool ExportMixImplementation::fail(const std::string &errorMessage)
        {
            spdlog::error("MTE: {}", errorMessage);
            // Through reportProgress like every other report, so there is one place that talks to the
            // callback. The answer is meaningless here - this is the failure being announced - which is
            // why it is ignored rather than checked.
            std::ignore = reportProgress(1.0f, "Error: " + errorMessage);
            return false;
        }

        bool ExportMixImplementation::prepareActiveTrackSources()
        {
            m_activeSources.clear();
            for (const auto &mixTrackDef : m_mixTracks)
            {
                if (const auto trackInfo{getTrackInfoForId(mixTrackDef.trackId)})
                {
                    // m_activeSources.emplace_back(mixTrackDef.trackId, trackInfo, &mixTrackDef, m_formatManager, outputSampleRate(),
                    // outputNumChannels()); Better: use a map for easier lookup if needed, though iterating a vector is fine for a few tracks. For now,
                    // let's build a vector. The order might matter if we rely on previous.
                    m_activeSources.emplace_back(
                        ActiveTrackSource{mixTrackDef.trackId, trackInfo, &mixTrackDef, m_formatManager, outputSampleRate(), (int)outputNumChannels()});

                    if (!m_activeSources.back().reader)
                    { // Check if reader creation failed in constructor
                        return fail("MTE: Failed to prepare reader for track " + std::to_string(mixTrackDef.trackId));
                    }
                }
                else
                {
                    return fail("MTE: TrackInfo not found for track ID " + std::to_string(mixTrackDef.trackId) + " during source preparation.");
                }
            }
            // Optional: Prepare all sources for playback
            // for (auto& source : m_activeSources) {
            //     if (source.readerSource) { // And resampler if used
            //         source.readerSource->prepareToPlay(processingBlockSize, outputSampleRate());
            //     }
            // }
            return true;
        }

        namespace
        {
            /// @brief Reads a track whose sample rate is not the output's, resampled by linear interpolation.
            ///
            /// Output sample i is the source at (firstOutputSampleInTrack + i) * sourceRate / outputRate, plus
            /// the cue start in source samples. The position comes from where the sample is in the track, not from where the
            /// export's blocks fall: deriving it per block, from a whole number of source samples and a start
            /// rounded down, left it wrong by up to a sample and set it again every 4096 samples (#197).
            ///
            /// The source is read in sequence. What a block needs from before the end of the last read is
            /// taken from the window, and a few samples between that end and the block's first are read and
            /// not used, so a block that follows the last one never makes the reader seek.
            ///
            /// @param window The track's source samples from the last call; updated.
            /// @param destination Filled from destStart for count samples, in every channel. Silence where
            ///        the position is before the file starts (a negative cue start) or past its end.
            /// @return false when the reader failed.
            bool readResampled(juce::AudioFormatReader &reader,
                ResampleWindow &window,
                juce::AudioBuffer<float> &destination,
                int destStart,
                int count,
                juce::int64 firstOutputSampleInTrack,
                double outputRate,
                Duration_t cueStart)
            {
                // In whole numbers up to the one division, so that a position that is exactly a source sample
                // comes out as exactly that - the file's first sample under a negative cue start, which the
                // silence check below decides on. A product and a sum that are each exact are the same with
                // and without a fused multiply-add, which arm64 compilers emit for this; multiplying by a
                // rounded ratio and then adding the cue start is not, and came out a hair below zero there.
                const double cueOffset = static_cast<double>(cueStart.count()) * reader.sampleRate * outputRate / 1000.0;
                const auto positionOf = [&](int i)
                {
                    return (static_cast<double>(firstOutputSampleInTrack + i) * reader.sampleRate + cueOffset) / outputRate;
                };

                // Every source sample from the one under the first position to the one after the last.
                const auto firstNeeded = static_cast<juce::int64>(std::floor(positionOf(0)));
                const auto endNeeded = static_cast<juce::int64>(std::floor(positionOf(count - 1))) + 2;

                // Does this block follow the last one? Then it starts in the window or a little after it -
                // after it when the source has more than two samples for each output sample.
                constexpr juce::int64 largestSkip = 64;
                const bool continues = window.end > window.start && firstNeeded >= window.start && firstNeeded - window.end <= largestSkip;
                const auto newStart = continues ? juce::jmin(firstNeeded, window.end) : firstNeeded;
                const auto readFrom = continues ? window.end : firstNeeded;
                const auto newEnd = juce::jmax(endNeeded, readFrom);
                const auto kept = static_cast<int>(readFrom - newStart);
                const auto total = static_cast<int>(newEnd - newStart);

                // As wide as the source, although only its first two channels are used: a reader may write
                // through its own channel map, which is not limited to the channels it was asked for.
                const int sourceChannels = juce::jmax(1, static_cast<int>(reader.numChannels));
                const int usedChannels = juce::jmin(sourceChannels, 2);
                if (window.samples.getNumChannels() < sourceChannels || window.samples.getNumSamples() < total)
                {
                    window.samples.setSize(sourceChannels, juce::jmax(total, window.samples.getNumSamples()), true, false, true);
                }
                for (int channel = 0; channel < window.samples.getNumChannels(); ++channel)
                {
                    // The end of the last read moves to the front, and what is read now goes behind it.
                    float *samples = window.samples.getWritePointer(channel);
                    if (kept > 0)
                    {
                        // Nothing to move when what is kept is already at the front, and std::copy must not
                        // be given a destination inside its source range.
                        if (const auto from = static_cast<int>(newStart - window.start); from > 0)
                        {
                            std::copy(samples + from, samples + from + kept, samples);
                        }
                    }
                    std::fill(samples + kept, samples + total, 0.0f);
                }

                // The reader gives silence for what lies before the file. It is not asked for what lies
                // past the end: the cleared samples are that silence.
                const auto available = juce::jmin(newEnd, reader.lengthInSamples) - readFrom;
                if (available > 0 && !reader.read(&window.samples, kept, static_cast<int>(available), readFrom, true, sourceChannels > 1))
                {
                    window.start = window.end = 0;
                    return false;
                }
                window.start = newStart;
                window.end = newEnd;

                for (int channel = 0; channel < destination.getNumChannels(); ++channel)
                {
                    // A mono source goes to every output channel.
                    const float *source = window.samples.getReadPointer(juce::jmin(channel, usedChannels - 1));
                    float *out = destination.getWritePointer(channel, destStart);
                    for (int i = 0; i < count; ++i)
                    {
                        // Before the file starts there is silence, right up to its first sample: nothing of
                        // that sample is interpolated into the output samples in front of it.
                        if (positionOf(i) < 0.0)
                        {
                            out[i] = 0.0f;
                            continue;
                        }
                        const double position = positionOf(i) - static_cast<double>(newStart);
                        const auto index = static_cast<int>(position);
                        const auto fraction = static_cast<float>(position - index);
                        out[i] = source[index] + fraction * (source[index + 1] - source[index]);
                    }
                }
                return true;
            }
        } // namespace

        // Renamed and takes an ActiveTrackSource
        bool ExportMixImplementation::contributeFromActiveSource(size_t trackIndex, const SampleContext &overallContext,
                                                                 juce::AudioBuffer<float> &masterOutputBlock)
        {
            // Get the source and position data using the track's index in the mix.
            //
            // The two are indexed alike only because prepareActiveTrackSources refuses the whole
            // export when any track cannot be resolved, so m_activeSources is either as long as
            // m_mixTracks or the export never reaches here. m_trackPositions holds every row,
            // resolved or not. Anything that makes the export tolerate an unresolvable track has to
            // give the sources their row index rather than rely on the two lining up.
            ActiveTrackSource& activeSource = m_activeSources[trackIndex];
            const TrackTimelinePosition& trackPos = m_trackPositions[trackIndex];

            const MixTrack &mixTrackDef = *activeSource.mixTrackDefPtr;
            const TrackInfo &trackInfo = *activeSource.trackInfoPtr;
            juce::AudioFormatReader *reader = activeSource.reader.get();

            // --- Calculate timing for *this specific track* based on calculated positions ---
            juce::int64 trackMixStartSamples = static_cast<juce::int64>((trackPos.startTime.count() / 1000.0) * outputSampleRate());

            // Use effective duration from cue points
            Duration_t trackFileEffectiveDurationMs = mixTrackDef.getEffectiveDuration(trackInfo.duration);
            const juce::int64 trackFileEffectiveDurationSamples =
                static_cast<juce::int64>((trackFileEffectiveDurationMs.count() / 1000.0) * outputSampleRate());
            juce::int64 trackMixEndSamples = trackMixStartSamples + trackFileEffectiveDurationSamples;

            // --- Check if this track is active in the current masterOutputBlock ---
            if (trackMixEndSamples <= overallContext.currentBlockStartTimeSamples || trackMixStartSamples >= overallContext.currentBlockEndTimeSamples)
            {
                return true; // Not active in this block
            }

            // --- Track is active: Use its pre-opened reader ---
            // Create buffer with reader's actual channel count first
            const int readerChannels = reader->numChannels;
            
            // Debug logging for mono tracks
            if (readerChannels == 1)
            {
                spdlog::debug("MTE: Processing MONO track ID {} - reader channels: {}, output channels: {}",
                    mixTrackDef.trackId, readerChannels, outputNumChannels());
            }

            juce::int64 readStartInOutputTimeline = juce::jmax(overallContext.currentBlockStartTimeSamples, trackMixStartSamples);
            juce::int64 readEndInOutputTimeline = juce::jmin(overallContext.currentBlockEndTimeSamples, trackMixEndSamples);
            juce::int64 numSamplesToReadForThisTrackInBlock = readEndInOutputTimeline - readStartInOutputTimeline;

            if (numSamplesToReadForThisTrackInBlock <= 0)
            {
                spdlog::warn("Track ID {} has no samples to read in current block ({} - {}). Skipping.", mixTrackDef.trackId,
                             overallContext.currentBlockStartTimeSamples, overallContext.currentBlockEndTimeSamples);
                return true;
            }
            
            // Create buffers with the ACTUAL number of samples we'll read, not the full block size
            const juce::int64 samplesToReadFromFile = numSamplesToReadForThisTrackInBlock;

            // Resize reusable buffers only if needed (avoids per-block heap allocation)
            if (m_tempReadBuffer.getNumChannels() < readerChannels || m_tempReadBuffer.getNumSamples() < (int)samplesToReadFromFile)
            {
                m_tempReadBuffer.setSize(readerChannels, (int)samplesToReadFromFile, false, false, true);
            }
            m_tempReadBuffer.clear();

            // Resize output buffer only if needed
            const int neededSamples = (int)overallContext.samplesToProcessInThisBlock;
            if (m_sourceTrackBlock.getNumChannels() < (int)outputNumChannels() || m_sourceTrackBlock.getNumSamples() < neededSamples)
            {
                m_sourceTrackBlock.setSize(outputNumChannels(), neededSamples, false, false, true);
            }
            m_sourceTrackBlock.clear();

            // SampleContext for this specific track's contribution within the block
            SampleContext trackContext = overallContext;
            trackContext.numSamplesToReadFromSource = numSamplesToReadForThisTrackInBlock;
            trackContext.readStartInOutputTimeline = readStartInOutputTimeline;
            trackContext.trackMixStartSamples = trackMixStartSamples;
            trackContext.trackFileEffectiveDurationSamples = trackFileEffectiveDurationSamples;

            // A track at another sample rate is resampled, and takes its own way through. Everything from
            // here to the end of the function is the track whose samples are the output's samples.
            constexpr double epsilon = 1e-9;
            if (std::abs(reader->sampleRate - outputSampleRate()) > epsilon)
            {
                if (!readResampled(*reader,
                        activeSource.resampleWindow,
                        m_sourceTrackBlock,
                        static_cast<int>(readStartInOutputTimeline - overallContext.currentBlockStartTimeSamples),
                        static_cast<int>(numSamplesToReadForThisTrackInBlock),
                        readStartInOutputTimeline - trackMixStartSamples,
                        outputSampleRate(),
                        mixTrackDef.cueStart))
                {
                    spdlog::error(
                        "MTE: Failed to read samples for track ID {} from source file: {}", mixTrackDef.trackId, pathToString(trackInfo.reconstructFullPath()));
                    return false;
                }
                return applyMixTrackSpecs(mixTrackDef, trackContext, masterOutputBlock, m_sourceTrackBlock);
            }

            // Account for cueStart when reading from file
            // If cueStart > 0, we skip that portion of the file
            // If cueStart < 0, we're in a pre-silence region (output silence before audio starts)
            juce::int64 positionWithinEffectiveRegion = (readStartInOutputTimeline - trackMixStartSamples) * reader->sampleRate / outputSampleRate();
            juce::int64 cueStartSamples = static_cast<juce::int64>((mixTrackDef.cueStart.count() / 1000.0) * reader->sampleRate);
            juce::int64 filePosition = positionWithinEffectiveRegion + cueStartSamples;

            // Handle pre-silence region (negative cueStart)
            juce::int64 preSilenceSamplesAtSourceRate = 0;
            juce::int64 actualSamplesToReadFromFile = samplesToReadFromFile;
            juce::int64 readOffsetInSourceFileSamples = filePosition;

            if (filePosition < 0)
            {
                preSilenceSamplesAtSourceRate = -filePosition;
                if (preSilenceSamplesAtSourceRate >= samplesToReadFromFile)
                {
                    // Entire block is pre-silence - buffer already cleared, skip to envelope/mixing
                    actualSamplesToReadFromFile = 0;
                    readOffsetInSourceFileSamples = 0;
                }
                else
                {
                    // Partial pre-silence: read fewer samples, starting from file position 0
                    actualSamplesToReadFromFile = samplesToReadFromFile - preSilenceSamplesAtSourceRate;
                    readOffsetInSourceFileSamples = 0;
                }
            }

            // Debug logging for mono tracks - show what we're reading
            int destStartOffset = (int)(readStartInOutputTimeline - overallContext.currentBlockStartTimeSamples);
            // Always log the first few blocks for mono tracks to debug the issue
            if (readerChannels == 1 && overallContext.currentBlockStartTimeSamples < 20000)
            {
                spdlog::info("MTE-MONO-DEBUG: track {} - readOffset={}, numSamples={}, destOffset={}, blockStart={}, trackStart={}, readerSR={}, outputSR={}", 
                    mixTrackDef.trackId, readOffsetInSourceFileSamples, numSamplesToReadForThisTrackInBlock, destStartOffset,
                    overallContext.currentBlockStartTimeSamples, trackMixStartSamples, reader->sampleRate, outputSampleRate());
            }

            // If entire block is pre-silence, skip reading
            if (actualSamplesToReadFromFile <= 0)
            {
                // Buffer already cleared - silence will be mixed. Skip to next track.
                return true;
            }

            // Calculate actual output samples (accounting for pre-silence and sample rate conversion)
            juce::int64 actualSamplesToOutputForThisTrack = numSamplesToReadForThisTrackInBlock;
            if (preSilenceSamplesAtSourceRate > 0)
            {
                juce::int64 preSilenceSamplesAtOutputRate = (preSilenceSamplesAtSourceRate * outputSampleRate()) / reader->sampleRate;
                destStartOffset += (int)preSilenceSamplesAtOutputRate;
                actualSamplesToOutputForThisTrack -= preSilenceSamplesAtOutputRate;
            }

            // Read into temp buffer with proper channel count
            // For mono files, we should only read the left channel (true, false)
            // For stereo files, we read both channels (true, true)
            const auto readSuccess = reader->read(&m_tempReadBuffer, 0, (int)actualSamplesToReadFromFile, readOffsetInSourceFileSamples, true, readerChannels > 1);
            
            if (readSuccess)
            {
                const float* sourceData0 = m_tempReadBuffer.getReadPointer(0);
                const float* sourceData1 = (readerChannels > 1) ? m_tempReadBuffer.getReadPointer(1) : nullptr;

                // Copy/convert from temp buffer to stereo output (outputNumChannels() is always 2)
                if (readerChannels == 1)
                {
                    // Mono to stereo: duplicate the mono channel
                    // Debug: Check if we have actual data
                    float maxSample = 0.0f;
                    for (int i = 0; i < std::min(100, (int)actualSamplesToOutputForThisTrack); ++i)
                    {
                        maxSample = std::max(maxSample, std::abs(sourceData0[i]));
                    }
                    spdlog::debug("MTE: Mono track {} - max sample in first 100: {}, copying {} samples to offset {}",
                        mixTrackDef.trackId, maxSample, actualSamplesToOutputForThisTrack, destStartOffset);

                    m_sourceTrackBlock.copyFrom(0, destStartOffset, sourceData0, (int)actualSamplesToOutputForThisTrack);
                    m_sourceTrackBlock.copyFrom(1, destStartOffset, sourceData0, (int)actualSamplesToOutputForThisTrack);
                }
                else // readerChannels == 2
                {
                    // Stereo to stereo: direct copy
                    m_sourceTrackBlock.copyFrom(0, destStartOffset, sourceData0, (int)actualSamplesToOutputForThisTrack);
                    m_sourceTrackBlock.copyFrom(1, destStartOffset, sourceData1, (int)actualSamplesToOutputForThisTrack);
                }
            }
            else
            {
                const auto trackPath{trackInfo.reconstructFullPath()};
                spdlog::error("MTE: Failed to read samples for track ID {} from source file: {}", mixTrackDef.trackId, pathToString(trackPath));
                return false;
            }

            return applyMixTrackSpecs(mixTrackDef, trackContext, masterOutputBlock, m_sourceTrackBlock);
        }

    } // namespace audio
} // namespace jucyaudio
