# Changelog

All notable changes to JucyAudio will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [2.2.0] - Unreleased

### Added

#### Windows on ARM
- Native ARM64 build and MSI installer (`just build-arm64`, `just package-arm64`); `just build` and
  `just package` follow the Developer shell's target architecture
- The ARM64 build hosts VST3 plugins built for ARM64 only (x64 and ARM64EC-only plugins do not load);
  the x64 build keeps x64 plugin compatibility under emulation

#### VST3 Plugin Hosting
- Master bus VST3 plugin chain with real-time audio processing
- Plugin scanning with dead-man's pedal crash recovery
- Plugin chain persistence to database (survives restarts)
- Plugin editor windows (custom UI with generic fallback)
- Per-plugin and global bypass with state persistence
- Real-time CPU load monitoring
- Configurable VST3 scan paths in Settings
- Full VST processing in WAV and MP3 exports

#### ProjectM Visualizer
- Hardware-accelerated music visualization using projectM v4
- Bundled "Cream of the Crop" preset collection (~9,800 presets)
- Configurable visualizer placement (Bottom, Left, Right panels)
- Automatic random preset switching on track change
- Configurable preset rotation interval
- Audio-to-visualizer bridge via lock-free FIFO

#### Playback Improvements
- Playlist queue with next/prev track navigation
- Now-playing track highlight in library view
- Shuffle and repeat mode persistence

#### Build System
- Offline build mode for airplane-safe development (`just build-offline`)
- Consolidated build automation in justfile (removed legacy .cmd scripts)
- Windows installer migrated from NSIS to a self-contained **MSI** built with the `msis` tool / WiX (`just package-x64`); ships the app-local MSVC runtime, so no VC++ redistributable is required
- `cmake --install` now stages a clean payload (dependency install rules suppressed via `EXCLUDE_FROM_ALL`)

#### Smart Automix
- Energy-aware, intelligent transition point discovery
- EnergyAnalyzer: full-track energy contour and phrase boundary detection
- TransitionCalculator: optimal attach points with energy matching and phrase snapping
- Lazy analysis at mix creation time with database caching
- Automatic transition recalculation on track removal
- Deterministic fallback when analysis data is unavailable
- User preference toggle for smart transitions

#### Working Sets
- A working set keeps its own track order (schema v33). Clicking a column header sorts the set by that column, as before; new sets start sorted by BPM ascending, and tracks added to a set go after the ones already in it
- **Shuffle Selection** in the track context menu puts the selected tracks in random order among the rows they occupy; no other track moves

