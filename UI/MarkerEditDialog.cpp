#include <UI/MarkerEditDialog.h>
#include <UI/DialogStyle.h>
#include <UI/ThemeManager.h>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        MarkerEditDialog::MarkerEditDialog()
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            // Title label
            m_titleLabel.setText("Marker", juce::dontSendNotification);
            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_titleLabel);

            // Position label
            m_positionLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_positionLabel.setJustificationType(juce::Justification::centredLeft);
            m_positionLabel.setColour(juce::Label::textColourId, dialogStyle::mutedForegroundColour(*this));
            addAndMakeVisible(m_positionLabel);

            // Comment editor
            m_commentEditor.setMultiLine(true);
            m_commentEditor.setReturnKeyStartsNewLine(true);
            m_commentEditor.setPopupMenuEnabled(true);
            m_commentEditor.setScrollbarsShown(true);
            m_commentEditor.setFont(juce::Font{juce::FontOptions{}.withHeight(13.5f)});
            m_commentEditor.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
            addAndMakeVisible(m_commentEditor);
            // Escape, while the caret is in this field. juce::TextEditor consumes the key
            // (consumeEscAndReturnKeys defaults to true, juce_TextEditor.h:825), so it never reaches
            // the DialogWindow and escapeKeyTriggersCloseButton has nothing to act on. Focusing the
            // field on open is right - this dialog exists to take a comment - so the fix is to let the
            // dialog hear the key, not to move the focus.
            //
            // onEscapeKey rather than the listener override: it is what MetaDataEditorDialogBase
            // already uses, it is one line at the site that wires the editor, and it needs no
            // interface. JUCE invokes it alongside the listeners.
            m_commentEditor.onEscapeKey = [this]
            {
                if (onCancel)
                {
                    onCancel();
                }
            };

            // Buttons
            m_saveButton.onClick = [this] { 
                if (onSave) onSave(); 
            };
            addAndMakeVisible(m_saveButton);
            
            m_deleteButton.onClick = [this] { 
                if (onDelete) onDelete(); 
            };
            addAndMakeVisible(m_deleteButton);
            
            m_cancelButton.onClick = [this] { 
                if (onCancel) onCancel(); 
            };
            addAndMakeVisible(m_cancelButton);
            
            setSize(460, 320);
        }

        MarkerEditDialog::~MarkerEditDialog()
        {
            stopTimer();
            setLookAndFeel(nullptr);
        }

        void MarkerEditDialog::paint(juce::Graphics &g)
        {
            g.fillAll(dialogStyle::backgroundColour(*this));
            dialogStyle::drawFrame(g, *this, m_editorFrameBounds);
        }

        void MarkerEditDialog::resized()
        {
            auto bounds = getLocalBounds().reduced(16);

            // Title & position
            m_titleLabel.setBounds(bounds.removeFromTop(26));
            m_positionLabel.setBounds(bounds.removeFromTop(20));
            bounds.removeFromTop(10);

            // Button area at bottom
            auto buttonArea = bounds.removeFromBottom(32);
            bounds.removeFromBottom(12);
            constexpr int buttonWidth = 92;
            constexpr int buttonSpacing = 10;

            // Comment editor takes remaining space
            m_editorFrameBounds = bounds;
            m_commentEditor.setBounds(m_editorFrameBounds.reduced(1));
            
            // Layout buttons (right-aligned)
            if (m_isNewMarker)
            {
                // For new markers: Cancel and Save
                m_cancelButton.setBounds(buttonArea.removeFromRight(buttonWidth));
                buttonArea.removeFromRight(buttonSpacing);
                m_saveButton.setBounds(buttonArea.removeFromRight(buttonWidth));
                m_deleteButton.setVisible(false);
            }
            else
            {
                // For existing markers: Delete, Cancel, and Save
                m_cancelButton.setBounds(buttonArea.removeFromRight(buttonWidth));
                buttonArea.removeFromRight(buttonSpacing);
                m_saveButton.setBounds(buttonArea.removeFromRight(buttonWidth));
                buttonArea.removeFromRight(buttonSpacing);
                m_deleteButton.setBounds(buttonArea.removeFromLeft(buttonWidth));
                m_deleteButton.setVisible(true);
            }
        }
        
        void MarkerEditDialog::setupForNewMarker(std::chrono::milliseconds position)
        {
            m_isNewMarker = true;
            m_position = position;
            m_markerId.reset();
            
            m_titleLabel.setText("New Marker", juce::dontSendNotification);
            m_positionLabel.setText(formatPosition(position), juce::dontSendNotification);
            m_commentEditor.clear();
            
            // Update button visibility
            resized();
        }
        
        void MarkerEditDialog::setupForExistingMarker(const database::TrackMarker& marker)
        {
            m_isNewMarker = false;
            m_position = marker.position;
            m_markerId = marker.markerId;
            
            m_titleLabel.setText("Edit Marker", juce::dontSendNotification);
            m_positionLabel.setText(formatPosition(marker.position), juce::dontSendNotification);
            m_commentEditor.setText(marker.comment, false);
            
            // Update button visibility
            resized();
        }
        
        void MarkerEditDialog::parentHierarchyChanged()
        {
            if (isShowing() && !isTimerRunning())
            {
                // Start a short timer to grab focus after the dialog window is active
                startTimer(100);
            }
        }
        
        void MarkerEditDialog::timerCallback()
        {
            stopTimer();
            if (auto* dialogWindow = findParentComponentOfClass<juce::DialogWindow>())
            {
                if (dialogWindow->isActiveWindow())
                {
                    m_commentEditor.grabKeyboardFocus();
                    if (!m_isNewMarker)
                    {
                        m_commentEditor.selectAll();
                    }
                }
                else
                {
                    // If window isn't active yet, try again
                    startTimer(50);
                }
            }
        }
        
        juce::String MarkerEditDialog::formatPosition(std::chrono::milliseconds ms) const
        {
            const auto totalSeconds = ms.count() / 1000;
            const auto minutes = totalSeconds / 60;
            const auto seconds = totalSeconds % 60;
            const auto milliseconds = ms.count() % 1000;
            
            return juce::String::formatted("%d:%02d.%03d", 
                static_cast<int>(minutes), 
                static_cast<int>(seconds),
                static_cast<int>(milliseconds));
        }
    }
}