#include <Database/Includes/INavigationNode.h>
#include <Database/Nodes/RootNode.h>
#include <Database/Nodes/VirtualFolderNode.h>
#include <Database/Nodes/VirtualFoldersOverview.h>
#include <UI/CustomColourIds.h>
#include <UI/DialogStyle.h>
#include <UI/MainComponent.h>
#include <UI/NavigationPanelComponent.h>
#include <Utils/AssortedUtils.h>
#include <Utils/UiUtils.h>
#include <spdlog/spdlog.h>
#include <typeinfo>

namespace jucyaudio
{
    namespace ui
    {
        using namespace database;

        namespace
        {
            // The same node, or a node for the same item: same type and unique id. Folder nodes are made anew each
            // time a branch is expanded, with the folder id as their unique id; other nodes' ids are per instance.
            bool isSameItem(const INavigationNode *a, const INavigationNode *b)
            {
                return a == b || (a && b && typeid(*a) == typeid(*b) && a->getUniqueId() == b->getUniqueId());
            }
        } // namespace

        NavTreeViewItem::NavTreeViewItem(INavigationNode *node, NavigationPanelComponent &owner)
            : m_node{node},
              m_ownerPanel{owner}
        {
            assert(node != nullptr); // Ensure we have a valid node
            if (node)
            {
                node->retain(REFCOUNT_DEBUG_ARGS);
            }
        }

        NavTreeViewItem::~NavTreeViewItem()
        {
            // Release the node when the TreeViewItem is destroyed
            if (m_node)
            {
                m_node->release(REFCOUNT_DEBUG_ARGS);
                m_node = nullptr;
            }
        }

        bool NavTreeViewItem::mightContainSubItems()
        {
            if (m_node)
            {
                return m_node->canExpand();
            }
            return false;
        }

        int NavTreeViewItem::getItemHeight() const
        {
            return static_cast<int>(std::round(22.0f * dialogStyle::uiFontScale()));
        }

