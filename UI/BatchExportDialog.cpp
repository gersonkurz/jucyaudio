#include <UI/BatchExportDialog.h>
#include <Database/TrackLibrary.h>
#include <UI/CustomColourIds.h>
#include <UI/ThemeManager.h>
#include <Utils/AssortedUtils.h>
#include <Utils/UiUtils.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        namespace
        {
            constexpr int kDefaultWidth = 780;
            constexpr int kDefaultHeight = 480;
            constexpr int kMargin = 16;
            constexpr int kRowHeight = 58;
            constexpr int kSummaryHeight = 64;
            constexpr int kButtonHeight = 32;

            // Exporter constants (matching ExportMixToMp3 and ExportMixImplementation):
            // MP3: CBR 320 kbps = 40,000 bytes/sec
            // WAV: 44,100 Hz * 2 channels * 16-bit (2 bytes) = 176,400 bytes/sec
            constexpr double kMp3BytesPerSecond = 320000.0 / 8.0;
            constexpr double kWavBytesPerSecond = 44100.0 * 2.0 * 2.0;
            constexpr uint64_t kWavHeaderBytes = 44;
            constexpr uint64_t kM3uBytesPerTrack = 160;

            // Rough offline render throughput multipliers (realtime factor).
            // Actual speed varies with CPU, disk I/O, source codecs, and active VST3 plugins.
            constexpr double kMp3RealtimeFactor = 20.0;
            constexpr double kWavRealtimeFactor = 40.0;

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

            juce::String formatSummaryDuration(Duration_t duration)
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
                    return juce::String{std::format("{}h {:02}m", hours, minutes)};
                }
                if (minutes > 0)
                {
                    return juce::String{std::format("{}m {:02}s", minutes, seconds)};
                }
                return juce::String{std::format("{}s", seconds)};
            }

            juce::String formatEstimatedSize(uint64_t bytes)
            {
                constexpr double kKiB = 1024.0;
                constexpr double kMiB = 1024.0 * 1024.0;
                constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;

                if (bytes < 1024)
                {
                    return juce::String{std::format("~{} B", bytes)};
                }
                if (static_cast<double>(bytes) < kMiB)
                {
                    const auto kb = static_cast<uint64_t>(std::llround(static_cast<double>(bytes) / kKiB));
                    return juce::String{std::format("~{} KB", std::max<uint64_t>(1, kb))};
                }
                if (static_cast<double>(bytes) < kGiB)
                {
                    const double mb = static_cast<double>(bytes) / kMiB;
                    if (mb < 10.0)
                    {
                        return juce::String{std::format("~{:.1f} MB", mb)};
                    }
                    return juce::String{std::format("~{} MB", static_cast<uint64_t>(std::llround(mb)))};
                }

                const double gb = static_cast<double>(bytes) / kGiB;
                if (gb < 10.0)
                {
                    return juce::String{std::format("~{:.2f} GB", gb)};
                }
                return juce::String{std::format("~{:.1f} GB", gb)};
            }

            juce::String formatEstimatedTime(double seconds, bool isInstantFormat)
            {
                if (isInstantFormat)
                {
                    return "< 1s";
                }
                if (seconds <= 0.0)
                {
                    return juce::String::fromUTF8("\xe2\x80\x94");
                }
                if (seconds < 5.0)
                {
                    return "< 5s";
                }
                if (seconds < 60.0)
                {
                    const auto rounded = static_cast<int>(std::llround(seconds / 5.0) * 5);
                    if (rounded >= 60)
                    {
                        return "~1m";
                    }
                    return juce::String{std::format("~{}s", std::max(5, rounded))};
                }

                const auto totalMinutes = static_cast<int>(std::llround(seconds / 60.0));
                if (seconds < 600.0)
                {
                    const auto mins = static_cast<int>(seconds) / 60;
                    const auto remSecs = static_cast<int>(std::llround((seconds - mins * 60.0) / 10.0) * 10);
                    if (remSecs >= 60)
                    {
                        return juce::String{std::format("~{}m", mins + 1)};
                    }
                    if (remSecs > 0)
                    {
                        return juce::String{std::format("~{}m {}s", mins, remSecs)};
                    }
                    return juce::String{std::format("~{}m", mins)};
                }

                if (totalMinutes < 60)
                {
                    return juce::String{std::format("~{}m", totalMinutes)};
                }

                const auto hours = totalMinutes / 60;
                const auto mins = totalMinutes % 60;
                if (mins > 0)
                {
                    return juce::String{std::format("~{}h {}m", hours, mins)};
                }
                return juce::String{std::format("~{}h", hours)};
            }

            juce::String formatFormatBadge(const std::string &lowerExt)
            {
                if (lowerExt == ".mp3")
                {
                    return "MP3";
                }
                if (lowerExt == ".wav")
                {
                    return "WAV";
                }
                if (lowerExt == ".m3u")
                {
                    return "M3U";
                }
                if (lowerExt.size() > 1 && lowerExt[0] == '.')
                {
                    return juce::String::fromUTF8(lowerExt.c_str() + 1).toUpperCase();
                }
                return "?";
            }
        } // namespace

        BatchExportDialog::BatchExportDialog(OnBatchExportCallback callback)
            : m_callback{std::move(callback)},
              m_titleLabel{"titleLabel", "Scheduled Exports"},
              m_subtitleLabel{"subtitleLabel", "Review queued mixes before starting batch export."},
              m_estimateNoteLabel{"estimateNoteLabel", "Size and time are rough estimates (plugins and disk speed affect export time)."}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_titleLabel);

            m_subtitleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_subtitleLabel.setJustificationType(juce::Justification::centredLeft);
            m_subtitleLabel.setColour(juce::Label::textColourId, resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId));
            addAndMakeVisible(m_subtitleLabel);

            m_estimateNoteLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(11.5f)});
            m_estimateNoteLabel.setJustificationType(juce::Justification::centredLeft);
            m_estimateNoteLabel.setColour(juce::Label::textColourId, resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId));
            addAndMakeVisible(m_estimateNoteLabel);

            m_listBox.setModel(&m_listModel);
            m_listBox.setMultipleSelectionEnabled(false);
            m_listBox.setRowHeight(kRowHeight);
            m_listBox.setOutlineThickness(0);
            addAndMakeVisible(m_listBox);

            addAndMakeVisible(m_removeButton);
            addAndMakeVisible(m_exportAllButton);
            addAndMakeVisible(m_cancelButton);
            m_removeButton.addListener(this);
            m_exportAllButton.addListener(this);
            m_cancelButton.addListener(this);

            m_removeButton.setTooltip("Remove the selected mix from the export queue (Delete)");
            m_exportAllButton.setTooltip("Start exporting all scheduled mixes");

            refreshList();

            setSize(kDefaultWidth, kDefaultHeight);
        }

        BatchExportDialog::~BatchExportDialog()
        {
            m_listBox.setModel(nullptr);
            setLookAndFeel(nullptr);
        }

        juce::Colour BatchExportDialog::resolveThemeColour(int customColourId, int fallbackColourId) const
        {
            const auto &lf = getLookAndFeel();
            if (lf.isColourSpecified(customColourId))
            {
                return lf.findColour(customColourId);
            }
            return lf.findColour(fallbackColourId);
        }

        void BatchExportDialog::paint(juce::Graphics &g)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

            g.fillAll(bg);

            // Summary strip card
            if (!m_summaryBounds.isEmpty())
            {
                const auto cardBounds = m_summaryBounds.toFloat();
                const auto cardFill = altBg.interpolatedWith(bg, 0.25f);
                g.setColour(cardFill);
                g.fillRoundedRectangle(cardBounds, 6.0f);

                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(cardBounds.reduced(0.5f), 6.0f, 1.0f);

                // 4 equal metric columns: Queued | Total Length | Est. Size | Est. Export Time
                const int colWidth = m_summaryBounds.getWidth() / 4;
                const auto drawStat = [&](int index, const juce::String &label, const juce::String &value, const juce::String &sub, bool emphasize)
                {
                    auto cell = juce::Rectangle<int>{
                        m_summaryBounds.getX() + index * colWidth,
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
                    const auto valueArea = cell.removeFromTop(22);
                    g.drawText(value, valueArea, juce::Justification::centredLeft, true);

                    if (sub.isNotEmpty())
                    {
                        g.setColour(muted);
                        g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)});
                        g.drawText(sub, cell, juce::Justification::centredLeft, true);
                    }
                };

                const auto emDash = juce::String::fromUTF8("\xe2\x80\x94");
                const juce::String queuedValue = m_summary.mixCount == 1
                    ? "1 mix"
                    : juce::String{std::format("{} mixes", m_summary.mixCount)};
                const juce::String queuedSub = m_summary.mixCount == 0
                    ? "Queue is empty"
                    : (m_summary.totalTracks == 1
                              ? "1 track total"
                              : juce::String{std::format("{} tracks total", m_summary.totalTracks)});

                const juce::String lengthValue = m_summary.mixCount > 0 ? formatSummaryDuration(m_summary.totalDuration) : emDash;
                const juce::String sizeValue = m_summary.hasAnySizeEstimate ? formatEstimatedSize(m_summary.totalEstimatedBytes) : emDash;
                const juce::String timeValue = m_summary.hasAnyTimeEstimate
                    ? formatEstimatedTime(m_summary.totalEstimatedSeconds, m_summary.totalEstimatedSeconds <= 0.25)
                    : emDash;

                const juce::String overwriteSub = m_summary.overwriteCount > 0
                    ? (m_summary.overwriteCount == 1
                              ? "1 file will be overwritten"
                              : juce::String{std::format("{} files will be overwritten", m_summary.overwriteCount)})
                    : "";

                drawStat(0, "QUEUED", queuedValue, queuedSub, m_summary.mixCount > 0);
                drawStat(1, "TOTAL LENGTH", lengthValue, "", false);
                drawStat(2, "EST. OUTPUT SIZE", sizeValue, overwriteSub, false);
                drawStat(3, "EST. EXPORT TIME", timeValue, m_summary.hasAnyTimeEstimate ? "rough estimate" : "", false);
            }

            // Subtle frame around the list box
            if (!m_listFrameBounds.isEmpty())
            {
                g.setColour(fg.withAlpha(0.14f));
                g.drawRoundedRectangle(m_listFrameBounds.toFloat().reduced(0.5f), 4.0f, 1.0f);

                if (m_scheduled.empty())
                {
                    auto emptyArea = m_listFrameBounds.reduced(24);
                    g.setColour(muted);
                    g.setFont(juce::Font{juce::FontOptions{}.withHeight(14.0f)});
                    g.drawFittedText(
                        "No mixes are currently scheduled for export.\n\nUse \"Export Mix\" and enable \"Schedule for batch export\" to queue mixes here.",
                        emptyArea,
                        juce::Justification::centred,
                        3);
                }
            }
        }

        void BatchExportDialog::resized()
        {
            auto area = getLocalBounds().reduced(kMargin);

            // Header
            m_titleLabel.setBounds(area.removeFromTop(26));
            m_subtitleLabel.setBounds(area.removeFromTop(18));
            area.removeFromTop(12);

            // Summary strip
            m_summaryBounds = area.removeFromTop(kSummaryHeight);
            area.removeFromTop(12);

            // Footer buttons
            auto buttonArea = area.removeFromBottom(kButtonHeight);
            area.removeFromBottom(6);
            m_estimateNoteLabel.setBounds(area.removeFromBottom(16));
            area.removeFromBottom(8);

            // List frame and ListBox inside it
            m_listFrameBounds = area;
            m_listBox.setBounds(m_listFrameBounds.reduced(1));

            // Buttons: [Remove] ... [Export All] [Close]
            constexpr int removeWidth = 96;
            constexpr int exportWidth = 112;
            constexpr int closeWidth = 96;
            constexpr int spacing = 10;

            m_removeButton.setBounds(buttonArea.removeFromLeft(removeWidth));

            m_cancelButton.setBounds(buttonArea.removeFromRight(closeWidth));
            buttonArea.removeFromRight(spacing);
            m_exportAllButton.setBounds(buttonArea.removeFromRight(exportWidth));
        }

        void BatchExportDialog::buttonClicked(juce::Button *button)
        {
            if (button == &m_removeButton)
            {
                handleRemoveSelected();
            }
            else if (button == &m_exportAllButton)
            {
                handleExportAll();
            }
            else if (button == &m_cancelButton)
            {
                handleCancel();
            }
        }

        void BatchExportDialog::refreshList()
        {
            m_scheduled = database::theTrackLibrary.getMixManager().getMixesScheduledForExport();
            m_rowMetrics.clear();
            m_rowMetrics.reserve(m_scheduled.size());
            m_summary = {};
            m_summary.mixCount = m_scheduled.size();

            const auto emDash = juce::String::fromUTF8("\xe2\x80\x94");

            for (const auto &entry : m_scheduled)
            {
                RowMetrics row;
                row.mixName = juce::String::fromUTF8(entry.mixInfo.name.c_str());
                row.exportFolder = juce::String::fromUTF8(entry.settings.exportFolder.c_str());
                row.outputPath = jucePathFromFs(entry.settings.outputPath);

                const auto lowerExt = getLowercaseExtension(entry.settings.outputPath);
                row.formatBadge = formatFormatBadge(lowerExt);

                const auto tracks = std::max<int64_t>(0, entry.mixInfo.numberOfTracks);
                row.trackCountText = tracks == 1
                    ? "1 track"
                    : juce::String{std::format("{} tracks", tracks)};
                row.durationText = formatMixDuration(entry.mixInfo.totalDuration);

                const double durationSeconds = static_cast<double>(std::max<int64_t>(0, entry.mixInfo.totalDuration.count())) / 1000.0;

                if (lowerExt == ".mp3" && durationSeconds > 0.0)
                {
                    row.estimatedBytes = static_cast<uint64_t>(std::llround(durationSeconds * kMp3BytesPerSecond));
                    row.estimatedSeconds = durationSeconds / kMp3RealtimeFactor;
                    row.hasSizeEstimate = true;
                    row.hasTimeEstimate = true;
                    row.sizeText = formatEstimatedSize(row.estimatedBytes);
                    row.timeText = formatEstimatedTime(row.estimatedSeconds, false);
                }
                else if (lowerExt == ".wav" && durationSeconds > 0.0)
                {
                    row.estimatedBytes = kWavHeaderBytes + static_cast<uint64_t>(std::llround(durationSeconds * kWavBytesPerSecond));
                    row.estimatedSeconds = durationSeconds / kWavRealtimeFactor;
                    row.hasSizeEstimate = true;
                    row.hasTimeEstimate = true;
                    row.sizeText = formatEstimatedSize(row.estimatedBytes);
                    row.timeText = formatEstimatedTime(row.estimatedSeconds, false);
                }
                else if (lowerExt == ".m3u")
                {
                    row.estimatedBytes = std::max<uint64_t>(256, static_cast<uint64_t>(tracks) * kM3uBytesPerTrack);
                    row.estimatedSeconds = 0.2;
                    row.hasSizeEstimate = true;
                    row.hasTimeEstimate = true;
                    row.sizeText = formatEstimatedSize(row.estimatedBytes);
                    row.timeText = formatEstimatedTime(row.estimatedSeconds, true);
                }
                else
                {
                    row.sizeText = emDash;
                    row.timeText = emDash;
                }

                std::error_code ec;
                row.targetExists = !entry.settings.outputPath.empty() && std::filesystem::exists(entry.settings.outputPath, ec) && !ec;

                m_summary.totalTracks += tracks;
                m_summary.totalDuration += Duration_t{std::max<int64_t>(0, entry.mixInfo.totalDuration.count())};
                if (row.hasSizeEstimate)
                {
                    m_summary.totalEstimatedBytes += row.estimatedBytes;
                    m_summary.hasAnySizeEstimate = true;
                }
                if (row.hasTimeEstimate)
                {
                    m_summary.totalEstimatedSeconds += row.estimatedSeconds;
                    m_summary.hasAnyTimeEstimate = true;
                }
                if (row.targetExists)
                {
                    ++m_summary.overwriteCount;
                }

                m_rowMetrics.push_back(std::move(row));
            }

            m_listBox.setVisible(!m_scheduled.empty());
            m_listBox.updateContent();
            m_listBox.repaint();

            updateActionButtons();

            m_titleLabel.setText(
                juce::String{"Scheduled Exports ("} + juce::String{static_cast<int>(m_scheduled.size())} + ")",
                juce::dontSendNotification);

            repaint();
        }

        void BatchExportDialog::updateActionButtons()
        {
            const bool hasItems = !m_scheduled.empty();
            const int selectedRow = m_listBox.getSelectedRow();
            const bool hasValidSelection = selectedRow >= 0 && selectedRow < static_cast<int>(m_scheduled.size());

            m_exportAllButton.setEnabled(hasItems);
            m_removeButton.setEnabled(hasValidSelection);
        }

        void BatchExportDialog::handleRemoveSelected()
        {
            const auto selectedRow = m_listBox.getSelectedRow();
            if (selectedRow < 0 || selectedRow >= static_cast<int>(m_scheduled.size()))
            {
                return;
            }

            const auto &entry = m_scheduled[static_cast<size_t>(selectedRow)];
            if (database::theTrackLibrary.getMixManager().clearPendingExportSettings(entry.mixInfo.mixId))
            {
                spdlog::info("Unscheduled mix '{}' from export", entry.mixInfo.name);
            }
            else
            {
                // Only that the clear failed: another instance may have removed it meanwhile, and the list refreshed
                // below shows what the database holds now.
                spdlog::error("Could not unschedule mix '{}' from export: the database did not take the change", entry.mixInfo.name);
            }
            refreshList();
        }

        void BatchExportDialog::handleExportAll()
        {
            if (m_scheduled.empty())
            {
                return;
            }

            // Hand the list to the caller and close
            if (m_callback)
            {
                m_callback(std::move(m_scheduled));
                m_callback = nullptr;
            }
            closeDialog();
        }

        void BatchExportDialog::handleCancel()
        {
            closeDialog();
        }

        void BatchExportDialog::closeDialog()
        {
            if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
            {
                dw->exitModalState(0);
            }
        }

        // --- ListModel ---

        int BatchExportDialog::ListModel::getNumRows()
        {
            return static_cast<int>(m_owner.m_rowMetrics.size());
        }

        void BatchExportDialog::ListModel::selectedRowsChanged(int /*lastRowSelected*/)
        {
            m_owner.updateActionButtons();
        }

        void BatchExportDialog::ListModel::deleteKeyPressed(int lastRowSelected)
        {
            if (lastRowSelected >= 0)
            {
                m_owner.handleRemoveSelected();
            }
        }

        juce::String BatchExportDialog::ListModel::getTooltipForRow(int row)
        {
            if (row < 0 || row >= static_cast<int>(m_owner.m_rowMetrics.size()))
            {
                return {};
            }

            const auto &m = m_owner.m_rowMetrics[static_cast<size_t>(row)];
            juce::String tip;
            tip << m.mixName << " (" << m.formatBadge << ", " << m.trackCountText << ", " << m.durationText << ")\n";
            if (m.exportFolder.isNotEmpty())
            {
                tip << "Export folder: " << m.exportFolder << "\n";
            }
            tip << "Output: " << m.outputPath;
            if (m.targetExists)
            {
                tip << "\nNote: target file already exists and will be overwritten.";
            }
            return tip;
        }

        void BatchExportDialog::ListModel::paintListBoxItem(int rowNumber, juce::Graphics &g, int width, int height, bool rowIsSelected)
        {
            if (rowNumber < 0 || rowNumber >= static_cast<int>(m_owner.m_rowMetrics.size()))
            {
                return;
            }

            const auto &row = m_owner.m_rowMetrics[static_cast<size_t>(rowNumber)];

            const auto bg = m_owner.resolveThemeColour(mainBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto altBg = m_owner.resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = m_owner.resolveThemeColour(mainForegroundColourId, juce::ListBox::textColourId);
            const auto muted = m_owner.resolveThemeColour(disabledForegroundColourId, juce::ListBox::textColourId);
            const auto accent = m_owner.resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

            // Row background (alternating subtle tint, or accent tint when selected)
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

            // Bottom hairline divider
            g.setColour(fg.withAlpha(0.08f));
            g.drawHorizontalLine(height - 1, 0.0f, static_cast<float>(width));

            auto content = juce::Rectangle<int>{0, 0, width, height}.reduced(12, 7);
            auto topRow = content.removeFromTop(24);
            content.removeFromTop(2);
            auto bottomRow = content;

            // Right-aligned metric columns on the top row (consistent widths across all rows)
            constexpr int kTimeColWidth = 70;
            constexpr int kSizeColWidth = 76;
            constexpr int kDurationColWidth = 64;
            constexpr int kTracksColWidth = 72;
            constexpr int kBadgeWidth = 44;
            constexpr int kColGap = 8;

            const auto timeArea = topRow.removeFromRight(kTimeColWidth);
            topRow.removeFromRight(kColGap);
            const auto sizeArea = topRow.removeFromRight(kSizeColWidth);
            topRow.removeFromRight(kColGap);
            const auto durationArea = topRow.removeFromRight(kDurationColWidth);
            topRow.removeFromRight(kColGap);
            const auto tracksArea = topRow.removeFromRight(kTracksColWidth);
            topRow.removeFromRight(kColGap);
            const auto badgeArea = topRow.removeFromRight(kBadgeWidth);
            topRow.removeFromRight(kColGap + 4);

            // Format pill badge
            const auto pillRect = badgeArea.reduced(0, 3).toFloat();
            g.setColour(accent.withAlpha(0.18f));
            g.fillRoundedRectangle(pillRect, 4.0f);
            g.setColour(accent.withAlpha(0.55f));
            g.drawRoundedRectangle(pillRect.reduced(0.5f), 4.0f, 1.0f);
            g.setColour(fg);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)}.boldened());
            g.drawText(row.formatBadge, badgeArea, juce::Justification::centred, false);

            // Aligned stat columns
            const auto metricFont = juce::Font{juce::FontOptions{}.withHeight(12.5f)};
            g.setFont(metricFont);
            g.setColour(muted);
            g.drawText(row.trackCountText, tracksArea, juce::Justification::centredRight, true);

            g.setColour(fg);
            g.drawText(row.durationText, durationArea, juce::Justification::centredRight, true);
            g.drawText(row.sizeText, sizeArea, juce::Justification::centredRight, true);

            g.setColour(muted);
            g.drawText(row.timeText, timeArea, juce::Justification::centredRight, true);

            // Left side of top row: mix name + optional "exists" pill
            if (row.targetExists && topRow.getWidth() > 110)
            {
                const auto existsArea = topRow.removeFromRight(56);
                topRow.removeFromRight(6);
                const auto existsRect = existsArea.reduced(0, 4).toFloat();
                const auto warnColour = juce::Colour::fromRGB(217, 155, 56);
                g.setColour(warnColour.withAlpha(0.18f));
                g.fillRoundedRectangle(existsRect, 3.0f);
                g.setColour(warnColour.withAlpha(0.65f));
                g.drawRoundedRectangle(existsRect.reduced(0.5f), 3.0f, 1.0f);
                g.setColour(warnColour);
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(10.5f)}.boldened());
                g.drawText("exists", existsArea, juce::Justification::centred, false);
            }

            g.setColour(fg);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(14.5f)}.boldened());
            g.drawText(row.mixName, topRow, juce::Justification::centredLeft, true);

            // Bottom row: export folder tag + destination path
            juce::String destinationLine;
            if (row.exportFolder.isNotEmpty())
            {
                destinationLine << "[" << row.exportFolder << "]  " << row.outputPath;
            }
            else
            {
                destinationLine = row.outputPath;
            }

            g.setColour(muted);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(12.0f)});
            g.drawText(destinationLine, bottomRow, juce::Justification::centredLeft, true);
        }

    } // namespace ui
} // namespace jucyaudio
