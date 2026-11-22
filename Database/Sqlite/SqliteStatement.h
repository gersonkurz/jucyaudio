#pragma once

#include <string>
#include <string_view>
#include <list>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Includes/Constants.h>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace database
    {
        struct SqliteDatabaseTestAccess;

        class SqliteStatement final
        {
            // The self test reads back the SQL a statement was prepared with.
            friend struct SqliteDatabaseTestAccess;

        public:
            SqliteStatement(SqliteDatabase &db, std::string_view statement);
            SqliteStatement(SqliteDatabase &db);

            SqliteStatement(const SqliteStatement &) = delete;
            SqliteStatement &operator=(const SqliteStatement &) = delete;
            SqliteStatement(SqliteStatement &&) = delete;
            SqliteStatement &operator=(SqliteStatement &&) = delete;

            ~SqliteStatement()
            {
                if (m_statement)
                {
                    sqlite3_finalize(m_statement);
                    m_statement = nullptr;
                }
            }

            /// @brief bind a statement explicitly
            /// @note: This method is designed *ONLY* to be used if you didn't pass a statement in the constructor
            /// @param statement 
            bool bindStatement(std::string_view statement);

            size_t getNumberOfColumns() const
            {
                return sqlite3_column_count(m_statement);
            }

            /**
             * @brief Binds a parameter using a value from a column of another statement.
             * This function is type-agnostic and will correctly copy INTEGER, TEXT, BLOB, etc.
             * @param sourceStmt The statement to read the value from.
             * @param columnIndex The index of the column in the source statement.
             * @return True on success, false on failure.
             */
            bool bindColumnFrom(const SqliteStatement &sourceStmt, int columnIndex);
        public:
            void reset();
            bool addNullParam();
            bool addParam(std::string_view text);
            bool addNullableParam(const std::string& ref);
            bool addParam(int64_t value);
            bool addParam(int32_t value);
            bool addParam(nullptr_t parameter1);
            bool addParam(double value);
            bool addParam(const std::vector<unsigned char> &blob);

            template <typename T> bool addNullableParam(const std::optional<T> &value)
            {
                if (value.has_value())
                {
                    return addParam(value.value());
                }
                else
                {
                    return addNullParam();
                }
            }

            bool execute();
            bool isQueryEmpty() const
            {
                return m_done;
            }
            bool getNextResult();
            bool isValid() const
            {
                return m_statement != nullptr;
            }

            SqliteDatabase& getDatabase() const
            {
                return m_db;
            }

            bool isNull(int index) const
            {
                return sqlite3_column_type(m_statement, index) == SQLITE_NULL;
            }

            std::string get_column_name(int index) const
            {
                return sqlite3_column_name(m_statement, index);
            }

            int getColumnType(int index) const
            {
                return sqlite3_column_type(m_statement, index);
            }

            double_t getFloat(int index) const
            {
                return sqlite3_column_double(m_statement, index);
            }

            int64_t getInt64(int index) const
            {
                return sqlite3_column_int64(m_statement, index);
            }
            int32_t getInt32(int index) const
            {
                return sqlite3_column_int(m_statement, index);
            }

            std::string getText(int index) const;

            /// @brief Returns raw pointer to text column (valid until next step/reset/finalize)
            /// @note Use this for comparisons or when immediately copying to avoid double allocation
            const char* getTextRaw(int index) const
            {
                return reinterpret_cast<const char*>(sqlite3_column_text(m_statement, index));
            }

            std::vector<unsigned char> getBlob(int index) const;

            // Add this to your SqliteStatement class or as a free function
            using Callback = std::function<bool()>;
            template <typename Callback, typename... Args> bool query(Callback &&callback, const std::string &sql, Args &&...args)
            {
                if (!bindStatement(sql))
                {
                    return false;
                }

                // Add all parameters with error checking using fold expression
                bool allParamsOk = (addParam(std::forward<Args>(args)) && ...);
                if (!allParamsOk)
                {
                    return false;
                }

                if (!isValid())
                {
                    return false;
                }

                // Execute callback for each result row
                while (getNextResult())
                {
                    if (!callback())
                    {
                        return false;
                    }
                }

                // The loop above ends on both "no more rows" and "the step failed", so reaching here is
                // not by itself success. Anything that publishes what it accumulated needs to know which
                // of the two happened.
                return !hasError();
            }

            /// @brief Whether iteration ended in an error rather than at the end of the results.
            bool hasError() const
            {
                return m_failed;
            }
        private:
            /// <summary>
            /// Note: we are using a list, so that the pointers do not change
            /// </summary>
            std::list<std::string> m_copy_of_string_args;
            std::lock_guard<std::recursive_mutex> m_lock;
            SqliteDatabase &m_db;
            sqlite3_stmt *m_statement;
            int m_param_index;
            std::string m_statement_text;
            bool m_done;
            /// @brief Set when a step ends in an error rather than in running out of rows.
            ///
            /// getNextResult() returns false for both, because both mean "no row to look at". Without
            /// this, a caller iterating to the end cannot tell whether it saw the whole result set or
            /// stopped part way through - and would report success either way.
            bool m_failed{false};
        };

    } // namespace database
} // namespace jucyaudio
