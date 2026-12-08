#include <Database/Scanners/Id3TagScanner.h>
#include <Utils/AssortedUtils.h>
#include <spdlog/spdlog.h>
#include "fileref.h"
#include "tag.h"
#include "taglib.h"
#include "tpropertymap.h"

namespace jucyaudio
{
    namespace database
    {
        namespace scanners
        {

            ScannedFields Id3TagScanner::processTrack(TrackInfo &trackInfo, const std::filesystem::path &trackPath)
            {
                std::vector<std::string> genreNames;
                const auto established = readFile(trackInfo, trackPath, genreNames);
                resolveGenres(trackInfo, genreNames, trackPath);
                return established;
            }

            ScannedFields Id3TagScanner::readFile(TrackInfo &trackInfo, const std::filesystem::path &trackPath, std::vector<std::string> &genreNames)
            {
                genreNames.clear();
                // TagLib uses C-style strings for paths, and often expects system native encoding.
                // On macOS/Linux, filePath.string() (UTF-8 if locale is UTF-8) is usually fine.
                // On Windows, TagLib might prefer wide strings or have specific UTF-8 path handling.
                // For TagLib, filePath.wstring() for Windows or filePath.string() for others is common.
                // Let's assume TagLib::FileRef handles path encoding reasonably.
                // filePath.c_str() is problematic if path contains non-ASCII and not UTF-8 aware.
                // Using native() for TagLib is often recommended.

                // Accurate, deliberately (#92). In TagLib 2.x Fast saves nothing on MP3 - a headerless MP3's
                // length comes from the first frame's bitrate and the stream size in both styles - while it
                // only looks for an ID3v2 tag at byte zero, so a tag after leading bytes would be missed and a
                // rescan would overwrite the stored title, artist and album with nothing. It also gives ADTS
                // AAC a length of 0.
                TagLib::FileRef f{trackPath.c_str(), true, TagLib::AudioProperties::Accurate};

                if (f.isNull() || !f.tag())
                {
                    spdlog::warn("TagLib: Could not read tags for: {}", pathToString(trackPath));
                    return ScannedFields::None;
                }

                auto established = ScannedFields::Tags;
                const auto tag = f.tag();
                trackInfo.title = tag->title().to8Bit(true); // to8Bit(true) for UTF-8
                trackInfo.artist_name = tag->artist().to8Bit(true);
                trackInfo.album_title = tag->album().to8Bit(true);
                trackInfo.year = tag->year();
                trackInfo.track_number = tag->track();

                trackInfo.tag_ids.clear(); // Clear existing tag IDs before adding new ones
                const auto genreFromTaglib = tag->genre();
                if (!genreFromTaglib.isEmpty())
                {
                    for (const auto &genreNameWithSpaces : splitString(genreFromTaglib.to8Bit(true), ";,/|"))
                    {
                        if (auto genreName{trimToString(genreNameWithSpaces)}; !genreName.empty())
                        {
                            genreNames.push_back(std::move(genreName));
                        }
                    }
                }
                // Extract Bandcamp URL from comments (example)
                //if (!tag->comment().isEmpty())
                //{
                    //std::string comment_str = tag->comment().to8Bit(true);
                    // Look for "bandcamp.com" in comment_str
                    // if (comment_str.find("bandcamp.com") != std::string::npos) {
                    //    info.user_notes += "\nBandcamp URL found in comments."; // Or extract the URL
                    // }
                //}

                // Audio Properties (TagLib can also provide these)
                // Separately reported, because it separately fails. A file can carry perfectly good
                // tags and still defeat the property reader - and the duration, samplerate, channels and
                // bitrate are then zeroes that say nothing about the file.
                //
                // A property object that reports no sample rate does not count as having read them.
                // TagLib hands one back for a file it could not decode at all - a truncated one, say -
                // with every field left at zero, and those zeroes are indistinguishable from an answer.
                // Claiming them overwrites a real duration, samplerate, channel count and bitrate with
                // nothing, which is the erasure this return value exists to prevent.
                //
                // The sample rate is the test rather than the length, because lengthInSeconds() truncates:
                // a genuine file shorter than a second reports zero, and that is not a failure to read.
                const auto properties = f.audioProperties();
                if (properties != nullptr && properties->sampleRate() > 0)
                {
                    trackInfo.duration = durationFromIntSeconds(properties->lengthInSeconds());
                    trackInfo.bitrate = properties->bitrate();
                    trackInfo.samplerate = properties->sampleRate();
                    trackInfo.channels = properties->channels();
                    established |= ScannedFields::AudioProperties;
                }
                else
                {
                    spdlog::warn("TagLib: read the tags of {} but not its audio properties; leaving those as they are.", pathToString(trackPath));
                }

                // Nothing at all, then - and the tag object was never evidence of a successful parse.
                //
                // TagLib hands back a non-null, empty tag for a malformed file as readily as for a real
                // one with no tags, so a tag pointer alone cannot tell those apart. What can: whether
                // anything about the audio was decodable. A file that yields no sample rate *and* an
                // empty tag was not read, and claiming Tags for it writes an empty title, artist, album,
                // year and track number over whatever the library had.
                //
                // The two halves that stay authoritative:
                //  - tags that actually say something are kept even when the properties failed, which is
                //    the whole reason these are reported separately;
                //  - an empty tag on a file whose audio decoded fine is a real answer - the file has no
                //    tags - and someone who deliberately cleared a title expects that to stick.
                if (!includes(established, ScannedFields::AudioProperties) && tag->isEmpty())
                {
                    spdlog::warn("TagLib: {} yielded neither audio properties nor any tag; treating it as unread rather than as blank.",
                        pathToString(trackPath));
                    return ScannedFields::None;
                }

                spdlog::debug("TagLib: Extracted tags for: {}", pathToString(trackPath));
                return established;
            }

            void Id3TagScanner::resolveGenres(TrackInfo &trackInfo, const std::vector<std::string> &genreNames, const std::filesystem::path &trackPath)
            {
                for (const auto &genreName : genreNames)
                {
                    const auto tagId = m_tagManager.getOrCreateTagId(genreName, true /* create if missing */);
                    if (!tagId)
                    {
                        spdlog::warn("Id3TagScanner: Could not get/create TagId for genre '{}' from file {}", genreName, pathToString(trackPath));
                    }
                    else if (std::ranges::find(trackInfo.tag_ids, *tagId) == trackInfo.tag_ids.end())
                    {
                        trackInfo.tag_ids.push_back(*tagId);
                    }
                }
            }

        } // namespace scanners
    } // namespace database
} // namespace jucyaudio
