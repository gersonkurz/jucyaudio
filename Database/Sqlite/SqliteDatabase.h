#pragma once

#include <Database/Sqlite/sqlite3.h>
#include <spdlog/spdlog.h>
#include <mutex>
#include <string>
#include <string_view>

namespace jucyaudio
{
    namespace database
    {
        struct SqliteDatabaseTestAccess;

        class SqliteDatabase final
        {
            // The self test counts the statements still open on a connection.
            friend struct SqliteDatabaseTestAccess;

        public:
            SqliteDatabase()
                : m_db{nullptr}
            {
            }

            ~SqliteDatabase();

        public:
            const char *getVersion() const;
            bool open(std::string_view filename);
            void close();
            bool execute(std::string_view statement); //-V1071
            /// @brief The same, and on failure @p errorOut is this statement's error, read before the connection is
            ///        released. getLastError() afterwards can already hold another thread's (#169).
            bool execute(std::string_view statement, std::string &errorOut);

            bool isValid() const
            {
                return (m_db != nullptr);
            }

            bool doesTableExist(std::string_view name);

            /// @brief Whether the connection has a transaction open. SQLite ends one by itself on some errors.
            bool isInTransaction() const
            {
                return m_db != nullptr && sqlite3_get_autocommit(m_db) == 0;
            }

            auto getLastInsertRowId() const
            {
                return sqlite3_last_insert_rowid(m_db);
            }
            
            int getChangesCount() const
            {
                return sqlite3_changes(m_db);
            }

            SqliteDatabase(const SqliteDatabase &) = delete;
            SqliteDatabase &operator=(const SqliteDatabase &) = delete;
            SqliteDatabase(SqliteDatabase &&) = delete;
            SqliteDatabase &operator=(SqliteDatabase &&) = delete;

            /// @brief A copy of the last error, taken under its lock: another thread's failing statement may be
            /// writing it, and callers often read it after their transaction has released the connection (#116).
            std::string getLastError() const
            {
                std::lock_guard<std::mutex> lock{m_lastErrorMutex};
                return m_lastErrorMessage;
            }

            int getMaxNumberOfParams() const
            {
                return sqlite3_limit(m_db, SQLITE_LIMIT_VARIABLE_NUMBER, -1);
            }

            /// @brief How long a statement waits for another connection's lock before it fails with SQLITE_BUSY.
            static constexpr int kBusyTimeoutMs{60000};

            /// @brief Sets that wait for this connection. A caller that shortens it holds getMutex() and puts
            ///        kBusyTimeoutMs back before releasing it, so no other statement runs under its value.
            void setBusyTimeout(int milliseconds)
            {
                std::lock_guard lock{m_mutex};
                if (m_db)
                {
                    sqlite3_busy_timeout(m_db, milliseconds);
                }
            }

            std::recursive_mutex &getMutex()
            {
                // This mutex is used to ensure thread safety for database operations
                // and should be locked before performing any operations on the database.
                return m_mutex;
            }

        private:
            friend class SqliteStatement;

        private:
            bool raiseError(int lno, int rc, std::string_view message);

            template <typename... Args> bool formatError(int lno, int rc, std::string_view text, Args &&...args)
            {
                return raiseError(lno, rc, std::vformat(text, std::make_format_args(args...)));
            }

        private:
            sqlite3 *m_db;
            mutable std::recursive_mutex m_mutex;
            mutable std::string m_lastErrorMessage;
            mutable std::mutex m_lastErrorMutex; // guards m_lastErrorMessage only; a leaf, nothing is called under it
        };

    } // namespace database
} // namespace jucyaudio
