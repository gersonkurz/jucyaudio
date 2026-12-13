#include <Database/DatabaseBackupManager.h>
#include <Database/TrackLibrary.h>
#include <UI/ConfirmBox.h>
#include <UI/Settings.h>
#include <Database/Includes/IAlbumManager.h>
#include <Database/Sqlite/SqliteFolderDatabase.h>
#include <UI/CustomColourIds.h>
#include <UI/DialogStyle.h>
#include <UI/LibraryRootsComponent.h>
#include <UI/TaskDialog.h>
#include <UI/ThemeManager.h>
#include <Utils/AssortedUtils.h>
#include <Utils/UiUtils.h>
#include <UI/CheckboxLookAndFeel.h>
#include <ctime>
#include <iomanip>

using namespace jucyaudio::database;

namespace jucyaudio
{
    namespace ui
    {
        namespace RootFolderTableColumns
        {
            enum
            {
                Status = 1,
                Path = 2,
                FileCount = 3,
                Change = 4,
                LastScanned = 5
            };
        } // namespace RootFolderTableColumns

        namespace
        {
            constexpr int kDefaultWidth = 820;
            constexpr int kDefaultHeight = 540;
            constexpr int kMargin = 16;
            constexpr int kSummaryHeight = 64;
            constexpr int kButtonHeight = 30;
            constexpr int kToolbarHeight = 28;
            constexpr int kOptionsCardHeight = 66;
        } // namespace

        LibraryRootsComponent::LibraryRootsComponent()
            : m_db{theTrackLibrary.getTrackDatabase()},
              m_rootManager{m_db.getLibraryRootManager()},
              m_rootFoldersTable{"rootFoldersTable", this},
              m_titleLabel{"titleLabel", "Scan Folders"},
              m_subtitleLabel{"subtitleLabel", "Add or select library folders to scan for audio tracks."}
        {
            theThemeManager.applyCurrentTheme(m_lookAndFeel, this);

            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);

            addAndMakeVisible(m_titleLabel);
            dialogStyle::applyHeaderFont(m_titleLabel, 20.0f);
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);

            addAndMakeVisible(m_subtitleLabel);
            m_subtitleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_subtitleLabel.setJustificationType(juce::Justification::centredLeft);
            m_subtitleLabel.setColour(juce::Label::textColourId, muted);

            addAndMakeVisible(m_addRootButton);
            m_addRootButton.setButtonText("Add Folder...");
            m_addRootButton.addListener(this);

            addAndMakeVisible(m_relocateRootButton);
            m_relocateRootButton.setButtonText("Relocate...");
            m_relocateRootButton.addListener(this);
            m_relocateRootButton.setEnabled(false);

            addAndMakeVisible(m_removeRootButton);
            m_removeRootButton.setButtonText("Remove");
            m_removeRootButton.addListener(this);
            m_removeRootButton.setEnabled(false);

            addAndMakeVisible(m_refreshStatusButton);
            m_refreshStatusButton.addListener(this);
            m_refreshStatusButton.setButtonText("Refresh Status");
            m_refreshStatusButton.setTooltip("Check which library folders are currently online/offline");

            addAndMakeVisible(m_forceRescanCheckbox);
            m_forceRescanCheckbox.setButtonText("Force rescan all files");

            m_removeMissingFilesToggle.setButtonText("Remove missing files from database");
            m_removeMissingFilesToggle.setTooltip(
                "If checked, any audio files that are in the database but not found on disk during this scan will be permanently deleted from the library.");
            addAndMakeVisible(m_removeMissingFilesToggle);

