#pragma once
#include <Database/Includes/ITrackInfoScanner.h>
#include <Database/Includes/TrackInfo.h>
#include <Database/Includes/ITagManager.h>
#include <filesystem>
#include <string>
#include <vector>


namespace jucyaudio
{
    namespace database
    {
        namespace scanners
        {

            class Id3TagScanner final : public ITrackInfoScanner
            {
            public:
                Id3TagScanner(ITagManager& tagManager)
                    : m_tagManager{tagManager}
                {
                }

                /// @brief Reads the tags and audio properties of one file, and the genre names in its tag.
                /// @details Touches neither the database nor this object, so the scan runs it on several
                ///          threads at once (#135). The genres are names here; resolveGenres turns them into
                ///          tag ids. What it returns means what processTrack's does.
                static ScannedFields readFile(TrackInfo &trackInfo, const std::filesystem::path &trackPath, std::vector<std::string> &genreNames);

                /// @brief Adds the tag ids of these genre names to the track, creating the tags that are new.
                /// @details Goes through the tag manager, whose cache is not locked: on the scan's own thread.
                void resolveGenres(TrackInfo &trackInfo, const std::vector<std::string> &genreNames, const std::filesystem::path &trackPath);

            private:
                ScannedFields processTrack(TrackInfo &trackInfo, const std::filesystem::path &trackPath) override;

                ITagManager& m_tagManager; // Reference to the tag manager for tag operations   
            };

        } // namespace scanners
    } // namespace database
} // namespace jucyaudio