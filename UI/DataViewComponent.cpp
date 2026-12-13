#include <Database/Includes/INavigationNode.h>
#include <Database/Nodes/MixNode.h>
#include <Database/Nodes/AlbumsNode.h>
#include <Database/Nodes/WorkingSetNode.h>
#include <Database/TrackLibrary.h>
#include <UI/DataViewComponent.h>
#include <UI/MainComponent.h>
#include <Utils/UiUtils.h>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        using namespace database; // For convenience, we use the database namespace here

        ScalableTableListBox::ScalableTableListBox(const juce::String &name, juce::TableListBoxModel *model)
            : juce::TableListBox(name, model)
        {
            // Add the overlay as a child component
            addAndMakeVisible(m_dropOverlay);

            m_requestReorder = [this](const std::vector<int> &sourceRows, int targetRow)
            {
                if (auto *dataView = findParentComponentOfClass<DataViewComponent>())
                {
                    dataView->handleTracksReorder(sourceRows, targetRow);
                }
            };
        }

        void ScalableTableListBox::mouseWheelMove(const juce::MouseEvent &event, const juce::MouseWheelDetails &wheel)
        {
            if (event.mods.isCommandDown())
            {
                // Forward to parent for scaling
                if (auto *parent = getParentComponent())
                {
                    parent->mouseWheelMove(event.getEventRelativeTo(parent), wheel);
                }
            }
            else
            {
                // Normal scrolling
                TableListBox::mouseWheelMove(event, wheel);
            }
        }

        bool ScalableTableListBox::keyPressed(const juce::KeyPress &key)
        {
            if (isDeleteShortcut(key))
            {
                if (auto *dataView = findParentComponentOfClass<DataViewComponent>())
                {
                    if (dataView->handleDeleteShortcut())
                    {
                        return true;
                    }
                }
            }

            return TableListBox::keyPressed(key);
        }

        bool ScalableTableListBox::isDeleteShortcut(const juce::KeyPress &key)
        {
#if JUCE_MAC
            const bool deleteKey = key.getKeyCode() == juce::KeyPress::deleteKey || key.getKeyCode() == juce::KeyPress::backspaceKey;
#else
            const bool deleteKey = key.getKeyCode() == juce::KeyPress::deleteKey;
#endif
            return deleteKey && !key.getModifiers().isAnyModifierKeyDown();
        }

        bool ScalableTableListBox::isInterestedInDragSource(const SourceDetails &dragSourceDetails)
        {
            // Check if this is our mix track drag
            return dragSourceDetails.description.toString().startsWith("MixTrackDrag:");
        }

        void ScalableTableListBox::itemDragEnter(const SourceDetails &dragSourceDetails)
        {
            spdlog::info("ScalableTableListBox::itemDragEnter");
            m_dropTargetRow = -1;
            m_dropOverlay.clearDropPosition();
        }

        void ScalableTableListBox::itemDragMove(const SourceDetails &dragSourceDetails)
        {
            auto pos = dragSourceDetails.localPosition.toInt();
            // Only over the rows themselves: getRowContainingPosition checks x but not y, so just above the first row -
            // over the column header - integer division makes it row 0, and the viewport's own bounds include its
            // scrollbars, where a release also found a row (#161). The visible row content is the viewport's area
            // without them.
            const auto *viewport = getViewport();
            const bool overRows =
                viewport != nullptr &&
                juce::Rectangle<int>{viewport->getX(), viewport->getY(), viewport->getMaximumVisibleWidth(), viewport->getMaximumVisibleHeight()}.contains(pos);
            auto row = overRows ? getRowContainingPosition(pos.x, pos.y) : -1;

            if (row >= 0)
            {
                // Determine if we're in the top or bottom half of the row
                auto rowPos = getRowPosition(row, true);
                auto rowHeight = getRowHeight();
                auto relativeY = pos.y - rowPos.getY();
                const bool insertAbove = relativeY < rowHeight / 2;

                // A new row, or the other half of the same one. Compared before m_insertAbove is updated: it was
                // assigned first, so crossing the middle of a row never moved the marker while the drop used the
                // new side (#121).
                if (row != m_dropTargetRow || insertAbove != m_insertAbove)
                {
                    m_dropTargetRow = row;
                    m_insertAbove = insertAbove;
                    m_dropOverlay.setDropPosition(insertAbove ? rowPos.getY() : rowPos.getBottom());
                }
            }
            else if (m_dropTargetRow >= 0)
            {
                // Over no row - the blank space below the last one. No target: the row the pointer last crossed kept
                // its marker, and a release here moved the dragged rows there (#161).
                m_dropTargetRow = -1;
                m_dropOverlay.clearDropPosition();
            }
        }

        void ScalableTableListBox::itemDragExit(const SourceDetails &dragSourceDetails)
        {
            spdlog::info("ScalableTableListBox::itemDragExit");
            m_dropTargetRow = -1;
            m_dropOverlay.clearDropPosition();
        }

        void ScalableTableListBox::itemDropped(const SourceDetails &dragSourceDetails)
        {
            // The target from where the release is, not from the last move: JUCE calls this directly on mouse-up, and
            // a release over the blank space below the last row used the row the last move had found (#161).
            itemDragMove(dragSourceDetails);
            spdlog::info("ScalableTableListBox::itemDropped at row {}", m_dropTargetRow);

            if (m_dropTargetRow >= 0)
            {
                // Extract the source row from the drag description
                auto desc = dragSourceDetails.description.toString();
                if (desc.startsWith("MixTrackDrag:"))
                {
                    // Parse comma-separated list of source rows
                    auto rowsString = desc.substring(13);
                    juce::StringArray rowStrings = juce::StringArray::fromTokens(rowsString, ",", "");
                    std::vector<int> sourceRows;

                    for (const auto &rowStr : rowStrings)
                    {
                        sourceRows.push_back(rowStr.getIntValue());
                    }

                    auto targetRow = m_dropTargetRow;

                    // Adjust target position based on insert position
                    if (!m_insertAbove)
                    {
                        targetRow++;
                    }

                    // If dropping after any source position, we need to adjust
                    // Count how many source rows are before the target
                    int sourceRowsBeforeTarget = 0;
                    for (int sourceRow : sourceRows)
                    {
                        if (sourceRow < targetRow)
                        {
                            sourceRowsBeforeTarget++;
                        }
                    }
                    targetRow -= sourceRowsBeforeTarget;

                    spdlog::info("Dropping {} rows at position {}", sourceRows.size(), targetRow);

                    // Notify the parent DataViewComponent about the drop
                    m_requestReorder(sourceRows, targetRow);
                }
            }

            m_dropTargetRow = -1;
            m_dropOverlay.clearDropPosition();
        }

        void ScalableTableListBox::resized()
        {
            TableListBox::resized();
            m_dropOverlay.setBounds(getLocalBounds());
        }

        std::string NodeScrollPositions::keyFor(const INavigationNode *node)
        {
            std::string key;
            for (auto *current = node; current != nullptr; current = current->getParent())
            {
                key = key.empty() ? current->getName() : current->getName() + "/" + key;
            }
            return key;
        }

        void NodeScrollPositions::remember(const std::string &key, juce::ListBox &list)
        {
            if (!key.empty())
            {
                m_positions[key] = list.getViewport()->getViewPositionY();
            }
        }

        void NodeScrollPositions::restore(const std::string &key, juce::ListBox &list) const
        {
            const auto it = m_positions.find(key);
            auto *viewport = list.getViewport();
            viewport->setViewPosition(viewport->getViewPositionX(), it != m_positions.end() ? it->second : 0);
        }

        DataViewComponent::DataViewComponent(MainComponent &mainComponent)
            : m_tableListBox{juce::String{}, this},
              m_mainComponent{mainComponent}
        {
            addAndMakeVisible(m_tableListBox);
            m_tableListBox.setColour(juce::ListBox::outlineColourId, juce::Colours::grey);
            m_tableListBox.setOutlineThickness(1);
            m_tableListBox.setHeaderHeight(30);
            m_tableListBox.setMultipleSelectionEnabled(true);

            // Enable mouse events for drag detection
            m_tableListBox.setInterceptsMouseClicks(true, true);
            m_tableListBox.setMouseClickGrabsKeyboardFocus(true);

            // Table will forward Ctrl+wheel events to us
            m_fontScale = juce::jlimit(MIN_FONT_SCALE,
                MAX_FONT_SCALE,
                static_cast<float>(config::theSettings.uiSettings.dataViewFontScalePercent.get()) / 100.0f);

            updateFontSize();
            // startTimer(2000);
        }

        DataViewComponent::~DataViewComponent()
        {
            // stopTimer();
        }

        void DataViewComponent::timerCallback()
        {
            // This method is called automatically by the JUCE message thread every 2 seconds.
            // if (m_currentNode)
            // {
            //     // If the current node is set, we can refresh the view.
            //     m_currentNode->refreshCache(true);
            //     m_tableListBox.updateContent();
            //     m_tableListBox.repaint();
            // }
        }
        void DataViewComponent::resized()
        {
            m_tableListBox.setBounds(getLocalBounds());
        }

        void DataViewComponent::mouseWheelMove(const juce::MouseEvent &event, const juce::MouseWheelDetails &wheel)
        {
            // Check if Ctrl (or Cmd on Mac) is held
            if (event.mods.isCommandDown())
            {
                // Adjust font scale based on wheel delta
                if (wheel.deltaY > 0)
                {
                    m_fontScale = juce::jmin(m_fontScale + FONT_SCALE_STEP, MAX_FONT_SCALE);
                }
                else if (wheel.deltaY < 0)
                {
                    m_fontScale = juce::jmax(m_fontScale - FONT_SCALE_STEP, MIN_FONT_SCALE);
                }

                spdlog::info("DataView: Font scale changed to {:.1f}x", m_fontScale);
                config::theSettings.uiSettings.dataViewFontScalePercent.set(static_cast<int>(std::round(m_fontScale * 100.0f)));

                updateFontSize();
                m_tableListBox.updateContent();
                m_tableListBox.repaint();
            }
            else
            {
                // Pass through to normal scrolling
                Component::mouseWheelMove(event, wheel);
            }
        }

        void DataViewComponent::updateFontSize()
        {
            const int baseRowHeight = 22;
            const int scaledRowHeight = static_cast<int>(baseRowHeight * m_fontScale);
            m_tableListBox.setRowHeight(scaledRowHeight);

            // Also scale the header height
            const int baseHeaderHeight = 30;
            const int scaledHeaderHeight = static_cast<int>(baseHeaderHeight * m_fontScale);
            m_tableListBox.setHeaderHeight(scaledHeaderHeight);
        }

        void DataViewComponent::setCurrentNode(INavigationNode *node, bool refresh)
        {
            const auto start{std::chrono::high_resolution_clock::now()};
            if ((m_currentNode == node) && !refresh)
            {
                return;
            }

            // A refresh of the same node keeps where it is; another node opens where it was last left (#81).
            const bool otherNode{m_currentNode != node};
            if (otherNode)
            {
                m_scrollPositions.remember(m_currentScrollKey, m_tableListBox);
                m_currentScrollKey = NodeScrollPositions::keyFor(node);
            }

            m_currentNode = node;
            m_currentDataColumns.clear();

            if (m_currentNode)
            {
                updateTableColumns();
            }
            else
            {
                m_tableListBox.getHeader().removeAllColumns();
            }

            // Clear selection when switching to a different node
            m_tableListBox.deselectAllRows();

            m_tableListBox.updateContent();
            if (otherNode)
            {
                m_scrollPositions.restore(m_currentScrollKey, m_tableListBox);
            }
            const auto end{std::chrono::high_resolution_clock::now()};
            const auto duration{std::chrono::duration_cast<std::chrono::milliseconds>(end - start)};
            spdlog::info("DataViewComponent::setCurrentNode took {} ms", duration.count());
        }

        void refreshRows(INavigationNode *node, juce::TableListBox &list, bool flushNodeCache, SelectionOnRefresh selection)
        {
            if (flushNodeCache && node != nullptr)
            {
                // updateContent() re-reads the row count and repaints, but the node is still holding the
                // rows it fetched when it was selected. Anything changed in the database underneath it -
                // is_missing after a library scan, say - would otherwise stay invisible until the user
                // navigated away and back. Only the callers that know the data moved ask for this: the
                // rest refresh on every keystroke of a filter, and re-querying there would be felt.
                node->refreshCache(true);
            }
            if (selection == SelectionOnRefresh::Drop)
            {
                list.deselectAllRows();
            }
            list.updateContent();
        }

        void DataViewComponent::refreshView(bool flushNodeCache, SelectionOnRefresh selection)
        {
            // Whatever made the view refresh may have changed its totals; the status line recomputes them next
            // time instead of reusing what it held (#94).
            m_mainComponent.invalidateViewTotals();
            refreshRows(m_currentNode, m_tableListBox, flushNodeCache, selection);
        }

        void DataViewComponent::updateTableColumns()
        {
            m_tableListBox.getHeader().removeAllColumns();
            if (columns::get(m_currentNode, m_currentDataColumns))
            {
                int columnIdCounter = 1;
                for (const auto &dataColumn : m_currentDataColumns)
                {
                    int width = dataColumn.column->defaultWidth > 0 ? dataColumn.column->defaultWidth : 100;

                    juce::TableHeaderComponent::ColumnPropertyFlags columnFlags = static_cast<juce::TableHeaderComponent::ColumnPropertyFlags>(
                        juce::TableHeaderComponent::visible | juce::TableHeaderComponent::resizable | juce::TableHeaderComponent::sortable);

                    // the columnID here is a) one-based, not zero-based, and b) it really is not what *we* mean with our column index
                    m_tableListBox.getHeader().addColumn(dataColumn.column->name, columnIdCounter++, width, 50, -1, columnFlags);
                }

                // Apply saved sort order if available
                const auto savedSortOrder = m_currentNode->getCurrentSortOrder();
                if (!savedSortOrder.empty())
                {
                    // Find the column index for the first sort order
                    const auto &firstSort = savedSortOrder[0];
                    for (size_t i = 0; i < m_currentDataColumns.size(); ++i)
                    {
                        if (m_currentDataColumns[i].column->sqlId == firstSort.columnName)
                        {
                            // Column IDs are 1-based
                            const int columnId = static_cast<int>(i) + 1;
                            // JUCE uses 'isForwards' which means ascending when true
                            const bool isForwards = !firstSort.descending;
                            m_tableListBox.getHeader().setSortColumnId(columnId, isForwards);
                            spdlog::info("Applied saved sort order: column '{}' {} (descending={}, isForwards={})",
                                firstSort.columnName,
                                firstSort.descending ? "descending" : "ascending",
                                firstSort.descending,
                                isForwards);
                            break;
                        }
                    }
                }
            }
            m_tableListBox.getHeader().reSortTable();
        }

        int DataViewComponent::getNumRows()
        {
            if (!m_currentNode)
            {
                return 0;
            }
            int64_t count = 0;
            if (m_currentNode->getNumberOfRows(count))
            {
                return static_cast<int>(count);
            }
            return 0;
        }

        std::vector<RowIndex_t> DataViewComponent::getSelectedRowIndices() const
        {
            std::vector<RowIndex_t> result;
            if (m_currentNode)
            {
                const auto selectedRows = m_tableListBox.getSelectedRows();

                for (int i = 0; i < selectedRows.getNumRanges(); ++i)
                {
                    const auto range = selectedRows.getRange(i);
                    for (int row = range.getStart(); row < range.getEnd(); ++row)
                    {
                        result.push_back(static_cast<RowIndex_t>(row));
                    }
                }
            }
            return result;
        }

        bool DataViewComponent::getSelectionStats(database::AggregateStats& outStats) const
        {
            outStats.reset();

            if (!m_currentNode)
                return false;

            const auto selectedRows = getSelectedRowIndices();
            if (selectedRows.empty())
                return false;

            // Use the public API to get track information
            const auto trackResult = m_currentNode->getTrackInfosForOperation(selectedRows);

            for (const auto& trackInfo : trackResult.trackInfos)
            {
                outStats.totalTracks++;
                outStats.totalBytes += trackInfo.filesize_bytes;
                outStats.totalDurationMs += trackInfo.duration.count();
            }

            return outStats.totalTracks > 0;
        }

        bool DataViewComponent::getAlbumSelectionStats(database::AlbumAggregateStats& outStats) const
        {
            outStats.reset();

            if (!m_currentNode)
                return false;

            const auto selectedRows = getSelectedRowIndices();
            if (selectedRows.empty())
                return false;

            // Check if current node is an AlbumsNode
            auto* albumsNode = dynamic_cast<database::AlbumsNode*>(m_currentNode);
            if (!albumsNode)
                return false;

            // Aggregate from selected albums
            for (const auto rowIndex : selectedRows)
            {
                if (const auto* albumInfo = albumsNode->getAlbumInfoForRow(rowIndex))
                {
                    outStats.totalAlbums++;
                    outStats.totalTracks += albumInfo->trackCount;
                    outStats.totalDurationMs += albumInfo->totalDuration.count();
                }
            }

            return outStats.totalAlbums > 0;
        }

        bool DataViewComponent::isPlayingRow(const INavigationNode &node, RowIndex_t row, TrackId playingTrackId)
        {
            // The row's track id, not getTrackInfosForOperation. That copied a TrackInfo for every
            // painted row while something played, and for a folder row in a folder view it loaded every
            // track under that folder from the database, on the message thread, on every repaint (#94).
            // It also lit up a folder whose first track was the one playing. A row that is not a track is
            // not the playing track.
            if (playingTrackId < 0)
            {
                return false;
            }
            return node.getTrackIdForRow(row) == playingTrackId;
        }

        void DataViewComponent::paintRowBackground(
            juce::Graphics &g, int rowNumber, [[maybe_unused]] int width, [[maybe_unused]] int height, bool rowIsSelected)
        {
            auto &lf = getLookAndFeel();

            const bool isPlayingTrack = m_currentNode != nullptr && isPlayingRow(*m_currentNode, static_cast<RowIndex_t>(rowNumber), m_playingTrackId);

            if (rowIsSelected)
            {
                // TableListBox DOES have selectedItemBackgroundColourId
                g.fillAll(lf.findColour(juce::PopupMenu::highlightedBackgroundColourId));
            }
            else if (isPlayingTrack)
            {
                // Highlight the currently playing track with a subtle accent color
                juce::Colour playingColour = juce::Colour(0x30, 0x80, 0x30).withAlpha(0.3f);  // Subtle green tint
                g.fillAll(playingColour);
            }
            else
            {
                // For alternating row colours in TableListBox, we need to define them or use L&F general colors.
                // ListBox itself (as per your pasted header) doesn't have odd/even.
                // Let's use a subtle difference from the main ListBox background for odd rows.
                if (rowNumber % 2)
                {
                    // Example: A slightly darker shade of the ListBox background
                    // This is a common way to do it manually if the component doesn't offer it.
                    juce::Colour alternateRowColour = lf.findColour(juce::ListBox::backgroundColourId).interpolatedWith(juce::Colours::black, 0.03f);
                    g.fillAll(alternateRowColour);
                }
                else
                {
                    // For even rows (or if not doing alternating), use the standard background.
                    g.fillAll(lf.findColour(juce::ListBox::backgroundColourId));
                }
            }

            // Draw a small "now playing" indicator on the left edge if this is the playing track
            if (isPlayingTrack)
            {
                g.setColour(juce::Colour(0x40, 0xC0, 0x40));  // Brighter green for the indicator
                g.fillRect(0, 0, 3, height);  // 3-pixel wide bar on the left
            }
        }

        void DataViewComponent::paintCell(juce::Graphics &g, int rowNumber, int columnId, int width, int height, bool rowIsSelected)
        {
            //  columns are 1-based in the TableListBoxModel, so we need to adjust
            const int dataColumnIndex = columnId - 1;

            // it must be a column index in our lookup table
            if (dataColumnIndex < 0 || static_cast<size_t>(dataColumnIndex) >= m_currentDataColumns.size())
            {
                g.setColour(juce::Colours::orange);
                g.drawText("Col?", 2, 0, width - 4, height, juce::Justification::centredLeft, true);
                return;
            }

            // Use the new Node-Centric Command Architecture
            const auto &columnDef = m_currentDataColumns[dataColumnIndex];
                         const auto renderInfo = m_currentNode->getCellRenderInfo(rowNumber, columnDef.column->index);

            auto &lf = getLookAndFeel();
            
            // Set color based on render state and selection
            if (rowIsSelected)
            {
                // Use the PopupMenu's highlighted text color for selected items
                g.setColour(lf.findColour(juce::PopupMenu::highlightedTextColourId));
            }
            else
            {
                // Map RenderState to actual colors via theme
                switch (renderInfo.state)
                {
                    case RenderState::Accent:
                        g.setColour(juce::Colour(0xFFF96E00)); // Orange for important items
                        break;
                    case RenderState::Subdued:
                        g.setColour(lf.findColour(juce::ListBox::textColourId).withAlpha(0.7f));
                        break;
                    case RenderState::Inactive:
                        g.setColour(juce::Colours::grey);
                        break;
                    default: // RenderState::Normal
                        g.setColour(lf.findColour(juce::ListBox::textColourId));
                        break;
                }
            }

            juce::Justification justification = juce::Justification::centredLeft;
            // Corrected: ColumnAlignment is now known via 'using' directive
            if (columnDef.column->alignment == ColumnAlignment::Center)
                justification = juce::Justification::centred;
            else if (columnDef.column->alignment == ColumnAlignment::Right)
                justification = juce::Justification::centredRight;

            // Use the scaled font size, with bold for accent items
            const float baseFontSize = 14.0f;
            auto font = juce::Font{juce::FontOptions{}.withHeight(baseFontSize * m_fontScale)};
            if (renderInfo.state == RenderState::Accent && !rowIsSelected)
            {
                font = font.boldened();
            }
            g.setFont(font);
            g.drawText(renderInfo.text, 2, 0, width - 4, height, justification, true);
            // const auto end{std::chrono::high_resolution_clock::now()};
            //  const auto duration{std::chrono::duration_cast<std::chrono::microseconds>(end - start)};
            //  if (duration.count() > 100)
            //      spdlog::info("DataViewComponent::paintCell for row {} took {} us", rowNumber, duration.count());
        }

        void DataViewComponent::sortOrderChanged(int newSortColumnId, bool isForwards)
        {
            const int dataColumnIndex = newSortColumnId - 1;

            if (dataColumnIndex >= 0 && static_cast<size_t>(dataColumnIndex) < m_currentDataColumns.size())
            {
                const auto &columnToSortBy = m_currentDataColumns[dataColumnIndex];
                std::vector<SortOrderInfo> sortOrders;
                // isForwards=true means ascending, descending=false
                sortOrders.emplace_back(SortOrderInfo{columnToSortBy.column->sqlId, !isForwards});

                if (m_currentNode->setSortOrder(sortOrders))
                {
                    refreshView();
                }
            }
        }

        int DataViewComponent::getColumnAutoSizeWidth(int columnId)
        {
            const int dataColumnIndex = columnId - 1;
            if (dataColumnIndex < 0 || static_cast<size_t>(dataColumnIndex) >= m_currentDataColumns.size())
            {
                return 100;
            }
            const auto &dataColumn = *(m_currentDataColumns[dataColumnIndex].column);
            return dataColumn.defaultWidth > 0 ? dataColumn.defaultWidth : 100;
        }

        juce::String DataViewComponent::getRowsAsTable(const std::vector<RowIndex_t> &rows)
        {
            if (m_currentNode == nullptr)
                return {};

            // Resolve the columns currently visible, in the header's display order (so the copy
            // matches exactly what the user sees, respecting any show/hide/reorder).
            auto &header = m_tableListBox.getHeader();
            struct VisibleColumn
            {
                juce::String name;
                ColumnIndex_t index;
            };
            std::vector<VisibleColumn> cols;
            juce::StringArray headerCells;
            for (int i = 0; i < header.getNumColumns(true); ++i)
            {
                const int columnId = header.getColumnIdOfIndex(i, true);
                const int dataColumnIndex = columnId - 1;
                if (dataColumnIndex < 0 || static_cast<size_t>(dataColumnIndex) >= m_currentDataColumns.size())
                    continue;
                const auto *col = m_currentDataColumns[dataColumnIndex].column;
                headerCells.add(juce::String(col->name));
                cols.push_back({juce::String(col->name), col->index});
            }

            juce::String out{headerCells.joinIntoString("\t")};
            out << '\n';
            for (const auto row : rows)
            {
                juce::StringArray cells;
                for (const auto &col : cols)
                {
                    cells.add(juce::String(m_currentNode->getCellRenderInfo(row, col.index).text));
                }
                out << cells.joinIntoString("\t") << '\n';
            }
            return out;
        }

        void DataViewComponent::cellClicked(int rowNumber, [[maybe_unused]] int columnId, const juce::MouseEvent &e)
        {
            spdlog::info("DataViewComponent::cellClicked - row: {}, column: {}, position: ({}, {})", rowNumber, columnId, e.position.x, e.position.y);

            if (e.mods.isRightButtonDown())
            {
                const auto &availableActions{m_currentNode->getRowActions(static_cast<RowIndex_t>(rowNumber))};
                const auto action{showDataActionPopup(availableActions, m_currentNode, getLastKnownMainViewType())};
                if (action != DataAction::None && m_onRowActionRequested)
                {
                    m_onRowActionRequested(static_cast<RowIndex_t>(rowNumber), action, e.getScreenPosition());
                }
            }
        }

        void DataViewComponent::cellDoubleClicked(int rowNumber, [[maybe_unused]] int columnId, [[maybe_unused]] const juce::MouseEvent &e)
        {
            // Use the new Node-Centric Command Architecture
            auto result = m_currentNode->onRowActivated(static_cast<RowIndex_t>(rowNumber));
            
            switch (result.type)
            {
                case RowActivationResultType::NavigateToNode:
                    if (result.newNode)
                    {
                        // MainComponent takes the reference onRowActivated returned (handleNodeSelection), as it
                        // does from showTrackInLibrary. Releasing it here as well could free the node it now shows:
                        // ".." returns the parent, whose other owner may be the child navigated away from (#188).
                        m_mainComponent.navigateToNode(result.newNode);
                    }
                    break;
                    
                case RowActivationResultType::NavigateToFolder:
                    if (result.targetFolderId >= 0)
                    {
                        // Tell MainComponent to navigate to the folder
                        m_mainComponent.navigateToFolder(result.targetFolderId);
                    }
                    break;
                    
                case RowActivationResultType::PlayTrack:
                    // Double-click should play the selected track, not the whole view.
                    m_mainComponent.playDataRow(static_cast<RowIndex_t>(rowNumber));
                    break;

                case RowActivationResultType::CheckTrackFile:
                    // The node says this track is flagged missing. Look again rather than trying to play
                    // it - the row is only that one row, not the whole selection, because the double
                    // click named it specifically.
                    if (m_currentNode != nullptr)
                    {
                        auto trackResult = m_currentNode->getTrackInfosForOperation({static_cast<RowIndex_t>(rowNumber)});
                        if (!trackResult.trackInfos.empty())
                        {
                            m_mainComponent.checkFilesForTracks(std::move(trackResult.trackInfos));
                        }
                    }
                    break;

                case RowActivationResultType::NoAction:
                default:
                    // Nothing to do
                    break;
            }
        }

        void DataViewComponent::selectedRowsChanged([[maybe_unused]] int lastRowSelected)
        {
            // Only the selection changed: the view's totals are reused (#94).
            m_mainComponent.updateSelectionStatus();
        }

        bool DataViewComponent::handleDeleteShortcut()
        {
            if (m_currentNode == nullptr || m_onRowActionRequested == nullptr)
            {
                return false;
            }

            const auto selectedRows = getSelectedRowIndices();
            if (selectedRows.empty())
            {
                return false;
            }

            const auto action = (dynamic_cast<database::MixNode *>(m_currentNode) != nullptr
                    || dynamic_cast<database::WorkingSetNode *>(m_currentNode) != nullptr)
                ? DataAction::RemoveTracks
                : DataAction::DeleteTracksFromLibrary;

            m_onRowActionRequested(selectedRows.front(), action, {});
            return true;
        }

        juce::var DataViewComponent::getDragSourceDescription(const juce::SparseSet<int> &selectedRows)
        {
            spdlog::info("DataViewComponent::getDragSourceDescription called with {} selected rows", selectedRows.size());

            // Check if we're in the right context for drag & drop
            bool inMixView = m_mainComponent.isTrackEditorInMixView();
            spdlog::info("isTrackEditorInMixView returned: {}", inMixView);

            if (!inMixView)
            {
                spdlog::info("Not in mix track editor view, returning empty drag description");
                return {};
            }

            // Create a description containing all selected rows
            if (selectedRows.size() > 0)
            {
                juce::StringArray rowStrings;
                for (int i = 0; i < selectedRows.size(); ++i)
                {
                    rowStrings.add(juce::String(selectedRows[i]));
                }

                auto description = juce::String("MixTrackDrag:") + rowStrings.joinIntoString(",");
                spdlog::info("Creating drag description: {}", description.toStdString());
                return description;
            }

            return {};
        }

        void DataViewComponent::handleTrackReorder(int sourceRow, int targetRow)
        {
            handleTracksReorder({sourceRow}, targetRow);
        }

        void DataViewComponent::handleTracksReorder(const std::vector<int> &sourceRows, int targetRow)
        {
            spdlog::info("DataViewComponent::handleTracksReorder - moving {} rows to position {}", sourceRows.size(), targetRow);

            // Check if we have a current node and if it's a MixNode
            if (!m_currentNode)
            {
                spdlog::error("No current node set");
                return;
            }

            // Try to cast to MixNode
            if (auto *mixNode = dynamic_cast<MixNode *>(m_currentNode))
            {
                // Get the MixProjectLoader
                auto &mixProjectLoader = const_cast<audio::MixProjectLoader &>(mixNode->getMixProjectLoader());

                // The dragged rows themselves, by row index. Passing their track ids moved the first
                // occurrence of each, whichever one was dragged, in a mix that holds a track twice (#111).
                if (mixProjectLoader.moveRows(sourceRows, targetRow))
                {
                    spdlog::info("Tracks reorder successful, saving to database");

                    // Save the changes to the database
                    if (mixProjectLoader.saveMix(theTrackLibrary.getMixManager()))
                    {
                        spdlog::info("Mix saved successfully");

                        // Refresh the view to show the new order
                        m_currentNode->refreshCache(true);
                        refreshView();
                    }
                    else
                    {
                        spdlog::error("Failed to save mix to database");

                        // The reorder happened in the loader's own rows and the database did not
                        // take it, so the loader is now describing an order nobody else has.
                        // Re-reading puts it back to what is stored, and brings whatever is
                        // showing those rows with it.
                        m_currentNode->refreshCache(true);
                        refreshView();
                    }
                }
                else
                {
                    spdlog::error("Failed to reorder tracks");

                    // moveRows refuses before it changes anything, so the loader still holds the stored
                    // order. Re-read anyway, as after a failed save: the database says what the order is.
                    m_currentNode->refreshCache(true);
                    refreshView();
                }
            }
            else
            {
                spdlog::error("Current node is not a MixNode");
            }
        }

        void DataViewComponent::setPlayingTrackId(TrackId trackId)
        {
            if (m_playingTrackId != trackId)
            {
                m_playingTrackId = trackId;
                m_tableListBox.repaint();  // Repaint to show/update the highlight

                // Scroll to make the playing track visible
                if (trackId >= 0)
                    selectTrackById(trackId, true, false);
            }
        }

        bool DataViewComponent::selectTrackById(TrackId trackId, bool shouldScrollToRow, bool shouldSelectRow)
        {
            if (trackId < 0 || m_currentNode == nullptr)
            {
                return false;
            }

            // The node says where the track is. This used to ask the node for the tracks of every row in
            // turn: a TrackInfo copy per row, every track under a folder for a folder row, and on a paged
            // view one query per page - on each track that starts playing (#143).
            const auto found = m_currentNode->getRowForTrackId(trackId);
            if (!found || *found >= static_cast<RowIndex_t>(m_tableListBox.getNumRows()))
            {
                return false;
            }

            const int row = static_cast<int>(*found);
            if (shouldSelectRow)
                m_tableListBox.selectRow(row);
            if (shouldScrollToRow)
                m_tableListBox.scrollToEnsureRowIsOnscreen(row);
            return true;
        }

        void DataViewComponent::clearPlayingTrack()
        {
            if (m_playingTrackId >= 0)
            {
                m_playingTrackId = -1;
                m_tableListBox.repaint();
            }
        }

    } // namespace ui
} // namespace jucyaudio
