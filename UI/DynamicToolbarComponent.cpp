#include <UI/DynamicToolbarComponent.h>
#include <UI/MainComponent.h>
#include <Utils/UiUtils.h>
#include <BinaryData.h>

namespace jucyaudio
{
    namespace ui
    {

        DynamicToolbarComponent::DynamicToolbarComponent()
        {
            // Configure Filter Label
            m_filterLabel.setText("Filter:", juce::dontSendNotification);
            m_filterLabel.setJustificationType(juce::Justification::centredRight);
            addAndMakeVisible(m_filterLabel);

            // Configure Filter Text Editor
            m_filterTextEditor.setMultiLine(false);
            m_filterTextEditor.setReturnKeyStartsNewLine(false);
            m_filterTextEditor.addListener(this); // Listen for text changes, return key, focus loss
            m_filterTextEditor.setTextToShowWhenEmpty("Search or filter (e.g., year:1991, bpm:>120)", juce::Colours::grey);
            addAndMakeVisible(m_filterTextEditor);

            // "?" button next to the filter box: opens a popup explaining the filter syntax.
            m_filterHelpButton.setButtonText("?");
            m_filterHelpButton.setTooltip("Filter syntax help");
            m_filterHelpButton.onClick = [this] { showFilterHelp(); };
            addAndMakeVisible(m_filterHelpButton);

            // Clears the box and applies the cleared filter, the way Return applies a typed one. Clearing the text
            // alone would leave the view filtered by a box that looks empty.
            m_filterClearButton.setButtonText(juce::String::fromUTF8("\xc3\x97")); // multiplication sign
            m_filterClearButton.setTooltip("Clear the filter");
            m_filterClearButton.onClick = [this]
            {
                setFilterText({}, juce::sendNotification);
            };
            addAndMakeVisible(m_filterClearButton);

            // Create all possible action buttons upfront (for consistent UI)
            const DataAction allActions[] = {
                DataAction::Play,
                DataAction::CreateWorkingSet,
                DataAction::CreateMix,
                DataAction::ShowDetails,
                DataAction::EditWorkingSetMetadata,
                DataAction::EditMixMetadata,
                DataAction::RemoveTracks,
                DataAction::Delete,
                DataAction::ExportMix,
                DataAction::RunBpmAnalysis,
                DataAction::ShowMixEditor,
                DataAction::ShowTrackEditor,
                DataAction::ShowInFolder,
                DataAction::RemoveDuplicates
            };
            
            // Create special always-visible buttons (Settings, ScanFolders, ShowEqualizer, ShowReverb)
            const DataAction alwaysVisibleActions[] = {
                DataAction::Settings,
                DataAction::ScanFolders,
                DataAction::ShowEqualizer,
                DataAction::ShowReverb,
                DataAction::ShowMasterEffects,
                DataAction::ToggleMasterEffectsBypass
            };

            for (const auto action : allActions)
            {
                auto icon = dataActionToIcon(action, &getLookAndFeel());
                if (icon)
                {
                    auto button = std::make_unique<juce::DrawableButton>(
                        dataActionToString(action, nullptr),
                        juce::DrawableButton::ImageFitted
                    );
                    
                    button->setImages(icon.get());
                    button->setTooltip(dataActionToString(action, nullptr));
                    button->setEnabled(false); // Start disabled
                    
                    // Capture action by value for the lambda
                    button->onClick = [this, action]
                    {
                        handleActionButtonClicked(action);
                    };
                    
                    addAndMakeVisible(button.get());
                    m_allActionButtons.emplace_back(ActionButtonInfo{action, std::move(button)});
                }
            }
            
            // Create the always-visible buttons (Settings, ScanFolders)
            for (const auto action : alwaysVisibleActions)
            {
                auto icon = dataActionToIcon(action, &getLookAndFeel());
                if (icon)
                {
                    auto button = std::make_unique<juce::DrawableButton>(
                        dataActionToString(action, nullptr),
                        juce::DrawableButton::ImageFitted
                    );
                    
                    button->setImages(icon.get());
                    button->setTooltip(dataActionToString(action, nullptr));
                    button->setEnabled(true); // Always enabled
                    
                    // Capture action by value for the lambda
                    button->onClick = [this, action]
                    {
                        handleActionButtonClicked(action);
                    };
                    
                    addAndMakeVisible(button.get());
                    m_alwaysVisibleButtons.emplace_back(ActionButtonInfo{action, std::move(button)});
                }
            }

            // Don't call updateActionButtons() here - wait until setCurrentNode() is called
        }

        DynamicToolbarComponent::~DynamicToolbarComponent()
        {
            m_filterTextEditor.removeListener(this);
            // m_allActionButtons will automatically clean up via unique_ptr destructors
        }

        void DynamicToolbarComponent::paint(juce::Graphics &g)
        {
            // Fill background, draw a border, etc.
            g.fillAll(getLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId).darker(0.1f)); // Example background
            g.setColour(juce::Colours::black.withAlpha(0.5f));
            g.drawLine(0, (float)getHeight() - 1.0f, (float)getWidth(), (float)getHeight() - 1.0f, 1.0f); // Bottom border line
        }

