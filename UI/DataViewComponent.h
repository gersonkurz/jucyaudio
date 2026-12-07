#pragma once

#include <Database/Includes/Constants.h>
#include <Database/Includes/INavigationNode.h>
#include <Database/Includes/TrackInfo.h>
#include <UI/DynamicColumnManager.h>
#include <juce_graphics/juce_graphics.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <string>
#include <unordered_map>

namespace jucyaudio
{
    namespace ui
    {
        using namespace database;
        // Forward declaration
        class MainComponent;

        // Alias for the row action callback function type
        using RowActionCallback = std::function<void(RowIndex_t rowNumber, DataAction action, const juce::Point<int> &screenPosition)>;

        /// @brief Where each node's list was scrolled to when the user left it, for this session only (#81).
        ///
        /// Keyed by the node's name path ("Working Sets/Electronix"), not by its unique id: folder and library
        /// nodes are re-created when the tree is rebuilt and take a fresh id each time. Renaming a node forgets
        /// its position, and two siblings with the same name share one.
        class NodeScrollPositions
        {
        public:
            static std::string keyFor(const INavigationNode *node);

            /// @brief Records where `list` is scrolled to, under `key`. Call before the list shows another node.
            void remember(const std::string &key, juce::ListBox &list);

            /// @brief Scrolls `list` to the position remembered under `key`, or to the top. Call after
            /// updateContent(), so the list already has the new node's rows; a position past its end is clamped.
            void restore(const std::string &key, juce::ListBox &list) const;

        private:
            std::unordered_map<std::string, int> m_positions;
        };

        /// What a refresh of the data view does with the selection.
        enum class SelectionOnRefresh
        {
            /// The rows may have moved, and the list keeps its selection by row index: the same indexes would
            /// select other tracks or folders, which the next Delete acts on. Cleared (#186).
            Drop,
            /// The caller knows the selected indexes still mean what the user selected, or needs them as they are.
            Keep
        };

        /// @brief The rows part of DataViewComponent::refreshView: flush the node if asked, drop the selection unless
        /// told to keep it, and have the list read its rows again. A free function so the self test can run it
        /// against a TableListBox without a MainComponent.
        void refreshRows(INavigationNode *node, juce::TableListBox &list, bool flushNodeCache, SelectionOnRefresh selection);

        // Drop indicator overlay component
        class DropIndicatorOverlay : public juce::Component
        {
        public:
            DropIndicatorOverlay()
            {
                setInterceptsMouseClicks(false, false);
            }

            void setDropPosition(int y)
            {
                m_dropY = y;
                repaint();
            }

            void clearDropPosition()
            {
                m_dropY = -1;
                repaint();
            }

            /// @brief Where the marker is drawn, or -1 when there is none.
            int getDropPosition() const
            {
                return m_dropY;
            }

            void paint(juce::Graphics &g) override
            {
                if (m_dropY >= 0)
                {
                    // Draw a thick line to indicate drop position
                    g.setColour(juce::Colours::orange);
                    g.fillRect(0.0f, float(m_dropY - 2), float(getWidth()), 4.0f);

                    // Draw small triangles at the ends
                    juce::Path triangle;
                    triangle.addTriangle(0.0f, float(m_dropY), 8.0f, float(m_dropY - 4), 8.0f, float(m_dropY + 4));
                    g.fillPath(triangle);

                    triangle.clear();
                    triangle.addTriangle(
                        float(getWidth()), float(m_dropY), float(getWidth() - 8), float(m_dropY - 4), float(getWidth() - 8), float(m_dropY + 4));
                    g.fillPath(triangle);
                }
            }

        private:
            int m_dropY{-1};
        };

        struct ScalableTableListBoxTestAccess;

        // Custom TableListBox that forwards Ctrl+wheel events to parent
        class ScalableTableListBox : public juce::TableListBox, public juce::DragAndDropTarget
        {
        public:
            ScalableTableListBox(const juce::String &name, juce::TableListBoxModel *model);

            void mouseWheelMove(const juce::MouseEvent &event, const juce::MouseWheelDetails &wheel) override;
            void resized() override;
            bool keyPressed(const juce::KeyPress &key) override;
            // Whether `key` asks to delete the selected rows: Delete, and on macOS also Backspace, the key labelled
            // delete there. On Windows Backspace is the key that edits text, so it never offers to delete files.
            static bool isDeleteShortcut(const juce::KeyPress &key);

            // DragAndDropTarget overrides
            bool isInterestedInDragSource(const SourceDetails &dragSourceDetails) override;
            void itemDragEnter(const SourceDetails &dragSourceDetails) override;
            void itemDragMove(const SourceDetails &dragSourceDetails) override;
            void itemDragExit(const SourceDetails &dragSourceDetails) override;
            void itemDropped(const SourceDetails &dragSourceDetails) override;

            DropIndicatorOverlay &getDropOverlay()
            {
                return m_dropOverlay;
            }

        private:
            friend struct ScalableTableListBoxTestAccess;

