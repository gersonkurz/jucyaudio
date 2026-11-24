#include <Database/Includes/Constants.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteTagManager.h>
#include <Database/Sqlite/SqliteTransaction.h>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace database
    {
        namespace
        {
            /// A key under which two tag names are equal exactly when COLLATE NOCASE says they are. SQLite's
            /// nocaseCollatingFunc folds ASCII letters only, compares up to the first NUL, and then compares the total byte
            /// lengths: "Rock\0A" and "rock\0b" are the same name to it. So the key is the folded text before the first
            /// NUL, and for a name that has one, a NUL and the total length.
            std::string nocaseKey(std::string_view name)
            {
                const auto nul = name.find('\0');
                std::string key{name.substr(0, nul)};
                for (auto &c : key)
                {
                    if (c >= 'A' && c <= 'Z')
                    {
                        c = static_cast<char>(c - 'A' + 'a');
                    }
                }
                if (nul != std::string_view::npos)
                {
                    key.push_back('\0');
                    key += std::to_string(name.size());
                }
                return key;
            }
        } // namespace

        std::optional<TagId> SqliteTagManager::getOrCreateTagId(const std::string &tagName, bool createIfMissing)
        {
            if (tagName.empty())
            {
                spdlog::warn("SqliteTagManager::getOrCreateTagId: Attempted to get/create tag with empty name.");
                return std::nullopt;
            }
            buildCacheIfNeeded();
            // Check if tag already exists in cache
            auto it = m_tagNameToId.find(nocaseKey(tagName));
            if (it != m_tagNameToId.end())
            {
                spdlog::debug("SqliteTagManager::getOrCreateTagId: Found tag '{}' in cache with ID {}.", tagName, it->second);
                return it->second; // Return cached ID
            }

            if (!createIfMissing)
            { // If not found in cache and not allowed to create
                // Optionally, do a SELECT from DB here just in case cache is stale,
                // but if cache is source of truth, this is enough.
                return std::nullopt;
            }
            if (SqliteTransaction transaction{m_db})
            {
                if (transaction.execute("INSERT OR IGNORE INTO Tags (name) VALUES (?1);", tagName))
                {
                    SqliteStatement stmt{m_db};
                    std::optional<TagId> result{std::nullopt};
                    std::string storedName;
                    if (stmt.query(
                            [&stmt, &result, &storedName]() -> bool
                            {
                                // The name as stored, which is not tagName when the tag already existed under another
                                // case: INSERT OR IGNORE kept the existing row.
                                result = stmt.getInt64(0);
                                storedName = stmt.getText(1);
                                return true;
                            },
                            "SELECT tag_id, name FROM Tags WHERE name = ?1 COLLATE NOCASE;",
                            tagName))
                    {
                        // Cached and returned only once the row is committed. If the commit fails the transaction rolls
                        // back, and an id cached before it would name a tag that does not exist (#179).
                        if (!result || !transaction.commit())
                        {
                            spdlog::error("SqliteTagManager::getOrCreateTagId: could not create tag '{}'. DB error: {}", tagName, m_db.getLastError());
                            return std::nullopt;
                        }
                        m_tagNameToId[nocaseKey(storedName)] = *result;
                        m_tagIdToName[*result] = storedName;
                        return result;
                    }
                }
            }
            return std::nullopt;
        }

        void SqliteTagManager::buildCacheIfNeeded() const
        {
            if (!m_cacheBuilt)
            {
                // Read into locals and publish only a read that succeeded. A failed one leaves the cache unbuilt, so the
                // next lookup reads again; marking it built would hide every existing tag from lookups until restart.
                std::unordered_map<TagId, std::string> idToName;
                std::unordered_map<std::string, TagId> nameToId;
                SqliteStatement stmt{m_db, "SELECT tag_id, name FROM Tags;"};
                if (!stmt.isValid())
                {
                    spdlog::warn("SqliteTagManager::buildCacheIfNeeded: could not read the tags; will try again. DB error: {}", m_db.getLastError());
                    return;
                }
                while (stmt.getNextResult())
                {
                    const TagId id = stmt.getInt64(0);
                    auto name = stmt.getText(1);
                    nameToId[nocaseKey(name)] = id;
                    idToName[id] = std::move(name);
                }
                if (stmt.hasError())
                {
                    spdlog::warn("SqliteTagManager::buildCacheIfNeeded: reading the tags failed part way; will try again. DB error: {}", m_db.getLastError());
                    return;
                }
                m_tagIdToName = std::move(idToName);
                m_tagNameToId = std::move(nameToId);
                m_cacheBuilt = true;
                spdlog::debug("SqliteTagManager::buildCacheIfNeeded: Cache built with {} tags.", m_tagIdToName.size());
            }
            else
            {
                spdlog::debug("SqliteTagManager::buildCacheIfNeeded: Cache already built, skipping.");
            }
        }

        void SqliteTagManager::invalidateCache()
        {
            m_tagIdToName.clear();
            m_tagNameToId.clear();
            m_cacheBuilt = false;
        }

        std::optional<std::string> SqliteTagManager::getTagNameById(TagId tagId) const
        {
            if (tagId <= 0)
            {
                spdlog::warn("SqliteTagManager::getTagNameById: Invalid TagId {} provided.", tagId);
                return std::nullopt;
            }
            buildCacheIfNeeded();
            const auto it = m_tagIdToName.find(tagId);
            if (it != m_tagIdToName.end())
            {
                spdlog::debug("SqliteTagManager::getTagNameById: Found tag name '{}' for TagId {} in cache.", it->second, tagId);
                return it->second; // Return cached name
            }
            spdlog::error("SqliteTagManager::getTagNameById: Failed to prepare SELECT statement for TagId {}. DB error: {}", tagId, m_db.getLastError());
            return std::nullopt;
        }

        std::vector<TagInfo> SqliteTagManager::getAllTags(const std::optional<std::string> &nameFilter) const
        {
            std::vector<TagInfo> tags;
            if (m_cacheBuilt)
            {
                // we can just return all tags from the cache
                for (const auto &[id, name] : m_tagIdToName)
                {
                    if (!nameFilter || name.find(*nameFilter) != std::string::npos)
                    {
                        tags.emplace_back(TagInfo{id, name}); // Return as vector of TagInfo
                    }
                }
                return tags;
            }
            std::string query_string = "SELECT tag_id, name FROM Tags";

            if (nameFilter && !nameFilter->empty())
            {
                query_string += " WHERE name LIKE ?1 COLLATE NOCASE";
            }
            query_string += " ORDER BY name COLLATE NOCASE ASC;";

            // const_cast okay here.
            database::SqliteStatement stmt(const_cast<database::SqliteDatabase &>(m_db), query_string);
            if (!stmt.isValid())
            {
                spdlog::error("SqliteTagManager::getAllTags: Failed to prepare SELECT statement. DB error: {}", m_db.getLastError());
                return {};
            }

            if (nameFilter && !nameFilter->empty())
            {
                if (!stmt.addParam("%" + *nameFilter + "%"))
                {
                    spdlog::error("SqliteTagManager::getAllTags: Failed to bind nameFilter parameter. DB error: {}", m_db.getLastError());
                    return {};
                }
            }

            while (stmt.getNextResult())
            { // true means SQLITE_ROW
                TagId id = stmt.getInt64(0);
                std::string name = stmt.getText(1); // Assuming name is not null due to schema. Add isNull check if paranoid.
                tags.emplace_back(TagInfo{id, name});
            }

            // After loop, check if getNextResult() returned false due to an error or SQLITE_DONE.
            // isQueryEmpty() is true in both cases. Check for error message.
            if (!stmt.isQueryEmpty() || !m_db.getLastError().empty())
            {
                spdlog::error("SqliteTagManager::getAllTags: Error during query execution or loop termination. DB error: {}", m_db.getLastError());
                // Depending on severity, you might clear 'tags' or return what was gathered.
            }

            return tags;
        }

    } // namespace database
} // namespace jucyaudio