            // #69. Removing missing files deletes rows, so asking for that ticks this too; it can still be unticked.
            m_backupFirstToggle.setButtonText("Back up database first");
            m_backupFirstToggle.setTooltip("If checked, a copy of the database is taken before the scan starts, and the scan does not start if the copy fails.");
            addAndMakeVisible(m_backupFirstToggle);
            m_removeMissingFilesToggle.onClick = [this]
            {
                if (m_removeMissingFilesToggle.getToggleState())
                {
                    m_backupFirstToggle.setToggleState(true, juce::dontSendNotification);
                }
            };
            m_backupSource = database::theTrackLibrary.getDatabaseFilePath();
            m_reportScanNotStarted = [](const juce::String &message)
            {
                juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon, "Scan Not Started", message);
            };

            addAndMakeVisible(m_rootFoldersTable);
            m_rootFoldersTable.setHeaderHeight(26);
            m_rootFoldersTable.setRowHeight(28);
            m_rootFoldersTable.setOutlineThickness(0);
            m_rootFoldersTable.getHeader().setSortColumnId(RootFolderTableColumns::Path, true);
            m_rootFoldersTable.getHeader().addColumn("Status", RootFolderTableColumns::Status, 86, 70, 110);
            m_rootFoldersTable.getHeader().addColumn("Folder Path", RootFolderTableColumns::Path, 340, 120, 2000);
            m_rootFoldersTable.getHeader().addColumn("Files", RootFolderTableColumns::FileCount, 88, 60, 140);
            m_rootFoldersTable.getHeader().addColumn("Change Since Last Scan", RootFolderTableColumns::Change, 140, 90, 180);
            m_rootFoldersTable.getHeader().addColumn("Last Scanned", RootFolderTableColumns::LastScanned, 134, 110, 200);
            m_rootFoldersTable.setMultipleSelectionEnabled(true);

            addAndMakeVisible(m_scanButton);
            m_scanButton.addListener(this);
            m_scanButton.setButtonText("Scan Selected");
            m_scanButton.setEnabled(false);

            addAndMakeVisible(m_closeButton);
            m_closeButton.addListener(this);
            m_closeButton.setButtonText("Close");

            setWantsKeyboardFocus(true);
            loadRoots(); //-V1053
            setSize(kDefaultWidth, kDefaultHeight);
        }

        LibraryRootsComponent::~LibraryRootsComponent()
        {
            m_rootFoldersTable.setModel(nullptr);
            m_forceRescanCheckbox.setLookAndFeel(nullptr);
            m_removeMissingFilesToggle.setLookAndFeel(nullptr);
            m_backupFirstToggle.setLookAndFeel(nullptr);
            setLookAndFeel(nullptr);
            if (onDialogClosed)
            {
                juce::MessageManager::callAsync(onDialogClosed);
            }
        }

        juce::Colour LibraryRootsComponent::resolveThemeColour(int customColourId, int fallbackColourId) const
        {
            const auto &lf = getLookAndFeel();
            if (lf.isColourSpecified(customColourId))
            {
                return lf.findColour(customColourId);
            }
            return lf.findColour(fallbackColourId);
        }

        void LibraryRootsComponent::paint(juce::Graphics &g)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);
            const auto cardFill = altBg.interpolatedWith(bg, 0.25f);

            g.fillAll(bg);

            // Summary strip card (3 columns: Folders | Indexed Tracks | Selected)
            if (!m_summaryBounds.isEmpty())
            {
                const auto cardBounds = m_summaryBounds.toFloat();
                g.setColour(cardFill);
                g.fillRoundedRectangle(cardBounds, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(cardBounds.reduced(0.5f), 6.0f, 1.0f);

                const int colWidth = m_summaryBounds.getWidth() / 3;
                const auto drawStat = [&](int index, const juce::String &label, const juce::String &value, const juce::String &sub, bool emphasize)
                {
                    auto cell = juce::Rectangle<int>{m_summaryBounds.getX() + index * colWidth,
                        m_summaryBounds.getY(),
                        index == 2 ? m_summaryBounds.getWidth() - 2 * colWidth : colWidth,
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
                    g.setFont(dialogStyle::uiFont(11.0f, juce::Font::bold));
                    g.drawText(label, cell.removeFromTop(15), juce::Justification::centredLeft, false);

                    g.setColour(emphasize ? accent : fg);
                    g.setFont(dialogStyle::uiFont(17.0f, juce::Font::bold));
                    g.drawText(value, cell.removeFromTop(22), juce::Justification::centredLeft, true);

                    if (sub.isNotEmpty())
                    {
                        g.setColour(muted);
                        g.setFont(dialogStyle::uiFont(11.0f));
                        g.drawText(sub, cell, juce::Justification::centredLeft, true);
                    }
                };

                const juce::String folderCountText = m_displayedRoots.size() == 1
                    ? "1 folder"
                    : juce::String{std::format("{} folders", m_displayedRoots.size())};
                const juce::String folderStatusSub = m_displayedRoots.empty()
                    ? "Click Add Folder to begin"
                    : juce::String{std::format("{} online, {} offline", m_onlineCount, m_offlineCount)};

                const juce::String tracksText = juce::String{std::format("{:L}", m_totalTracks)};
                const int numSelected = m_rootFoldersTable.getNumSelectedRows();
                const juce::String selectedText = numSelected == 1
                    ? "1 folder"
                    : juce::String{std::format("{} folders", numSelected)};
                const juce::String selectedSub = numSelected > 0 ? "Ready to scan" : "Select rows to scan";

                drawStat(0, "FOLDERS", folderCountText, folderStatusSub, !m_displayedRoots.empty());
                drawStat(1, "INDEXED TRACKS", tracksText, "Across all library folders", false);
                drawStat(2, "SELECTED", selectedText, selectedSub, numSelected > 0);
            }

            // Subtle frame around the table
            if (!m_tableFrameBounds.isEmpty())
            {
                g.setColour(fg.withAlpha(0.14f));
                g.drawRoundedRectangle(m_tableFrameBounds.toFloat().reduced(0.5f), 4.0f, 1.0f);
            }

            // Scan options card
            if (!m_optionsCardBounds.isEmpty())
            {
                const auto f = m_optionsCardBounds.toFloat();
                g.setColour(cardFill);
                g.fillRoundedRectangle(f, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(f.reduced(0.5f), 6.0f, 1.0f);

                g.setColour(muted);
                g.setFont(dialogStyle::uiFont(11.0f, juce::Font::bold));
                g.drawText("SCAN OPTIONS",
                    m_optionsCardBounds.getX() + 14,
                    m_optionsCardBounds.getY() + 8,
                    m_optionsCardBounds.getWidth() - 28,
                    15,
                    juce::Justification::centredLeft,
                    false);
            }
        }

        void LibraryRootsComponent::resized()
        {
            auto area = getLocalBounds().reduced(kMargin);

            // Header
            m_titleLabel.setBounds(area.removeFromTop(26));
            m_subtitleLabel.setBounds(area.removeFromTop(18));
            area.removeFromTop(12);

            // Summary strip
            m_summaryBounds = area.removeFromTop(kSummaryHeight);
            area.removeFromTop(12);

            // Toolbar above table
            auto toolbar = area.removeFromTop(kToolbarHeight);
            m_addRootButton.setBounds(toolbar.removeFromLeft(110));
            toolbar.removeFromLeft(8);
            m_relocateRootButton.setBounds(toolbar.removeFromLeft(96));
            toolbar.removeFromLeft(8);
            m_removeRootButton.setBounds(toolbar.removeFromLeft(84));
            m_refreshStatusButton.setBounds(toolbar.removeFromRight(116));
            area.removeFromTop(8);

            // Footer buttons
            auto footer = area.removeFromBottom(kButtonHeight);
            area.removeFromBottom(10);
            m_closeButton.setBounds(footer.removeFromRight(96));
            footer.removeFromRight(10);
            m_scanButton.setBounds(footer.removeFromRight(130));

            // Options card
            m_optionsCardBounds = area.removeFromBottom(kOptionsCardHeight);
            area.removeFromBottom(10);

            auto optInner = m_optionsCardBounds.reduced(14, 8);
            optInner.removeFromTop(18); // heading
            const int optColWidth = optInner.getWidth() / 3;
            m_forceRescanCheckbox.setBounds(optInner.removeFromLeft(optColWidth).reduced(0, 2));
            m_removeMissingFilesToggle.setBounds(optInner.removeFromLeft(optColWidth + 24).reduced(0, 2));
            m_backupFirstToggle.setBounds(optInner.reduced(0, 2));

            // Table fills the remaining center area
            m_tableFrameBounds = area;
            m_rootFoldersTable.setBounds(m_tableFrameBounds.reduced(1));
        }
        
        void LibraryRootsComponent::parentHierarchyChanged()
        {
            m_forceRescanCheckbox.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_removeMissingFilesToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
            m_backupFirstToggle.setLookAndFeel(CheckboxLookAndFeel::getInstance());
        }

        bool LibraryRootsComponent::backUpBeforeScan()
        {
            // Forced, because the schedule is beside the point: the user asked for a copy now. Pruning off, as the
            // backfill and duration-repair commands do: a snapshot taken before a destructive operation must not be
            // what pushes an older one out.
            database::DatabaseBackupManager backupManager;
            const auto backup = backupManager.performBackupCheck(config::theSettings, m_backupSource, false, true, true);
            if (!backup.succeeded)
            {
                const auto reason = backup.errorMessage.empty() ? std::string{"No reason was reported."} : backup.errorMessage;
                spdlog::error("Scan not started: the backup asked for first did not succeed. {}", reason);
                m_reportScanNotStarted("The database could not be backed up, so the scan was not started.\n\n" + juce::String{reason});
                return false;
            }
            spdlog::info("Backed up the database to {} before the scan.", pathToString(backup.backupFile));
            if (!backup.warningMessage.empty())
            {
                spdlog::warn("{}", backup.warningMessage);
            }
            return true;
        }

        void LibraryRootsComponent::buttonClicked(juce::Button *button)
        {
            if (button == &m_addRootButton)
                addLibraryRoot();
            else if (button == &m_relocateRootButton)
                relocateSelectedRoot();
            else if (button == &m_removeRootButton)
                removeSelectedRoots();
            else if (button == &m_scanButton)
                scanSelectedRoots();
            else if (button == &m_closeButton)
            {
                if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
                {
                    dw->exitModalState(0);
                }
            }
            else if (button == &m_refreshStatusButton)
            {
                // Refresh the online/offline status of all roots
                m_rootManager.refreshRootStatuses();
                
                // Rebuild the offline folders table
                auto& folderDb = theTrackLibrary.getTrackDatabase().getFolderDatabase();
                dynamic_cast<database::SqliteFolderDatabase&>(folderDb).rebuildOfflineFoldersTable(m_rootManager);
                
                loadRoots();  // Reload the display to show updated status
            }
        }

        bool LibraryRootsComponent::keyPressed(const juce::KeyPress &key)
        {
            if (key == juce::KeyPress::escapeKey)
            {
                if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
                {
                    dw->exitModalState(0);
                    return true;
                }
            }
            return false;
        }

        void LibraryRootsComponent::loadRoots()
        {
            spdlog::info("LibraryRootsComponent::loadRoots called");
            m_displayedRoots = m_rootManager.getAllRoots();

            // Populate folder info and summary totals for each root
            m_onlineCount = 0;
            m_offlineCount = 0;
            m_totalTracks = 0;

            auto &folderDb = m_db.getFolderDatabase();
            for (auto &root : m_displayedRoots)
            {
                // Get the folder ID for this root path
                const auto folderId = folderDb.findOrCreateFolderByPath(libraryRootFolderPath(root.path));
                if (folderId != -1)
                {
                    // Get the folder info with recursive track count
                    auto folderInfo = folderDb.getFolderById(folderId);
                    if (folderInfo.has_value())
                    {
                        root.folderInfo = folderInfo.value();
                    }
                }

                if (root.isOnline)
                {
                    ++m_onlineCount;
                }
                else
                {
                    ++m_offlineCount;
                }
                m_totalTracks += root.folderInfo.trackCount;

                spdlog::info("  Root ID {} ({}): isOnline = {}, trackCount = {}",
                            root.id, root.path, root.isOnline, root.folderInfo.trackCount);
            }

            sortOrderChanged(m_rootFoldersTable.getHeader().getSortColumnId(), m_rootFoldersTable.getHeader().isSortedForwards());
            m_rootFoldersTable.updateContent();
            m_rootFoldersTable.repaint();
            selectedRowsChanged(-1);
            repaint();
        }

        void LibraryRootsComponent::addLibraryRoot()
        {
            juce::FileChooser fc("Select Library Root Folder", juce::File::getSpecialLocation(juce::File::userMusicDirectory), "*", true);
            if (fc.browseForDirectory())
            {
                auto chosenDir = fc.getResult();
                if (m_rootManager.addRoot(chosenDir.getFullPathName().toStdString()))
                {
                    loadRoots();
                }
                else
                {
                    juce::AlertWindow::showMessageBoxAsync(
                        juce::AlertWindow::WarningIcon, "Could Not Add Root", "The selected folder may already be in the list.");
                }
            }
        }

        void LibraryRootsComponent::removeSelectedRoots()
        {
            auto selectedRows = m_rootFoldersTable.getSelectedRows();
            if (selectedRows.isEmpty())
                return;

            if (juce::AlertWindow::show(okCancelOptions(juce::MessageBoxIconType::QuestionIcon,
                    "Confirm Removal",
                    "Are you sure you want to remove the selected path(s) from the list of Library Roots?\n\nThis will not delete any files from your disk or "
                    "library, but may hide them from the folder view.")) == 1)
            {
                std::vector<LibraryRootId> idsToRemove;
                // FIXED: Correctly iterate over juce::SparseSet
                for (int i = 0; i < selectedRows.size(); ++i)
                {
                    const int row = selectedRows[i];
                    if (row >= 0 && static_cast<size_t>(row) < m_displayedRoots.size())
                    {
                        idsToRemove.push_back(m_displayedRoots[row].id);
                    }
                }
                for (const auto id : idsToRemove)
                {
                    m_rootManager.removeRoot(id);
                }
                loadRoots();
            }
        }

        int LibraryRootsComponent::getNumRows()
        {
            return static_cast<int>(m_displayedRoots.size());
        }

        void LibraryRootsComponent::paintRowBackground(juce::Graphics &g, int rowNumber, int width, int height, bool rowIsSelected)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::ListBox::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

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

            g.setColour(fg.withAlpha(0.07f));
            g.drawHorizontalLine(height - 1, 0.0f, static_cast<float>(width));
        }

        void LibraryRootsComponent::paintCell(juce::Graphics &g, int rowNumber, int columnId, int width, int height, bool)
        {
            if (rowNumber < 0 || static_cast<size_t>(rowNumber) >= m_displayedRoots.size())
            {
                return;
            }

            const auto &rootInfo = m_displayedRoots[static_cast<size_t>(rowNumber)];

            // Use different text color based on online/offline status
            const auto textColour = rootInfo.isOnline
                ? resolveThemeColour(folderOnlineTextColourId, juce::ListBox::textColourId)
                : resolveThemeColour(folderOfflineTextColourId, juce::ListBox::textColourId);
            g.setColour(textColour);
            g.setFont(dialogStyle::uiFont(13.0f));

            if (columnId == RootFolderTableColumns::Status)
            {
                const float dotSize = 8.0f;
                const float dotX = 10.0f;
                const float dotY = (static_cast<float>(height) - dotSize) * 0.5f;

                g.setColour(rootInfo.isOnline ? juce::Colour::fromRGB(76, 187, 102) : resolveThemeColour(disabledForegroundColourId, juce::ListBox::textColourId));
                g.fillEllipse(dotX, dotY, dotSize, dotSize);

                g.setColour(textColour);
                g.drawText(rootInfo.isOnline ? "Online" : "Offline", 24, 0, width - 28, height, juce::Justification::centredLeft, true);
            }
            else if (columnId == RootFolderTableColumns::Path)
            {
                g.drawText(jucePathFromFs(rootInfo.path), 6, 0, width - 12, height, juce::Justification::centredLeft, true);
            }
            else if (columnId == RootFolderTableColumns::FileCount)
            {
                const auto fileCountStr = std::format("{:L}", rootInfo.folderInfo.trackCount);
                g.drawText(fileCountStr, 6, 0, width - 12, height, juce::Justification::centredRight, true);
            }
            else if (columnId == RootFolderTableColumns::Change)
            {
                if (const auto it = m_scanDeltas.find(rootInfo.id); it != m_scanDeltas.end())
                {
                    const auto delta = it->second;
                    juce::String deltaStr;
                    if (delta > 0)
                    {
                        deltaStr = juce::String{std::format("+{:L}", delta)};
                        g.setColour(juce::Colour::fromRGB(76, 187, 102));
                    }
                    else if (delta < 0)
                    {
                        deltaStr = juce::String{std::format("{:L}", delta)};
                        g.setColour(juce::Colour::fromRGB(224, 108, 117));
                    }
                    else
                    {
                        deltaStr = "0";
                        g.setColour(resolveThemeColour(disabledForegroundColourId, juce::ListBox::textColourId));
                    }
                    g.drawText(deltaStr, 6, 0, width - 12, height, juce::Justification::centredRight, true);
                }
            }
            else if (columnId == RootFolderTableColumns::LastScanned)
            {
                juce::String lastScannedStr = "Never";
                if (rootInfo.lastScanned.has_value())
                {
                    const auto time = std::chrono::system_clock::to_time_t(rootInfo.lastScanned.value());
                    std::tm localTm{};
#ifdef _MSC_VER
                    const bool ok = localtime_s(&localTm, &time) == 0;
#else
                    const bool ok = localtime_r(&time, &localTm) != nullptr;
#endif
                    if (ok)
                    {
                        char buffer[100];
                        std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &localTm);
                        lastScannedStr = buffer;
                    }
                    else
                    {
                        lastScannedStr = "Invalid Date";
                    }
                }
                g.drawText(lastScannedStr, 6, 0, width - 12, height, juce::Justification::centredLeft, true);
            }
        }

        void LibraryRootsComponent::sortOrderChanged(int newSortColumnId, bool isForwards)
        {
            if (newSortColumnId == RootFolderTableColumns::Path)
            {
                std::sort(m_displayedRoots.begin(),
                    m_displayedRoots.end(),
                    [isForwards](const auto &a, const auto &b)
                    {
                        if (isForwards)
                            return a.path < b.path;
                        return b.path < a.path;
                    });
            }
            else if (newSortColumnId == RootFolderTableColumns::FileCount)
            {
                std::sort(m_displayedRoots.begin(),
                    m_displayedRoots.end(),
                    [isForwards](const auto &a, const auto &b)
                    {
                        
                        if (isForwards)
                            return a.folderInfo.trackCount < b.folderInfo.trackCount;
                        return b.folderInfo.trackCount < a.folderInfo.trackCount;
                    });
            }
            else if (newSortColumnId == RootFolderTableColumns::Change)
            {
                std::sort(m_displayedRoots.begin(),
                    m_displayedRoots.end(),
                    [this, isForwards](const auto &a, const auto &b)
                    {
                        const auto itA = m_scanDeltas.find(a.id);
                        const auto itB = m_scanDeltas.find(b.id);
                        const bool hasA = itA != m_scanDeltas.end();
                        const bool hasB = itB != m_scanDeltas.end();
                        if (hasA != hasB)
                        {
                            return hasA; // Scanned rows with deltas sort first
                        }
                        if (!hasA)
                        {
                            return a.path < b.path;
                        }
                        return isForwards ? (itA->second < itB->second) : (itB->second < itA->second);
                    });
            }
            else if (newSortColumnId == RootFolderTableColumns::LastScanned)
            {
                std::sort(m_displayedRoots.begin(),
                    m_displayedRoots.end(),
                    [isForwards](const auto &a, const auto &b)
                    {
                        // Treat nullopt (never scanned) as the earliest possible time
                        const auto aTime = a.lastScanned.value_or(std::chrono::system_clock::time_point::min());
                        const auto bTime = b.lastScanned.value_or(std::chrono::system_clock::time_point::min());
                        if (isForwards)
                            return aTime < bTime;
                        return bTime < aTime;
                    });
            }
            m_rootFoldersTable.updateContent();
        }

        void LibraryRootsComponent::selectedRowsChanged(int)
        {
            const int numSelected = m_rootFoldersTable.getNumSelectedRows();
            m_removeRootButton.setEnabled(numSelected > 0);
            m_scanButton.setEnabled(numSelected > 0);
            m_relocateRootButton.setEnabled(numSelected == 1);
            repaint();
        }

        void LibraryRootsComponent::relocateSelectedRoot()
        {
            // This is still a complex operation that needs to be designed.
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::InfoIcon, "Not Implemented", "Relocate functionality is not yet implemented.");
        }

        void LibraryRootsComponent::scanSelectedRoots()
        {
            auto selectedRows = m_rootFoldersTable.getSelectedRows();
            if (selectedRows.isEmpty())
            {
                juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::InfoIcon, "No Selection", "Please select one or more library roots to scan.");
                return;
            }

            std::vector<FolderId> idsToScan;
            std::vector<LibraryRootId> rootIdsToScan;
            std::unordered_map<LibraryRootId, int64_t> preScanCounts;
            auto &folderDb = m_db.getFolderDatabase();

            // FIXED: Correctly iterate over juce::SparseSet
            for (int i = 0; i < selectedRows.size(); ++i)
            {
                const int row = selectedRows[i];
                if (row >= 0 && static_cast<size_t>(row) < m_displayedRoots.size())
                {
                    // Find the FolderId associated with this root path.
                    // The path is guaranteed to exist in the roots table, so findOrCreate will find it.
                    const auto &rootInfo = m_displayedRoots[static_cast<size_t>(row)];
                    FolderId id = folderDb.findOrCreateFolderByPath(libraryRootFolderPath(rootInfo.path));
                    if (id != -1)
                    {
                        idsToScan.push_back(id);
                        rootIdsToScan.push_back(rootInfo.id);
                        preScanCounts[rootInfo.id] = rootInfo.folderInfo.trackCount;
                    }
                }
            }

            if (idsToScan.empty())
                return;

            auto scannedRootIds = std::make_shared<std::unordered_set<LibraryRootId>>();

            juce::Component::SafePointer<LibraryRootsComponent> safeThis = this;
            auto onScanCompleteCallback = [safeThis, preScanCounts = std::move(preScanCounts), scannedRootIds]()
            {
                juce::MessageManager::callAsync(
                    [safeThis, preScanCounts, scannedRootIds]()
                    {
                        if (!safeThis)
                            return;
                        safeThis->loadRoots();
                        for (const auto &root : safeThis->m_displayedRoots)
                        {
                            if (scannedRootIds->contains(root.id))
                            {
                                if (const auto it = preScanCounts.find(root.id); it != preScanCounts.end())
                                {
                                    safeThis->m_scanDeltas[root.id] = root.folderInfo.trackCount - it->second;
                                }
                            }
                        }
                        safeThis->m_rootFoldersTable.repaint();
                        if (safeThis->onScanCompleted)
                        {
                            safeThis->onScanCompleted();
                        }
                    });
            };

            // Before the scan, on this thread: a failed backup must stop it from starting at all.
            if (m_backupFirstToggle.getToggleState() && !backUpBeforeScan())
            {
                return;
            }

            const bool force = m_forceRescanCheckbox.getToggleState();
            const bool shouldRemove = m_removeMissingFilesToggle.getToggleState();
            auto *task = new ScanRootsTask{std::move(idsToScan), std::move(rootIdsToScan), force, shouldRemove, onScanCompleteCallback, scannedRootIds};

            TaskDialog::launch("Scanning Library", task, TaskDialog::AutoCloseMode::NoAutoClose, 500, this);

            task->release(REFCOUNT_DEBUG_ARGS);
        }
    } // namespace ui
} // namespace jucyaudio