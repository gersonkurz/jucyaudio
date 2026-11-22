#include "Equalizer.h"
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace audio
    {
        Equalizer::Equalizer()
        {
            // Initialize with flat response
            currentSettings.resetToFlat();
        }

        void Equalizer::prepare(const juce::dsp::ProcessSpec &spec)
        {
            sampleRate = spec.sampleRate;
            processorChain.prepare(spec);

            // Every band gets coefficients here, off the audio thread, so its storage is allocated
            // before process() reassigns it. A band that is flat now is skipped by
            // updateFilterCoefficients, and its first real setting would otherwise grow that storage
            // in the audio callback.
            const auto reserve = [this](auto &filter)
            {
                *filter.state = juce::dsp::IIR::ArrayCoefficients<float>::makeAllPass(sampleRate, 1000.0f);
            };
            reserve(processorChain.get<Band0Index>());
            reserve(processorChain.get<Band1Index>());
            reserve(processorChain.get<Band2Index>());
            reserve(processorChain.get<Band3Index>());
            reserve(processorChain.get<Band4Index>());
            reserve(processorChain.get<Band5Index>());
            reserve(processorChain.get<Band6Index>());
            reserve(processorChain.get<Band7Index>());
            reserve(processorChain.get<Band8Index>());
            reserve(processorChain.get<Band9Index>());

            // Set up initial filter coefficients
            updateFilterCoefficients();

            spdlog::info("Equalizer prepared: sample rate = {}, block size = {}, channels = {}", spec.sampleRate, spec.maximumBlockSize, spec.numChannels);
        }

        void Equalizer::process(juce::dsp::AudioBlock<float> &block)
        {
            // Check for bypass
            if (bypassFlag.load(std::memory_order_acquire))
                return;

            // New settings, if there are any and the message thread is not writing them; if it is,
            // they stay pending for the next block. Never waits.
            if (const auto settings = pendingSettings.tryTake())
            {
                currentSettings = *settings;
                updateFilterCoefficients();
            }

            // The preamp, then only the bands that change the sound. See m_bandRuns.
            juce::dsp::ProcessContextReplacing<float> context{block};
            processorChain.get<PreampIndex>().process(context);
            processBands(context, std::make_index_sequence<model::EQSettings::kBandCount>{});
        }

        void Equalizer::updateParameters(const model::EQSettings &settings)
        {
            // Called from the UI thread.
            pendingSettings.publish(settings);
            bypassFlag.store(!settings.isActive, std::memory_order_release);
        }

        void Equalizer::reset()
        {
            processorChain.reset();
        }

        bool Equalizer::isAudible(const model::EQBandSettings &band) noexcept
        {
            return band.isActive && std::abs(band.gainInDecibels) > 0.01f;
        }

        void Equalizer::updateFilterCoefficients()
        {
            // Update preamp gain
            auto &preamp = processorChain.get<PreampIndex>();
            preamp.setGainDecibels(currentSettings.preampGain);

            // Helper lambda to update a band's filter coefficients. ArrayCoefficients computes into a
            // std::array, and assigning that reuses the coefficient storage prepare() allocated: this
            // runs on the audio thread, and Coefficients::makePeakFilter allocates a new object per
            // band and frees it again (#97). Only a band that changes the sound gets coefficients and
            // runs; a flat or inactive one is skipped by process() rather than run as an all-pass
            // filter. A band that starts running again starts from silence, not from whatever it held
            // when it stopped - reset() keeps its storage, since the filter order does not change.
            auto updateBand = [this](auto &filter, size_t index)
            {
                const auto &band = currentSettings.bands[index];
                const bool runs = isAudible(band);
                if (runs)
                {
                    *filter.state = juce::dsp::IIR::ArrayCoefficients<float>::makePeakFilter(
                        sampleRate, band.frequency, band.quality, juce::Decibels::decibelsToGain(band.gainInDecibels));
                    if (!m_bandRuns[index])
                    {
                        filter.reset();
                    }
                }
                m_bandRuns[index] = runs;
            };

            updateBand(processorChain.get<Band0Index>(), 0);
            updateBand(processorChain.get<Band1Index>(), 1);
            updateBand(processorChain.get<Band2Index>(), 2);
            updateBand(processorChain.get<Band3Index>(), 3);
            updateBand(processorChain.get<Band4Index>(), 4);
            updateBand(processorChain.get<Band5Index>(), 5);
            updateBand(processorChain.get<Band6Index>(), 6);
            updateBand(processorChain.get<Band7Index>(), 7);
            updateBand(processorChain.get<Band8Index>(), 8);
            updateBand(processorChain.get<Band9Index>(), 9);
        }
    } // namespace audio
} // namespace jucyaudio