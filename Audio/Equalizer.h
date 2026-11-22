#pragma once

#include <Audio/Model/EQSettings.h>
#include <Utils/SettingsHandoff.h>
#include <array>
#include <atomic>
#include <juce_dsp/juce_dsp.h>
#include <memory>
#include <utility>

namespace jucyaudio
{
    namespace audio
    {
        struct EqualizerTestAccess;

        class Equalizer
        {
            // The self test reads which bands run and where their coefficients live.
            friend struct EqualizerTestAccess;

        public:
            Equalizer();
            ~Equalizer() = default;

            // Prepare the DSP for processing
            void prepare(const juce::dsp::ProcessSpec &spec);

            // Process audio block
            void process(juce::dsp::AudioBlock<float> &block);

            // Update parameters from settings (thread-safe)
            void updateParameters(const model::EQSettings &settings);

            // Reset the DSP state
            void reset();

        private:
            // 10-band filter chain + preamp gain
            using MonoFilter = juce::dsp::IIR::Filter<float>;
            using Filter = juce::dsp::ProcessorDuplicator<MonoFilter, juce::dsp::IIR::Coefficients<float>>;
            using Gain = juce::dsp::Gain<float>;

            // We use a ProcessorChain for efficient processing
            // ProcessorDuplicator wraps each mono IIR filter to handle stereo audio
            juce::dsp::ProcessorChain<Gain, // Preamp gain (already handles stereo)
                Filter,                     // Band 0: 31 Hz
                Filter,                     // Band 1: 63 Hz
                Filter,                     // Band 2: 125 Hz
                Filter,                     // Band 3: 250 Hz
                Filter,                     // Band 4: 500 Hz
                Filter,                     // Band 5: 1 kHz
                Filter,                     // Band 6: 2 kHz
                Filter,                     // Band 7: 4 kHz
                Filter,                     // Band 8: 8 kHz
                Filter                      // Band 9: 16 kHz
                >
                processorChain;

            // Current settings (for thread-safe access)
            model::EQSettings currentSettings;
            std::atomic<bool> bypassFlag{false};

            // Settings on their way from updateParameters to the audio thread; see SettingsHandoff. A
            // value, not a shared_ptr: the audio thread used to load an atomic shared_ptr, and when the
            // UI had stored a newer one meanwhile, the audio thread held the last reference and freed
            // the old settings in the callback (#97).
            util::SettingsHandoff<model::EQSettings> pendingSettings;

            // Sample rate for coefficient calculation
            double sampleRate{44100.0};

            // Helper to calculate filter coefficients
            void updateFilterCoefficients();

            /// @brief Whether a band changes the sound at all. One that does not is not run.
            static bool isAudible(const model::EQBandSettings &band) noexcept;

            /// @brief Which bands process() runs, by band index. Written by updateFilterCoefficients.
            ///
            /// Not the ProcessorChain's bypass flags: a bypassed JUCE IIR filter still computes every
            /// sample to keep its state warm and only discards the result, so ten flat bands cost as
            /// much as ten active ones. process() skips a band entirely instead.
            std::array<bool, model::EQSettings::kBandCount> m_bandRuns{};

            /// @brief Runs the bands m_bandRuns selects, in order.
            template <size_t... Band>
            void processBands(const juce::dsp::ProcessContextReplacing<float> &context, std::index_sequence<Band...>) noexcept
            {
                ((m_bandRuns[Band] ? processorChain.get<Band0Index + static_cast<int>(Band)>().process(context) : void()), ...);
            }

            // Process index helpers for clarity
            enum ProcessorIndex
            {
                PreampIndex = 0,
                Band0Index = 1,
                Band1Index = 2,
                Band2Index = 3,
                Band3Index = 4,
                Band4Index = 5,
                Band5Index = 6,
                Band6Index = 7,
                Band7Index = 8,
                Band8Index = 9,
                Band9Index = 10
            };

            static constexpr int getBandProcessorIndex(size_t bandIndex)
            {
                return static_cast<int>(bandIndex) + Band0Index;
            }
        };
    } // namespace audio
} // namespace jucyaudio