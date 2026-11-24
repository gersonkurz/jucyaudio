#pragma once

#include <functional>
#include <string>

namespace jucyaudio
{
    namespace database
    {
        struct INavigationNode;
    }

    namespace ui
    {
        /// @brief The status line's totals for the shown view, kept until something can have changed them.
        ///
        /// Computing them runs an aggregate query over the whole view - over a 1.5M-track library, every time.
        /// The status line used to do that on every click and arrow key, because a selection change refreshed
        /// the whole line (#94). A selection does not change the view's totals: they are recomputed only after
        /// invalidate() - which MainComponent calls whenever the view's data, filter or node may have changed -
        /// or when asked about a different node.
        class ViewTotals final
        {
        public:
            struct Text
            {
                std::string message;
                bool albums{false}; // the view's totals are album totals (the Albums view)
                bool known{false};  // false: the node reports no totals; show its name instead
            };

            void invalidate() noexcept
            {
                m_valid = false;
            }

            /// @brief The totals for @p node, from @p compute only when they are not already held for it.
            const Text &get(const database::INavigationNode &node, const std::function<Text(const database::INavigationNode &)> &compute)
            {
                if (!m_valid || m_node != &node)
                {
                    m_text = compute(node);
                    m_node = &node;
                    // Only a result is kept. A node that reported no totals - its query failed, or it has
                    // none - is asked again next time, as every selection change used to ask it.
                    m_valid = m_text.known;
                }
                return m_text;
            }

        private:
            const database::INavigationNode *m_node{nullptr};
            bool m_valid{false};
            Text m_text;
        };
    } // namespace ui
} // namespace jucyaudio
