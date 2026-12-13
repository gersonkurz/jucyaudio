#pragma once
#include <UI/JucyLookAndFeel.h>

#include <Audio/Includes/ActiveExportSettings.h>
#include <Database/Includes/IMixManager.h>
#include <Database/Includes/MixInfo.h>
#include <cstdint>
#include <functional>
#include <juce_gui_basics/juce_gui_basics.h>
#include <vector>

namespace jucyaudio
{
    namespace ui
    {
        class BatchExportDialog : public juce::Component,
                                  public juce::Button::Listener
        {
        public:
            using OnBatchExportCallback = std::function<void(std::vector<database::IMixManager::ScheduledExport> mixesToExport)>;

            explicit BatchExportDialog(OnBatchExportCallback callback);
            ~BatchExportDialog() override;

            void paint(juce::Graphics &g) override;
            void resized() override;
            void buttonClicked(juce::Button *button) override;

        private:
            struct RowMetrics
            {
                juce::String mixName;
                juce::String formatBadge;
                juce::String trackCountText;
                juce::String durationText;
                juce::String sizeText;
                juce::String timeText;
                juce::String exportFolder;
                juce::String outputPath;
                uint64_t estimatedBytes{0};
                double estimatedSeconds{0.0};
                bool hasSizeEstimate{false};
                bool hasTimeEstimate{false};
                bool targetExists{false};
            };

            struct SummaryMetrics
            {
                size_t mixCount{0};
                int64_t totalTracks{0};
                Duration_t totalDuration{0};
                uint64_t totalEstimatedBytes{0};
                double totalEstimatedSeconds{0.0};
                bool hasAnySizeEstimate{false};
                bool hasAnyTimeEstimate{false};
                size_t overwriteCount{0};
            };

            void refreshList();
            void updateActionButtons();
            void handleRemoveSelected();
            void handleExportAll();
            void handleCancel();
            void closeDialog();

            juce::Colour resolveThemeColour(int customColourId, int fallbackColourId) const;

            OnBatchExportCallback m_callback;
            std::vector<database::IMixManager::ScheduledExport> m_scheduled;
            std::vector<RowMetrics> m_rowMetrics;
            SummaryMetrics m_summary;

            // Layout bounds cached in resized() for painting the summary bar and empty state
            juce::Rectangle<int> m_summaryBounds;
            juce::Rectangle<int> m_listFrameBounds;

            // UI
            juce::Label m_titleLabel;
            juce::Label m_subtitleLabel;
            juce::Label m_estimateNoteLabel;
            juce::ListBox m_listBox;

            class ListModel : public juce::ListBoxModel
            {
            public:
                explicit ListModel(BatchExportDialog &owner)
                    : m_owner{owner}
                {
                }

                int getNumRows() override;
                void paintListBoxItem(int rowNumber, juce::Graphics &g, int width, int height, bool rowIsSelected) override;
                void selectedRowsChanged(int lastRowSelected) override;
                void deleteKeyPressed(int lastRowSelected) override;
                juce::String getTooltipForRow(int row) override;

            private:
                BatchExportDialog &m_owner;
            };

            ListModel m_listModel{*this};

            juce::TextButton m_removeButton{"Remove"};
            juce::TextButton m_exportAllButton{"Export All"};
            juce::TextButton m_cancelButton{"Close"};

            JucyLookAndFeel m_lookAndFeel;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BatchExportDialog)
        };

    } // namespace ui
} // namespace jucyaudio
