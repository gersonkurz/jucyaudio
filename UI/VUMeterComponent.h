#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace jucyaudio
{
    namespace ui
    {
        class VUMeterComponent : public juce::Component
        {
        public:
            VUMeterComponent();
            ~VUMeterComponent() override;

            void paint(juce::Graphics& g) override;

            /// One timer tick, called through TimerMultiplexer. What the meter shows falls by the time since the last
            /// tick, then the bar rises to the new reading where that is higher, and a reading above the held peak
            /// starts a new two-second hold. By time, not by the number of ticks: the multiplexer runs the meters every
            /// second frame of 60 Hz, not at the 25 Hz they ask for or the 20 Hz the decay was tuned for, and a timer
            /// is not exact either (#145).
            void update(float newLevel);
            /// The same for a given time since the last tick; update(float) measures it. Repaints only when what the
            /// meter shows changed - the lit LEDs, the peak LED, or in bar style the bar's pixel height - and returns
            /// whether it did (#146).
            bool update(float newLevel, double elapsedSeconds);

            // LED style configuration
            void setLedStyle(bool enabled) { m_ledStyle = enabled; repaint(); }
            bool isLedStyle() const { return m_ledStyle; }

        private:
            float m_level = 0.0f;
            float m_peak = 0.0f;
            float m_peakHoldTime = 0.0f;
            double m_lastDecayMs = 0.0;                       // juce::Time::getMillisecondCounterHiRes() at the last update(), 0 before
            static constexpr float kDecayPerStep = 0.7f;      // The level keeps 70% ...
            static constexpr double kDecayStepSeconds = 0.05; // ... per 50 ms.
            static constexpr float kPeakHoldSeconds = 2.0f;

            /// The level falls and the peak hold runs down by the given time. Does not repaint; update() decides.
            void updateDecay(double elapsedSeconds);
            /// What paint() draws from the level and the peak: the lit LEDs, or the bar's unlit height as paint()
            /// fills it, fractional, since its anti-aliased edge shows a part of a pixel; and the peak LED (-1 for none).
            std::pair<float, int> shownState() const;
            friend struct VUMeterTestAccess;

            // LED style settings
            bool m_ledStyle = true;  // Default to LED style
            static constexpr int kNumLeds = 20;  // Number of LED segments
            static constexpr float kLedSpacing = 0.15f;  // Space between LEDs as fraction of LED height
            
            // Helper function to get LED color
            juce::Colour getLedColour(int ledIndex, int totalLeds) const;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VUMeterComponent)
        };
    }
}
