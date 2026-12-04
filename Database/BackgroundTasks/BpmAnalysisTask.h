#pragma once

#include <Database/BackgroundTasks/AudioAnalysis.h>
#include <Database/Includes/ILongRunningTask.h>
#include <Database/Includes/IWorkingSetManager.h>
#include <Database/Includes/TrackInfo.h>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace juce
{
    class AudioFormatManager;
}

namespace jucyaudio
{
    namespace database
    {
        namespace background_tasks
        {
            /// @brief Why BPM analysis did not analyze a track.
            enum class SkipReason
            {
                FileMissing, ///< There is no file at the track's path.
                Mp3PreCheck, ///< A policy, not a defect: Mp3QuickCheck's size or bitrate rule. Not marked BadFormat.
                NoDecoder,   ///< No audio format could open the file.
                ReadError    ///< The file opened, but reading or analyzing it threw.
            };

            /// @brief One track the analysis skipped, and why.
            struct SkippedTrack final
            {
                TrackInfo track;
                SkipReason reason{SkipReason::ReadError};
                std::string detail; ///< The exception text for ReadError; empty otherwise.
            };

            /// @brief What analyzing one file came to: its metadata, or why there is none.
            struct TrackAnalysis final
            {
                std::optional<AudioMetadata> metadata; ///< Set when the file was read and analyzed.
                SkipReason reason{SkipReason::ReadError}; ///< Why not, when metadata is empty.
                std::string detail;
            };

            /// @brief Open, read and analyze one file. Shared by BpmAnalysisTask and the background analyzer.
            /// @details Metadata with a BPM of 0 means the file decoded and no beat was found, not a failure.
            ///          No MP3 size/bitrate rule: BpmAnalysisTask applies that before calling this.
            ///          Takes the format manager so a test can register a format whose reader fails on
            ///          purpose; the callers pass one with the basic formats. Never throws.
            TrackAnalysis analyzeTrack(juce::AudioFormatManager &formats, const std::filesystem::path &path);

            /// @brief What the reason means, in words for the user.
            std::string_view describe(SkipReason reason);

            /// @brief Whether a track skipped for this reason is one to offer to take out of a working set.
            /// @details Not for Mp3PreCheck: those files are skipped by a size or bitrate rule, not broken.
            bool isRemovable(SkipReason reason);

            /// @brief The tracks to offer for removal, in the order they were skipped.
            std::vector<TrackId> removableTrackIds(const std::vector<SkippedTrack> &skipped);

            /// @brief "12 skipped: 3 file missing, 9 skipped by the MP3 size/bitrate rule." - counts per reason, in enum order.
            std::string summarizeSkippedTracks(const std::vector<SkippedTrack> &skipped);

            /// @brief Act on the user's answer to the skipped-tracks report.
            /// @details Confirmed: removes removableTrackIds(skipped) from @p workingSetId, and from no other
            ///          set. Not confirmed, or nothing removable: changes nothing.
            /// @return The number of tracks asked to be removed (0 if nothing was done), or nullopt if the removal failed.
            std::optional<size_t> applySkippedTracksChoice(IWorkingSetManager &workingSets,
                WorkingSetId workingSetId,
                const std::vector<SkippedTrack> &skipped,
                bool confirmed);

            /// @brief When the analysis coordinator writes a partial batch, and when it reports progress.
            ///
            /// Two clocks, kept apart. The coordinator used one timestamp for both, and the progress report
            /// every 500 ms reset it, so the 5 s partial commit never came due: results waited for a full
            /// batch of 100 or the end of the run, and a cancel threw away everything since the last full
            /// batch (#93).
            class BatchClock final
            {
            public:
                using Clock = std::chrono::steady_clock;

                explicit BatchClock(Clock::time_point start,
                    std::chrono::milliseconds commitEvery = std::chrono::seconds{5},
                    std::chrono::milliseconds reportEvery = std::chrono::milliseconds{500})
                    : m_lastCommit{start},
                      m_lastReport{start},
                      m_commitEvery{commitEvery},
                      m_reportEvery{reportEvery}
                {
                }

                bool commitDue(Clock::time_point now) const
                {
                    return now - m_lastCommit > m_commitEvery;
                }
                void committed(Clock::time_point now)
                {
                    m_lastCommit = now;
                }
                bool reportDue(Clock::time_point now) const
                {
                    return now - m_lastReport > m_reportEvery;
                }
                void reported(Clock::time_point now)
                {
                    m_lastReport = now;
                }

            private:
                Clock::time_point m_lastCommit;
                Clock::time_point m_lastReport;
                std::chrono::milliseconds m_commitEvery;
                std::chrono::milliseconds m_reportEvery;
            };

            struct BpmAnalysisTaskTestAccess;

            class BpmAnalysisTask final : public ILongRunningTask
            {
                // The self test runs the task on a clock it controls, with one worker.
                friend struct BpmAnalysisTaskTestAccess;

            public:
                explicit BpmAnalysisTask(std::vector<TrackInfo> trackInfos);
                ~BpmAnalysisTask() override = default;

                /// @brief Every track that was not analyzed, with the reason. Complete once the task has run.
                const std::vector<SkippedTrack> &getSkippedTracks() const
                {
                    return m_skippedTracks;
                }

            private:
                void run(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel) override;
                void runInternal(ProgressCallback progressCb, CompletionCallback completionCb, std::atomic<bool> &shouldCancel);

                std::vector<TrackInfo> m_trackInfos;
                std::vector<SkippedTrack> m_skippedTracks;

                // The clock the coordinator reads, and a worker count that overrides the core-count rule when
                // non-zero. Only the self test changes either.
                std::function<BatchClock::Clock::time_point()> m_now{[]()
                    {
                        return BatchClock::Clock::now();
                    }};
                unsigned int m_workerCount{0};
                // Called before each worker thread is started, with its index. Only the self test sets it, to make a
                // start fail the way std::thread's constructor can.
                std::function<void(size_t)> m_beforeWorkerStart{[](size_t) {}};
            };
        } // namespace background_tasks
    } // namespace database
} // namespace jucyaudio