        void DynamicToolbarComponent::lookAndFeelChanged()
        {
            // Reload icons with new accent color when theme changes
            for (auto& buttonInfo : m_allActionButtons)
            {
                auto icon = dataActionToIcon(buttonInfo.action, &getLookAndFeel());
                if (icon && buttonInfo.button)
                {
                    buttonInfo.button->setImages(icon.get());
                }
            }
            
            for (auto& buttonInfo : m_alwaysVisibleButtons)
            {
                auto icon = dataActionToIcon(buttonInfo.action, &getLookAndFeel());
                if (icon && buttonInfo.button)
                {
                    buttonInfo.button->setImages(icon.get());
                }
            }
            
            repaint();
        }

        void DynamicToolbarComponent::resized()
        {
            auto bounds = getLocalBounds().reduced(5); // Add some padding

            // Label, filter box, clear and help buttons, then the action buttons; the always-visible buttons sit
            // at the right. The filter box gets whatever the buttons leave (#71), so the buttons are measured
            // first and the box is placed last - and never narrower than minimumFilterWidth, so it does not
            // collapse on a node with many actions. Its width follows the node's buttons as you navigate.

            const int labelWidth = 60;
            const int buttonSpacing = 5;
            // Make buttons similar size to transport buttons (70% of toolbar height minus some padding)
            const int buttonSize = static_cast<int>(getHeight() * 0.7f) - 4;

            const auto present = [](const std::vector<ActionButtonInfo> &buttons)
            {
                return static_cast<int>(std::count_if(buttons.begin(),
                    buttons.end(),
                    [](const ActionButtonInfo &info)
                    {
                        return info.button != nullptr;
                    }));
            };
            const int alwaysVisibleWidth = present(m_alwaysVisibleButtons) * (buttonSize + buttonSpacing) + buttonSpacing * 2;
            const int actionWidth = present(m_allActionButtons) * (buttonSize + buttonSpacing) + buttonSpacing * 2;
            const int fixedWidth = labelWidth + 2 * buttonSize; // label, clear and help buttons
            const int filterWidth = std::max(minimumFilterWidth, bounds.getWidth() - fixedWidth - actionWidth - alwaysVisibleWidth);

            m_filterLabel.setBounds(bounds.removeFromLeft(labelWidth));
            m_filterTextEditor.setBounds(bounds.removeFromLeft(filterWidth).reduced(0, 2)); // Reduce vertical padding a bit
            m_filterClearButton.setBounds(bounds.removeFromLeft(buttonSize).reduced(2, 2));
            m_filterHelpButton.setBounds(bounds.removeFromLeft(buttonSize).reduced(2, 2)); // "?" syntax-help button

            // The always-visible buttons on the right
            const int buttonY = (bounds.getHeight() - buttonSize) / 2 + bounds.getY();
            int rightX = bounds.getRight();
            
            // Layout always-visible buttons from right to left
            for (auto it = m_alwaysVisibleButtons.rbegin(); it != m_alwaysVisibleButtons.rend(); ++it)
            {
                if (it->button)
                {
                    rightX -= buttonSize;
                    it->button->setBounds(rightX, buttonY, buttonSize, buttonSize);
                    it->button->setEdgeIndent(buttonSize / 5);
                    rightX -= buttonSpacing;
                }
            }
            
            // Add separator space between regular buttons and always-visible buttons
            const int rightBoundary = rightX - buttonSpacing * 2;
            
            bounds.removeFromLeft(buttonSpacing * 2); // Space between filter and buttons
            
            // Layout regular action buttons (showing all, enabled/disabled based on context)
            int x = bounds.getX();
            
            for (auto &buttonInfo : m_allActionButtons)
            {
                if (buttonInfo.button)
                {
                    // A button that does not fit is hidden. Left alone it kept the bounds a wider toolbar gave it,
                    // over the always-visible buttons, and still took clicks there (#84). It shows again when the
                    // toolbar has room for it.
                    const bool fits = x + buttonSize <= rightBoundary;
                    buttonInfo.button->setVisible(fits);
                    if (fits)
                    {
                        buttonInfo.button->setBounds(x, buttonY, buttonSize, buttonSize);
                        buttonInfo.button->setEdgeIndent(buttonSize / 5); // Add some padding inside the button (less padding for larger buttons)
                        x += buttonSize + buttonSpacing;
                    }
                }
            }
        }

        void DynamicToolbarComponent::setCurrentNode(INavigationNode *node)
        {
            if (m_currentNode == node)
            {
                // If it's the same node, its available actions might have changed,
                // so it's usually safest to rebuild the buttons.
            }
            m_currentNode = node;
            updateActionButtons();
        }

