#pragma once

#include <Database/Includes/MixInfo.h>
#include <Database/Includes/TrackInfo.h>
#include <Database/TrackLibrary.h>
#include <Audio/Model/EQSettings.h>
#include <juce_events/juce_events.h>
#include <unordered_map>

namespace jucyaudio
{
    namespace audio
    {
        using namespace database;

        // This class is a simple data holder and loader for a mix project.
        // It is not a component and has no UI.
        //
        // It broadcasts a change whenever its rows change - each time getContentsGeneration() moves - so
        // a view built from them can rebuild itself rather than wait to be told by whoever changed them
        // (#37). The message is asynchronous and arrives on the message thread.
        class MixProjectLoader : public juce::ChangeBroadcaster
        {
        public:
            // Constructor loads all necessary data from the database.
            MixProjectLoader();
            virtual ~MixProjectLoader() = default;

            MixProjectLoader(const MixProjectLoader &) = delete;            // No copy
            MixProjectLoader &operator=(const MixProjectLoader &) = delete; // No assignment
            MixProjectLoader(MixProjectLoader &&) = delete;                 // No move
            MixProjectLoader &operator=(MixProjectLoader &&) = delete;      // No move assignment

            // Public method to explicitly reload data if needed
            bool loadMix(MixId mixId);
            bool reloadFromDatabase();

            /**
             * @brief Whether what this loader holds agrees with the database.
             *
             * True after a successful load, and also after a successful save - a save makes the
             * in-memory state authoritative, which is what lets a newly created mix be saved more than
             * once. So this is not "these tracks were read from the database"; it is "these tracks and
             * the database last agreed".
             *
             * False after a failed load. The tracks then still describe whatever was loaded before -
             * loadMix publishes nothing unless it succeeds, so pointers into them stay valid - but they
             * no longer describe the database, and writing them back would push a stale ordering over
             * whatever is really there.
             *
             * Kept here rather than in the editor because the loader is what every persistence path
             * has in its hand - the timeline writes the mix directly in several places without going
             * anywhere near the editor's save function.
             */
            bool isLoaded() const
            {
                return m_loaded;
            }

            /// @brief Counts the times this loader's set of rows has changed underneath its readers.
            ///
            /// A successful loadMix swaps in a new set of rows, and anything built from the old ones -
            /// the timeline's TrackViews above all - describes a mix that has moved on. Positions taken
            /// off such a view name rows by an order_in_mix somebody else now holds, so an edit made
            /// from it lands on the wrong track. isLoaded() cannot say this: a reload that succeeded
            /// leaves it true. Whoever caches anything derived from these rows records this number
            /// alongside and compares before acting on the cache.
            auto getContentsGeneration() const
            {
                return m_contentsGeneration;
            }

            // --- Public Accessors ---
            auto getMixId() const
            {
                return m_mixId;
            }

            auto &getMixTracks()
            {
                return m_mixTracks;
            }
            const auto &getMixTracks() const
            {
                return m_mixTracks;
            }
            
            auto& getMixInfo()
            {
                return m_mixInfo;
            }

            // Get/set master EQ settings for this mix
            const model::EQSettings& getMasterEQSettings() const { return m_masterEQSettings; }
            void setMasterEQSettings(const model::EQSettings& settings) { m_masterEQSettings = settings; }

            const TrackInfo *getTrackInfoForId(TrackId trackId) const
            {
                const auto it = m_trackInfosMap.find(trackId);
                return (it != m_trackInfosMap.end()) ? it->second : nullptr;
            }

            const TrackInfo *getTrackInfoForRow(RowIndex_t rowIndex) const
            {
                if (rowIndex >= static_cast<RowIndex_t>(m_mixTracks.size()))
                {
                    return nullptr; // Out of bounds
                }
                return getTrackInfoForId(m_mixTracks[rowIndex].trackId);
            }
            
            Duration_t calculateMixDuration() const;

            // Remove a concrete row from the in-memory mix state without reloading the full mix.
            bool removeTrackAtOrder(int orderInMix);

            // Move rows of the mix as one block, keeping their relative order.
            // @param rows The rows to move, by index into getMixTracks(); each once.
            // @param target Where the block goes, as an index into the list with those rows taken out
            //        (what a drop between two rows computes).
            // @return false, changing nothing, for a row out of range or given twice, or a target past the end.
            // By row, not by track id: a mix may hold a track more than once, and moving by track id moved
            // its first occurrence whichever one was dragged (#111).
            bool moveRows(const std::vector<int> &rows, int target);

            // Save the current mix state back to the database
            // @param mixManager The mix manager to use for saving
            // @return true if save was successful
            bool saveMix(const IMixManager& mixManager);

        private:
            void dumpContext(const char *file, int line) const;
            void rebuildTrackInfoMap();

            // Helper to construct the query args needed to fetch all tracks for this mix.
            TrackQueryArgs getMixTrackQueryArgs(MixId mixId) const
            {
                TrackQueryArgs args;
                args.mixId = mixId;
                args.usePaging = false; // We want all tracks in the mix
                return args;
            }

        protected:
            MixId m_mixId;
            MixInfo m_mixInfo;
            std::vector<MixTrack> m_mixTracks;
            /// @brief Bumped whenever a successful load, or an in-place removal, changes the rows; see getContentsGeneration().
            uint64_t m_contentsGeneration{0};
            /// @brief False until a load or a save succeeds; see isLoaded().
            bool m_loaded{false};
            /// @brief True once loadMix has been tried at all, successfully or not.
            ///
            /// Separates "this loader is building a new mix" from "this loader tried to read a mix
            /// and could not". Both have no tracks from the database; only the first may be saved.
            bool m_loadAttempted{false};
            std::vector<TrackInfo> m_trackInfos;
            std::unordered_map<TrackId, const TrackInfo *> m_trackInfosMap;
            model::EQSettings m_masterEQSettings; // Master EQ settings for this mix
        };
    } // namespace audio
} // namespace jucyaudio
