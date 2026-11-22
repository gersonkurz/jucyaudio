#include "Reverb.h"
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace audio
    {
        Reverb::Reverb() = default;

        Reverb::~Reverb() = default;

        void Reverb::prepare(const juce::dsp::ProcessSpec &spec)
        {
            sampleRate = spec.sampleRate;
            reverb.prepare(spec);

            // Apply initial parameters: whatever was published before the device started, or what
            // this reverb already ran with.
            if (const auto settings = pendingSettings.takeWaiting())
            {
                currentSettings = *settings;
            }
            applySettings(currentSettings);

            spdlog::debug("Reverb prepared: sample rate = {}, block size = {}, channels = {}", spec.sampleRate, spec.maximumBlockSize, spec.numChannels);
        }

        void Reverb::process(juce::dsp::AudioBlock<float> &block)
        {
            // Check for bypass
            if (bypassFlag.load(std::memory_order_acquire))
                return;

            // Apply new settings if there are any and the message thread is not writing them; if it
            // is, they stay pending for the next block. The pending flag lives inside the handoff, so a
            // change that arrives while one is being applied is not lost, as it was when a separate
            // flag was cleared after applying.
            if (const auto settings = pendingSettings.tryTake())
            {
                currentSettings = *settings;
                applySettings(currentSettings);
            }

            // Process the audio through the reverb
            juce::dsp::ProcessContextReplacing<float> context(block);
            reverb.process(context);
        }

        void Reverb::reset()
        {
            reverb.reset();
            spdlog::debug("Reverb reset");
        }

        void Reverb::updateParameters(const model::ReverbSettings &settings)
        {
            pendingSettings.publish(settings);
            bypassFlag.store(!settings.isActive, std::memory_order_release);

            // Logged here, on the caller's thread, rather than where the audio thread applies them.
            spdlog::trace("Reverb parameters updated: room={:.2f}, damp={:.2f}, wet={:.2f}, dry={:.2f}, width={:.2f}, freeze={}",
                settings.roomSize,
                settings.damping,
                settings.wetLevel,
                settings.dryLevel,
                settings.width,
                settings.freezeMode > 0.5f ? "on" : "off");
        }

        void Reverb::applySettings(const model::ReverbSettings &settings)
        {
            // Create JUCE reverb parameters structure
            juce::dsp::Reverb::Parameters params;

            // Map our normalized parameters to JUCE's reverb parameters
            params.roomSize = settings.roomSize;     // 0.0 to 1.0
            params.damping = settings.damping;       // 0.0 to 1.0
            params.wetLevel = settings.wetLevel;     // 0.0 to 1.0
            params.dryLevel = settings.dryLevel;     // 0.0 to 1.0
            params.width = settings.width;           // 0.0 to 1.0
            params.freezeMode = settings.freezeMode; // 0.0 or 1.0

            // Apply to the reverb processor
            reverb.setParameters(params);
        }
    } // namespace audio
} // namespace jucyaudio