#include <UI/TrackDetailsDialog.h>
#include <UI/DialogStyle.h>
#include <UI/ThemeManager.h>
#include <Utils/UiUtils.h>

namespace jucyaudio
{
    namespace ui
    {
        TrackDetailsDialog::TrackDetailsDialog(std::vector<juce::String> pages)
            : m_pages{std::move(pages)},
              m_titleLabel{"titleLabel", "Track Details"}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            if (m_pages.empty())
            {
                m_pages.emplace_back("No details available.");
            }

            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_titleLabel);

            const auto bg = dialogStyle::backgroundColour(*this);
            const auto altBg = dialogStyle::alternateBackgroundColour(*this);
            const auto fg = dialogStyle::foregroundColour(*this);
            const auto muted = dialogStyle::mutedForegroundColour(*this);

            m_text.setMultiLine(true);
            m_text.setReadOnly(true);          // still selectable + copyable
            m_text.setScrollbarsShown(true);
            m_text.setCaretVisible(false);
            m_text.setPopupMenuEnabled(true);  // right-click -> Copy
            m_text.setFont(juce::Font{juce::FontOptions{juce::Font::getDefaultMonospacedFontName(), 13.0f, juce::Font::plain}});
            m_text.setColour(juce::TextEditor::textColourId, fg);
            m_text.setColour(juce::TextEditor::backgroundColourId, altBg.interpolatedWith(bg, 0.35f));
            m_text.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
            addAndMakeVisible(m_text);

            m_position.setJustificationType(juce::Justification::centred);
            m_position.setFont(juce::Font{juce::FontOptions{}.withHeight(12.5f)}.boldened());
            m_position.setColour(juce::Label::textColourId, muted);

            const bool multiPage = m_pages.size() > 1;
            m_prev.setVisible(multiPage);
            m_next.setVisible(multiPage);
            m_position.setVisible(multiPage);

            m_prev.onClick = [this]
            {
                if (m_index > 0)
                {
                    --m_index;
                    showPage();
                }
            };
            m_next.onClick = [this]
            {
                if (m_index + 1 < m_pages.size())
                {
                    ++m_index;
                    showPage();
                }
            };
            m_copy.onClick = [this]
            {
                copyTextToClipboard(m_text.getText());
            };
            m_close.onClick = [this]
            {
                if (auto *window = findParentComponentOfClass<juce::DialogWindow>())
                {
                    window->exitModalState(0);
                }
            };

            addAndMakeVisible(m_position);
            addAndMakeVisible(m_prev);
            addAndMakeVisible(m_next);
            addAndMakeVisible(m_copy);
            addAndMakeVisible(m_close);

            showPage();
            setSize(620, 480);
        }

        TrackDetailsDialog::~TrackDetailsDialog()
        {
            setLookAndFeel(nullptr);
        }

        void TrackDetailsDialog::showPage()
        {
            m_text.setText(m_pages[m_index], false);
            m_position.setText(
                juce::String(static_cast<int>(m_index) + 1) + " of " + juce::String(static_cast<int>(m_pages.size())), juce::dontSendNotification);
            m_prev.setEnabled(m_index > 0);
            m_next.setEnabled(m_index + 1 < m_pages.size());
        }

        void TrackDetailsDialog::paint(juce::Graphics &g)
        {
            g.fillAll(dialogStyle::backgroundColour(*this));
            dialogStyle::drawFrame(g, *this, m_editorFrameBounds);
        }

        void TrackDetailsDialog::resized()
        {
            auto bounds = getLocalBounds().reduced(16);

            m_titleLabel.setBounds(bounds.removeFromTop(28));
            bounds.removeFromTop(10);

            auto buttonRow = bounds.removeFromBottom(32);
            bounds.removeFromBottom(12);

            m_editorFrameBounds = bounds;
            m_text.setBounds(m_editorFrameBounds.reduced(1));

            // Left: navigation; right: copy/close; centre: "N of M".
            m_prev.setBounds(buttonRow.removeFromLeft(88));
            buttonRow.removeFromLeft(8);
            m_next.setBounds(buttonRow.removeFromLeft(88));
            m_close.setBounds(buttonRow.removeFromRight(96));
            buttonRow.removeFromRight(10);
            m_copy.setBounds(buttonRow.removeFromRight(96));
            m_position.setBounds(buttonRow);
        }
    } // namespace ui
} // namespace jucyaudio
