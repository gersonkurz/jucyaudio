#pragma once
#include <UI/JucyLookAndFeel.h>

#include <Audio/Includes/IMixExporter.h>
#include <Database/Includes/IMixManager.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <juce_graphics/juce_graphics.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <thread>
#include <vector>

namespace jucyaudio
{
    namespace ui
    {
        class BatchExportProgressDialog : public juce::Component,
                                          public juce::Button::Listener,
                                          private juce::Timer
        {
        public:
            /// @p onMixExported is called on the worker thread each time a mix is recorded as exported. Unlike
            /// @p onCompletion it does not go through this dialog, which closing its window destroys (#223).
            BatchExportProgressDialog(std::vector<database::IMixManager::ScheduledExport> mixes,
                const audio::IMixExporter &exporter,
                std::function<void(bool success)> onCompletion = nullptr,
                std::function<void()> onMixExported = nullptr);
            ~BatchExportProgressDialog() override;

            void paint(juce::Graphics &g) override;
            void resized() override;
            void buttonClicked(juce::Button *button) override;

            static void launch(std::vector<database::IMixManager::ScheduledExport> mixes,
                const audio::IMixExporter &exporter,
                juce::Component *parentToCenterOn = nullptr,
                std::function<void(bool success)> onCompletion = nullptr,
                std::function<void()> onMixExported = nullptr);

        private:
            enum class ItemState
            {
                Queued,
                Finalizing,
                Exporting,
                Done,
                DoneWithWarning,
                Failed,
                Cancelled
            };

            struct QueueItem
            {
                juce::String mixName;
                juce::String formatBadge;
                juce::String durationText;
                juce::String detailText;
                ItemState state{ItemState::Queued};
                int percent{0};
                double elapsedSeconds{0.0};
            };

            class QueueListModel final : public juce::ListBoxModel
            {
            public:
                explicit QueueListModel(BatchExportProgressDialog &owner)
                    : m_owner{owner}
                {
                }

                int getNumRows() override;
                void paintListBoxItem(int rowNumber, juce::Graphics &g, int width, int height, bool rowIsSelected) override;

            private:
                BatchExportProgressDialog &m_owner;
            };

            void timerCallback() override;
            void startTask();
            void handleProgressUpdate(size_t mixIndex,
                ItemState itemState,
                int overallPercent,
                std::string overallMessage,
                int currentPercent,
                std::string currentMessage);
            void handleMixFinished(size_t mixIndex, ItemState finalState, double elapsedSeconds, std::string detail);
            void handleTaskCompleted(bool success, std::string resultMessage);
            void closeDialog(int modalReturnValue);

            juce::Colour resolveThemeColour(int customColourId, int fallbackColourId) const;

            std::vector<database::IMixManager::ScheduledExport> m_mixes;
            std::vector<QueueItem> m_queueItems;
            const audio::IMixExporter &m_exporter;
            std::function<void(bool success)> m_onCompletion;
            std::function<void()> m_onMixExported;

            JucyLookAndFeel m_lookAndFeel;

            // Cached layout bounds for card/bar painting
            juce::Rectangle<int> m_summaryBounds;
            juce::Rectangle<int> m_progressCardBounds;
            juce::Rectangle<int> m_overallBarBounds;
            juce::Rectangle<int> m_currentBarBounds;
            juce::Rectangle<int> m_queueFrameBounds;

            juce::Label m_titleLabel;
            juce::Label m_subtitleLabel;
            juce::Label m_overallStatusLabel;
            juce::Label m_currentStatusLabel;
            juce::Label m_resultLabel;
            juce::ListBox m_queueListBox;
            QueueListModel m_queueListModel{*this};
            juce::TextButton m_actionButton;

            double m_overallProgressValue{0.0};
            double m_currentProgressValue{0.0};
            size_t m_activeMixIndex{0};
            int m_completedCount{0};
            int m_failedCount{0};
            std::chrono::steady_clock::time_point m_startTime;
            double m_frozenElapsedSeconds{0.0};

            std::atomic<bool> m_shouldCancel{false};
            std::atomic<bool> m_taskIsRunning{false};
            std::atomic<bool> m_taskHasCompleted{false};
            std::atomic<bool> m_finalTaskSuccessState{false};
            std::thread m_taskThread;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BatchExportProgressDialog)
        };
    } // namespace ui
} // namespace jucyaudio
