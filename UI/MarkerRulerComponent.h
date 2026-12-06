#pragma once

#include <Database/Includes/Constants.h>
#include <Database/Includes/MixMarker.h>
#include <functional>
#include <juce_gui_basics/juce_gui_basics.h>
#include <optional>
#include <vector>

namespace jucyaudio
{
    namespace ui
    {
        class MarkerRulerComponent : public juce::Component, public juce::TooltipClient
        {
        public:
            MarkerRulerComponent();
            ~MarkerRulerComponent() override = default;

            void paint(juce::Graphics &g) override;
            void resized() override;
            void mouseDown(const juce::MouseEvent &event) override;
            void mouseMove(const juce::MouseEvent &event) override;
            void mouseExit(const juce::MouseEvent &event) override;

            // TooltipClient
            juce::String getTooltip() override
            {
                return m_currentTooltip;
            }

            /// A marker's time as m:ss.mmm, and a tick's as m:ss. Formatted with std::format: juce::String::formatted
            /// reads %s as a wide string on Windows and %d as an int, so a std::string comment or a 64-bit count
            /// passed to it is undefined (#220).
            static juce::String formatMarkerTime(std::chrono::milliseconds position);
            static juce::String formatTickLabel(std::chrono::milliseconds position);
            /// The tooltip of a hovered marker: its time and its comment.
            static juce::String formatMarkerTooltip(std::chrono::milliseconds position, const std::string &comment);

            // Set the markers to display
            void setMarkers(const std::vector<database::MixMarker> &markers);

            // Set the total duration of the mix (needed for positioning)
            void setMixDuration(std::chrono::milliseconds duration);
            std::chrono::milliseconds getMixDuration() const
            {
                return m_mixDuration;
            }

            // Set the current playback position (for visual feedback)
            /// Repaints only when the position line moves to another pixel, or appears or disappears; it is set at
            /// 30 Hz (#146). Returns whether it repainted.
            bool setPlaybackPosition(double positionMs);

            // Callbacks
            std::function<void(std::chrono::milliseconds position)> onMarkerAdded;
            std::function<void(MarkerId markerId)> onMarkerClicked;

            // Constants
            static constexpr int RULER_HEIGHT = 30;

        private:
            friend struct MarkerRulerTestAccess;
            std::optional<database::MixMarker> findMarkerAtPosition(int xPos) const;
            /// Where a time in the mix is on the ruler, or none for a time outside the mix - a marker the mix has been
            /// shortened past, say - and while there is no duration. Inside, the product is at most the width.
            std::optional<int> getXForTime(std::chrono::milliseconds time) const;
            std::chrono::milliseconds getTimeForX(int xPos) const;
            /// The pixel the playback line is drawn at for a position in the mix, or none: while there is no duration,
            /// and for a position that is not finite, not after the start, or not before the end - past the end of a
            /// duration that is out of date, say. Inside the mix, the product is below the width before it is converted.
            /// From the position and the current duration, so a new duration moves the line without a new position.
            std::optional<int> playbackLineX(double positionMs) const;

            std::vector<database::MixMarker> m_markers;
            std::chrono::milliseconds m_mixDuration{0};
            double m_playbackPositionMs{0.0};
            std::optional<MarkerId> m_hoveredMarkerId;
            juce::String m_currentTooltip;
            mutable juce::Image m_tickCache;
            mutable int m_tickCacheWidth{0};
            mutable int m_tickCacheHeight{0};
            mutable int64_t m_tickCacheDurationMs{0};

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MarkerRulerComponent)
        };
    } // namespace ui
} // namespace jucyaudio