        void NavTreeViewItem::paintItem(juce::Graphics &g, int width, int height)
        {
            // Use the width and height parameters to define the local bounds,
            // which sidesteps the strange compiler error with getLocalBounds().
            const juce::Rectangle<int> localBounds{0, 0, width, height};
            const auto textBounds = localBounds.reduced(4, 2);
            auto &lf = getOwnerView()->getLookAndFeel();

            // How much of the text colour a folder keeps when the filter has no match in it.
            constexpr float filteredOutAlpha{0.4f};

            // Check if this node represents an offline folder
            bool isNodeOnline = true;
            bool shouldBeGrayedOut = false;
            if (m_node)
            {
                isNodeOnline = m_node->isOnline();

                // Check if this is a VirtualFolderNode that should be grayed out due to filter
                if (auto* folderNode = dynamic_cast<database::VirtualFolderNode*>(m_node))
                {
                    shouldBeGrayedOut = folderNode->shouldBeSubduedInNav();
                }
            }

            if (isSelected())
            {
                const bool treeHasFocus = getOwnerView()->hasKeyboardFocus(true);

                const auto highlightColour = treeHasFocus ? lf.findColour(juce::PopupMenu::highlightedBackgroundColourId)
                                                          : lf.findColour(juce::ComboBox::backgroundColourId); // Inactive selection color

                g.setColour(highlightColour);
                g.fillRect(localBounds);

                // Use a contrasting text color, dimmed on a folder without a match like the rows around it: the
                // selected folder is the one the user looks at, and it may be the only one (#201).
                const auto textColor = lf.findColour(juce::PopupMenu::highlightedTextColourId);
                g.setColour(shouldBeGrayedOut ? textColor.withAlpha(filteredOutAlpha) : textColor);
                //spdlog::debug("NavTreeViewItem::paintItem - Selected text color: #{}", textColor.toDisplayString(true).toStdString());
            }
            else
            {
                const auto backgroundColour = lf.findColour(juce::TreeView::backgroundColourId);
                g.setColour(backgroundColour);
                g.fillRect(localBounds);

                // Determine text color: offline > filtered > online
                juce::Colour foregroundColour;
                if (!isNodeOnline)
                {
                    foregroundColour = lf.findColour(ui::folderOfflineTextColourId);
                }
                else if (shouldBeGrayedOut)
                {
                    // Gray out filtered folders
                    foregroundColour = lf.findColour(ui::folderOnlineTextColourId).withAlpha(filteredOutAlpha);
                }
                else
                {
                    foregroundColour = lf.findColour(ui::folderOnlineTextColourId);
                }
                g.setColour(foregroundColour);
                //spdlog::debug("NavTreeViewItem::paintItem - Non-selected text color: #{}", foregroundColour.toDisplayString(true).toStdString());
            }

            if (m_node)
            {
                // Use the modern, non-deprecated Font constructor that you were already using.
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(height * 0.7f)});
                g.drawText(getSafeDisplayText(m_node->getName()), textBounds, juce::Justification::centredLeft, true);
            }
            else
            {
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(height * 0.7f)});
                g.setColour(juce::Colours::red);
                g.drawText("Error: No Node", textBounds, juce::Justification::centredLeft, true);
            }
        }

        void NavTreeViewItem::itemOpennessChanged(bool isNowOpen)
        {
            if (m_rebuildingFromModel)
                return; // Suppress during programmatic rebuild to avoid double-build

            if (isNowOpen)
            {
                buildSubItems();
            }
        }

        void NavTreeViewItem::itemSelectionChanged(bool isNowSelected)
        {
            // This method is called by the TreeView when this item's selection
            // state changes.
            if (isNowSelected)
            {
                // Notify the parent panel that this item has been selected.
                // The ownerPanel will then use its onNodeSelected callback.
                m_ownerPanel.handleItemSelection(this);
            }
            // If !isNowSelected, we could inform the ownerPanel of deselection
            // if needed, but typically selection of another item implicitly
            // deselects this one. The TreeView itself handles ensuring only one
            // item is selected (by default).
        }

        juce::String NavTreeViewItem::getUniqueName() const
        {
            return m_node ? juce::String::fromUTF8(std::format("{}#{}", m_node->getName(), m_node->getUniqueId()).c_str()) : juce::String{};
        }

        bool NavTreeViewItem::buildSubItems()
        {
            if (!m_node)
            {
                spdlog::error("[NAV] buildSubItems: Node is null, cannot build sub-items.");
                return false;
            }

            spdlog::debug("[NAV] buildSubItems: '{}' - refreshing children and rebuilding", m_node->getName());

            clearSubItems();

            // Always refresh the model when building sub-items (user expanded a node,
            // or selectNode() is traversing a path). This ensures we show current data.
            // Previously relied on canExpand()'s side-effect to do lazy init, but that
            // made the refresh timing unpredictable.
            m_node->refreshChildren();

            std::vector<INavigationNode *> nodes;
            if (m_node->expand(nodes))
            {
                for (auto &node : nodes)
                {
                    addSubItem(new NavTreeViewItem{node, m_ownerPanel});
                    node->release(REFCOUNT_DEBUG_ARGS);
                }
                spdlog::debug("[NAV] buildSubItems: '{}' - built {} sub-items.", m_node->getName(), nodes.size());
            }
            return true;
        }

        NavigationPanelComponent::NavigationPanelComponent()
        {
            addAndMakeVisible(m_treeView);
            m_treeView.setIndentSize(20); // Example indent size
            // We don't add this as a TreeView::Listener anymore.
            // Selection is handled via NavTreeViewItem::itemSelectionChanged ->
            // handleItemSelection.
        }

        NavigationPanelComponent::~NavigationPanelComponent()
        {
            if (m_treeView.getRootItem())
            {
                m_treeView.deleteRootItem(); // Juce 7/8 might have this
                // Or more manually if deleteRootItem() isn't public or what we
                // need: delete root; // This is DANGEROUS if TreeView still
                // thinks it owns it. A safer manual clear:
                // root->clearSubItems(); // Delete children
                // delete root; // Then delete root
                // No, this is too risky. Let's not do this manually unless as a
                // last resort.
            }
            // The TreeView will destroy its root item, which will cascade
            // destruction to all NavTreeViewItems, causing their associated
            // INavigationNodes to be released. We also need to release our
            // reference to the currentRootNode.
            m_treeView.setRootItem(nullptr); // This ensures all NavTreeViewItems are destroyed and
                                             // nodes released.
            if (m_currentRootNode)
            {
                m_currentRootNode->release(REFCOUNT_DEBUG_ARGS);
                m_currentRootNode = nullptr;
            }
        }

        void NavigationPanelComponent::resized()
        {
            m_treeView.setBounds(getLocalBounds());
        }

        void NavTreeViewItem::itemClicked(const juce::MouseEvent &e)
        {
            // First, ensure the item is selected when clicked (if that's the
            // desired behavior for any click) TreeView might do this
            // automatically, but explicit selection can be useful.
            // setSelected(true, true); // Select this item, and notify
            // listeners
            if (e.mods.isRightButtonDown())
            {
                // Right-click detected!
                // Now we need to get the available actions for this node and
                // show the menu.

                if (m_node == nullptr)
                {
                    return; // Should not happen if node is valid
                }

                const auto &availableActions{m_node->getNodeActions()};
                const auto action{showDataActionPopup(availableActions, m_node, getLastKnownMainViewType())};
                if (action != DataAction::None && m_ownerPanel.m_onNodeAction)
                {
                    m_ownerPanel.m_onNodeAction(m_node, action);
                }
            }
            else
            {
                // Handle left-click if needed (e.g., if itemSelectionChanged
                // isn't sufficient or if you want single click to also trigger
                // selection explicitly). Often, TreeView's default behavior for
                // selection is fine, and itemSelectionChanged handles the
                // aftermath. You might call TreeViewItem::itemClicked(e) if you
                // want default behavior for other clicks.
            }
        }
        
        void NavigationPanelComponent::releaseRootNode()
        {
            m_treeView.deleteRootItem(); // This will delete the root item and all its children
            if (m_currentRootNode)
            {
                m_currentRootNode->release(REFCOUNT_DEBUG_ARGS);
                m_currentRootNode = nullptr;
            }
        }

        bool NavigationPanelComponent::setRootNode(INavigationNode *rootNode)
        {
            if (!rootNode && m_currentRootNode)
            {
                m_currentRootNode->release(REFCOUNT_DEBUG_ARGS);
                m_currentRootNode = nullptr;
                return true;
            }
            if (m_currentRootNode != nullptr)
            {
                spdlog::error("You cannot set a new root node in NavigationPanelComponent while one is already set. Please clear the current root node first.");
                return false;
            }
            if (!rootNode)
            {
                spdlog::error("You cannot set a null root node in NavigationPanelComponent.");
                return false;
            }

            m_currentRootNode = rootNode;
            m_currentRootNode->retain(REFCOUNT_DEBUG_ARGS);

            const auto rootItem = new NavTreeViewItem{m_currentRootNode, *this};
            m_treeView.setRootItem(rootItem);

            // Configure TreeView to hide root item decorations
            m_treeView.setRootItemVisible(false);

            // Ensure root is open so children are visible
            rootItem->setOpen(true);

            // TODO: select and display the first child of root
            /*
            if (getTreeView().getNumRowsInTree() > 0) // Check if TreeView has any visible items
            {
                if (auto *firstTopLevelTreeViewItem =
                        dynamic_cast<NavTreeViewItem *>(m_navigationPanel.getTreeView().getItemOnRow(0)))
                {
                        firstTopLevelTreeViewItem->setSelected(true, true);
                    }
                }
            */
            return true;
        }

        void NavigationPanelComponent::handleItemSelection(NavTreeViewItem *selectedItem)
        {
            if (m_onNodeSelected)
            {
                if (selectedItem)
                {
                    INavigationNode *node = selectedItem->getNode();
                    if (node)
                    {
                        // The node is already retained by the NavTreeViewItem.
                        // The onNodeSelected callback expects a retained node
                        // that the receiver (MainComponent) will become
                        // responsible for releasing. So, we retain it here
                        // before passing.
                        node->retain(REFCOUNT_DEBUG_ARGS);
                        m_onNodeSelected(node);
                    }
                    else
                    {
                        // This case (valid selectedItem but null node) should
                        // ideally be prevented by assertions in
                        // NavTreeViewItem's constructor.
                        m_onNodeSelected(nullptr);
                    }
                }
                else
                {
                    // This might be called if we explicitly want to signal "no
                    // selection". For instance, if the tree view itself clears
                    // selection.
                    m_onNodeSelected(nullptr);
                }
            }
        }

        void NavigationPanelComponent::selectNode(const INavigationNode *nodeToSelect)
        {
            if (!nodeToSelect || !m_treeView.getRootItem())
            {
                spdlog::warn("selectNode called with null node or tree has no root.");
                return;
            }

            spdlog::info("selectNode: Attempting to select node '{}'.", nodeToSelect->getName());

            // 1. Get the path of nodes from the data model. This is always reliable.
            const auto path = getNodePath(nodeToSelect);

            // The first element in the path should be our root node model.
            if (path.empty() || path.front() != m_currentRootNode)
            {
                spdlog::error("selectNode: Node path is invalid or doesn't start from the current root.");
                return;
            }

            // 2. Traverse the GUI tree, building it as we go.
            juce::TreeViewItem *currentItem = m_treeView.getRootItem();

            // We start from the second item in the path, as the first is the root.
            for (size_t i = 1; i < path.size(); ++i)
            {
                auto *targetChildNode = path[i];

                // This is the key: If the current GUI item's children haven't been built, build them now.
                auto *currentNavItem = dynamic_cast<NavTreeViewItem *>(currentItem);
                if (currentNavItem && !currentNavItem->isOpen())
                {
                    // Opening the item will trigger buildSubItems(), creating the next level of the GUI.
                    currentNavItem->setOpen(true);
                }

                // Now find the specific child item we need for the next step of the path.
                juce::TreeViewItem *nextItem = nullptr;
                for (int j = 0; j < currentItem->getNumSubItems(); ++j)
                {
                    auto *subItem = dynamic_cast<NavTreeViewItem *>(currentItem->getSubItem(j));
                    // The path nodes come from the getParent() chain. A branch rebuilt since that node was made
                    // holds new nodes for the same items, so a node of the same type with the same unique id is
                    // the same item: for a folder node that is the folder id (#188).
                    if (subItem && isSameItem(subItem->getNode(), targetChildNode))
                    {
                        nextItem = subItem;
                        break;
                    }
                }

                if (nextItem == nullptr)
                {
                    spdlog::error("selectNode: Failed to find GUI item for node '{}' while traversing path.", targetChildNode->getName());
                    return; // Abort if we can't build the GUI path
                }
                currentItem = nextItem;
            }

            // 3. At the end of the loop, 'currentItem' is the TreeViewItem we want to select.
            if (currentItem)
            {
                // A node that is not the item's own instance is one the caller is already showing (".." from a
                // folder whose branch was rebuilt). Selecting it without a notification only highlights it, and
                // MainComponent keeps the node it has.
                const auto *selectedNav = dynamic_cast<NavTreeViewItem *>(currentItem);
                const bool sameInstance = !selectedNav || selectedNav->getNode() == nodeToSelect;
                currentItem->setSelected(true, true, sameInstance ? juce::sendNotification : juce::dontSendNotification);

                // Defer scrolling to ensure the tree has finished laying out
                // This is especially important when items have just been expanded
                // Capture the node (refcounted) and re-resolve TreeViewItem in async to avoid stale pointer
                auto* navItem = dynamic_cast<NavTreeViewItem*>(currentItem);
                if (navItem && navItem->getNode())
                {
                    auto* node = navItem->getNode();
                    node->retain(REFCOUNT_DEBUG_ARGS);
                    juce::Component::SafePointer<NavigationPanelComponent> safeThis = this;
                    juce::MessageManager::callAsync([safeThis, node]()
                    {
                        if (safeThis)
                        {
                            if (auto* item = safeThis->findTreeViewItemForNode(node))
                            {
                                safeThis->m_treeView.scrollToKeepItemVisible(item);
                                spdlog::info("selectNode: Scrolled to keep item visible.");
                            }
                        }
                        node->release(REFCOUNT_DEBUG_ARGS);
                    });
                }
                
                spdlog::info("selectNode: Successfully selected item.");
            }
        }

        NavTreeViewItem *NavigationPanelComponent::findTreeViewItemForNode(INavigationNode *targetNode)
        {
            return findTreeViewItemForNode(m_treeView.getRootItem(), targetNode);
        }

        NavTreeViewItem *NavigationPanelComponent::findTreeViewItemForNode(juce::TreeViewItem *currentItem, INavigationNode *targetNode)
        {
            if (currentItem == nullptr || targetNode == nullptr)
            {
                return nullptr;
            }

            auto *navItem = dynamic_cast<NavTreeViewItem *>(currentItem);
            // Compare by pointer identity, NOT by getUniqueId().
            // Different node types use different ID spaces (BaseNode auto-counter
            // vs database IDs in MixNode/WorkingSetNode/VirtualFolderNode), so
            // uniqueId collisions are possible and cause the wrong node to be found.
            if (navItem && navItem->getNode() == targetNode)
            {
                return navItem;
            }

            for (int i = 0; i < currentItem->getNumSubItems(); ++i)
            {
                if (auto *found = findTreeViewItemForNode(currentItem->getSubItem(i), targetNode))
                {
                    return found;
                }
            }
            return nullptr;
        }

        void NavigationPanelComponent::clearSelection()
        {
            m_treeView.clearSelectedItems();
        }

        void NavigationPanelComponent::refreshAfterLibraryChange()
        {
            auto *rootItem = m_treeView.getRootItem();
            if (!rootItem)
            {
                return;
            }
            for (int i = 0; i < rootItem->getNumSubItems(); ++i)
            {
                if (auto *item = dynamic_cast<NavTreeViewItem *>(rootItem->getSubItem(i)); item && item->getNode())
                {
                    item->getNode()->refreshCache(true);
                    // Only Folders is rebuilt: its items are the roots and folders a scan or a root edit changes.
                    // The other branches keep their items, as before. A closed branch is built from its node when
                    // it is next opened.
                    if (item->isOpen() && dynamic_cast<VirtualFoldersOverview *>(item->getNode()))
                    {
                        item->rebuildSubItemsFromModel();
                    }
                    else
                    {
                        item->treeHasChanged();
                    }
                }
            }
        }

        void NavigationPanelComponent::refreshNode(INavigationNode *nodeToRefresh)
        {
            if (!m_currentRootNode || !nodeToRefresh || !m_treeView.getRootItem())
                return;

            spdlog::debug("[NAV] refreshNode: '{}' - refreshing model then GUI", nodeToRefresh->getName());
            nodeToRefresh->refreshChildren();

            if (const auto treeItem = findTreeViewItemForNode(nodeToRefresh))
            {
                treeItem->rebuildSubItemsFromModel(false);
            }
            else
            {
                spdlog::debug("[NAV] refreshNode: '{}' - TreeViewItem NOT FOUND, GUI not updated!", nodeToRefresh->getName());
            }
        }

        void NavigationPanelComponent::expand(INavigationNode *nodeToExpand)
        {
            if (!m_currentRootNode || !nodeToExpand || !m_treeView.getRootItem())
                return;

            spdlog::debug("[NAV] expand: '{}' - refreshing model then GUI (forceOpen)", nodeToExpand->getName());
            nodeToExpand->refreshChildren();

            if (const auto treeItem = findTreeViewItemForNode(nodeToExpand))
            {
                // Use forceOpen=true so the node is opened inside the
                // m_rebuildingFromModel guard. This avoids the old double-build
                // where setOpen(true) was called AFTER rebuildSubItemsFromModel,
                // triggering itemOpennessChanged → buildSubItems → clear + rebuild.
                treeItem->rebuildSubItemsFromModel(true);
            }
            else
            {
                spdlog::debug("[NAV] expand: '{}' - TreeViewItem NOT FOUND, GUI not updated!", nodeToExpand->getName());
            }
        }
        
        bool NavigationPanelComponent::expandPathAndSelectTarget(const std::vector<INavigationNode*>& pathFromRoot)
        {
            if (pathFromRoot.empty() || !m_treeView.getRootItem())
            {
                return false;
            }
            
            // First we need to find the Folders node in the tree
            NavTreeViewItem* foldersTreeItem = nullptr;
            auto* rootTreeItem = m_treeView.getRootItem();
            
            // Look for the Folders node among root's children
            for (int i = 0; i < rootTreeItem->getNumSubItems(); ++i)
            {
                auto* item = dynamic_cast<NavTreeViewItem*>(rootTreeItem->getSubItem(i));
                if (item && item->getNode() && item->getNode()->getName() == "Folders")
                {
                    foldersTreeItem = item;
                    break;
                }
            }
            
            if (!foldersTreeItem)
            {
                spdlog::error("expandPathAndSelectTarget: Could not find Folders node in tree");
                return false;
            }
            
            // Make sure the Folders node is expanded
            if (!foldersTreeItem->isOpen())
            {
                foldersTreeItem->setOpen(true);
            }
            
            // Start from the Folders item
            juce::TreeViewItem* currentTreeItem = foldersTreeItem;
            
            // Navigate through the path
            for (size_t i = 0; i < pathFromRoot.size(); ++i)
            {
                auto targetNode = pathFromRoot[i];
                
                // Find the tree item for this node
                NavTreeViewItem* navItem = nullptr;
                
                // Search among the current item's children
                for (int j = 0; j < currentTreeItem->getNumSubItems(); ++j)
                {
                    auto* subItem = dynamic_cast<NavTreeViewItem*>(currentTreeItem->getSubItem(j));
                    if (subItem && subItem->getNode())
                    {
                        // For VirtualFolderNodes, match by folder ID (getUniqueId returns the folder ID)
                        // This handles the case where tree shows "D:\MP3" but path has node named "MP3"
                        if (subItem->getNode()->getUniqueId() == targetNode->getUniqueId())
                        {
                            navItem = subItem;
                            spdlog::debug("Found node by folder ID match: tree node '{}' matches path node '{}' (ID: {})", 
                                        subItem->getNode()->getName(), targetNode->getName(), targetNode->getUniqueId());
                            break;
                        }
                        
                        // Fallback: check if this is the exact same node instance
                        if (subItem->getNode() == targetNode)
                        {
                            navItem = subItem;
                            spdlog::debug("Found node by pointer match: {} (ID: {})", 
                                        subItem->getNode()->getName(), targetNode->getUniqueId());
                            break;
                        }
                    }
                }
                
                // If we didn't find it and the parent might have children, expand it
                if (!navItem && currentTreeItem->mightContainSubItems())
                {
                    // Expand the parent to create child items
                    currentTreeItem->setOpen(true);
                    
                    // Try again to find the item
                    for (int j = 0; j < currentTreeItem->getNumSubItems(); ++j)
                    {
                        auto* subItem = dynamic_cast<NavTreeViewItem*>(currentTreeItem->getSubItem(j));
                        if (subItem && subItem->getNode())
                        {
                            // Match by folder ID first
                            if (subItem->getNode()->getUniqueId() == targetNode->getUniqueId())
                            {
                                navItem = subItem;
                                spdlog::debug("Found node after expansion by folder ID: tree node '{}' matches path node '{}' (ID: {})", 
                                            subItem->getNode()->getName(), targetNode->getName(), targetNode->getUniqueId());
                                break;
                            }
                            // Fallback to pointer match
                            if (subItem->getNode() == targetNode)
                            {
                                navItem = subItem;
                                break;
                            }
                        }
                    }
                }
                
                if (!navItem)
                {
                    spdlog::error("expandPathAndSelectTarget: Failed to find or create tree item for node '{}'", targetNode->getName());
                    return false;
                }
                
                // If this is the last node in the path, select it
                if (i == pathFromRoot.size() - 1)
                {
                    navItem->setSelected(true, true);
                    
                    // Ensure the item is visible - do it both immediately and async
                    // Immediate scroll for already laid out items
                    m_treeView.scrollToKeepItemVisible(navItem);

                    // Also do async scroll in case the tree needs to finish layout after expansion
                    // Capture the node (refcounted) and re-resolve TreeViewItem in async to avoid stale pointer
                    if (auto* node = navItem->getNode())
                    {
                        node->retain(REFCOUNT_DEBUG_ARGS);
                        juce::Component::SafePointer<NavigationPanelComponent> safeThis = this;
                        juce::MessageManager::callAsync([safeThis, node]()
                        {
                            if (safeThis)
                            {
                                if (auto* item = safeThis->findTreeViewItemForNode(node))
                                {
                                    safeThis->m_treeView.scrollToKeepItemVisible(item);
                                }
                            }
                            node->release(REFCOUNT_DEBUG_ARGS);
                        });
                    }
                    
                    spdlog::info("expandPathAndSelectTarget: Successfully navigated to target folder");
                    return true;
                }
                else
                {
                    // Otherwise, make sure this node is expanded and continue
                    if (!navItem->isOpen())
                    {
                        navItem->setOpen(true);
                    }
                    currentTreeItem = navItem;
                }
            }
            
            return false;
        }

        void NavTreeViewItem::rebuildSubItemsFromModel(bool forceOpen)
        {
            // Rebuild JUCE sub-items from the current model state.
            // Assumes refreshChildren() was already called on the model node.
            //
            // Key design decisions:
            // - Does NOT call canExpand() because that has a side-effect
            //   (triggers refreshChildren() when m_children is empty), which
            //   would double-refresh the model and create unpredictable timing.
            // - Calls expand() directly, which is a pure read of m_children.
            // - Handles openness (including forceOpen) inside the
            //   m_rebuildingFromModel guard so that setOpen() does NOT trigger
            //   itemOpennessChanged → buildSubItems, avoiding a double-build.

            if (!m_node)
                return;

            const bool wasOpen = isOpen();
            spdlog::debug("[NAV] rebuildSubItemsFromModel: '{}' wasOpen={} forceOpen={}", m_node->getName(), wasOpen, forceOpen);

            // The rebuilt items are new. Which of them were open, and the selected one if it is below this item, are
            // found again by unique name (#188).
            const auto openness = wasOpen ? getOpennessState() : nullptr;
            juce::String selectedId;
            if (auto *view = getOwnerView())
            {
                if (auto *selected = view->getSelectedItem(0))
                {
                    for (auto *parent = selected->getParentItem(); parent; parent = parent->getParentItem())
                    {
                        if (parent == this)
                        {
                            selectedId = selected->getItemIdentifierString();
                            break;
                        }
                    }
                }
            }

            // Suppress itemOpennessChanged to prevent buildSubItems() from
            // firing when we call setOpen() below — we already have the items.
            m_rebuildingFromModel = true;

            // 1. Remove all existing GUI sub-items.
            clearSubItems();

            // 2. Rebuild from the current model children via expand() only.
            //    Skip canExpand() — it has side-effects we don't want here.
            std::vector<INavigationNode *> nodes;
            if (m_node->expand(nodes))
            {
                for (auto &node : nodes)
                {
                    addSubItem(new NavTreeViewItem{node, m_ownerPanel});
                    node->release(REFCOUNT_DEBUG_ARGS);
                }
            }

            spdlog::debug("[NAV] rebuildSubItemsFromModel: '{}' rebuilt with {} sub-items", m_node->getName(), getNumSubItems());

            // 3. Manage openness inside the guard so setOpen() doesn't trigger buildSubItems().
            // An open item stays open with no sub-items: Folders with its last root removed shows the next root
            // added, and a closed item would not be rebuilt for it (#188).
            if (getNumSubItems() > 0)
            {
                setOpen(forceOpen || wasOpen);
            }
            m_rebuildingFromModel = false;

            // Without a notification: the selection was not changed by the user, and the data view keeps its node.
            // Finding the item opens every item on the way to it.
            if (auto *view = getOwnerView(); view && selectedId.isNotEmpty() && isOpen())
            {
                if (auto *item = view->findItemFromIdentifierString(selectedId))
                {
                    item->setSelected(true, true, juce::dontSendNotification);
                }
            }
            // Then the sub-items open that were open, and closed again that the search opened. This item is open
            // already, so this opens only sub-items, each building its own from its node as when the user opens it.
            if (openness && isOpen())
            {
                restoreOpennessState(*openness);
            }

            // 4. Force JUCE to recalculate visible rows and repaint.
            treeHasChanged();
        }

        void NavigationPanelComponent::removeNodeFromTree(INavigationNode *nodeToRemove)
        {
            if (nodeToRemove == nullptr || m_treeView.getRootItem() == nullptr)
            {
                return;
            }

            // Find the TreeViewItem associated with the nodeToRemove
            NavTreeViewItem *itemToRemove = findTreeViewItemForNode(nodeToRemove);

            if (itemToRemove)
            {
                // Get its parent TreeViewItem
                juce::TreeViewItem *parentItem = itemToRemove->getParentItem();
                if (parentItem)
                {
                    // Find the index of the item to remove within its parent
                    int indexInParent = -1;
                    for (int i = 0; i < parentItem->getNumSubItems(); ++i)
                    {
                        if (parentItem->getSubItem(i) == itemToRemove)
                        {
                            indexInParent = i;
                            break;
                        }
                    }

                    if (indexInParent != -1)
                    {
                        // Remove the sub-item from its parent.
                        // This will delete the itemToRemove (as TreeViewItems
                        // own their sub-items) and trigger appropriate UI
                        // updates.
                        parentItem->removeSubItem(indexInParent,
                            true); // true to delete the item
                                   // The TreeView should refresh automatically.
                    }
                    else
                    {
                        spdlog::warn("MTE: Could not find index of item to "
                                     "remove in its parent.");
                        // Fallback: brute-force refresh if specific removal
                        // fails
                        m_treeView.getRootItem()->clearSubItems(); // This deletes all sub-items
                        // Then rebuild. This is less ideal than targeted
                        // removal. If m_currentRootNode is your model's root:
                        // NavTreeViewItem* newRootGuiItem = new
                        // NavTreeViewItem(m_currentRootNode, *this);
                        // m_treeView.setRootItem(newRootGuiItem); // This takes
                        // ownership m_treeView.setRootItemVisible(false); // Or
                        // true, depending on your setup A simpler full refresh
                        // if you have setRootNode:
                        // setRootNode(m_currentRootNode); // If this rebuilds
                        // the tree
                        spdlog::warn("MTE: Consider a more robust tree refresh method "
                                     "if targeted removal fails frequently.");
                        m_treeView.repaint(); // Just in case
                    }
                }
                else if (m_treeView.getRootItem() == itemToRemove) // Trying to remove the root item itself
                {
                    // This case is trickier. You probably don't want to remove
                    // the GUI root item if it represents your INavigationNode
                    // root. Or if it does, you set it to nullptr.
                    m_treeView.setRootItem(nullptr); // This deletes the old root and its children
                    m_currentRootNode = nullptr;     // Assuming m_currentRootNode
                                                     // is your model root
                    spdlog::info("MTE: Root TreeViewItem removed.");
                }
                else
                {
                    spdlog::warn("MTE: Item to remove has no parent in the "
                                 "TreeView, but is not root. This is unusual.");
                    // Fallback refresh
                    m_treeView.repaint();
                }
            }
            else
            {
                spdlog::warn("MTE: Could not find TreeViewItem to remove for "
                             "INavigationNode (ptr: {}). Tree might be out of sync.",
                    (void *)nodeToRemove);
                // Fallback refresh
                m_treeView.repaint();
            }
        }
        
    } // namespace ui
} // namespace jucyaudio