        void DynamicToolbarComponent::setFilterText(const juce::String &text, juce::NotificationType notification)
        {
            // The box's own change notification reaches nobody: a filter is applied on Return and by the clear
            // button. Notifying applies it the same way, so the view is not left filtered by text the box no
            // longer shows (#204). Empty text goes through clear(), which also drops the undo history:
            // setText() keeps it when the box is already empty, and Undo would then bring back a filter that is
            // shown but not applied.
            if (text.isEmpty())
            {
                m_filterTextEditor.clear();
            }
            else
            {
                m_filterTextEditor.setText(text, false);
            }
            if (notification == juce::sendNotification && m_onFilterTextChanged)
            {
                m_onFilterTextChanged(text);
            }
        }

        // --- juce::TextEditor::Listener overrides ---
        void DynamicToolbarComponent::textEditorReturnKeyPressed(juce::TextEditor & /*editor*/)
        {
            // Typically, return key confirms the filter.
            if (m_onFilterTextChanged)
            {
                m_onFilterTextChanged(m_filterTextEditor.getText());
            }
            // Optionally, move focus away or to the next component (e.g., the data view)
            // giveAwayKeyboardFocus();
        }

        void DynamicToolbarComponent::textEditorFocusLost(juce::TextEditor & /*editor*/)
        {
            // Apply filter when focus is lost, if not doing live filtering.
            // If doing live filtering via textEditorTextChanged, this might be redundant
            // or could be a final confirmation.
            // For now, let's assume textEditorTextChanged is the primary mechanism if live.
            // If not live, this is where you'd trigger it.
            // if (m_onFilterTextChanged)
            // {
            //     m_onFilterTextChanged(m_filterTextEditor.getText());
            // }
        }

        // Uncomment this for live filtering as the user types:
        /*
        void DynamicToolbarComponent::textEditorTextChanged(juce::TextEditor& editor)
        {
            if (m_onFilterTextChanged)
            {
                m_onFilterTextChanged(editor.getText());
            }
        }
        */

        // --- Private Helper Methods ---
        void DynamicToolbarComponent::updateActionButtons()
        {
            // Get available actions from current node
            DataActions availableActions;
            if (m_currentNode)
            {
                availableActions = m_currentNode->getNodeActions();
            }

            // Enable/disable buttons based on available actions
            for (auto &buttonInfo : m_allActionButtons)
            {
                const bool isAvailable = std::find(availableActions.begin(), availableActions.end(), buttonInfo.action) != availableActions.end();
                buttonInfo.button->setEnabled(isAvailable);
                
                // Update tooltip with context-aware text if we have a node
                if (m_currentNode)
                {
                    buttonInfo.button->setTooltip(dataActionToString(buttonInfo.action, m_currentNode));
                }
                
                // Optionally adjust opacity for disabled buttons
                buttonInfo.button->setAlpha(isAvailable ? 1.0f : 0.4f);
            }
        }

        void DynamicToolbarComponent::handleActionButtonClicked(DataAction action)
        {
            if (m_onNodeActionClicked)
            {
                m_onNodeActionClicked(action);
            }
        }

        void DynamicToolbarComponent::showFilterHelp()
        {
            // Reference for the syntax that already exists (FilterParser field filters + SQLite
            // FTS5 free-text). Shown as a CallOutBox bubble anchored to the "?" button.
            const juce::String help = "FILTER SYNTAX\n"
                                      "\n"
                                      "Field filters - whole field, case-insensitive:\n"
                                      "  artist:Autechre   title:Roygbiv   codec:FLAC\n"
                                      "  artist:\"the the\"     quotes for a value with spaces\n"
                                      "  album:*moon*         * matches anything\n"
                                      "  artist:\"dr walker*\"  artist:\"* *\" (has a space)\n"
                                      "  artist:A\\*Teens      \\* is an asterisk\n"
                                      "\n"
                                      "Numeric fields - compare or range:\n"
                                      "  bpm:120   bpm:>120   year:<2000   year:1990..1995\n"
                                      "  bpm:120 is 120.00 to 120.99; bpm:120.5 is exactly 120.5\n"
                                      "\n"
                                      "Fields:\n"
                                      "  artist, album, album_artist, title, year, bpm, key,\n"
                                      "  codec, bitrate, rating, track, disc, samplerate,\n"
                                      "  channels, play_count\n"
                                      "\n"
                                      "Free text - full-text search (whole words, any text field):\n"
                                      "  boards               word match anywhere\n"
                                      "  board*               prefix match\n"
                                      "  \"boards of canada\"    exact phrase\n"
                                      "  drum OR bass         deep NOT house\n"
                                      "\n"
                                      "Combine freely:\n"
                                      "  artist:Autechre year:1994..1998 ambient\n";

            auto content = std::make_unique<juce::TextEditor>();
            content->setMultiLine(true, false);
            content->setReadOnly(true);
            content->setCaretVisible(false);
            content->setScrollbarsShown(true);
            content->setPopupMenuEnabled(false);
            content->setFont(juce::Font{juce::FontOptions{}.withName(juce::Font::getDefaultMonospacedFontName()).withHeight(13.0f)});
            content->setText(help, false);
            content->setSize(460, 340);

            juce::CallOutBox::launchAsynchronously(std::move(content), m_filterHelpButton.getScreenBounds(), nullptr);
        }

    } // namespace ui
} // namespace jucyaudio
