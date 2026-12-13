#pragma once

// Standard library includes first
#include <string>
#include <functional>

// JUCE includes
#include <juce_gui_basics/juce_gui_basics.h>

// Project includes
#include <Database/Includes/Constants.h>
#include <UI/DialogStyle.h>
#include <UI/ThemeManager.h>
#include <Utils/AssortedUtils.h>
#include <Utils/UiUtils.h>

namespace jucyaudio
{
    namespace ui
    {
        /**
         * @class MetaDataEditorDialogBase
         * @brief Base class for metadata editor dialogs
         * 
         * This class provides common functionality for editing metadata
         * of various container types (WorkingSet, Mix, etc.) reducing code duplication.
         */
        class MetaDataEditorDialogBase : public juce::Component, private juce::Timer
        {
        public:
            using OnDialogFinished = std::function<void(bool nameChanged, std::string_view newName)>;

            ~MetaDataEditorDialogBase() override
            {
                stopTimer();
                setLookAndFeel(nullptr);
            }

            void paint(juce::Graphics &g) override
            {
                g.fillAll(dialogStyle::backgroundColour(*this));
                if (!m_summaryBounds.isEmpty())
                {
                    dialogStyle::drawCard(g, *this, m_summaryBounds);
                    dialogStyle::drawStatColumn(g, *this, m_summaryBounds, 0, 3, "TRACKS", m_tracksValueLabel.getText(), "", true);
                    dialogStyle::drawStatColumn(g, *this, m_summaryBounds, 1, 3, "DURATION", m_durationValueLabel.getText(), "", false);
                    dialogStyle::drawStatColumn(g, *this, m_summaryBounds, 2, 3, "CREATED", m_timestampValueLabel.getText(), "", false);
                }
                dialogStyle::drawCard(g, *this, m_nameCardBounds, "DETAILS");
            }

            void resized() override
            {
                auto bounds = getLocalBounds().reduced(16);

                m_titleLabel.setBounds(bounds.removeFromTop(28));
                bounds.removeFromTop(10);

                m_summaryBounds = bounds.removeFromTop(62);
                bounds.removeFromTop(12);

                auto buttonArea = bounds.removeFromBottom(32);
                bounds.removeFromBottom(12);
                m_cancelButton.setBounds(buttonArea.removeFromRight(96));
                buttonArea.removeFromRight(10);
                m_saveButton.setBounds(buttonArea.removeFromRight(96));

                m_nameCardBounds = bounds;
                auto inner = m_nameCardBounds.reduced(14, 10);
                inner.removeFromTop(20); // section heading
                auto nameArea = inner.removeFromTop(28);
                m_nameLabel.setBounds(nameArea.removeFromLeft(64));
                m_nameEditor.setBounds(nameArea);

                // Stats are rendered inside m_summaryBounds
                m_tracksLabel.setBounds(0, 0, 0, 0);
                m_tracksValueLabel.setBounds(0, 0, 0, 0);
                m_durationLabel.setBounds(0, 0, 0, 0);
                m_durationValueLabel.setBounds(0, 0, 0, 0);
                m_timestampLabel.setBounds(0, 0, 0, 0);
                m_timestampValueLabel.setBounds(0, 0, 0, 0);
            }

            void parentHierarchyChanged() override
            {
                if (isShowing() && !isTimerRunning())
                {
                    // Start a short timer to grab focus after the dialog window is active
                    startTimer(100);
                }
            }

            void timerCallback() override
            {
                stopTimer();
                if (auto* dialogWindow = findParentComponentOfClass<juce::DialogWindow>())
                {
                    if (dialogWindow->isActiveWindow())
                    {
                        m_nameEditor.grabKeyboardFocus();
                    }
                    else
                    {
                        // If window isn't active yet, try again
                        startTimer(50);
                    }
                }
            }

