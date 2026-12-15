# Changelog

All notable changes to JucyAudio will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- **Font & Display Scale settings** (**Settings → Fonts**): configure **Global UI Scale** (`75%`–`200%` for HiDPI / 8K displays), custom **Regular (UI)**, **Header**, and **Monospace** typefaces from installed system fonts, and per-font `80%`–`130%` fine-tuning scales with a live preview card, Reset to Defaults, and immediate application on Save across dialogs, tabs, menus, and the navigation pane
- **Folder scan throughput and delta tracking**: the scan progress dialog reports live and average throughput (`songs/s` and `songs/min`), and **Scan Folders** adds a session-only **Change Since Last Scan** column showing `+N` / `-N` / `0` deltas after a scan runs
- **Human-readable mix M3U timestamps** (recovery format v3): exported `.m3u` files now include `# Total Duration: H:MM:SS` and per-track `# Duration: MM:SS, From Start: H:MM:SS - <title>` comments alongside the machine-readable `#JA*` tags
- **Library list zoom persistence**: adjusting the track list font size with `Ctrl+Mousewheel` (or `Cmd+Mousewheel` on macOS) is now saved under `[UI]` (`DataViewFontScalePercent`) and restored on startup

### Changed
- **Unified dialog UI & live theming**: introduced shared themed styling (`UI/DialogStyle.h`) and modernized **Export Scheduled Mixes** (with summary strip, format badges, size/time estimates, and overwrite detection), **Batch Export Progress**, **Scan Folders** (fixing the title mismatch from "Library Roots"), **About**, **Database Maintenance**, **Select Theme** (now live-theming itself), **Task Progress**, **Export Mix**, **Settings**, **Column Configurator**, **Track Details**, **Marker Edit**, **Skipped Tracks**, and metadata editor dialogs
- **Faster Smart Automix energy analysis**: raised the `EnergyAnalysisTask` worker cap from 4 to 16 (leaving at least one logical thread free when `hardware_concurrency > 1`), cutting analysis of 32 never-analyzed MP3s from 4.46 s to 2.49 s on a 32-core machine (#251)
- **Export Mix scheduling default**: when one or more mixes are already queued for batch export, **Export Mix** now defaults **Schedule for later** to checked so newer mixes are not exported out of order ahead of scheduled ones (#257)
- **Single mix-preparation progress dialog**: creating or appending to a mix now runs the missing-file check and smart-transition energy analysis as Step 1/2 and Step 2/2 inside a single **Preparing Mix** progress dialog instead of popping up two separate dialogs back-to-back (#259)

### Fixed
- **Column Configurator crash**: fixed an out-of-bounds crash in `ColumnConfigurationDialogComponent` `ListBox` callbacks and disabled **View → Configure Columns...** while in the Mix Editor view
- **Mix Editor envelope point trapping**: shortening a track via cue points now keeps fade-in/fade-out envelope points inside the trimmed range with a selectable minimum spread, and dragging an attach point from a collapsed boundary unstacks the envelope points
- **Dialog LookAndFeel teardown**: closing a themed dialog no longer resets JUCE's global default `LookAndFeel`
- **Paused-seek resume silence**: fixed an intermittent race where resuming playback after seeking while paused could clear the pending-seek flag before updating the playback clock, letting the read-ahead keeper release the target track's buffer before the first block rendered (#232)
- **Dialog font scale consistency**: fixed `ComboBox` text being double-scaled by `JucyLookAndFeel::getLabelFont()` and applied the configured UI font and scale to `TextEditor` inputs so labels, dropdowns, and text fields render at the same size (#258)

## [2.3.0] - 2026-12-09

### Added

#### Build System
- `just selftest-asan` runs the self test under AddressSanitizer on Windows x64, with the whole tree and its dependencies built with the sanitizer (`JUCYAUDIO_SANITIZER`); `just selftest` and `just selftest-asan` can run selected suites; on Windows, `just release-check` runs a fresh configure, the self test and a rehearsal installer for the shell's architecture (x64 or ARM64; x86 is refused), adds the AddressSanitizer self test on x64 only, and stops at the first step that fails (#165)
- On macOS, `just selftest-tsan` and `just selftest-asan` run the self test under ThreadSanitizer and AddressSanitizer, and `just release-check` runs a fresh configure, the self test, both sanitizer self tests and a rehearsal disk image; a CI workflow builds and self-tests Windows x64 and macOS arm64 on every push to `main` and every pull request, with advisory sanitizer jobs (#165)
- A library `dylibbundler` cannot find fails the macOS build instead of hanging it (#245)
- Windows packaging stages into an empty install directory, so a file dropped from the install rules no longer stays in the MSI (#199)
- CMake option `JUCYAUDIO_LOG_JUCE_ASSERTIONS` (off by default) compiles JUCE's assertions in and sends them to `juce::Logger`, for a self-test run that looks for them; it slows the build and is meant for a tree of its own (#193)
- macOS sanitizer builds (`-DJUCYAUDIO_SANITIZER=thread` or `address`) finish and start: dylibbundler gets the directory of clang's sanitizer runtime and copies it into the bundle instead of asking for it on stdin without end, and the duplicate rpaths it leaves behind are removed. The release build is unchanged

#### Working Sets
- A working set keeps its own track order (schema v33). Clicking a column header sorts the set by that column, as before; new sets start sorted by BPM ascending, and tracks added to a set go after the ones already in it
- **Shuffle Selection** in the track context menu puts the selected tracks in random order among the rows they occupy; no other track moves

#### Tools
- `tools/doihave`, a command-line tool that answers "do I already have this artist or album?" from the library, read-only: every word typed has to be the start of a word in artist, album artist, album or track title, ignoring case and diacritics; `-a`, `-l` and `-t` limit that to artists, albums or track titles, `*` and `?` are wildcards and `-x` requires a whole field. It prints one row per track with its folder. Not part of the application or its installers

### Changed
- Updated JUCE from 9.0.2 to 9.0.7, which fixes the reading of malformed FLAC, MP3, Vorbis, Opus and CAF files, invalid VST3 plug-in data and large-buffer overflows. Confirmation boxes keep the keys they had with 9.0.2, which 9.0.7 no longer sets by itself: Escape cancels every one; Return confirms an OK/Cancel box such as Confirm Removal or deleting a reverb preset, and does nothing in the box for deleting an EQ preset (#235)
- The scan dialog has a "Back Up Database First" checkbox, ticked whenever "Remove Missing Files from DB" is; the scan does not start if the backup fails (#69)
- The filter box in the toolbar takes the width the buttons leave, at least 200 px, instead of a fixed 200 px, and has a button that clears it and shows everything again (#71)
- Updated SQLite from 3.53.3 to 3.55.0, TagLib from 2.3.1 to 2.3.2, projectM from 4.1.7 to 4.1.8, toml++ from 3.4.0 to 3.5.1 and fkYAML to the 0.4.4 release (the vendored copy was an unreleased snapshot marked 0.4.2)
- On Windows, path and name comparisons that ignore case and Unicode form answer plain-ASCII text directly instead of asking the operating system, about six times faster for such names, which most paths are; scans and folder sorting call this for every entry. Dates in the track list are formatted without building a stream per cell (#89)
- Windows release builds link with `/OPT:REF /OPT:ICF`, which `/DEBUG` had switched off; the x64 executable shrinks from 27.9 MB to 14.2 MB. SQLite is compiled with `SQLITE_DEFAULT_MEMSTATUS=0` and `SQLITE_USE_ALLOCA`, so its allocations no longer take a global mutex for statistics nothing reads (#99)
- Windows 10 version 1803 or later is required. JucyAudio reads the file names stored in the library as UTF-8, which the Windows C runtime supports from 1803; on an older system it now says so and does not start, instead of reading non-ASCII folder names in the ANSI code page (#192)
- The main window has a minimum size of 800 x 500 (#176). Below about 510 px the toolbar's always-visible buttons overlapped the filter's clear and help buttons and took their clicks.
- Startup no longer waits for album discovery (#73). Building the folder cache, which the main window waits for, counts tracks per folder with one grouped query, answered from an index, instead of reading every track, artist and album title; on a library of 1.5 million tracks that read was 0.92 s of the cache's 1.6 s. Album discovery runs on a worker thread once the main window is up, on the scan's thread at the end of every scan, and right after the library is reopened following a restore
- A scan writes the tracks it reads 50 to a transaction instead of one per track (#134). A commit cost 1.06 ms per track at one track per transaction and 0.03 ms at 50. A batch that fails is written again one track at a time, so one track that cannot be written costs only itself and is reported by name
- A scan reads five columns of the tracks it already knows instead of whole rows with their tags (#136): 1.8 s and 102 MB instead of 7.3 s and 844 MB on a library of 1.5 million tracks. A scan whose list of known tracks cannot be read is refused; it used to go on with a short or empty list, in which every track it missed looked like a new file
- The missing-file check writes its changes 50 to a transaction, and a task dialog keeps at most one progress message queued for the user interface instead of one per report (#140)
- Schema v36 adds three indexes: deleting tracks no longer scans `WorkingSetTracks`, looking up a folder's albums no longer scans `Albums`, and the library totals of an unfiltered view are read from an index (#124). Building them on a library of 1.5 million tracks takes a few seconds, once
- Schema v37 adds an index on the date a track was added (#202). A page of a view sorted by Date Added, newest first, took 5,558 ms on a library of 1.5 million tracks and takes 4.1 ms; the database is about 23 MB larger. Other descending sorts on a column without an index break ties by rising track id, which made a page sorted by play count 4,657 ms -> 419 ms and by last played 4,236 ms -> 357 ms
- A library view holds two pages of 1,024 rows instead of one, so a view scrolled to rows on both sides of a page boundary reads each page once instead of on every paint (#127). On a library of 1.5 million tracks a page 700,000 rows down costs 139 ms to read
- Finding the row that shows a track - when a track starts playing, and for Show in Library - no longer reads the view page by page (#143). A track on a page the view holds is found without a query; otherwise one statement over the view's track ids gives its rank and that page is read. Only if the order changes between the two statements are the pages read in turn, as before. On a library of 1.5 million tracks the old way was estimated at 44 s to 234 s for a track near the end of the full view. Every view statement now has a complete order, so the id list and the pages agree (#183)
- Operations on every track of a library view (BPM analysis of a node, the playlist built when a row is played, appending to a working set, creating a mix from the view) read the tracks with one statement instead of page by page, with their tags read 1,024 tracks at a time, and leave the page on screen loaded (#128)
- Starting a track updates its row (last played, play count, status) instead of reading the view's page again (#144). A page sorted by date added took 4.8 s to read on a library of 1.5 million tracks, on the user interface thread, for every track started. A view sorted or filtered by when or how often a track was played is still read again, because the track moves
- Painting the track list no longer writes log lines per row or looks each row's track up twice (#142), and the folder tree's per-folder messages are logged at debug level instead of info (#131)
- A filter change in the Folders view runs the folder search once instead of twice (#148): 65 ms for "love" and about 500 ms for "a*" on a library of 1.5 million tracks, with a warm cache
- Export reports progress for the first block, the last block and at most every 50 ms between, instead of after every 4,096 samples, about 38,760 reports per hour of 44.1 kHz audio, each posted to the user interface (#153)
- Smart Automix computes the candidate points in the second track once instead of once per point in the first; the chosen transition is the same (#141)
- Energy analysis decodes a file 32,768 samples at a time instead of reading it whole into memory, about 120 MB for five minutes of stereo (#137). The limit of 200 million samples per file is gone; a file whose header states a sample rate outside 1,000 to 400,000 Hz, more than 16 channels or more than 8 hours is refused instead, and a waveform is not built if it would exceed 64 MiB (#194). The waveform task decodes on its own worker thread through the same analyzer (#193). A failed read, a header outside those limits or an exception during analysis leaves the track in the mix; only a failure that shows the audio is unusable removes it
- Mix playback reads files on a read-ahead thread instead of the audio thread, and prepares only the tracks playing now and those starting within the next two seconds instead of every track of the mix (#151). The audio thread visits only the tracks around each block instead of every track of the mix, and pressing play no longer joins the MP3 seek-index warm-up threads. It waits at most 250 ms for the read-ahead window, also when a warm-up thread still holds a reader the window needs; that track is prepared once the thread lets it go
- The mix editor's playhead, the marker ruler and the player's waveform repaint only when their playback line moves to another pixel, instead of at every timer tick (#146)
- Startup shows the window sooner (#73). The splash screen's logo is a JPEG embedded in the executable, decoded in about 5 ms instead of 110-143 ms for the PNG, and the audio device, about 400 ms on the maintainer's system, opens after the main window has first painted instead of before it shows
- The player's waveform repaints only the strip between the old and the new playhead, the VU meters repaint only when what they show changes, and the marker ruler repaints on a mouse move only when the hovered marker changes (#146)
- Dragging a track, a cue or an attach point in the mix editor repaints only what moves, instead of every visible track's waveform on each mouse move (#150)
- A gain or envelope edit in the mix editor reaches the playing mix without rebuilding its playback state (#217). On a 71-row MP3 mix each edit used to block the user interface for about 0.3 s and leave an audible gap. Playback adds a track at constant gain with a vector multiply-add instead of sample by sample
- Field filters in the find box take quoted values with spaces, such as `artist:"the the"` or `album:"dark side of the moon"`; `*` is a wildcard inside and outside quotes and `\*` an asterisk; SQL's own `%` and `_` in a value are plain characters, where `artist:AC_DC` used to match AC/DC too. The help popup shows the forms. Ctrl+F (Cmd+F on macOS) puts the focus in the filter box, and a mix editor refresh after a waveform has loaded in the background no longer takes the focus from it. On Windows, Backspace in the track list no longer offers to delete files; only Delete does. On macOS Backspace still does, as it is the delete key there (#233)
- A scan reads file tags on up to eight threads, in chunks of 128 files (#135). On SATA hard disks a file's tags took 17-21 ms read one at a time and take 7.6-10.5 ms with eight reads at once. Cancelling a scan waits for the chunk being read, a fraction of a second
- Energy analysis for Smart Automix runs on up to four worker threads (#195). Six files took 0.94 s instead of 3.4 s, so a mix of twenty tracks never analyzed before waits about 3 s instead of 10
- On Windows, SoundTouch is built with `/fp:fast`, as its own build intended; BPM analysis of 118 MP3s took 32 s instead of 38 s on x64, and no stored BPM changed (#156)
- macOS Release builds use ThinLTO for C, C++, Objective-C and Objective-C++; SQLite, LAME, projectM's C parts and JUCE's Objective-C++ modules were compiled without link-time optimization (#157)

### Removed
- The always-on background service and its BPM analysis task. No task had been registered with it since `02e67c1`, so it only woke every five seconds to find nothing to do; BPM analysis runs when started from the menu, as before (#91)

### Fixed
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
- A track that was deleted from the library goes back into the mixes it belonged to when its file turns up again in a scan (#35), for every mix that has a matching recovery record. A WAV or MP3 export tries to write one, an M3U export writes none, and a mix that was never exported has none. It is matched by filename, size and folder against what the record says the mix held, gets its saved cue points, crossfade and volume envelope back, and goes back into the position it had, or after the nearest earlier track the mix still holds if that position has been taken, so later edits to the mix are kept. A mix still missing a recorded track - not in the mix, and its file not in the library - counts as damaged however it has been edited, so an export does not replace its record with one that has forgotten that track; this also covers a mix that lost only its last track (#83). A track you took out of a mix yourself is not put back, including one that was put back earlier; schema v35 adds `MixRecovery.restored_at` to remember when an entry was restored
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
- Sorting the track list by BPM reads the BPM index instead of sorting the whole library in a temporary table (#87). The sort asked for case-insensitive comparison on every column, which changes nothing for numbers but kept the database from using the index; text columns sort as before. Sorting by a column that no index orders still needs the temporary table
- Loading a page of the track list no longer writes the query's SQL, search term and parameter count to the log at info level; they are logged at debug, and the extra copy of the SQL made for the log is only made when debug logging is on (#90)
- The database sorts and keeps temporary tables in memory instead of temporary files (#87). Scrolling far down a large library sorted by a column without an index is several times faster (a page a million rows deep: 38.9 s before, 5.5 s after, on 1.5M tracks), at the cost of up to about 1 GB of memory while such a sort runs
- Run BPM Analysis saves pending results about every five seconds, as intended, instead of only per hundred tracks (#93). The progress display reset the timer, so cancelling a long analysis threw away up to 99 analyzed tracks
- BPM analysis no longer writes the track database's error message from several threads at once, which was undefined behaviour while the analysis workers and the batch writer ran together (#115), and the database connection's own last-error text is read and written under a lock too (#116)
- Filtering the folder tree by a search no longer hides every folder when some earlier, unrelated database error happened in the session (#117). The search checked the connection's last error, which a successful query leaves as it was, instead of its own result. A query limited to some folders whose folder list could not be prepared is now refused, instead of quietly returning tracks from every folder
- In a mix's track list, removing a selected row removes that row (#110). The view passed the rows' track ids, and the removal took the first occurrence of each, so in a mix holding a song twice, selecting the second removed the first, with its cue points, gain and envelope
- Dragging rows to a new place in a mix's track list moves those rows, as one block in their order (#111). The drag passed the rows' track ids, so in a mix holding a song twice the first occurrence moved whichever one was dragged, and several rows moved one at a time to positions that shifted under them
- The visualizer asks OpenGL for errors only during its first 300 frames after starting, instead of on every frame for as long as it runs (#95). The limit meant to stop it only counted frames that had an error
- Clicking or moving through the track list no longer recomputes the whole view's totals for the status line (#94). Only the selection's statistics are computed per selection change; the view's totals are recomputed when its data, filter or view changes
- Removing a track in the mix editor stops playback only once the mix without it has been saved (#107). A refused save used to leave playback stopped, or restart the mix from the beginning
- After a track is removed from a mix, the transitions that are recalculated are the new boundaries the removal created, also in a mix that repeats a pair of tracks, and each result is written to its own row (#120, #109)
- BPM analysis counts a batch of results as saved only when its write committed (#114). A failed write used to be reported as "Successfully analyzed N / N tracks"; the completion now reports how many tracks could not be saved and why
- A folder or library view whose track count cannot be read shows no rows and asks again, instead of hiding a row or showing a negative total (#119)
- The drop marker in a mix's track list moves to the edge the drop will use when the pointer crosses the middle of a row (#121)
- A release over the blank space below the last row of a mix's track list, over the column header or over a scrollbar no longer reorders the mix (#161)
- The visualizer's preset lock and its auto-switch counter are changed on the OpenGL thread only, instead of from the message thread while that thread could be loading a preset (#122, #162). Two unused visualizer functions with the same race are removed (#163, #167). A very large `VisualizerPresetAutoSwitchSeconds` in the config file is capped at a day instead of overflowing (#164)
- BPM analysis survives a worker thread that cannot be started, and a progress report that throws while its workers run; both used to end the process (#160, #168)
- A failed database operation reports its own error, not one another thread set meanwhile (#159, #169), and a rollback after SQLite had already ended the transaction keeps the original error instead of replacing it with "no transaction is active" (#173)
- Saving a track whose tags cannot be written fails as a whole, instead of committing the track with fewer tags and reporting success (#171). A new tag is cached and returned only after its commit succeeded (#179)
- Tag names are cached the way the database compares them, ignoring case, so looking up "rock" after "Rock" no longer caches the tag under the wrong name; a library without tags no longer reads the tag table on every lookup; and text containing a NUL character is bound and read whole (#133)
- Database maintenance reports failure when the search index exists and cannot be rebuilt, instead of logging it as skipped (#172)
- An integer setting in the config file that does not fit in 32 bits is refused with a log message, and the setting keeps its value, instead of being narrowed (a hand-edited 4294967296 became 0) (#166)
- A statement built in memory can no longer lose a part, such as its LIMIT and OFFSET, when an allocation fails, and the string builder no longer reads past its buffer in that case (#112, #174, #175)
- Toolbar buttons that do not fit are hidden, instead of keeping the position a wider toolbar gave them, over the always-visible buttons and still clickable (#84)
- Deleting tracks together with their files deletes the database rows first, so a refused database change no longer leaves the files deleted and the tracks listed; files that could not be deleted are reported in the status bar (#177)
- A track whose folder cannot be resolved has no path (#181). It used to resolve to the bare filename in the working directory, where deleting the track with its file could delete an unrelated file of that name. An M3U export skips such a track
- Smart Automix scores a transition into a track that starts at full volume, instead of placing it at the outro marker unexamined with a score of -1, and uses its fallback when the first track's outro marker lies at or past the end of a file a rescan found shorter (#178)
- Restore from backup checks the backup before touching the library: it refuses a file that is not a library, a damaged one, or one that lacks any table, column, index or trigger, and writes the backup into the open database through SQLite in one transaction instead of copying the file over it (#113, #158). An older backup is migrated on a staged copy first, and the required tables, columns, indexes and triggers are checked on that migrated copy. A backup that is refused, or a write that fails, leaves the library as it was. Once the write has committed, the library is reopened on the message thread; if that reopen fails, the restored database is already in place and the status bar asks for a restart. Playback stops before a restore
- A file whose existence could not be checked, for want of permission, an I/O error or a network share that went away, is no longer flagged missing; the missing-file check reports how many it could not check (#189)
- A folder takes its online status from the library root it is below (#185). With an offline `C:\Music` and an online `C:\Music2`, every folder under `C:\Music2` showed as offline and could not be expanded
- A scan knows the tracks of folders that were offline at startup and have been plugged back in since, instead of trying to add all their files again; and with "Remove Missing Files from DB", a library root nested below the scanned one that is not reachable keeps its tracks (#184)
- A library root stored with a separator at its end is matched to its folder, instead of to an empty folder row of its own, so its tracks are hidden with the rest when offline tracks are hidden (#191). Two folders of a damaged database that name each other as parent no longer make a lookup loop forever (#190)
- Cancelling the waveform task stops the file it is decoding, instead of after up to 30 s, and stores nothing for it (#138)
- Quitting closes every running task dialog and waits for its worker before the main window is destroyed (#196). A dialog used to stay open with its task still running, and the waveform task could use the mix editor's audio format manager after it was destroyed
- A task dialog whose worker thread cannot be started reports a failed task instead of leaking it (#198)
- Export resamples a track whose sample rate differs from the output's at each output sample's own position, and reads it in sequence (#197). The position used to be off by up to a sample and drift within each block: for a 48 kHz track exported at 44.1 kHz, an error of 0.15 of full scale on a 1 kHz tone
- The folder tree's shading follows the current filter after switching views, and a filter without a match dims every folder instead of none (#200, #201)
- The Play Count column shows how often a track was played; it was always empty (#203)
- Show in Library from a mix track finds a track hidden by the library's filter: clearing the filter box now also clears the filter (#204)
- The VU meters fall by elapsed time, keeping 70% of their level per 50 ms, and hold a peak for the full two seconds instead of 1.33 s (#145). Only a reading above the held peak starts a new hold, and when a hold runs out the peak marker is cleared, so silence holds nothing
- The marker ruler follows the mix's length after an attach-point edit, undo, redo, paste or removal (#205), and a cue edit on the last track lays out the timeline again, so its view and the scrollable range follow the new length (#206)
- Cue edits reload the mix that is loaded for playback, so a cue end edit no longer leaves playback ending at the old end; a cue edit while a library track plays leaves it playing (#207). Seeking while paused moves the position the player reports, for a mix and for a single track (#207, #209)
- Dragging a cue end marker stores the end where it was dropped; with a cue start set, it landed that far before the drop point (#208). A cue trim keeps the attach points inside the trimmed segment, and a cue edit that leaves no segment is refused (#210)
- A click near markers takes the nearest one within reach, 5 px for a cue edge and 10 px for an attach marker (#211). Where an attach marker and a cue edge are at the same x, the attach marker is taken, and with Alt held the cue edge. An attach marker within 10 px used to make a cue edge impossible to grab
- An open folder view reads its subfolders and their matches again on refresh, so after a scan it shows new folders and no removed ones (#186). A refresh clears the selection, because rows can arrive above it and Delete would act on other rows (#187)
- An open Folders branch in the sidebar follows a scan or a change of library folders, instead of keeping removed roots and missing added ones until it is closed and opened again (#188). The ".." row of a folder view no longer uses a parent folder that was freed when its sidebar branch was rebuilt or collapsed (#218)
- On Windows, JucyAudio starts from a config directory whose name is not ASCII, such as one under `C:\Users\José` (#213). The path was read in the ANSI code page and then as UTF-8, and the process aborted
- Album discovery checks a folder's first track too (#215). A two-track folder got an album from its second track alone, even when the first named another artist or had no album title
- A stopped MP3 warm-up no longer marks its reader as fully indexed (#216)
- On Windows, the comment of a marker shows in its tooltip as written, instead of garbled and possibly read past its end (#220)
- An exported mix, or one the editor could not read, takes no marker edits; Alt+Click on the ruler added markers to it and clicking a marker offered Save and Delete (#222)
- A mix that a batch or single export has exported becomes read-only in the editor and the tree is refreshed even when the progress window was closed before the export finished (#223)
- A scheduled export to a playlist (`.m3u`) no longer marks the mix as exported, and a batch export whose exported state could not be saved keeps the mix scheduled instead of clearing it and reporting success (#224, #225). A mix that could not be taken off the schedule counts as failed, where the next batch used to render it again (#227), and removing a mix from the export queue logs a failed removal as such (#228)
- Playback and export apply a track's volume envelope at the times the editor draws it. For a track with a cue start, the envelope heard and exported was shifted by the cue start (#229)
- Playback follows an envelope point inside an audio block, as export does; a dip or peak shorter than a block, or a corner inside one, was flattened or lost (#230)
- An envelope edit that cannot be saved is undone, instead of playing and showing an envelope that is gone when the mix is opened again (#231)
- Field filters highlight folders in the folder tree: `artist:Autechre` failed there with "no such column" and highlighted nothing (#234)
- The Remove Track dialog's "Remove from Both" and "Remove from Mix Only" buttons each did the other's job (#236). When the working set cannot be updated after "Remove from Both", a warning says so (#237)
- Deleting an EQ preset asks Delete or Cancel, instead of showing Cancel twice
- `bpm:` filters compare the BPM as shown: `bpm:>120` matched every track above 1.20 BPM, and the track details showed a tenth of the BPM (#239)
- On a case-sensitive file system the build finds the themes folder, which Git names `Themes` (#241)
- A main-window state saved below the minimum size by an earlier version opens on the display it was saved on, instead of growing in place and partly off it (#180). A saved state with a coordinate beyond 1,000,000 px, or one an integer cannot hold, is ignored and the window is centred (#242, #243)

## [2.2.0] - 2026-09-19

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

### Changed
- The export dialog can rename the mix, so renaming and exporting no longer need two dialogs. The track title, track number and output filename follow the new name unless you have edited them yourself
- Updated JUCE from 9.0.0 to 9.0.2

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
