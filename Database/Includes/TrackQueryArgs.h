// Tentative content for Engine/TrackQueryArgs.h
#pragma once
#include <Database/Includes/Constants.h>
#include <Utils/FilterParser.h>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace jucyaudio
{
    namespace database
    {
        constexpr size_t QUERY_PAGE_SIZE = 1024;

        struct TrackQueryArgs
        {
            std::vector<std::string> columns;
            std::vector<std::string> searchTerms;
            std::vector<SortOrderInfo> sortBy;
            RowIndex_t offset{0};

            WorkingSetId workingSetId{0};
            MixId mixId{0};
            bool usePaging{true};
            std::vector<FolderId> folderIds;        ///< Filter tracks by a list of parent folder IDs.
            bool recursive{false};                   ///< If true, also include tracks in all subfolders of folderIds.

            /// @brief If true, tracks of offline folders are part of the answer whatever the "show offline tracks"
            /// setting says. For a read that is about the library, not about what a view shows: a scan.
            bool includeOffline{false};

            /// @brief Structured filter criteria extracted from search string
            /// @details These filters are applied as SQL WHERE conditions in addition to FTS5 search
            std::vector<utils::FilterCriterion> filterCriteria;
        };

    } // namespace database
} // namespace jucyaudio