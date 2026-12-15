#pragma once

#include <UI/CustomColourIds.h>
#include <UI/Settings.h>
#include <algorithm>
#include <cmath>
#include <juce_graphics/juce_graphics.h>
#include <juce_gui_basics/juce_gui_basics.h>

namespace jucyaudio
{
    namespace ui
    {
        namespace dialogStyle
        {
            inline float globalUiScale()
            {
                return static_cast<float>(std::clamp(config::theSettings.uiSettings.globalUiScalePercent.get(), 75, 200)) / 100.0f;
            }

            inline float fontScaleFactor(int percent)
            {
                return static_cast<float>(std::clamp(percent, 80, 130)) / 100.0f;
            }

            inline float uiFontScale()
            {
                return fontScaleFactor(config::theSettings.uiSettings.uiFontScalePercent.get());
            }

            inline float headerFontScale()
            {
                return fontScaleFactor(config::theSettings.uiSettings.headerFontScalePercent.get());
            }

            inline float monoFontScale()
            {
                return fontScaleFactor(config::theSettings.uiSettings.monoFontScalePercent.get());
            }

            inline juce::Font uiFont(float height, int styleFlags = juce::Font::plain)
            {
                auto opts = juce::FontOptions{}.withHeight(height * uiFontScale());
                const auto name = config::theSettings.uiSettings.uiFontName.get();
                if (!name.empty())
                {
                    opts = opts.withName(juce::String::fromUTF8(name.c_str()));
                }
                auto font = juce::Font{opts};
                if ((styleFlags & juce::Font::bold) != 0)
                {
                    font = font.boldened();
                }
                if ((styleFlags & juce::Font::italic) != 0)
                {
                    font = font.italicised();
                }
                return font;
            }

            inline juce::Font headerFont(float height, bool bold = true)
            {
                auto opts = juce::FontOptions{}.withHeight(height * headerFontScale());
                auto name = config::theSettings.uiSettings.headerFontName.get();
                if (name.empty())
                {
                    name = config::theSettings.uiSettings.uiFontName.get();
                }
                if (!name.empty())
                {
                    opts = opts.withName(juce::String::fromUTF8(name.c_str()));
                }
                auto font = juce::Font{opts};
                return bold ? font.boldened() : font;
            }

            inline void applyHeaderFont(juce::Label &label, float baseHeight)
            {
                label.getProperties().set("jucyFontScaled", true);
                label.setFont(headerFont(baseHeight));
            }

            inline juce::Font monoFont(float height, int styleFlags = juce::Font::plain)
            {
                const auto name = config::theSettings.uiSettings.monoFontName.get();
                const auto fontName = name.empty() ? juce::Font::getDefaultMonospacedFontName() : juce::String::fromUTF8(name.c_str());
                return juce::Font{juce::FontOptions{fontName, height * monoFontScale(), styleFlags}};
            }

            inline void applyMonoFont(juce::TextEditor &editor, float baseHeight)
            {
                editor.getProperties().set("jucyMonoFont", true);
                editor.setFont(monoFont(baseHeight));
            }
            inline juce::Colour resolveThemeColour(const juce::Component &component, int customColourId, int fallbackColourId)
            {
                const auto &lf = component.getLookAndFeel();
                if (lf.isColourSpecified(customColourId))
                {
                    return lf.findColour(customColourId);
                }
                return lf.findColour(fallbackColourId);
            }

