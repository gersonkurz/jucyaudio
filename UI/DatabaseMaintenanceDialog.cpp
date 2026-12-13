#include "DatabaseMaintenanceDialog.h"
#include <Database/DatabaseBackupManager.h>
#include <Database/TrackLibrary.h>
#include <UI/CheckboxLookAndFeel.h>
#include <UI/CustomColourIds.h>
#include <UI/ThemeManager.h>
#include <Utils/AssortedUtils.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <format>
#include <regex>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        namespace
        {
            constexpr int kDefaultWidth = 560;
            constexpr int kDefaultHeight = 416;
            constexpr int kMargin = 16;
            constexpr int kSummaryHeight = 64;
            constexpr int kButtonHeight = 32;

            juce::String formatBytes(uint64_t bytes)
            {
                constexpr double kKiB = 1024.0;
                constexpr double kMiB = 1024.0 * 1024.0;
                constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;

                if (bytes < 1024)
                {
                    return juce::String{std::format("{} B", bytes)};
                }
                if (static_cast<double>(bytes) < kMiB)
                {
                    return juce::String{std::format("{:.1f} KB", static_cast<double>(bytes) / kKiB)};
                }
                if (static_cast<double>(bytes) < kGiB)
                {
                    return juce::String{std::format("{:.1f} MB", static_cast<double>(bytes) / kMiB)};
                }
                return juce::String{std::format("{:.2f} GB", static_cast<double>(bytes) / kGiB)};
            }
        } // namespace

        DatabaseMaintenanceDialog::DatabaseMaintenanceDialog(const std::vector<BackupEntry> &availableBackups, CompletionCallback onComplete)
            : m_backups{availableBackups},
              m_onComplete{std::move(onComplete)},
              m_titleLabel{"titleLabel", "Database Maintenance"},
              m_subtitleLabel{"subtitleLabel", "Optimize the SQLite library database or restore from a previous backup."}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            // Inspect current database file size once for the summary strip
            const auto dbPath = database::theTrackLibrary.getDatabaseFilePath();
            std::error_code ec;
            if (!dbPath.empty() && std::filesystem::exists(dbPath, ec) && !ec)
            {
                const auto size = std::filesystem::file_size(dbPath, ec);
                if (!ec)
                {
                    m_databaseSizeBytes = size;
                    m_hasDatabaseSize = true;
                }
            }

            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);

            // Header
            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_titleLabel);

            m_subtitleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_subtitleLabel.setJustificationType(juce::Justification::centredLeft);
            m_subtitleLabel.setColour(juce::Label::textColourId, muted);
            addAndMakeVisible(m_subtitleLabel);

            // Maintenance checkboxes
            m_backupCheckbox.setButtonText("Back up database before maintenance");
            m_backupCheckbox.setToggleState(false, juce::dontSendNotification);
            m_backupCheckbox.onClick = [this]()
            {
                updateControlStates();
            };
            addAndMakeVisible(m_backupCheckbox);

            m_performanceCheckbox.setButtonText("Run performance operations (VACUUM, rebuild search indexes)");
            m_performanceCheckbox.setToggleState(true, juce::dontSendNotification);
            m_performanceCheckbox.onClick = [this]()
            {
                updateControlStates();
            };
            addAndMakeVisible(m_performanceCheckbox);

            // Restore checkbox + combo box
            m_restoreCheckbox.setButtonText("Restore database from backup");
            m_restoreCheckbox.setToggleState(false, juce::dontSendNotification);
            m_restoreCheckbox.onClick = [this]()
            {
                updateControlStates();
            };
            addAndMakeVisible(m_restoreCheckbox);

            m_restoreComboBox.setEnabled(false);
            if (m_backups.empty())
            {
                m_restoreComboBox.addItem("(No backups available)", 1);
                m_restoreComboBox.setSelectedId(1, juce::dontSendNotification);
                m_restoreCheckbox.setEnabled(false);
            }
            else
            {
                int itemId = 1;
                for (const auto &backup : m_backups)
                {
                    m_restoreComboBox.addItem(juce::String::fromUTF8(backup.displayName.c_str()), itemId++);
                }
                m_restoreComboBox.setSelectedId(1, juce::dontSendNotification);
            }
            addAndMakeVisible(m_restoreComboBox);

            // Note label
            m_noteLabel.setText("Restore replaces the active database; maintenance options above are ignored when restoring.", juce::dontSendNotification);
            m_noteLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(11.5f)});
            m_noteLabel.setJustificationType(juce::Justification::centredLeft);
            m_noteLabel.setColour(juce::Label::textColourId, muted);
            addAndMakeVisible(m_noteLabel);

            // Buttons
            m_okButton.addListener(this);
            addAndMakeVisible(m_okButton);

            m_cancelButton.addListener(this);
            addAndMakeVisible(m_cancelButton);

            updateControlStates();
            setSize(kDefaultWidth, kDefaultHeight);
        }

        DatabaseMaintenanceDialog::~DatabaseMaintenanceDialog()
        {
            m_backupCheckbox.setLookAndFeel(nullptr);
            m_performanceCheckbox.setLookAndFeel(nullptr);
            m_restoreCheckbox.setLookAndFeel(nullptr);
            setLookAndFeel(nullptr);
        }

        void DatabaseMaintenanceDialog::parentHierarchyChanged()
        {
            m_backupCheckbox.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_performanceCheckbox.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_restoreCheckbox.setLookAndFeel(CheckboxLookAndFeel::getInstance());
        }

        juce::Colour DatabaseMaintenanceDialog::resolveThemeColour(int customColourId, int fallbackColourId) const
        {
            const auto &lf = getLookAndFeel();
            if (lf.isColourSpecified(customColourId))
            {
                return lf.findColour(customColourId);
            }
            return lf.findColour(fallbackColourId);
        }

        void DatabaseMaintenanceDialog::paint(juce::Graphics &g)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);
            const auto cardFill = altBg.interpolatedWith(bg, 0.25f);

            g.fillAll(bg);

            // Summary strip card (2 columns: Database Size | Available Backups)
            if (!m_summaryBounds.isEmpty())
            {
                const auto cardBounds = m_summaryBounds.toFloat();
                g.setColour(cardFill);
                g.fillRoundedRectangle(cardBounds, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(cardBounds.reduced(0.5f), 6.0f, 1.0f);

                const int halfWidth = m_summaryBounds.getWidth() / 2;
                const auto drawStat = [&](int index, const juce::String &label, const juce::String &value, const juce::String &sub, bool emphasize)
                {
                    auto cell = juce::Rectangle<int>{m_summaryBounds.getX() + index * halfWidth,
                        m_summaryBounds.getY(),
                        index == 1 ? m_summaryBounds.getWidth() - halfWidth : halfWidth,
                        m_summaryBounds.getHeight()}
                                    .reduced(12, 8);

                    if (index > 0)
                    {
                        g.setColour(fg.withAlpha(0.08f));
                        g.drawVerticalLine(m_summaryBounds.getX() + index * halfWidth,
                            static_cast<float>(m_summaryBounds.getY() + 10),
                            static_cast<float>(m_summaryBounds.getBottom() - 10));
                    }

                    g.setColour(muted);
                    g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)}.boldened());
                    g.drawText(label, cell.removeFromTop(15), juce::Justification::centredLeft, false);

                    g.setColour(emphasize ? accent : fg);
                    g.setFont(juce::Font{juce::FontOptions{}.withHeight(17.0f)}.boldened());
                    g.drawText(value, cell.removeFromTop(22), juce::Justification::centredLeft, true);

                    if (sub.isNotEmpty())
                    {
                        g.setColour(muted);
                        g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)});
                        g.drawText(sub, cell, juce::Justification::centredLeft, true);
                    }
                };

                const auto emDash = juce::String::fromUTF8("\xe2\x80\x94");
                const juce::String sizeValue = m_hasDatabaseSize ? formatBytes(m_databaseSizeBytes) : emDash;
                const juce::String backupValue = m_backups.size() == 1
                    ? "1 backup"
                    : juce::String{std::format("{} backups", m_backups.size())};
                const juce::String newestSub = m_backups.empty()
                    ? "No backup files found"
                    : juce::String{"Latest: "} + juce::String::fromUTF8(m_backups.front().displayName.c_str());

                drawStat(0, "DATABASE SIZE", sizeValue, "Active library database", false);
                drawStat(1, "AVAILABLE BACKUPS", backupValue, newestSub, !m_backups.empty());
            }

            // Section cards
            const auto drawSectionCard = [&](const juce::Rectangle<int> &bounds, const juce::String &heading, bool dimmed)
            {
                if (bounds.isEmpty())
                {
                    return;
                }
                const auto f = bounds.toFloat();
                g.setColour(dimmed ? cardFill.withAlpha(0.45f) : cardFill);
                g.fillRoundedRectangle(f, 6.0f);
                g.setColour(fg.withAlpha(dimmed ? 0.07f : 0.12f));
                g.drawRoundedRectangle(f.reduced(0.5f), 6.0f, 1.0f);

                g.setColour(muted);
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)}.boldened());
                g.drawText(heading, bounds.getX() + 14, bounds.getY() + 10, bounds.getWidth() - 28, 16, juce::Justification::centredLeft, false);
            };

            const bool restoreSelected = m_restoreCheckbox.getToggleState();
            drawSectionCard(m_maintenanceCardBounds, "MAINTENANCE", restoreSelected);
            drawSectionCard(m_restoreCardBounds, "RESTORE", m_backups.empty());
        }

        void DatabaseMaintenanceDialog::resized()
        {
            auto area = getLocalBounds().reduced(kMargin);

            // Header
            m_titleLabel.setBounds(area.removeFromTop(26));
            m_subtitleLabel.setBounds(area.removeFromTop(18));
            area.removeFromTop(12);

            // Summary strip
            m_summaryBounds = area.removeFromTop(kSummaryHeight);
            area.removeFromTop(12);

            // Maintenance card
            m_maintenanceCardBounds = area.removeFromTop(92);
            auto maintInner = m_maintenanceCardBounds.reduced(14, 10);
            maintInner.removeFromTop(20); // section heading
            m_backupCheckbox.setBounds(maintInner.removeFromTop(24));
            maintInner.removeFromTop(6);
            m_performanceCheckbox.setBounds(maintInner.removeFromTop(24));

            area.removeFromTop(10);

            // Restore card
            m_restoreCardBounds = area.removeFromTop(94);
            auto restoreInner = m_restoreCardBounds.reduced(14, 10);
            restoreInner.removeFromTop(20); // section heading
            m_restoreCheckbox.setBounds(restoreInner.removeFromTop(24));
            restoreInner.removeFromTop(6);
            restoreInner.removeFromLeft(24);
            m_restoreComboBox.setBounds(restoreInner.removeFromTop(26));

            // Footer buttons
            auto buttonArea = area.removeFromBottom(kButtonHeight);
            area.removeFromBottom(6);
            m_noteLabel.setBounds(area.removeFromBottom(18));

            m_cancelButton.setBounds(buttonArea.removeFromRight(96));
            buttonArea.removeFromRight(10);
            m_okButton.setBounds(buttonArea.removeFromRight(140));
        }

        void DatabaseMaintenanceDialog::buttonClicked(juce::Button *button)
        {
            if (button == &m_okButton)
            {
                closeDialog(true);
            }
            else if (button == &m_cancelButton)
            {
                closeDialog(false);
            }
        }

        void DatabaseMaintenanceDialog::updateControlStates()
        {
            const bool restoreSelected = m_restoreCheckbox.getToggleState();

            m_restoreComboBox.setEnabled(restoreSelected && !m_backups.empty());
            m_backupCheckbox.setEnabled(!restoreSelected);
            m_performanceCheckbox.setEnabled(!restoreSelected);

            const bool anyMaintenance = m_backupCheckbox.getToggleState() || m_performanceCheckbox.getToggleState();
            m_okButton.setButtonText(restoreSelected ? "Restore Backup" : "Run Maintenance");
            m_okButton.setEnabled(restoreSelected ? !m_backups.empty() : anyMaintenance);

            repaint();
        }

        void DatabaseMaintenanceDialog::closeDialog(bool accepted)
        {
            Options options;

            if (accepted)
            {
                options.restoreFromBackup = m_restoreCheckbox.getToggleState();

                if (options.restoreFromBackup && !m_backups.empty())
                {
                    int selectedIdx = m_restoreComboBox.getSelectedId() - 1;
                    if (selectedIdx >= 0 && selectedIdx < static_cast<int>(m_backups.size()))
                    {
                        options.backupToRestore = m_backups[static_cast<size_t>(selectedIdx)].path;
                    }
                    assert(options.backupBeforeMaintenance == false);
                    options.runPerformanceOperations = false;
                }
                else
                {
                    options.backupBeforeMaintenance = m_backupCheckbox.getToggleState();
                    options.runPerformanceOperations = m_performanceCheckbox.getToggleState();
                }
            }

            if (m_onComplete)
            {
                m_onComplete(accepted, options);
            }

            if (auto *window = findParentComponentOfClass<juce::DialogWindow>())
            {
                window->exitModalState(accepted ? 1 : 0);
            }
        }

        void DatabaseMaintenanceDialog::show(juce::Component *parent, CompletionCallback onComplete)
        {
            std::vector<BackupEntry> backups;

            auto configRoot = getConfigRoot();
            auto dbDir = configRoot;

            spdlog::debug("Looking for backups in: {}", pathToString(dbDir));

            std::error_code ec;
            if (std::filesystem::exists(dbDir, ec) && !ec)
            {
                const std::regex backupRegex(R"((\d{2})-(\d{4}-\d{2}-\d{2})\.sqlite)");

                for (const auto &entry : std::filesystem::directory_iterator(dbDir, ec))
                {
                    if (entry.is_regular_file())
                    {
                        const std::string filename = pathToString(entry.path().filename());
                        if (std::regex_match(filename, backupRegex))
                        {
                            backups.emplace_back(BackupEntry{entry.path(), filename});
                        }
                    }
                }

                std::sort(backups.begin(),
                    backups.end(),
                    [](const BackupEntry &a, const BackupEntry &b)
                    {
                        return a.displayName > b.displayName;
                    });
            }

            spdlog::info("Found {} backup files", backups.size());

            auto *dialog = new DatabaseMaintenanceDialog(backups, std::move(onComplete));

            juce::DialogWindow::LaunchOptions options;
            options.dialogTitle = "Database Maintenance";
            options.content.setOwned(dialog);
            options.componentToCentreAround = parent;
            options.escapeKeyTriggersCloseButton = true;
            options.useNativeTitleBar = true;
            options.resizable = false;

            options.launchAsync();
        }

    } // namespace ui
} // namespace jucyaudio
