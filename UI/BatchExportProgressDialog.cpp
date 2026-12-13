#include <UI/BatchExportProgressDialog.h>

#include <Database/TrackLibrary.h>
#include <UI/CustomColourIds.h>
#include <UI/ThemeManager.h>
#include <Utils/AssortedUtils.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        namespace
        {
            constexpr int kDialogWidth = 760;
            constexpr int kDialogHeight = 500;
            constexpr int kMargin = 16;
            constexpr int kSummaryHeight = 64;
            constexpr int kProgressCardHeight = 114;
            constexpr int kQueueRowHeight = 36;
            constexpr int kButtonHeight = 32;

            void setProgressValue(double &target, int percent)
            {
                target = juce::jlimit(0.0, 1.0, static_cast<double>(percent) / 100.0);
            }

            juce::String formatFormatBadge(const std::filesystem::path &path)
            {
                const auto ext = getLowercaseExtension(path);
                if (ext == ".mp3")
                {
                    return "MP3";
                }
                if (ext == ".wav")
                {
                    return "WAV";
                }
                if (ext == ".m3u")
                {
                    return "M3U";
                }
                if (ext.size() > 1 && ext[0] == '.')
                {
                    return juce::String::fromUTF8(ext.c_str() + 1).toUpperCase();
                }
                return "?";
            }

            juce::String formatMixDuration(Duration_t duration)
            {
                const auto totalSeconds = duration.count() / 1000;
                if (totalSeconds <= 0)
                {
                    return juce::String::fromUTF8("\xe2\x80\x94");
                }
                const auto hours = totalSeconds / 3600;
                const auto minutes = (totalSeconds % 3600) / 60;
                const auto seconds = totalSeconds % 60;
                if (hours > 0)
                {
                    return juce::String{std::format("{}:{:02}:{:02}", hours, minutes, seconds)};
                }
                return juce::String{std::format("{}:{:02}", minutes, seconds)};
            }

            juce::String formatClockSeconds(double seconds)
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

            juce::String formatCompactElapsed(double seconds)
            {
                const auto total = std::max<int64_t>(0, static_cast<int64_t>(std::llround(seconds)));
                if (total < 1)
                {
                    return "< 1s";
                }
                if (total < 60)
                {
                    return juce::String{std::format("{}s", total)};
                }
                const auto minutes = total / 60;
                const auto secs = total % 60;
                if (minutes < 60)
                {
                    return juce::String{std::format("{}m {:02}s", minutes, secs)};
                }
                const auto hours = minutes / 60;
                const auto remMins = minutes % 60;
                return juce::String{std::format("{}h {:02}m", hours, remMins)};
            }
        } // namespace

        BatchExportProgressDialog::BatchExportProgressDialog(std::vector<database::IMixManager::ScheduledExport> mixes,
            const audio::IMixExporter &exporter,
            std::function<void(bool success)> onCompletion,
            std::function<void()> onMixExported)
            : m_mixes{std::move(mixes)},
              m_exporter{exporter},
              m_onCompletion{std::move(onCompletion)},
              m_onMixExported{std::move(onMixExported)},
              m_titleLabel{"title", "Batch Export"},
              m_subtitleLabel{"subtitle", "Exporting queued items..."},
              m_overallStatusLabel{"overallStatus", "Preparing batch export..."},
              m_currentStatusLabel{"currentStatus", "Waiting to start..."},
              m_resultLabel{"result", ""},
              m_actionButton{"Cancel"},
              m_startTime{std::chrono::steady_clock::now()}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            m_queueItems.reserve(m_mixes.size());
            for (const auto &entry : m_mixes)
            {
                QueueItem item;
                item.mixName = juce::String::fromUTF8(entry.mixInfo.name.c_str());
                item.formatBadge = formatFormatBadge(entry.settings.outputPath);
                item.durationText = formatMixDuration(entry.mixInfo.totalDuration);
                m_queueItems.push_back(std::move(item));
            }

            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);

            addAndMakeVisible(m_titleLabel);
            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            m_titleLabel.setColour(juce::Label::textColourId, fg);

            addAndMakeVisible(m_subtitleLabel);
            m_subtitleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_subtitleLabel.setJustificationType(juce::Justification::centredLeft);
            m_subtitleLabel.setColour(juce::Label::textColourId, muted);

            addAndMakeVisible(m_overallStatusLabel);
            m_overallStatusLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.5f)}.boldened());
            m_overallStatusLabel.setJustificationType(juce::Justification::centredLeft);
            m_overallStatusLabel.setMinimumHorizontalScale(0.6f);

            addAndMakeVisible(m_currentStatusLabel);
            m_currentStatusLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(12.5f)});
            m_currentStatusLabel.setJustificationType(juce::Justification::centredLeft);
            m_currentStatusLabel.setColour(juce::Label::textColourId, muted);
            m_currentStatusLabel.setMinimumHorizontalScale(0.6f);

            addAndMakeVisible(m_resultLabel);
            m_resultLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)}.boldened());
            m_resultLabel.setJustificationType(juce::Justification::centredLeft);
            m_resultLabel.setMinimumHorizontalScale(0.5f);
            m_resultLabel.setVisible(false);

            m_queueListBox.setModel(&m_queueListModel);
            m_queueListBox.setRowHeight(kQueueRowHeight);
            m_queueListBox.setMultipleSelectionEnabled(false);
            m_queueListBox.setOutlineThickness(0);
            addAndMakeVisible(m_queueListBox);

            addAndMakeVisible(m_actionButton);
            m_actionButton.addListener(this);
            m_actionButton.setWantsKeyboardFocus(true);

            setSize(kDialogWidth, kDialogHeight);
            startTimer(500);
            startTask();
        }

        BatchExportProgressDialog::~BatchExportProgressDialog()
        {
            stopTimer();
            m_queueListBox.setModel(nullptr);
            setLookAndFeel(nullptr);

            if (m_taskIsRunning.load() || m_taskThread.joinable())
            {
                m_shouldCancel = true;
            }

            if (m_taskThread.joinable())
            {
                try
                {
                    m_taskThread.join();
                }
                catch (const std::system_error &e)
                {
                    spdlog::error("BatchExportProgressDialog: join failed: {}", e.what());
                }
            }
        }

        juce::Colour BatchExportProgressDialog::resolveThemeColour(int customColourId, int fallbackColourId) const
        {
            const auto &lf = getLookAndFeel();
            if (lf.isColourSpecified(customColourId))
            {
                return lf.findColour(customColourId);
            }
            return lf.findColour(fallbackColourId);
        }

        void BatchExportProgressDialog::timerCallback()
        {
            if (m_taskIsRunning.load())
            {
                repaint(m_summaryBounds);
            }
        }

        void BatchExportProgressDialog::paint(juce::Graphics &g)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);
            const auto cardFill = altBg.interpolatedWith(bg, 0.25f);

            g.fillAll(bg);

            const double elapsedSec = m_taskHasCompleted.load()
                ? m_frozenElapsedSeconds
                : std::chrono::duration<double>(std::chrono::steady_clock::now() - m_startTime).count();

            // 1. Summary strip card (4 columns: Overall | Completed | Elapsed | Remaining)
            if (!m_summaryBounds.isEmpty())
            {
                const auto cardBounds = m_summaryBounds.toFloat();
                g.setColour(cardFill);
                g.fillRoundedRectangle(cardBounds, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(cardBounds.reduced(0.5f), 6.0f, 1.0f);

                const int colWidth = m_summaryBounds.getWidth() / 4;
                const auto drawStat = [&](int index, const juce::String &label, const juce::String &value, const juce::String &sub, bool emphasize)
                {
                    auto cell = juce::Rectangle<int>{m_summaryBounds.getX() + index * colWidth,
                        m_summaryBounds.getY(),
                        index == 3 ? m_summaryBounds.getWidth() - 3 * colWidth : colWidth,
                        m_summaryBounds.getHeight()}
                                    .reduced(12, 8);

                    if (index > 0)
                    {
                        g.setColour(fg.withAlpha(0.08f));
                        g.drawVerticalLine(m_summaryBounds.getX() + index * colWidth,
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

                const int overallPct = static_cast<int>(std::llround(m_overallProgressValue * 100.0));
                const juce::String overallPctText = juce::String{std::format("{}%", overallPct)};
                const juce::String overallSub = m_taskHasCompleted.load()
                    ? (m_finalTaskSuccessState.load() ? "Finished" : "Stopped")
                    : juce::String{std::format("Item {} of {}", std::min(m_activeMixIndex + 1, m_mixes.size()), m_mixes.size())};

                const juce::String doneText = juce::String{std::format("{} / {}", m_completedCount, m_mixes.size())};
                const juce::String doneSub = m_failedCount > 0
                    ? juce::String{std::format("{} failed", m_failedCount)}
                    : "No errors";

                const juce::String elapsedText = formatClockSeconds(elapsedSec);

                juce::String etaText = juce::String::fromUTF8("\xe2\x80\x94");
                juce::String etaSub;
                if (m_taskHasCompleted.load())
                {
                    etaText = "Done";
                }
                else if (m_overallProgressValue >= 0.02 && elapsedSec >= 2.0)
                {
                    const double remainingSec = elapsedSec * (1.0 - m_overallProgressValue) / m_overallProgressValue;
                    etaText = "~" + formatClockSeconds(remainingSec);
                    etaSub = "live estimate";
                }
                else
                {
                    etaText = "Calculating...";
                }

                drawStat(0, "OVERALL", overallPctText, overallSub, true);
                drawStat(1, "COMPLETED", doneText, doneSub, false);
                drawStat(2, "ELAPSED", elapsedText, "wall clock", false);
                drawStat(3, "REMAINING", etaText, etaSub, false);
            }

            // 2. Progress card with two modern rounded progress bars
            if (!m_progressCardBounds.isEmpty())
            {
                const auto f = m_progressCardBounds.toFloat();
                g.setColour(cardFill);
                g.fillRoundedRectangle(f, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(f.reduced(0.5f), 6.0f, 1.0f);

                const auto drawBar = [&](const juce::Rectangle<int> &barBounds, double value, bool primary)
                {
                    if (barBounds.isEmpty())
                    {
                        return;
                    }
                    const auto bf = barBounds.toFloat();
                    const float radius = bf.getHeight() * 0.5f;
                    g.setColour(fg.withAlpha(0.12f));
                    g.fillRoundedRectangle(bf, radius);

                    const double clamped = juce::jlimit(0.0, 1.0, value);
                    if (clamped > 0.0)
                    {
                        const float fillW = std::max(bf.getHeight(), bf.getWidth() * static_cast<float>(clamped));
                        const auto fillRect = bf.withWidth(std::min(bf.getWidth(), fillW));
                        g.setColour(primary ? accent : accent.withAlpha(0.75f));
                        g.fillRoundedRectangle(fillRect, radius);
                    }
                };

                drawBar(m_overallBarBounds, m_overallProgressValue, true);
                drawBar(m_currentBarBounds, m_currentProgressValue, false);
            }

            // 3. Queue list frame
            if (!m_queueFrameBounds.isEmpty())
            {
                g.setColour(fg.withAlpha(0.14f));
                g.drawRoundedRectangle(m_queueFrameBounds.toFloat().reduced(0.5f), 4.0f, 1.0f);
            }
        }

        void BatchExportProgressDialog::resized()
        {
            auto area = getLocalBounds().reduced(kMargin);

            // Header
            m_titleLabel.setBounds(area.removeFromTop(26));
            m_subtitleLabel.setBounds(area.removeFromTop(18));
            area.removeFromTop(12);

            // Summary strip
            m_summaryBounds = area.removeFromTop(kSummaryHeight);
            area.removeFromTop(12);

            // Progress card
            m_progressCardBounds = area.removeFromTop(kProgressCardHeight);
            {
                auto inner = m_progressCardBounds.reduced(14, 12);
                m_overallStatusLabel.setBounds(inner.removeFromTop(20));
                inner.removeFromTop(6);
                m_overallBarBounds = inner.removeFromTop(12);
                inner.removeFromTop(14);
                m_currentStatusLabel.setBounds(inner.removeFromTop(18));
                inner.removeFromTop(6);
                m_currentBarBounds = inner.removeFromTop(10);
            }
            area.removeFromTop(12);

            // Footer
            auto footer = area.removeFromBottom(kButtonHeight);
            area.removeFromBottom(10);
            m_actionButton.setBounds(footer.removeFromRight(112));
            footer.removeFromRight(12);
            m_resultLabel.setBounds(footer);

            // Queue list fills remaining space
            m_queueFrameBounds = area;
            m_queueListBox.setBounds(m_queueFrameBounds.reduced(1));
        }

        void BatchExportProgressDialog::buttonClicked(juce::Button *button)
        {
            if (button != &m_actionButton)
            {
                return;
            }

            if (m_taskHasCompleted.load())
            {
                closeDialog(m_finalTaskSuccessState.load() ? 1 : 0);
                return;
            }

            if (m_taskIsRunning.load())
            {
                m_shouldCancel = true;
                m_actionButton.setEnabled(false);
                m_actionButton.setButtonText("Cancelling...");
                m_subtitleLabel.setText("Stopping after current block...", juce::dontSendNotification);
            }
        }

        void BatchExportProgressDialog::startTask()
        {
            m_taskIsRunning = true;
            m_startTime = std::chrono::steady_clock::now();
            juce::Component::SafePointer<BatchExportProgressDialog> safeThis = this;

            m_taskThread = std::thread(
                [safeThis, mixes = m_mixes, &exporter = m_exporter, shouldCancel = &m_shouldCancel, onMixExported = m_onMixExported]()
                {
                    int successCount = 0;
                    int failCount = 0;
                    // Counted apart from failCount: these mixes exported fine, they just are not recorded.
                    int recoveryWarningCount = 0;

                    auto postProgress = [safeThis](size_t mixIndex,
                                            ItemState itemState,
                                            int overallPercent,
                                            std::string overallMessage,
                                            int currentPercent,
                                            std::string currentMessage)
                    {
                        juce::MessageManager::callAsync(
                            [safeThis,
                                mixIndex,
                                itemState,
                                overallPercent,
                                overallMessage = std::move(overallMessage),
                                currentPercent,
                                currentMessage = std::move(currentMessage)]() mutable
                            {
                                if (safeThis)
                                {
                                    safeThis->handleProgressUpdate(mixIndex,
                                        itemState,
                                        overallPercent,
                                        std::move(overallMessage),
                                        currentPercent,
                                        std::move(currentMessage));
                                }
                            });
                    };

                    auto postMixFinished = [safeThis](size_t mixIndex, ItemState finalState, double elapsedSeconds, std::string detail)
                    {
                        juce::MessageManager::callAsync(
                            [safeThis, mixIndex, finalState, elapsedSeconds, detail = std::move(detail)]() mutable
                            {
                                if (safeThis)
                                {
                                    safeThis->handleMixFinished(mixIndex, finalState, elapsedSeconds, std::move(detail));
                                }
                            });
                    };

                    auto postCompletion = [safeThis](bool success, std::string message)
                    {
                        juce::MessageManager::callAsync(
                            [safeThis, success, message = std::move(message)]() mutable
                            {
                                if (safeThis)
                                {
                                    safeThis->handleTaskCompleted(success, std::move(message));
                                }
                            });
                    };

                    const auto totalMixes = mixes.size();
                    if (totalMixes == 0)
                    {
                        postCompletion(false, "No mixes selected for export.");
                        return;
                    }

                    const auto mixWeight = [](const database::MixInfo &mixInfo) -> int64_t
                    {
                        return mixInfo.numberOfTracks > 0 ? mixInfo.numberOfTracks : int64_t{1};
                    };

                    const auto totalWeight = std::accumulate(mixes.begin(),
                        mixes.end(),
                        int64_t{0},
                        [&mixWeight](int64_t sum, const database::IMixManager::ScheduledExport &scheduled)
                        {
                            return sum + mixWeight(scheduled.mixInfo);
                        });

                    int64_t completedWeight = 0;

                    for (size_t i = 0; i < totalMixes; ++i)
                    {
                        if (shouldCancel->load())
                        {
                            postCompletion(false, std::format("Cancelled after {}/{} mixes.", successCount, totalMixes));
                            return;
                        }

                        const auto mixStartTime = std::chrono::steady_clock::now();
                        const auto &entry = mixes[i];
                        const auto &mixInfo = entry.mixInfo;
                        const auto &settings = entry.settings;
                        const auto currentMixWeight = mixWeight(mixInfo);

                        postProgress(i,
                            ItemState::Finalizing,
                            static_cast<int>((completedWeight * 100) / totalWeight),
                            std::format("Mix {} of {}: {}", i + 1, totalMixes, mixInfo.name),
                            0,
                            std::format("Finalizing '{}'...", mixInfo.name));

                        if (!database::theTrackLibrary.getMixManager().finalizeMix(mixInfo.mixId))
                        {
                            ++failCount;
                            spdlog::error("Batch export: failed to finalize mix '{}'", mixInfo.name);
                            const double mixElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - mixStartTime).count();
                            postMixFinished(i, ItemState::Failed, mixElapsed, "Failed to finalize");
                            completedWeight += currentMixWeight;
                            postProgress(i,
                                ItemState::Failed,
                                static_cast<int>((completedWeight * 100) / totalWeight),
                                std::format("Mix {} of {}: {}", i + 1, totalMixes, mixInfo.name),
                                0,
                                std::format("Failed to finalize '{}'", mixInfo.name));
                            continue;
                        }

                        const auto exportResult = exporter.exportMixToFile(mixInfo.mixId,
                            settings,
                            [&](float progress, const std::string &)
                            {
                                const auto clamped = juce::jlimit(0.0f, 1.0f, progress);
                                const auto currentPercent = static_cast<int>(clamped * 100.0f);
                                const auto weightedProgress =
                                    static_cast<double>(completedWeight) + (static_cast<double>(clamped) * static_cast<double>(currentMixWeight));
                                const auto overallPercent = static_cast<int>((weightedProgress / static_cast<double>(totalWeight)) * 100.0);

                                postProgress(i,
                                    ItemState::Exporting,
                                    overallPercent,
                                    std::format("Mix {} of {}: {}", i + 1, totalMixes, mixInfo.name),
                                    currentPercent,
                                    std::format("Exporting '{}'... {}%", mixInfo.name, currentPercent));
                                return !shouldCancel->load();
                            });

                        const double mixElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - mixStartTime).count();

                        // Read once: a cancel that arrives after this is seen at the next mix.
                        const bool cancelled = shouldCancel->load();
                        // The exporter records an audio export as exported and leaves a playlist export editable;
                        // the batch writes no state of its own (#224). An export whose state this attempt could
                        // not save is not done: it stays scheduled, and counts as failed (#225).
                        const bool recorded = exportResult.success && exportResult.stateSaved;
                        if (exportResult.success && !recorded)
                        {
                            ++failCount;
                            spdlog::error("Batch export: mix '{}' was written, but its exported state could not be saved; it stays scheduled", mixInfo.name);
                            postMixFinished(i, ItemState::Failed, mixElapsed, "Could not save exported state");
                        }
                        if (recorded)
                        {
                            if (!cancelled)
                            {
                                if (database::theTrackLibrary.getMixManager().clearPendingExportSettings(mixInfo.mixId))
                                {
                                    ++successCount;
                                    spdlog::info("Batch export: successfully exported mix '{}'", mixInfo.name);
                                    if (!exportResult.recoveryWarning.empty())
                                    {
                                        postMixFinished(i, ItemState::DoneWithWarning, mixElapsed, "No recovery record");
                                    }
                                    else
                                    {
                                        postMixFinished(i, ItemState::Done, mixElapsed, {});
                                    }
                                }
                                else
                                {
                                    // Still scheduled, so the next batch renders it again and replaces the file (#227).
                                    ++failCount;
                                    spdlog::error(
                                        "Batch export: mix '{}' was exported, but could not be unscheduled; the next batch exports it again", mixInfo.name);
                                    postMixFinished(i, ItemState::Failed, mixElapsed, "Could not unschedule");
                                }

                                // The audio exists, so this is not a failed export. It does mean the mix is
                                // not written down anywhere, which is worth counting and saying at the end
                                // rather than leaving in the log for nobody to read - whether or not it could
                                // be unscheduled.
                                if (!exportResult.recoveryWarning.empty())
                                {
                                    ++recoveryWarningCount;
                                    spdlog::warn("Batch export: mix '{}' - {}", mixInfo.name, exportResult.recoveryWarning);
                                }
                            }

                            // Recorded by the exporter before it returned, which a cancel that arrived meanwhile does
                            // not undo: the tree and an open editor hear of it either way (#223).
                            if (onMixExported && database::theTrackLibrary.getMixManager().isExported(mixInfo.mixId))
                            {
                                onMixExported();
                            }
                        }

                        if (cancelled)
                        {
                            postMixFinished(i, ItemState::Cancelled, mixElapsed, "Cancelled");
                            postCompletion(false, std::format("Cancelled after {}/{} mixes.", successCount, totalMixes));
                            return;
                        }

                        if (!exportResult.success)
                        {
                            ++failCount;
                            spdlog::error("Batch export: failed to export mix '{}': {}", mixInfo.name, exportResult.message);
                            postMixFinished(i, ItemState::Failed, mixElapsed, exportResult.message);
                        }

                        completedWeight += currentMixWeight;
                    }

                    const auto recoveryNote = recoveryWarningCount > 0
                        ? std::format(" {} mix(es) exported without a recovery record - see the log.", recoveryWarningCount)
                        : std::string{};

                    if (failCount == 0)
                    {
                        postCompletion(true, std::format("Successfully exported all {} mixes.{}", successCount, recoveryNote));
                    }
                    else
                    {
                        postCompletion(false, std::format("Exported {}/{} mixes ({} failed).{}", successCount, totalMixes, failCount, recoveryNote));
                    }
                });
        }

        void BatchExportProgressDialog::handleProgressUpdate(size_t mixIndex,
            ItemState itemState,
            int overallPercent,
            std::string overallMessage,
            int currentPercent,
            std::string currentMessage)
        {
            const bool activeChanged = m_activeMixIndex != mixIndex;
            m_activeMixIndex = mixIndex;

            setProgressValue(m_overallProgressValue, overallPercent);
            setProgressValue(m_currentProgressValue, currentPercent);
            m_overallStatusLabel.setText(juce::String::fromUTF8(overallMessage.data()), juce::dontSendNotification);
            m_currentStatusLabel.setText(juce::String::fromUTF8(currentMessage.data()), juce::dontSendNotification);

            if (mixIndex < m_queueItems.size())
            {
                auto &item = m_queueItems[mixIndex];
                item.state = itemState;
                item.percent = currentPercent;
                m_queueListBox.repaintRow(static_cast<int>(mixIndex));
                if (activeChanged)
                {
                    m_queueListBox.scrollToEnsureRowIsOnscreen(static_cast<int>(mixIndex));
                }
            }

            repaint(m_summaryBounds);
            repaint(m_progressCardBounds);
        }

        void BatchExportProgressDialog::handleMixFinished(size_t mixIndex, ItemState finalState, double elapsedSeconds, std::string detail)
        {
            if (mixIndex < m_queueItems.size())
            {
                auto &item = m_queueItems[mixIndex];
                item.state = finalState;
                item.percent = (finalState == ItemState::Done || finalState == ItemState::DoneWithWarning) ? 100 : item.percent;
                item.elapsedSeconds = elapsedSeconds;
                item.detailText = juce::String::fromUTF8(detail.c_str());
                m_queueListBox.repaintRow(static_cast<int>(mixIndex));
            }

            if (finalState == ItemState::Done || finalState == ItemState::DoneWithWarning)
            {
                ++m_completedCount;
            }
            else if (finalState == ItemState::Failed)
            {
                ++m_failedCount;
            }

            repaint(m_summaryBounds);
        }

        void BatchExportProgressDialog::handleTaskCompleted(bool success, std::string resultMessage)
        {
            if (m_taskHasCompleted.exchange(true))
            {
                return;
            }

            stopTimer();
            m_frozenElapsedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_startTime).count();
            m_taskIsRunning = false;
            m_finalTaskSuccessState = success;

            m_subtitleLabel.setText(success ? "Batch export completed." : "Batch export stopped.", juce::dontSendNotification);
            m_resultLabel.setText(juce::String::fromUTF8(resultMessage.data()), juce::dontSendNotification);
            m_resultLabel.setColour(juce::Label::textColourId,
                success ? resolveThemeColour(mainForegroundColourId, juce::Label::textColourId) : juce::Colour::fromRGB(224, 108, 117));
            m_resultLabel.setVisible(true);
            m_actionButton.setEnabled(true);
            m_actionButton.setButtonText("Close");

            if (success)
            {
                m_currentProgressValue = 1.0;
                m_overallProgressValue = 1.0;
            }

            for (auto &item : m_queueItems)
            {
                if (item.state == ItemState::Queued && !success)
                {
                    item.state = ItemState::Cancelled;
                }
            }
            m_queueListBox.repaint();
            repaint();

            if (m_onCompletion)
            {
                try
                {
                    m_onCompletion(success);
                }
                catch (const std::exception &e)
                {
                    spdlog::error("BatchExportProgressDialog: onCompletion threw: {}", e.what());
                }
            }
        }

        void BatchExportProgressDialog::closeDialog(int modalReturnValue)
        {
            if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
            {
                dw->exitModalState(modalReturnValue);
            }
        }

        // --- QueueListModel ---

        int BatchExportProgressDialog::QueueListModel::getNumRows()
        {
            return static_cast<int>(m_owner.m_queueItems.size());
        }

        void BatchExportProgressDialog::QueueListModel::paintListBoxItem(int rowNumber, juce::Graphics &g, int width, int height, bool /*rowIsSelected*/)
        {
            if (rowNumber < 0 || rowNumber >= static_cast<int>(m_owner.m_queueItems.size()))
            {
                return;
            }

            const auto &item = m_owner.m_queueItems[static_cast<size_t>(rowNumber)];
            const auto bg = m_owner.resolveThemeColour(mainBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto altBg = m_owner.resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = m_owner.resolveThemeColour(mainForegroundColourId, juce::ListBox::textColourId);
            const auto muted = m_owner.resolveThemeColour(disabledForegroundColourId, juce::ListBox::textColourId);
            const auto accent = m_owner.resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

            const bool isActive = (item.state == ItemState::Exporting || item.state == ItemState::Finalizing);
            if (isActive)
            {
                g.setColour(accent.withAlpha(0.14f));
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

            // Inline progress accent line along the bottom of the active row
            if (item.state == ItemState::Exporting && item.percent > 0)
            {
                const float barW = static_cast<float>(width) * (static_cast<float>(item.percent) / 100.0f);
                g.setColour(accent.withAlpha(0.65f));
                g.fillRect(0.0f, static_cast<float>(height - 2), barW, 2.0f);
            }
            else
            {
                g.setColour(fg.withAlpha(0.07f));
                g.drawHorizontalLine(height - 1, 0.0f, static_cast<float>(width));
            }

            auto rowArea = juce::Rectangle<int>{0, 0, width, height}.reduced(10, 5);

            // Right side: status pill + elapsed time + format badge + duration
            const auto statusArea = rowArea.removeFromRight(124);
            rowArea.removeFromRight(8);
            const auto durationArea = rowArea.removeFromRight(62);
            rowArea.removeFromRight(8);
            const auto badgeArea = rowArea.removeFromRight(42);
            rowArea.removeFromRight(10);

            // Format badge
            const auto badgeRect = badgeArea.reduced(0, 3).toFloat();
            g.setColour(accent.withAlpha(0.16f));
            g.fillRoundedRectangle(badgeRect, 4.0f);
            g.setColour(fg);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(10.5f)}.boldened());
            g.drawText(item.formatBadge, badgeArea, juce::Justification::centred, false);

            // Duration
            g.setColour(muted);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(12.0f)});
            g.drawText(item.durationText, durationArea, juce::Justification::centredRight, true);

            // Status pill
            juce::String statusText;
            juce::Colour statusColour = muted;
            switch (item.state)
            {
            case ItemState::Queued:
                statusText = "Queued";
                statusColour = muted;
                break;
            case ItemState::Finalizing:
                statusText = "Finalizing...";
                statusColour = accent;
                break;
            case ItemState::Exporting:
                statusText = juce::String{std::format("Exporting {}%", item.percent)};
                statusColour = accent;
                break;
            case ItemState::Done:
                statusText = "Done · " + formatCompactElapsed(item.elapsedSeconds);
                statusColour = juce::Colour::fromRGB(76, 187, 102);
                break;
            case ItemState::DoneWithWarning:
                statusText = "Warn · " + formatCompactElapsed(item.elapsedSeconds);
                statusColour = juce::Colour::fromRGB(217, 155, 56);
                break;
            case ItemState::Failed:
                statusText = "Failed";
                statusColour = juce::Colour::fromRGB(224, 108, 117);
                break;
            case ItemState::Cancelled:
                statusText = "Cancelled";
                statusColour = muted;
                break;
            }

            const auto pillRect = statusArea.reduced(0, 2).toFloat();
            g.setColour(statusColour.withAlpha(0.16f));
            g.fillRoundedRectangle(pillRect, 4.0f);
            g.setColour(statusColour.withAlpha(0.55f));
            g.drawRoundedRectangle(pillRect.reduced(0.5f), 4.0f, 1.0f);
            g.setColour(statusColour);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)}.boldened());
            g.drawText(statusText, statusArea, juce::Justification::centred, true);

            // Left side: row index + mix name (+ optional failure detail)
            g.setColour(isActive ? fg : (item.state == ItemState::Queued ? muted : fg));
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)}.withStyle(isActive ? juce::Font::bold : juce::Font::plain));
            juce::String leftText = juce::String{std::format("{}. ", rowNumber + 1)} + item.mixName;
            if (item.state == ItemState::Failed && item.detailText.isNotEmpty())
            {
                leftText << "  (" << item.detailText << ")";
            }
            g.drawText(leftText, rowArea, juce::Justification::centredLeft, true);
        }

        void BatchExportProgressDialog::launch(std::vector<database::IMixManager::ScheduledExport> mixes,
            const audio::IMixExporter &exporter,
            juce::Component *parentToCenterOn,
            std::function<void(bool success)> onCompletion,
            std::function<void()> onMixExported)
        {
            auto *dialogComp = new BatchExportProgressDialog(std::move(mixes), exporter, std::move(onCompletion), std::move(onMixExported));

            juce::DialogWindow::LaunchOptions launchOptions;
            launchOptions.content.setOwned(dialogComp);
            launchOptions.dialogTitle = "Batch Export";
            launchOptions.componentToCentreAround = parentToCenterOn;
            launchOptions.escapeKeyTriggersCloseButton = false;
            launchOptions.resizable = true;
            launchOptions.useNativeTitleBar = true;
            launchOptions.launchAsync();
        }

    } // namespace ui
} // namespace jucyaudio
