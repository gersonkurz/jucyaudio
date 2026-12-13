#include "TaskDialog.h" // Assuming TaskDialog.h is in the same folder or path is set
#include "ILongRunningTask.h"
#include <UI/DialogStyle.h>
#include <UI/MainComponent.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <spdlog/spdlog.h> // For logging, if using spdlog
#include <vector>

using namespace jucyaudio::database; // For easier access to database types

namespace jucyaudio
{
    namespace ui
    {

        namespace
        { // Anonymous namespace for constants
            constexpr int TIMER_INTERVAL_MS = 80;
            constexpr int DEFAULT_DIALOG_WIDTH = 620;
            constexpr int DEFAULT_DIALOG_HEIGHT = 270;

            juce::String formatTaskClock(double seconds)
            {
                const auto total = std::max<int64_t>(0, static_cast<int64_t>(std::llround(seconds)));
                const auto hours = total / 3600;
                const auto minutes = (total % 3600) / 60;
                const auto secs = total % 60;
                if (hours > 0)
                {
                    return juce::String{std::format("{}:{:02}:{:02}", hours, minutes, secs)};
                }
                return juce::String{std::format("{:02}:{:02}", minutes, secs)};
            }
        } // namespace

        namespace
        {
            /// Every TaskDialog that exists, for closeAll(). Touched on the message thread only: dialogs are
            /// created, and destroyed, there.
            std::vector<TaskDialog *> &openTaskDialogs()
            {
                static std::vector<TaskDialog *> dialogs;
                return dialogs;
            }
        } // namespace

        TaskDialog::Registration::Registration(TaskDialog &dialog)
            : m_dialog{dialog}
        {
            openTaskDialogs().push_back(&m_dialog);
        }

        TaskDialog::Registration::~Registration()
        {
            std::erase(openTaskDialogs(), &m_dialog);
        }

        void TaskDialog::closeAll()
        {
            // A copy: every dialog destroyed here takes itself off the list.
            const auto dialogs = openTaskDialogs();
            for (auto *dialog : dialogs)
            {
                if (std::ranges::find(openTaskDialogs(), dialog) == openTaskDialogs().end())
                {
                    continue;
                }
                // launch() hands the dialog to a DialogWindow that owns it, so the window is what is
                // deleted. A dialog without one was not made by launch(), and is somebody else's to delete.
                if (auto *window = dialog->findParentComponentOfClass<juce::DialogWindow>())
                {
                    spdlog::info("TaskDialog::closeAll: closing the dialog of task '{}'", dialog->m_task ? dialog->m_task->m_taskName : "none");
                    delete window;
                }
                else
                {
                    spdlog::warn("TaskDialog::closeAll: a task dialog without a window is left alone");
                }
            }
        }

        // New constructor with AutoCloseMode for clearer API
        TaskDialog::TaskDialog(ILongRunningTask *task,
                               std::function<void(bool success)> onCompletion,
                               AutoCloseMode closeMode,
                               int delayMs)
            : m_task{task}, // Store raw pointer
              m_onCompletion{std::move(onCompletion)},
              // Convert AutoCloseMode to optional<int> for internal use
              m_autoCloseOnSuccessDelayMs{
                  closeMode == AutoCloseMode::NoAutoClose ? std::nullopt :
                  closeMode == AutoCloseMode::Immediate ? std::optional<int>(0) :
                  std::optional<int>(delayMs)
              },
              m_lastProgressInPercent{-1},
              m_lastStatusMessage{},
              // Use taskName from the task object for the title label
              m_titleLabel{"title", task ? juce::String(task->m_taskName) : "Processing Task"},
              m_statusLabel{"status", "Initializing..."},
              m_progressValue{0.0},
              m_actionButton{task && task->m_isCancellable ? "Cancel" : "Close"},
              m_startTime{std::chrono::steady_clock::now()}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            if (m_task)
            {
                m_task->retain(REFCOUNT_DEBUG_ARGS);
            }
            else
            {
                jassertfalse; // Task should not be null
                // Fallback if task is null, though this is an error condition
                m_titleLabel.setText("Error: No Task", juce::dontSendNotification);
                m_actionButton.setButtonText("Close");
            }