### Changed
- The scan dialog has a "Back Up Database First" checkbox, ticked whenever "Remove Missing Files from DB" is; the scan does not start if the backup fails (#69)
- The filter box in the toolbar takes the width the buttons leave, at least 200 px, instead of a fixed 200 px, and has a button that clears it and shows everything again (#71)
- The export dialog can rename the mix, so renaming and exporting no longer need two dialogs. The track title, track number and output filename follow the new name unless you have edited them yourself
- Updated JUCE from 9.0.0 to 9.0.2
- On Windows, path and name comparisons that ignore case and Unicode form answer plain-ASCII text directly instead of asking the operating system, about six times faster for such names, which most paths are; scans and folder sorting call this for every entry. Dates in the track list are formatted without building a stream per cell (#89)
- Windows release builds link with `/OPT:REF /OPT:ICF`, which `/DEBUG` had switched off; the x64 executable shrinks from 27.9 MB to 14.2 MB. SQLite is compiled with `SQLITE_DEFAULT_MEMSTATUS=0` and `SQLITE_USE_ALLOCA`, so its allocations no longer take a global mutex for statistics nothing reads (#99)
- Windows 10 version 1803 or later is required. JucyAudio reads the file names stored in the library as UTF-8, which the Windows C runtime supports from 1803; on an older system it now says so and does not start, instead of reading non-ASCII folder names in the ANSI code page (#192)

### Removed
- The always-on background service and its BPM analysis task. No task had been registered with it since `02e67c1`, so it only woke every five seconds to find nothing to do; BPM analysis runs when started from the menu, as before (#91)

### Fixed
- Fix shuffle and repeat mode persistence by saving to TOML backend
- Fix virtual dispatch bug in VirtualFolderNode causing off-by-one errors
- Fix visualizer FIFO tap point unification in PlaybackController
- Folder track counts are refreshed by the scan itself rather than by the one caller that remembered to, so a scan that was cancelled or failed partway no longer leaves them stale
- Windows now reads zlib-compressed ID3v2 metadata instead of leaving it empty
- A scan no longer deletes or flags tracks under a library root it could not reach, such as one on a drive that is not plugged in; their files were never looked for, so their absence was never evidence
- A scan now refuses when the folder cache it reads its scope from could not be built, instead of reporting success after examining only the part of the library that cache could still describe
- Fix an MP3 export with a large ID3v2 tag writing stack memory into the file instead of the tag, and truncating the tag the user asked for
- Fix exported MP3s carrying an unfinished LAME Info frame at the head and a duplicate at the end, which made duration and seeking unreliable in other players
- Fix reading MP3 VBR files with padding after the ID3v2 header (via JUCE 9.0.2)
- A truncated WAV whose data chunk claims more bytes than the file holds no longer reads as if the missing samples existed (via JUCE 9.0.1)
- The report after BPM analysis lists the tracks it skipped in a scrollable, copyable window with the reason for each (file missing, skipped by the MP3 size/bitrate rule, no decoder, read error), instead of every filename in one alert box under a single wrong reason. Its Remove takes only the tracks that could not be read out of the working set the analysis ran on, rather than out of every working set. (The old dialog also said marked tracks are left out of later analysis and playback; that is true only of background BPM analysis.)
- BPM analysis no longer marks playable MP3s as bad format (#77). An MP3 with padding after its ID3v2 tag that the tag does not declare now goes to the decoder, which reads it, instead of being rejected by the pre-check; the size and bitrate rules still skip a file but no longer mark it; and a successful analysis marks a track ok. Schema v34 resets every existing bad_format mark, so background analysis re-checks each of those tracks once
- The MP3 pre-check no longer reads uninitialized memory on a file cut off inside its ID3v2 header (#79); such a file is left to the decoder
- A working set created from a view filtered without search text, such as `bpm:>120`, holds only the tracks the filter shows, instead of every track in the view (#75). With Show Offline Tracks on, a filter on the whole library no longer produces invalid SQL
- Creating a working set from a folder without its subfolders no longer fails on a column that does not exist (#76). No menu entry uses it today; the folder context menu always includes subfolders
- Creating a working set from a view reports failure, and leaves no empty set behind, when its tracks could not be inserted (#74)
- Background BPM analysis no longer marks a track with no detectable beat (ambient, drones, spoken word, or a tempo outside 60-200 BPM) as bad format (#78). It stores BPM 0 and marks the track ok, as Run BPM Analysis does, and a track stored with BPM 0 counts as analyzed, so neither analyzer's result is picked up again. Only a file that cannot be decoded, or is missing, is marked bad format
- The status line for a mix shows the mix's own track count and length, with cue points and crossfades applied and a repeated track counted twice, instead of the totals of its source files (#70)
- `just package` fails when the MSI compiler fails, instead of reporting success and publishing an MSI left over from an earlier build (#67)
- Seeking in a mix no longer takes a lock on the audio callback, which could stall it while the message thread unloaded a mix or rebuilt its playback state (#66). The seek is applied before the next block is rendered rather than after it
- The export dialog remembers the last export folder (#72). It is now saved when you export or schedule, rather than whenever something unrelated next saved the settings, and opening a view no longer reloads every setting from disk, which threw away the folder and any other setting changed since the last save
- Column choices made in the Column Configurator survive a restart (#80). They were saved at the top level of `jucyaudio.toml` and looked for under `[UI]`, so every session started with all columns at their default widths. The misplaced entries were never read and were overwritten with the defaults at every startup; they are removed the next time the settings are saved
- Switching to another working set, folder or view no longer keeps the scroll position of the one before (#81). Each opens where it was last left during the session, and one not shown yet opens at the top
- A folder lookup that runs while the folder cache is being invalidated no longer reports the folder as missing (#36). The lookup reads under the same lock that confirmed the cache was valid, instead of releasing it and taking it again
- The mix editor's timeline rebuilds itself when the mix's tracks are reloaded or changed by something other than the timeline, instead of showing the old tracks until the next edit is refused (#37)
- Logging at `debug` no longer flushes the log file after every line; errors are flushed at once and everything else within a second. Choosing a log level no longer turns on the configuration loader's own diagnostics, and two places that built debug messages on every paint or settings load now only do so when debug logging is on (#60)
- A track that was deleted from the library goes back into the mixes it belonged to when its file turns up again in a scan (#35), for every mix with a recovery record - each export writes one. It is matched by filename, size and folder against what the record says the mix held, gets its saved cue points, crossfade and volume envelope back, and goes back into the position it had, or after the nearest earlier track the mix still holds if that position has been taken, so later edits to the mix are kept. A mix still missing a recorded track - not in the mix, and its file not in the library - counts as damaged however it has been edited, so an export does not replace its record with one that has forgotten that track; this also covers a mix that lost only its last track (#83). A track you took out of a mix yourself is not put back, including one that was put back earlier; schema v35 adds `MixRecovery.restored_at` to remember when an entry was restored
- A mix that lost a track because the track was deleted from the library can be reordered again (#82). Its positions keep a gap where the track was, and moving a track was refused because the positions ran past the number of tracks
- Remove All Following Tracks in the mix editor can be undone with Ctrl+Z (#85). It always could be, but the timeline lost keyboard focus when it was rebuilt, so the key never reached the editor. It now refreshes the way the editor does, which also updates the ruler's length
- Changing the VST3 plugin chain, starting the audio device, or exporting no longer prepares or releases a plugin while the audio thread is inside its processBlock, and a plugin taken out of the chain is no longer destroyed on the audio thread (#97). The chain stops running the plugins, waits for the audio callback to leave them, and only then reconfigures them; the audio passes through unprocessed for that moment
- Running BPM analysis on a track no longer throws away its energy analysis (#93). Storing a BPM cleared the intro and outro that energy analysis had found, so the next smart automix decoded the whole file again. Only intro and outro values stored without energy data, left by the BPM analyzer of older versions, are still cleared
- With a library root offline, building the list of its folders no longer leaks a database statement per folder, which kept the database connection from closing at exit (and stopped a Debug build at an assertion) (#90). Removing empty folders after a scan no longer logs an error for a `VACUUM` that SQLite always refused inside its transaction; it never ran, and no longer is attempted. The folder cache counts the folders once instead of four times
- Moving a reverb control no longer makes the audio callback wait for the message thread (#97). The audio thread used to take the same lock the settings are written under; it now takes new settings only if the message thread is not writing them, without waiting, and a change that finds them busy is applied on the next block. A change that arrived while the previous one was being applied is no longer lost
- Changing the equalizer no longer allocates or frees memory on the audio thread, and a flat band no longer alters the sound (#97). New filter coefficients are written into storage reserved when playback starts, and the settings reach the audio thread the way the reverb's now do. A band at 0 dB, or switched off, is not run at all; it used to run as an all-pass filter, which shifted the phase, so a flat equalizer was not transparent and cost as much processing as one with every band in use
- The audio callback reads the player's state from an atomic, once per block, instead of a plain variable the message thread writes (#101), and the mix engine's callback no longer reads the loaded mix's plain pointer, which the message thread also writes, to tell whether a mix is loaded (#102). Removing a track or all following tracks in the mix editor while playing no longer pauses the user interface for 50 ms (#96)
- While a track plays, repainting the track list no longer queries the database for every visible row (#94). Each row asked the view for its tracks to see whether it was the one playing; in a folder view a folder row loaded every track under that folder, on every repaint, and was highlighted when its first track was the one playing. The view now reads the row's cached track, and only a track row can be the playing one
- Dragging a track's gain slider in the mix editor saves the new gain once, when the mouse button is released, and only if it differs from where the gesture started (#96). Every step of the drag used to write the track to the database, record an undo step and reload the whole mix into the audio engine. The new gain is heard on release; the text box and the keyboard still apply at once
- In a mix that holds the same track more than once, changing the gain, cue points, attach point or volume envelope of one occurrence no longer overwrites every other occurrence of that track in the database (#103). The change is saved to the occurrence's own position, and refused if that position no longer holds the track
- Dragging one occurrence of a repeated track to a new place in the mix editor moves that occurrence only (#104). Every occurrence of the track used to be given the new position, leaving the mix with two rows at one position. A mix already left that way is protected: editing, moving or removing a position that two rows share is refused instead of changing both, and one removal - from the mix editor, or of a track by its id - no longer deletes both (#105, #106)
- Removing several tracks from a mix at once removes all of them or none: asking for an occurrence the mix no longer holds used to remove the rest and report success (#108)
- Opening, sorting or searching the Albums view no longer runs a database query per album and two per track (#86). Track counts and lengths of the albums shown come from grouped queries - one pass over the tracks for the whole view, indexed lookups for the albums a search leaves; on a library of 137k albums and 1.5M tracks the view issued millions of queries on the user interface thread
- Reordering several tracks of a mix at once no longer writes a table of the whole mix into the log in every build (#97)
- Sorting the track list by BPM reads the BPM index instead of sorting the whole library in a temporary table (#87). The sort asked for case-insensitive comparison on every column, which changes nothing for numbers but kept the database from using the index; text columns sort as before. Length, year, date added and size have no index, so sorting by them still needs the temporary table
- Loading a page of the track list no longer writes the query's SQL, search term and parameter count to the log at info level; they are logged at debug, and the extra copy of the SQL made for the log is only made when debug logging is on (#90)
- The database sorts and keeps temporary tables in memory instead of temporary files (#87). Scrolling far down a large library sorted by a column without an index is several times faster (a page a million rows deep: 38.9 s before, 5.5 s after, on 1.5M tracks), at the cost of up to about 1 GB of memory while such a sort runs
- Run BPM Analysis saves pending results about every five seconds, as intended, instead of only per hundred tracks (#93). The progress display reset the timer, so cancelling a long analysis threw away up to 99 analyzed tracks
- BPM analysis no longer writes the track database's error message from several threads at once, which was undefined behaviour while the analysis workers and the batch writer ran together (#115), and the database connection's own last-error text is read and written under a lock too (#116)
- Filtering the folder tree by a search no longer hides every folder when some earlier, unrelated database error happened in the session (#117). The search checked the connection's last error, which a successful query leaves as it was, instead of its own result. A query limited to some folders whose folder list could not be prepared is now refused, instead of quietly returning tracks from every folder
- In a mix's track list, removing a selected row removes that row (#110). The view passed the rows' track ids, and the removal took the first occurrence of each, so in a mix holding a song twice, selecting the second removed the first, with its cue points, gain and envelope
- Dragging rows to a new place in a mix's track list moves those rows, as one block in their order (#111). The drag passed the rows' track ids, so in a mix holding a song twice the first occurrence moved whichever one was dragged, and several rows moved one at a time to positions that shifted under them
- The visualizer asks OpenGL for errors only during its first 300 frames after starting, instead of on every frame for as long as it runs (#95). The limit meant to stop it only counted frames that had an error
- Clicking or moving through the track list no longer recomputes the whole view's totals for the status line (#94). Only the selection's statistics are computed per selection change; the view's totals are recomputed when its data, filter or view changes
- macOS builds link one zlib. JUCE now calls the system libz that TagLib already used for compressed ID3 frames, instead of compiling a second copy into the executable beside it, and the build fails if that ever comes back

---

## [1.1.0] - 2026-01-03

### Fixed

#### Audio Engine
- Fix buffer overflow risk in MixPlaybackEngine by chunking large audio blocks
- Fix double-buffer use-after-free using shared_ptr garbage collection
- Fix mix duration calculation to use effective duration instead of full file duration
- Handle negative cueStart (pre-silence) in playback and export
- Remove gain clamping from export to match real-time playback behavior
- Fix equalizer parameter updates using lock-free atomic shared_ptr

#### Database
- Fix SQL injection in filter criteria by using parameterized queries
- Fix dangling pointer in SQLite blob binding by using SQLITE_TRANSIENT
- Apply filter criteria to FTS5 insert-into-working-set queries (filters were being ignored)
- Add bounds checking to SqliteStatement getText/getBlob column accessors
- Add safe JSON deserialization with defaults and warnings for MixTrack
- Fix incorrect error message in addParam(double)

#### Memory Safety
- Replace raw pointers with unique_ptr in UndoManager and fix TOCTOU race
- Replace raw new/delete with std::vector for MP3 buffer
- Replace pointer-to-integer cast with atomic counter for unique node IDs
- Remove duplicate TrackId and TagId typedef declarations

#### UI
- Fix logical vs bitwise AND in CreateMixDialogComponent::closeThisDialog
- Add numeric validation for filter criteria in FilterParser

#### Background Tasks
- Replace polling loop in BackgroundService::pause() with condition variable
- Escalate catch(...) logging from debug to error level

### Changed
- Remove deprecated MixPlaybackEngine members, migrate to PlaybackState
- Extract crossfade calculation to shared MixTrackUtils helper
- Remove redundant database cache builder implementations
- Add structured ExportResult to surface export I/O warnings to users

### Documentation
- Update roadmap with priorities, migration strategy, and review comments
- Document resampler seek limitation (RT-safety tradeoff)

## [1.0.0] - 2025-06-01

Initial release.
