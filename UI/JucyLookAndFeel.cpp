#include "JucyLookAndFeel.h"
#include <UI/DialogStyle.h>
#include <cmath>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        void JucyLookAndFeel::drawToggleButton(juce::Graphics &g, juce::ToggleButton &button, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown)
        {
            juce::ignoreUnused(shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);

            // A paint path: the text conversion is only paid for when the record is kept (#60).
            if (spdlog::should_log(spdlog::level::debug))
            {
                spdlog::debug("JucyLookAndFeel::drawToggleButton called for: {}", button.getButtonText().toStdString());
            }

            const auto scale = dialogStyle::uiFontScale();
            const auto fontSize = juce::jmin(15.0f * scale, button.getHeight() * 0.85f);
            const auto tickWidth = juce::jmin(fontSize * 1.05f, button.getHeight() * 0.72f);

            // Draw checkbox outline using the text color for proper theme support
            juce::Rectangle<float> tickBounds(4.0f, (button.getHeight() - tickWidth) * 0.5f, tickWidth, tickWidth);

            // Use text color for the checkbox outline
            g.setColour(button.findColour(juce::ToggleButton::textColourId).withAlpha(0.8f));
            g.drawRect(tickBounds, 1.0f);

            // Draw tick/checkmark if toggled
            if (button.getToggleState())
            {
                // Use text color for the tick as well (not a separate tick color that might not be themed properly)
                g.setColour(button.findColour(juce::ToggleButton::textColourId));
                const auto tick = tickBounds.reduced(tickWidth * 0.25f);

                // Draw a checkmark path
                juce::Path tickPath;
                tickPath.startNewSubPath(tick.getX(), tick.getCentreY());
                tickPath.lineTo(tick.getX() + tick.getWidth() * 0.33f, tick.getBottom());
                tickPath.lineTo(tick.getRight(), tick.getY());

                g.strokePath(tickPath, juce::PathStrokeType(2.0f, juce::PathStrokeType::curved));
            }

            // Draw button text
            g.setColour(button.findColour(juce::ToggleButton::textColourId));
            g.setFont(fontSize);

            const auto textX = tickBounds.getRight() + 8.0f;
            const auto textWidth = button.getWidth() - textX - 2.0f;

            g.drawFittedText(
                button.getButtonText(), static_cast<int>(textX), 0, static_cast<int>(textWidth), button.getHeight(), juce::Justification::centredLeft, 2);
        }

        juce::Font JucyLookAndFeel::getLabelFont(juce::Label &label)
        {
            const auto f = label.getFont();
            // Skip labels already scaled via applyHeaderFont() as well as ComboBox's internal child
            // Label, whose font already comes from getComboBoxFont() (avoids scale*scale double-scaling, #258).
            if (label.getProperties().contains("jucyFontScaled") || dynamic_cast<juce::ComboBox *>(label.getParentComponent()) != nullptr)
            {
                return f;
            }
            return dialogStyle::uiFont(f.getHeight(), f.getStyleFlags());
        }

        juce::CaretComponent *JucyLookAndFeel::createCaretComponent(juce::Component *keyFocusOwner)
        {
            // TextEditor has no getTextEditorFont() hook in LookAndFeel, but lookAndFeelChanged() and
            // parentHierarchyChanged() always call createCaretComponent(this). Apply the configured UI
            // font + scale to non-monospace TextEditors so they match Labels and ComboBoxes (#258).
            if (auto *editor = dynamic_cast<juce::TextEditor *>(keyFocusOwner))
            {
                if (!editor->getProperties().contains("jucyMonoFont"))
                {
                    const auto targetFont = dialogStyle::uiFont(15.0f);
                    if (editor->getFont() != targetFont)
                    {
                        editor->applyFontToAllText(targetFont, true);
                    }
                }
            }
            return LookAndFeel_V4::createCaretComponent(keyFocusOwner);
        }

        juce::Font JucyLookAndFeel::getTextButtonFont(juce::TextButton &, int buttonHeight)
        {
            const float scale = dialogStyle::uiFontScale();
            const float baseHeight = juce::jmin(15.0f, static_cast<float>(buttonHeight) * 0.78f / scale);
            return dialogStyle::uiFont(baseHeight);
        }

        juce::Font JucyLookAndFeel::getComboBoxFont(juce::ComboBox &box)
        {
            const float scale = dialogStyle::uiFontScale();
            const float baseHeight = juce::jmin(15.0f, static_cast<float>(box.getHeight()) * 0.85f / scale);
            return dialogStyle::uiFont(baseHeight);
        }

        juce::Font JucyLookAndFeel::getPopupMenuFont()
        {
            return dialogStyle::uiFont(16.0f);
        }

        juce::Font JucyLookAndFeel::getMenuBarFont(juce::MenuBarComponent &menuBar, int, const juce::String &)
        {
            const float scale = dialogStyle::uiFontScale();
            const float baseHeight = juce::jmin(15.0f, static_cast<float>(menuBar.getHeight()) * 0.82f / scale);
            return dialogStyle::uiFont(baseHeight);
        }

        juce::Font JucyLookAndFeel::getTabButtonFont(juce::TabBarButton &, float height)
        {
            const float scale = dialogStyle::uiFontScale();
            const float baseHeight = juce::jmin(14.0f, height * 0.78f / scale);
            return dialogStyle::uiFont(baseHeight);
        }

        int JucyLookAndFeel::getTabButtonBestWidth(juce::TabBarButton &button, int /*tabDepth*/)
        {
            const auto font = dialogStyle::uiFont(13.5f, juce::Font::bold);
            juce::GlyphArrangement glyphs;
            glyphs.addLineOfText(font, button.getButtonText().trim(), 0.0f, 0.0f);
            const int textWidth = static_cast<int>(std::ceil(glyphs.getBoundingBox(0, -1, true).getWidth()));
            return std::max(72, textWidth + 28);
        }

        void JucyLookAndFeel::drawTabButton(juce::TabBarButton &button, juce::Graphics &g, bool isMouseOver, bool isMouseDown)
        {
            const auto activeArea = button.getActiveArea();
            const bool isFront = button.getToggleState();

            const auto bg = button.getTabBackgroundColour();
            const auto fg = dialogStyle::foregroundColour(button);
            const auto accent = dialogStyle::accentColour(button);

            auto fillCol = isFront ? bg : bg.darker(0.15f);
            if (isMouseDown)
            {
                fillCol = fillCol.brighter(0.08f);
            }
            else if (isMouseOver && !isFront)
            {
                fillCol = fillCol.brighter(0.05f);
            }

            g.setColour(fillCol);
            g.fillRect(activeArea);

            // Subtle bottom border or active accent indicator
            if (isFront)
            {
                g.setColour(accent);
                g.fillRect(activeArea.getX(), activeArea.getBottom() - 2, activeArea.getWidth(), 2);
            }
            else
            {
                g.setColour(fg.withAlpha(0.12f));
                g.fillRect(activeArea.getX(), activeArea.getBottom() - 1, activeArea.getWidth(), 1);
            }

            const auto textCol = isFront ? fg : fg.withAlpha(0.72f);
            g.setColour(textCol);
            g.setFont(dialogStyle::uiFont(13.5f, isFront ? juce::Font::bold : juce::Font::plain));
            g.drawText(button.getButtonText().trim(), button.getTextArea(), juce::Justification::centred, true);
        }

        juce::Font JucyLookAndFeel::getAlertWindowTitleFont()
        {
            return dialogStyle::headerFont(18.0f);
        }

        juce::Font JucyLookAndFeel::getAlertWindowMessageFont()
        {
            return dialogStyle::uiFont(15.0f);
        }

        juce::Font JucyLookAndFeel::getAlertWindowFont()
        {
            return dialogStyle::uiFont(14.0f);
        }
    } // namespace ui
} // namespace jucyaudio