#include "VUMeterComponent.h"
#include <algorithm>
#include <cmath>

namespace jucyaudio
{
    namespace ui
    {
        VUMeterComponent::VUMeterComponent()
        {
            // Timer removed - now handled by TimerMultiplexer
        }

        VUMeterComponent::~VUMeterComponent()
        {
            // No timer to stop
        }

        void VUMeterComponent::paint(juce::Graphics& g)
        {
            g.fillAll(juce::Colours::black);

            auto bounds = getLocalBounds().toFloat();
            g.setColour(juce::Colours::darkgrey);
            g.drawRect(bounds, 1.0f);

            bounds.reduce(3, 3);

            if (m_ledStyle)
            {
                // LED-style segmented meter
                const float totalHeight = bounds.getHeight();
                const float ledHeight = totalHeight / (kNumLeds + (kNumLeds - 1) * kLedSpacing);
                const float gapHeight = ledHeight * kLedSpacing;
                
                // Ensure level is valid
                const float safeLevel = std::isfinite(m_level) ? std::clamp(m_level, 0.0f, 1.0f) : 0.0f;
                const int numLitLeds = static_cast<int>(safeLevel * kNumLeds);
                
                // Draw LEDs from bottom to top
                for (int i = 0; i < kNumLeds; ++i)
                {
                    const float ledY = bounds.getBottom() - (i + 1) * (ledHeight + gapHeight) + gapHeight;
                    const juce::Rectangle<float> ledRect(bounds.getX(), ledY, bounds.getWidth(), ledHeight);
                    
                    // Determine if this LED should be lit
                    const bool isLit = i < numLitLeds;
                    
                    if (isLit)
                    {
                        // Get the appropriate color for this LED
                        g.setColour(getLedColour(i, kNumLeds));
                        g.fillRoundedRectangle(ledRect, 1.0f);
                        
                        // Add a subtle glow effect for lit LEDs
                        g.setColour(getLedColour(i, kNumLeds).brighter(0.3f));
                        g.drawRoundedRectangle(ledRect.reduced(1), 1.0f, 0.5f);
                    }
                    else
                    {
                        // Draw unlit LED (dark version of the color it would be)
                        g.setColour(getLedColour(i, kNumLeds).darker(0.85f));
                        g.fillRoundedRectangle(ledRect, 1.0f);
                    }
                }
                
                // Draw peak indicator if we have a peak hold
                if (m_peak > 0.0f && m_peakHoldTime > 0.0f)
                {
                    const int peakLed = static_cast<int>(m_peak * kNumLeds) - 1;
                    if (peakLed >= 0 && peakLed < kNumLeds)
                    {
                        const float ledY = bounds.getBottom() - (peakLed + 1) * (ledHeight + gapHeight) + gapHeight;
                        const juce::Rectangle<float> peakRect(bounds.getX(), ledY, bounds.getWidth(), ledHeight);
                        
                        // Draw peak LED with bright white outline
                        g.setColour(juce::Colours::white.withAlpha(0.9f));
                        g.drawRoundedRectangle(peakRect, 1.0f, 2.0f);
                    }
                }
            }
            else
            {
                // Original continuous bar style
                const auto totalHeight = bounds.getHeight();
                const auto barWidth = bounds.getWidth();
                const auto barX = bounds.getX();
                const auto barY = bounds.getY();

                // Define the color sections
                const float redThreshold = 0.85f;
                const float yellowThreshold = 0.70f;

                const auto redHeight = totalHeight * (1.0f - redThreshold);
                const auto yellowHeight = totalHeight * (redThreshold - yellowThreshold);
                const auto greenHeight = totalHeight * yellowThreshold;

                const auto yellowY = barY + redHeight;
                const auto greenY = yellowY + yellowHeight;

                // Draw the colored sections
                g.setColour(juce::Colours::red);
                g.fillRect(barX, barY, barWidth, redHeight);

                g.setColour(juce::Colours::yellow);
                g.fillRect(barX, yellowY, barWidth, yellowHeight);

                g.setColour(juce::Colours::green);
                g.fillRect(barX, greenY, barWidth, greenHeight);

                // Draw the "unlit" part
                const float safeLevel = std::isfinite(m_level) ? std::clamp(m_level, 0.0f, 1.0f) : 0.0f;
                const float unlitHeight = totalHeight * (1.0f - safeLevel);
                
                if (unlitHeight > 0.0f && std::isfinite(unlitHeight))
                {
                    g.setColour(juce::Colours::black);
                    g.fillRect(barX, barY, barWidth, unlitHeight);
                }
            }
        }

