#include <UI/ColumnConfiguratorDialog.h>
#include <UI/DialogStyle.h>
#include <UI/MainComponent.h>
#include <algorithm> // For std::sort, std::find_if
#include <format>

namespace jucyaudio
{
    namespace ui
    {

        // Anonymous namespace for constants
        namespace
        {
            constexpr int dialogWidth = 580;
            constexpr int dialogHeight = 480;
            constexpr int buttonWidth = 104;
            constexpr int buttonHeight = 30;
            constexpr int margin = 16;
            constexpr int summaryHeight = 62;
            constexpr int rowHeight = 28;
        } // namespace

        ColumnConfigurationDialogComponent::ColumnConfigurationDialogComponent(const juce::String &viewName,
            const std::vector<database::DataColumn> &allAvailableColumnsFromNode,
            config::TypedValueVector<config::DataViewColumnSection> &columnsConfigToModify,
            ColumnsConfiguredCallback onConfiguredCallback)
            : m_titleLabel{"title", "Configure Columns"},
              m_subtitleLabel{"subtitle", "Check columns to display and use Move Up / Move Down to set their order."},
              m_columnsListBox{"colsListBox", this},
              m_moveUpButton{"Move Up"},
              m_moveDownButton{"Move Down"},
              m_okButton{"OK"},
              m_cancelButton{"Cancel"},
              m_resetButton{"Reset to Defaults"},
              m_viewName{viewName},
              m_allAvailableColumns{allAvailableColumnsFromNode},
              m_columnsConfigToModifyRef{columnsConfigToModify},
              m_onConfiguredCallback{std::move(onConfiguredCallback)}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            addAndMakeVisible(m_titleLabel);
            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);

            addAndMakeVisible(m_subtitleLabel);
            m_subtitleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_subtitleLabel.setJustificationType(juce::Justification::centredLeft);
            m_subtitleLabel.setColour(juce::Label::textColourId, dialogStyle::mutedForegroundColour(*this));

            addAndMakeVisible(m_columnsListBox);
            m_columnsListBox.setRowHeight(rowHeight);
            m_columnsListBox.setOutlineThickness(0);

            addAndMakeVisible(m_moveUpButton);
            m_moveUpButton.addListener(this);
            m_moveUpButton.setEnabled(false);

            addAndMakeVisible(m_moveDownButton);
            m_moveDownButton.addListener(this);
            m_moveDownButton.setEnabled(false);

            addAndMakeVisible(m_okButton);
            m_okButton.addListener(this);

            addAndMakeVisible(m_cancelButton);
            m_cancelButton.addListener(this);

            addAndMakeVisible(m_resetButton);
            m_resetButton.addListener(this);

            populateInternalColumnList(); // Initialize m_dialogColumnStates
            m_columnsListBox.updateContent();

