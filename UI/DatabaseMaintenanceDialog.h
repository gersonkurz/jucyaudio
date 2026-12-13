#pragma once
#include <UI/JucyLookAndFeel.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <juce_gui_basics/juce_gui_basics.h>
#include <vector>

namespace jucyaudio
{
    namespace ui
    {
        /**
         * @brief Dialog for database maintenance options
         *
         * Allows users to:
         * - Backup database before maintenance
         * - Restore database from a backup
         * - Run performance operations (VACUUM, FTS rebuild, etc.)
         */
        class DatabaseMaintenanceDialog : public juce::Component,
                                          public juce::Button::Listener
        {
        public:
            struct BackupEntry
            {
                std::filesystem::path path;
                std::string displayName; // e.g., "01-2025-12-20.sqlite"
            };

            struct Options
            {
                bool backupBeforeMaintenance{false};
                bool restoreFromBackup{false};
                std::filesystem::path backupToRestore;
                bool runPerformanceOperations{true};
            };

            using CompletionCallback = std::function<void(bool accepted, const Options &options)>;

            DatabaseMaintenanceDialog(const std::vector<BackupEntry> &availableBackups, CompletionCallback onComplete);
            ~DatabaseMaintenanceDialog() override;

            void paint(juce::Graphics &g) override;
            void resized() override;
            void parentHierarchyChanged() override;
            void buttonClicked(juce::Button *button) override;

            static void show(juce::Component *parent, CompletionCallback onComplete);

        private:
            void closeDialog(bool accepted);
            void updateControlStates();
            juce::Colour resolveThemeColour(int customColourId, int fallbackColourId) const;

            std::vector<BackupEntry> m_backups;
            CompletionCallback m_onComplete;
            uint64_t m_databaseSizeBytes{0};
            bool m_hasDatabaseSize{false};

            // Cached card bounds for paint()
            juce::Rectangle<int> m_summaryBounds;
            juce::Rectangle<int> m_maintenanceCardBounds;
            juce::Rectangle<int> m_restoreCardBounds;

            // UI Components
            juce::Label m_titleLabel;
            juce::Label m_subtitleLabel;

            juce::ToggleButton m_backupCheckbox;
            juce::ToggleButton m_performanceCheckbox;

            juce::ToggleButton m_restoreCheckbox;
            juce::ComboBox m_restoreComboBox;

            juce::Label m_noteLabel;

            juce::TextButton m_okButton{"Run Maintenance"};
            juce::TextButton m_cancelButton{"Cancel"};

            JucyLookAndFeel m_lookAndFeel;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DatabaseMaintenanceDialog)
        };

    } // namespace ui
} // namespace jucyaudio
