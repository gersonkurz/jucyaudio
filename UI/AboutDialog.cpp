#include <BinaryData.h>
#include <UI/AboutDialog.h>
#include <UI/CustomColourIds.h>
#include <UI/ThemeManager.h>
#include <spdlog/spdlog.h>

// PROJECT_VERSION is defined by CMake
#ifndef PROJECT_VERSION
#define PROJECT_VERSION "Unknown"
#endif

namespace jucyaudio
{
    namespace ui
    {
        namespace
        {
            constexpr int kDefaultWidth = 560;
            constexpr int kDefaultHeight = 520;
            constexpr int kMargin = 16;
            constexpr int kHeaderCardHeight = 132;
            constexpr int kButtonHeight = 32;

            juce::File getThirdPartyNoticesFile()
            {
                auto appFile = juce::File::getSpecialLocation(juce::File::currentApplicationFile);
#if JUCE_MAC
                auto resourcesDir = appFile.getChildFile("Contents").getChildFile("Resources");
                return resourcesDir.getChildFile("licenses").getChildFile("THIRD_PARTY_NOTICES.txt");
#else
                return appFile.getParentDirectory().getChildFile("licenses").getChildFile("THIRD_PARTY_NOTICES.txt");
#endif
            }
        } // namespace

        AboutDialog::AboutDialog()
            : m_titleLabel{"titleLabel", "JucyAudio"},
              m_versionLabel{"versionLabel", "v" PROJECT_VERSION},
              m_copyrightLabel{"copyrightLabel",
                  juce::CharPointer_UTF8("\xc2\xa9 2025\xe2\x80\x93" "2026 Gerson Kurz \xc2\xb7 Licensed under GNU GPL v3.0 or later")},
              m_licenseLabel{"licenseLabel", "Third-Party Notices"},
              m_websiteButton{"https://www.jucyaudio.com", juce::URL("https://www.jucyaudio.com")},
              m_closeButton{"Close"}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            m_logoImage = juce::ImageCache::getFromMemory(BinaryData::orangejucyaudiosmall_png, BinaryData::orangejucyaudiosmall_pngSize);

            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::TextEditor::backgroundColourId);

