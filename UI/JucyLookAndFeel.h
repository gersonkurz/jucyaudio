#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace jucyaudio
{
    namespace ui
    {
        class JucyLookAndFeel : public juce::LookAndFeel_V4
        {
        public:
            JucyLookAndFeel() = default;
            ~JucyLookAndFeel() override = default;

            // Override drawToggleButton to fix checkbox rendering in all themes
            void drawToggleButton(juce::Graphics &g, juce::ToggleButton &button, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override;

            // Apply configured baseline UI / header font scales to standard JUCE widgets
            juce::Font getLabelFont(juce::Label &label) override;
            juce::CaretComponent *createCaretComponent(juce::Component *keyFocusOwner) override;
            juce::Font getTextButtonFont(juce::TextButton &button, int buttonHeight) override;
            juce::Font getComboBoxFont(juce::ComboBox &box) override;
            juce::Font getPopupMenuFont() override;
            juce::Font getMenuBarFont(juce::MenuBarComponent &menuBar, int itemIndex, const juce::String &itemText) override;
            juce::Font getTabButtonFont(juce::TabBarButton &button, float height) override;
            int getTabButtonBestWidth(juce::TabBarButton &button, int tabDepth) override;
            void drawTabButton(juce::TabBarButton &button, juce::Graphics &g, bool isMouseOver, bool isMouseDown) override;
            juce::Font getAlertWindowTitleFont() override;
            juce::Font getAlertWindowMessageFont() override;
            juce::Font getAlertWindowFont() override;
        };
    } // namespace ui
} // namespace jucyaudio