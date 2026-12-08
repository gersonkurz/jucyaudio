#include <Database/Includes/ITagManager.h>
#include <Database/Includes/INavigationNode.h>
#include <Database/Includes/EQPreset.h>
#include <Database/Sqlite/SqliteDatabase.h>
#include <Database/Sqlite/SqliteStatement.h>
#include <Database/Sqlite/SqliteStatementConstruction.h>
#include <Database/Sqlite/SqliteTrackDatabase.h>
#include <Database/Sqlite/SqliteMixSummary.h>
#include <Database/Sqlite/SqliteTransaction.h>
#include <Database/Sqlite/SqliteAlbumManager.h>
#include <Database/Sqlite/SqliteWorkingSetManager.h>
#include <Utils/AssortedUtils.h>
#include <Utils/FilterParser.h>
#include <Utils/StringWriter.h>
#include <algorithm> // For std::reverse
#include <cassert>   // For assert
#include <cctype>    // For ::isdigit
#include <cstring>  // For std::memcmp/std::memcpy
#include <format>   // For the per-column album merge statements in the v31 migration
#include <ranges>
#include <span>
#include <spdlog/spdlog.h>
#include <unordered_map>

namespace
{
    using namespace jucyaudio;
    using namespace database;

    /// @brief True when a cached waveform blob is a thumbnail that decoded nothing.
    ///
    /// juce::AudioThumbnail reports isFullyLoaded() as true for a source it could not read -
    /// the test is numSamplesFinished >= totalSamples - samplesPerThumbSample, and 0 >= -2048 -
    /// so an empty thumbnail gets serialised and stored as though it were a real waveform. The
    /// result is a valid 52-byte header with no samples in it, which every caller then treats as
    /// a cache hit and never regenerates. That is how a track whose file was missing keeps a
    /// blank waveform after the file comes back.
    ///
    /// Read as bytes rather than through juce::AudioThumbnail: this layer has no JUCE dependency,
    /// and the header is a fixed little-endian layout - "jatm", samplesPerThumbSample as int32,
    /// then totalSamples as int64.
    bool isEmptyWaveformBlob(const std::vector<unsigned char> &blob)
    {
        static constexpr size_t headerSize = 16;
        static constexpr size_t totalSamplesOffset = 8;

        if (blob.size() < headerSize || std::memcmp(blob.data(), "jatm", 4) != 0)
        {
            // Not something this function understands. Left to the caller, which has always had to
            // cope with a blob juce::AudioThumbnail::loadFrom refuses.
            return false;
        }

        int64_t totalSamples = 0;
        std::memcpy(&totalSamples, blob.data() + totalSamplesOffset, sizeof(totalSamples));
        return totalSamples <= 0;
    }

    // Array of initial SQL statements for schema creation
    const char *maintenanceSqlStatements[] = {
        "PRAGMA optimize;",  // Optimize query planner statistics
        
        // FTS5 maintenance - rebuild the full-text search index
        // This ensures the index is completely accurate and up-to-date
        "INSERT INTO TracksSearchFTS(TracksSearchFTS) VALUES('rebuild');",
        
        // FTS5 maintenance - optimize the full-text search index
        // This merges b-tree structures in the FTS index for better performance
        "INSERT INTO TracksSearchFTS(TracksSearchFTS) VALUES('optimize');",
        
        "VACUUM;"  // Reclaim unused space and defragment the database file
    };

    // --- THIS IS THE FINAL, CORRECTED SCHEMA FOR A NEW DATABASE ---
    /**
     * @brief Initial genre vocabulary for the Albums.genres headline genre.
     *
     * Seeded from the top-level folder names under D:\MP3\Resorted - the curated, current-taste
     * vocabulary (ghetto-tech folded into ghettotech). The user can add to it from the UI; this is
     * only the starting point, deliberately not the union with the older D:\MP3\Tracks folder names.
     */
    const char *defaultGenreVocabulary[] = {
        "acid house",
        "acid techno",
        "alternative",
        "ambient",
        "atmospheric drum & bass",
        "blackgaze",
        "bleep techno",
        "braindance",
        "breakcore",
        "chillout",
        "coldwave",
        "crust punk",
        "dance",
        "dark ambient",
        "dark folk",
        "dark rock",
        "dark techno",
        "darkwave",
        "detroit techno",
        "deutsch punk",
        "dream pop",
        "dream punk",
        "drone rock",
        "dub",
        "ebm",
        "ebm oldskool",
        "electro",
        "electro oldschool",
        "electronic",
        "experimental",
        "folk-rock",
        "french",
        "french hip-hop",
        "funk",
        "garage rock",
        "ghettotech",
        "gothic",
        "grindcore",
        "hard rock",
        "hard techno",
        "heavy psych",
        "idm",
        "indie dance",
        "indie folk",
        "indie pop",
        "indie rock",
        "industrial",
        "krautrock",
        "martial",
        "metal",
        "minimal techno",
        "modern classical",
        "new wave",
        "noise pop",
        "noise rock",
        "oldschool acid",
        "oldschool breakbeat",
        "oldschool eurodance",
        "oldschool hiphop",
        "oldschool rave",
        "oldschool techno",
        "oldschool trance",
        "post-hardcore",
        "post-metal",
        "post-punk",
        "post-rock",
        "power electronics",
        "psychedelia",
        "psychedelic rock",
        "psychedelic trance",
        "punk rock",
        "rock",
        "sadcore",
        "screamo",
        "shoegaze",
        "slowcore",
        "sludge",
        "space rock",
        "stoner rock",
        "synth-punk",
        "synthpop",
        "synthwave",
        "tech house",
        "techno",
        "trance",
        "uk bass",
        "uk trance",
        "vaporwave",
        "witchhouse",
        "witchtrap",
    };

    /// @brief Collapses duplicate Tracks rows sharing (folder_id, filename) onto the lowest track_id,
    ///        remapping every reference, and puts UNIQUE(folder_id, filename) back afterwards.
    ///
    /// Written for the v24 migration and reused by v31, which merges duplicate folder rows and so
    /// moves tracks into a folder that may already hold a row for the same filename. The index has to
    /// come off before that move and go back on after this, which is the last two steps here.
    ///
    /// Only run it when there is something to collapse: the final step rebuilds the whole FTS index.
    const char *trackDedupeSteps[] = {
        "CREATE TEMP TABLE _dup_map AS "
        "SELECT t.track_id AS old_id, m.canonical_id FROM Tracks t "
        "JOIN (SELECT folder_id, filename, MIN(track_id) AS canonical_id FROM Tracks "
        "GROUP BY folder_id, filename HAVING COUNT(*) > 1) m "
        "ON t.folder_id = m.folder_id AND t.filename = m.filename WHERE t.track_id <> m.canonical_id;",
        "CREATE INDEX _dup_map_idx ON _dup_map(old_id);",
        "UPDATE MixTracks SET track_id=(SELECT canonical_id FROM _dup_map WHERE old_id=MixTracks.track_id) "
        "WHERE track_id IN (SELECT old_id FROM _dup_map);",
        "UPDATE TrackMarkers SET track_id=(SELECT canonical_id FROM _dup_map WHERE old_id=TrackMarkers.track_id) "
        "WHERE track_id IN (SELECT old_id FROM _dup_map);",
        "INSERT OR IGNORE INTO WorkingSetTracks(ws_id, track_id) "
        "SELECT ws_id,(SELECT canonical_id FROM _dup_map WHERE old_id=w.track_id) FROM WorkingSetTracks w "
        "WHERE w.track_id IN (SELECT old_id FROM _dup_map);",
        "DELETE FROM WorkingSetTracks WHERE track_id IN (SELECT old_id FROM _dup_map);",
        "INSERT OR IGNORE INTO TrackTags(track_id, tag_id) "
        "SELECT (SELECT canonical_id FROM _dup_map WHERE old_id=g.track_id),tag_id FROM TrackTags g "
        "WHERE g.track_id IN (SELECT old_id FROM _dup_map);",
        "DELETE FROM TrackTags WHERE track_id IN (SELECT old_id FROM _dup_map);",
        "DELETE FROM WaveformCache WHERE track_id IN (SELECT old_id FROM _dup_map);",
        "DELETE FROM Tracks WHERE track_id IN (SELECT old_id FROM _dup_map);",
        "DROP TABLE _dup_map;",
        "DROP INDEX IF EXISTS idx_tracks_parent_filename;",
        "CREATE UNIQUE INDEX idx_tracks_parent_filename ON Tracks(folder_id, filename);",
        "INSERT INTO TracksSearchFTS(TracksSearchFTS) VALUES('rebuild');",
    };

    /// @brief Runs trackDedupeSteps, leaving out the steps whose tables this database does not have.
    ///
    /// The steps were written for a database that migrated its way up, and three of them touch tables
    /// that only the v4, v11 and v12 rungs create: TrackMarkers, WaveformCache and the FTS index.
    /// initialSqlStatements created none of the three until v32, so a database created from scratch
    /// anywhere between has none of them, and running the steps unguarded against one fails on "no
    /// such table".
    ///
    /// That is not hypothetical. A database created fresh at v12 - the shape Tests/SchemaV12Fixture.h
    /// freezes - died here at the v24 rung and stopped the whole ladder at 23, leaving a library the
    /// application could no longer finish upgrading, on every later start. v31 already skipped the
    /// steps it could not run; v24 ran the same array without the guard, and nothing noticed because
    /// no test had ever sent a genuinely old database up the ladder.
    ///
    /// So the guard lives with the steps, and both rungs go through here.
    bool runTrackDedupeSteps(SqliteDatabase &db)
    {
        // Every table the steps touch that a database might not have, with the rung that created it:
        // TrackMarkers (v4), WaveformCache (v11) and TracksSearchFTS (v12). The rest - Tracks,
        // MixTracks, WorkingSetTracks, TrackTags - have been there since the first version, so their
        // absence would be corruption rather than age and should fail loudly.
        //
        // A list, and not two hardcoded flags, because two was already wrong: the guard covered
        // TrackMarkers and the FTS index and not WaveformCache, so a v12 database got one step further
        // and died on the next one. Anything added to the steps that touches a table introduced by a
        // rung belongs in here.
        constexpr const char *optionalTables[]{"TrackMarkers", "WaveformCache", "TracksSearchFTS"};

        std::vector<std::string_view> missing;
        for (const char *table : optionalTables)
        {
            if (!db.doesTableExist(table))
            {
                missing.push_back(table);
            }
        }

        for (const char *step : trackDedupeSteps)
        {
            const std::string_view sql{step};
            const auto absent = std::ranges::find_if(missing,
                [sql](const std::string_view table)
                {
                    return sql.find(table) != std::string_view::npos;
                });
            if (absent != missing.end())
            {
                spdlog::warn("De-duplication: skipping a step, this database has no {}: {}", *absent, sql);
                continue;
            }

            if (!db.execute(step))
            {
                return false;
            }
        }
        return true;
    }