        protected:
            MetaDataEditorDialogBase(std::string_view title,
                                   const std::string& initialName,
                                   int64_t trackCount,
                                   Duration_t duration,
                                   Timestamp_t timestamp,
                                   OnDialogFinished onFinishedCallback)
                : m_initialName{initialName},
                  m_onFinishedCallback{std::move(onFinishedCallback)},
                  m_titleLabel{"titleLabel", title.data()},
                  m_saveButton{"Save"},
                  m_cancelButton{"Cancel"}
            {
                theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

                // Title Label
                m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
                m_titleLabel.setJustificationType(juce::Justification::centredLeft);
                
                // Name Editor
                m_nameLabel.setText("Name:", juce::dontSendNotification);
                m_nameEditor.setText(initialName);
                m_nameEditor.setSelectAllWhenFocused(true);

                // Statistics - format the values here
                m_tracksLabel.setText("Tracks:", juce::dontSendNotification);
                m_tracksValueLabel.setText(formatStandardStringNumber(trackCount), juce::dontSendNotification);
                
                m_durationLabel.setText("Duration:", juce::dontSendNotification);
                m_durationValueLabel.setText(durationToString(duration), juce::dontSendNotification);
                
                m_timestampLabel.setText("Created:", juce::dontSendNotification);
                m_timestampValueLabel.setText(timestampToString(timestamp), juce::dontSendNotification);

                addAndMakeVisible(m_titleLabel);
                addAndMakeVisible(m_nameLabel);
                addAndMakeVisible(m_nameEditor);
                addAndMakeVisible(m_tracksLabel);
                addAndMakeVisible(m_tracksValueLabel);
                addAndMakeVisible(m_durationLabel);
                addAndMakeVisible(m_durationValueLabel);
                addAndMakeVisible(m_timestampLabel);
                addAndMakeVisible(m_timestampValueLabel);
                addAndMakeVisible(m_saveButton);
                addAndMakeVisible(m_cancelButton);

                m_saveButton.onClick = [this] { saveChanges(); };
                m_cancelButton.onClick = [this] { closeDialog(false); };

                m_saveButton.setClickingTogglesState(true);
                m_saveButton.addShortcut(juce::KeyPress(juce::KeyPress::returnKey));
                m_nameEditor.onReturnKey = [this] { m_saveButton.triggerClick(); };
                m_nameEditor.onEscapeKey = [this] { closeDialog(false); };

                setSize(520, 260);
            }

            // Pure virtual methods that derived classes must implement
            virtual bool performRename(const std::string& newName) = 0;
            virtual std::string getErrorMessage() const = 0;

            /// @brief Override to indicate that the dialog has changes beyond just the name field.
            virtual bool hasAdditionalChanges() const { return false; }

        private:
            void saveChanges()
            {
                const auto newName = m_nameEditor.getText().toStdString();
                const bool nameChanged = !newName.empty() && newName != m_initialName;

                if (!nameChanged && !hasAdditionalChanges())
                {
                    closeDialog(false);
                    return;
                }

                if (performRename(newName))
                {
                    closeDialog(true);
                }
                else
                {
                    juce::AlertWindow::showMessageBoxAsync(
                        juce::AlertWindow::WarningIcon,
                        "Error",
                        getErrorMessage());
                }
            }

            void closeDialog(bool changed)
            {
                if (m_onFinishedCallback)
                {
                    const auto newName = m_nameEditor.getText().toStdString();
                    m_onFinishedCallback(changed, newName);
                }

                if (auto *parent = findParentComponentOfClass<juce::DialogWindow>())
                {
                    parent->exitModalState(0);
                }
            }

            // Data
            std::string m_initialName;
            OnDialogFinished m_onFinishedCallback;

            // UI Components
            juce::LookAndFeel_V4 m_lookAndFeel;
            juce::Rectangle<int> m_summaryBounds;
            juce::Rectangle<int> m_nameCardBounds;
            juce::Label m_titleLabel;
            juce::Label m_nameLabel;
            juce::TextEditor m_nameEditor;

            juce::Label m_tracksLabel;
            juce::Label m_tracksValueLabel;
            juce::Label m_durationLabel;
            juce::Label m_durationValueLabel;
            juce::Label m_timestampLabel;
            juce::Label m_timestampValueLabel;

            juce::TextButton m_saveButton;
            juce::TextButton m_cancelButton;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MetaDataEditorDialogBase)
        };
    } // namespace ui
} // namespace jucyaudio