        void VUMeterComponent::update(float newLevel)
        {
            // The first tick counts as one step. A long gap - a modal loop, a machine that slept - counts as at most
            // a quarter second, so the meter does not drop from full to nothing in one frame.
            const auto now = juce::Time::getMillisecondCounterHiRes();
            const auto elapsedSeconds = m_lastDecayMs > 0.0 ? std::clamp((now - m_lastDecayMs) / 1000.0, 0.0, 0.25) : kDecayStepSeconds;
            m_lastDecayMs = now;
            update(newLevel, elapsedSeconds);
        }

        std::pair<float, int> VUMeterComponent::shownState() const
        {
            const float safeLevel = std::isfinite(m_level) ? std::clamp(m_level, 0.0f, 1.0f) : 0.0f;
            if (!m_ledStyle)
            {
                // paint() fills the unlit part from the top; the bar style draws no peak.
                const float totalHeight = getLocalBounds().toFloat().reduced(3, 3).getHeight();
                return {totalHeight * (1.0f - safeLevel), -1};
            }
            const int peakLed = (m_peak > 0.0f && m_peakHoldTime > 0.0f) ? static_cast<int>(m_peak * kNumLeds) - 1 : -1;
            return {static_cast<float>(static_cast<int>(safeLevel * kNumLeds)), peakLed};
        }

        bool VUMeterComponent::update(float newLevel, double elapsedSeconds)
        {
            const auto shownBefore = shownState();
            updateDecay(elapsedSeconds);

            // The bar rises to a louder reading at once and falls from a quieter one by time. A NaN or infinite
            // reading counts as silence.
            const float reading = std::isfinite(newLevel) ? std::clamp(newLevel, 0.0f, 1.0f) : 0.0f;
            if (reading > m_level)
            {
                m_level = reading;
            }

            // The peak is armed by the reading alone, never by the falling bar: the marker shows a level the input
            // reached, and silence does not start a hold.
            if (reading > m_peak)
            {
                m_peak = reading;
                m_peakHoldTime = kPeakHoldSeconds;
            }

            // A meter is ticked at 30 Hz, and most ticks of a steady or quiet signal change no LED (#146).
            if (shownState() == shownBefore)
            {
                return false;
            }
            repaint();
            return true;
        }

        void VUMeterComponent::updateDecay(double elapsedSeconds)
        {
            // Decay the main level
            if (m_level > 0)
            {
                m_level *= static_cast<float>(std::pow(kDecayPerStep, elapsedSeconds / kDecayStepSeconds));
                if (m_level < 0.001f)
                {
                    m_level = 0.0f;
                }
            }
            
            // Decay the peak hold time
            if (m_peakHoldTime > 0.0f)
            {
                m_peakHoldTime -= static_cast<float>(elapsedSeconds);
                if (m_peakHoldTime <= 0.0f)
                {
                    // Cleared, so that the next reading above silence starts the next hold, even one lower than the
                    // old peak.
                    m_peak = 0.0f;
                    m_peakHoldTime = 0.0f;
                }
            }
        }
        
        juce::Colour VUMeterComponent::getLedColour(int ledIndex, int totalLeds) const
        {
            // Calculate position as a fraction (0.0 = bottom, 1.0 = top)
            const float position = static_cast<float>(ledIndex) / static_cast<float>(totalLeds - 1);
            
            // Define thresholds matching the original design
            const float redThreshold = 0.85f;    // Top 15% are red
            const float yellowThreshold = 0.70f; // Next 15% are yellow
            // Bottom 70% are green
            
            if (position >= redThreshold)
            {
                // Red zone - gradient from orange-red to bright red
                const float redIntensity = (position - redThreshold) / (1.0f - redThreshold);
                return juce::Colour::fromRGB(
                    255,
                    static_cast<uint8_t>(80 - redIntensity * 60),  // Reduce green component
                    0
                );
            }
            else if (position >= yellowThreshold)
            {
                // Yellow zone - gradient from yellow-green to yellow-orange
                const float yellowIntensity = (position - yellowThreshold) / (redThreshold - yellowThreshold);
                return juce::Colour::fromRGB(
                    static_cast<uint8_t>(200 + yellowIntensity * 55),  // Increase red
                    static_cast<uint8_t>(230 - yellowIntensity * 30),  // Slight decrease in green
                    0
                );
            }
            else
            {
                // Green zone - gradient from dark green to bright green
                const float greenIntensity = position / yellowThreshold;
                return juce::Colour::fromRGB(
                    0,
                    static_cast<uint8_t>(100 + greenIntensity * 155),  // From dark to bright green
                    static_cast<uint8_t>(20 * (1.0f - greenIntensity)) // Slight blue tint at bottom
                );
            }
        }
    }
}
