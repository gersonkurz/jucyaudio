#pragma once

#include <Audio/Model/ReverbSettings.h>
#include <atomic>
#include <juce_dsp/juce_dsp.h>
#include <Utils/SettingsHandoff.h>

namespace jucyaudio
{
    namespace audio
    {
        struct ReverbTestAccess;

        /**
         * Master reverb processor for the application.
         * Thread-safe for use in real-time audio context.
         */
        class Reverb
        {
            // The self test holds the settings handoff to show that process() does not wait for it.
            friend struct ReverbTestAccess;

        public:
            Reverb();
            ~Reverb();

            /**
             * Prepare the reverb for processing
             * Must be called before process()
             */
            void prepare(const juce::dsp::ProcessSpec &spec);

            /**
             * Process an audio block through the reverb
             * This is called from the audio thread
             */
            void process(juce::dsp::AudioBlock<float> &block);

            /**
             * Reset the reverb state (clears internal buffers)
             */
            void reset();

            /**
             * Update reverb parameters (thread-safe)
             * Can be called from any thread
             */
            void updateParameters(const model::ReverbSettings &settings);

        private:
            // The JUCE reverb processor
            juce::dsp::Reverb reverb;

            // Current sample rate (needed for parameter updates)
            double sampleRate{44100.0};

            std::atomic<bool> bypassFlag{false};

            // Settings on their way from updateParameters to the audio thread. See SettingsHandoff:
            // process() takes them only if the message thread is not writing, and never waits. It used
            // to take a mutex the message thread holds while writing, so the audio callback could wait
            // on it (#97).
            util::SettingsHandoff<model::ReverbSettings> pendingSettings;

            // The settings the reverb runs with. Written by prepare() and by process() on the audio
            // thread; nothing else reads them.
            model::ReverbSettings currentSettings;

            /// @brief Hands settings to the JUCE reverb. Touches no lock and does not log.
            void applySettings(const model::ReverbSettings &settings);
        };
    } // namespace audio
} // namespace jucyaudio