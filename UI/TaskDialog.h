#pragma once
#include <UI/JucyLookAndFeel.h>

#include <Database/Includes/ILongRunningTask.h> // Your updated, IRefCounted interface
#include <atomic>
#include <chrono>
#include <functional> // For std::function
#include <juce_graphics/juce_graphics.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace jucyaudio
{
    namespace ui
    {
        /// The newest progress report of a running task, on its way to the message thread.
        ///
        /// A task reports once per item, from its worker thread. Posting a message for every report queued as
        /// many messages as there are items - one per track for a file check over a whole library - and the
        /// message thread worked through reports that were out of date before it got to them (#140). Here a
        /// report replaces the one before it, and a message is posted only when none is on its way; that message
        /// takes whatever is newest when it runs. The last report is never lost, which matters when a task
        /// hangs on an item: its name is the one that stays on screen.
        class LatestProgress final
        {
        public:
            /// @brief Any thread. Keeps the report.
            /// @return Whether the caller has to post a message that calls take(); false when one is on its way.
            bool store(int progressPercent, const std::string &statusMessage)
            {
                const std::lock_guard lock{m_mutex};
                m_progressPercent = progressPercent;
                m_statusMessage = statusMessage;
                return !std::exchange(m_messagePosted, true);
            }

            /// @brief The message thread, from the posted message. The newest report; the next store() posts again.
            std::pair<int, std::string> take()
            {
                const std::lock_guard lock{m_mutex};
                m_messagePosted = false;
                return {m_progressPercent, m_statusMessage};
            }

        private:
            std::mutex m_mutex;
            int m_progressPercent{0};
            std::string m_statusMessage;
            bool m_messagePosted{false};
        };

        class TaskDialog : public juce::Component, public juce::Button::Listener, public juce::Timer
        {
        public:
            // Auto-close behavior options for clearer API
            enum class AutoCloseMode
            {
                NoAutoClose, // Dialog stays open, user must click Close
                Immediate,   // Close immediately on success (0ms delay)
                WithDelay    // Close after specified delay
            };

            // New constructor with clearer auto-close semantics
            TaskDialog(database::ILongRunningTask *task,
                std::function<void(bool success)> onCompletion = nullptr,
                AutoCloseMode closeMode = AutoCloseMode::NoAutoClose,
                int delayMs = 500); // Default delay when using WithDelay


            ~TaskDialog() override;

            void paint(juce::Graphics &g) override;
            void resized() override;

            void buttonClicked(juce::Button *button) override;
            void timerCallback() override;

            /**
             * @brief Enhanced static launcher with clearer API.
             *
             * Ownership: this does NOT take over the caller's reference. ILongRunningTask starts at a
             * refcount of 1, and TaskDialog takes a second one of its own, dropped when the dialog is
             * destroyed. The caller must therefore release its initial reference once it has launched:
             *
             * @code
             *     auto *task = new SomeTask{...};
             *     TaskDialog::launch("Title", task, ...);
             *     task->release(REFCOUNT_DEBUG_ARGS);
             * @endcode
             *
             * Without that release the task is never destroyed.
             *
             * If the completion callback needs task-specific results, capture the task pointer without
             * retaining it: TaskDialog keeps the task alive until the callback returns.
             *
             * @param windowTitle Dialog title; falls back to the task's own name when empty.
             * @param taskToRun The task. Must not be null. See the ownership note above.
             * @param closeMode Whether and how quickly the dialog closes once the task succeeds.
             * @param delayMs Auto-close delay, used by AutoCloseMode::WithDelay.
             * @param parentToCenterOn Component to centre on; may be null.
             * @param onCompletion Runs on the message thread when TaskDialog processes task completion.
             *        It is NOT called if the dialog is destroyed first - closing the window with its
             *        title-bar button cancels the task and discards the callback, so a caller that is
             *        waiting on the answer to decide what to do next will simply never hear back.
             */
            static void launch(const juce::String &windowTitle,
                database::ILongRunningTask *taskToRun,
                AutoCloseMode closeMode = AutoCloseMode::NoAutoClose,
                int delayMs = 500,
                juce::Component *parentToCenterOn = nullptr,
                std::function<void(bool success)> onCompletion = nullptr);

            /**
             * @brief Destroys every task dialog that is open, with its window. Message thread only.
             *
             * For shutdown, before the main window goes. A task dialog is a desktop window of its own:
             * nothing destroys it when the main window is destroyed, and its worker thread goes on running
             * the task. Tasks borrow from the components that launched them - the waveform task reads the
             * mix editor's AudioFormatManager - so the worker has to be finished before those are destroyed
             * (#196). Destroying the dialog does that: its destructor cancels the task and joins the worker.
             *
             * No completion callback runs for a dialog closed here, as for one closed by its title bar.
             */
            static void closeAll();

            /// Self test only: the next dialog's worker thread fails to start, as std::thread does when the
            /// system has no thread to give. Cleared by the dialog that takes it.
            static inline std::atomic<bool> failNextWorkerStartForTesting{false};

        private:
            void startTask();
            void handleTaskCompleted(bool success, const std::string &resultMessage);
            void handleProgressUpdate(int progressPercent, const std::string &statusMessage);
            void closeDialog(int modalReturnValue);

            database::ILongRunningTask *m_task; // Retained pointer
            std::function<void(bool success)> m_onCompletion;
            std::optional<int> m_autoCloseOnSuccessDelayMs;
            bool m_waitingForAutoClose = false;
            JucyLookAndFeel m_lookAndFeel; // Custom LookAndFeel instance
            int m_lastProgressInPercent;
            std::string m_lastStatusMessage;

            // UI Elements
            juce::Label m_titleLabel;
            juce::Label m_statusLabel;
            double m_progressValue;
            double m_sweepPhase{0.0};
            juce::TextButton m_actionButton;

            // Cached layout bounds for card/bar painting
            juce::Rectangle<int> m_summaryBounds;
            juce::Rectangle<int> m_progressCardBounds;
            juce::Rectangle<int> m_barBounds;

            std::chrono::steady_clock::time_point m_startTime;
            double m_frozenElapsedSeconds{0.0};
            juce::String m_speedPrimaryText;
            juce::String m_speedSecondaryText;

            // Task execution state
            std::atomic<bool> m_shouldCancel{false};
            std::atomic<bool> m_taskIsRunning{false};
            std::atomic<bool> m_taskHasCompleted{false};
            std::atomic<bool> m_finalTaskSuccessState{false};
            bool m_isProgressBarDeterminate{false};

            // Threading
            std::thread m_taskThread;

            /// Puts the dialog on the list closeAll() reads, and takes it off again. A member and not two
            /// lines in the constructor and destructor, because a constructor that throws - std::thread
            /// can - never runs the destructor, and the list would keep a pointer to a dialog that is gone.
            class Registration final
            {
            public:
                explicit Registration(TaskDialog &dialog);
                ~Registration();
                Registration(const Registration &) = delete;
                Registration &operator=(const Registration &) = delete;

            private:
                TaskDialog &m_dialog;
            };
            Registration m_registration{*this};

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(TaskDialog)
        };

    } // namespace ui
} // namespace jucyaudio