            // UI Element Setup (addAndMakeVisible, fonts, justifications)
            addAndMakeVisible(m_titleLabel);
            dialogStyle::applyHeaderFont(m_titleLabel, 20.0f);
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);

            addAndMakeVisible(m_statusLabel);
            m_statusLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_statusLabel.setJustificationType(juce::Justification::centredLeft);
            m_statusLabel.setMinimumHorizontalScale(0.5f);

            addAndMakeVisible(m_actionButton);
            m_actionButton.addListener(this);
            m_actionButton.setWantsKeyboardFocus(true);

            setSize(DEFAULT_DIALOG_WIDTH, DEFAULT_DIALOG_HEIGHT);

            if (m_task)
            {
                // std::thread throws when the system cannot give it a thread. Let out of this constructor, that
                // would skip the destructor and with it the release of the reference taken above, and skip the
                // release every caller does after launch() (#198). The dialog stays instead and reports a task
                // that failed, through the same path a worker's own failure takes.
                try
                {
                    if (failNextWorkerStartForTesting.exchange(false))
                    {
                        throw std::system_error{std::make_error_code(std::errc::resource_unavailable_try_again)};
                    }
                    startTask();
                }
                catch (const std::system_error &e)
                {
                    spdlog::error("TaskDialog: no worker thread for task '{}': {}", m_task->m_taskName, e.what());
                    m_taskIsRunning = false;
                    juce::MessageManager::callAsync(
                        [safeThis = juce::Component::SafePointer<TaskDialog>{this}, message = std::format("The task could not be started: {}", e.what())]
                        {
                            if (safeThis)
                            {
                                safeThis->handleTaskCompleted(false, message);
                            }
                        });
                }
            }
            else
            {
                m_statusLabel.setText("Critical Error: Task object is null.", juce::dontSendNotification);
                m_actionButton.setEnabled(true); // Ensure "Close" button is clickable
            }
            startTimer(TIMER_INTERVAL_MS); // Timer is mainly for UI responsiveness checks or indeterminate animation
        }

        TaskDialog::~TaskDialog()
        {
            setLookAndFeel(nullptr);
            spdlog::info("TaskDialog destructor called for task: {}", m_task ? m_task->m_taskName : "UNKNOWN_OR_NULL");
            stopTimer(); // Stop any JUCE timers associated with this component

            // Signal cancellation to the running task if it's still considered running
            // from the UI's perspective OR if the thread is joinable (meaning it might still be finishing up).
            if (m_taskIsRunning.load() || m_taskThread.joinable())
            {
                m_shouldCancel = true;
                spdlog::info("TaskDialog: Signalled cancel to thread for task: {}", m_task ? m_task->m_taskName : "UNKNOWN_OR_NULL");
            }

            if (m_taskThread.joinable())
            {
                spdlog::info("TaskDialog: Attempting to join task thread for: {}", m_task ? m_task->m_taskName : "UNKNOWN_OR_NULL");
                try
                {
                    m_taskThread.join(); // Wait for the thread to complete
                    spdlog::info("TaskDialog: Task thread joined successfully for: {}", m_task ? m_task->m_taskName : "UNKNOWN_OR_NULL");
                }
                catch (const std::system_error &e)
                {
                    spdlog::error("TaskDialog: Exception while joining task thread: {}", e.what());
                    // Potentially detach if join fails and app needs to close, but this can be risky.
                    // If join throws, it often means the thread wasn't joinable (e.g., already finished and joined, or detached).
                }
            }
            else
            {
                spdlog::info("TaskDialog: Task thread was not joinable for: {}", m_task ? m_task->m_taskName : "UNKNOWN_OR_NULL");
            }

            if (m_task)
            {
                spdlog::info("TaskDialog: Releasing task: {}", m_task->m_taskName);
                m_task->release(REFCOUNT_DEBUG_ARGS);
                m_task = nullptr;
            }
            spdlog::info("TaskDialog destructor finished.");
        }

        void TaskDialog::paint(juce::Graphics &g)
        {
            g.fillAll(dialogStyle::backgroundColour(*this));

            const double elapsedSec = m_taskHasCompleted.load()
                ? m_frozenElapsedSeconds
                : std::chrono::duration<double>(std::chrono::steady_clock::now() - m_startTime).count();

            if (!m_summaryBounds.isEmpty())
            {
                dialogStyle::drawCard(g, *this, m_summaryBounds);

                juce::String progressVal;
                juce::String progressSub;
                if (m_taskHasCompleted.load())
                {
                    progressVal = m_finalTaskSuccessState.load() ? "100%" : "Stopped";
                    progressSub = m_finalTaskSuccessState.load() ? "Completed" : "Finished with errors";
                }
                else if (m_isProgressBarDeterminate)
                {
                    const int pct = static_cast<int>(std::llround(juce::jlimit(0.0, 1.0, m_progressValue) * 100.0));
                    progressVal = juce::String{std::format("{}%", pct)};
                    progressSub = "In progress";
                }
                else
                {
                    progressVal = "Working...";
                    progressSub = "In progress";
                }

                juce::String thirdLabel = "REMAINING";
                juce::String thirdVal = juce::String::fromUTF8("\xe2\x80\x94");
                juce::String thirdSub;
                if (m_speedPrimaryText.isNotEmpty() && !m_isProgressBarDeterminate)
                {
                    thirdLabel = "SPEED";
                    thirdVal = m_speedPrimaryText;
                    thirdSub = m_speedSecondaryText;
                }
                else if (m_taskHasCompleted.load())
                {
                    if (m_speedPrimaryText.isNotEmpty())
                    {
                        thirdLabel = "AVG SPEED";
                        thirdVal = m_speedPrimaryText;
                        thirdSub = m_speedSecondaryText;
                    }
                    else
                    {
                        thirdVal = "Done";
                    }
                }
                else if (m_isProgressBarDeterminate && m_progressValue >= 0.02 && elapsedSec >= 2.0)
                {
                    const double remaining = elapsedSec * (1.0 - m_progressValue) / m_progressValue;
                    thirdVal = "~" + formatTaskClock(remaining);
                    thirdSub = "live estimate";
                }

                dialogStyle::drawStatColumn(g, *this, m_summaryBounds, 0, 3, "PROGRESS", progressVal, progressSub, true);
                dialogStyle::drawStatColumn(g, *this, m_summaryBounds, 1, 3, "ELAPSED", formatTaskClock(elapsedSec), "wall clock", false);
                dialogStyle::drawStatColumn(g, *this, m_summaryBounds, 2, 3, thirdLabel, thirdVal, thirdSub, false);
            }

            if (!m_progressCardBounds.isEmpty())
            {
                dialogStyle::drawCard(g, *this, m_progressCardBounds);
                const bool indeterminate = m_taskIsRunning.load() && !m_taskHasCompleted.load() && !m_isProgressBarDeterminate;
                dialogStyle::drawRoundedProgressBar(g, *this, m_barBounds, m_progressValue, indeterminate, m_sweepPhase);
            }
        }

        void TaskDialog::resized()
        {
            auto area = getLocalBounds().reduced(16);

            m_titleLabel.setBounds(area.removeFromTop(28));
            area.removeFromTop(10);

            m_summaryBounds = area.removeFromTop(62);
            area.removeFromTop(12);

            auto footer = area.removeFromBottom(32);
            area.removeFromBottom(12);
            m_actionButton.setBounds(footer.removeFromRight(104));

            m_progressCardBounds = area;
            auto inner = m_progressCardBounds.reduced(14, 12);
            m_barBounds = inner.removeFromBottom(12);
            inner.removeFromBottom(10);
            m_statusLabel.setBounds(inner);
        }

        void TaskDialog::startTask()
        {
            // ... (initial setup) ...
            m_taskIsRunning = true; // Set this before starting thread

            // Create SafePointer BEFORE starting thread - this must be done on the message thread
            juce::Component::SafePointer<TaskDialog> safeThis = this;

            m_taskThread = std::thread(
                [safeThis, taskPtr = m_task, shouldCancelPtr = &m_shouldCancel]
                {
                    bool cb_called_by_task = false;

                    // Shared with the posted messages, which can outlive this thread and the dialog.
                    const auto latestProgress = std::make_shared<LatestProgress>();
                    ProgressCallback progressCbWrapper = [safeThis, latestProgress, currentTaskName = taskPtr->m_taskName](
                                                             int progressPercent, const std::string &statusMsg)
                    {
                        if (!latestProgress->store(progressPercent, statusMsg))
                        {
                            return; // a message is on its way and will take this report
                        }
                        juce::MessageManager::callAsync(
                            [safeThis, latestProgress, taskName = currentTaskName]()
                            {
                                // Taken first, whatever happens next: the next report has to post again.
                                const auto [progressPercent, message] = latestProgress->take();
                                // Check if dialog still exists before accessing any members
                                if (!safeThis)
                                    return;
                                // Check if task is still relevant
                                if (safeThis->m_task && safeThis->m_task->m_taskName == taskName && !safeThis->m_taskHasCompleted)
                                {
                                    safeThis->handleProgressUpdate(progressPercent, message);
                                }
                            });
                    };

                    CompletionCallback completionCbWrapper = [&cb_called_by_task, safeThis, currentTaskName = taskPtr->m_taskName](bool success, const std::string &resultMsg)
                    {
                        cb_called_by_task = true;
                        std::string msgCopy(resultMsg);
                        juce::MessageManager::callAsync(
                            [safeThis, success, message = std::move(msgCopy), taskName = currentTaskName]()
                            {
                                // Check if dialog still exists before accessing any members
                                if (!safeThis)
                                    return;
                                // Check if task is still relevant
                                if (safeThis->m_task && safeThis->m_task->m_taskName == taskName)
                                {
                                    safeThis->handleTaskCompleted(success, message);
                                }
                            });
                    };

                    try
                    {
                        if (taskPtr)
                        { // Ensure taskPtr is still valid
                            taskPtr->run(progressCbWrapper, completionCbWrapper, *shouldCancelPtr);
                        }
                    }
                    catch (const std::exception &e)
                    {
                        spdlog::error("TaskDialog: Exception in task '{}': {}", taskPtr ? taskPtr->m_taskName : "UNKNOWN", e.what());
                        if (!cb_called_by_task && taskPtr)
                        {
                            std::string errorMsg = "Task failed with exception: " + std::string(e.what());
                            juce::MessageManager::callAsync(
                                [safeThis, message = std::move(errorMsg), taskName = taskPtr->m_taskName]()
                                {
                                    if (safeThis && safeThis->m_task && safeThis->m_task->m_taskName == taskName)
                                        safeThis->handleTaskCompleted(false, message);
                                });
                        }
                        cb_called_by_task = true;
                    }
                    catch (...)
                    {
                        spdlog::error("TaskDialog: Unknown exception in task '{}'", taskPtr ? taskPtr->m_taskName : "UNKNOWN");
                        if (!cb_called_by_task && taskPtr)
                        {
                            std::string errorMsg = "Task failed with unknown exception.";
                            juce::MessageManager::callAsync(
                                [safeThis, message = std::move(errorMsg), taskName = taskPtr->m_taskName]()
                                {
                                    if (safeThis && safeThis->m_task && safeThis->m_task->m_taskName == taskName)
                                        safeThis->handleTaskCompleted(false, message);
                                });
                        }
                        cb_called_by_task = true;
                    }

                    // Fallback if task's run() finished but didn't call completionCb.
                    if (!cb_called_by_task && taskPtr)
                    {
                        spdlog::warn("TaskDialog: Task '{}' finished run() without calling completion callback. Triggering fallback.", taskPtr->m_taskName);

                        // Capture the CURRENT state of m_shouldCancel by value for this async call.
                        bool was_cancelled_at_this_point = shouldCancelPtr->load();

                        juce::MessageManager::callAsync(
                            [safeThis, cancelled_flag = was_cancelled_at_this_point, task_name_capture = taskPtr->m_taskName]()
                            {
                                // Check if dialog still exists before accessing any members
                                if (!safeThis)
                                    return;
                                if (safeThis->m_task && safeThis->m_task->m_taskName == task_name_capture && !safeThis->m_taskHasCompleted.load())
                                {
                                    std::string finalMsg = cancelled_flag ? "Task cancelled by user (fallback)." : "Task finished unexpectedly (fallback).";
                                    safeThis->handleTaskCompleted(false, finalMsg);
                                }
                            });
                    }

                    // Signal that the thread's main work is done. The UI thread will handle m_taskIsRunning.
                    // No more direct manipulation of 'this' members from here.
                });
        }

        void TaskDialog::handleProgressUpdate(int progressPercent, const std::string &statusMessage)
        {
            if ((m_lastProgressInPercent == progressPercent) && (m_lastStatusMessage == statusMessage))
                return;

            spdlog::info("TaskDialog: handleProgressUpdate called with progress {} and message '{}'", progressPercent, statusMessage);

            m_lastProgressInPercent = progressPercent;
            m_lastStatusMessage = statusMessage;

            if (m_taskHasCompleted)
                return;

            m_statusLabel.setText(juce::String::fromUTF8(statusMessage.data()), juce::dontSendNotification);

            // Extract optional throughput rate formatted by TrackScanner: "(X songs/s, Y songs/min)"
            const auto openParen = statusMessage.find('(');
            const auto secTag = statusMessage.find(" songs/s");
            if (openParen != std::string::npos && secTag != std::string::npos && secTag > openParen)
            {
                m_speedPrimaryText = juce::String::fromUTF8(statusMessage.substr(openParen + 1, secTag - openParen - 1).c_str()) + " /s";
                const auto comma = statusMessage.find(", ", secTag);
                const auto minTag = statusMessage.find(" songs/min", secTag);
                if (comma != std::string::npos && minTag != std::string::npos && minTag > comma + 2)
                {
                    m_speedSecondaryText = juce::String::fromUTF8(statusMessage.substr(comma + 2, minTag - (comma + 2)).c_str()) + " /min";
                }
            }

            if (progressPercent < 0)
            {
                if (m_isProgressBarDeterminate)
                {
                    m_progressValue = 0.0; // Reset progress for indeterminate state
                    m_isProgressBarDeterminate = false;
                }
            }
            else
            {
                m_progressValue = static_cast<double>(progressPercent) / 100.0;
                m_isProgressBarDeterminate = true;
            }
            repaint();
        }

        void TaskDialog::handleTaskCompleted(bool success, const std::string &resultMessage)
        {
            spdlog::info("TaskDialog: handleTaskCompleted called with success {} and message '{}'", success, resultMessage);
            if (m_taskHasCompleted.exchange(true))
            {
                spdlog::warn("TaskDialog: handleTaskCompleted already processed, ignoring this call");
                return; // Already handled
            }
            stopTimer();
            m_frozenElapsedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_startTime).count();
            m_taskIsRunning = false; // Mark task as no longer running from UI perspective too
            m_finalTaskSuccessState = success;

            m_statusLabel.setText(juce::String::fromUTF8(resultMessage.data()), juce::dontSendNotification);
            if (success)
            {
                m_progressValue = 1.0;             // Set to 100% on success
                m_isProgressBarDeterminate = true; // It's now 100%
            }
            else
            {
                // Keep current progress or set to 0 if it was indeterminate
                if (!m_isProgressBarDeterminate)
                {
                    m_progressValue = 0.0;
                }
            }
            spdlog::info("TaskDialog: Task completed, enabling action button");
            m_actionButton.setButtonText("Close");
            m_actionButton.setEnabled(true);
            m_actionButton.setVisible(true);
            m_actionButton.grabKeyboardFocus();
            repaint();

            if (m_onCompletion)
            {
                auto onCompletion = std::move(m_onCompletion);
                m_onCompletion = nullptr;
                try
                {
                    onCompletion(success);
                }
                catch (const std::exception& e)
                {
                    spdlog::error("TaskDialog: onCompletion threw exception: {}", e.what());
                }
                catch (...)
                {
                    spdlog::error("TaskDialog: onCompletion threw unknown exception");
                }
            }

            if (success && m_autoCloseOnSuccessDelayMs.has_value())
            {
                m_waitingForAutoClose = true;
                if (*m_autoCloseOnSuccessDelayMs <= 0)
                {
                    closeDialog(1);
                }
                else
                {
                    // Use SafePointer
                    juce::Component::SafePointer<TaskDialog> self = this;
                    juce::Timer::callAfterDelay(*m_autoCloseOnSuccessDelayMs,
                        [self]
                        {
                            // Check if 'self' (the TaskDialog) still exists
                            if (self && self->m_waitingForAutoClose)
                            {
                                self->closeDialog(1);
                            }
                        });
                }
            }
        }

        void TaskDialog::timerCallback()
        {
            if (m_taskIsRunning.load() && !m_taskHasCompleted.load())
            {
                if (!m_isProgressBarDeterminate)
                {
                    m_sweepPhase += 0.06;
                    if (m_sweepPhase >= 2.0)
                    {
                        m_sweepPhase -= 2.0;
                    }
                    repaint(m_barBounds);
                }
                repaint(m_summaryBounds);
            }
        }

        void TaskDialog::buttonClicked(juce::Button *button)
        {
            if (button == &m_actionButton)
            {
                spdlog::info("TaskDialog: buttonClicked called");
                if (m_taskIsRunning.load() && !m_taskHasCompleted.load() && m_task && m_task->m_isCancellable)
                {
                    m_shouldCancel = true;
                    m_actionButton.setEnabled(false);
                    m_statusLabel.setText("Cancelling...", juce::dontSendNotification);
                }
                else
                {
                    m_waitingForAutoClose = false; // Prevent auto-close if user clicks "Close"
                    // Determine modal state based on whether task completed successfully
                    closeDialog(m_finalTaskSuccessState.load() ? 1 : 0);
                }
            }
        }

        void TaskDialog::closeDialog(int modalReturnValue)
        {
            spdlog::info("TaskDialog: closeDialog called with modalReturnValue {}", modalReturnValue);
            if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
            {
                spdlog::info("TaskDialog: calling exitModalState on DialogWindow");
                dw->exitModalState(modalReturnValue);
            }
            else
            {
                spdlog::info("TaskDialog: calling ...? nothing?");
                // If not in a DialogWindow (e.g., added directly to another component), just delete self
                // This assumes the dialog is always dynamically allocated and responsible for self-deletion
                // when used without DialogWindow::LaunchOptions.content.setOwned().
                // However, with launch using setOwned, DialogWindow handles deletion.
                // This else case is more for if you embed it directly.
                // For now, we assume it's in a DialogWindow.
            }
        }

        // New static launcher with AutoCloseMode
        void TaskDialog::launch(const juce::String &windowTitle,
                               ILongRunningTask *taskToRun,
                               AutoCloseMode closeMode,
                               int delayMs,
                               juce::Component *parentToCenterOn,
                               std::function<void(bool success)> onCompletion)
        {
            spdlog::info("TaskDialog::launch called with title '{}', taskToRun: {}, closeMode: {}, delayMs: {}, parent: {}",
                windowTitle.toStdString(),
                taskToRun ? taskToRun->m_taskName : "nullptr",
                static_cast<int>(closeMode),
                delayMs,
                parentToCenterOn ? juce::String(parentToCenterOn->getName()).toStdString() : "nullptr");

            if (!taskToRun)
            {
                spdlog::error("TaskDialog::launch: ERROR - taskToRun is nullptr.");
                juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon, "Task Error", "Cannot start task: no task provided.");
                return;
            }

            auto *dialogComp = new TaskDialog{taskToRun, std::move(onCompletion), closeMode, delayMs};

            juce::DialogWindow::LaunchOptions optionsToUse;

            // Apply defaults and critical settings
            optionsToUse.content.setOwned(dialogComp);
            optionsToUse.dialogTitle = windowTitle.isNotEmpty() ? windowTitle : juce::String(dialogComp->m_task->m_taskName);
            if (parentToCenterOn)
            {
                optionsToUse.componentToCentreAround = parentToCenterOn;
            }
            optionsToUse.resizable = false; // Default for task dialogs

            // Default escape key behavior based on our dialog's button
            bool allowEscapeBasedOnButton = (dialogComp->m_actionButton.getButtonText() == "Close");
            optionsToUse.escapeKeyTriggersCloseButton = allowEscapeBasedOnButton;

            // Launch the dialog asynchronously
            optionsToUse.launchAsync();
        }

    } // namespace ui
} // namespace jucyaudio
