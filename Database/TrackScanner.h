#pragma once
#include <Database/Includes/Constants.h>
#include <Database/Includes/ILongRunningTask.h>
#include <Database/Includes/ITrackDatabase.h>
#include <Database/Scanners/Id3TagScanner.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace jucyaudio
{
    struct TrackCacheKey
    {
        FolderId parentId;
        std::string normalizedFilename;

        bool operator==(const TrackCacheKey &other) const
        {
            return parentId == other.parentId && normalizedFilename == other.normalizedFilename;
        }
    };
} // namespace jucyaudio

namespace std
{
    template <> struct hash<jucyaudio::TrackCacheKey>
    {
        size_t operator()(const jucyaudio::TrackCacheKey &k) const
        {
            return hash<jucyaudio::FolderId>()(k.parentId) ^ (hash<string>()(k.normalizedFilename) << 1);
        }
    };
} // namespace std

namespace jucyaudio
{
    namespace database
    {
        struct TrackScannerTestAccess;

        class TrackScanner final
        {
            // The self test replaces the file read, sets the reader count, and makes a reader start fail.
            friend struct TrackScannerTestAccess;

        public:
            // Non-owning pointer to the database, must outlive TrackScanner or
            // be managed carefully
            TrackScanner(ITrackDatabase &database);
            ~TrackScanner() = default;

            TrackScanner(const TrackScanner &) = delete;
            TrackScanner &operator=(const TrackScanner &) = delete;

            /// @param scannedRoots If given, receives the roots that were actually walked. A scan can
            ///        skip a root - one whose path cannot be reconstructed, or one that is gone, not a
            ///        directory, or not listable - and still succeed, because the roots that were
            ///        present really were scanned and their files really are accounted for. The
            ///        caller needs to know which is which: the alternative is stamping a root that
            ///        nobody looked at as freshly scanned.
            ///
            ///        Two conditions on it. Pass an empty set - ids are inserted, never cleared. And
            ///        read it only when this returns true: an id goes in when its root is accepted,
            ///        before the walk of that root finishes, so after a failure the set holds the
            ///        roots that were started rather than the ones that were completed. On failure
            ///        there is no per-root answer to be had, which is why the one caller records
            ///        nothing at all then.
            bool scan(const std::vector<FolderId> &folderIdsToScan,
                bool forceRescanAllFiles,
                bool removeMissingFiles,
                ProgressCallback progressCb,
                CompletionCallback completionCb,
                std::atomic<bool> *shouldCancel,
                std::unordered_set<FolderId> *scannedRoots = nullptr);

        private:
            bool scanLoop(const std::vector<FolderId> &foldersToScan, std::unordered_set<FolderId> *scannedRoots);

            ITrackDatabase &m_db;

            scanners::Id3TagScanner m_tagScanner;

            // Reads one file's tags on a reader thread: Id3TagScanner::readFile, unless the self test replaced it.
            std::function<ScannedFields(TrackInfo &, const std::filesystem::path &, std::vector<std::string> &)> m_readFile{
                &scanners::Id3TagScanner::readFile};
            // How many threads read tags at once, the scan's own included (#135). Measured on two SATA hard disks,
            // 1,200 MP3s each: 17.6 and 20.8 ms a file on one thread, 7.6 and 10.5 on eight, 7.2 and 9.4 on sixteen.
            // The disk serves queued reads in a better order than one at a time; the gain is past its knee at eight.
            unsigned int m_readThreads{8};
            // Called before each reader thread is started, with its index. Only the self test sets it, to make a
            // start fail the way std::thread's constructor can.
            std::function<void(size_t)> m_beforeReaderStart{[](size_t) {}};

            ProgressCallback m_progressCb{nullptr};
            CompletionCallback m_completionCb{nullptr};
            std::atomic<bool> *m_pShouldCancel{nullptr};
            std::chrono::steady_clock::time_point m_scanStartTime{};
            bool m_forceRescanAll{false};
            bool m_removeMissingFiles{false};
        };

    } // namespace database
} // namespace jucyaudio