            addAndMakeVisible(m_titleLabel);
            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(24.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            m_titleLabel.setColour(juce::Label::textColourId, fg);

            addAndMakeVisible(m_versionLabel);
            m_versionLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(12.0f)}.boldened());
            m_versionLabel.setJustificationType(juce::Justification::centred);
            m_versionLabel.setColour(juce::Label::textColourId, fg);

            addAndMakeVisible(m_copyrightLabel);
            m_copyrightLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(12.5f)});
            m_copyrightLabel.setJustificationType(juce::Justification::centredLeft);
            m_copyrightLabel.setColour(juce::Label::textColourId, muted);

            addAndMakeVisible(m_websiteButton);
            m_websiteButton.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f).withUnderline()}, false);
            m_websiteButton.setJustificationType(juce::Justification::centredLeft);
            m_websiteButton.setColour(juce::HyperlinkButton::textColourId, accent);

            addAndMakeVisible(m_licenseLabel);
            m_licenseLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)}.boldened());
            m_licenseLabel.setJustificationType(juce::Justification::centredLeft);
            m_licenseLabel.setColour(juce::Label::textColourId, fg);

            addAndMakeVisible(m_licenseEditor);
            m_licenseEditor.setReadOnly(true);
            m_licenseEditor.setMultiLine(true);
            m_licenseEditor.setScrollbarsShown(true);
            m_licenseEditor.setCaretVisible(false);
            m_licenseEditor.setPopupMenuEnabled(true);
            m_licenseEditor.setFont(juce::Font{juce::FontOptions{juce::Font::getDefaultMonospacedFontName(), 12.0f, juce::Font::plain}});
            m_licenseEditor.setColour(juce::TextEditor::textColourId, fg);
            m_licenseEditor.setColour(juce::TextEditor::backgroundColourId, altBg.interpolatedWith(bg, 0.35f));
            m_licenseEditor.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);

            const auto noticesFile = getThirdPartyNoticesFile();
            if (noticesFile.existsAsFile())
            {
                m_licenseEditor.setText(noticesFile.loadFileAsString(), false);
            }
            else
            {
                m_licenseEditor.setText("Third-party notices file not found.\nExpected: " + noticesFile.getFullPathName(), false);
            }

            addAndMakeVisible(m_closeButton);
            m_closeButton.addListener(this);

            setSize(kDefaultWidth, kDefaultHeight);

            juce::Component::SafePointer<AboutDialog> safeThis = this;
            juce::MessageManager::callAsync(
                [safeThis]()
                {
                    if (safeThis != nullptr && safeThis->isShowing())
                    {
                        safeThis->m_closeButton.grabKeyboardFocus();
                    }
                });
        }

        AboutDialog::~AboutDialog()
        {
            setLookAndFeel(nullptr);
        }

        juce::Colour AboutDialog::resolveThemeColour(int customColourId, int fallbackColourId) const
        {
            const auto &lf = getLookAndFeel();
            if (lf.isColourSpecified(customColourId))
            {
                return lf.findColour(customColourId);
            }
            return lf.findColour(fallbackColourId);
        }

        void AboutDialog::paint(juce::Graphics &g)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

            g.fillAll(bg);

            // Header card
            if (!m_headerCardBounds.isEmpty())
            {
                const auto cardBounds = m_headerCardBounds.toFloat();
                g.setColour(altBg.interpolatedWith(bg, 0.25f));
                g.fillRoundedRectangle(cardBounds, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(cardBounds.reduced(0.5f), 6.0f, 1.0f);
            }

            // Logo tile (rounded brand tile so the orange logo blends cleanly on both dark and light themes)
            if (m_logoImage.isValid() && !m_logoTileBounds.isEmpty())
            {
                const auto tileFloat = m_logoTileBounds.toFloat();
                const juce::Colour brandOrange{0xFFF96E00};
                g.setColour(brandOrange);
                g.fillRoundedRectangle(tileFloat, 8.0f);

                const auto imgBounds = m_logoTileBounds.reduced(6);
                g.drawImageWithin(m_logoImage,
                    imgBounds.getX(),
                    imgBounds.getY(),
                    imgBounds.getWidth(),
                    imgBounds.getHeight(),
                    juce::RectanglePlacement::centred,
                    false);

                g.setColour(fg.withAlpha(0.15f));
                g.drawRoundedRectangle(tileFloat.reduced(0.5f), 8.0f, 1.0f);
            }

            // Version pill badge
            if (!m_versionBadgeBounds.isEmpty())
            {
                const auto pillRect = m_versionBadgeBounds.toFloat();
                g.setColour(accent.withAlpha(0.18f));
                g.fillRoundedRectangle(pillRect, 4.0f);
                g.setColour(accent.withAlpha(0.55f));
                g.drawRoundedRectangle(pillRect.reduced(0.5f), 4.0f, 1.0f);
            }

            // Subtle frame around notices editor
            if (!m_noticesFrameBounds.isEmpty())
            {
                g.setColour(fg.withAlpha(0.14f));
                g.drawRoundedRectangle(m_noticesFrameBounds.toFloat().reduced(0.5f), 4.0f, 1.0f);
            }
        }

        void AboutDialog::resized()
        {
            auto area = getLocalBounds().reduced(kMargin);

            // Header card
            m_headerCardBounds = area.removeFromTop(kHeaderCardHeight);
            area.removeFromTop(14);

            auto cardInner = m_headerCardBounds.reduced(14);
            m_logoTileBounds = cardInner.removeFromLeft(116);
            cardInner.removeFromLeft(16);

            auto titleRow = cardInner.removeFromTop(32);
            m_titleLabel.setBounds(titleRow.removeFromLeft(130));
            titleRow.removeFromLeft(6);
            m_versionBadgeBounds = titleRow.removeFromLeft(66).reduced(0, 5);
            m_versionLabel.setBounds(m_versionBadgeBounds);

            cardInner.removeFromTop(6);
            m_copyrightLabel.setBounds(cardInner.removeFromTop(24));
            cardInner.removeFromTop(6);
            m_websiteButton.setBounds(cardInner.removeFromTop(24).removeFromLeft(220));

            // Footer
            auto buttonArea = area.removeFromBottom(kButtonHeight);
            area.removeFromBottom(10);
            m_closeButton.setBounds(buttonArea.removeFromRight(96));

            // Third-party notices
            m_licenseLabel.setBounds(area.removeFromTop(20));
            area.removeFromTop(6);
            m_noticesFrameBounds = area;
            m_licenseEditor.setBounds(m_noticesFrameBounds.reduced(1));
        }

        void AboutDialog::buttonClicked(juce::Button *button)
        {
            if (button == &m_closeButton)
            {
                closeDialog();
            }
        }

        void AboutDialog::closeDialog()
        {
            if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
            {
                dw->exitModalState(0);
            }
        }

    } // namespace ui
} // namespace jucyaudio
