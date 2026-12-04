/*
  ==============================================================================

    MixExporter.cpp
    Created: 1 Jun 2025 8:08:15pm
    Author:  GersonKurz

  ==============================================================================
*/

#include <Audio/ExportMixToMp3.h>
#include <Audio/Plugins/PluginChain.h>
#include <UI/Settings.h>
#include <format>

namespace jucyaudio
{
    namespace audio
    {
        using namespace database;

        ExportMp3MixImplementation::~ExportMp3MixImplementation()
        {
            if (m_lameFlags)
            {
                lame_close(m_lameFlags);
                m_lameFlags = nullptr;
            }
            // m_mp3Buffer and m_outputStream automatically cleaned up
        }

        std::unique_ptr<juce::FileOutputStream> ExportMp3MixImplementation::createRenderStream(const juce::File &target)
        {
            return target.createOutputStream();
        }

        bool ExportMp3MixImplementation::onSetupAudioFormatManagerAndWriter()
        {
            m_formatManager.registerBasicFormats(); // For reading input formats

            // Create output file stream, on the partial file rather than the target: the two steps
            // that can still fail come after this one, and this used to delete the previous export
            // before either of them ran. See ExportMixImplementation::renderTargetPath.
            juce::File outputFile{pathToString(renderTargetPath())};
            if (outputFile.existsAsFile())
            {
                // Left over from an export that was interrupted rather than one that finished.
                outputFile.deleteFile();
            }

            m_outputStream = createRenderStream(outputFile);
            if (!m_outputStream)
            {
                return fail("MTE: Could not create output file stream for " + pathToString(renderTargetPath()));
            }

            // Initialize LAME
            m_lameFlags = lame_init();
            if (!m_lameFlags)
            {
                return fail("MTE: lame_init() failed");
            }

            // Configure LAME settings
            lame_set_in_samplerate(m_lameFlags, static_cast<int>(outputSampleRate()));
            lame_set_num_channels(m_lameFlags, static_cast<int>(outputNumChannels()));
            // *** CBR 320 kbps ***
            lame_set_VBR(m_lameFlags, vbr_off); // turn VBR OFF
            lame_set_brate(m_lameFlags, 320);   // target bitrate, kbit/s
            lame_set_quality(m_lameFlags, 2);   // psy-model quality (0=best, 9=worst)

            // (optional but recommended)
            lame_set_mode(m_lameFlags, JOINT_STEREO); // joint stereo saves a few bits
            
            // Add ID3 tags
            id3tag_init(m_lameFlags);

            // This exporter writes both ID3 tags itself - the v2 below, the v1 after the last frame -
            // so LAME must be told not to write them as well. lame.h: "normaly lame_init_param writes
            // ID3v2 tags into the audio stream. Call lame_set_write_id3tag_automatic(gfp, 0) before
            // lame_init_param to turn off this behaviour and get ID3v2 tag with above function write
            // it yourself into your file."
            //
            // Without this the file gets each tag twice, and the second ID3v2 is queued by
            // lame_init_bitstream *in front of* the placeholder frame. That would put
            // m_lameTagFrameOffset at the start of LAME's copy of the tag rather than at the
            // placeholder, and the seek at the end of the render would write the finished frame over
            // that tag. It only went unnoticed because an export with no metadata produces no ID3v2 at
            // all, which puts the placeholder at offset zero and makes the bookkeeping right by
            // accident.
            lame_set_write_id3tag_automatic(m_lameFlags, 0);

            id3tag_set_artist(m_lameFlags, m_settings.artist.c_str());
            id3tag_set_album(m_lameFlags, m_settings.album.c_str());
            id3tag_set_title(m_lameFlags, m_settings.title.c_str());
            id3tag_set_track(m_lameFlags, m_settings.trackNumber.c_str());
            id3tag_set_year(m_lameFlags, m_settings.year.c_str());
            id3tag_set_genre(m_lameFlags, m_settings.genre.c_str());
            id3tag_set_comment(m_lameFlags, m_settings.comment.c_str());

            // Initialize LAME parameters
            int lame_ret = lame_init_params(m_lameFlags);
            if (lame_ret < 0)
            {
                return fail(std::format("MTE: lame_init_params() failed with code: {}", lame_ret));
            }
            // Ask how large the tag is, then make room for exactly that.
            //
            // The buffer used to be a fixed 10 KiB, which is a read past its end waiting to happen:
            // lame.h says the return is "number of bytes copied into buffer, or number of bytes
            // rquired if buffer 'size' is too small", and `id3tag.c` bears that out - it returns
            // tag_size without touching the buffer when the buffer is short. So an oversized tag left
            // the array untouched and handed write() a length larger than the array, which reads off
            // the end of the stack and into the user's file. A comment field has no length limit
            // between the export dialog and here, so the size is the user's to choose.
            //
            // Querying with a null buffer is the documented way to ask, and is what LAME's own
            // id3tag_write_v2 does with the same pair of calls.
            const size_t id3v2Needed = lame_get_id3v2_tag(m_lameFlags, nullptr, 0);
            if (id3v2Needed > 0)
            {
                std::vector<unsigned char> id3v2(id3v2Needed);
                const size_t id3bytes = lame_get_id3v2_tag(m_lameFlags, id3v2.data(), id3v2.size());
                if (id3bytes > id3v2Needed)
                {
                    // The same test LAME makes after its own second call: a return larger than the
                    // buffer means the tag grew between the two and nothing was copied.
                    return fail(std::format("MTE: the ID3v2 tag asked for {} bytes and then wanted {}", id3v2Needed, id3bytes));
                }
                if (!m_outputStream->write(id3v2.data(), id3bytes))
                {
                    return fail("MTE: could not write the ID3v2 tag to " + pathToString(renderTargetPath()));
                }
            }

            // Everything LAME emits from here on starts with the placeholder frame it reserves for
            // its own tag, so this is where the finished tag has to go back. See the comment on the
            // member: with an ID3v2 tag in front, that offset is not zero and nothing else records it.
            m_lameTagFrameOffset = m_outputStream->getPosition();
            spdlog::debug("LAME initialized: SR={}, Channels={}, Mode={}", lame_get_in_samplerate(m_lameFlags), lame_get_num_channels(m_lameFlags),
                          (int)lame_get_mode(m_lameFlags));
            // Allocate MP3 buffer
            const int processingBlockSize = 4096;
            const auto mp3BufferSize = static_cast<size_t>(1.25 * processingBlockSize) + 7200;
            m_mp3Buffer.resize(mp3BufferSize);

            spdlog::info("MTE: LAME encoder initialized for MP3 output. Buffer size: {}", m_mp3Buffer.size());
            return true;
        }