            setSize(dialogWidth, dialogHeight);
        }

        ColumnConfigurationDialogComponent::~ColumnConfigurationDialogComponent()
        {
            m_columnsListBox.setModel(nullptr);
            setLookAndFeel(nullptr);
        }

        void ColumnConfigurationDialogComponent::populateInternalColumnList()
        {
            m_dialogColumnStates.clear();

            // Get current configuration (or defaults if config is empty)
            // config::getFromConfig in DynamicColumnManager has logic for this.
            // We need to adapt that or replicate. For now, assume m_columnsConfigToModifyRef
            // is either populated or we build defaults.

            // If m_columnsConfigToModifyRef is empty, create a default based on allAvailableColumns
            if (m_columnsConfigToModifyRef.empty())
            {
                int defaultOrder = 0;
                for (const auto &availableCol : m_allAvailableColumns)
                {
                    // Assume all columns are visible by default if no config
                    // You might have a DataColumn::defaultVisible property
                    m_dialogColumnStates.emplace_back(availableCol, true, availableCol.defaultWidth, defaultOrder++);
                }
            }
            else
            {
                // Build m_dialogColumnStates based on m_allAvailableColumns and the existing config
                // 1. Add all configured (visible) columns in their configured order
                int order = 0;
                for (const auto &configuredSectionPtr : m_columnsConfigToModifyRef.get())
                {
                    const auto &configuredSection = *configuredSectionPtr;
                    auto it = std::find_if(m_allAvailableColumns.begin(),
                        m_allAvailableColumns.end(),
                        [&](const database::DataColumn &dc)
                        {
                            return dc.name == configuredSection.columnName.get();
                        });
                    if (it != m_allAvailableColumns.end())
                    {
                        m_dialogColumnStates.emplace_back(*it, true, configuredSection.columnWidth.get(), order++);
                    }
                }
                // 2. Add all other available (but not configured = not visible) columns at the end
                for (const auto &availableCol : m_allAvailableColumns)
                {
                    bool alreadyAdded = false;
                    for (const auto &dialogStateCol : m_dialogColumnStates)
                    {
                        if (dialogStateCol.originalDataColumn.name == availableCol.name)
                        {
                            alreadyAdded = true;
                            break;
                        }
                    }
                    if (!alreadyAdded)
                    {
                        m_dialogColumnStates.emplace_back(availableCol, false, availableCol.defaultWidth, order++);
                    }
                }
            }
            // No need to sort m_dialogColumnStates here; its order IS the display order for the ListBox.
            // The ListBox will display them as they are in m_dialogColumnStates.
            // Visibility is handled by the checkbox in paintListBoxItem.
            // Reordering (Move Up/Down) will directly manipulate m_dialogColumnStates.
        }

        void ColumnConfigurationDialogComponent::paint(juce::Graphics &g)
        {
            g.fillAll(dialogStyle::backgroundColour(*this));

            if (!m_summaryBounds.isEmpty())
            {
                dialogStyle::drawCard(g, *this, m_summaryBounds);
                const auto visibleCount = static_cast<size_t>(std::count_if(m_dialogColumnStates.begin(),
                    m_dialogColumnStates.end(),
                    [](const ConfigurableColumn &c)
                    {
                        return c.isVisible;
                    }));
                dialogStyle::drawStatColumn(g,
                    *this,
                    m_summaryBounds,
                    0,
                    2,
                    "VIEW",
                    m_viewName,
                    "Active table layout",
                    false);
                dialogStyle::drawStatColumn(g,
                    *this,
                    m_summaryBounds,
                    1,
                    2,
                    "VISIBLE COLUMNS",
                    juce::String{std::format("{} of {}", visibleCount, m_dialogColumnStates.size())},
                    "Double-click a row to toggle",
                    true);
            }

            dialogStyle::drawFrame(g, *this, m_listFrameBounds);
        }

        void ColumnConfigurationDialogComponent::resized()
        {
            auto area = getLocalBounds().reduced(margin);

            m_titleLabel.setBounds(area.removeFromTop(26));
            m_subtitleLabel.setBounds(area.removeFromTop(18));
            area.removeFromTop(12);

            m_summaryBounds = area.removeFromTop(summaryHeight);
            area.removeFromTop(12);

            auto footer = area.removeFromBottom(buttonHeight);
            area.removeFromBottom(12);
            m_resetButton.setBounds(footer.removeFromLeft(130));
            m_cancelButton.setBounds(footer.removeFromRight(96));
            footer.removeFromRight(10);
            m_okButton.setBounds(footer.removeFromRight(96));

            auto sidePanel = area.removeFromRight(buttonWidth);
            area.removeFromRight(10);
            m_moveUpButton.setBounds(sidePanel.removeFromTop(buttonHeight));
            sidePanel.removeFromTop(8);
            m_moveDownButton.setBounds(sidePanel.removeFromTop(buttonHeight));

            m_listFrameBounds = area;
            m_columnsListBox.setBounds(m_listFrameBounds.reduced(1));
        }

        void ColumnConfigurationDialogComponent::buttonClicked(juce::Button *button)
        {
            if (button == &m_okButton)
            {
                applyChanges();
                if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
                    dw->exitModalState(1);
            }
            else if (button == &m_cancelButton)
            {
                if (m_onConfiguredCallback)
                    m_onConfiguredCallback(false); // No changes applied
                if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
                    dw->exitModalState(0);
            }
            else if (button == &m_resetButton)
            {
                resetToDefaults();
            }
            else if (button == &m_moveUpButton || button == &m_moveDownButton)
            {
                int selectedRow = m_columnsListBox.getSelectedRow();
                if (selectedRow != -1)
                {
                    int direction = (button == &m_moveUpButton) ? -1 : 1;
                    int newRow = selectedRow + direction;
                    if (newRow >= 0 && static_cast<size_t>(newRow) < m_dialogColumnStates.size())
                    {
                        // Only move among visible items, or allow moving into hidden?
                        // For simplicity, let's assume we only reorder within m_dialogColumnStates as a whole.
                        // The "displayOrder" field would be key if sorting visible ones separately.
                        // Direct swap in m_dialogColumnStates:
                        std::swap(m_dialogColumnStates[selectedRow], m_dialogColumnStates[newRow]);
                        m_columnsListBox.updateContent();
                        m_columnsListBox.selectRow(newRow); // Keep selection on moved item
                        m_columnsListBox.scrollToEnsureRowIsOnscreen(newRow);
                    }
                }
            }
        }

        // --- ListBoxModel ---
        int ColumnConfigurationDialogComponent::getNumRows()
        {
            return static_cast<int>(m_dialogColumnStates.size());
        }

        void ColumnConfigurationDialogComponent::paintListBoxItem(int rowNumber, juce::Graphics &g, int width, int height, bool rowIsSelected)
        {
            if (rowNumber < 0 || rowNumber >= static_cast<int>(m_dialogColumnStates.size()))
            {
                return;
            }

            const auto bg = dialogStyle::backgroundColour(*this);
            const auto altBg = dialogStyle::alternateBackgroundColour(*this);
            const auto fg = dialogStyle::foregroundColour(*this);
            const auto muted = dialogStyle::mutedForegroundColour(*this);
            const auto accent = dialogStyle::accentColour(*this);

            if (rowIsSelected)
            {
                g.setColour(accent.withAlpha(0.18f));
                g.fillRect(0, 0, width, height);
                g.setColour(accent);
                g.fillRect(0, 0, 3, height);
            }
            else if (rowNumber % 2 == 1)
            {
                g.setColour(altBg.interpolatedWith(bg, 0.45f));
                g.fillRect(0, 0, width, height);
            }
            else
            {
                g.setColour(bg);
                g.fillRect(0, 0, width, height);
            }

            g.setColour(fg.withAlpha(0.06f));
            g.drawHorizontalLine(height - 1, 0.0f, static_cast<float>(width));

            const auto &colState = m_dialogColumnStates[static_cast<size_t>(rowNumber)];

            // Checkbox for visibility
            juce::Rectangle<int> checkboxBounds(10, (height - 16) / 2, 16, 16);
            getLookAndFeel().drawTickBox(g,
                *this,
                checkboxBounds.getX(),
                checkboxBounds.getY(),
                checkboxBounds.getWidth(),
                checkboxBounds.getHeight(),
                colState.isVisible,
                true,   // isEnabled
                false,  // isMouseOver
                false); // isMouseDown

            g.setColour(colState.isVisible ? fg : muted);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(13.5f)}.withStyle(colState.isVisible ? juce::Font::plain : juce::Font::italic));
            g.drawText(juce::String::fromUTF8(colState.originalDataColumn.name.c_str()),
                checkboxBounds.getRight() + 10,
                0,
                width - (checkboxBounds.getRight() + 18),
                height,
                juce::Justification::centredLeft,
                true);
        }

        void ColumnConfigurationDialogComponent::listBoxItemClicked(int rowNumber, const juce::MouseEvent &event)
        {
            if (rowNumber < 0 || rowNumber >= static_cast<int>(m_dialogColumnStates.size()))
            {
                return;
            }

            // Toggle visibility if checkbox area is clicked
            juce::Rectangle<int> checkboxBounds(6, (m_columnsListBox.getRowHeight() - 22) / 2, 24, 22);
            if (checkboxBounds.contains(event.x, event.y))
            {
                m_dialogColumnStates[static_cast<size_t>(rowNumber)].isVisible = !m_dialogColumnStates[static_cast<size_t>(rowNumber)].isVisible;
                m_columnsListBox.repaintRow(rowNumber);
                repaint(m_summaryBounds);
            }
            m_moveUpButton.setEnabled(rowNumber > 0);
            m_moveDownButton.setEnabled(rowNumber < getNumRows() - 1 && getNumRows() > 1);
        }

        void ColumnConfigurationDialogComponent::listBoxItemDoubleClicked(int rowNumber, const juce::MouseEvent & /*event*/)
        {
            if (rowNumber < 0 || rowNumber >= static_cast<int>(m_dialogColumnStates.size()))
            {
                return;
            }
            m_dialogColumnStates[static_cast<size_t>(rowNumber)].isVisible = !m_dialogColumnStates[static_cast<size_t>(rowNumber)].isVisible;
            m_columnsListBox.repaintRow(rowNumber);
            repaint(m_summaryBounds);
        }

        void ColumnConfigurationDialogComponent::selectedRowsChanged(int lastRowSelected)
        {
            m_moveUpButton.setEnabled(lastRowSelected > 0);
            m_moveDownButton.setEnabled(lastRowSelected >= 0 && lastRowSelected < getNumRows() - 1 && getNumRows() > 1);
        }

        void ColumnConfigurationDialogComponent::applyChanges()
        {
            m_columnsConfigToModifyRef.clear(); // Clear the existing config sections

            // Iterate m_dialogColumnStates. Only add VISIBLE ones to the config,
            // in their CURRENT order in m_dialogColumnStates.
            for (const auto &colState : m_dialogColumnStates)
            {
                if (colState.isVisible)
                {
                    auto *newConfigSection = m_columnsConfigToModifyRef.addNew();
                    newConfigSection->columnName.set(colState.originalDataColumn.name);
                    newConfigSection->columnWidth.set(colState.currentWidth); // Or get current width from table header if edited there
                }
            }
            // The config is now updated.
            if (m_onConfiguredCallback)
                m_onConfiguredCallback(true); // Signal changes were made
        }

        void ColumnConfigurationDialogComponent::resetToDefaults()
        {
            m_columnsConfigToModifyRef.clear(); // Clear specific config

            // Re-populate internal list with defaults (all available, visible, default order/width)
            m_dialogColumnStates.clear();
            int defaultOrder = 0;
            for (const auto &availableCol : m_allAvailableColumns)
            {
                // Assuming a DataColumn has a defaultVisible flag or all are visible by default
                bool isDefaultVisible = true; // Or availableCol.defaultIsVisible;
                m_dialogColumnStates.emplace_back(availableCol, isDefaultVisible, availableCol.defaultWidth, defaultOrder++);
            }
            m_columnsListBox.updateContent();
            m_columnsListBox.repaint();
            repaint(m_summaryBounds);
            // User still needs to click OK to save this reset state.
        }

    } // namespace ui
} // namespace jucyaudio
