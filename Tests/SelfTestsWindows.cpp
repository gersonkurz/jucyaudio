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

// The self test's one call into the Windows security API, in a file of its own so that windows.h stays out of
// SelfTests.cpp.

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace jucyaudio
{
    namespace tests
    {
        /// @brief Disables SeBackupPrivilege for this process, if the token holds it (#240).
        ///
        /// An elevated MSYS or Cygwin shell such as Git Bash enables the privilege, and every process started under
        /// it inherits it enabled - `just selftest` run from there, and the PowerShell its recipe starts, included.
        /// std::filesystem opens directories with FILE_FLAG_BACKUP_SEMANTICS, so with it enabled a deny ACE does not
        /// stop the listing, and a fixture that denies listing cannot produce an unlistable directory. Nothing in the
        /// self test needs the privilege.
        ///
        /// @return False only if the token could not be adjusted. A token without the privilege is a success.
        bool disableBackupPrivilege()
        {
            HANDLE token{};
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token))
            {
                return false;
            }
            TOKEN_PRIVILEGES privileges{1};
            const bool ok = LookupPrivilegeValueW(nullptr, L"SeBackupPrivilege", &privileges.Privileges[0].Luid) &&
                            AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
            CloseHandle(token);
            return ok;
        }
    } // namespace tests
} // namespace jucyaudio
#endif
