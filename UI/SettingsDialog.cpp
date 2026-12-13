#include "SettingsDialog.h"
#include <Config/toml_backend.h>
#include <UI/CheckboxLookAndFeel.h>
#include <UI/DialogStyle.h>
#include <UI/Settings.h>
#include <UI/ThemeManager.h>
#include <Utils/LoggingUtils.h>
#include <chrono>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        extern std::string g_strConfigFilename;
        // ===========================================================================
        // ExportSettingsTab Implementation
        // ===========================================================================

        ExportSettingsTab::ExportSettingsTab()
        {
            // Configure header
            m_headerLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(18.0f)}.boldened());
            m_headerLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_headerLabel);

            // Configure labels
            for (auto *label : {&m_artistLabel, &m_albumLabel, &m_yearLabel, &m_genreLabel, &m_commentLabel})
            {
                label->setJustificationType(juce::Justification::centredRight);
                addAndMakeVisible(label);
            }

            // Configure text editors
            for (auto *editor : {&m_artistEditor, &m_albumEditor, &m_yearEditor, &m_genreEditor, &m_commentEditor})
            {
                editor->setMultiLine(false);
                editor->setReturnKeyStartsNewLine(false);
                editor->setScrollbarsShown(false);
                addAndMakeVisible(editor);
            }

            // Set default year to current year
            const auto now = std::chrono::system_clock::now();
            const auto time_t = std::chrono::system_clock::to_time_t(now);
            const auto *tm = std::localtime(&time_t);
            m_yearEditor.setText(juce::String(1900 + tm->tm_year));

            // Configure note label
            m_noteLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(12.0f)});
            m_noteLabel.setColour(juce::Label::textColourId, dialogStyle::mutedForegroundColour(*this));
            m_noteLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_noteLabel);

            // Load existing settings
            loadSettings();
        }

        void ExportSettingsTab::resized()
        {
            auto bounds = getLocalBounds().reduced(20);

            m_headerLabel.setBounds(bounds.removeFromTop(30));
            bounds.removeFromTop(20); // spacing

            const int labelWidth = 100;
            const int rowHeight = 30;
            const int spacing = 10;

            // Artist row
            auto row = bounds.removeFromTop(rowHeight);
            m_artistLabel.setBounds(row.removeFromLeft(labelWidth));
            row.removeFromLeft(spacing);
            m_artistEditor.setBounds(row);
            bounds.removeFromTop(spacing);

            // Album row
            row = bounds.removeFromTop(rowHeight);
            m_albumLabel.setBounds(row.removeFromLeft(labelWidth));
            row.removeFromLeft(spacing);
            m_albumEditor.setBounds(row);
            bounds.removeFromTop(spacing);

            // Year row
            row = bounds.removeFromTop(rowHeight);
            m_yearLabel.setBounds(row.removeFromLeft(labelWidth));
            row.removeFromLeft(spacing);
            m_yearEditor.setBounds(row.removeFromLeft(100)); // Year field is smaller
            bounds.removeFromTop(spacing);

            // Genre row
            row = bounds.removeFromTop(rowHeight);
            m_genreLabel.setBounds(row.removeFromLeft(labelWidth));
            row.removeFromLeft(spacing);
            m_genreEditor.setBounds(row);
            bounds.removeFromTop(spacing);

            // Comment row
            row = bounds.removeFromTop(rowHeight);
            m_commentLabel.setBounds(row.removeFromLeft(labelWidth));
            row.removeFromLeft(spacing);
            m_commentEditor.setBounds(row);
            bounds.removeFromTop(spacing * 2);

            // Note at bottom
            m_noteLabel.setBounds(bounds.removeFromTop(40));
        }

        void ExportSettingsTab::saveSettings()
        {
            config::theSettings.exportSettings.defaultArtist.set(m_artistEditor.getText().toStdString());
            config::theSettings.exportSettings.defaultAlbum.set(m_albumEditor.getText().toStdString());
            config::theSettings.exportSettings.defaultYear.set(m_yearEditor.getText().toStdString());
            config::theSettings.exportSettings.defaultGenre.set(m_genreEditor.getText().toStdString());
            config::theSettings.exportSettings.defaultComment.set(m_commentEditor.getText().toStdString());

            // Save to TOML file
            config::TomlBackend backend{g_strConfigFilename};
            config::theSettings.save(backend);

            spdlog::info("Export settings saved");
        }

        void ExportSettingsTab::loadSettings()
        {
            m_artistEditor.setText(juce::String{config::theSettings.exportSettings.defaultArtist});
            m_albumEditor.setText(juce::String{config::theSettings.exportSettings.defaultAlbum});
            m_yearEditor.setText(juce::String{config::theSettings.exportSettings.defaultYear});
            m_genreEditor.setText(juce::String{config::theSettings.exportSettings.defaultGenre});
            m_commentEditor.setText(juce::String{config::theSettings.exportSettings.defaultComment});

            spdlog::info("Export settings loaded");
        }

        void ExportSettingsTab::parentHierarchyChanged()
        {
            // Force text color refresh when the component is added to the window hierarchy
            // This ensures the L&F colors are properly applied to existing text
            for (auto *editor : {&m_artistEditor, &m_albumEditor, &m_yearEditor, &m_genreEditor, &m_commentEditor})
            {
                // Get the current text
                const auto text = editor->getText();
                // Clear and re-set to force color update
                editor->clear();
                editor->setText(text, juce::dontSendNotification);
                // Apply the font to ensure proper formatting
                editor->applyFontToAllText(editor->getFont());
            }
        }

        // ===========================================================================
        // GeneralSettingsTab Implementation
        // ===========================================================================

        GeneralSettingsTab::GeneralSettingsTab()
        {
            auto setupLabel = [this](juce::Label &label, const juce::String &text, float fontSize, bool isBold)
            {
                juce::Font font{juce::FontOptions{}.withHeight(fontSize)};
                if (isBold)
                    font = font.boldened();
                label.setFont(font);
                label.setText(text, juce::dontSendNotification);
                label.setJustificationType(juce::Justification::centredLeft);
                addAndMakeVisible(label);
            };

            // Backup Settings
            setupLabel(m_backupLabel, "Backup", 18.0f, true);
            setupLabel(m_backupSliderLabel, "Number of backups to keep:", 15.0f, false);
            m_backupSlider.setRange(1, 20, 1);
            m_backupSlider.setSliderStyle(juce::Slider::IncDecButtons);
            m_backupSlider.setTextBoxStyle(juce::Slider::TextBoxLeft, false, 40, 20);
            addAndMakeVisible(m_backupSlider);

            // Mix Editing Settings
            setupLabel(m_mixEditingLabel, "Mix Editing", 18.0f, true);
            m_removeFromWsToggle.setButtonText("Remove tracks from Working Set when deleting from a Mix");
            addAndMakeVisible(m_removeFromWsToggle);
            m_askBeforeRemovingToggle.setButtonText("Show confirmation before removing tracks from a Working Set");
            addAndMakeVisible(m_askBeforeRemovingToggle);
            m_clearWsAfterExportToggle.setButtonText("Clear Working Set after a successful export");
            addAndMakeVisible(m_clearWsAfterExportToggle);
            m_linkEnvelopePointsToggle.setButtonText("Automatically scale envelope points when attach points move");
            addAndMakeVisible(m_linkEnvelopePointsToggle);
            m_useSmartAutomixToggle.setButtonText("Use smart automix transitions (energy analysis)");
            addAndMakeVisible(m_useSmartAutomixToggle);
            setupLabel(m_smartAutomixMaxSearchLabel, "Smart automix max intro/outro search (seconds):", 15.0f, false);
            m_smartAutomixMaxSearchSlider.setRange(5, 180, 1);
            m_smartAutomixMaxSearchSlider.setSliderStyle(juce::Slider::IncDecButtons);
            m_smartAutomixMaxSearchSlider.setTextBoxStyle(juce::Slider::TextBoxLeft, false, 40, 20);
            addAndMakeVisible(m_smartAutomixMaxSearchSlider);
            setupLabel(m_removeTrackOptionLabel, "Default action for removing tracks from Mix:", 15.0f, false);
            m_removeTrackOptionCombo.addItem("Remove from Mix and Working Set", (int)config::RemoveTrackOption::RemoveFromBoth + 1);
            m_removeTrackOptionCombo.addItem("Remove from Mix Only", (int)config::RemoveTrackOption::RemoveFromMixOnly + 1);
            m_removeTrackOptionCombo.addItem("Always Ask", (int)config::RemoveTrackOption::AskUser + 1);
            addAndMakeVisible(m_removeTrackOptionCombo);

            // Logging Settings
            setupLabel(m_loggingLabel, "Logging", 18.0f, true);
            setupLabel(m_logLevelLabel, "Log Level:", 15.0f, false);
            m_logLevelCombo.addItem("Trace", 1);
            m_logLevelCombo.addItem("Debug", 2);
            m_logLevelCombo.addItem("Info", 3);
            m_logLevelCombo.addItem("Warn", 4);
            m_logLevelCombo.addItem("Error", 5);
            m_logLevelCombo.addItem("Critical", 6);
            addAndMakeVisible(m_logLevelCombo);

            loadSettings();
        }

        void GeneralSettingsTab::resized()
        {
            auto bounds = getLocalBounds().reduced(20);
            const int rowHeight = 25;
            const int groupSpacing = 20;
            const int labelWidth = 400; // Increased width for labels

            // Backup section
            m_backupLabel.setBounds(bounds.removeFromTop(30));
            auto backupRow = bounds.removeFromTop(rowHeight);
            m_backupSliderLabel.setBounds(backupRow.removeFromLeft(labelWidth));
            m_backupSlider.setBounds(backupRow);
            bounds.removeFromTop(groupSpacing);

            // Mix Editing section
            m_mixEditingLabel.setBounds(bounds.removeFromTop(30));
            m_removeFromWsToggle.setBounds(bounds.removeFromTop(rowHeight));
            m_askBeforeRemovingToggle.setBounds(bounds.removeFromTop(rowHeight));
            m_clearWsAfterExportToggle.setBounds(bounds.removeFromTop(rowHeight));
            m_linkEnvelopePointsToggle.setBounds(bounds.removeFromTop(rowHeight));
            m_useSmartAutomixToggle.setBounds(bounds.removeFromTop(rowHeight));
            auto smartAutomixRow = bounds.removeFromTop(rowHeight);
            m_smartAutomixMaxSearchLabel.setBounds(smartAutomixRow.removeFromLeft(labelWidth));
            m_smartAutomixMaxSearchSlider.setBounds(smartAutomixRow);
            auto mixRow = bounds.removeFromTop(rowHeight);
            m_removeTrackOptionLabel.setBounds(mixRow.removeFromLeft(labelWidth));
            m_removeTrackOptionCombo.setBounds(mixRow);
            bounds.removeFromTop(groupSpacing);

            // Logging section
            m_loggingLabel.setBounds(bounds.removeFromTop(30));
            auto logRow = bounds.removeFromTop(rowHeight);
            m_logLevelLabel.setBounds(logRow.removeFromLeft(labelWidth));
            m_logLevelCombo.setBounds(logRow);
        }

        void GeneralSettingsTab::saveSettings()
        {
            // Backup
            config::theSettings.backupSettings.numberOfBackups.set((int)m_backupSlider.getValue());

            // Mix Editing
            config::theSettings.mixEditingSettings.removeFromWorkingSetOnDelete.set(m_removeFromWsToggle.getToggleState());
            config::theSettings.mixEditingSettings.askBeforeRemovingFromWorkingSet.set(m_askBeforeRemovingToggle.getToggleState());
            config::theSettings.mixEditingSettings.clearWorkingSetAfterExport.set(m_clearWsAfterExportToggle.getToggleState());
            config::theSettings.mixEditingSettings.linkEnvelopePointsToAttachPoints.set(m_linkEnvelopePointsToggle.getToggleState());
            config::theSettings.mixEditingSettings.useSmartAutomix.set(m_useSmartAutomixToggle.getToggleState());
            config::theSettings.mixEditingSettings.smartAutomixMaxSearchSeconds.set(
                static_cast<int>(m_smartAutomixMaxSearchSlider.getValue()));
            auto removeOption = (config::RemoveTrackOption)(m_removeTrackOptionCombo.getSelectedId() - 1);
            config::theSettings.mixEditingSettings.removeTrackOption.set(removeOption);

            // Logging
            const auto logLevelStr = m_logLevelCombo.getText().toLowerCase().toStdString();
            config::theSettings.loggingSettings.logLevel.set(logLevelStr);
            setLogLevelFromString(logLevelStr);

            // Save all to TOML file
            config::TomlBackend backend{g_strConfigFilename};
            config::theSettings.save(backend);

            spdlog::info("General settings saved");
        }

        void GeneralSettingsTab::loadSettings()
        {
            // Backup
            m_backupSlider.setValue(config::theSettings.backupSettings.numberOfBackups, juce::dontSendNotification);

            // Mix Editing
            m_removeFromWsToggle.setToggleState(config::theSettings.mixEditingSettings.removeFromWorkingSetOnDelete, juce::dontSendNotification);
            m_askBeforeRemovingToggle.setToggleState(config::theSettings.mixEditingSettings.askBeforeRemovingFromWorkingSet, juce::dontSendNotification);
            m_clearWsAfterExportToggle.setToggleState(config::theSettings.mixEditingSettings.clearWorkingSetAfterExport, juce::dontSendNotification);
            m_linkEnvelopePointsToggle.setToggleState(config::theSettings.mixEditingSettings.linkEnvelopePointsToAttachPoints, juce::dontSendNotification);
            m_useSmartAutomixToggle.setToggleState(config::theSettings.mixEditingSettings.useSmartAutomix, juce::dontSendNotification);
            m_smartAutomixMaxSearchSlider.setValue(
                config::theSettings.mixEditingSettings.smartAutomixMaxSearchSeconds, juce::dontSendNotification);
            m_removeTrackOptionCombo.setSelectedId((int)config::theSettings.mixEditingSettings.removeTrackOption.get().value + 1, juce::dontSendNotification);

            // Logging
            m_logLevelCombo.setText(juce::String{config::theSettings.loggingSettings.logLevel}, juce::dontSendNotification);

            spdlog::info("General settings loaded");
        }

        void GeneralSettingsTab::parentHierarchyChanged()
        {
            m_removeFromWsToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_askBeforeRemovingToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_clearWsAfterExportToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_linkEnvelopePointsToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_useSmartAutomixToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
        }

        // ===========================================================================
        // PluginSettingsTab Implementation
        // ===========================================================================

        PluginSettingsTab::PluginSettingsTab()
        {
            m_headerLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(24.0f)}.boldened());
            m_headerLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_headerLabel);

            m_pathsLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_pathsLabel);

            m_pathsEditor.setMultiLine(true);
            m_pathsEditor.setReturnKeyStartsNewLine(true);
            m_pathsEditor.setScrollbarsShown(true);
            m_pathsEditor.setTextToShowWhenEmpty(
                "Example:\nC:\\Program Files\\Common Files\\VST3",
                dialogStyle::mutedForegroundColour(*this));
            addAndMakeVisible(m_pathsEditor);

            m_noteLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(12.0f)});
            m_noteLabel.setColour(juce::Label::textColourId, dialogStyle::mutedForegroundColour(*this));
            m_noteLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_noteLabel);

            loadSettings();
        }

        void PluginSettingsTab::resized()
        {
            auto bounds = getLocalBounds().reduced(20);
            m_headerLabel.setBounds(bounds.removeFromTop(30));
            bounds.removeFromTop(10);
            m_pathsLabel.setBounds(bounds.removeFromTop(24));
            bounds.removeFromTop(6);
            m_pathsEditor.setBounds(bounds.removeFromTop(bounds.getHeight() - 24));
            bounds.removeFromTop(6);
            m_noteLabel.setBounds(bounds.removeFromTop(18));
        }

        void PluginSettingsTab::saveSettings()
        {
            config::theSettings.audioSettings.vst3ScanPaths.set(m_pathsEditor.getText().toStdString());
            config::TomlBackend backend{g_strConfigFilename};
            config::theSettings.save(backend);
            spdlog::info("Plugin settings saved");
        }

        void PluginSettingsTab::loadSettings()
        {
            m_pathsEditor.setText(juce::String{config::theSettings.audioSettings.vst3ScanPaths}, juce::dontSendNotification);
            spdlog::info("Plugin settings loaded");
        }

        // ===========================================================================
        // SettingsComponent Implementation
        // ===========================================================================

        SettingsDialog::SettingsComponent::SettingsComponent()
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            // Create tabs
            m_generalTab = std::make_unique<GeneralSettingsTab>();
            m_exportTab = std::make_unique<ExportSettingsTab>();
            m_pluginTab = std::make_unique<PluginSettingsTab>();

            const auto tabBg = dialogStyle::backgroundColour(*this);
            // Add tabs to tabbed component
            m_tabbedComponent.addTab("General", tabBg, m_generalTab.get(), false);
            m_tabbedComponent.addTab("Export Settings", tabBg, m_exportTab.get(), false);
            m_tabbedComponent.addTab("Plugins", tabBg, m_pluginTab.get(), false);

            addAndMakeVisible(m_tabbedComponent);

            // Configure buttons
            m_saveButton.onClick = [this]()
            {
                saveAllSettings();
                if (auto *dialog = findParentComponentOfClass<SettingsDialog>())
                {
                    dialog->closeButtonPressed();
                }
            };
            addAndMakeVisible(m_saveButton);

            m_cancelButton.onClick = [this]()
            {
                if (auto *dialog = findParentComponentOfClass<SettingsDialog>())
                {
                    dialog->closeButtonPressed();
                }
            };
            addAndMakeVisible(m_cancelButton);

            setSize(760, 520);
        }

        SettingsDialog::SettingsComponent::~SettingsComponent()
        {
            setLookAndFeel(nullptr);
        }

        void SettingsDialog::SettingsComponent::paint(juce::Graphics &g)
        {
            g.fillAll(dialogStyle::backgroundColour(*this));
            const auto fg = dialogStyle::foregroundColour(*this);
            g.setColour(fg.withAlpha(0.10f));
            g.drawHorizontalLine(getHeight() - 48, 12.0f, static_cast<float>(getWidth() - 12));
        }

        void SettingsDialog::SettingsComponent::resized()
        {
            auto bounds = getLocalBounds();

            // Button bar at bottom
            auto buttonBar = bounds.removeFromBottom(48).reduced(16, 8);

            constexpr int buttonWidth = 96;
            constexpr int buttonSpacing = 10;

            m_cancelButton.setBounds(buttonBar.removeFromRight(buttonWidth));
            buttonBar.removeFromRight(buttonSpacing);
            m_saveButton.setBounds(buttonBar.removeFromRight(buttonWidth));

            // Tabs fill remaining space
            m_tabbedComponent.setBounds(bounds.reduced(12, 8));
        }

        void SettingsDialog::SettingsComponent::saveAllSettings()
        {
            m_generalTab->saveSettings();
            m_exportTab->saveSettings();
            m_pluginTab->saveSettings();
        }

        // ===========================================================================
        // SettingsDialog Implementation
        // ===========================================================================

        SettingsDialog::SettingsDialog()
            : SingletonDialog{"Settings",
                  juce::LookAndFeel::getDefaultLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId),
                  true} // Has close button
        {
            // Don't create content here - it will be done after L&F is set
            setResizable(true, true);
        }

        void SettingsDialog::initializeContent()
        {
            // This should be called AFTER the L&F has been set by showSingletonDialog
            if (getContentComponent() == nullptr)
            {
                setContentOwned(new SettingsComponent{}, true);
            }
        }

        void SettingsDialog::showSettingsDialog(juce::Component *centreAroundComponent)
        {
            // Use the singleton management from the base class
            if (auto *existing = getCurrentInstance())
            {
                existing->toFront(true);
                return;
            }

            // Create new dialog (which will register itself as the current instance)
            // Note: Dialog manages its own lifetime via closeButtonPressed() - not a leak
            auto *dialog = new SettingsDialog{}; //-V773

            // Apply L&F BEFORE creating content
            if (centreAroundComponent)
            {
                dialog->setLookAndFeel(&centreAroundComponent->getLookAndFeel());
            }

            // Now create content with proper L&F. This will also set the dialog's size.
            dialog->initializeContent();

            // Configure and show
            dialog->setAlwaysOnTop(true);
            dialog->setUsingNativeTitleBar(true);

            if (centreAroundComponent)
            {
                dialog->centreAroundComponent(centreAroundComponent, dialog->getWidth(), dialog->getHeight());
            }
            else
            {
                dialog->centreWithSize(dialog->getWidth(), dialog->getHeight());
            }

            dialog->setVisible(true);
            dialog->toFront(true);
            dialog->grabKeyboardFocus();
        } //-V773
    } // namespace ui
} // namespace jucyaudio
