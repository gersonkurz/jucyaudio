MOST IMPORTANT: ALWAYS use direct English, as a competent engineer explaining it to a colleague. Remove dramatic framing, suspense-building, hype, and buzzy metaphors (e.g. 'load-bearing assumption', 'here's the kicker', 'the most instructive part', 'this changes everything'). Plain sentences, no reveals. Keep every technical fact, number, file path, command, and code block exactly intact — only the style changes, not the substance, and do not shorten beyond what removing fluff removes. Output only the rewritten text with no preamble or commentary.

# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

**JucyAudio** is an open-source audio player, mix editor, and library manager for macOS (Apple Silicon + Intel) and Windows. Modern C++20 core with JUCE 9 for the UI. SQLite for persistence. GPL licensed.

## Collaboration Style

- **Discussion-first, code-later:** Explore the *why* before the *how*.
- **Modern C++20:** Prefer `{}` initializers, `const auto`/`auto`, modern idioms.
- **No apologies or sycophancy** - focus on tasks ahead.
- **Logging:** Use `spdlog` for all logging, never `std::cout` or `printf`.
- **Naming:** Follow existing patterns (`theTrackLibrary` for singletons, `m_` prefix for members).

### Code style (`.clang-format`)

Enforced and non-obvious - match these when writing new code:
- **Allman braces** - every `{` on its own line, including after `if`/`else`/`for`/`while`/`namespace`/`struct`/`class`/`enum`/lambdas.
- 4-space indent, 160-column limit, `ContinuationIndentWidth: 4`.
- `NamespaceIndentation: All` - contents of namespaces are indented.
- `PackConstructorInitializers: Never` - each ctor initializer on its own line.
- `BinPackArguments: false`, `BinPackParameters: false` - one-per-line when wrapped.
- `AccessModifierOffset: -4` - access labels align with the class keyword.

## Build Commands

The project uses `just` (https://github.com/casey/just) for build automation. All dependencies are fetched automatically via CMake `FetchContent` on first build.

```bash
just build              # Build (defaults to Release)
just debug              # Build Debug configuration
just release            # Build Release configuration
just rebuild            # just clean && just build
just build-offline      # Build without network (requires prior online build)
just run                # Build and run the application
just clean              # Remove all build directories
just info               # Show build information (OS, arch, version, cores)
just selftest           # Build, then run the headless self test (ten suites)
just selftest Release timeline,migration   # Only the named suites: scan, mixrecovery, backup, migration, timeline, foldercache, transaction, audioformat, wsorder, bpmskip
just publish            # Full release build with packaging (DMG on macOS, MSI installer on Windows)
just publish-offline    # macOS only - publish using cached deps
```

**Windows-specific:**
```bash
just configure x64-release   # Configure using CMake presets (requires VS 2026)
just build-x64               # Build x64 (what `just build` does in an x64 Developer shell)
just build-x86               # Build x86
just build-arm64             # Build native ARM64 (what `just build` does in an ARM64 Native Tools shell)
just build-all               # Build x64 + x86 + arm64
just package-x64             # Build + clean install + MSI installer (x64)
just package-arm64           # Build + clean install + MSI installer (arm64)
just package                 # package-x64 or package-arm64, following the Developer shell's target architecture
just selftest-asan           # The self test under AddressSanitizer, in its own tree build-x64-asan (x64 only)
just release-check           # Fresh configure, selftest, selftest-asan (x64) and a rehearsal MSI under build-<arch>-release/release-check
```

`just selftest-asan` configures the `x64-asan` preset (`-DJUCYAUDIO_SANITIZER=address`), which compiles
the whole tree, dependencies included, with `/fsanitize=address` and without optimization, then runs the
same ten suites. A report stops the process with a non-zero exit code and is printed from
`build-x64-asan/selftest-root/asan.<pid>`. The first build compiles everything again, which took seven to ten minutes here.

**macOS-specific:**
```bash
just selftest-tsan           # The self test under ThreadSanitizer, in its own tree build-<arch>-tsan (RelWithDebInfo)
just selftest-asan           # The self test under AddressSanitizer, in its own tree build-<arch>-asan (RelWithDebInfo)
just release-check           # Fresh configure, selftest, both sanitizer self tests and a rehearsal DMG under build-<arch>/release-check
```

Both macOS sanitizer recipes build the whole tree with `-DJUCYAUDIO_SANITIZER=thread` or `=address` and
run the same ten suites; the suite parameter works as for `just selftest`. A report makes the run fail
(ThreadSanitizer exits with 66, AddressSanitizer with 1; `abort_on_error=0`, so macOS writes no crash
report) and is printed from `build-<arch>-<tsan|asan>/<tsan|asan>.<pid>`, next to the self-test root
rather than in it.

CI (`.github/workflows/ci.yml`) builds and runs `just selftest` on Windows x64 and macOS arm64 on every
push to `main` and every pull request; a green run is a gate for tagging 2.2. On pushes to `main` and on
demand it also runs `just selftest-asan` (Windows x64) and `just selftest-tsan` / `just selftest-asan`
(macOS arm64), as advisory jobs.

All Windows build recipes drive the **CMake presets** in `CMakePresets.json` (which pin the
`Visual Studio 18 2026` generator), so `just build`/`run` and Visual Studio share one configured
tree under `build-<arch>-<config>` (e.g. `build-x64-release`). This requires **VS 2026**. Presets
exist for x64, x86 and arm64 (debug/release). `just build` follows the Developer shell's target
architecture (`VSCMD_ARG_TGT_ARCH`, falling back to `PROCESSOR_ARCHITECTURE`): an ARM64 Native
Tools shell builds arm64, an x64 shell builds x64. That order matters because the scoop `just.exe`
is an x64 binary, and under emulation on Windows on ARM it reads `PROCESSOR_ARCHITECTURE` as
`AMD64`. `build-arm64` needs the ARM64 build tools component of VS 2026. macOS builds are
unaffected — they use the `[macos]` justfile recipes (`build-arm64`/`build-x86_64`/`build-universal`),
not presets.

The Windows installer is an **MSI** built with the [`msis`](https://github.com/gersonkurz/msis) tool (WiX 6/7 backend), one per architecture: `setup/jucyaudio-x64.msis` and `setup/jucyaudio-arm64.msis`, which share one `UPGRADE_CODE`. `package-x64` / `package-arm64` (and `package`, which follows the shell's target architecture) configure, build, run `cmake --install` (which stages a clean, self-contained payload including that architecture's app-local MSVC runtime into `install-<arch>-release/bin/`), then invoke `msis /BUILD /STANDALONE`. Requires `msis` on PATH (`msis /SETUP-WIX` provisions WiX). There is no combined bundle; `publish` produces the MSI for the shell it runs in. The legacy NSIS scripts were deleted on 2026-06-28 (`1ef42a4`).

Windows on ARM specifics: the project sources have no architecture-conditional code, and every dependency compiles from source for ARM64. Two consequences of a native ARM64 process to keep in mind: only VST3 plugins built for ARM64 can be hosted (an ARM64X hybrid counts, since it carries ARM64 code); x64 plugins and ARM64EC-only plugins do not load, because a classic ARM64 process cannot map either; and SoundTouch takes its scalar path, because its CMake enables NEON only when `CMAKE_SYSTEM_PROCESSOR` matches `aarch64`/`armv8`, and CMake reports `ARM64` on Windows.

**Direct CMake (if just isn't available):**
```bash
# Windows
cmake -B build-x64 -A x64 -DCMAKE_BUILD_TYPE=Release
cmake --build build-x64 --config Release --parallel

# macOS
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64
cmake --build build -j8
```

Build output: `build-{arch}/jucyaudio_artefacts/{Config}/JucyAudio.exe` (Windows) or `build-{arch}/{arch}-{Config}/jucyaudio.app` (macOS).

There is no test suite (no CTest targets).

### Offline builds

`just build-offline` passes `-DJUCYAUDIO_OFFLINE_BUILD=ON` to CMake, which sets `FETCHCONTENT_FULLY_DISCONNECTED=ON` and reuses dependencies cached under `build-{arch}/_deps/`.

- One successful **online** build per architecture is required first to populate the cache.
- `just clean` wipes the cache - the next build must be online.
- To set the flag manually: `cmake -B build-x64 -A x64 -DCMAKE_BUILD_TYPE=Release -DJUCYAUDIO_OFFLINE_BUILD=ON`.

## Architecture

### Library-first design

Core logic lives in decoupled namespaces, independent of the UI:

| Namespace | Directory | Purpose |
|---|---|---|
| `jucyaudio::database` | `Database/` | SQLite data layer, navigation nodes, background tasks, scanning |
| `jucyaudio::audio` | `Audio/` | Playback engine, mix export, DSP (EQ/reverb), VST3 plugin hosting |
| `jucyaudio::ui` | `UI/` | JUCE-based components, dialogs, theming, visualizer |
| `jucyaudio::config` | `Config/` | TOML backend + typed value/section machinery |

`Utils/` contains shared helpers (string utils, filter parsing, `AtomicSharedPtr`).

Note the split: `Config/` holds only the *mechanism* (`toml_backend.h`, `typed_value.h`, `section.*`).
The actual settings *schema* is declared in `UI/Settings.h` as the `config::theSettings` singleton -
that's where you add a new setting.

### Runtime data locations

Resolved in `UI/Main.cpp` (`initialise()`/`timerCallback()`) and `Utils/AssortedUtils.cpp` (`getConfigRoot()`, `getDefaultConfigRootTemplate()`, `expandPath()`):

- Config root: platform default (`%LOCALAPPDATA%\jucyaudio` on Windows, `~/Library/Application Support/jucyaudio` on macOS), overridable via the `JUCYAUDIO_CONFIG` environment variable. Main.cpp exports that variable at startup so `${JUCYAUDIO_CONFIG}` expands inside config files.
- Database: `${JUCYAUDIO_CONFIG}/jucyaudio.db` by default; `[Database] Filename` in the TOML config overrides it. `DatabaseBackupManager` runs a backup/prune check *before* the DB is opened.
- Themes are **YAML**, not TOML: `Themes/*.yaml`, parsed with `fkYAML` (`third_party/fkYAML`) in `UI/ThemeManager.cpp`.

Pointing the app at a scratch DB via `JUCYAUDIO_CONFIG` is the safe way to test schema/migration changes.

### The "Pure Cache" Model (Database)

`Database/TrackLibrary.*` is the central library/DB entrypoint; everything in `Database/Sqlite/` sits behind interfaces in `Database/Includes/`.

- `Folders` table has `parent_id`, the folder's own `name`, its full path normalised for case-insensitive lookup in `root_path` (every folder, not only roots), and the same path with its case on disk in `actual_path` (schema v15 on).
- `Tracks` table stores only `filename` and `folder_id`.
- Case-insensitive lookups via `normalizeForCache()` in `Utils/AssortedUtils.h` (uses platform-native Unicode APIs).
- In-memory cache built on startup for instant navigation.
- Volume and BPM stored as integers multiplied by normalization constants to avoid floating-point precision issues (`Constants.h`): volume x1000, BPM x100 (centi-BPM, 120.5 BPM is 12050).

### Navigation Node System

The tree navigation is built on `INavigationNode` (`Database/Includes/INavigationNode.h`), which extends `IRefCounted`. Nodes use **manual retain/release with atomic reference counting** - match every `retain()` with a `release()`. Use `EnsureNodeIsReleased` RAII guard for scope-bound ownership. The `expand()` method retains children; callers must release them.

Key node types in `Database/Nodes/`: `RootNode`, `LibraryNode`, `MixNode`, `WorkingSetNode`, `VirtualFolderNode`, `AlbumsNode`, `ExportedRootNode`.

### Node-Centric Command Architecture

Nodes implement a command pattern where the node itself decides behavior for UI events:
- `getCellRenderInfo()` - returns text + semantic `RenderState` (Normal/Accent/Subdued/Inactive), themed by UI
- `onRowActivated()` - returns `RowActivationResult` (navigate to node, navigate to folder, or play track)
- `analyzeDeletionRequest()` - pre-flight check returning deletable IDs + dialog text
- `getTrackInfosForOperation()` / `getAllTrackInfosForOperation()` - extract full `TrackInfo` objects for batch ops

### Audio Pipeline

- `MixPlaybackEngine` (`Audio/MixPlaybackEngine.*`) - real-time mixing and playback core
- `PluginChain` (`Audio/Plugins/PluginChain.*`) - VST3 master effects chain with state persistence
- `PlaybackController` (`UI/PlaybackController.*`) - orchestrates playback, queue management, bridges audio and UI
- Export: `MixExporter` dispatches to format-specific implementations (`ExportMixToMp3`, `ExportMixToWav`, `ExportMixToM3U`)
- Audio thread safety: use lock-free primitives or `AtomicSharedPtr` for parameters accessed by the audio thread

### Background Tasks

`Database/BackgroundTasks/` holds the long-running work - BPM analysis, energy analysis, waveform loading, missing-file checks - as `ILongRunningTask`s that run when the user (or a mix build) starts them, plus the helpers they share (MP3 quick check, energy analyzer, transition calculator). There is no always-on background service: the one that existed had no task registered since `02e67c1` and was removed (#91).

### UI Layer

- App entry: `UI/Main.cpp`
- Main container: `UI/MainComponent.*` (command routing, layout)
- Custom theming: `UI/JucyLookAndFeel.*`, `UI/ThemeManager.*` (multiple dark/light themes in `Themes/`)
- `TimerMultiplexer` (`UI/TimerMultiplexer.*`) - unified UI timer updates
- Mix editor: `UI/MixEditorComponent.*`, `UI/TimelineComponent.*`, `UI/MixTrackComponent.*`
- Visualizer: `UI/Visualizer/ProjectMComponent.*` (projectM v4, hardware-accelerated OpenGL)

### SQLite Layer

`Database/Sqlite/` contains domain-specific managers (e.g., `SqliteMixManager`, `SqliteTrackDatabase`, `SqliteFolderDatabase`). Each implements a corresponding `I*` interface from `Database/Includes/`. `SqliteDatabase` is the connection manager. `SqliteStatement`/`SqliteTransaction` are the query primitives. SQLite is compiled from source (`sqlite3.c`) with FTS5, JSON1, and STAT4 enabled.

#### Schema versioning (easy to get wrong)

All of it lives in `Database/Sqlite/SqliteTrackDatabase.cpp`:

- `initialSqlStatements[]` (top of file) - the schema a **brand-new** database is built from.
- `convergenceSqlStatements[]` (next to it) - objects that were once created only by a migration
  rung. Run from **both** the new-database path and the v32 rung, from one definition, so a fresh
  database and a repaired one hold byte-identical schema text. A new database needs both arrays.
- `latestSchemaVersion` - a literal inside `createTablesIfNeeded()`; the version stamped into `SchemaInfo`.
- `runMigrations()` - the `if (currentVersion < N)` ladder applied to **existing** databases.

A schema change must touch the fresh schema, the version and the ladder, or new and upgraded
databases diverge silently. They already did, for years: six tables, two indexes and eight triggers
existed only in the ladder, so search, both marker tables and the EQ/reverb presets were missing from
every library created with 2.0 code - and the v6 rung's `PRIMARY KEY(mix_id, track_id)` on
`MixTracks`, which the fresh schema never had, stopped upgraded libraries from saving a mix that
holds the same track twice. Both are repaired by v32.

Adding to `convergenceSqlStatements` is for that class of object only. Anything genuinely new belongs
in `initialSqlStatements` plus its own rung, as before.

The migration self test has both halves now. One check sends an already-complete database back through
the v32 rung and requires it to change nothing. The other starts from `Tests/SchemaV12Fixture.h`, which
freezes the two version-12 shapes it covers - `initialSqlStatements` copied verbatim out of
commit `d34e3bc` (whose `latestSchemaVersion` is 12 and whose v12 rung is where the search tables
arrive), and the search objects that rung created, from the same commit. One shape is what a library
created from scratch then had, missing the search objects; the other is what a library migrated up to 12
had, with them. Each is run up every rung from 13 to 32 and compared against a freshly created database
object by object: columns with their types, nullability and defaults, foreign keys, indexes with their
columns, uniqueness and collation, and for a virtual table its own definition. Structurally, not as
text, because `ALTER TABLE ADD COLUMN` appends to the stored `CREATE` statement and an old table never
spells itself the way today's schema does.

Column ordinals are not compared, because nothing depends on them: every query that decodes a row by
position names the columns it reads, via `trackColumnsForDecoding` and `mixTrackColumnsForDecoding`
next to the decoders they serve. Keep it that way - a `SELECT *` feeding a positional decoder makes the
order a table declares its columns in load-bearing, and a new database does not declare them in the
same order as a migrated one.

Adding a rung means the fixtures climb one more step, and nothing needs editing for it. What does need
editing is `convergenceSqlStatements`, if the rung's objects are not also added to
`initialSqlStatements`.

### Precompiled Header

`pch.h` includes standard library headers and core `Database/Includes/` types. All source files use it.

## Companion tooling

Separate projects, not part of the C++ build and not shipped with the app:

- `scripts/refcountd/` - parses spdlog output for unbalanced `retain()`/`release()` pairs. The first thing to reach for when debugging the manual refcounting in the navigation node system.
- `jucyaudio-python/` - read-only Python access to the jucyaudio SQLite DB (`JucyAudioDB` in `src/jucyaudio/db.py`, pydantic models in `models.py`). Handy for ad-hoc library queries without touching the app.
- `tools/doihave/` - a Go command-line tool that answers "do I already have this artist or album?": it
  matches every word typed as the start of a word in artist, album artist, album and track title,
  ignoring case and diacritics, and prints one table row per track with its folder (`-a` artist tags,
  `-l` album titles, `-t` track titles, combinable; `*` and `?` wildcards; `-x` a whole field). Reads
  the library read-only, in one transaction.
  One static binary per platform: `go build` in its directory (pure-Go SQLite, no cgo), `go test` for
  its checks.

Run the two Python projects with `uv run` from their own directory.

## For AI Assistants

- Do not attempt to run the full GUI app interactively in automation.
- Running non-GUI validation (configure/build/lint/static checks) is encouraged when feasible.
- After code changes, report what was validated automatically and what still needs manual UI testing.
- See also `docs/build.md` for detailed platform build instructions, `CHANGELOG.md` + `docs/ROADMAP.md` for release status.

### Sibling files to keep in sync

- `AGENTS.md` - parallel guidance for non-Claude agents; declares this file as source of truth. Update if collaboration philosophy changes.
- `GEMINI.md` - parallel guidance for Gemini; same caveat.

Open bugs and feature requests are **not** in this repository. They live in GitHub issues on
`gersonkurz/jucyaudio` and are the starting point for "what's broken" / "what's next". Defects carry
the P1/P2/P3 labels described under Loop parameters below; ideas and long-term wishes carry
`enhancement`.

Two files held them until 2026-09-15 and were both removed when they were migrated, so that the
tracker is the only place open work lives:

- `tasks.md` - seven defect entries, now issues #31 to #37. Their prose and their verified
  file-and-line references went over as they stood. What was rewritten, and the only thing that was,
  is cross-references that only worked while every entry shared one document: "recorded separately
  below", "the entry above", "P3 in this file means". Those became issue links or lost the
  positional wording. One of them was already dangling before the move - #32 pointed at a sibling
  entry that had been fixed and deleted, the mix editor's statusless read - and now names what it
  meant instead: closed by `bd761e1`, covered by section 5 of the scan suite.
- `docs/issues.md` - four feature requests, now issues #38 to #41, quoted verbatim.

REMEMBER THE MOST IMPORTANT RULE: ALWAYS use direct English, as a competent engineer explaining it to a colleague. Remove dramatic framing, suspense-building, hype, and buzzy metaphors (e.g. 'load-bearing assumption', 'here's the kicker', 'the most instructive part', 'this changes everything'). Plain sentences, no reveals. Keep every technical fact, number, file path, command, and code block exactly intact — only the style changes, not the substance, and do not shorten beyond what removing fluff removes. Output only the rewritten text with no preamble or commentary.

## Review loop

@C:/Projects/yaaadabi/protocol.md
@/Users/gersonkurz/development/yaaadabi/protocol.md

Loop parameters:
- Verify: `just build` && `just selftest`
- Yardstick docs: docs/ROADMAP.md, docs/release-plan-2.2.md
- Task list: GitHub issues on `gersonkurz/jucyaudio` — file each [task] finding
  as an issue, labelled P1 (fix before tagging 2.2), P2 (reachable correctness
  or user-visible defect that is not memory-unsafe) or P3 (cannot happen today,
  bounded to a logged stale-state effect, or needs a design decision first).
  An open unassigned issue is not started; assigned to @gersonkurz means work is
  underway; closed means done and committed, with a comment naming the commit.
  Filing one is not a tree change, so it needs no post-approval exemption.
  Because the tracker is outside the repo and the reviewer runs read-only, a
  response that records a [task] finding must quote the issue number, its label
  and the text as filed. The reviewer read those entries and caught defects in
  them while they were a file in the tree; quoting them back is what keeps that
  possible now that it cannot.
- Review focus: C++ lifetime/ownership/UB and audio/message-thread safety;
  cross-platform is an invariant — every change must build and behave on both
  Windows and macOS (JUCE 9), platform-specific code only in existing
  platform seams; code style pinned in CLAUDE.md (.clang-format, spdlog).
