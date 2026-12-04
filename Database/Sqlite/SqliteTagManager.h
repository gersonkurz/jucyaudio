#pragma once

#include <Database/Includes/ITagManager.h>
#include <Database/Includes/ITrackDatabase.h>
#include <Database/Sqlite/SqliteDatabase.h>

namespace jucyaudio
{
    namespace database
    {

        // If TagId and DbResult are in ITrackDatabase.h, ensure it's included.
        // Or, better, move common types like TagId, TrackId, DbResult, DbResultStatus
        // to a separate header like "DatabaseTypes.h" and have both ITrackDatabase and ITagManager include it.
        // For now, assuming ITrackDatabase.h is included.

        class SqliteTagManager : public ITagManager
        {
        public:
            SqliteTagManager(database::SqliteDatabase &db)
                : m_db{db}
            {
            }
            ~SqliteTagManager() override = default;

            std::optional<TagId> getOrCreateTagId(const std::string &tagName, bool createIfMissing = true) override;
            std::optional<std::string> getTagNameById(TagId tagId) const override;
            std::vector<TagInfo> getAllTags(const std::optional<std::string> &nameFilter = std::nullopt) const override;

            /// @brief Forgets every cached tag. Called when the connection closes: the next database may hold other tags
            ///        under the same ids, or tags where the last one had none (#133).
            void invalidateCache();

        private:
            void buildCacheIfNeeded() const;

            database::SqliteDatabase &m_db;
            /// Each tag's name as the database stores it.
            mutable std::unordered_map<TagId, std::string> m_tagIdToName;
            /// Keyed by the name with ASCII letters lower-cased, which is how Tags.name's COLLATE NOCASE compares names,
            /// so "rock" finds the tag stored as "Rock" (#133).
            mutable std::unordered_map<std::string, TagId> m_tagNameToId;
            /// Set once the cache has been filled from the database. Not inferred from the maps being empty: a library
            /// without tags left them empty and queried the table again on every lookup (#133).
            mutable bool m_cacheBuilt{false};
        };

    } // namespace database
} // namespace jucyaudio
