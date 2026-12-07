#pragma once

#include <Database/Includes/INavigationNode.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_graphics/juce_graphics.h>

namespace jucyaudio
{
    namespace ui
    {
        // Forward declaration
        class MainComponent;

        // Using directives for convenience
        using database::DataAction;
        using database::INavigationNode;

        // Alias for the action callback function type
        using ToolbarNodeActionCallback = std::function<void(DataAction action)>;
        // Alias for the filter text changed callback
        using FilterTextChangedCallback = std::function<void(const juce::String &newFilterText)>;

        class DynamicToolbarComponent : public juce::Component,
                                        private juce::TextEditor::Listener // To listen for filter text changes
        {
        public:
            explicit DynamicToolbarComponent();
            ~DynamicToolbarComponent() override;

            void resized() override;
            void paint(juce::Graphics &g) override; // For background, borders, etc.
            void lookAndFeelChanged() override;

            // Sets the current INavigationNode whose actions should be displayed.
            // The node's lifetime is managed externally (e.g., by MainComponent).
            // This component does NOT retain/release the node passed here.
            void setCurrentNode(INavigationNode *node);

            // Callbacks to MainComponent
            ToolbarNodeActionCallback m_onNodeActionClicked;
            FilterTextChangedCallback m_onFilterTextChanged;

            // Method for MainComponent to set the filter text programmatically if needed
            /// Sets the box's text. With sendNotification the text is also applied as the filter, as Return applies it.
            void setFilterText(const juce::String &text, juce::NotificationType notification = juce::sendNotification);

            /// Gives the filter box the keyboard focus with its text selected, so typing replaces it (Ctrl/Cmd+F).
            void focusFilter()
            {
                m_filterTextEditor.grabKeyboardFocus();
                m_filterTextEditor.selectAll();
            }

            // Method to get the current filter text
            juce::String getFilterText() const
            {
                return m_filterTextEditor.getText();
            }

        private:
            // juce::TextEditor::Listener override
            void textEditorReturnKeyPressed(juce::TextEditor &editor) override;
            void textEditorFocusLost(juce::TextEditor &editor) override;
            // void textEditorTextChanged(juce::TextEditor& editor) override; // Use this for live filtering

            // Helper to rebuild action buttons based on the current INavigationNode
            void updateActionButtons();
            // Helper to handle when an action button is clicked
            void handleActionButtonClicked(DataAction action);
            // Shows a popup explaining the filter box syntax (field filters + full-text search).
            void showFilterHelp();

            // Non-owning pointer to the INavigationNode currently providing actions.
            INavigationNode *m_currentNode{nullptr};

            juce::TextEditor m_filterTextEditor;
            juce::Label m_filterLabel;          // Optional label for the filter box
            juce::TextButton m_filterHelpButton; // "?" — opens the filter-syntax popup
            juce::TextButton m_filterClearButton; // Clears the filter and applies the cleared filter (#71)

            /// @brief The filter box never gets narrower than this, however many buttons the current node shows.
            static constexpr int minimumFilterWidth = 200;

            friend struct DynamicToolbarTestAccess;
            
            // Store all possible action buttons (for "show all with disabled state" approach)
            struct ActionButtonInfo
            {
                DataAction action;
                std::unique_ptr<juce::DrawableButton> button;
            };
            std::vector<ActionButtonInfo> m_allActionButtons;
            std::vector<ActionButtonInfo> m_alwaysVisibleButtons; // Settings, ScanFolders etc.

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DynamicToolbarComponent)
        };

    } // namespace ui
} // namespace jucyaudio