            int m_dropTargetRow{-1};
            bool m_insertAbove{true};
            DropIndicatorOverlay m_dropOverlay;

            /// @brief Applies a drop: the parent DataViewComponent's handleTracksReorder in the app. The self test
            ///        replaces it to see which drops ask for a reorder - the real one needs a MainComponent.
            std::function<void(const std::vector<int> &, int)> m_requestReorder;
        };

        class DataViewComponent : public juce::Component, public juce::DragAndDropContainer, private juce::TableListBoxModel, private juce::Timer
        {
        public:
            explicit DataViewComponent(MainComponent &mainComponent);
            ~DataViewComponent() override;

            void resized() override;
            void mouseWheelMove(const juce::MouseEvent &event, const juce::MouseWheelDetails &wheel) override;

            void setCurrentNode(INavigationNode *node, bool refresh = false);
            auto getCurrentNode() const
            {
                return m_currentNode;
            }
            /// @brief Repaint the table.
            /// @param flushNodeCache Also discard the node's cached rows and re-query them. Needed after
            ///        something outside the view changed the database - a library scan, say. Defaults to
            ///        false because most callers are only reacting to a selection or filter change.
            /// @param selection Dropped by default: whatever made the view refresh may have moved its rows.
            void refreshView(bool flushNodeCache = false, SelectionOnRefresh selection = SelectionOnRefresh::Drop);

            // Callback for row actions
            RowActionCallback m_onRowActionRequested;

            auto getNumSelectedRows() const
            {
                return m_tableListBox.getNumSelectedRows();
            }

            std::vector<RowIndex_t> getSelectedRowIndices() const;

            // Build a tab-separated table (header + one line per row) of the columns currently
            // shown, in their on-screen order, using the same cell text the table renders.
            juce::String getRowsAsTable(const std::vector<RowIndex_t> &rows);

            // Get aggregate statistics for currently selected rows
            bool getSelectionStats(database::AggregateStats& outStats) const;

            // Get album aggregate statistics for currently selected rows (when in Albums view)
            bool getAlbumSelectionStats(database::AlbumAggregateStats& outStats) const;

            // Handle track reordering from drag & drop
            void handleTrackReorder(int sourceRow, int targetRow);
            void handleTracksReorder(const std::vector<int> &sourceRows, int targetRow);
            bool handleDeleteShortcut();

            // Public access methods for media key support
            int getTotalRowCount()
            {
                return getNumRows();
            }
            void selectSingleRow(int rowIndex)
            {
                m_tableListBox.selectRow(rowIndex);
            }
            void clearSelection()
            {
                m_tableListBox.deselectAllRows();
            }
            bool selectTrackById(TrackId trackId, bool shouldScrollToRow = true, bool shouldSelectRow = true);

            // Now playing highlight
            void setPlayingTrackId(TrackId trackId);
            void clearPlayingTrack();
            TrackId getPlayingTrackId() const { return m_playingTrackId; }

            /// @brief Whether a row of a node shows the track that is playing. Called for every painted row.
            ///
            /// Asks the node for the row's track id only, never for its tracks: see the definition.
            static bool isPlayingRow(const INavigationNode &node, RowIndex_t row, TrackId playingTrackId);

        private:
            // --- juce::Timer overrides ---
            void timerCallback() override;

            // --- juce::TableListBoxModel overrides ---
            int getNumRows() override;
            void paintRowBackground(juce::Graphics &g, int rowNumber, int width, int height, bool rowIsSelected) override;
            void paintCell(juce::Graphics &g, int rowNumber, int columnId, int width, int height, bool rowIsSelected) override;

            // Corrected signature for sortOrderChanged: columnId is 1-based.
            void sortOrderChanged(int newSortColumnId, bool isForwards) override;

            int getColumnAutoSizeWidth(int columnId) override; // columnId is 1-based index
            void cellClicked(int rowNumber, int columnId, const juce::MouseEvent &e) override;
            void cellDoubleClicked(int rowNumber, int columnId, const juce::MouseEvent &e) override;

            // Drag & drop support
            juce::var getDragSourceDescription(const juce::SparseSet<int> &selectedRows) override;
            void selectedRowsChanged(int lastRowSelected) override;

            void updateTableColumns();

            ScalableTableListBox m_tableListBox;
            MainComponent &m_mainComponent;
            INavigationNode *m_currentNode{nullptr};
            std::vector<DataColumnWithIndex> m_currentDataColumns;

            // The current node's key, taken when it became current: by the time the next node is set, the
            // caller may already have released this one, so its position is filed under a key read earlier.
            std::string m_currentScrollKey;
            NodeScrollPositions m_scrollPositions;

            // Font size management
            float m_fontScale{1.0f};
            static constexpr float MIN_FONT_SCALE = 0.5f;
            static constexpr float MAX_FONT_SCALE = 2.0f;
            static constexpr float FONT_SCALE_STEP = 0.1f;
            void updateFontSize();

            // Now playing track (for highlight)
            TrackId m_playingTrackId{-1};

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DataViewComponent)
        };

    } // namespace ui
} // namespace jucyaudio