    /// @brief The objects that used to exist only inside a migration rung.
    ///
    /// TrackMarkers (v4), idx_tracks_status (v5), WaveformCache (v11), the search tables and their
    /// triggers (v12, v25), MixMarkers (v16), EQPresets (v17) and ReverbPresets (v18) were each added
    /// to the ladder and never to the schema a new database is built from. A new database is stamped at the latest
    /// version and skips the ladder entirely, so every library created since has been missing all of
    /// them - and full-text search, track markers, mix markers and the EQ/reverb presets do not
    /// degrade without their tables, they fail.
    ///
    /// One array, run from two places: the new-database path in createTablesIfNeeded, and the v32 rung
    /// that repairs the databases already created without them. The same statements, not merely
    /// equivalent ones, so a fresh database and a repaired one hold byte-identical definitions of
    /// these objects by construction rather than by two texts being kept in step by hand.
    ///
    /// The migration self test has the whole-ladder check that goes with this: Tests/SchemaV12Fixture.h
    /// freezes the schema a new database really had at v12, in both of the shapes it covers, and
    /// the suite runs each up every rung and compares the result against a freshly created database
    /// object by object. That is what catches an object living in only one of the two places - as the
    /// v6 primary key on MixTracks did, unseen, for as long as nothing compared them.
    ///
    /// Everything here is IF NOT EXISTS, because the repair runs against databases that have some of
    /// it (anything that migrated up through the ladder) and databases that have none of it.
    const char *convergenceSqlStatements[] = {
        R"SQL(
        CREATE TABLE IF NOT EXISTS TrackMarkers (
            marker_id  INTEGER PRIMARY KEY AUTOINCREMENT,
            track_id   INTEGER NOT NULL,
            position_ms INTEGER NOT NULL,
            comment    TEXT NOT NULL,
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL,
            color      TEXT,
            emoji      TEXT,
            FOREIGN KEY (track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_trackmarkers_track_id ON TrackMarkers (track_id);",
        "CREATE INDEX IF NOT EXISTS idx_tracks_status ON Tracks (status);",
        R"SQL(
        CREATE TABLE IF NOT EXISTS MixMarkers (
            marker_id  INTEGER PRIMARY KEY AUTOINCREMENT,
            mix_id     INTEGER NOT NULL,
            position_ms INTEGER NOT NULL,
            comment    TEXT NOT NULL,
            color      TEXT,
            emoji      TEXT,
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL,
            FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_mix_markers_mix_id ON MixMarkers(mix_id);",
        "CREATE INDEX IF NOT EXISTS idx_mix_markers_position ON MixMarkers(mix_id, position_ms);",
        R"SQL(
        CREATE TABLE IF NOT EXISTS EQPresets (
            preset_id     INTEGER PRIMARY KEY,
            name          TEXT NOT NULL UNIQUE,
            is_deletable  INTEGER NOT NULL DEFAULT 1,
            settings_json TEXT NOT NULL
        );)SQL",
        R"SQL(
        CREATE TABLE IF NOT EXISTS ReverbPresets (
            preset_id     INTEGER PRIMARY KEY,
            name          TEXT NOT NULL UNIQUE,
            is_deletable  INTEGER NOT NULL DEFAULT 1,
            settings_json TEXT NOT NULL,
            created_at    TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
            updated_at    TIMESTAMP DEFAULT CURRENT_TIMESTAMP
        );)SQL",
        // The search content table, then the FTS index over it, then the triggers - in that order,
        // because CREATE TRIGGER checks that the table it fires on exists.
        R"SQL(
        CREATE TABLE IF NOT EXISTS TracksSearchData (
            track_id       INTEGER PRIMARY KEY,
            search_content TEXT NOT NULL,
            FOREIGN KEY (track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
        );)SQL",
        R"SQL(
        CREATE VIRTUAL TABLE IF NOT EXISTS TracksSearchFTS USING fts5(
            search_content,
            content='TracksSearchData',
            content_rowid='track_id',
            tokenize='unicode61'
        );)SQL",
        R"SQL(
        CREATE TRIGGER IF NOT EXISTS tracks_search_insert
        AFTER INSERT ON Tracks
        BEGIN
            INSERT INTO TracksSearchData (track_id, search_content)
            SELECT
                NEW.track_id,
                COALESCE(NEW.title, '') || ' ' ||
                COALESCE(NEW.artist_name, '') || ' ' ||
                COALESCE(NEW.album_title, '') || ' ' ||
                COALESCE(NEW.filename, '') || ' ' ||
                COALESCE((SELECT root_path FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                COALESCE((SELECT name FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                COALESCE(
                    (SELECT GROUP_CONCAT(Tags.name, ' ')
                     FROM TrackTags tt
                     JOIN Tags ON tt.tag_id = Tags.tag_id
                     WHERE tt.track_id = NEW.track_id),
                    ''
                );
        END;)SQL",
        R"SQL(
        CREATE TRIGGER IF NOT EXISTS tracks_search_update
        AFTER UPDATE OF title, artist_name, album_title, filename, folder_id ON Tracks
        BEGIN
            UPDATE TracksSearchData
            SET search_content = (
                SELECT
                    COALESCE(NEW.title, '') || ' ' ||
                    COALESCE(NEW.artist_name, '') || ' ' ||
                    COALESCE(NEW.album_title, '') || ' ' ||
                    COALESCE(NEW.filename, '') || ' ' ||
                    COALESCE((SELECT root_path FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                    COALESCE((SELECT name FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                    COALESCE(
                        (SELECT GROUP_CONCAT(Tags.name, ' ')
                         FROM TrackTags tt
                         JOIN Tags ON tt.tag_id = Tags.tag_id
                         WHERE tt.track_id = NEW.track_id),
                        ''
                    )
            )
            WHERE track_id = NEW.track_id;
        END;)SQL",
        R"SQL(
        CREATE TRIGGER IF NOT EXISTS tracks_search_delete
        AFTER DELETE ON Tracks
        BEGIN
            DELETE FROM TracksSearchData WHERE track_id = OLD.track_id;
        END;)SQL",
        R"SQL(
        CREATE TRIGGER IF NOT EXISTS tracktags_search_insert
        AFTER INSERT ON TrackTags
        BEGIN
            UPDATE TracksSearchData
            SET search_content = (
                SELECT
                    COALESCE(t.title, '') || ' ' ||
                    COALESCE(t.artist_name, '') || ' ' ||
                    COALESCE(t.album_title, '') || ' ' ||
                    COALESCE(t.filename, '') || ' ' ||
                    COALESCE(f.root_path, '') || ' ' ||
                    COALESCE(f.name, '') || ' ' ||
                    COALESCE(
                        (SELECT GROUP_CONCAT(Tags.name, ' ')
                         FROM TrackTags tt
                         JOIN Tags ON tt.tag_id = Tags.tag_id
                         WHERE tt.track_id = NEW.track_id),
                        ''
                    )
                FROM Tracks t
                LEFT JOIN Folders f ON t.folder_id = f.folder_id
                WHERE t.track_id = NEW.track_id
            )
            WHERE track_id = NEW.track_id;
        END;)SQL",
        R"SQL(
        CREATE TRIGGER IF NOT EXISTS tracktags_search_delete
        AFTER DELETE ON TrackTags
        BEGIN
            UPDATE TracksSearchData
            SET search_content = (
                SELECT
                    COALESCE(t.title, '') || ' ' ||
                    COALESCE(t.artist_name, '') || ' ' ||
                    COALESCE(t.album_title, '') || ' ' ||
                    COALESCE(t.filename, '') || ' ' ||
                    COALESCE(f.root_path, '') || ' ' ||
                    COALESCE(f.name, '') || ' ' ||
                    COALESCE(
                        (SELECT GROUP_CONCAT(Tags.name, ' ')
                         FROM TrackTags tt
                         JOIN Tags ON tt.tag_id = Tags.tag_id
                         WHERE tt.track_id = OLD.track_id),
                        ''
                    )
                FROM Tracks t
                LEFT JOIN Folders f ON t.folder_id = f.folder_id
                WHERE t.track_id = OLD.track_id
            )
            WHERE track_id = OLD.track_id;
        END;)SQL",
        // TracksSearchData maintains the content table; these keep the external-content FTS index in
        // step with it. Without them nothing added by a scan is ever searchable - see the v25 rung.
        R"SQL(CREATE TRIGGER IF NOT EXISTS tracksdata_fts_ai AFTER INSERT ON TracksSearchData BEGIN
                            INSERT INTO TracksSearchFTS(rowid, search_content) VALUES (new.track_id, new.search_content);
                        END;)SQL",
        R"SQL(CREATE TRIGGER IF NOT EXISTS tracksdata_fts_ad AFTER DELETE ON TracksSearchData BEGIN
                            INSERT INTO TracksSearchFTS(TracksSearchFTS, rowid, search_content) VALUES ('delete', old.track_id, old.search_content);
                        END;)SQL",
        R"SQL(CREATE TRIGGER IF NOT EXISTS tracksdata_fts_au AFTER UPDATE ON TracksSearchData BEGIN
                            INSERT INTO TracksSearchFTS(TracksSearchFTS, rowid, search_content) VALUES ('delete', old.track_id, old.search_content);
                            INSERT INTO TracksSearchFTS(rowid, search_content) VALUES (new.track_id, new.search_content);
                        END;)SQL",
        // Moved here from initialSqlStatements rather than copied, so there is one definition of the
        // table and a new database and a repaired one hold the same text. The v11 rung creates it too,
        // for databases old enough to run that rung - but a database created from scratch at v12, when
        // initialSqlStatements did not yet have it, is past v11 and never gets it from anywhere. The
        // whole-ladder check in the migration self test is what found that.
        R"SQL(
        CREATE TABLE IF NOT EXISTS WaveformCache (
            track_id INTEGER PRIMARY KEY NOT NULL,
            waveform_blob BLOB NOT NULL,
            FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
        );)SQL",
    };

    const char *initialSqlStatements[] = {
        "PRAGMA foreign_keys = ON;",
        R"SQL(
        CREATE TABLE IF NOT EXISTS Folders (
            folder_id   INTEGER PRIMARY KEY,
            parent_id   INTEGER,
            name        TEXT NOT NULL,
            root_path   TEXT,
            track_count INTEGER,
            actual_path TEXT,
            FOREIGN KEY (parent_id) REFERENCES Folders(folder_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_folders_parent_name ON Folders(parent_id, name);",
        // UNIQUE so one directory is one Folders row. Nothing used to say that, and the cost of a
        // second row for a path that already has one does not stay small: buildCacheIfNeeded refuses
        // to finish a cache holding two rows for one path, so from the first duplicate onwards the
        // cache can never be rebuilt, every lookup misses, and every folder touched after that gets
        // another row of its own.
        //
        // NULL is left unconstrained, which SQLite gives for free by treating NULLs as distinct:
        // rows old enough to have no computed path exist, and buildCacheIfNeeded fills them in. It
        // detects a collision between two of them itself, before it writes either, so such a pair
        // never reaches this index. An empty string would collide where NULL does not, which is why
        // the v31 migration turns the blanks into NULLs and addFolder refuses an empty path.
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_folders_root_path ON Folders(root_path);",
        R"SQL(
        CREATE TABLE IF NOT EXISTS Albums (
            album_id INTEGER PRIMARY KEY AUTOINCREMENT,
            album_artist TEXT,
            title TEXT NOT NULL,
            year INTEGER,
            folder_id INTEGER NOT NULL,
            genres TEXT,
            moods TEXT,
            tags TEXT,
            bandcamp_url TEXT,
            bitrate INTEGER,
            created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
            updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
            FOREIGN KEY (folder_id) REFERENCES Folders(folder_id) ON DELETE CASCADE
        );)SQL",
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_albums_title_folder ON Albums(title, folder_id);",
        // Leading on folder_id, for getAlbumsInFolder and the cascade from Folders (v36).
        "CREATE INDEX IF NOT EXISTS idx_albums_folder ON Albums(folder_id);",
        R"SQL(
        CREATE TABLE IF NOT EXISTS Tracks (
            track_id            INTEGER PRIMARY KEY,
            folder_id           INTEGER NOT NULL,
            filename            TEXT NOT NULL,
            last_modified_fs    INTEGER,
            filesize_bytes      INTEGER,
            date_added          INTEGER,
            last_scanned        INTEGER,
            title               TEXT,
            artist_name         TEXT,
            album_title         TEXT,
            album_artist_name   TEXT,
            track_number        INTEGER,
            disc_number         INTEGER,
            year                INTEGER,
            duration            INTEGER,
            samplerate          INTEGER,
            channels            INTEGER,
            bitrate             INTEGER,
            codec_name          TEXT,
            bpm                 INTEGER,
            intro_end           INTEGER,
            outro_start         INTEGER,
            key_string          TEXT,
            beat_locations_json TEXT,
            rating              INTEGER DEFAULT 0,
            liked_status        INTEGER DEFAULT 0,
            play_count          INTEGER DEFAULT 0,
            last_played         INTEGER,
            internal_content_hash TEXT,
            user_notes          TEXT,
            is_missing          INTEGER DEFAULT 0,
            status              TEXT NOT NULL DEFAULT 'unknown',
            album_id            INTEGER,
            FOREIGN KEY (folder_id) REFERENCES Folders(folder_id) ON DELETE CASCADE,
            FOREIGN KEY (album_id) REFERENCES Albums(album_id) ON DELETE SET NULL
        );)SQL",
        // UNIQUE so one physical file is one track row (overlapping roots / re-scans can't duplicate).
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_tracks_parent_filename ON Tracks(folder_id, filename);",
        "CREATE INDEX IF NOT EXISTS idx_tracks_artist ON Tracks (artist_name COLLATE NOCASE);",
        "CREATE INDEX IF NOT EXISTS idx_tracks_album ON Tracks (album_title COLLATE NOCASE);",
        "CREATE INDEX IF NOT EXISTS idx_tracks_title ON Tracks (title COLLATE NOCASE);",
        "CREATE INDEX IF NOT EXISTS idx_tracks_bpm ON Tracks (bpm);",
        // Note: idx_tracks_rating and idx_tracks_liked_status removed in v22 (unused)
        "CREATE INDEX IF NOT EXISTS idx_tracks_album_id ON Tracks(album_id);",
        // Covers the unfiltered count/size/duration aggregate, which otherwise reads every Tracks row (v36).
        "CREATE INDEX IF NOT EXISTS idx_tracks_stats ON Tracks(filesize_bytes, duration);",
        // A page sorted by date added, walked backwards for the newest first; without it SQLite sorts the whole
        // table for each page, about 3.7 s on 1.5 million tracks (v37, #202).
        "CREATE INDEX IF NOT EXISTS idx_tracks_date_added ON Tracks(date_added);",
        R"SQL(CREATE TABLE IF NOT EXISTS Tags (tag_id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE);)SQL",
        R"SQL(
        CREATE TABLE IF NOT EXISTS TrackTags (
            track_id INTEGER NOT NULL, tag_id INTEGER NOT NULL, PRIMARY KEY (track_id, tag_id),
            FOREIGN KEY (track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE,
            FOREIGN KEY (tag_id) REFERENCES Tags(tag_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_tracktags_tag_id ON TrackTags(tag_id);",
        R"SQL(CREATE TABLE IF NOT EXISTS Genres (genre_id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE);)SQL",
        R"SQL(CREATE TABLE IF NOT EXISTS SchemaInfo (key TEXT PRIMARY KEY, value TEXT);)SQL",
        R"SQL(
        CREATE TABLE IF NOT EXISTS WorkingSets(
            ws_id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE,
            timestamp INTEGER, sort_order TEXT, next_mix_number INTEGER DEFAULT 1
        );)SQL",
        R"SQL(
        CREATE TABLE IF NOT EXISTS WorkingSetTracks(
            ws_id INTEGER NOT NULL, track_id INTEGER NOT NULL, position INTEGER, PRIMARY KEY(ws_id, track_id),
            FOREIGN KEY(ws_id) REFERENCES WorkingSets(ws_id) ON DELETE CASCADE,
            FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_workingsettracks_position ON WorkingSetTracks(ws_id, position);",
        // Leading on track_id, for the cascade from Tracks: the primary key leads on ws_id (v36).
        "CREATE INDEX IF NOT EXISTS idx_workingsettracks_track ON WorkingSetTracks(track_id);",
        R"SQL(
        CREATE TABLE IF NOT EXISTS Mixes(
            mix_id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE, timestamp INTEGER,
            track_count INTEGER, total_length INTEGER, source_ws_id INTEGER, status TEXT DEFAULT 'New',
            undo_stack_position INTEGER DEFAULT 0,
            exported_at INTEGER,
            export_folder TEXT,
            pending_export_settings TEXT,
            FOREIGN KEY(source_ws_id) REFERENCES WorkingSets(ws_id)
        );)SQL",
        R"SQL(
        CREATE TABLE IF NOT EXISTS MixTracks(
            mix_id INTEGER NOT NULL, 
            track_id INTEGER NOT NULL, 
            order_in_mix INTEGER NOT NULL,
            mix_data TEXT NOT NULL,
            FOREIGN KEY(mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE,
            FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_mixtracks_mix_order ON MixTracks(mix_id, order_in_mix);",
        "CREATE INDEX IF NOT EXISTS idx_mixtracks_track ON MixTracks(track_id);",

        // What a mix contained when it was exported, kept so it survives the loss of what it describes.
        //
        // Note the deliberate asymmetry against MixTracks above: mix_id carries a cascading foreign key,
        // track_id carries none at all.
        //
        // A track_id foreign key would cascade exactly when a track is deleted, destroying the rows whose
        // whole purpose is to outlive that deletion - which is how mixes silently lost tracks in the first
        // place. Here track_id is data, not a reference: a record of which id this used to be. It cannot be
        // trusted as identity either, because Tracks.track_id is INTEGER PRIMARY KEY without AUTOINCREMENT
        // and SQLite reuses the highest deleted rowid.
        //
        // mix_id is different. Deleting a track leaves the Mixes row alone, so this key cannot fire in the
        // case being protected against; it fires only when the mix itself is deliberately deleted, which is
        // what we want, and it closes the same id-reuse hole structurally rather than by convention.
        R"SQL(
        CREATE TABLE IF NOT EXISTS MixRecovery(
            mix_id          INTEGER NOT NULL,
            order_in_mix    INTEGER NOT NULL,
            captured_at     INTEGER NOT NULL,
            mix_name        TEXT NOT NULL,
            total_duration  INTEGER,
            track_id        INTEGER,
            artist_name     TEXT,
            album_title     TEXT,
            title           TEXT,
            filename        TEXT,
            folder_path     TEXT,
            duration        INTEGER,
            filesize_bytes  INTEGER,
            bpm             INTEGER,
            mix_data        TEXT,
            -- 0 when the mix was already missing rows when this was captured, so the record
            -- describes what survived rather than the whole mix. Defaults to 1: every row
            -- written before this column existed came from a capture that refused anything
            -- incomplete, so they are all whole by construction.
            is_complete     INTEGER NOT NULL DEFAULT 1,
            -- Where the mix said the track was, as opposed to where it sits in this record. The
            -- two differ only for a damaged mix, where the jumps are the evidence of what was
            -- lost. Nullable: rows written before this column existed do not know, though the
            -- v30 migration fills it in for them, since order_in_mix was the source value then.
            source_order_in_mix INTEGER,
            -- When this entry was last put back into the mix, after a scan found its file again (#35). NULL
            -- until then. A track only counts as having come back if it was added after both the capture and
            -- this, so a restored track the user later takes out of the mix is not put back by every scan
            -- that follows. A time rather than a track id: ids are reused. Cleared by a new capture.
            restored_at INTEGER,
            PRIMARY KEY (mix_id, order_in_mix),
            FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_mixrecovery_track ON MixRecovery(track_id);",
        // filename + filesize is the fingerprint for recognising a file that moved: a folder reorganisation
        // moves folders without renaming files, and internal_content_hash is empty for every track in the
        // library, so there is no real hash to match on. A candidate key, never proof on its own.
        "CREATE INDEX IF NOT EXISTS idx_mixrecovery_fileident ON MixRecovery(filename, filesize_bytes);",
        // Note: MixUndoHistory table removed in v22 (was never used - undo is in-memory)
        R"SQL(
        CREATE TABLE IF NOT EXISTS ExportFolders (
            folder_id INTEGER PRIMARY KEY,
            name TEXT NOT NULL UNIQUE COLLATE NOCASE,
            display_order INTEGER,
            created_at INTEGER NOT NULL,
            description TEXT
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_export_folders_order ON ExportFolders(display_order);",
        "CREATE TABLE IF NOT EXISTS LibraryRoots (root_id INTEGER PRIMARY KEY, path TEXT UNIQUE NOT NULL, file_count INTEGER DEFAULT 0, last_scanned INTEGER);",
        R"SQL(
        CREATE TABLE IF NOT EXISTS MasterChainPlugins (
            order_index INTEGER PRIMARY KEY,
            plugin_format TEXT NOT NULL,
            identifier TEXT NOT NULL,
            name TEXT,
            manufacturer TEXT,
            version TEXT,
            is_enabled INTEGER NOT NULL DEFAULT 1,
            state_blob BLOB
        );)SQL",
        "CREATE INDEX IF NOT EXISTS idx_masterchain_identifier ON MasterChainPlugins(plugin_format, identifier);",
    };

    TrackInfo trackInfoFromStatement(const SqliteStatement &stmt)
    {
        TrackInfo info{};
        int col = 0;
        info.trackId = stmt.getInt64(col++);
        info.folderId = stmt.getInt64(col++);
        if (!stmt.isNull(col))
            info.filename = stmt.getText(col);
        col++;
        info.last_modified_fs = timestampFromInt64(stmt.getInt64(col++));
        info.filesize_bytes = static_cast<std::uintmax_t>(stmt.getInt64(col++));
        info.date_added = timestampFromInt64(stmt.getInt64(col++));
        info.last_scanned = timestampFromInt64(stmt.getInt64(col++));
        if (!stmt.isNull(col))
            info.title = stmt.getText(col);
        col++;
        if (!stmt.isNull(col))
            info.artist_name = stmt.getText(col);
        col++;
        if (!stmt.isNull(col))
            info.album_title = stmt.getText(col);
        col++;
        if (!stmt.isNull(col))
            info.album_artist_name = stmt.getText(col);
        col++;
        info.track_number = stmt.getInt32(col++);
        info.disc_number = stmt.getInt32(col++);
        info.year = stmt.getInt32(col++);
        info.duration = durationFromInt64(stmt.getInt64(col++));
        info.samplerate = stmt.getInt32(col++);
        info.channels = stmt.getInt32(col++);
        info.bitrate = stmt.getInt32(col++);
        if (!stmt.isNull(col))
            info.codec_name = stmt.getText(col);
        ++col;
        if (stmt.isNull(col))
            info.bpm = std::nullopt;
        else
            info.bpm = stmt.getInt32(col);
        ++col;
        if (stmt.isNull(col))
            info.intro_end = std::nullopt;
        else
            info.intro_end = durationFromInt64(stmt.getInt64(col));
        ++col;
        if (stmt.isNull(col))
            info.outro_start = std::nullopt;
        else
            info.outro_start = durationFromInt64(stmt.getInt64(col));
        ++col;
        if (!stmt.isNull(col))
            info.key_string = stmt.getText(col);
        col++;
        if (!stmt.isNull(col))
            info.beat_locations_json = stmt.getText(col);
        col++;
        col++; // Skip rating (unused)
        col++; // Skip liked_status (unused)
        info.play_count = stmt.getInt32(col++);
        info.last_played = timestampFromInt64(stmt.getInt64(col++));
        if (!stmt.isNull(col))
            info.internal_content_hash = stmt.getText(col);
        col++;
        col++; // Skip user_notes (unused)
        info.is_missing = stmt.getInt32(col++) != 0;

        // Read status field
        if (!stmt.isNull(col))
        {
            const auto statusStr = stmt.getText(col);
            if (statusStr == "ok")
                info.status = TrackStatus::Ok;
            else if (statusStr == "bad_format")
                info.status = TrackStatus::BadFormat;
            else
            {
                assert(info.status == TrackStatus::Unknown);
            }
                
        }
        col++;

        return info;
    }

    bool bindTrackInfoToStatement(SqliteStatement &stmt, const TrackInfo &info, bool forUpdate = false)
    {
        bool ok = true;
        ok &= stmt.addParam(info.folderId);
        ok &= stmt.addParam(info.filename);
        ok &= stmt.addParam(timestampToInt64(info.last_modified_fs));
        ok &= stmt.addParam(static_cast<int64_t>(info.filesize_bytes));
        ok &= stmt.addParam(timestampToInt64(info.date_added));
        ok &= stmt.addParam(timestampToInt64(info.last_scanned));
        ok &= stmt.addParam(info.title);
        ok &= stmt.addParam(info.artist_name);
        ok &= stmt.addParam(info.album_title);
        ok &= stmt.addParam(info.album_artist_name);
        ok &= stmt.addParam(info.track_number);
        ok &= stmt.addParam(info.disc_number);
        ok &= stmt.addParam(info.year);
        ok &= stmt.addParam(durationToInt64(info.duration));
        ok &= stmt.addParam(info.samplerate);
        ok &= stmt.addParam(info.channels);
        ok &= stmt.addParam(info.bitrate);
        ok &= stmt.addParam(info.codec_name);
        ok &= info.bpm.has_value() ? stmt.addParam((int64_t)info.bpm.value()) : stmt.addNullParam();
        ok &= info.intro_end.has_value() ? stmt.addParam(durationToInt64(info.intro_end.value())) : stmt.addNullParam();
        ok &= info.outro_start.has_value() ? stmt.addParam(durationToInt64(info.outro_start.value())) : stmt.addNullParam();
        ok &= stmt.addParam(info.key_string);
        ok &= stmt.addParam(info.beat_locations_json);
        ok &= stmt.addParam(0); // rating (unused, kept in DB for compatibility)
        ok &= stmt.addParam(0); // liked_status (unused, kept in DB for compatibility)
        ok &= stmt.addParam(info.play_count);
        ok &= stmt.addParam(timestampToInt64(info.last_played));
        ok &= stmt.addParam(info.internal_content_hash);
        ok &= stmt.addParam(std::string{}); // user_notes (unused, kept in DB for compatibility)
        ok &= stmt.addParam(info.is_missing ? 1 : 0);

        // Add status field
        std::string statusStr;
        switch (info.status)
        {
        case TrackStatus::Unknown:
            statusStr = "unknown";
            break;
        case TrackStatus::Ok:
            statusStr = "ok";
            break;
        case TrackStatus::BadFormat:
            statusStr = "bad_format";
            break;
        }
        ok &= stmt.addParam(statusStr);

        if (forUpdate)
        {
            ok &= stmt.addParam(info.trackId); // For the WHERE track_id = ?
        }
        if (!ok)
        {
            spdlog::error("Failed to bind one or more parameters for TrackInfo: {}", pathToString(info.reconstructFullPath()));
        }
        return ok;
    }

} // anonymous namespace

namespace jucyaudio
{
    namespace database
    {

        SqliteTrackDatabase::SqliteTrackDatabase()
            : m_db{},
              m_tagManager{m_db},
              m_mixManager{m_db},
              m_libraryRoootManager{m_db},
              m_workingSetManager{m_db},
              m_folderDatabase{m_db},
              m_markerManager{m_db},
              m_mixMarkerManager{m_db},
              m_albumManager{m_db},
              m_eqPresetManager{m_db},
              m_reverbPresetManager{m_db},
              m_masterPluginChainManager{m_db},
              m_databaseFilePath{},
              m_lastErrorMessage{}

        {
            spdlog::debug("SqliteTrackDatabase created.");
        }

        SqliteTrackDatabase::~SqliteTrackDatabase()
        {
            close(); // m_db.close() will be called by SqliteDatabase destructor //-V1053
                     // if not already
            spdlog::debug("SqliteTrackDatabase destroyed.");
        }

        IFolderDatabase &SqliteTrackDatabase::getFolderDatabase() const
        {
            assert(isOpen() && "Cannot get folder database when database is not open");
            return m_folderDatabase; // Return reference to the tag manager
        }

        ITagManager &SqliteTrackDatabase::getTagManager()
        {
            assert(isOpen() && "Cannot get tag manager when database is not open");
            return m_tagManager; // Return reference to the tag manager
        }

        const ITagManager &SqliteTrackDatabase::getTagManager() const
        {
            assert(isOpen() && "Cannot get tag manager when database is not open");
            return m_tagManager; // Return const reference to the tag manager
        }

        IMixManager &SqliteTrackDatabase::getMixManager()
        {
            assert(isOpen() && "Cannot get mix manager when database is not open");
            return m_mixManager;
        }

        const IMixManager &SqliteTrackDatabase::getMixManager() const
        {
            assert(isOpen() && "Cannot get mix manager when database is not open");
            return m_mixManager;
        }

        IWorkingSetManager &SqliteTrackDatabase::getWorkingSetManager()
        {
            assert(isOpen() && "Cannot get working-set manager when database is not open");
            return m_workingSetManager;
        }

        const IWorkingSetManager &SqliteTrackDatabase::getWorkingSetManager() const
        {
            assert(isOpen() && "Cannot get working-set manager when database is not open");
            return m_workingSetManager;
        }

        ILibraryRootManager &SqliteTrackDatabase::getLibraryRootManager()
        {
            assert(isOpen() && "Cannot get marker manager when database is not open");
            return m_libraryRoootManager;
        }

        const ILibraryRootManager &SqliteTrackDatabase::getLibraryRootManager() const
        {
            assert(isOpen() && "Cannot get marker manager when database is not open");
            return m_libraryRoootManager;
        }

        IMarkerManager &SqliteTrackDatabase::getMarkerManager()
        {
            assert(isOpen() && "Cannot get marker manager when database is not open");
            return m_markerManager;
        }

        const IMarkerManager &SqliteTrackDatabase::getMarkerManager() const
        {
            assert(isOpen() && "Cannot get marker manager when database is not open");
            return m_markerManager;
        }

        IMixMarkerManager &SqliteTrackDatabase::getMixMarkerManager()
        {
            assert(isOpen() && "Cannot get mix marker manager when database is not open");
            return m_mixMarkerManager;
        }

        const IMixMarkerManager &SqliteTrackDatabase::getMixMarkerManager() const
        {
            assert(isOpen() && "Cannot get mix marker manager when database is not open");
            return m_mixMarkerManager;
        }

        IAlbumManager &SqliteTrackDatabase::getAlbumManager()
        {
            assert(isOpen() && "Cannot get album manager when database is not open");
            return m_albumManager;
        }

        const IAlbumManager &SqliteTrackDatabase::getAlbumManager() const
        {
            assert(isOpen() && "Cannot get album manager when database is not open");
            return m_albumManager;
        }

        std::string SqliteTrackDatabase::setLastError(std::string message) const
        {
            // Its own lock, not the connection's: BPM workers and the coordinator report errors from several
            // threads at once, and this string used to be written by all of them unguarded (#115). The
            // connection's mutex would also do, but would hold up database work to write a message.
            std::lock_guard<std::mutex> lock{m_lastErrorMutex};
            m_lastErrorMessage = message;
            return message;
        }

        std::string SqliteTrackDatabase::lastError() const
        {
            std::lock_guard<std::mutex> lock{m_lastErrorMutex};
            return m_lastErrorMessage;
        }

        std::string SqliteTrackDatabase::getLastError() const
        {
            return m_db.isValid() ? m_db.getLastError() : lastError(); // Prefer m_db's error if open
        }

        bool SqliteTrackDatabase::isOpen() const
        {
            return m_db.isValid();
        }

        void SqliteTrackDatabase::close()
        {
            if (isOpen())
            {
                spdlog::info("Closing SQLite database: {}", pathToString(m_databaseFilePath));
            }
            m_db.close();
            // The tag cache describes the database just closed; the next connect may open another (#133).
            m_tagManager.invalidateCache();
            // So does the folder cache, and it stays valid until told otherwise: a library reopened on a
            // restored backup went on answering with the folders of the database it replaced (#113).
            m_folderDatabase.invalidateCache();
            m_databaseFilePath.clear(); // Clear path only if close was
                                        // intentional by this class
        }

        DbResult SqliteTrackDatabase::connect(const std::filesystem::path &databaseFilePath)
        {
            if (isOpen())
            {
                close();
            }
            m_databaseFilePath = databaseFilePath;
            setLastError({});

            std::filesystem::path parentDir = databaseFilePath.parent_path();
            if (!parentDir.empty() && !std::filesystem::exists(parentDir))
            {
                try
                {
                    if (!std::filesystem::create_directories(parentDir))
                    {
                        const auto failureMessage = setLastError("Could not create parent directory: " + pathToString(parentDir));
                        return DbResult::failure(DbResultStatus::ErrorIO, failureMessage);
                    }
                }
                catch (const std::filesystem::filesystem_error &e)
                {
                    const auto failureMessage = setLastError("Filesystem error creating parent directory " + pathToString(parentDir) + ": " + e.what());
                    return DbResult::failure(DbResultStatus::ErrorIO, failureMessage);
                }
            }

            if (!m_db.open(pathToString(databaseFilePath)))
            {                                             // Use u8string for cross-platform path safety
                const auto failureMessage = setLastError(m_db.getLastError()); // SqliteDatabase::open should set its
                                                                               // error
                return DbResult::failure(DbResultStatus::ErrorConnection, failureMessage);
            }
            spdlog::info("SQLite database opened: {}", pathToString(databaseFilePath));

            if (!m_db.execute("PRAGMA journal_mode=WAL;"))
            {
                spdlog::warn("Failed to set WAL mode (continuing). Error: {}", m_db.getLastError());
            }
            if (!m_db.execute("PRAGMA foreign_keys=ON;"))
            {
                const auto failureMessage = setLastError("Failed to enable foreign keys: " + m_db.getLastError());
                m_db.close(); // Close on critical pragma failure
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            // Check auto_vacuum setting. In its own scope: a statement still alive when a failure below closes
            // the connection makes sqlite3_close fail, which leaves the file open (#113).
            {
                SqliteStatement checkVacuum{m_db, "PRAGMA auto_vacuum;"};
                if (checkVacuum.getNextResult())
                {
                    const auto mode = checkVacuum.getInt32(0);
                    if (mode == 0) // NONE - database will bloat
                    {
                        spdlog::warn("Database has auto_vacuum=NONE. Consider running VACUUM to enable incremental vacuum.");
                    }
                }
            }
            
            // Moderate performance optimizations
            m_db.execute("PRAGMA cache_size=-16000;");   // 16MB cache (was default ~2MB)
            m_db.execute("PRAGMA mmap_size=268435456;"); // 256MB memory-mapped I/O for faster reads

            // Sorts and temporary tables in memory rather than in temporary files (#87). Measured on a
            // library of 1,534,336 tracks: a page 1,000,000 rows deep into a list sorted by an unindexed
            // column took 38.9 s with temporary files and 5.5 s in memory; sorting every track took 8.2 s
            // against 7.1 s. The cost is memory while such a sort runs - about 0.8 to 1.1 GB for that
            // library, released when it finishes.
            m_db.execute("PRAGMA temp_store=MEMORY;");

            DbResult schemaResult = createTablesIfNeeded();
            if (!schemaResult.isOk())
            {
                m_db.close();
                return schemaResult;
            }
            // Reported, not fatal. A library whose folder cache will not build is still openable -
            // the tracks are all there, and the next rebuild may well succeed - but until now nothing
            // anywhere said it had happened, and connect() returning success was the whole of what a
            // caller heard.
            if (const auto cacheResult = m_folderDatabase.initialize(); !cacheResult.isOk())
            {
                spdlog::error("connect: the database opened but its folder cache did not build: {}", cacheResult.errorMessage);
            }
            return DbResult::success();
        }

        bool SqliteTrackDatabase::runMaintenanceTasks(std::atomic<bool> &shouldCancel)
        {
            // Call the overloaded version with no progress callback
            return runMaintenanceTasks(shouldCancel, nullptr);
        }
        
        bool SqliteTrackDatabase::runMaintenanceTasks(std::atomic<bool> &shouldCancel, MaintenanceProgressCallback progressCb)
        {
            if (!isOpen())
            {
                spdlog::error("Database not open for maintenance tasks.");
                return false;
            }
            
            spdlog::info("Starting database maintenance tasks...");
            
            const int totalSteps = 5; // 4 SQL operations + 1 WAV enrichment
            int currentStep = 0;

            // Whether the search index exists: true, false, or nullopt when the lookup itself failed. Not
            // doesTableExist, which says false for a failed lookup too, and compares the name with its case while
            // SQLite resolves table names without it (#172).
            const auto searchIndexExists = [this]() -> std::optional<bool>
            {
                SqliteStatement lookup{m_db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'TracksSearchFTS' COLLATE NOCASE;"};
                if (!lookup.isValid())
                {
                    return std::nullopt;
                }
                if (lookup.getNextResult())
                {
                    return true;
                }
                return lookup.hasError() ? std::nullopt : std::optional<bool>{false};
            };

            for (const auto *sql : maintenanceSqlStatements)
            {
                if (shouldCancel)
                {
                    spdlog::info("Database maintenance cancelled by user.");
                    return false;
                }
                
                // Determine which step we're on and report progress
                std::string statusMessage;
                if (std::string(sql).find("PRAGMA optimize") != std::string::npos)
                {
                    statusMessage = "Optimizing query planner statistics...";
                    spdlog::info("Step 1/4: {}", statusMessage);
                }
                else if (std::string(sql).find("TracksSearchFTS") != std::string::npos && 
                         std::string(sql).find("rebuild") != std::string::npos)
                {
                    statusMessage = "Rebuilding search index (this may take a moment)...";
                    spdlog::info("Step 2/4: {}", statusMessage);
                }
                else if (std::string(sql).find("TracksSearchFTS") != std::string::npos && 
                         std::string(sql).find("optimize") != std::string::npos)
                {
                    statusMessage = "Optimizing search index...";
                    spdlog::info("Step 3/4: {}", statusMessage);
                }
                else if (std::string(sql).find("VACUUM") != std::string::npos)
                {
                    statusMessage = "Vacuuming database (this may take a while)...";
                    spdlog::info("Step 4/4: {}", statusMessage);
                }
                
                // Report progress if callback provided
                if (progressCb)
                {
                    progressCb((currentStep * 100) / totalSteps, statusMessage);
                }

                // The statement's own error: the connection's, read after execute returns, can be another thread's (#169).
                if (std::string statementError; !m_db.execute(sql, statementError))
                {
                    // The search index is skipped only where it does not exist yet (pre-migration databases). Any
                    // other failure of its rebuild or optimize is a failed maintenance: skipping those too reported
                    // success over a search index left stale (#172).
                    if (std::string(sql).find("TracksSearchFTS") != std::string::npos && searchIndexExists() == false)
                    {
                        spdlog::warn("FTS5 maintenance skipped (table may not exist): {}", statementError);
                        currentStep++;  // Still count this as a completed step
                        continue;  // Don't fail the whole maintenance for this
                    }

                    spdlog::error(
                        "Maintenance task failed: {}", setLastError("Maintenance statement failed [" + std::string(sql) + "] Error: " + statementError));
                    return false;
                }
                
                currentStep++;
            }
            
            // Step 5: Run WAV metadata enrichment
            if (progressCb)
            {
                progressCb((currentStep * 100) / totalSteps, "Enriching WAV metadata...");
            }
            spdlog::info("Running WAV metadata enrichment...");
            
            if (!enrichWavMetadata(shouldCancel))
            {
                spdlog::warn("WAV metadata enrichment failed, but continuing maintenance.");
            }
            
            spdlog::info("Database maintenance tasks completed successfully.");
            return true;
        }

        DbResult SqliteTrackDatabase::createTablesIfNeeded()
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for schema creation.");
            }

            spdlog::info("Verifying/Creating database schema...");
            int currentVersion = getDBSchemaVersion();
            const int latestSchemaVersion = 37;

            if (currentVersion == 0)
            {
                // This is a new database, create the full schema from scratch.
                spdlog::info("No schema found. Creating new database with latest schema (version {}).", latestSchemaVersion);

                if (SqliteTransaction transaction{m_db})
                {
                    // Two arrays, and both of them. convergenceSqlStatements holds what used to be
                    // created only by a migration rung, which a new database never runs - leaving every
                    // library created since without search, markers or the presets.
                    for (const auto *sql : initialSqlStatements)
                    {
                        if (!m_db.execute(sql))
                        {
                            const auto failureMessage = setLastError("Schema creation failed on SQL: [" + std::string(sql) + "] Error: " + m_db.getLastError());
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                        }
                    }

                    for (const auto *sql : convergenceSqlStatements)
                    {
                        if (!m_db.execute(sql))
                        {
                            const auto failureMessage = setLastError("Schema creation failed on SQL: [" + std::string(sql) + "] Error: " + m_db.getLastError());
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                        }
                    }

                    if (const auto seedResult{seedDefaultGenres()}; !seedResult.isOk())
                    {
                        transaction.rollback();
                        return seedResult;
                    }

                    if (const auto seedResult{seedDefaultEQPresets()}; !seedResult.isOk())
                    {
                        transaction.rollback();
                        return seedResult;
                    }

                    if (const auto seedResult{seedDefaultReverbPresets()}; !seedResult.isOk())
                    {
                        transaction.rollback();
                        return seedResult;
                    }

                    // After creating tables, set the schema version to the latest.
                    SqliteStatement stmt{m_db, "INSERT INTO SchemaInfo (key, value) VALUES ('schema_version', ?);"};
                    stmt.addParam(std::to_string(latestSchemaVersion));
                    if (!stmt.execute())
                    {
                        const auto failureMessage = setLastError("Failed to set initial schema version: " + m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit new schema creation transaction.");
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin new schema creation transaction.");
                }
            }
            else if (currentVersion < latestSchemaVersion)
            {
                // An existing database was found, run migrations if necessary.
                const auto migrationResult{runMigrations()};
                if (!migrationResult.isOk())
                {
                    return migrationResult;
                }
            }

            spdlog::info("Database schema verified/created successfully.");
            return DbResult::success();
        }

        std::filesystem::path SqliteTrackDatabase::reconstructFullPath(FolderId folderId) const
        {
            auto folderOpt = m_folderDatabase.getFolderById(folderId);
            if (!folderOpt)
            {
                spdlog::error("reconstructFullPath FAIL: Could not find folder with ID {}.", folderId);
                return {};
            }
            
            // Use actual_path if available, otherwise fall back to normalized path
            if (!folderOpt->actualPath.empty())
            {
                return folderOpt->actualPath;
            }
            return folderOpt->path;
        }

        std::filesystem::path SqliteTrackDatabase::reconstructFullPath(const TrackInfo &trackInfo) const
        {
            // One definition of a track's path, and it answers nothing when the folder cannot be resolved. This
            // one used to append the filename to the empty path it got back, which names a file of that name in
            // the working directory - and deleting a track with its file deleted that file (#181).
            return trackInfo.reconstructFullPath(*this);
        }

        int SqliteTrackDatabase::getDBSchemaVersion() const
        {
            if (!isOpen())
                return 0; // Or -1 to indicate error
            if (!m_db.doesTableExist("SchemaInfo"))
                return 0;
            SqliteStatement stmt{m_db, "SELECT value FROM SchemaInfo WHERE key = 'schema_version';"};
            if (stmt.isValid() && stmt.getNextResult())
            {
                if (!stmt.isNull(0))
                {
                    try
                    {
                        return std::stoi(stmt.getText(0));
                    }
                    catch (const std::exception &e)
                    {
                        spdlog::error("Failed to parse schema_version '{}': {}", stmt.getText(0), e.what());
                        return 0; // Or error code
                    }
                }
            }
            spdlog::warn("Could not retrieve schema_version or table is empty.");
            return 0; // Default to 0 if not found or error
        }

        DbResult SqliteTrackDatabase::setDBSchemaVersion(int version)
        {
            if (!isOpen())
                return DbResult::failure(DbResultStatus::ErrorConnection, "Database not open.");
            SqliteStatement stmt{m_db,
                "UPDATE SchemaInfo SET value = ? WHERE "
                "key = 'schema_version';"};
            if (!stmt.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Prepare failed for setDBSchemaVersion: " + m_db.getLastError());
            }
            stmt.addParam(std::to_string(version));
            if (!stmt.execute())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Execute failed for setDBSchemaVersion: " + m_db.getLastError());
            }
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::seedDefaultGenres()
        {
            SqliteStatement stmt{m_db, "INSERT OR IGNORE INTO Genres (name) VALUES (?);"};
            if (!stmt.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Prepare failed for genre seeding: " + m_db.getLastError());
            }

            for (const auto *genre : defaultGenreVocabulary)
            {
                stmt.reset();
                stmt.addParam(std::string_view{genre});
                if (!stmt.execute())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to seed genre '" + std::string{genre} + "': " + m_db.getLastError());
                }
            }

            spdlog::info("Seeded {} default genres.", std::size(defaultGenreVocabulary));
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::reconstructMissingFolderPaths()
        {
            // A row whose root_path was never computed is invisible to a unique index on that column -
            // SQLite treats NULLs as distinct - so two of them that name the same directory would slip
            // past v31 and keep the exact failure it exists to end: buildCacheIfNeeded reconstructs
            // their paths on the way past, finds the collision, and returns false *before* writing
            // either one, so the pair survives every rebuild. initialize() discards that refusal, so
            // the library just navigates without a cache forever.
            //
            // Computing the paths here means the duplicate map below sees them like any other pair.
            // The rule is buildCacheIfNeeded's, and has to stay that way: a root is
            // normalizeForCache(name), a child is normalizeForCache(parent path + "\" + name). It
            // cannot be done in SQL, because normalizeForCache is Unicode-aware and platform-native.
            struct FolderRow
            {
                FolderId parentId{-1};
                std::string name;
                std::string path;
            };

            std::unordered_map<FolderId, FolderRow> rows;
            {
                SqliteStatement stmt{m_db, "SELECT folder_id, COALESCE(parent_id, -1), name, COALESCE(root_path, '') FROM Folders;"};
                if (!stmt.isValid())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "v31 could not read Folders: " + m_db.getLastError());
                }

                while (stmt.getNextResult())
                {
                    FolderRow row{};
                    const auto folderId{stmt.getInt64(0)};
                    row.parentId = stmt.getInt64(1);
                    row.name = stmt.getText(2);
                    row.path = stmt.getText(3);
                    rows[folderId] = std::move(row);
                }

                // The loop above ends the same way on "no more rows" and on "the step failed", and a
                // read that stopped early would leave rows looking like they have no parent.
                if (stmt.hasError())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "v31 read of Folders stopped early: " + m_db.getLastError());
                }
            }

            std::vector<std::pair<FolderId, std::string>> backfill;
            std::vector<FolderId> chain;
            for (const auto &[folderId, row] : rows)
            {
                if (!row.path.empty())
                {
                    continue;
                }

                // Up to the first ancestor that already knows its path, or to a root.
                chain.clear();
                bool resolvable{true};
                for (auto cursor{folderId}; cursor > 0;)
                {
                    const auto it{rows.find(cursor)};
                    if (it == rows.end() || chain.size() > rows.size())
                    {
                        // A missing parent, or a parent_id cycle. Both are broken in a way this rung is
                        // not about, and leaving root_path NULL keeps the row out of the index.
                        spdlog::warn("v31: cannot reconstruct the path of folder {} - its parent chain is broken.", folderId);
                        resolvable = false;
                        break;
                    }
                    if (!it->second.path.empty())
                    {
                        break;
                    }
                    chain.push_back(cursor);
                    cursor = it->second.parentId;
                }

                if (!resolvable)
                {
                    continue;
                }

                // Downwards, so each row's parent already has its path.
                for (const auto id : std::views::reverse(chain))
                {
                    const auto it{rows.find(id)};
                    if (it == rows.end())
                    {
                        continue;
                    }

                    auto &entry{it->second};
                    if (entry.parentId > 0)
                    {
                        const auto parentIt{rows.find(entry.parentId)};
                        if (parentIt == rows.end())
                        {
                            continue;
                        }
                        entry.path = normalizeForCache(parentIt->second.path + "\\" + entry.name);
                    }
                    else
                    {
                        entry.path = normalizeForCache(entry.name);
                    }

                    // A folder with no name reconstructs to nothing, and writing that back would turn
                    // "unknown" into an empty string - which, unlike NULL, collides with the next one.
                    if (entry.path.empty())
                    {
                        spdlog::warn("v31: folder {} has no name, so it keeps no path.", id);
                        continue;
                    }
                    backfill.emplace_back(id, entry.path);
                }
            }

            if (backfill.empty())
            {
                return DbResult::success();
            }

            spdlog::info("v31: reconstructing the path of {} folder row(s) that never had one.", backfill.size());

            SqliteStatement update{m_db, "UPDATE Folders SET root_path = ? WHERE folder_id = ?;"};
            if (!update.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "v31 could not prepare the path backfill: " + m_db.getLastError());
            }

            for (const auto &[folderId, path] : backfill)
            {
                if (!update.addParam(path) || !update.addParam(folderId) || !update.execute())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "v31 could not write a reconstructed path: " + m_db.getLastError());
                }
                update.reset();
            }

            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::rebuildMixTracksWithoutPrimaryKey()
        {
            // The v6 rung gave MixTracks PRIMARY KEY(mix_id, track_id); the schema a new database is
            // built from has no uniqueness on those columns at all. That is not a cosmetic difference:
            // a mix may legitimately contain the same track twice - MissingFileScanTask says so in as
            // many words, and it is why that task returns indices rather than track ids - and
            // saveMix inserts each row with a plain INSERT. On a library that migrated up the ladder
            // the second row fails the primary key and rolls the whole save back, so a mix that plays
            // fine cannot be saved. On a library created from scratch it works.
            //
            // Only when the old shape is actually there. pragma_index_list reports the implicit index
            // a composite primary key creates with origin 'pk', which is the structural question -
            // rather than looking for the words PRIMARY KEY in the stored DDL.
            int64_t primaryKeyIndexes{0};
            {
                SqliteStatement stmt{m_db, "SELECT COUNT(*) FROM pragma_index_list('MixTracks') WHERE origin = 'pk';"};
                if (!stmt.isValid() || !stmt.getNextResult())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "v32 could not inspect MixTracks: " + m_db.getLastError());
                }
                primaryKeyIndexes = stmt.getInt64(0);
            }

            if (primaryKeyIndexes == 0)
            {
                return DbResult::success();
            }

            spdlog::warn("v32: MixTracks still carries the v6 primary key; rebuilding it so a mix can hold a track twice.");

            // Copy, drop, rename. Nothing in the schema references MixTracks, so dropping it cascades
            // to nothing - it is a child of Mixes and Tracks, never a parent - and the rename has no
            // foreign key clauses elsewhere to fix up. All of it inside the migration's transaction,
            // so a failure anywhere leaves the original table untouched.
            const char *rebuildSteps[] = {
                R"SQL(
                CREATE TABLE MixTracks_v32(
                    mix_id INTEGER NOT NULL,
                    track_id INTEGER NOT NULL,
                    order_in_mix INTEGER NOT NULL,
                    mix_data TEXT NOT NULL,
                    FOREIGN KEY(mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE,
                    FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
                );)SQL",
                ("INSERT INTO MixTracks_v32 (mix_id, track_id, order_in_mix, mix_data) "
                 "SELECT mix_id, track_id, order_in_mix, mix_data FROM MixTracks;"),
                "DROP TABLE MixTracks;",
                "ALTER TABLE MixTracks_v32 RENAME TO MixTracks;",
            };

            for (const char *step : rebuildSteps)
            {
                if (!m_db.execute(step))
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "v32 MixTracks rebuild failed: " + m_db.getLastError());
                }
            }

            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::seedDefaultEQPresets()
        {
            // INSERT OR IGNORE, not INSERT: this runs from the new-database path, from the v17 rung and
            // from the v32 repair, and the repair meets databases that already have some or all of
            // them. name is UNIQUE, so the conflict is on exactly the identity that matters.
            SqliteStatement stmt{m_db, "INSERT OR IGNORE INTO EQPresets (name, is_deletable, settings_json) VALUES (?, 0, ?);"};
            if (!stmt.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Prepare failed for EQ preset seeding: " + m_db.getLastError());
            }

            const std::vector<database::model::EQPreset> defaultPresets = {database::model::EQPreset::createFlatPreset(),
                database::model::EQPreset::createRockPreset(),
                database::model::EQPreset::createDancePreset(),
                database::model::EQPreset::createVocalBoostPreset(),
                database::model::EQPreset::createBassBoostPreset(),
                database::model::EQPreset::createTrebleBoostPreset()};

            for (const auto &preset : defaultPresets)
            {
                stmt.reset();
                if (!stmt.addParam(preset.name.toStdString()) || !stmt.addParam(preset.settings.toJson().toStdString()) || !stmt.execute())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB,
                        "Failed to seed EQ preset '" + preset.name.toStdString() + "': " + m_db.getLastError());
                }
            }

            spdlog::info("Seeded {} default EQ presets.", defaultPresets.size());
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::seedDefaultReverbPresets()
        {
            struct FactoryPreset
            {
                const char *name;
                const char *json;
            };

            static constexpr FactoryPreset factoryPresets[] = {
                {"Small Room", R"({"roomSize":0.2,"damping":0.7,"wetLevel":0.25,"dryLevel":0.75,"width":0.8,"freezeMode":0.0,"isActive":true})"},
                {"Large Hall", R"({"roomSize":0.8,"damping":0.5,"wetLevel":0.35,"dryLevel":0.65,"width":1.0,"freezeMode":0.0,"isActive":true})"},
                {"Cathedral", R"({"roomSize":0.95,"damping":0.3,"wetLevel":0.4,"dryLevel":0.6,"width":1.0,"freezeMode":0.0,"isActive":true})"},
                {"Plate", R"({"roomSize":0.4,"damping":0.9,"wetLevel":0.3,"dryLevel":0.7,"width":1.0,"freezeMode":0.0,"isActive":true})"},
                {"Spring", R"({"roomSize":0.3,"damping":0.6,"wetLevel":0.35,"dryLevel":0.65,"width":0.5,"freezeMode":0.0,"isActive":true})"},
                {"Ambient", R"({"roomSize":0.85,"damping":0.2,"wetLevel":0.5,"dryLevel":0.5,"width":1.0,"freezeMode":0.0,"isActive":true})"},
                {"Subtle", R"({"roomSize":0.15,"damping":0.8,"wetLevel":0.15,"dryLevel":0.85,"width":0.7,"freezeMode":0.0,"isActive":true})"}};

            SqliteStatement stmt{m_db, "INSERT OR IGNORE INTO ReverbPresets (name, is_deletable, settings_json) VALUES (?, 0, ?);"};
            if (!stmt.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Prepare failed for reverb preset seeding: " + m_db.getLastError());
            }

            for (const auto &preset : factoryPresets)
            {
                stmt.reset();
                if (!stmt.addParam(std::string_view{preset.name}) || !stmt.addParam(std::string_view{preset.json}) || !stmt.execute())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB,
                        "Failed to seed reverb preset '" + std::string{preset.name} + "': " + m_db.getLastError());
                }
            }

            spdlog::info("Seeded {} factory reverb presets.", std::size(factoryPresets));
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::runMigrations()
        {
            if (!isOpen())
                return DbResult::failure(DbResultStatus::ErrorConnection, "Database not open.");

            int currentVersion = getDBSchemaVersion();
            spdlog::info("Current DB schema version: {}", currentVersion);

            if (currentVersion < 2)
            {
                spdlog::info("Migrating database from version 1 to 2...");
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("ALTER TABLE Mixes ADD COLUMN source_ws_id INTEGER REFERENCES WorkingSets(ws_id);") ||
                        !m_db.execute("ALTER TABLE Mixes ADD COLUMN status TEXT DEFAULT 'New';") ||
                        !m_db.execute("ALTER TABLE MixTracks ADD COLUMN is_active INTEGER DEFAULT 1;"))
                    {
                        const auto failureMessage = setLastError("Failed to alter tables for V2 schema: " + m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }

                    if (auto result = setDBSchemaVersion(2); !result.isOk())
                    {
                        const auto failureMessage = setLastError("Failed to update schema version to 2: " + result.errorMessage);
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 2.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }

                currentVersion = 2; // Update for next check
            }

            if (currentVersion < 3)
            {
                spdlog::info("Migrating database from version 2 to 3...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Add sort_order column to WorkingSets table for persistent sort configuration
                    if (!m_db.execute("ALTER TABLE WorkingSets ADD COLUMN sort_order TEXT;"))
                    {
                        const auto failureMessage = setLastError("Failed to add sort_order column to WorkingSets table: " + m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }

                    if (auto result = setDBSchemaVersion(3); !result.isOk())
                    {
                        const auto failureMessage = setLastError("Failed to update schema version to 3: " + result.errorMessage);
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 3.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }

                currentVersion = 3; // Update for next check
            }

            if (currentVersion < 4)
            {
                spdlog::info("Migrating database from version 3 to 4 - Adding TrackMarkers table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create TrackMarkers table
                    if (!m_db.execute(R"SQL(
                        CREATE TABLE IF NOT EXISTS TrackMarkers (
                            marker_id INTEGER PRIMARY KEY AUTOINCREMENT,
                            track_id INTEGER NOT NULL,
                            position_ms INTEGER NOT NULL,
                            comment TEXT NOT NULL,
                            created_at INTEGER NOT NULL,
                            updated_at INTEGER NOT NULL,
                            color TEXT,
                            emoji TEXT,
                            FOREIGN KEY (track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
                        );
                    )SQL"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create TrackMarkers table.");
                    }

                    // Create index for efficient track lookups
                    if (!m_db.execute("CREATE INDEX IF NOT EXISTS idx_trackmarkers_track_id ON TrackMarkers (track_id);"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create TrackMarkers index.");
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(4); !result.isOk())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 4.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 4.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }

                currentVersion = 4; // Update for next check
            }

            if (currentVersion < 5)
            {
                spdlog::info("Migrating database from version 4 to 5 - Adding status field to Tracks table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Add status column to Tracks table
                    if (!m_db.execute("ALTER TABLE Tracks ADD COLUMN status TEXT NOT NULL DEFAULT 'unknown';"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add status column to Tracks table.");
                    }

                    // Update existing tracks that have BPM data to 'ok' status
                    if (!m_db.execute("UPDATE Tracks SET status = 'ok' WHERE bpm IS NOT NULL AND bpm > 0;"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update existing track statuses.");
                    }

                    // Create index for efficient status lookups
                    if (!m_db.execute("CREATE INDEX IF NOT EXISTS idx_tracks_status ON Tracks (status);"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create status index.");
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(5); !result.isOk())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 5.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 5.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
            }

            if (currentVersion < 6)
            {
                spdlog::info("Migrating database from version 5 to 6 - Transition to ATTACH-based mix model...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Drop all mix data (as discussed, it's test data)
                    spdlog::info("Dropping existing mix data for clean transition...");

                    // Delete all mix tracks first (due to foreign key constraints)
                    if (!m_db.execute("DELETE FROM MixTracks;"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to delete existing MixTracks.");
                    }

                    // Delete all mixes
                    if (!m_db.execute("DELETE FROM Mixes;"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to delete existing Mixes.");
                    }

                    // Drop the old MixTracks table
                    if (!m_db.execute("DROP TABLE IF EXISTS MixTracks;"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to drop old MixTracks table.");
                    }

                    // Create new MixTracks table with JSON structure
                    const char *createMixTracksV6 = R"(
CREATE TABLE MixTracks(
    mix_id INTEGER NOT NULL,
    track_id INTEGER NOT NULL,
    order_in_mix INTEGER NOT NULL,
    mix_data TEXT NOT NULL, -- JSON with cue, attach, envelope data
    PRIMARY KEY(mix_id, track_id),
    FOREIGN KEY(mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE,
    FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
);)";

                    if (!m_db.execute(createMixTracksV6))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create new MixTracks table.");
                    }

                    // Create index on order_in_mix for efficient sorting
                    if (!m_db.execute("CREATE INDEX idx_mixtracks_order ON MixTracks(mix_id, order_in_mix);"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create order index.");
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(6); !result.isOk())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 6.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 6 - ATTACH-based model ready.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }

                currentVersion = 6; // Update for next check
            }

            if (currentVersion < 7)
            {
                spdlog::info("Migrating database from version 6 to 7 - Adding MixUndoHistory table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create MixUndoHistory table for undo/redo functionality
                    const char *createMixUndoHistory = R"SQL(
CREATE TABLE IF NOT EXISTS MixUndoHistory (
    undo_id INTEGER PRIMARY KEY AUTOINCREMENT,
    mix_id INTEGER NOT NULL,
    operation_type TEXT NOT NULL,      -- 'INSERT', 'UPDATE', 'DELETE'
    table_name TEXT NOT NULL,          -- 'MixTracks' or 'Mixes'
    record_id INTEGER,                  -- track_id or mix_id
    old_state TEXT,                     -- JSON of previous state
    new_state TEXT,                     -- JSON of new state
    FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE
);)SQL";

                    if (!m_db.execute(createMixUndoHistory))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create MixUndoHistory table.");
                    }

                    // Create index for efficient mix lookups
                    if (!m_db.execute("CREATE INDEX IF NOT EXISTS idx_mixundohistory_mix_id ON MixUndoHistory (mix_id);"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create MixUndoHistory index.");
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(7); !result.isOk())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 7.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 7 - MixUndoHistory table ready.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
            }

            if (currentVersion < 8)
            {
                spdlog::info("Migrating database from version 7 to 8 - Adding undo stack tracking...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Drop and recreate MixUndoHistory with operation_id
                    if (!m_db.execute("DROP TABLE IF EXISTS MixUndoHistory;"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to drop old MixUndoHistory table.");
                    }

                    // Recreate with operation_id
                    const char *createMixUndoHistory = R"SQL(
CREATE TABLE MixUndoHistory (
    undo_id INTEGER PRIMARY KEY AUTOINCREMENT,
    mix_id INTEGER NOT NULL,
    operation_id INTEGER NOT NULL,
    operation_type TEXT NOT NULL,
    table_name TEXT NOT NULL,
    record_id INTEGER,
    old_state TEXT,
    new_state TEXT,
    timestamp INTEGER DEFAULT (strftime('%s', 'now')),
    FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE
);)SQL";

                    if (!m_db.execute(createMixUndoHistory))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to recreate MixUndoHistory table.");
                    }

                    // Create indexes
                    if (!m_db.execute("CREATE INDEX idx_mixundohistory_mix_id ON MixUndoHistory (mix_id);") ||
                        !m_db.execute("CREATE INDEX idx_mixundohistory_operation_id ON MixUndoHistory (operation_id);"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create MixUndoHistory indexes.");
                    }

                    // Add undo_stack_position to Mixes table
                    if (!m_db.execute("ALTER TABLE Mixes ADD COLUMN undo_stack_position INTEGER DEFAULT 0;"))
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add undo_stack_position to Mixes table.");
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(8); !result.isOk())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 8.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 8 - Stack-based undo/redo ready.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
            }

            // Handle version 8 or 9 - both need the LibraryRoots columns upgrade
            if (currentVersion < 10)
            {
                spdlog::info("Migrating database from version {} to 10 - Adding file_count and last_scanned to LibraryRoots...", currentVersion);
                if (SqliteTransaction transaction{m_db})
                {
                    // Check if columns already exist to avoid errors
                    bool needsFileCount = true;
                    bool needsLastScanned = true;
                    
                    // Check existing columns using PRAGMA table_info
                    SqliteStatement checkStmt{m_db, "PRAGMA table_info(LibraryRoots);"};
                    while (checkStmt.getNextResult())
                    {
                        const auto columnName = checkStmt.getText(1); // Column name is at index 1
                        if (columnName == "file_count")
                            needsFileCount = false;
                        if (columnName == "last_scanned")
                            needsLastScanned = false;
                    }
                    
                    // Add file_count column if it doesn't exist
                    if (needsFileCount)
                    {
                        if (!m_db.execute("ALTER TABLE LibraryRoots ADD COLUMN file_count INTEGER DEFAULT 0;"))
                        {
                            return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add file_count column to LibraryRoots.");
                        }
                        spdlog::info("Added file_count column to LibraryRoots table.");
                    }
                    
                    // Add last_scanned column if it doesn't exist
                    if (needsLastScanned)
                    {
                        if (!m_db.execute("ALTER TABLE LibraryRoots ADD COLUMN last_scanned INTEGER;"))
                        {
                            return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add last_scanned column to LibraryRoots.");
                        }
                        spdlog::info("Added last_scanned column to LibraryRoots table.");
                    }

                    // Update schema version to 10
                    if (auto result = setDBSchemaVersion(10); !result.isOk())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 10.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 10 - LibraryRoots enhanced with file_count and last_scanned.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                
                currentVersion = 10; // Update for any future migrations
            }

            if (currentVersion < 11)
            {
                spdlog::info("Migrating database from version 10 to 11 - Adding WaveformCache table...");
                if (SqliteTransaction transaction{m_db})
                {
                    const char* createWaveformCacheTable = R"SQL(
                        CREATE TABLE IF NOT EXISTS WaveformCache (
                            track_id INTEGER PRIMARY KEY NOT NULL,
                            waveform_blob BLOB NOT NULL,
                            FOREIGN KEY(track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
                        );
                    )SQL";

                    if (!m_db.execute(createWaveformCacheTable))
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create WaveformCache table.");
                    }

                    if (auto result = setDBSchemaVersion(11); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 11.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 11.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 11;
            }

            if (currentVersion < 12)
            {
                spdlog::info("Migrating database from version 11 to 12 - Adding comprehensive FTS5 search...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create the search data table
                    spdlog::info("Creating TracksSearchData table...");
                    const char* createSearchDataTable = R"SQL(
                        CREATE TABLE IF NOT EXISTS TracksSearchData (
                            track_id INTEGER PRIMARY KEY,
                            search_content TEXT NOT NULL,
                            FOREIGN KEY (track_id) REFERENCES Tracks(track_id) ON DELETE CASCADE
                        );
                    )SQL";

                    if (!m_db.execute(createSearchDataTable))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create TracksSearchData table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create TracksSearchData table: " + m_db.getLastError());
                    }

                    // Populate the search data table with existing data
                    spdlog::info("Populating TracksSearchData with comprehensive search content...");
                    
                    // First check how many tracks we have
                    SqliteStatement trackCountStmt{m_db, "SELECT COUNT(*) FROM Tracks;"};
                    if (trackCountStmt.getNextResult())
                    {
                        spdlog::info("Found {} tracks to process", trackCountStmt.getInt32(0));
                    }
                    
                    const char* populateSearchData = R"SQL(
                        INSERT INTO TracksSearchData (track_id, search_content)
                        SELECT 
                            t.track_id,
                            COALESCE(t.title, '') || ' ' ||
                            COALESCE(t.artist_name, '') || ' ' ||
                            COALESCE(t.album_title, '') || ' ' ||
                            COALESCE(t.filename, '') || ' ' ||
                            COALESCE(f.root_path, '') || ' ' ||
                            COALESCE(f.name, '') || ' ' ||
                            COALESCE(
                                (SELECT GROUP_CONCAT(tags.name, ' ') 
                                 FROM TrackTags tt 
                                 JOIN Tags ON tt.tag_id = Tags.tag_id 
                                 WHERE tt.track_id = t.track_id), 
                                ''
                            ) as search_content
                        FROM Tracks t
                        LEFT JOIN Folders f ON t.folder_id = f.folder_id;
                    )SQL";

                    if (!m_db.execute(populateSearchData))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to populate TracksSearchData: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to populate TracksSearchData: " + m_db.getLastError());
                    }
                    
                    spdlog::info("Successfully executed TracksSearchData population query");

                    // Create the FTS5 virtual table
                    spdlog::info("Creating FTS5 virtual table with comprehensive search...");
                    const char* createFTS5Table = R"SQL(
                        CREATE VIRTUAL TABLE TracksSearchFTS USING fts5(
                            search_content,
                            content='TracksSearchData',
                            content_rowid='track_id',
                            tokenize='unicode61'
                        );
                    )SQL";

                    if (!m_db.execute(createFTS5Table))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create FTS5 table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create FTS5 table: " + m_db.getLastError());
                    }
                    spdlog::info("Successfully created FTS5 virtual table");
                    
                    // IMPORTANT: With external content tables, we need to explicitly populate the FTS5 index
                    spdlog::info("Rebuilding FTS5 index from content table...");
                    const char* rebuildFTS = "INSERT INTO TracksSearchFTS(TracksSearchFTS) VALUES('rebuild');";
                    if (!m_db.execute(rebuildFTS))
                    {
                        spdlog::error("Failed to rebuild FTS5 index: {}", m_db.getLastError());
                        // Try an alternative method - manually insert all rows
                        spdlog::info("Trying alternative: manually populating FTS5 index...");
                        const char* populateFTS = R"SQL(
                            INSERT INTO TracksSearchFTS(rowid, search_content)
                            SELECT track_id, search_content FROM TracksSearchData;
                        )SQL";
                        
                        if (!m_db.execute(populateFTS))
                        {
                            transaction.rollback();
                            spdlog::error("Failed to populate FTS5 index: {}", m_db.getLastError());
                            return DbResult::failure(DbResultStatus::ErrorDB, "Failed to populate FTS5 index: " + m_db.getLastError());
                        }
                    }
                    spdlog::info("FTS5 index rebuild complete");

                    // Create trigger for track inserts
                    const char* createInsertTrigger = R"SQL(
                        CREATE TRIGGER tracks_search_insert 
                        AFTER INSERT ON Tracks
                        BEGIN
                            INSERT INTO TracksSearchData (track_id, search_content)
                            SELECT 
                                NEW.track_id,
                                COALESCE(NEW.title, '') || ' ' ||
                                COALESCE(NEW.artist_name, '') || ' ' ||
                                COALESCE(NEW.album_title, '') || ' ' ||
                                COALESCE(NEW.filename, '') || ' ' ||
                                COALESCE((SELECT root_path FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                                COALESCE((SELECT name FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                                COALESCE(
                                    (SELECT GROUP_CONCAT(Tags.name, ' ') 
                                     FROM TrackTags tt 
                                     JOIN Tags ON tt.tag_id = Tags.tag_id 
                                     WHERE tt.track_id = NEW.track_id), 
                                    ''
                                );
                        END;
                    )SQL";

                    // Create trigger for track updates
                    const char* createUpdateTrigger = R"SQL(
                        CREATE TRIGGER tracks_search_update
                        AFTER UPDATE OF title, artist_name, album_title, filename, folder_id ON Tracks
                        BEGIN
                            UPDATE TracksSearchData 
                            SET search_content = (
                                SELECT 
                                    COALESCE(NEW.title, '') || ' ' ||
                                    COALESCE(NEW.artist_name, '') || ' ' ||
                                    COALESCE(NEW.album_title, '') || ' ' ||
                                    COALESCE(NEW.filename, '') || ' ' ||
                                    COALESCE((SELECT root_path FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                                    COALESCE((SELECT name FROM Folders WHERE folder_id = NEW.folder_id), '') || ' ' ||
                                    COALESCE(
                                        (SELECT GROUP_CONCAT(Tags.name, ' ') 
                                         FROM TrackTags tt 
                                         JOIN Tags ON tt.tag_id = Tags.tag_id 
                                         WHERE tt.track_id = NEW.track_id), 
                                        ''
                                    )
                            )
                            WHERE track_id = NEW.track_id;
                        END;
                    )SQL";

                    // Create trigger for track deletes
                    const char* createDeleteTrigger = R"SQL(
                        CREATE TRIGGER tracks_search_delete
                        AFTER DELETE ON Tracks
                        BEGIN
                            DELETE FROM TracksSearchData WHERE track_id = OLD.track_id;
                        END;
                    )SQL";

                    // Create trigger for tag changes (insert)
                    const char* createTagInsertTrigger = R"SQL(
                        CREATE TRIGGER tracktags_search_insert
                        AFTER INSERT ON TrackTags
                        BEGIN
                            UPDATE TracksSearchData 
                            SET search_content = (
                                SELECT 
                                    COALESCE(t.title, '') || ' ' ||
                                    COALESCE(t.artist_name, '') || ' ' ||
                                    COALESCE(t.album_title, '') || ' ' ||
                                    COALESCE(t.filename, '') || ' ' ||
                                    COALESCE(f.root_path, '') || ' ' ||
                                    COALESCE(f.name, '') || ' ' ||
                                    COALESCE(
                                        (SELECT GROUP_CONCAT(Tags.name, ' ') 
                                         FROM TrackTags tt 
                                         JOIN Tags ON tt.tag_id = Tags.tag_id 
                                         WHERE tt.track_id = NEW.track_id), 
                                        ''
                                    )
                                FROM Tracks t
                                LEFT JOIN Folders f ON t.folder_id = f.folder_id
                                WHERE t.track_id = NEW.track_id
                            )
                            WHERE track_id = NEW.track_id;
                        END;
                    )SQL";

                    // Create trigger for tag changes (delete)
                    const char* createTagDeleteTrigger = R"SQL(
                        CREATE TRIGGER tracktags_search_delete
                        AFTER DELETE ON TrackTags
                        BEGIN
                            UPDATE TracksSearchData 
                            SET search_content = (
                                SELECT 
                                    COALESCE(t.title, '') || ' ' ||
                                    COALESCE(t.artist_name, '') || ' ' ||
                                    COALESCE(t.album_title, '') || ' ' ||
                                    COALESCE(t.filename, '') || ' ' ||
                                    COALESCE(f.root_path, '') || ' ' ||
                                    COALESCE(f.name, '') || ' ' ||
                                    COALESCE(
                                        (SELECT GROUP_CONCAT(Tags.name, ' ') 
                                         FROM TrackTags tt 
                                         JOIN Tags ON tt.tag_id = Tags.tag_id 
                                         WHERE tt.track_id = OLD.track_id), 
                                        ''
                                    )
                                FROM Tracks t
                                LEFT JOIN Folders f ON t.folder_id = f.folder_id
                                WHERE t.track_id = OLD.track_id
                            )
                            WHERE track_id = OLD.track_id;
                        END;
                    )SQL";

                    // Execute all triggers
                    spdlog::info("Creating database triggers for FTS5 synchronization...");
                    if (!m_db.execute(createInsertTrigger))
                    {
                        spdlog::error("Failed to create insert trigger: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create insert trigger: " + m_db.getLastError());
                    }
                    
                    if (!m_db.execute(createUpdateTrigger))
                    {
                        spdlog::error("Failed to create update trigger: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create update trigger: " + m_db.getLastError());
                    }
                    
                    if (!m_db.execute(createDeleteTrigger))
                    {
                        spdlog::error("Failed to create delete trigger: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create delete trigger: " + m_db.getLastError());
                    }
                    
                    if (!m_db.execute(createTagInsertTrigger))
                    {
                        spdlog::error("Failed to create tag insert trigger: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create tag insert trigger: " + m_db.getLastError());
                    }
                    
                    if (!m_db.execute(createTagDeleteTrigger))
                    {
                        spdlog::error("Failed to create tag delete trigger: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create tag delete trigger: " + m_db.getLastError());
                    }
                    
                    spdlog::info("Successfully created all FTS5 sync triggers");

                    // Debug: Check how many rows we have in the search data
                    spdlog::info("Verifying TracksSearchData population...");
                    SqliteStatement checkStmt{m_db, "SELECT COUNT(*) FROM TracksSearchData;"};
                    if (checkStmt.getNextResult())
                    {
                        const auto count = checkStmt.getInt32(0);
                        spdlog::info("TracksSearchData populated with {} rows", count);
                        
                        if (count == 0)
                        {
                            spdlog::error("WARNING: TracksSearchData is empty after population!");
                        }
                    }
                    
                    // Debug: Check a few samples of the search content
                    spdlog::info("Checking sample search content...");
                    SqliteStatement sampleStmt{m_db, "SELECT track_id, search_content FROM TracksSearchData LIMIT 3;"};
                    int sampleCount = 0;
                    while (sampleStmt.getNextResult())
                    {
                        const auto trackId = sampleStmt.getInt32(0);
                        const auto sample = sampleStmt.getText(1);
                        spdlog::info("Track {} search_content (first 300 chars): {}", trackId, 
                                     sample.length() > 300 ? sample.substr(0, 300) + "..." : sample);
                        sampleCount++;
                    }
                    
                    if (sampleCount == 0)
                    {
                        spdlog::error("No sample data found in TracksSearchData!");
                    }
                    
                    // First verify the FTS5 table is properly linked
                    spdlog::info("Verifying FTS5 virtual table linkage...");
                    SqliteStatement verifyStmt{m_db, "SELECT COUNT(*) FROM TracksSearchFTS;"};
                    if (verifyStmt.getNextResult())
                    {
                        const auto ftsCount = verifyStmt.getInt32(0);
                        spdlog::info("TracksSearchFTS virtual table has {} searchable rows", ftsCount);
                        if (ftsCount == 0)
                        {
                            spdlog::error("FTS5 virtual table is empty! Content table might not be linked properly.");
                        }
                    }
                    
                    // Test FTS5 with a simple query
                    spdlog::info("Testing FTS5 with sample queries...");
                    
                    // Test 1: Simple word that should exist
                    SqliteStatement test1{m_db, "SELECT COUNT(*) FROM TracksSearchFTS WHERE TracksSearchFTS MATCH 'mp3';"};
                    if (test1.getNextResult())
                    {
                        spdlog::info("FTS5 test: 'mp3' found {} matches", test1.getInt32(0));
                    }
                    
                    // Test 2: Try a known artist
                    SqliteStatement test2{m_db, "SELECT COUNT(*) FROM TracksSearchFTS WHERE TracksSearchFTS MATCH 'Walker';"};
                    if (test2.getNextResult())
                    {
                        spdlog::info("FTS5 test: 'Walker' found {} matches", test2.getInt32(0));
                    }
                    
                    // Test 3: Path component
                    SqliteStatement test3{m_db, "SELECT COUNT(*) FROM TracksSearchFTS WHERE TracksSearchFTS MATCH 'amazon';"};
                    if (test3.getNextResult())
                    {
                        spdlog::info("FTS5 test: 'amazon' found {} matches", test3.getInt32(0));
                    }
                    
                    // Test 4: Check if the table is actually working
                    SqliteStatement test4{m_db, "SELECT COUNT(*) FROM TracksSearchData WHERE search_content LIKE '%dark%';"};
                    if (test4.getNextResult())
                    {
                        spdlog::info("LIKE test: TracksSearchData has {} rows with 'dark'", test4.getInt32(0));
                    }
                    
                    SqliteStatement test5{m_db, "SELECT COUNT(*) FROM TracksSearchData WHERE search_content LIKE '%ambient%';"};
                    if (test5.getNextResult())
                    {
                        spdlog::info("LIKE test: TracksSearchData has {} rows with 'ambient'", test5.getInt32(0));
                    }

                    if (auto result = setDBSchemaVersion(12); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 12.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 12 with comprehensive FTS5 search.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 12;
            }

            if (currentVersion < 13)
            {
                spdlog::info("Migrating database from version 12 to 13 - Adding Albums table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create Albums table
                    const char* createAlbumsTable = R"SQL(
                        CREATE TABLE Albums (
                            album_id INTEGER PRIMARY KEY AUTOINCREMENT,
                            album_artist TEXT,
                            title TEXT NOT NULL,
                            year INTEGER,
                            folder_id INTEGER NOT NULL,
                            genres TEXT,
                            moods TEXT,
                            tags TEXT,
                            bandcamp_url TEXT,
                            created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
                            updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
                            FOREIGN KEY (folder_id) REFERENCES Folders(folder_id) ON DELETE CASCADE
                        );
                    )SQL";

                    // Create unique index for album identification
                    const char* createAlbumsIndex = R"SQL(
                        CREATE UNIQUE INDEX idx_albums_title_folder ON Albums(title, folder_id);
                    )SQL";

                    // Add album_id column to Tracks table (nullable for gradual migration)
                    const char* addAlbumIdToTracks = R"SQL(
                        ALTER TABLE Tracks ADD COLUMN album_id INTEGER REFERENCES Albums(album_id) ON DELETE SET NULL;
                    )SQL";

                    // Create index on album_id for efficient joins
                    const char* createTracksAlbumIndex = R"SQL(
                        CREATE INDEX idx_tracks_album_id ON Tracks(album_id);
                    )SQL";

                    // Execute all migration statements
                    if (!m_db.execute(createAlbumsTable))
                    {
                        spdlog::error("Failed to create Albums table: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create Albums table.");
                    }

                    if (!m_db.execute(createAlbumsIndex))
                    {
                        spdlog::error("Failed to create Albums index: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create Albums index.");
                    }

                    if (!m_db.execute(addAlbumIdToTracks))
                    {
                        spdlog::error("Failed to add album_id to Tracks: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add album_id to Tracks.");
                    }

                    if (!m_db.execute(createTracksAlbumIndex))
                    {
                        spdlog::error("Failed to create Tracks album_id index: {}", m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create Tracks album_id index.");
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(13); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 13.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated database to version 13 with Albums table.");
                    
                    // Note: Album population will be done by C++ logic after migration,
                    // not as part of the SQL migration, to ensure only high-confidence albums are created.
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 13;
            }

            if (currentVersion < 14)
            {
                spdlog::info("Migrating database from version 13 to 14 - Adding bitrate column to Albums table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Add bitrate column to Albums table
                    const char* addBitrateColumn = R"SQL(
                        ALTER TABLE Albums ADD COLUMN bitrate INTEGER;
                    )SQL";

                    if (!m_db.execute(addBitrateColumn))
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to add bitrate column to Albums table: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add bitrate column: " + error);
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(14); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 14.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Migration to version 14 completed successfully.");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 14;
            }

            if (currentVersion < 15)
            {
                spdlog::info("Migrating database from version 14 to 15 - Adding actual_path column to Folders table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Add actual_path column to Folders table to store case-preserving paths
                    const char* addActualPathColumn = R"SQL(
                        ALTER TABLE Folders ADD COLUMN actual_path TEXT;
                    )SQL";

                    if (!m_db.execute(addActualPathColumn))
                    {
                        const auto error{m_db.getLastError()};
                        // Check if column already exists (some databases might have been partially migrated)
                        if (error.find("duplicate column name") == std::string::npos)
                        {
                            spdlog::error("Failed to add actual_path column to Folders table: {}", error);
                            return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add actual_path column: " + error);
                        }
                        else
                        {
                            spdlog::info("actual_path column already exists, continuing migration.");
                        }
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(15); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 15.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Migration to version 15 completed successfully.");
                        spdlog::info("Note: actual_path will be populated during the next library scan.");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 15;
            }

            if (currentVersion < 16)
            {
                spdlog::info("Migrating database from version 15 to 16 - Adding MixMarkers table...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create MixMarkers table for mix-wide markers
                    const char* createMixMarkersTable = R"SQL(
                        CREATE TABLE IF NOT EXISTS MixMarkers (
                            marker_id INTEGER PRIMARY KEY AUTOINCREMENT,
                            mix_id INTEGER NOT NULL,
                            position_ms INTEGER NOT NULL,
                            comment TEXT NOT NULL,
                            color TEXT,
                            emoji TEXT,
                            created_at INTEGER NOT NULL,
                            updated_at INTEGER NOT NULL,
                            FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE
                        );
                    )SQL";
                    
                    if (!m_db.execute(createMixMarkersTable))
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to create MixMarkers table: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create MixMarkers table: " + error);
                    }
                    
                    // Create indices for efficient queries
                    const char* createMixMarkersIndices = R"SQL(
                        CREATE INDEX IF NOT EXISTS idx_mix_markers_mix_id ON MixMarkers(mix_id);
                        CREATE INDEX IF NOT EXISTS idx_mix_markers_position ON MixMarkers(mix_id, position_ms);
                    )SQL";
                    
                    if (!m_db.execute(createMixMarkersIndices))
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to create MixMarkers indices: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create MixMarkers indices: " + error);
                    }
                    
                    // Update schema version
                    if (auto result = setDBSchemaVersion(16); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 16.");
                    }
                    
                    if (transaction.commit())
                    {
                        spdlog::info("Migration to version 16 completed successfully. MixMarkers table created.");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 16;
            }

            // Migration to version 17: Add EQPresets table
            if (currentVersion < 17)
            {
                spdlog::info("Migrating database from version 16 to 17 (EQ Presets)...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create EQPresets table
                    const char* createEQPresetsTable = R"SQL(
                        CREATE TABLE IF NOT EXISTS EQPresets (
                            preset_id INTEGER PRIMARY KEY,
                            name TEXT NOT NULL UNIQUE,
                            is_deletable INTEGER NOT NULL DEFAULT 1,
                            settings_json TEXT NOT NULL
                        );
                    )SQL";
                    
                    if (!m_db.execute(createEQPresetsTable))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create EQPresets table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create EQPresets table: " + m_db.getLastError());
                    }
                    
                    // Through the shared seeder, so what a database that migrated here holds and what
                    // one created from scratch holds are the same rows by construction.
                    if (auto result = seedDefaultEQPresets(); !result.isOk())
                    {
                        transaction.rollback();
                        return result;
                    }


                    if (auto result = setDBSchemaVersion(17); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 17.");
                    }
                    
                    if (transaction.commit())
                    {
                        spdlog::info("Migration to version 17 completed successfully. EQPresets table created with default presets.");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 17;
            }
            // Migration to version 18: Add ReverbPresets table
            if (currentVersion < 18)
            {
                spdlog::info("Migrating database from version 17 to 18 (Reverb Presets)...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Create ReverbPresets table
                    const char* createReverbPresetsTable = R"SQL(
                        CREATE TABLE IF NOT EXISTS ReverbPresets (
                            preset_id INTEGER PRIMARY KEY,
                            name TEXT NOT NULL UNIQUE,
                            is_deletable INTEGER NOT NULL DEFAULT 1,
                            settings_json TEXT NOT NULL,
                            created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
                            updated_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
                        );
                    )SQL";
                    
                    if (!m_db.execute(createReverbPresetsTable))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create ReverbPresets table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to create ReverbPresets table: " + m_db.getLastError());
                    }
                    
                    // Through the shared seeder, for the same reason as the EQ presets above.
                    if (auto result = seedDefaultReverbPresets(); !result.isOk())
                    {
                        transaction.rollback();
                        return result;
                    }


                    // Update schema version
                     if (auto result = setDBSchemaVersion(18); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 18.");
                    }
                    
                    if (transaction.commit())
                    {
                        spdlog::info("Migration to version 18 completed successfully. ReverbPresets table created with factory presets.");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    spdlog::error("Failed to begin transaction for migration to version 18.");
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 18;
            }

            // Migration to version 19: Export Organization System
            if (currentVersion < 19)
            {
                spdlog::info("Migrating database from version 18 to 19 (Export Organization)...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Add new columns to Mixes table for export tracking
                    if (!m_db.execute("ALTER TABLE Mixes ADD COLUMN exported_at INTEGER;"))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to add exported_at column to Mixes table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB,
                            "Failed to add exported_at column: " + m_db.getLastError());
                    }

                    if (!m_db.execute("ALTER TABLE Mixes ADD COLUMN export_folder TEXT;"))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to add export_folder column to Mixes table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB,
                            "Failed to add export_folder column: " + m_db.getLastError());
                    }

                    // Create ExportFolders table
                    const char* createExportFoldersTable = R"SQL(
                        CREATE TABLE IF NOT EXISTS ExportFolders (
                            folder_id INTEGER PRIMARY KEY,
                            name TEXT NOT NULL UNIQUE COLLATE NOCASE,
                            display_order INTEGER,
                            created_at INTEGER NOT NULL,
                            description TEXT
                        );
                    )SQL";

                    if (!m_db.execute(createExportFoldersTable))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create ExportFolders table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB,
                            "Failed to create ExportFolders table: " + m_db.getLastError());
                    }

                    // Create index for sorting
                    if (!m_db.execute("CREATE INDEX idx_export_folders_order ON ExportFolders(display_order);"))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create ExportFolders index: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB,
                            "Failed to create ExportFolders index: " + m_db.getLastError());
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(19); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 19.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Successfully migrated to version 19 (Export Organization).");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 19;
            }

            if (currentVersion < 20)
            {
                spdlog::info("Migrating database from version 19 to 20 (WorkingSet Mix Counter)...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Add next_mix_number column to WorkingSets table
                    if (!m_db.execute("ALTER TABLE WorkingSets ADD COLUMN next_mix_number INTEGER DEFAULT 1;"))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to add next_mix_number column to WorkingSets table: {}", m_db.getLastError());
                        return DbResult::failure(DbResultStatus::ErrorDB,
                            "Failed to add next_mix_number column: " + m_db.getLastError());
                    }

                    // Update schema version
                    if (auto result = setDBSchemaVersion(20); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 20.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Successfully migrated to version 20 (WorkingSet Mix Counter).");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 20;
            }

            if (currentVersion < 21)
            {
                spdlog::info("Migrating database from version 20 to 21 (Master Plugin Chain)...");
                if (SqliteTransaction transaction{m_db})
                {
                    const auto createTableSql = R"SQL(
                        CREATE TABLE IF NOT EXISTS MasterChainPlugins (
                            order_index INTEGER PRIMARY KEY,
                            plugin_format TEXT NOT NULL,
                            identifier TEXT NOT NULL,
                            name TEXT,
                            manufacturer TEXT,
                            version TEXT,
                            is_enabled INTEGER NOT NULL DEFAULT 1,
                            state_blob BLOB
                        );
                    )SQL";

                    if (!m_db.execute(createTableSql))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create MasterChainPlugins table: {}", m_db.getLastError());
                        return DbResult::failure(
                            DbResultStatus::ErrorDB,
                            "Failed to create MasterChainPlugins table: " + m_db.getLastError());
                    }

                    if (!m_db.execute(
                            "CREATE INDEX IF NOT EXISTS idx_masterchain_identifier "
                            "ON MasterChainPlugins(plugin_format, identifier);"))
                    {
                        transaction.rollback();
                        spdlog::error("Failed to create MasterChainPlugins index: {}", m_db.getLastError());
                        return DbResult::failure(
                            DbResultStatus::ErrorDB,
                            "Failed to create MasterChainPlugins index: " + m_db.getLastError());
                    }

                    if (auto result = setDBSchemaVersion(21); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 21.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Successfully migrated to version 21 (Master Plugin Chain).");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 21;
            }

            // Migration to version 22: Remove unused indexes and abandoned MixUndoHistory table
            if (currentVersion < 22)
            {
                spdlog::info("Migrating database from version 21 to 22 (cleanup unused indexes and tables)...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Drop unused indexes (rating and liked_status columns are never used)
                    m_db.execute("DROP INDEX IF EXISTS idx_tracks_rating;");
                    m_db.execute("DROP INDEX IF EXISTS idx_tracks_liked_status;");

                    // Drop abandoned MixUndoHistory table (undo is handled in-memory by UndoManager)
                    m_db.execute("DROP TABLE IF EXISTS MixUndoHistory;");

                    if (auto result = setDBSchemaVersion(22); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 22.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Successfully migrated to version 22 (removed unused indexes and MixUndoHistory).");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 22;
            }

            if (currentVersion < 23)
            {
                spdlog::info("Migrating database from version 22 to 23 (add pending_export_settings to Mixes)...");
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("ALTER TABLE Mixes ADD COLUMN pending_export_settings TEXT;"))
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to add pending_export_settings column.");
                    }

                    if (auto result = setDBSchemaVersion(23); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 23.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Successfully migrated to version 23 (pending_export_settings).");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 23;
            }

            if (currentVersion < 24)
            {
                spdlog::info("Migrating database from version 23 to 24 (de-duplicate tracks; enforce UNIQUE(folder_id, filename))...");
                if (SqliteTransaction transaction{m_db})
                {
                    // Collapse duplicate Tracks rows sharing (folder_id, filename) onto the lowest
                    // track_id, remapping every reference, so the UNIQUE index can be created. Older
                    // libraries accumulated duplicates from overlapping roots + repeated scans.
                    //
                    // Through the guarded runner, like v31: a database created from scratch at v12 has
                    // neither TrackMarkers nor the FTS index, and this rung used to fail on the first
                    // of them and strand the ladder at 23.
                    if (!runTrackDedupeSteps(m_db))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v24 de-duplication migration failed: " + error);
                    }

                    if (auto result = setDBSchemaVersion(24); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 24.");
                    }

                    if (transaction.commit())
                    {
                        spdlog::info("Successfully migrated to version 24 (de-duplicated tracks; UNIQUE(folder_id, filename)).");
                    }
                    else
                    {
                        const auto error{m_db.getLastError()};
                        spdlog::error("Failed to commit migration transaction: {}", error);
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration: " + error);
                    }
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 24;
            }

            if (currentVersion < 25)
            {
                spdlog::info("Migrating database from version 24 to 25 - Keeping the FTS search index in sync...");
                // The Tracks/TrackTags triggers maintain the TracksSearchData content table, but
                // nothing kept the external-content FTS index (TracksSearchFTS) in sync - it was
                // only ever populated by an explicit 'rebuild'. So tracks added/edited by a scan
                // never became searchable. Add triggers on TracksSearchData itself (where old/new
                // search_content are available, exactly what FTS5's external-content 'delete'
                // needs) and rebuild once to repair the existing backlog.
                if (SqliteTransaction transaction{m_db})
                {
                    const char *ftsSyncSteps[] = {
                        R"SQL(CREATE TRIGGER IF NOT EXISTS tracksdata_fts_ai AFTER INSERT ON TracksSearchData BEGIN
                            INSERT INTO TracksSearchFTS(rowid, search_content) VALUES (new.track_id, new.search_content);
                        END;)SQL",
                        R"SQL(CREATE TRIGGER IF NOT EXISTS tracksdata_fts_ad AFTER DELETE ON TracksSearchData BEGIN
                            INSERT INTO TracksSearchFTS(TracksSearchFTS, rowid, search_content) VALUES ('delete', old.track_id, old.search_content);
                        END;)SQL",
                        R"SQL(CREATE TRIGGER IF NOT EXISTS tracksdata_fts_au AFTER UPDATE ON TracksSearchData BEGIN
                            INSERT INTO TracksSearchFTS(TracksSearchFTS, rowid, search_content) VALUES ('delete', old.track_id, old.search_content);
                            INSERT INTO TracksSearchFTS(rowid, search_content) VALUES (new.track_id, new.search_content);
                        END;)SQL",
                        "INSERT INTO TracksSearchFTS(TracksSearchFTS) VALUES('rebuild');",
                    };
                    // A database created from scratch between v12 and v32 has no search tables at
                    // all - they came only from the v12 rung, never from initialSqlStatements - so
                    // there is no index here to keep in sync and every step below would fail on the
                    // first missing table. The v32 rung creates these same three triggers, from the
                    // one definition in convergenceSqlStatements, once the tables themselves exist,
                    // and backfills the content. So this rung has nothing to do rather than
                    // something to fail at.
                    if (m_db.doesTableExist("TracksSearchData"))
                    {
                        for (const char *step : ftsSyncSteps)
                        {
                            if (!m_db.execute(step))
                            {
                                const auto error{m_db.getLastError()};
                                transaction.rollback();
                                return DbResult::failure(DbResultStatus::ErrorDB, "v25 FTS-sync migration failed: " + error);
                            }
                        }
                    }
                    else
                    {
                        spdlog::warn("v25: this database has no search tables, so there is no FTS index to sync; the v32 rung creates both.");
                    }

                    if (auto result = setDBSchemaVersion(25); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 25.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 25 - FTS index now stays in sync automatically.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 25;
            }

            if (currentVersion < 26)
            {
                spdlog::info("Migrating database from version 25 to 26 - adding the Genres vocabulary...");
                // Albums.genres has existed (unused, empty) since the table was created. The headline
                // genre now written from the mix editor needs a controlled vocabulary to pick from, so
                // add the table and seed it. No Albums data is touched.
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("CREATE TABLE IF NOT EXISTS Genres (genre_id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE);"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v26 Genres migration failed: " + error);
                    }

                    if (const auto seedResult{seedDefaultGenres()}; !seedResult.isOk())
                    {
                        transaction.rollback();
                        return seedResult;
                    }

                    if (auto result = setDBSchemaVersion(26); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 26.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 26 - Genres vocabulary available.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 26;
            }

            if (currentVersion < 27)
            {
                spdlog::info("Migrating database from version 26 to 27 - adding MixRecovery...");
                // What a mix contained when it was exported, so it survives the loss of what it
                // describes. Nothing is backfilled here: capturing the existing 1109 mixes is a
                // deliberate one-off, not something to do silently inside a migration against a
                // multi-gigabyte library.
                //
                // Table, foreign key and both indexes go in one transaction with the version stamp. A
                // half-applied migration - the table without its indexes, or without the bump - would be
                // worse than none, because the next run would believe the work was done.
                if (SqliteTransaction transaction{m_db})
                {
                    const char *const statements[] = {
                        R"SQL(
        CREATE TABLE IF NOT EXISTS MixRecovery(
            mix_id          INTEGER NOT NULL,
            order_in_mix    INTEGER NOT NULL,
            captured_at     INTEGER NOT NULL,
            mix_name        TEXT NOT NULL,
            track_id        INTEGER,
            artist_name     TEXT,
            album_title     TEXT,
            title           TEXT,
            filename        TEXT,
            folder_path     TEXT,
            duration        INTEGER,
            filesize_bytes  INTEGER,
            bpm             INTEGER,
            mix_data        TEXT,
            PRIMARY KEY (mix_id, order_in_mix),
            FOREIGN KEY (mix_id) REFERENCES Mixes(mix_id) ON DELETE CASCADE
        );)SQL",
                        "CREATE INDEX IF NOT EXISTS idx_mixrecovery_track ON MixRecovery(track_id);",
                        "CREATE INDEX IF NOT EXISTS idx_mixrecovery_fileident ON MixRecovery(filename, filesize_bytes);",
                    };

                    for (const auto *const statement : statements)
                    {
                        if (!m_db.execute(statement))
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, "v27 MixRecovery migration failed: " + error);
                        }
                    }

                    if (auto result = setDBSchemaVersion(27); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 27.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 27 - MixRecovery available.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 27;
            }

            if (currentVersion < 28)
            {
                spdlog::info("Migrating database from version 27 to 28 - MixRecovery remembers the mix length...");
                // The recovery record described a mix's tracks but not how long the mix was, so anything
                // rendering it had to ask the live mix - which, for a mix edited since, is a different
                // mix. Nullable, because rows written under v27 genuinely do not know.
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("ALTER TABLE MixRecovery ADD COLUMN total_duration INTEGER;"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v28 MixRecovery migration failed: " + error);
                    }

                    if (auto result = setDBSchemaVersion(28); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 28.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 28 - MixRecovery remembers the mix length.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 28;
            }

            if (currentVersion < 29)
            {
                spdlog::info("Migrating database from version 28 to 29 - MixRecovery can describe a damaged mix...");
                // Until now a mix that had already lost rows was refused rather than recorded, so
                // the mixes most in need of a record were the ones without one. They can now be
                // recorded as partial, which needs a way to say so.
                //
                // NOT NULL DEFAULT 1 rather than nullable: every existing row came from a capture
                // that refused anything incomplete, so "whole" is not a guess about them, it is
                // what the old rule guaranteed.
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("ALTER TABLE MixRecovery ADD COLUMN is_complete INTEGER NOT NULL DEFAULT 1;"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v29 MixRecovery migration failed: " + error);
                    }

                    if (auto result = setDBSchemaVersion(29); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 29.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 29 - MixRecovery can describe a damaged mix.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 29;
            }

            if (currentVersion < 30)
            {
                spdlog::info("Migrating database from version 29 to 30 - MixRecovery remembers where a track was in the mix...");
                // order_in_mix is half the primary key, so it has to be the position within the
                // record. For a damaged mix that is not the position the mix stored, and the
                // difference between them is the only surviving evidence of where rows were lost.
                //
                // Filled in from order_in_mix for every existing row, which is correct for all of
                // them: an intact record has the two equal by the rule that let it be written, and
                // the partial records that exist so far were written with the mix's own positions
                // copied straight across.
                if (SqliteTransaction transaction{m_db})
                {
                    // Then the record positions are normalised, so that order_in_mix means the same
                    // thing in every row that exists rather than only in rows written from here on.
                    // The partial records written under v29 kept the mix's own positions, gaps and
                    // all, and those are now preserved in the new column instead.
                    //
                    // Two passes, because order_in_mix is half the primary key and renumbering in
                    // place can collide with a row that has not moved yet. The first pass maps every
                    // value to -1-value: still unique within a mix, and disjoint from the range the
                    // second pass writes. The second sets each row to its rank among the mix's source
                    // positions, which are unique per mix because they were the primary key a moment
                    // ago.
                    if (!m_db.execute("ALTER TABLE MixRecovery ADD COLUMN source_order_in_mix INTEGER;") ||
                        !m_db.execute("UPDATE MixRecovery SET source_order_in_mix = order_in_mix;") ||
                        !m_db.execute("UPDATE MixRecovery SET order_in_mix = -1 - order_in_mix;") ||
                        !m_db.execute("UPDATE MixRecovery SET order_in_mix = (SELECT COUNT(*) FROM MixRecovery r2 "
                                      "WHERE r2.mix_id = MixRecovery.mix_id AND r2.source_order_in_mix < MixRecovery.source_order_in_mix);"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v30 MixRecovery migration failed: " + error);
                    }

                    if (auto result = setDBSchemaVersion(30); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 30.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 30 - MixRecovery remembers where a track was in the mix.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 30;
            }

            if (currentVersion < 31)
            {
                spdlog::info("Migrating database from version 30 to 31 - one Folders row per path...");
                // Folders had no unique index on its path, so a second row for a path that already had
                // one was a legal insert - and the consequence was permanent: buildCacheIfNeeded
                // refuses to finish a cache holding two rows for one path, so from the first duplicate
                // onwards the cache could never be rebuilt, every lookup missed, and every folder
                // touched after that got another row of its own.
                //
                // Adding the index means merging whatever duplicates a library already carries. The
                // losers are folded onto the lowest folder_id for the path: their children are
                // re-parented, their tracks moved, and only then are they deleted. Deleting them first
                // and letting ON DELETE CASCADE sort it out would take the tracks and the mix rows
                // that reference them (MixTracks.track_id cascades) with it.
                if (SqliteTransaction transaction{m_db})
                {
                    const auto runSteps = [this](const auto &steps)
                    {
                        for (const char *step : steps)
                        {
                            if (!m_db.execute(step))
                            {
                                return false;
                            }
                        }
                        return true;
                    };

                    // The blanks become NULLs first, so the reconstruction below has one thing to look
                    // for rather than two.
                    const char *blankSteps[] = {
                        "UPDATE Folders SET root_path = NULL WHERE root_path = '';",
                    };

                    if (!runSteps(blankSteps))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v31 folder de-duplication failed: " + error);
                    }

                    if (const auto backfill{reconstructMissingFolderPaths()}; !backfill.isOk())
                    {
                        transaction.rollback();
                        return backfill;
                    }

                    const char *mapSteps[] = {
                        "CREATE TEMP TABLE _folder_dup_map AS "
                        "SELECT f.folder_id AS old_id, m.canonical_id FROM Folders f "
                        "JOIN (SELECT root_path, MIN(folder_id) AS canonical_id FROM Folders "
                        "WHERE root_path IS NOT NULL GROUP BY root_path HAVING COUNT(*) > 1) m "
                        "ON f.root_path = m.root_path WHERE f.folder_id <> m.canonical_id;",
                        "CREATE INDEX _folder_dup_map_idx ON _folder_dup_map(old_id);",
                    };

                    if (!runSteps(mapSteps))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v31 folder de-duplication failed: " + error);
                    }

                    int64_t duplicateFolders = 0;
                    {
                        SqliteStatement countStmt{m_db, "SELECT COUNT(*) FROM _folder_dup_map"};
                        if (!countStmt.isValid() || !countStmt.getNextResult())
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, "v31 could not count duplicate folders: " + error);
                        }
                        duplicateFolders = countStmt.getInt64(0);
                    }

                    if (duplicateFolders > 0)
                    {
                        spdlog::warn("v31: {} duplicate folder row(s) to merge.", duplicateFolders);

                        // UNIQUE(folder_id, filename) comes off for the move and is put back by
                        // trackDedupeSteps below: two rows for one path can each hold the same
                        // filename, and both have to survive the move long enough to be collapsed
                        // onto one track_id with their mix and working set rows remapped.
                        //
                        // Albums are merged before they are moved. The index on (title, folder_id) is
                        // unique, so two albums of one title cannot share the keeper folder - and the
                        // one that would have to give way is not dropped: what the survivor has no
                        // value for is taken from it, then its tracks are pointed at the survivor, and
                        // only then is it deleted. Letting it cascade away with its folder instead
                        // would take the user's genres, moods, tags and bandcamp link with it and set
                        // every referencing Tracks.album_id to NULL, which nothing later restores - the
                        // album pass (discoverAlbums) creates a row where there is none, and there
                        // would be one.
                        //
                        // Albums of different titles are left alone. A folder is allowed to hold
                        // several, so co-locating them is not a collision to resolve.
                        //
                        // Where both have a value, the survivor keeps its own. There is no merge rule
                        // for two different free-text genre lists that is better than picking one.
                        const char *mergeSteps[] = {
                            "UPDATE Folders SET parent_id = (SELECT canonical_id FROM _folder_dup_map WHERE old_id = Folders.parent_id) "
                            "WHERE parent_id IN (SELECT old_id FROM _folder_dup_map);",
                            "DROP INDEX IF EXISTS idx_tracks_parent_filename;",
                            "UPDATE Tracks SET folder_id = (SELECT canonical_id FROM _folder_dup_map WHERE old_id = Tracks.folder_id) "
                            "WHERE folder_id IN (SELECT old_id FROM _folder_dup_map);",
                            // Every album that is about to share a folder, with the folder it is headed
                            // for. Built before anything moves, so which album survives a title
                            // collision is decided here and not by the order an UPDATE happens to visit
                            // rows in: it is the lowest album_id among the albums that would share a
                            // (folder, title), the same rule the folder and track merges use. With no
                            // album on the keeper and same-title albums on two losers, that is still
                            // one determinate answer.
                            "CREATE TEMP TABLE _album_group AS "
                            "SELECT a.album_id, a.title, "
                            "COALESCE((SELECT d.canonical_id FROM _folder_dup_map d WHERE d.old_id = a.folder_id), a.folder_id) AS target_folder "
                            "FROM Albums a WHERE a.folder_id IN (SELECT old_id FROM _folder_dup_map) "
                            "OR a.folder_id IN (SELECT canonical_id FROM _folder_dup_map);",
                            "CREATE TEMP TABLE _album_dup_map AS "
                            "SELECT g.album_id AS old_id, m.canonical_id FROM _album_group g "
                            "JOIN (SELECT target_folder, title, MIN(album_id) AS canonical_id FROM _album_group "
                            "GROUP BY target_folder, title) m ON g.target_folder = m.target_folder AND g.title = m.title "
                            "WHERE g.album_id <> m.canonical_id;",
                            "CREATE INDEX _album_dup_map_idx ON _album_dup_map(old_id);",
                        };

                        // One statement per column, all the same shape, generated rather than written
                        // out seven times. "No value" is spelled three ways here and the guard has to
                        // know all of them: NULL, '', and '[]' - genres, moods and tags are JSON
                        // arrays, and vectorToJsonArray writes an empty one as '[]'. It is the same
                        // test SqliteAlbumManager uses when it asks whether an album carries genres.
                        // On the columns that hold no JSON the '[]' arm is simply never true.
                        static constexpr const char *mergeableAlbumColumns[] = {
                            "album_artist", "year", "genres", "moods", "tags", "bandcamp_url", "bitrate"};

                        const auto mergeAlbumFields = [this]()
                        {
                            for (const auto *column : mergeableAlbumColumns)
                            {
                                const auto sql{std::format("UPDATE Albums SET {0} = COALESCE("
                                                           "(SELECT o.{0} FROM Albums o JOIN _album_dup_map m ON o.album_id = m.old_id "
                                                           "WHERE m.canonical_id = Albums.album_id "
                                                           "AND o.{0} IS NOT NULL AND o.{0} <> '' AND o.{0} <> '[]' "
                                                           "ORDER BY o.album_id LIMIT 1), {0}) "
                                                           "WHERE ({0} IS NULL OR {0} = '' OR {0} = '[]') "
                                                           "AND album_id IN (SELECT canonical_id FROM _album_dup_map);",
                                    column)};
                                if (!m_db.execute(sql.c_str()))
                                {
                                    return false;
                                }
                            }
                            return true;
                        };

                        const char *albumTailSteps[] = {
                            "UPDATE Tracks SET album_id = (SELECT canonical_id FROM _album_dup_map WHERE old_id = Tracks.album_id) "
                            "WHERE album_id IN (SELECT old_id FROM _album_dup_map);",
                            "DELETE FROM Albums WHERE album_id IN (SELECT old_id FROM _album_dup_map);",
                            // Only now, with every collision already resolved, do the survivors move.
                            // A plain UPDATE: nothing can be in its way, because anything that would
                            // have been was just merged into it.
                            "UPDATE Albums SET folder_id = (SELECT canonical_id FROM _folder_dup_map WHERE old_id = Albums.folder_id) "
                            "WHERE folder_id IN (SELECT old_id FROM _folder_dup_map);",
                            "DROP TABLE _album_dup_map;",
                            "DROP TABLE _album_group;",
                            "DELETE FROM Folders WHERE folder_id IN (SELECT old_id FROM _folder_dup_map);",
                        };

                        // The dedupe steps go through the guarded runner, which leaves out the ones
                        // whose tables a database created from scratch never got. The guard used to
                        // live here; it belongs with the steps, because v24 runs them too and used to
                        // run them unguarded.
                        if (!runSteps(mergeSteps) || !mergeAlbumFields() || !runSteps(albumTailSteps) || !runTrackDedupeSteps(m_db))
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, "v31 folder merge failed: " + error);
                        }
                    }

                    // Dropped before it is created, the way v24 does it: a database stamped below 31
                    // is not supposed to carry this index, but if one ever does, recreating it is how
                    // this rung guarantees the index it means rather than accepting whatever is there
                    // under that name.
                    const char *indexSteps[] = {
                        "DROP TABLE _folder_dup_map;",
                        "DROP INDEX IF EXISTS idx_folders_root_path;",
                        "CREATE UNIQUE INDEX idx_folders_root_path ON Folders(root_path);",
                    };

                    if (!runSteps(indexSteps))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v31 could not create the unique folder path index: " + error);
                    }

                    if (auto result = setDBSchemaVersion(31); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 31.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 31 - one Folders row per path.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 31;
            }

            if (currentVersion < 32)
            {
                spdlog::info("Migrating database from version 31 to 32 - a new database gets what the ladder used to add...");
                // The repair half of the divergence convergenceSqlStatements documents. Two kinds of
                // database arrive here and both are handled by the same statements: one that migrated
                // up the ladder and already has all of it, and one that was created from scratch at
                // v22 or later and has none of it. Everything is IF NOT EXISTS, so the first is a
                // no-op and the second is repaired.
                if (SqliteTransaction transaction{m_db})
                {
                    for (const char *sql : convergenceSqlStatements)
                    {
                        if (!m_db.execute(sql))
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, "v32 schema convergence failed: " + error);
                        }
                    }

                    // A library created without the search tables has been scanned without them too, so
                    // the content table has to be filled from what is already in Tracks - the triggers
                    // above only maintain it from here on. OR IGNORE because a database that has had
                    // them all along has these rows already.
                    const char *searchBackfill[] = {
                        R"SQL(
                        INSERT OR IGNORE INTO TracksSearchData (track_id, search_content)
                        SELECT
                            t.track_id,
                            COALESCE(t.title, '') || ' ' ||
                            COALESCE(t.artist_name, '') || ' ' ||
                            COALESCE(t.album_title, '') || ' ' ||
                            COALESCE(t.filename, '') || ' ' ||
                            COALESCE(f.root_path, '') || ' ' ||
                            COALESCE(f.name, '') || ' ' ||
                            COALESCE(
                                (SELECT GROUP_CONCAT(Tags.name, ' ')
                                 FROM TrackTags tt
                                 JOIN Tags ON tt.tag_id = Tags.tag_id
                                 WHERE tt.track_id = t.track_id),
                                ''
                            )
                        FROM Tracks t
                        LEFT JOIN Folders f ON t.folder_id = f.folder_id;)SQL",
                        "INSERT INTO TracksSearchFTS(TracksSearchFTS) VALUES('rebuild');",
                        // Divergence in the other direction, and the reason to walk the whole ladder
                        // rather than only the tables that were missing: the v6 rung named this index
                        // idx_mixtracks_order and the schema a new database is built from names the
                        // same two columns idx_mixtracks_mix_order, so a migrated library carries the
                        // old name and lacks idx_mixtracks_track entirely. Both are created above by
                        // initialSqlStatements on a new database; here the old one goes.
                        "DROP INDEX IF EXISTS idx_mixtracks_order;",
                        "CREATE INDEX IF NOT EXISTS idx_mixtracks_mix_order ON MixTracks(mix_id, order_in_mix);",
                        "CREATE INDEX IF NOT EXISTS idx_mixtracks_track ON MixTracks(track_id);",
                    };

                    // Before the steps above run: the rebuild drops MixTracks, which takes its indexes
                    // with it, and the last three of those steps are what put them back under the
                    // names the current schema uses.
                    if (const auto rebuilt{rebuildMixTracksWithoutPrimaryKey()}; !rebuilt.isOk())
                    {
                        transaction.rollback();
                        return rebuilt;
                    }

                    for (const char *sql : searchBackfill)
                    {
                        if (!m_db.execute(sql))
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, "v32 search backfill failed: " + error);
                        }
                    }

                    if (auto result = seedDefaultEQPresets(); !result.isOk())
                    {
                        transaction.rollback();
                        return result;
                    }

                    if (auto result = seedDefaultReverbPresets(); !result.isOk())
                    {
                        transaction.rollback();
                        return result;
                    }

                    if (auto result = setDBSchemaVersion(32); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 32.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 32 - a new database gets what the ladder used to add.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 32;
            }

            if (currentVersion < 33)
            {
                spdlog::info("Migrating database from version 32 to 33 - a working set stores its own track order...");
                // Until now a working set was displayed in the ORDER BY of its saved column sort. Each
                // set is numbered by that same sort here, so it shows exactly what it showed before.
                if (SqliteTransaction transaction{m_db})
                {
                    const auto fail = [this, &transaction](std::string_view what)
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, std::format("v33 {} failed: {}", what, error));
                    };

                    // Every set is read before anything is written. A read that stops part way would
                    // otherwise leave the sets after the failure unnumbered under a schema stamped 33,
                    // which no later open would revisit - so a failed read is a failed migration.
                    std::vector<std::pair<WorkingSetId, std::vector<SortOrderInfo>>> workingSets;
                    {
                        SqliteStatement stmt{m_db, "SELECT ws_id, sort_order FROM WorkingSets;"};
                        while (stmt.getNextResult())
                        {
                            workingSets.emplace_back(stmt.getInt64(0), stmt.isNull(1) ? std::vector<SortOrderInfo>{} : parseSortOrderJson(stmt.getText(1)));
                        }
                        if (!stmt.isValid() || stmt.hasError())
                        {
                            return fail("reading the working sets");
                        }
                    }

                    // Checked rather than assumed, as v10 does: the migration self tests build a database
                    // from today's schema and stamp it back to an older version, and that database
                    // already has the column. A real library below 33 never does.
                    bool hasPosition{false};
                    {
                        SqliteStatement columns{m_db, "PRAGMA table_info(WorkingSetTracks);"};
                        while (columns.getNextResult())
                        {
                            hasPosition = hasPosition || columns.getText(1) == "position";
                        }
                        if (!columns.isValid() || columns.hasError())
                        {
                            return fail("reading the WorkingSetTracks columns");
                        }
                    }

                    if (!(hasPosition || m_db.execute("ALTER TABLE WorkingSetTracks ADD COLUMN position INTEGER;")) ||
                        !m_db.execute("CREATE INDEX IF NOT EXISTS idx_workingsettracks_position ON WorkingSetTracks(ws_id, position);"))
                    {
                        return fail("working set position column");
                    }

                    for (auto &[workingSetId, sortOrder] : workingSets)
                    {
                        // A set without a sort displayed in whatever order SQLite returned; it is given
                        // the order a new set starts in, and saved as such so the header shows it.
                        if (sortOrder.empty())
                        {
                            sortOrder = defaultWorkingSetSortOrder();
                            SqliteStatement save{m_db, "UPDATE WorkingSets SET sort_order = ? WHERE ws_id = ?;"};
                            if (!save.isValid() || !save.addParam(sortOrderToJson(sortOrder)) || !save.addParam(workingSetId) || !save.execute())
                            {
                                return fail(std::format("saving the sort of working set {}", workingSetId));
                            }
                        }
                        if (!numberUnpositionedTracks(m_db, workingSetId, sortOrder))
                        {
                            return fail(std::format("numbering working set {}", workingSetId));
                        }
                    }

                    if (auto result = setDBSchemaVersion(33); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 33.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 33 - {} working set(s) numbered.", workingSets.size());
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 33;
            }

            if (currentVersion < 34)
            {
                spdlog::info("Migrating database from version 33 to 34 - bad_format marks are re-checked...");
                // Until now BPM analysis marked an MP3 bad_format whenever its pre-check turned the file
                // down - for size and bitrate policies, and for padding after the ID3v2 tag that the
                // decoder reads past (#77). The background analyzer never retries a bad_format track, so
                // those marks kept playable files out of it for good. Which marks were wrong cannot be
                // told from the table, so all of them go back to unknown: the background analyzer
                // retries each once, and a file that really cannot be read is marked again.
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("UPDATE Tracks SET status = 'unknown' WHERE status = 'bad_format';"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v34 resetting bad_format marks failed: " + error);
                    }
                    const auto reset = m_db.getChangesCount();

                    if (auto result = setDBSchemaVersion(34); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 34.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 34 - {} bad_format mark(s) reset for re-checking.", reset);
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 34;
            }

            if (currentVersion < 35)
            {
                spdlog::info("Migrating database from version 34 to 35 - MixRecovery remembers when entries were restored...");
                // A track whose file comes back after it was deleted is put back into the mixes recorded
                // with it (#35). Without remembering that it was, a restored track the user then takes out
                // of the mix by hand would be put back by every scan that follows. Nothing has been
                // restored before this version, so every existing row starts as NULL.
                if (SqliteTransaction transaction{m_db})
                {
                    // Checked rather than assumed, as v33 does: the migration self tests build a database from
                    // today's schema and stamp it back to an older version, and that database already has the
                    // column. A real library below 35 never does.
                    bool hasColumn{false};
                    {
                        SqliteStatement columns{m_db, "PRAGMA table_info(MixRecovery);"};
                        while (columns.getNextResult())
                        {
                            hasColumn = hasColumn || columns.getText(1) == "restored_at";
                        }
                        if (!columns.isValid() || columns.hasError())
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, "v35 reading the MixRecovery columns failed: " + error);
                        }
                    }

                    if (!hasColumn && !m_db.execute("ALTER TABLE MixRecovery ADD COLUMN restored_at INTEGER;"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "v35 adding MixRecovery.restored_at failed: " + error);
                    }

                    if (auto result = setDBSchemaVersion(35); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 35.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 35 - MixRecovery remembers when entries were restored.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 35;
            }

            if (currentVersion < 36)
            {
                spdlog::info("Migrating database from version 35 to 36 - indexes for track deletion, albums by folder and library totals...");
                // Three indexes, the same statements a new database gets (#124):
                // - WorkingSetTracks(track_id): its primary key leads on ws_id, so every DELETE FROM Tracks
                //   scanned the whole table through the cascading foreign key.
                // - Albums(folder_id): the unique index leads on title, so getAlbumsInFolder and the cascade
                //   from Folders scanned the table.
                // - Tracks(filesize_bytes, duration): covers the unfiltered count/size/duration aggregate.
                if (SqliteTransaction transaction{m_db})
                {
                    for (const auto *statement : {"CREATE INDEX IF NOT EXISTS idx_workingsettracks_track ON WorkingSetTracks(track_id);",
                             "CREATE INDEX IF NOT EXISTS idx_albums_folder ON Albums(folder_id);",
                             "CREATE INDEX IF NOT EXISTS idx_tracks_stats ON Tracks(filesize_bytes, duration);"})
                    {
                        if (!m_db.execute(statement))
                        {
                            const auto error{m_db.getLastError()};
                            transaction.rollback();
                            return DbResult::failure(DbResultStatus::ErrorDB, std::format("v36 '{}' failed: {}", statement, error));
                        }
                    }

                    if (auto result = setDBSchemaVersion(36); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 36.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 36 - three indexes added.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 36;
            }

            if (currentVersion < 37)
            {
                spdlog::info("Migrating database from version 36 to 37 - an index for sorting by date added...");
                // The statement a new database gets (#202). Building it reads every track once.
                if (SqliteTransaction transaction{m_db})
                {
                    if (!m_db.execute("CREATE INDEX IF NOT EXISTS idx_tracks_date_added ON Tracks(date_added);"))
                    {
                        const auto error{m_db.getLastError()};
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, std::format("v37 index failed: {}", error));
                    }

                    if (auto result = setDBSchemaVersion(37); !result.isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to update schema version to 37.");
                    }

                    if (!transaction.commit())
                    {
                        return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit migration transaction.");
                    }
                    spdlog::info("Successfully migrated to version 37 - date added index added.");
                }
                else
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin migration transaction.");
                }
                currentVersion = 37;
            }

            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::saveTrackInfo(TrackInfo &trackInfo)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for saveTrackInfo.");
            }
            setLastError({});

            // One transaction for the row and its tags. Through SqliteTransaction, not a hand-written
            // BEGIN: this runs from the scanner and from the UI at once, and a transaction that does not
            // own the connection is joined by whatever the other thread runs meanwhile.
            SqliteTransaction transaction{m_db};
            if (!transaction)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin transaction: " + transaction.beginError());
            }

            // The id the row has, handed to the caller only once the transaction committed: a new row that is rolled
            // back has no id, and a caller holding one would retry as an UPDATE of nothing (#171).
            TrackId savedId = trackInfo.trackId;
            if (const auto written = writeTrackInsideTransaction(trackInfo, savedId); !written.isOk())
            {
                transaction.rollback();
                return written;
            }
            if (!transaction.commit())
            {
                // The transaction is still open and still owns the connection; its destructor rolls back.
                const auto failureMessage = setLastError("Failed to commit transaction: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
            trackInfo.trackId = savedId;
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::writeTrackInsideTransaction(const TrackInfo &trackInfo, TrackId &savedId)
        {
            if (trackInfo.filename.empty())
            {
                return DbResult::failure(DbResultStatus::ErrorGeneric, "Filename cannot be empty.");
            }

            bool success = false;
            savedId = trackInfo.trackId;
            if (trackInfo.trackId == -1)
            { // INSERT
                const std::string sql = R"SQL(
    INSERT INTO Tracks (folder_id, filename, last_modified_fs, filesize_bytes, date_added, last_scanned,
                        title, artist_name, album_title, album_artist_name, track_number, disc_number, year, 
                        duration, samplerate, channels, bitrate, codec_name,
                        bpm, intro_end, outro_start, key_string, beat_locations_json,
                        rating, liked_status, play_count, last_played,
                        internal_content_hash, user_notes, is_missing, status) 
    VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);
)SQL";

                SqliteStatement stmt{m_db, sql};
                if (stmt.isValid() && bindTrackInfoToStatement(stmt, trackInfo, false) && stmt.execute())
                {
                    savedId = m_db.getLastInsertRowId();
                    spdlog::debug("Inserted track ID: {}, Path: {}", savedId, pathToString(trackInfo.reconstructFullPath()));
                    success = true;
                }
            }
            else
            { // UPDATE
                const std::string sql = R"SQL(
    UPDATE Tracks SET folder_id=?, filename=?, last_modified_fs=?, filesize_bytes=?, date_added=?, last_scanned=?,
                      title=?, artist_name=?, album_title=?, album_artist_name=?, track_number=?, disc_number=?, year=?, 
                      duration=?, samplerate=?, channels=?, bitrate=?, codec_name=?,
                      bpm=?, intro_end=?, outro_start=?, key_string=?, beat_locations_json=?,
                      rating=?, liked_status=?, play_count=?, last_played=?,
                      internal_content_hash=?, user_notes=?, is_missing=?, status=?
    WHERE track_id = ?;
)SQL";

                SqliteStatement stmt{m_db, sql};
                if (stmt.isValid() && bindTrackInfoToStatement(stmt, trackInfo, true) && stmt.execute())
                {
                    spdlog::debug("Updated track ID: {}", trackInfo.trackId);
                    success = true;
                }
            }

            if (!success)
            {
                const auto failureMessage = setLastError("SaveTrackInfo failed: " + m_db.getLastError()); // Get last error from SqliteDatabase
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            // The tags replace the track's old ones - deleted first, then inserted - so a failure part way leaves the
            // track with fewer tags than either. It fails the save and rolls back with it, instead of committing that
            // and reporting success (#171). The error is read while the transaction still holds the connection.
            if (!updateTrackTagsFromInsideTransaction(savedId, trackInfo.tag_ids))
            {
                const auto failureMessage = setLastError("SaveTrackInfo could not write the track's tags: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::saveScannedTracks(std::span<const ScannedTrack> tracks)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for saveScannedTracks.");
            }
            setLastError({});
            if (tracks.empty())
            {
                return DbResult::success();
            }

            // One transaction for all of them, and so one wait for the disk. It holds the connection for as long
            // as it takes to write rows that are already in memory; the caller reads its files before it gets here.
            SqliteTransaction transaction{m_db};
            if (!transaction)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin transaction: " + transaction.beginError());
            }

            for (const auto &track : tracks)
            {
                // -1 is a new row and a track id is an existing one. Anything else is neither, and the single
                // form would run an UPDATE that matches nothing and call it a success.
                const auto id = track.info.trackId;
                if (id <= 0 && id != -1)
                {
                    return DbResult::failure(DbResultStatus::ErrorGeneric, std::format("{} is not a track id and not -1 ({})", id, track.info.filename));
                }

                // Returning leaves the transaction to its destructor, which rolls back everything written so far.
                TrackId unused{-1};
                const auto written =
                    id > 0 ? updateScannedTrackDataInsideTransaction(track.info, track.fields) : writeTrackInsideTransaction(track.info, unused);
                if (!written.isOk())
                {
                    return written;
                }
            }

            if (!transaction.commit())
            {
                // The transaction is still open and still owns the connection; its destructor rolls back.
                const auto failureMessage = setLastError("Failed to commit transaction: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::updateScannedTrackData(const TrackInfo &trackInfo, ScannedFields fields)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for updateScannedTrackData.");
            }
            setLastError({});

            // One transaction, because the row is read back through getChangesCount below and the tag
            // insert depends on the update having landed.
            SqliteTransaction transaction{m_db};
            if (!transaction)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin transaction: " + transaction.beginError());
            }

            // A failure returns with the transaction still open; its destructor rolls back.
            if (const auto written = updateScannedTrackDataInsideTransaction(trackInfo, fields); !written.isOk())
            {
                return written;
            }

            if (!transaction.commit())
            {
                const auto failureMessage = setLastError("Failed to commit transaction: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::updateScannedTrackDataInsideTransaction(const TrackInfo &trackInfo, ScannedFields fields)
        {
            if (trackInfo.trackId <= 0)
            {
                return DbResult::failure(DbResultStatus::ErrorGeneric, "updateScannedTrackData needs an existing track id.");
            }

            if (trackInfo.filename.empty() || trackInfo.folderId <= 0)
            {
                // Both are half of the unique index, so writing a default over either would move the row
                // to a name no file has.
                return DbResult::failure(DbResultStatus::ErrorGeneric, "updateScannedTrackData needs a folder and a filename.");
            }

            // The columns a scan owns, and no others.
            //
            // Absent by intent, not by oversight: date_added (the library's history, not the file's),
            // bpm, intro_end, outro_start, key_string, beat_locations_json (analysis, which costs minutes
            // per track and no scanner produces), album_id, status, internal_content_hash, and
            // album_artist_name, disc_number and codec_name, which no scanner currently fills in - so
            // writing them would mean writing an empty string over whatever is there.
            //
            // Built from the mask rather than picked from a set of ready-made statements, because the
            // two halves of the metadata fail independently: tags without audio properties is a real
            // outcome, and so is the reverse. The assignments and the binds below are two halves of one
            // list and have to stay in step.
            const bool withTags{includes(fields, ScannedFields::Tags)};
            const bool withAudioProperties{includes(fields, ScannedFields::AudioProperties)};

            // Always written. The scanner reads these from the directory entry, not from the file, so
            // they are known whenever there is a file at all - including one nothing could open.
            std::string assignments{"folder_id=?, filename=?, last_modified_fs=?, filesize_bytes=?, last_scanned=?, is_missing=?"};
            if (withTags)
            {
                assignments += ", title=?, artist_name=?, album_title=?, track_number=?, year=?";
            }
            if (withAudioProperties)
            {
                assignments += ", duration=?, samplerate=?, channels=?, bitrate=?";
            }

            SqliteStatement stmt{m_db, std::format("UPDATE Tracks SET {} WHERE track_id = ?;", assignments)};
            bool ok = stmt.isValid();
            ok = ok && stmt.addParam(trackInfo.folderId);
            ok = ok && stmt.addParam(trackInfo.filename);
            ok = ok && stmt.addParam(timestampToInt64(trackInfo.last_modified_fs));
            ok = ok && stmt.addParam(static_cast<int64_t>(trackInfo.filesize_bytes));
            ok = ok && stmt.addParam(timestampToInt64(trackInfo.last_scanned));
            ok = ok && stmt.addParam(trackInfo.is_missing ? 1 : 0);
            if (withTags)
            {
                ok = ok && stmt.addParam(trackInfo.title);
                ok = ok && stmt.addParam(trackInfo.artist_name);
                ok = ok && stmt.addParam(trackInfo.album_title);
                ok = ok && stmt.addParam(trackInfo.track_number);
                ok = ok && stmt.addParam(trackInfo.year);
            }
            if (withAudioProperties)
            {
                ok = ok && stmt.addParam(durationToInt64(trackInfo.duration));
                ok = ok && stmt.addParam(trackInfo.samplerate);
                ok = ok && stmt.addParam(trackInfo.channels);
                ok = ok && stmt.addParam(trackInfo.bitrate);
            }
            ok = ok && stmt.addParam(trackInfo.trackId);
            if (!ok || !stmt.execute())
            {
                const auto failureMessage = setLastError("updateScannedTrackData failed: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            if (m_db.getChangesCount() != 1)
            {
                const auto failureMessage = setLastError(std::format("no track {} to update", trackInfo.trackId));
                return DbResult::failure(DbResultStatus::ErrorNotFound, failureMessage);
            }

            // Added, not replaced. See the interface for why: a rescan may learn a genre, and may not
            // unlearn one the user assigned. INSERT OR IGNORE against the (track_id, tag_id) primary key
            // is the union, without reading the existing set first.
            //
            // Skipped when the tags were not read: the genre list is then empty because the read failed,
            // not because the file has no genres.
            const std::vector<TagId> genresToAdd{withTags ? trackInfo.tag_ids : std::vector<TagId>{}};
            for (const auto tagId : genresToAdd)
            {
                SqliteStatement tagStmt{m_db, "INSERT OR IGNORE INTO TrackTags (track_id, tag_id) VALUES (?,?);"};
                if (!tagStmt.isValid() || !tagStmt.addParam(trackInfo.trackId) || !tagStmt.addParam(tagId) || !tagStmt.execute())
                {
                    const auto failureMessage = setLastError("updateScannedTrackData could not add a genre: " + m_db.getLastError());
                    return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                }
            }

            return DbResult::success();
        }

        std::optional<TrackInfo> SqliteTrackDatabase::getTrackById(TrackId trackId) const
        {
            if (!isOpen())
            {
                return std::nullopt;
            }
            setLastError({});

            SqliteStatement stmt{m_db, std::format("SELECT {} FROM Tracks WHERE track_id = ?;", trackColumnsForDecoding)};
            if (!stmt.isValid())
            {
                setLastError(m_db.getLastError());
                return std::nullopt;
            }
            stmt.addParam(trackId);
            if (stmt.getNextResult())
            {
                auto result{trackInfoFromStatement(stmt)};
                result.tag_ids = getTrackTags(result.trackId);
                return result;
            }
            if (stmt.hasError()) // the statement's own status; the connection's last error may be stale (#117)
            { // Crude check
                setLastError(m_db.getLastError());
            }
            return std::nullopt;
        }

        // --- Generic single field update helper ---
        template <typename T>
        DbResult SqliteTrackDatabase::updateSingleTrackField(
            TrackId trackId, const std::string &columnName, T value, std::function<bool(SqliteStatement &, T)> binder)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for update.");
            }
            setLastError({});
            std::string sql = "UPDATE Tracks SET " + columnName + " = ? WHERE track_id = ?;";
            SqliteStatement stmt{m_db, sql};

            if (!stmt.isValid())
            {
                const auto failureMessage = setLastError("Prepare failed for " + columnName + " update: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
            if (!binder(stmt, value))
            { // Call custom binder
                const auto failureMessage = setLastError("Bind failed for " + columnName + " update: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
            stmt.addParam(trackId);

            if (stmt.execute())
            {
                // Check sqlite3_changes(m_db.getInternalHandle()) if you need
                // to confirm rows affected
                spdlog::debug("Updated {} for track_id: {}", columnName, trackId);
                return DbResult::success();
            }
            const auto failureMessage = setLastError("Execute failed for " + columnName + " update: " + m_db.getLastError());
            return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
        }

        DbResult SqliteTrackDatabase::updateTrackBpm(TrackId trackId, const AudioMetadata &am)
        {
            // This implementation now just calls the batch update for a single item.
            std::vector<std::pair<TrackId, AudioMetadata>> results;
            results.emplace_back(trackId, am);
            return updateTrackBpm(results);
        }

        DbResult SqliteTrackDatabase::updateTrackBpm(const std::vector<std::pair<TrackId, AudioMetadata>> &results)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for update.");
            }
            if (results.empty())
            {
                return DbResult::success();
            }
            setLastError({});

            if (SqliteTransaction transaction{m_db})
            {
                // intro_end/outro_start are cleared only on a row without energy JSON: those are values
                // the BPM analyzer stored before energy analysis existed, and they should not persist.
                // Energy analysis writes the two columns together with its JSON
                // (updateTrackEnergyData), and EnergyAnalyzer::hasValidCachedData needs all three, so
                // clearing them there threw away a valid analysis and forced a full decode at the next
                // smart automix (#93).
                // status 'ok': the file was just decoded, so a bad_format mark it carried is out of date
                // - playback sets the same when a track plays.
                SqliteStatement stmt{m_db,
                    "UPDATE Tracks SET bpm=?,"
                    " intro_end=CASE WHEN COALESCE(beat_locations_json, '') = '' THEN NULL ELSE intro_end END,"
                    " outro_start=CASE WHEN COALESCE(beat_locations_json, '') = '' THEN NULL ELSE outro_start END,"
                    " status='ok' WHERE track_id = ?;"};
                if (!stmt.isValid())
                {
                    const auto failureMessage = setLastError("Prepare failed for updateTrackBpm(): " + m_db.getLastError());
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                }

                for (const auto &[trackId, am] : results)
                {
                    stmt.reset();
                    stmt.addParam(static_cast<int64_t>(am.bpm * BPM_NORMALIZATION)); // Store as integer (centiBPM)
                    stmt.addParam(trackId);

                    if (!stmt.execute())
                    {
                        const auto failureMessage =
                            setLastError("Execute failed for updateTrackBpm() on track " + std::to_string(trackId) + ": " + m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }
                }

                if (!transaction.commit())
                {
                    const auto failureMessage = setLastError("Failed to commit transaction for batch BPM update: " + m_db.getLastError());
                    return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                }

                spdlog::debug("Batch updated BPM for {} tracks.", results.size());
                return DbResult::success();
            }
            else
            {
                const auto failureMessage = setLastError("Failed to begin transaction for batch BPM update: " + transaction.beginError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
        }

        DbResult SqliteTrackDatabase::updateTrackEnergyData(TrackId trackId, Duration_t introEnd,
                                                            Duration_t outroStart, const std::string& json)
        {
            std::vector<std::tuple<TrackId, Duration_t, Duration_t, std::string>> results;
            results.emplace_back(trackId, introEnd, outroStart, json);
            return updateTrackEnergyData(results);
        }

        DbResult SqliteTrackDatabase::updateTrackEnergyData(
            const std::vector<std::tuple<TrackId, Duration_t, Duration_t, std::string>>& results)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for update.");
            }
            if (results.empty())
            {
                return DbResult::success();
            }
            setLastError({});

            if (SqliteTransaction transaction{m_db})
            {
                SqliteStatement stmt{m_db,
                    "UPDATE Tracks SET intro_end=?, outro_start=?, beat_locations_json=? WHERE track_id=?;"};
                if (!stmt.isValid())
                {
                    const auto failureMessage = setLastError("Prepare failed for updateTrackEnergyData(): " + m_db.getLastError());
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                }

                for (const auto& [trackId, introEnd, outroStart, json] : results)
                {
                    stmt.reset();
                    stmt.addParam(durationToInt64(introEnd));
                    stmt.addParam(durationToInt64(outroStart));
                    stmt.addParam(json);
                    stmt.addParam(trackId);

                    if (!stmt.execute())
                    {
                        const auto failureMessage =
                            setLastError("Execute failed for updateTrackEnergyData() on track " + std::to_string(trackId) + ": " + m_db.getLastError());
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                    }
                }

                if (!transaction.commit())
                {
                    const auto failureMessage = setLastError("Failed to commit transaction for energy data update: " + m_db.getLastError());
                    return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
                }

                spdlog::debug("Updated energy data for {} tracks.", results.size());
                return DbResult::success();
            }
            else
            {
                const auto failureMessage = setLastError("Failed to begin transaction for energy data update: " + transaction.beginError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }
        }

        DbResult SqliteTrackDatabase::updateTrackRating(TrackId trackId, int rating)
        {
            return updateSingleTrackField<int>(trackId,
                "rating",
                rating,
                [](SqliteStatement &s, int val)
                {
                    return s.addParam(val);
                });
        }

        DbResult SqliteTrackDatabase::updateTrackLikedStatus(TrackId trackId, int likedStatus)
        {
            return updateSingleTrackField<int>(trackId,
                "liked_status",
                likedStatus,
                [](SqliteStatement &s, int val)
                {
                    return s.addParam(val);
                });
        }

        DbResult SqliteTrackDatabase::updateTrackUserNotes(TrackId trackId, const std::string &notes)
        {
            return updateSingleTrackField<const std::string &>(trackId,
                "user_notes",
                notes,
                [](SqliteStatement &s, const std::string &val)
                {
                    return s.addParam(val);
                });
        }

        DbResult SqliteTrackDatabase::updateTrackStatus(TrackId trackId, TrackStatus status)
        {
            std::string statusStr;
            switch (status)
            {
            case TrackStatus::Unknown:
                statusStr = "unknown";
                break;
            case TrackStatus::Ok:
                statusStr = "ok";
                break;
            case TrackStatus::BadFormat:
                statusStr = "bad_format";
                break;
            }

            return updateSingleTrackField<const std::string &>(trackId,
                "status",
                statusStr,
                [](SqliteStatement &s, const std::string &val)
                {
                    return s.addParam(val);
                });
        }

        DbResult SqliteTrackDatabase::incrementTrackPlayCount(TrackId trackId)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open");
            }
            setLastError({});
            std::string sql = "UPDATE Tracks SET play_count = play_count + 1, "
                              "last_played = ? WHERE track_id = ?;";
            SqliteStatement stmt{m_db, sql};
            if (!stmt.isValid())
            {
                const auto failureMessage = setLastError("Prepare failed for incrementPlayCount: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            stmt.addParam(timestampToInt64(std::chrono::system_clock::now()));
            stmt.addParam(trackId);

            if (stmt.execute())
            {
                return DbResult::success();
            }
            const auto failureMessage = setLastError("Execute failed for incrementPlayCount: " + m_db.getLastError());
            return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
        }

        DbResult SqliteTrackDatabase::updateTrackFilesystemInfo(TrackId trackId, Timestamp_t lastModified, std::uintmax_t filesize)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open");
            }
            setLastError({});
            std::string sql = "UPDATE Tracks SET last_modified_fs = ?, "
                              "filesize_bytes = ? WHERE track_id = ?;";
            SqliteStatement stmt{m_db, sql};
            if (!stmt.isValid())
            {
                const auto failureMessage = setLastError("Prepare failed for updateFSInfo: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            stmt.addParam(timestampToInt64(lastModified));
            stmt.addParam(static_cast<int64_t>(filesize));
            stmt.addParam(trackId);

            if (stmt.execute())
            {
                return DbResult::success();
            }
            const auto failureMessage = setLastError("Execute failed for updateFSInfo: " + m_db.getLastError());
            return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
        }

        DbResult SqliteTrackDatabase::setTrackPathMissing(TrackId trackId, bool isMissing)
        {
            return updateSingleTrackField<int>(trackId,
                "is_missing",
                isMissing ? 1 : 0,
                [](SqliteStatement &s, int val)
                {
                    return s.addParam(val);
                });
        }

        DbResult SqliteTrackDatabase::setTrackPathsMissing(std::span<const std::pair<TrackId, bool>> changes)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for update.");
            }
            setLastError({});
            if (changes.empty())
            {
                return DbResult::success();
            }

            // Returning from anywhere below leaves the transaction to its destructor, which rolls back.
            SqliteTransaction transaction{m_db};
            if (!transaction)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin transaction: " + transaction.beginError());
            }
            SqliteStatement stmt{m_db, "UPDATE Tracks SET is_missing = ? WHERE track_id = ?;"};
            if (!stmt.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, setLastError("Prepare failed for is_missing update: " + m_db.getLastError()));
            }
            for (const auto &[trackId, isMissing] : changes)
            {
                stmt.reset();
                stmt.addParam(isMissing ? 1 : 0);
                stmt.addParam(trackId);
                if (!stmt.execute())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB,
                        setLastError("Execute failed for is_missing update on track " + std::to_string(trackId) + ": " + m_db.getLastError()));
                }
            }
            if (!transaction.commit())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, setLastError("Failed to commit the is_missing updates: " + m_db.getLastError()));
            }
            return DbResult::success();
        }

        DbResult SqliteTrackDatabase::removeTracks(const std::vector<TrackId> &trackIds)
        {
            if (trackIds.empty())
            {
                return DbResult::success();
            }

            // One transaction: this reads which mixes are affected, then writes based on that answer,
            // and nothing may get in between the two.
            if (SqliteTransaction transaction{m_db})
            {
                // Which mixes are about to change, captured before the rows go. MixTracks.track_id
                // cascades, so once the tracks are deleted there is nothing left to say which mixes
                // were affected - and their stored length would go on describing tracks they no longer
                // contain. Deleting a track is a mix mutation, even though nothing here mentions mixes.
                std::vector<MixId> affectedMixes;
                if (!findMixesContainingTracks(m_db, trackIds, affectedMixes).isOk())
                {
                    transaction.rollback();
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to find the mixes affected by the deletion.");
                }

                SqliteStatement stmt{m_db, "DELETE FROM Tracks WHERE track_id = ?"};

                for (const auto &trackId : trackIds)
                {
                    stmt.addParam(trackId);
                    if (!stmt.execute())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, std::format("Failed to delete track with ID: {}", trackId));
                    }
                    stmt.reset();
                }

                for (const auto mixId : affectedMixes)
                {
                    if (!refreshMixSummary(m_db, transaction, mixId).isOk())
                    {
                        transaction.rollback();
                        return DbResult::failure(DbResultStatus::ErrorDB, std::format("Failed to refresh the summary of mix {} after deletion.", mixId));
                    }
                }

                if (!transaction.commit())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "Failed to commit transaction.");
                }
                return DbResult::success();
            }
            else
            {
                return DbResult::failure(DbResultStatus::ErrorDB, "Failed to begin the transaction to delete tracks.");
            }
        }

        DbResult SqliteTrackDatabase::deleteTracksFromLibrary(const std::vector<TrackId> &trackIds)
        {
            // The same deletion as removeTracks. This one deleted the tracks' WorkingSetTracks and MixTracks rows by
            // hand first, which the ON DELETE CASCADE on both tables already does: foreign keys are switched on for
            // every connection in connect(), which fails if they cannot be (#125).
            return removeTracks(trackIds);
        }

        // GetTracks and GetTotalTrackCount need more complex SQL building based
        // on TrackQueryArgs
        std::vector<TrackInfo> SqliteTrackDatabase::getTracks(const TrackQueryArgs &args) const
        {
            // The statusless form, kept because most callers are filling a view and an empty list is
            // the right thing to show whether the query failed or matched nothing. Callers that have to
            // tell those apart use the overload below rather than a second copy of this query.
            std::vector<TrackInfo> results;
            std::ignore = getTracks(args, results);
            return results;
        }

        DbResult SqliteTrackDatabase::getTracks(const TrackQueryArgs &args, std::vector<TrackInfo> &results) const
        {
            results.clear();
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for getTracks.");
            }
            setLastError({});
            SqliteStatement stmt{m_db};
            SqliteStatementConstruction stmtConstruction{stmt};
            if (!stmtConstruction.createSelectStatement(args))
            {
                const auto failureMessage = setLastError("Failed to create select statement: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            if (!stmt.isValid())
            {
                const auto failureMessage = setLastError(m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            if (args.usePaging)
            {
                results.reserve(QUERY_PAGE_SIZE);
            }
            while (stmt.getNextResult())
            {
                results.emplace_back(trackInfoFromStatement(stmt));
            }

            // The loop above ends the same way on "no more rows" and on "the step failed", so a read
            // that stopped partway is a non-empty prefix and looks exactly like a shorter answer. That
            // is the whole reason this overload exists: a caller deciding whether it may write back
            // what it read cannot afford to mistake the two.
            if (stmt.hasError())
            {
                const auto failureMessage = setLastError(m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, std::format("the track query stopped after {} row(s): {}", results.size(), failureMessage));
            }

            // The tags are part of the answer, so a tag read that failed makes this answer wrong too -
            // the tracks would come back carrying some of their tags, which reads as tracks with fewer
            // tags rather than as a failure. The rows already read stay in `results` either way.
            return readAllTagTracks(results);
        }

        int64_t nextUniqueId()
        {
            static std::atomic<int64_t> counter{0};
            return counter.fetch_add(1, std::memory_order_relaxed);
        }

        std::string generateTempTableName(const std::string &base = "temp_table_")
        {
            return base + "_" + std::to_string(nextUniqueId());
        }

        DbResult SqliteTrackDatabase::readAllTagTracks(std::vector<TrackInfo> &tracks) const
        {
            // A page of tracks at a time, so that the statement, which lists the track ids, and the
            // lookup map are as large for an unpaged read of the whole library as they are for one page
            // of a view. One statement for everything listed 1.5 million ids on the largest library this
            // runs on (#128).
            for (size_t begin = 0; begin < tracks.size(); begin += QUERY_PAGE_SIZE)
            {
                const auto batch = std::span{tracks}.subspan(begin, std::min<size_t>(QUERY_PAGE_SIZE, tracks.size() - begin));
                StringWriter sqlStatement;
                sqlStatement.append("SELECT track_id, tag_id FROM TrackTags WHERE track_id IN (");
                std::unordered_map<TrackId, TrackInfo *> trackMap;
                for (auto &track : batch)
                {
                    if (track.trackId != -1) // Only include valid track IDs
                    {
                        sqlStatement.append(trackMap.empty() ? "" : ", ");
                        sqlStatement.append(std::to_string(track.trackId));
                        trackMap[track.trackId] = &track;
                    }
                }
                sqlStatement.append(");");
                if (trackMap.empty())
                {
                    continue;
                }

                SqliteStatement stmt{m_db, sqlStatement.asString()};
                if (!stmt.isValid())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "could not prepare the tag read: " + m_db.getLastError());
                }

                while (stmt.getNextResult())
                {
                    if (!stmt.isNull(0))
                    {
                        TrackId trackId = stmt.getInt64(0);
                        const auto it = trackMap.find(trackId);
                        if (it != trackMap.end())
                        {
                            TagId tagId = stmt.getInt64(1);
                            it->second->tag_ids.emplace_back(tagId); // Add tag_id to the corresponding TrackInfo
                        }
                    }
                }

                // Same reason the caller checks its own read: this loop ends the same way on "no more
                // rows" and on "the step failed", and a read that stopped partway leaves tracks holding
                // some of their tags. Silently fewer tags is a wrong answer that looks like a right one.
                if (stmt.hasError())
                {
                    return DbResult::failure(DbResultStatus::ErrorDB, "the tag read stopped early: " + m_db.getLastError());
                }
            }

            return DbResult::success();
        }

        std::vector<TrackId> SqliteTrackDatabase::getTrackIds(const TrackQueryArgs &args) const
        {
            if (!isOpen())
                return {};
            setLastError({});

            std::vector<TrackId> results;
            SqliteStatement stmt{m_db};
            SqliteStatementConstruction stmtConstruction{stmt};

            // Create a modified query args to only select the track_id
            TrackQueryArgs id_args = args;
            id_args.columns = {"track_id"};
            id_args.usePaging = false; // Ensure we get all IDs

            if (!stmtConstruction.createSelectStatement(id_args))
            {
                setLastError("Failed to create select statement for getTrackIds: " + m_db.getLastError());
                return results; // Return empty vector on failure
            }

            if (stmt.isValid())
            {
                while (stmt.getNextResult())
                {
                    results.push_back(stmt.getInt64(0));
                }
            }
            else
            {
                setLastError(m_db.getLastError());
            }
            if (stmt.hasError()) // the statement's own status; the connection's last error may be stale (#117)
            {
                setLastError(m_db.getLastError());
            }
            return results;
        }

        DbResult SqliteTrackDatabase::getTracksForScan(const std::vector<FolderId> &folderIds, std::vector<ScanIndexEntry> &entries) const
        {
            entries.clear();
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for getTracksForScan.");
            }
            setLastError({});
            if (folderIds.empty())
            {
                // The statement builder reads an empty folder list as "no folder condition", which is every track.
                return DbResult::success();
            }

            // Through the builder every other track query uses, so the scope is the same one; only the columns
            // differ. Not recursive: the folders are the ones to read.
            //
            // Without the offline filter of the views (#184). Which folders are offline is found out at startup and
            // when the user asks for it. A root plugged back in since then is still listed as offline, the scan
            // walks it all the same, and with its tracks filtered out here every file in it looked new: read in
            // full, inserted, and refused by the unique index. It also made a scan depend on a display setting.
            // A root that really is not there is not walked, and the scan leaves its tracks alone (#42).
            TrackQueryArgs args{};
            args.folderIds = folderIds;
            args.recursive = false;
            args.usePaging = false;
            args.includeOffline = true;
            args.columns = {"track_id", "folder_id", "filename", "filesize_bytes", "is_missing"};

            SqliteStatement stmt{m_db};
            SqliteStatementConstruction stmtConstruction{stmt};
            if (!stmtConstruction.createSelectStatement(args) || !stmt.isValid())
            {
                return DbResult::failure(DbResultStatus::ErrorDB, setLastError("Failed to create the scan scope statement: " + m_db.getLastError()));
            }

            std::vector<ScanIndexEntry> read;
            while (stmt.getNextResult())
            {
                ScanIndexEntry entry{};
                entry.trackId = stmt.getInt64(0);
                entry.folderId = stmt.getInt64(1);
                entry.filename = stmt.getText(2);
                entry.filesize_bytes = static_cast<std::uintmax_t>(stmt.getInt64(3));
                entry.is_missing = stmt.getInt64(4) != 0;
                read.push_back(std::move(entry));
            }
            if (stmt.hasError()) // the statement's own status; the connection's last error may be stale (#117)
            {
                return DbResult::failure(DbResultStatus::ErrorDB, setLastError("Reading the scan scope failed part way through: " + m_db.getLastError()));
            }

            entries = std::move(read);
            return DbResult::success();
        }

        // In SqliteTrackDatabase.cpp

        int SqliteTrackDatabase::getTotalTrackCount(const TrackQueryArgs &args) const
        {
            if (!isOpen())
            {
                return -1; // Indicate error
            }
            setLastError({});

            // The old optimization for virtualFolderId is now completely obsolete and has been removed.
            // Our new SqliteStatementConstruction handles all filtering logic correctly,
            // including the new folderIds and recursive filtering.

            // We now have one single, robust path for all count queries.
            SqliteStatement stmt{m_db};
            SqliteStatementConstruction stmtConstruction{stmt};

            if (!stmtConstruction.createCountStatement(args))
            {
                // If the statement construction itself fails (e.g., bad SQL string),
                // we should capture that error. The constructor should have logged it.
                // We can get a more specific error from our local object if needed.
                setLastError("Failed to create count statement.");
                return -1;
            }

            // After construction, the statement should be valid and all parameters bound.
            if (stmt.isValid())
            {
                if (stmt.getNextResult())
                {
                    // Successfully executed the query and got a row. Return the count.
                    return stmt.getInt32(0);
                }
            }

            // If we reach here, either the statement was invalid after construction,
            // or getNextResult() failed. In either case, it's an error.
            setLastError(m_db.getLastError());
            return -1; // Indicate error
        }

        bool SqliteTrackDatabase::getAggregateStats(const TrackQueryArgs &args, AggregateStats &outStats) const
        {
            outStats.reset();

            if (!isOpen())
            {
                return false;
            }

            try
            {
                SqliteStatement stmt{m_db};
                SqliteStatementConstruction stmtConstruction{stmt};

                if (!stmtConstruction.createAggregateStatement(args))
                {
                    spdlog::error("Failed to create aggregate statement");
                    return false;
                }

                if (stmt.isValid() && stmt.getNextResult())
                {
                    outStats.totalTracks = stmt.getInt64(0);
                    outStats.totalBytes = static_cast<uint64_t>(stmt.getInt64(1));
                    outStats.totalDurationMs = stmt.getInt64(2);
                    return true;
                }
            }
            catch (const std::exception &e)
            {
                spdlog::error("Failed to get aggregate stats: {}", e.what());
            }

            return false;
        }

        // --- Tag Management Implementations ---
        bool SqliteTrackDatabase::updateTrackTagsFromInsideTransaction(TrackId trackId, const std::vector<TagId> &tagIds)
        {
            SqliteStatement stmt_delete{m_db, "DELETE FROM TrackTags WHERE track_id = ?;"};
            if (!stmt_delete.isValid())
            {
                setLastError(m_db.getLastError());
                return false;
            }

            stmt_delete.addParam(trackId);
            if (!stmt_delete.execute())
            {
                return false;
            }

            for (const auto tagId : tagIds)
            {
                // Insert new tag associations
                SqliteStatement stmt_insert{m_db, "INSERT INTO TrackTags (track_id, tag_id) VALUES (?, ?);"};
                if (!stmt_insert.isValid())
                {
                    return false;
                }
                stmt_insert.addParam(trackId);
                stmt_insert.addParam(tagId);
                if (!stmt_insert.execute())
                {
                    return false;
                }
            }
            return true;
        }

        std::vector<TagId> SqliteTrackDatabase::getTrackTags(TrackId trackId) const
        {
            if (!isOpen())
                return {};
            setLastError({});
            std::vector<TagId> tags;
            SqliteStatement stmt{m_db, "SELECT tag_id FROM TrackTags WHERE track_id = ?;"};
            if (!stmt.isValid())
            {
                setLastError(m_db.getLastError());
                return {};
            }

            stmt.addParam(trackId);
            while (stmt.getNextResult())
            {
                if (!stmt.isNull(0))
                {
                    tags.emplace_back(stmt.getInt64(0));
                }
            }
            if (stmt.hasError()) // the statement's own status; the connection's last error may be stale (#117)
            {
                setLastError(m_db.getLastError());
            }
            return tags;
        }

        bool SqliteTrackDatabase::getTotalTrackCountForFolders(const std::unordered_set<FolderId>& folderIds, int64_t& outCount) const
        {
            StringWriter sql;
            sql.append("SELECT COUNT(*) FROM Tracks WHERE folder_id IN (");
            for (size_t idx = 0; idx < folderIds.size(); ++idx)
            {
                if(idx > 0)
                {
                    sql.append(',');
                }
                sql.append('?');
            }
            sql.append(");");
            const auto sqlString = sql.asString();
            SqliteStatement stmt{m_db, sql.asString()};
            for (const auto &folderId : folderIds)
            {
                stmt.addParam(folderId);
            }
            if (!stmt.getNextResult())
            {
                spdlog::error("Failed to execute {}: {}", sqlString, m_db.getLastError());
                return false;
            }
            outCount = stmt.getInt64(0);
            return true;
        }

        std::optional<std::unordered_set<FolderId>> SqliteTrackDatabase::getFoldersContainingMatchingTracks(const std::vector<std::string> &searchTerms) const
        {
            std::unordered_set<FolderId> result;

            // If no search terms, return empty set (all folders should be visible)
            if (searchTerms.empty())
            {
                return result;
            }

            // The search string is read as the track list reads it (LibraryNode::setSearchTerms): field filters such as
            // artist:Autechre become conditions, the rest goes to FTS5. Passed whole to FTS5, a field filter was a
            // query on a column the search table does not have, and the search failed (#234). Offline tracks count,
            // as they did when this was an FTS-only query.
            const auto parsed = utils::parseFilterString(searchTerms[0]);
            TrackQueryArgs args;
            args.columns = {"folder_id"};
            args.usePaging = false;
            args.includeOffline = true;
            args.filterCriteria = parsed.criteria;
            if (!parsed.remainingText.empty())
            {
                args.searchTerms = {parsed.remainingText};
            }
            if (args.searchTerms.empty() && args.filterCriteria.empty())
            {
                // Only spaces: no search, so no set. An empty set would be a search without a match, and every
                // folder would be dimmed (#234).
                return std::nullopt;
            }

            SqliteStatement stmt{m_db};
            SqliteStatementConstruction construction{stmt};
            if (!construction.createSelectStatement(args))
            {
                spdlog::error("getFoldersContainingMatchingTracks could not build its query: {}", m_db.getLastError());
                return std::nullopt;
            }

            // Collect all folder IDs directly containing matching tracks
            std::unordered_set<FolderId> directFolders;
            while (stmt.getNextResult())
            {
                const auto folderId = stmt.getInt64(0);
                directFolders.insert(folderId);
            }

            // This statement's own status, not the connection's last error: a successful query leaves that
            // string as some earlier, unrelated failure set it, and reading it here threw valid matches away
            // and hid every matching folder (#117).
            if (!stmt.isValid() || stmt.hasError())
            {
                spdlog::error("getFoldersContainingMatchingTracks query failed: {}", m_db.getLastError());
                return std::nullopt;
            }

            // Include all ancestors of matching folders
            for (const auto folderId : directFolders)
            {
                result.insert(folderId);

                // Get all parent folders recursively
                const auto parents = m_folderDatabase.getParentSet(folderId);
                for (const auto parentId : parents)
                {
                    result.insert(parentId);
                }
            }

            return result;
        }

        std::filesystem::path TrackInfo::reconstructFullPath(const ITrackDatabase &db) const
        {
            if (folderId == -1 || filename.empty())
            {
                return {}; // Not enough info to reconstruct
            }

            // Delegate the heavy lifting to the database's path reconstruction method
            const auto parentPath = db.reconstructFullPath(folderId);
            if (parentPath.empty())
            {
                return {}; // The parent folder couldn't be found
            }

            return parentPath / filename;
        }

        DbResult SqliteTrackDatabase::saveWaveform(TrackId trackId, const std::vector<unsigned char>& blob)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for saveWaveform.");
            }
            setLastError({});

            SqliteStatement stmt{m_db, "INSERT OR REPLACE INTO WaveformCache (track_id, waveform_blob) VALUES (?, ?);"};
            if (!stmt.isValid())
            {
                const auto failureMessage = setLastError("Prepare failed for saveWaveform: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            stmt.addParam(trackId);
            stmt.addParam(blob);

            if (stmt.execute())
            {
                return DbResult::success();
            }

            const auto failureMessage = setLastError("Execute failed for saveWaveform: " + m_db.getLastError());
            return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
        }

        DbResult SqliteTrackDatabase::loadWaveform(TrackId trackId, std::vector<unsigned char>& blob)
        {
            if (!isOpen())
            {
                return DbResult::failure(DbResultStatus::ErrorConnection, "DB not open for loadWaveform.");
            }
            setLastError({});

            SqliteStatement stmt{m_db, "SELECT waveform_blob FROM WaveformCache WHERE track_id = ?;"};
            if (!stmt.isValid())
            {
                const auto failureMessage = setLastError("Prepare failed for loadWaveform: " + m_db.getLastError());
                return DbResult::failure(DbResultStatus::ErrorDB, failureMessage);
            }

            stmt.addParam(trackId);

            if (stmt.getNextResult())
            {
                blob = stmt.getBlob(0);

                // Reported as a miss, not handed back. A stored thumbnail with no samples in it is
                // a record of a failure, not a waveform, and every caller reads this through here -
                // the mix editor's per-track component, its preloader, and anything later. Failing
                // once, here, is what turns those rows back into something that regenerates.
                if (isEmptyWaveformBlob(blob))
                {
                    spdlog::info("[Waveform] Cached waveform for track {} has no samples; treating it as absent.", trackId);
                    blob.clear();
                    return DbResult::failure(DbResultStatus::ErrorGeneric, "Cached waveform is empty.");
                }

                return DbResult::success();
            }
            
            return DbResult::failure(DbResultStatus::ErrorGeneric, "No waveform found in cache.");
        }
        
        bool SqliteTrackDatabase::enrichWavMetadata(std::atomic<bool> &shouldCancel)
        {
            if (!isOpen())
            {
                spdlog::error("Database not open for WAV metadata enrichment.");
                return false;
            }
            
            // Query all WAV files with missing metadata
            const auto sql = R"SQL(
                SELECT track_id, filename, title, artist_name, album_title, folder_id
                FROM Tracks 
                WHERE (filename LIKE '%.wav' OR filename LIKE '%.WAV')
                AND (title IS NULL OR title = '' 
                     OR artist_name IS NULL OR artist_name = ''
                     OR album_title IS NULL OR album_title = '')
            )SQL";
            
            SqliteStatement stmt{m_db, sql};
            if (!stmt.isValid())
            {
                spdlog::error("Failed to prepare WAV enrichment query: {}", m_db.getLastError());
                return false;
            }
            
            std::vector<std::tuple<TrackId, std::string, std::string, std::string>> updates;
            int processedCount = 0;
            int updatedCount = 0;
            
            while (stmt.getNextResult() && !shouldCancel)
            {
                const auto trackId = stmt.getInt32(0);
                const auto filename = stmt.getText(1);
                auto title = stmt.isNull(2) ? "" : stmt.getText(2);
                auto artist = stmt.isNull(3) ? "" : stmt.getText(3);
                auto album = stmt.isNull(4) ? "" : stmt.getText(4);
                const auto folderId = stmt.getInt32(5);
                
                processedCount++;
                bool needsUpdate = false;
                
                // Get folder info for context
                const auto folderPath = reconstructFullPath(folderId);
                const auto folderName = folderPath.filename().string();
                
                // Extract title from filename if missing
                if (title.empty())
                {
                    auto stem = std::filesystem::path(filename).stem().string();
                    
                    // Clean up common WAV naming patterns
                    // Remove track number prefix like "01-" or "A1-"
                    if (stem.length() > 2 && (stem[2] == '-' || stem[2] == '_'))
                    {
                        stem = stem.substr(3);
                    }
                    
                    // Remove common suffixes
                    const std::vector<std::string> suffixes = {
                        "dither", "_master", "_final", "_mix", "_mastered", 
                        "-master", "-final", "-mix", "-mastered"
                    };
                    for (const auto& suffix : suffixes)
                    {
                        const auto pos = stem.rfind(suffix);
                        if (pos != std::string::npos)
                        {
                            stem = stem.substr(0, pos);
                            // Trim trailing underscore or dash
                            if (!stem.empty() && (stem.back() == '_' || stem.back() == '-'))
                            {
                                stem.pop_back();
                            }
                        }
                    }
                    
                    title = stem;
                    needsUpdate = true;
                }
                
                // Extract album from folder if missing
                if (album.empty() && !folderName.empty())
                {
                    album = folderName;
                    needsUpdate = true;
                }
                
                // Try to extract artist from folder structure
                if (artist.empty() && !folderName.empty())
                {
                    // Common patterns: "Artist - Album", "Artist_-_Album", "Artist - Album - Year"
                    size_t separatorPos = folderName.find(" - ");
                    if (separatorPos == std::string::npos)
                    {
                        separatorPos = folderName.find("_-_");
                    }
                    
                    if (separatorPos != std::string::npos)
                    {
                        artist = folderName.substr(0, separatorPos);
                        
                        // Update album to just the album part if it was the full folder name
                        if (album == folderName && separatorPos + 3 < folderName.length())
                        {
                            auto albumPart = folderName.substr(separatorPos + 3);
                            
                            // Remove year suffix if present (e.g., " - 2020")
                            const auto lastDash = albumPart.rfind(" - ");
                            if (lastDash != std::string::npos && lastDash + 3 < albumPart.length())
                            {
                                // Check if what follows is a year (4 digits)
                                const auto possibleYear = albumPart.substr(lastDash + 3);
                                if (possibleYear.length() == 4 && 
                                    std::all_of(possibleYear.begin(), possibleYear.end(), ::isdigit))
                                {
                                    albumPart = albumPart.substr(0, lastDash);
                                }
                            }
                            
                            album = albumPart;
                        }
                        needsUpdate = true;
                    }
                }
                
                if (needsUpdate)
                {
                    updates.emplace_back(trackId, title, artist, album);
                    updatedCount++;
                    
                    spdlog::debug("WAV enrichment: {} -> Title: '{}', Artist: '{}', Album: '{}'",
                        filename, title, artist, album);
                }
                
                // Log progress every 100 files
                if (processedCount % 100 == 0)
                {
                    spdlog::info("WAV enrichment progress: {} files processed, {} updated",
                        processedCount, updatedCount);
                }
            }
            
            // Apply updates in a transaction
            if (!updates.empty() && !shouldCancel)
            {
                if (SqliteTransaction transaction{m_db})
                {
                    const auto updateSql = R"SQL(
                        UPDATE Tracks 
                        SET title = ?, artist_name = ?, album_title = ?
                        WHERE track_id = ?
                    )SQL";
                    
                    SqliteStatement updateStmt{m_db, updateSql};
                    if (!updateStmt.isValid())
                    {
                        spdlog::error("Failed to prepare update statement: {}", m_db.getLastError());
                        transaction.rollback();
                        return false;
                    }
                    
                    for (const auto& [trackId, title, artist, album] : updates)
                    {
                        if (shouldCancel)
                        {
                            transaction.rollback();
                            return false;
                        }
                        
                        updateStmt.reset();
                        updateStmt.addParam(title);
                        updateStmt.addParam(artist);
                        updateStmt.addParam(album);
                        updateStmt.addParam(trackId);
                        
                        if (!updateStmt.execute())
                        {
                            spdlog::error("Failed to update track {}: {}", trackId, m_db.getLastError());
                            transaction.rollback();
                            return false;
                        }
                    }
                    
                    if (!transaction.commit())
                    {
                        spdlog::error("Failed to commit WAV enrichment transaction: {}", m_db.getLastError());
                        return false;
                    }
                    
                    spdlog::info("WAV metadata enrichment completed: {} files processed, {} updated",
                        processedCount, updatedCount);
                }
            }
            else if (shouldCancel)
            {
                spdlog::info("WAV metadata enrichment cancelled: {} files processed, {} pending updates discarded",
                    processedCount, updatedCount);
                return false;
            }
            else
            {
                spdlog::info("WAV metadata enrichment: {} files checked, none needed updates", processedCount);
            }
            
            return true;
        }

    } // namespace database
} // namespace jucyaudio
