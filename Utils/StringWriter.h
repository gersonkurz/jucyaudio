/*
 * This file is part of jucyaudio.
 * Copyright (C) 2025 Gerson Kurz <not@p-nand-q.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

#include <format>
#include <string>
#include <string_view>

namespace jucyaudio
{
    /// @brief Builds a string, mostly SQL text, from pieces.
    ///
    /// A thin wrapper around std::string. It had its own buffer management - a 1024-byte built-in buffer, then
    /// malloc/realloc - which reported a failed allocation as a false return that no caller checked, so a statement
    /// could lose its tail (LIMIT/OFFSET, #175) and still be prepared, and whose moves asserted on a full built-in
    /// buffer (#174). std::string throws std::bad_alloc instead, like every other allocation on these paths.
    /// The bool returns are kept so that callers written against the old interface compile; they are always true.
    class StringWriter final
    {
    public:
        bool empty() const
        {
            return m_text.empty();
        }

        bool endsWith(const std::string_view suffix) const
        {
            return m_text.ends_with(suffix);
        }

        std::string asString() const
        {
            return m_text;
        }

        bool newline()
        {
            return append('\n');
        }

        bool append(char c)
        {
            m_text.push_back(c);
            return true;
        }

        bool append(std::string_view s)
        {
            m_text.append(s);
            return true;
        }

        /// @example writer.appendFormatted("User {} has {} items", name, count);
        template <typename... Args> bool appendFormatted(const std::string_view text, Args &&...args)
        {
            return append(std::vformat(text, std::make_format_args(args...)));
        }

        void clear()
        {
            m_text.clear();
        }

    private:
        std::string m_text;
    };

} // namespace jucyaudio