            inline juce::Colour backgroundColour(const juce::Component &component)
            {
                return resolveThemeColour(component, mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            }

            inline juce::Colour alternateBackgroundColour(const juce::Component &component)
            {
                return resolveThemeColour(component, alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            }

            inline juce::Colour foregroundColour(const juce::Component &component)
            {
                return resolveThemeColour(component, mainForegroundColourId, juce::Label::textColourId);
            }

            inline juce::Colour mutedForegroundColour(const juce::Component &component)
            {
                return resolveThemeColour(component, disabledForegroundColourId, juce::Label::textColourId);
            }

            inline juce::Colour accentColour(const juce::Component &component)
            {
                return resolveThemeColour(component, accentColourId, juce::TextButton::buttonOnColourId);
            }

            inline void drawCard(juce::Graphics &g,
                const juce::Component &component,
                const juce::Rectangle<int> &bounds,
                const juce::String &sectionHeading = {},
                bool dimmed = false)
            {
                if (bounds.isEmpty())
                {
                    return;
                }

                const auto bg = backgroundColour(component);
                const auto altBg = alternateBackgroundColour(component);
                const auto fg = foregroundColour(component);
                const auto muted = mutedForegroundColour(component);
                const auto cardFill = altBg.interpolatedWith(bg, 0.25f);

                const auto f = bounds.toFloat();
                g.setColour(dimmed ? cardFill.withAlpha(0.45f) : cardFill);
                g.fillRoundedRectangle(f, 6.0f);
                g.setColour(fg.withAlpha(dimmed ? 0.07f : 0.12f));
                g.drawRoundedRectangle(f.reduced(0.5f), 6.0f, 1.0f);

                if (sectionHeading.isNotEmpty())
                {
                    g.setColour(muted);
                    g.setFont(headerFont(11.5f, false));
                    g.drawText(sectionHeading,
                        bounds.getX() + 14,
                        bounds.getY() + 10,
                        bounds.getWidth() - 28,
                        static_cast<int>(std::ceil(15.0f * headerFontScale())),
                        juce::Justification::centredLeft,
                        false);
                }
            }

            inline void drawFrame(juce::Graphics &g, const juce::Component &component, const juce::Rectangle<int> &bounds)
            {
                if (bounds.isEmpty())
                {
                    return;
                }
                const auto fg = foregroundColour(component);
                g.setColour(fg.withAlpha(0.14f));
                g.drawRoundedRectangle(bounds.toFloat().reduced(0.5f), 4.0f, 1.0f);
            }

            inline void drawStatColumn(juce::Graphics &g,
                const juce::Component &component,
                const juce::Rectangle<int> &stripBounds,
                int index,
                int totalCols,
                const juce::String &label,
                const juce::String &value,
                const juce::String &sub,
                bool emphasize)
            {
                if (stripBounds.isEmpty() || totalCols <= 0)
                {
                    return;
                }

                const auto fg = foregroundColour(component);
                const auto muted = mutedForegroundColour(component);
                const auto accent = accentColour(component);

                const int colWidth = stripBounds.getWidth() / totalCols;
                const int width = (index == totalCols - 1) ? (stripBounds.getWidth() - index * colWidth) : colWidth;
                auto cell = juce::Rectangle<int>{stripBounds.getX() + index * colWidth, stripBounds.getY(), width, stripBounds.getHeight()}.reduced(12, 8);

                if (index > 0)
                {
                    g.setColour(fg.withAlpha(0.08f));
                    g.drawVerticalLine(stripBounds.getX() + index * colWidth,
                        static_cast<float>(stripBounds.getY() + 10),
                        static_cast<float>(stripBounds.getBottom() - 10));
                }

                g.setColour(muted);
                g.setFont(uiFont(11.0f, juce::Font::bold));
                g.drawText(label, cell.removeFromTop(std::max(15, static_cast<int>(std::ceil(15.0f * uiFontScale())))), juce::Justification::centredLeft, false);

                g.setColour(emphasize ? accent : fg);
                g.setFont(uiFont(17.0f, juce::Font::bold));
                g.drawText(value, cell.removeFromTop(std::max(22, static_cast<int>(std::ceil(22.0f * uiFontScale())))), juce::Justification::centredLeft, true);

                if (sub.isNotEmpty())
                {
                    g.setColour(muted);
                    g.setFont(uiFont(11.0f));
                    g.drawText(sub, cell, juce::Justification::centredLeft, true);
                }
            }

            inline void drawRoundedProgressBar(juce::Graphics &g,
                const juce::Component &component,
                const juce::Rectangle<int> &bounds,
                double progress,
                bool indeterminate = false,
                double sweepPhase = 0.0)
            {
                if (bounds.isEmpty())
                {
                    return;
                }

                const auto fg = foregroundColour(component);
                const auto accent = accentColour(component);

                const auto bf = bounds.toFloat();
                const float radius = bf.getHeight() * 0.5f;
                g.setColour(fg.withAlpha(0.12f));
                g.fillRoundedRectangle(bf, radius);

                if (indeterminate)
                {
                    const float segW = std::max(bf.getHeight() * 2.0f, bf.getWidth() * 0.28f);
                    const float travel = std::max(0.0f, bf.getWidth() - segW);
                    const double wrapped = std::fmod(std::max(0.0, sweepPhase), 2.0);
                    const double t = wrapped <= 1.0 ? wrapped : (2.0 - wrapped);
                    const auto segRect = juce::Rectangle<float>{bf.getX() + static_cast<float>(t) * travel, bf.getY(), segW, bf.getHeight()};
                    g.setColour(accent);
                    g.fillRoundedRectangle(segRect, radius);
                    return;
                }

                const double clamped = juce::jlimit(0.0, 1.0, progress);
                if (clamped > 0.0)
                {
                    const float fillW = std::max(bf.getHeight(), bf.getWidth() * static_cast<float>(clamped));
                    const auto fillRect = bf.withWidth(std::min(bf.getWidth(), fillW));
                    g.setColour(accent);
                    g.fillRoundedRectangle(fillRect, radius);
                }
            }

            inline void drawPillBadge(
                juce::Graphics &g, const juce::Rectangle<int> &bounds, const juce::String &text, juce::Colour tint, juce::Colour textColour, float fontHeight = 11.0f)
            {
                if (bounds.isEmpty())
                {
                    return;
                }
                const auto f = bounds.toFloat();
                g.setColour(tint.withAlpha(0.18f));
                g.fillRoundedRectangle(f, 4.0f);
                g.setColour(tint.withAlpha(0.55f));
                g.drawRoundedRectangle(f.reduced(0.5f), 4.0f, 1.0f);
                g.setColour(textColour);
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(fontHeight)}.boldened());
                g.drawText(text, bounds, juce::Justification::centred, true);
            }
        } // namespace dialogStyle
    } // namespace ui
} // namespace jucyaudio
