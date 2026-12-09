# JucyAudio 2.3.0

An audio player, mix editor and library manager for people with large music collections and a
preference for building their own sets.

2.3.0 follows 2.2.0 (September 2026) with about 180 commits. Most of them come from one question: what
breaks or gets slow with a library of 1.5 million tracks? The answer touched the scanner, the track
views, startup, playback and the mix editor. The full list is in
[`CHANGELOG.md`](https://github.com/gersonkurz/jucyaudio/blob/main/CHANGELOG.md).

---

## Highlights

**Large libraries.** The numbers below were measured on a library of 1.5 million tracks:

- A scan writes its tracks 50 to a transaction instead of one per track, reads only five columns of the
  tracks it already knows (1.8 s instead of 7.3 s, 102 MB instead of 844 MB), and reads file tags on up to
  eight threads, which halves the time per file on a hard disk.
- Sorting by BPM uses its index. A page of the newest tracks takes 4.1 ms instead of 5.6 s. Starting a
  track no longer reads the view's page again (4.8 s for a view sorted by date added).
- Startup no longer waits for album discovery, and the audio device opens after the window is shown.

**Playback.** Mix playback reads files on a read-ahead thread instead of the audio thread, and prepares
only the tracks around the playing position instead of every track of the mix. A gain or envelope edit
reaches the playing mix without rebuilding it, so editing while listening no longer leaves a gap.
Volume envelopes play and export where the editor draws them, also for a track with a cue start, and a
corner inside an audio block is no longer flattened.

**Mixes that hold a track twice.** Editing, reordering or removing one occurrence of a repeated track
acts on that occurrence only. Before, a change to one could overwrite or move the others.

**Working sets** keep their own track order, and **Shuffle Selection** puts the selected tracks in
random order among the rows they occupy.

**Find box.** Field filters take quoted values with spaces (`artist:"the the"`), `*` is a wildcard
inside quotes too, and `bpm:>120` now means 120 BPM. Before, it matched every track above 1.20 BPM.
Field filters also highlight folders in the folder tree.

**Safer library operations.** Restore from backup checks the backup before it touches the library. The
scan dialog can back up the database first. Deleting tracks with their files removes the database rows
first. A file whose existence could not be checked is no longer flagged missing. A track deleted from
the library goes back into its mixes when its file turns up again in a scan, for every mix that has a
matching recovery record. A WAV or MP3 export tries to write one; an M3U export writes none, and a
mix that was never exported has none.

---

## Downloads

| Platform | File |
|---|---|
| Windows x64 | `jucyaudio-2.3.0-x64.msi` |
| Windows arm64 | `jucyaudio-2.3.0-arm64.msi` |
| macOS Apple Silicon | `JucyAudio-2.3.0-macOS-arm64.dmg` |
| macOS Intel | `JucyAudio-2.3.0-macOS-x86_64.dmg` |

Installing 2.3.0 replaces an installed 2.2.0 instead of adding a second copy; this was checked on x64
and arm64. The note from 2.2.0 still applies on
Windows on ARM: the arm64 build hosts only ARM64 VST3 plugins, and the x64 build keeps x64 plugins
working under emulation. That emulation needs Windows 11 on ARM; Windows 10 on ARM cannot run x64
applications, so there only the arm64 build runs.

**The Intel DMG has not been run.** It is built on an Apple Silicon Mac, and no Intel Mac was available
to test this release on. If it does not work for you, please
[open an issue](https://github.com/gersonkurz/jucyaudio/issues).

---

## Upgrading from 2.2.0

**Your library upgrades itself.** The database schema goes from 32 to **37** the first time 2.3.0
opens your library:

- v33: working sets keep their own track order. A set with a saved column sort starts in the order it
  showed. A set without one, which showed tracks in no defined order, starts sorted by BPM ascending,
  the order a new set gets, so its tracks can appear rearranged after the upgrade.
- v34: every "bad format" mark is reset to unknown, because BPM analysis used to mark playable MP3s that
  way, so BPM analysis looks at those files again.
- v35: mix recovery records remember when a track was put back into a mix, so a track you then remove
  by hand is not put back by the next scan.
- v36 and v37: indexes for track deletion, albums by folder, library totals and date added.

The new indexes take time to build on a large library, once, and make the database a little larger:
about 23 MB for the date-added index on 1.5 million tracks.

As with 2.2.0, a backup check runs before the database is opened, but it is not a guaranteed copy of
the state just before the migration. **Quit every JucyAudio instance and copy `jucyaudio.db` before
upgrading.**

**Windows 10 version 1803 or later is required.** JucyAudio reads the file names in the library as
UTF-8, which the Windows C runtime supports from 1803 on. An older system now gets a message and the
application does not start.

---

## Known issues

- Closing the marker dialog can occasionally hang on Windows
  ([#238](https://github.com/gersonkurz/jucyaudio/issues/238)).
- Rarely, resuming after a seek while paused plays a few silent blocks
  ([#232](https://github.com/gersonkurz/jucyaudio/issues/232)).
- A mix that points at a missing track still cannot be repaired in the app
  ([#65](https://github.com/gersonkurz/jucyaudio/issues/65)). The other limits on reorganising files
  described in the 2.2.0 notes still apply.
- No user manual yet.

---

## Requirements

- **Windows:** Windows 10 version 1803 or later, x64 or arm64.
- **macOS:** Apple Silicon or Intel.

## Building

`just build` and `just run`; see
[`docs/build.md`](https://github.com/gersonkurz/jucyaudio/blob/main/docs/build.md). `just selftest`
runs the headless self test: about 1,700 checks in ten suites.

## License

GPL-3.0. Third-party notices ship with the application and are listed in
`THIRD_PARTY_NOTICES.txt`.