        bool ExportMp3MixImplementation::onRunMixingLoop()
        {
            // Create a master output buffer for a block of samples
            const int processingBlockSize = 4096; // samples
            juce::AudioBuffer<float> masterOutputBlock{(int)outputNumChannels(), processingBlockSize};

            SampleContext context;

            // Calculate total tracks for progress reporting
            const int totalTracks = static_cast<int>(m_mixTracks.size());
            int currentTrackNumber = 0;
            
            // Track which tracks are currently being processed
            auto getCurrentTrackNumber = [&]() -> int {
                if (m_trackPositions.empty()) return 0;
                
                // Find the primary track at current position
                const auto currentTimeMs = (context.samplesWrittenTotal * 1000) / static_cast<juce::int64>(outputSampleRate());
                for (size_t i = 0; i < m_trackPositions.size(); ++i) {
                    const auto& pos = m_trackPositions[i];
                    if (currentTimeMs >= pos.startTime.count() && currentTimeMs <= pos.endTime.count()) {
                        return static_cast<int>(i + 1);
                    }
                }
                return totalTracks;
            };
            
            // Track unique failed tracks using base class member for structured result
            m_failedTracks.clear();

            // Pre-allocate interleaved buffer outside the loop to avoid per-block heap allocation
            std::vector<float> interleaved(static_cast<size_t>(processingBlockSize * 2));

            // Iterate through the output mix timeline, block by block
            const auto previousPrep = audio::theMasterPluginChain.getPreparationState();
            audio::theMasterPluginChain.prepareToPlay(outputSampleRate(), processingBlockSize);
            struct ChainRestoreGuard
            {
                audio::PluginChain::PreparationState previous;
                ~ChainRestoreGuard()
                {
                    if (previous.prepared)
                    {
                        audio::theMasterPluginChain.prepareToPlay(previous.sampleRate, previous.blockSize);
                    }
                    else
                    {
                        audio::theMasterPluginChain.releaseResources();
                    }
                }
            };
            ChainRestoreGuard restoreGuard{previousPrep};

            while (context.samplesWrittenTotal < m_totalOutputSamples)
            {
                masterOutputBlock.clear();
                context.currentBlockStartTimeSamples = context.samplesWrittenTotal;
                context.currentBlockEndTimeSamples = context.samplesWrittenTotal + processingBlockSize;
                context.samplesToProcessInThisBlock = juce::jmin((juce::int64)processingBlockSize, m_totalOutputSamples - context.samplesWrittenTotal);
                if (context.samplesToProcessInThisBlock <= 0)
                    break;

                // Fill the master output block by iterating through each track by its index
                for (size_t i = 0; i < m_activeSources.size(); ++i)
                {
                    if (!contributeFromActiveSource(i, context, masterOutputBlock))
                    {
                        m_failedTracks.insert(m_activeSources[i].trackId);
                    }
                }

                juce::AudioBuffer<float> pluginBuffer{
                    masterOutputBlock.getArrayOfWritePointers(),
                    masterOutputBlock.getNumChannels(),
                    0,
                    static_cast<int>(context.samplesToProcessInThisBlock)};
                audio::theMasterPluginChain.processBlock(pluginBuffer);

                // Drained here as well as on the UI timer: this render runs on a task thread, and an
                // export can happen with no window open to tick that timer. Logging from here is fine
                // - it is the audio callback that must not.
                audio::theMasterPluginChain.reportPendingFaults();

                // --- MP3 Encoding with LAME (NOT using m_writer) ---
                if (!m_lameFlags || m_mp3Buffer.empty() || !m_outputStream)
                {
                    return fail("MTE: LAME encoder not properly initialized for MP3 export");
                }

                const int numPcmSamplesForLame = static_cast<int>(context.samplesToProcessInThisBlock);
                const float *leftChannelData = masterOutputBlock.getReadPointer(0);
                const float *rightChannelData = (outputNumChannels() > 1) ? masterOutputBlock.getReadPointer(1) : leftChannelData;

                // Debug: Check if we have real audio data
                if (context.samplesWrittenTotal < 81920)
                { // First couple blocks only
                    spdlog::debug("MP3 DEBUG: Block samples={}, left[0]={}, left[100]={}, right[0]={}, right[100]={}", numPcmSamplesForLame, leftChannelData[0],
                                  leftChannelData[juce::jmin(100, numPcmSamplesForLame - 1)], rightChannelData[0],
                                  rightChannelData[juce::jmin(100, numPcmSamplesForLame - 1)]);
                }
                // Encode with LAME
                const int n = static_cast<int>(context.samplesToProcessInThisBlock);
                const float *L = masterOutputBlock.getReadPointer(0);
                const float *R = masterOutputBlock.getReadPointer(1);
                for (int i = 0; i < n; ++i)
                {
                    interleaved[2 * i] = L[i];
                    interleaved[2 * i + 1] = R[i];
                }
                int bytes_encoded = lame_encode_buffer_interleaved_ieee_float(m_lameFlags,
                                                                              interleaved.data(),
                                                                              n,
                                                                              m_mp3Buffer.data(), static_cast<int>(m_mp3Buffer.size()));
                if (bytes_encoded < 0)
                {
                    return fail(std::format("MTE: lame_encode_buffer_float() failed with error: {}", bytes_encoded));
                }

                if (bytes_encoded > 0)
                {
                    spdlog::debug("LAME encode: input_samples={}, bytes_out={}, first_bytes=[{:02x} {:02x} {:02x} {:02x}]", numPcmSamplesForLame, bytes_encoded,
                                  m_mp3Buffer[0], bytes_encoded > 1 ? m_mp3Buffer[1] : 0, bytes_encoded > 2 ? m_mp3Buffer[2] : 0,
                                  bytes_encoded > 3 ? m_mp3Buffer[3] : 0);

                    if (!m_outputStream->write(m_mp3Buffer.data(), static_cast<size_t>(bytes_encoded)))
                    {
                        return fail("MTE: Failed to write encoded MP3 data to output stream");
                    }
                }

                context.samplesWrittenTotal += context.samplesToProcessInThisBlock;

                if (blockReportDue(context.samplesWrittenTotal >= m_totalOutputSamples))
                {
                    float progress = (float)context.samplesWrittenTotal / (float)m_totalOutputSamples;
                    currentTrackNumber = getCurrentTrackNumber();
                    const auto progressMessage = std::format("Exporting MP3... Track {}/{} ({:.0f}%)",
                        currentTrackNumber, totalTracks, progress * 100.0f);

                    // As in the WAV loop: the answer is the cancel button, and a cancelled render has
                    // to report failure so that run() discards the partial rather than committing it.
                    if (!reportProgress(progress, progressMessage))
                    {
                        return fail(std::format("MTE: the MP3 export was cancelled after {} of {} samples",
                            context.samplesWrittenTotal,
                            m_totalOutputSamples));
                    }
                }
            }

            // Flush remaining MP3 data
            int flush_bytes = lame_encode_flush(m_lameFlags, m_mp3Buffer.data(), static_cast<int>(m_mp3Buffer.size()));
            if (flush_bytes < 0)
            {
                return fail(std::format("MTE: lame_encode_flush() failed with error: {}", flush_bytes));
            }

            if (flush_bytes > 0)
            {
                if (!m_outputStream->write(m_mp3Buffer.data(), static_cast<size_t>(flush_bytes)))
                {
                    return fail("MTE: Failed to write flushed MP3 data to output stream");
                }
            }

            m_outputStream->flush();

            // The finished tag frame REPLACES the placeholder at the head of the audio; it is not
            // appended. Appending it, which is what this did, left every exported file with an
            // unfinished leading frame whose frame and byte counts are zero, and a duplicate of the
            // real one after the last audio frame. Players read the leading one, so the duration was
            // whatever they could infer and seeking landed wherever that put it.
            unsigned char info[8100];
            const size_t infoBytes = lame_get_lametag_frame(m_lameFlags, info, sizeof info);
            if (infoBytes > sizeof info)
            {
                // Documented failure mode: the return is the required size when the buffer is too
                // small, and nothing was copied.
                return fail(std::format("MTE: the LAME info frame needs {} bytes and only {} were offered", infoBytes, sizeof info));
            }

            // Zero means the VBR tag was turned off, by the caller or by LAME itself. Then there is no
            // placeholder to replace and nothing to write - seeking back would overwrite real audio.
            if (infoBytes > 0)
            {
                if (m_lameTagFrameOffset < 0)
                {
                    return fail("MTE: the LAME info frame has nowhere to go - the placeholder offset was never recorded");
                }

                const auto endOfAudio = m_outputStream->getPosition();
                if (endOfAudio - m_lameTagFrameOffset < static_cast<juce::int64>(infoBytes))
                {
                    return fail(std::format("MTE: the encoded audio is {} bytes, too short to hold the {}-byte frame LAME reserved",
                        endOfAudio - m_lameTagFrameOffset,
                        infoBytes));
                }

                if (!m_outputStream->setPosition(m_lameTagFrameOffset))
                {
                    return fail("MTE: could not seek back to the LAME info frame in " + pathToString(renderTargetPath()));
                }
                if (!m_outputStream->write(info, infoBytes))
                {
                    return fail("MTE: could not write the LAME info frame to " + pathToString(renderTargetPath()));
                }

                // Back to the end, so the ID3v1 footer still lands last rather than over the audio.
                // setPosition flushes on the way, so a failure here is reported rather than buffered.
                if (!m_outputStream->setPosition(endOfAudio))
                {
                    return fail("MTE: could not return to the end of " + pathToString(renderTargetPath()) + " after writing the LAME info frame");
                }
            }

            // (optional) ID3v1 footer:
            unsigned char id3v1[128];
            size_t id3v1bytes = lame_get_id3v1_tag(m_lameFlags, id3v1, sizeof id3v1);
            if (!m_outputStream->write(id3v1, id3v1bytes))
            {
                return fail("MTE: could not write the ID3v1 footer to " + pathToString(renderTargetPath()));
            }

            if (!m_failedTracks.empty())
            {
                spdlog::warn("MP3 export completed with {} failed track(s) for mix ID: {} - some audio may be missing", m_failedTracks.size(), m_mixId);
            }
            else
            {
                spdlog::info("MP3 export finished for mix ID: {}", m_mixId);
            }

            // Through reportProgress, so a refusal here is remembered even though the render is
            // over and there is nothing left to return it to. run() consults it before it
            // commits, so cancelling at the very end still leaves the previous export in place.
            std::ignore = reportProgress(1.0f, !m_failedTracks.empty() ? "MP3 export complete (with warnings)" : "MP3 export complete!");

            return true;
        }
    } // namespace audio
} // namespace jucyaudio
