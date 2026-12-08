# Build automation for JucyAudio project
# Cross-platform: Windows and macOS
# Requires: just (https://github.com/casey/just)

# Set shell for Windows (PowerShell)
set windows-shell := ["powershell.exe", "-NoLogo", "-Command"]

# ============================================================================
# Platform Detection
# ============================================================================

# Detect OS: "windows", "macos", or "linux"
os := os()

# Detect the target architecture.
#
# Windows: the VS Developer shell's VSCMD_ARG_TGT_ARCH comes first. just.exe may be an x64 binary
# running under emulation on ARM64 Windows (the scoop build is), and WoW64 then rewrites
# PROCESSOR_ARCHITECTURE to "AMD64", so that variable alone would silently select the x64 preset on
# an ARM64 machine. VSCMD_ARG_TGT_ARCH is immune to that rewriting, and it also lets an x64 Developer
# shell on an ARM64 host build x64 on purpose. Outside a Developer shell, PROCESSOR_ARCHITECTURE is
# the fallback, uppercase as Windows spells it.
native_arch := if os == "windows" {
    env_var_or_default("VSCMD_ARG_TGT_ARCH", env_var_or_default("PROCESSOR_ARCHITECTURE", "AMD64"))
} else {
    `uname -m`
}

# Normalize architecture names to the CMakePresets spelling: x64, x86, arm64
arch := if native_arch == "AMD64" { "x64" } else if native_arch == "x86_64" { "x64" } else if native_arch == "x64" { "x64" } else if native_arch == "x86" { "x86" } else if native_arch == "ARM64" { "arm64" } else if native_arch == "arm64" { "arm64" } else if native_arch == "aarch64" { "arm64" } else { native_arch }

# Default build type
default_build_type := "Release"

# Get version from CMakeLists.txt. On Windows this backtick runs in powershell.exe, so it is a
# PowerShell expression: piping native grep output through a PowerShell pipeline re-wraps the text
# at the host's console width, and with no console attached (an IDE task, a CI step) the version came
# out as fourteen two-character lines, which broke every recipe that puts {{version}} on a command line.
version := if os == "windows" {
    `(Select-String -Path CMakeLists.txt -Pattern 'project\(jucyaudio VERSION ([0-9]+\.[0-9]+\.[0-9]+)').Matches[0].Groups[1].Value`
} else {
    `grep "project(jucyaudio VERSION" CMakeLists.txt | grep -o "[0-9]*\.[0-9]*\.[0-9]*"`
}

# CPU count for parallel builds
cpu_count := if os == "windows" {
    env_var_or_default("NUMBER_OF_PROCESSORS", "8")
} else {
    `sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8`
}

# ============================================================================
# Common Build Commands
# ============================================================================

# Default: show help
default:
    @just --list

# Configure using CMake presets (useful for IDE integration)
[windows]
configure preset="x64-release":
    cmake --preset {{preset}}

[unix]
configure:
    cmake -B build -DCMAKE_BUILD_TYPE=Release

# Build with specified configuration
build config=default_build_type:
    @just _build-{{os}} {{config}} {{arch}}

# Build debug configuration
debug:
    @just build Debug

# Build release configuration
release:
    @just build Release

# Build in offline mode (airplane-safe - requires prior online build)
build-offline config=default_build_type:
    @just _build-offline-{{os}} {{config}} {{arch}}

# Clean and rebuild
rebuild config=default_build_type:
    @just clean
    @just build {{config}}

# Clean build directories (all build-*/install-* trees, incl. the CMakePresets dirs)
[windows]
clean:
    Get-ChildItem -Path . -Directory -Filter 'build*' -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force
    Get-ChildItem -Path . -Directory -Filter 'install*' -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force
    if (Test-Path releases) { Remove-Item -Recurse -Force releases }

[unix]
clean:
    rm -rf build build-* install-* releases

# ============================================================================
# Windows-Specific Build Commands
# ============================================================================

# Build via the CMakePresets (build-<arch>-<config>), so just, Visual Studio, and
# `just package-<arch>` all share one configured tree. Presets pin VS 2026 and exist for
# x64, x86 and arm64 (debug/release). `just build` picks the Developer shell's target
# architecture (see native_arch above); build-x64/build-x86/build-arm64 pick one explicitly.
[windows]
_build-windows config arch_target:
    cmake --preset {{arch_target}}-{{lowercase(config)}}
    cmake --build build-{{arch_target}}-{{lowercase(config)}} --config {{config}} --parallel {{cpu_count}}
    Write-Host "Build complete: build-{{arch_target}}-{{lowercase(config)}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe"

[windows]
_build-offline-windows config arch_target:
    cmake --preset {{arch_target}}-{{lowercase(config)}} -DJUCYAUDIO_OFFLINE_BUILD=ON
    cmake --build build-{{arch_target}}-{{lowercase(config)}} --config {{config}} --parallel {{cpu_count}}
    Write-Host "Offline build complete: build-{{arch_target}}-{{lowercase(config)}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe"

[windows]
build-x64 config=default_build_type:
    @just _build-windows {{config}} x64

[windows]
build-x86 config=default_build_type:
    @just _build-windows {{config}} x86

# Native Windows on ARM. Any VS 2026 host with the ARM64 build tools can produce it; the
# self test and the MSI have so far only been exercised on an ARM64 host.
[windows]
build-arm64 config=default_build_type:
    @just _build-windows {{config}} arm64

[windows]
build-all config="Release":
    Write-Host "Building all Windows architectures..."
    just build-x64 {{config}}
    just build-x86 {{config}}
    just build-arm64 {{config}}
    Write-Host "All builds complete!"

# Run the application (Windows)
[windows]
run config=default_build_type:
    just build {{config}}
    & "build-{{arch}}-{{lowercase(config)}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe"

# Headless scan self test (Windows). Runs against a throwaway config root under the build
# directory, never the real library. Exit code is the result; details land in selftest-results.txt.
# Second parameter: which of the ten suites to run, by name and separated by commas, e.g.
# `just selftest Release timeline,migration`. Empty runs all. The names are scan, mixrecovery, backup,
# migration, timeline, foldercache, transaction, audioformat, wsorder, bpmskip; a name that is none of
# these fails the run. The parameter is exported as the environment variable the application reads and
# never written into a recipe line, so the shell does not get to interpret it.
[windows]
selftest config=default_build_type $JUCYAUDIO_SELFTEST_SUITES="":
    just build {{config}}
    just _selftest-run-windows build-{{arch}}-{{lowercase(config)}} {{config}}

# The self test under AddressSanitizer (Windows x64), in a build tree of its own, build-x64-asan: the
# whole tree, dependencies included, compiled with /fsanitize=address. A report stops the process with
# a non-zero exit code and is written next to the results as asan.<pid>, because a GUI-subsystem
# process has no stderr to print it on. The first build compiles everything again.
# The log path is in double quotes because the option parser splits at a colon, and a Windows path has
# one. Double, because a path can hold an apostrophe and cannot hold a double quote.
# The parameter selects suites as it does for `just selftest`; empty runs all.
[windows]
selftest-asan $JUCYAUDIO_SELFTEST_SUITES="":
    cmake --preset x64-asan
    cmake --build build-x64-asan --config RelWithDebInfo --parallel {{cpu_count}}
    $env:ASAN_OPTIONS = 'log_path="' + (Join-Path (Get-Location).Path "build-x64-asan/selftest-root/asan") + '"'; just _selftest-run-windows build-x64-asan RelWithDebInfo

# What a release has to pass on Windows, in one run (#165): a fresh configure, the self test, the
# same two under AddressSanitizer (x64 only), and the installer build, which builds, installs into
# install-<arch>-release and makes the MSI.
#
# - The configure is fresh (cmake --fresh): the cache of this architecture's release tree, and of the
#   AddressSanitizer tree, is discarded, so an option somebody set in it by hand is not what gets
#   tested and packaged. The downloaded dependencies and the other build trees stay.
# - The installer is a rehearsal. It goes to build-<arch>-release/release-check and leaves releases/
#   alone; `just publish` is what makes the installer to ship.
# - It stops at the first step that fails, and the last line it prints itself is either
#   "release-check: PASSED ..." or "release-check: FAILED at '<step>' with exit code <n>".
[windows]
release-check:
    if ("{{arch}}" -ne "x64" -and "{{arch}}" -ne "arm64") { Write-Host "release-check: FAILED at 'target architecture' with exit code 2 - releases are built for x64 and arm64, and this shell targets {{arch}}"; exit 2 };     $steps = @(@("fresh configure", { cmake --preset {{arch}}-release --fresh }), @("self test", { just selftest Release }));     if ("{{arch}}" -eq "x64") { $steps += ,@("AddressSanitizer fresh configure", { cmake --preset x64-asan --fresh }); $steps += ,@("AddressSanitizer self test", { just selftest-asan }) };     $steps += ,@("installer", { just _package-windows {{arch}} build-{{arch}}-release/release-check });     foreach ($step in $steps) { Write-Host "release-check: $($step[0])"; & $step[1]; if ($LASTEXITCODE -ne 0) { Write-Host "release-check: FAILED at '$($step[0])' with exit code $LASTEXITCODE"; exit $LASTEXITCODE } };     $sanitizer = if ("{{arch}}" -eq "x64") { "AddressSanitizer self test passed" } else { "AddressSanitizer self test skipped (x64 only)" };     Write-Host "release-check: PASSED for {{arch}} - self test passed, $sanitizer, installer built: build-{{arch}}-release/release-check/jucyaudio-{{version}}-{{arch}}.msi"

# Runs the built self test of one build tree against throwaway config and library roots under it.
# The config root's name ends in an e with an acute accent, made with [char]0xE9 rather than written
# here, so every suite starts from a directory whose name is not ASCII but is in the ANSI code page
# (#213). Each line runs in a shell of its own, so each line that needs the name makes it.
[windows]
_selftest-run-windows tree config:
    $conf = "{{tree}}/selftest-config-" + [char]0xE9; if (Test-Path $conf) { Remove-Item -Recurse -Force $conf }
    $conf = "{{tree}}/selftest-config-" + [char]0xE9; New-Item -ItemType Directory -Force -Path $conf | Out-Null
    if (Test-Path "{{tree}}/selftest-root") { Remove-Item -Recurse -Force "{{tree}}/selftest-root" }
    New-Item -ItemType Directory -Force -Path "{{tree}}/selftest-root" | Out-Null
    $env:JUCYAUDIO_CONFIG = (Resolve-Path ("{{tree}}/selftest-config-" + [char]0xE9)).Path; $env:JUCYAUDIO_SELFTEST_ROOT = (Resolve-Path "{{tree}}/selftest-root").Path; $p = Start-Process -FilePath "{{tree}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe" -ArgumentList "--selftest-scan" -Wait -PassThru; Get-Content "{{tree}}/selftest-root/*-results.txt"; Get-ChildItem "{{tree}}/selftest-root" -Filter "asan.*" | ForEach-Object { Write-Host "AddressSanitizer report: $($_.FullName)"; Get-Content $_.FullName }; if ($p.ExitCode -ne 0) { Write-Host "SELF TEST FAILED"; exit $p.ExitCode }; Write-Host "Self test passed."

# Record recovery data for every mix that has none, and write each a playlist (Windows).
# One-off: recomputes every mix's stored total_length. Mixes that are already correct are left
# untouched, so a second run reports nothing to do and is how you verify the first.
# Runs against the real library, and takes a confirmed backup first like backup-mixes.
[windows]
repair-mix-durations config=default_build_type:
    just build {{config}}
    $p = Start-Process -FilePath "build-{{arch}}-{{lowercase(config)}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe" -ArgumentList "--repair-mix-durations" -Wait -PassThru; $root = if ($env:JUCYAUDIO_CONFIG) { $env:JUCYAUDIO_CONFIG } else { Join-Path $env:LOCALAPPDATA "jucyaudio" }; Get-Content (Join-Path $root "mix-duration-repair.txt"); if ($p.ExitCode -ne 0) { Write-Host "REPAIR FAILED"; exit $p.ExitCode }; Write-Host "Repair complete."

# One-off: records what survives of the mixes that lost rows before recovery data existed, marked
# as partial. Those mixes are refused by backup-mixes, by design - so they are the only mixes with
# no record at all, and their missing tracks are in no surviving backup. A partial record never
# replaces a whole one.
[windows]
backup-damaged-mixes config=default_build_type:
    just build {{config}}
    $p = Start-Process -FilePath "build-{{arch}}-{{lowercase(config)}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe" -ArgumentList "--export-mix-recovery-partial" -Wait -PassThru; $root = if ($env:JUCYAUDIO_CONFIG) { $env:JUCYAUDIO_CONFIG } else { Join-Path $env:LOCALAPPDATA "jucyaudio" }; Get-Content (Join-Path $root "backfill-results.txt"); if ($p.ExitCode -ne 0) { Write-Host "BACKFILL FAILED"; exit $p.ExitCode }; Write-Host "Backfill complete."

# Runs against the real library. Takes a confirmed backup first and refuses to start without one.
# Playlists land in %LOCALAPPDATA%\jucyaudio\MixBackups (or under JUCYAUDIO_CONFIG if set).
[windows]
backup-mixes config=default_build_type:
    just build {{config}}
    $p = Start-Process -FilePath "build-{{arch}}-{{lowercase(config)}}/jucyaudio_artefacts/{{config}}/JucyAudio.exe" -ArgumentList "--export-mix-recovery" -Wait -PassThru; $root = if ($env:JUCYAUDIO_CONFIG) { $env:JUCYAUDIO_CONFIG } else { Join-Path $env:LOCALAPPDATA "jucyaudio" }; Get-Content (Join-Path $root "backfill-results.txt"); if ($p.ExitCode -ne 0) { Write-Host "BACKFILL FAILED"; exit $p.ExitCode }; Write-Host "Backfill complete."

# ============================================================================
# macOS-Specific Build Commands
# ============================================================================

[macos]
_build-macos config arch_target:
    cmake -B build-{{arch_target}} -DCMAKE_BUILD_TYPE={{config}} -DCMAKE_OSX_ARCHITECTURES={{arch_target}}
    cmake --build build-{{arch_target}} -j{{cpu_count}}
    @echo "Build complete: build-{{arch_target}}/jucyaudio_artefacts/{{config}}/JucyAudio.app"

[macos]
_build-offline-macos config arch_target:
    cmake -B build-{{arch_target}} -DCMAKE_BUILD_TYPE={{config}} -DCMAKE_OSX_ARCHITECTURES={{arch_target}} -DJUCYAUDIO_OFFLINE_BUILD=ON
    cmake --build build-{{arch_target}} -j{{cpu_count}}
    @echo "Offline build complete: build-{{arch_target}}/{{arch_target}}-{{config}}/"

[macos]
build-arm64 config=default_build_type:
    @just _build-macos {{config}} arm64

[macos]
build-x64 config=default_build_type:
    @just _build-macos {{config}} x86_64

[macos]
build-universal config=default_build_type:
    cmake -B build-universal -DCMAKE_BUILD_TYPE={{config}} -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"
    cmake --build build-universal -j{{cpu_count}}
    @echo "Universal build complete!"

[macos]
build-all config="Release":
    @echo "Building all macOS architectures..."
    @just build-arm64 {{config}}
    @just build-x64 {{config}}
    @echo "All builds complete!"

# Run the application (macOS)
[macos]
run config=default_build_type:
    @just build {{config}}
    ./build-{{arch}}/jucyaudio_artefacts/{{config}}/JucyAudio.app/Contents/MacOS/JucyAudio

# Headless scan self test (macOS). Runs against a throwaway config root under the build
# directory, never the real library. Exit code is the result; details land in selftest-results.txt.
# Second parameter: as for the Windows recipe - suite names separated by commas, empty for all, exported
# as JUCYAUDIO_SELFTEST_SUITES.
[macos]
selftest config=default_build_type $JUCYAUDIO_SELFTEST_SUITES="":
    just build {{config}}
    just _selftest-run-macos build-{{arch}} {{config}}

# The self test under ThreadSanitizer (macOS), in a build tree of its own, build-<arch>-tsan: the whole
# tree, dependencies included, built with -fsanitize=thread (RelWithDebInfo). A race report makes the
# process exit with 66 when it ends, and the report is printed from build-<arch>-tsan/tsan.<pid>. The
# first build compiles everything again. The parameter selects suites as it does for `just selftest`.
[macos]
selftest-tsan $JUCYAUDIO_SELFTEST_SUITES="":
    just _selftest-sanitizer-macos thread tsan

# The self test under AddressSanitizer (macOS), in build-<arch>-asan, as selftest-tsan. A report stops
# the process with a non-zero exit code and is printed from build-<arch>-asan/asan.<pid>. Leak detection
# is not available on macOS arm64.
[macos]
selftest-asan $JUCYAUDIO_SELFTEST_SUITES="":
    just _selftest-sanitizer-macos address asan

[macos]
_selftest-sanitizer-macos sanitizer short fresh="":
    cmake -B build-{{arch}}-{{short}} {{fresh}} -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_OSX_ARCHITECTURES={{native_arch}} -DJUCYAUDIO_SANITIZER={{sanitizer}}
    cmake --build build-{{arch}}-{{short}} -j{{cpu_count}}
    just _selftest-run-macos build-{{arch}}-{{short}} RelWithDebInfo

# Runs the built app's self test in a tree. The sanitizers write their reports next to the self-test
# root rather than into it: the root has to be empty when the self test starts, and the scan suite reads it.
# abort_on_error=0: on macOS the sanitizers abort by default, which leaves a crash report and dialog for
# every finding; with it a report ends the process with an exit code instead. The log path is quoted inside
# the options, which split at spaces, commas and colons, so that a checkout path with any of them works.
[macos]
_selftest-run-macos tree config:
    #!/usr/bin/env bash
    set -euo pipefail
    # A config root whose name is not ASCII, as on Windows (#213).
    conf="$PWD/{{tree}}/selftest-config-é"
    root="$PWD/{{tree}}/selftest-root"
    rm -rf "$conf" "$root" "$PWD/{{tree}}"/tsan.* "$PWD/{{tree}}"/asan.* && mkdir -p "$conf" "$root"
    code=0
    JUCYAUDIO_CONFIG="$conf" JUCYAUDIO_SELFTEST_ROOT="$root" TSAN_OPTIONS="log_path=\"$PWD/{{tree}}/tsan\":abort_on_error=0" ASAN_OPTIONS="log_path=\"$PWD/{{tree}}/asan\":abort_on_error=0" \
        ./{{tree}}/jucyaudio_artefacts/{{config}}/JucyAudio.app/Contents/MacOS/JucyAudio --selftest-scan || code=$?
    cat "$root"/*-results.txt || true
    for report in "$PWD/{{tree}}"/tsan.* "$PWD/{{tree}}"/asan.*; do
        [ -e "$report" ] || continue
        echo "Sanitizer report: $report"
        cat "$report"
    done
    if [ "$code" -ne 0 ]; then echo "SELF TEST FAILED"; exit "$code"; fi
    echo "Self test passed."

# The release gate (macOS), as on Windows: a fresh configure, build and self test of build-<arch>, a fresh
# configure and self test of each sanitizer tree (ThreadSanitizer, AddressSanitizer), and a rehearsal
# disk image from the same build-<arch> in build-<arch>/release-check, which leaves releases/ alone. <arch>
# is the machine's own (arm64 or x86_64). All suites run, whatever JUCYAUDIO_SELFTEST_SUITES says. It
# stops at the first step that fails with "release-check: FAILED at '<step>' with exit code <n>", or ends
# with a PASSED line.
[macos]
release-check:
    #!/usr/bin/env bash
    set -uo pipefail
    export JUCYAUDIO_SELFTEST_SUITES=""
    tree="build-{{native_arch}}"
    step() {
        local name="$1"; shift
        echo "release-check: $name"
        "$@"
        local rc=$?
        if [ "$rc" -ne 0 ]; then echo "release-check: FAILED at '$name' with exit code $rc"; exit "$rc"; fi
    }
    step "fresh configure" cmake -B "$tree" --fresh -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES={{native_arch}}
    step "build" just _build-macos Release {{native_arch}}
    step "self test" just _selftest-run-macos "$tree" Release
    step "ThreadSanitizer fresh configure and self test" just _selftest-sanitizer-macos thread tsan --fresh
    step "AddressSanitizer fresh configure and self test" just _selftest-sanitizer-macos address asan --fresh
    rm -rf "$tree/release-check"
    step "disk image" just _package-macos {{native_arch}} Release "$tree/release-check"
    dmg=$(ls "$tree"/release-check/*.dmg 2>/dev/null | head -1)
    if [ -z "$dmg" ]; then echo "release-check: FAILED at 'disk image' with exit code 1 - no .dmg in $tree/release-check"; exit 1; fi
    echo "release-check: PASSED for {{native_arch}} - self test, ThreadSanitizer and AddressSanitizer self tests passed, disk image built: $dmg"

# Record recovery data for every mix that has none, and write each a playlist (macOS).
[macos]
backup-mixes config=default_build_type:
    #!/usr/bin/env bash
    set -euo pipefail
    just build {{config}}
    root="${JUCYAUDIO_CONFIG:-$HOME/Library/Application Support/jucyaudio}"
    code=0
    ./build-{{arch}}/jucyaudio_artefacts/{{config}}/JucyAudio.app/Contents/MacOS/JucyAudio --export-mix-recovery || code=$?
    cat "$root/backfill-results.txt"
    if [ "$code" -ne 0 ]; then echo "BACKFILL FAILED"; exit "$code"; fi
    echo "Backfill complete."

# ============================================================================
# Package Commands - Windows
# ============================================================================

# Build one architecture's MSI installer: configure + build + install (the cmake
# install step stages a self-contained payload incl. the app-local MSVC runtime
# for that architecture into install-<arch>-release\bin; that directory is removed
# first, because MSIS packages everything in it and cmake --install only adds and
# overwrites, so a file dropped from the install rules would stay), then MSIS turns
# setup\jucyaudio-<arch>.msis into a standalone .msi. Requires msis.exe on PATH
# (https://github.com/gersonkurz/msis) and WiX (msis /SETUP-WIX). One MSI per
# architecture, x64 and arm64; there is no combined bundle. Both .msis scripts share
# one UPGRADE_CODE, so an installed x64 build and an installed arm64 build are the
# same product to Windows Installer.
[windows]
_package-windows arch_target outdir="releases":
    cmake --preset {{arch_target}}-release
    cmake --build build-{{arch_target}}-release --config Release
    if (Test-Path "install-{{arch_target}}-release") { Remove-Item -Recurse -Force -ErrorAction Stop "install-{{arch_target}}-release" }
    cmake --install build-{{arch_target}}-release --config Release
    if (-not (Test-Path "{{outdir}}")) { New-Item -ItemType Directory -Force -Path "{{outdir}}" | Out-Null }
    Write-Host "Creating MSI installer ({{arch_target}})..."
    Push-Location setup; msis /BUILD /STANDALONE /SET:PRODUCT_VERSION={{version}} jucyaudio-{{arch_target}}.msis; $rc = $LASTEXITCODE; Pop-Location; if ($rc -ne 0) { Write-Host "MSI BUILD FAILED"; exit $rc }
    Move-Item -Force "setup/jucyaudio-{{version}}-{{arch_target}}.msi" "{{outdir}}/"
    Write-Host "Installer created: {{outdir}}/jucyaudio-{{version}}-{{arch_target}}.msi"

[windows]
package-x64:
    @just _package-windows x64

[windows]
package-arm64:
    @just _package-windows arm64

# Default Windows package: the MSI for the Developer shell's target architecture
# (x64 in an x64 shell, arm64 in an ARM64 Native Tools shell).
[windows]
package:
    @just _package-windows {{arch}}

# ============================================================================
# Package Commands - macOS
# ============================================================================

[macos]
_package-macos arch_target config="Release" outdir="releases":
    @just _build-macos {{config}} {{arch_target}}
    @just _bundle-licenses-macos {{arch_target}} {{config}}
    cd build-{{arch_target}} && cpack -G DragNDrop
    @mkdir -p "{{outdir}}"
    @mv build-{{arch_target}}/*.dmg "{{outdir}}/" 2>/dev/null || true
    @echo "Package created in {{outdir}}/"

[macos]
_package-offline-macos arch_target config="Release":
    @just _build-offline-macos {{config}} {{arch_target}}
    @just _bundle-licenses-macos {{arch_target}} {{config}}
    cd build-{{arch_target}} && cpack -G DragNDrop
    @mkdir -p releases
    @mv build-{{arch_target}}/*.dmg releases/ 2>/dev/null || true
    @echo "Package created in releases/ (offline mode)"

[macos]
_bundle-licenses-macos arch_target config:
    #!/usr/bin/env bash
    app_path="build-{{arch_target}}/jucyaudio_artefacts/{{config}}/JucyAudio.app/Contents/Resources"
    if [ -d "$app_path" ]; then
        mkdir -p "$app_path/licenses"
        cp -f LICENSE THIRD_PARTY_NOTICES.txt "$app_path/licenses/"
        cp -R licenses/* "$app_path/licenses/" 2>/dev/null || true
        echo "Licenses bundled into app"
    fi

[macos]
package-arm64:
    @just _package-macos arm64 Release

[macos]
package-x64:
    @just _package-macos x86_64 Release

[macos]
package-arm64-offline:
    @just _package-offline-macos arm64 Release

[macos]
package-x64-offline:
    @just _package-offline-macos x86_64 Release

# ============================================================================
# Publish Commands
# ============================================================================

# Publish the Windows release with a checksum: the MSI for this Developer shell's
# target architecture. Run it in an x64 shell for the x64 MSI and in an ARM64 Native
# Tools shell for the arm64 MSI; each run starts releases\ over.
[windows]
publish:
    Write-Host "========================================"
    Write-Host "JucyAudio Release Build - Windows ({{arch}})"
    Write-Host "Version: {{version}}"
    Write-Host "========================================"
    Write-Host ""
    if (Test-Path releases) { Remove-Item -Recurse -Force releases }
    New-Item -ItemType Directory -Path releases | Out-Null
    just package
    Write-Host ""
    Write-Host "Generating checksums..."
    Push-Location releases; \
    Get-ChildItem *.msi | ForEach-Object { \
        $hash = (Get-FileHash $_.Name -Algorithm SHA256).Hash.ToLower(); \
        "$hash  $($_.Name)" \
    } | Out-File -FilePath checksums.txt -Encoding ASCII; \
    Pop-Location
    Write-Host ""
    Write-Host "Release artifacts in releases\:"
    Get-ChildItem releases\*.msi | ForEach-Object { Write-Host $_.Name }
    Write-Host ""
    Write-Host "Checksums:"
    Get-Content releases\checksums.txt
    Write-Host ""
    Write-Host "========================================"
    Write-Host "JucyAudio Windows Release Complete!"
    Write-Host "========================================"

[macos]
publish:
    #!/usr/bin/env bash
    echo "========================================"
    echo "JucyAudio Release Build - macOS"
    echo "Version: {{version}}"
    echo "========================================"
    echo ""
    rm -rf releases
    mkdir -p releases
    echo ""
    echo "[1/2] Building ARM64 (Apple Silicon)..."
    just package-arm64
    echo ""
    echo "[2/2] Building x64 (Intel)..."
    just package-x64
    echo ""
    echo "========================================"
    echo "Generating checksums..."
    cd releases && shasum -a 256 *.dmg > checksums.txt
    echo ""
    echo "Release artifacts in releases/:"
    ls -lh releases/*.dmg
    echo ""
    echo "Checksums:"
    cat releases/checksums.txt
    echo ""
    echo "========================================"
    echo "JucyAudio macOS Release Complete!"
    echo "========================================"

# Publish all releases for current platform (offline/airplane mode)
[macos]
publish-offline:
    #!/usr/bin/env bash
    echo "========================================"
    echo "JucyAudio Release Build - macOS (OFFLINE)"
    echo "Version: {{version}}"
    echo "========================================"
    echo ""
    rm -rf releases
    mkdir -p releases
    echo ""
    echo "[1/2] Building ARM64 (Apple Silicon)..."
    just package-arm64-offline
    echo ""
    echo "[2/2] Building x64 (Intel)..."
    just package-x64-offline
    echo ""
    echo "========================================"
    echo "Generating checksums..."
    cd releases && shasum -a 256 *.dmg > checksums.txt
    echo ""
    echo "Release artifacts in releases/:"
    ls -lh releases/*.dmg
    echo ""
    echo "Checksums:"
    cat releases/checksums.txt
    echo ""
    echo "========================================"
    echo "JucyAudio macOS Release Complete! (offline)"
    echo "========================================"

# ============================================================================
# Information Commands
# ============================================================================

# Show build information
[windows]
info:
    @Write-Host "JucyAudio Build Information`n============================`nOS: {{os}}`nArchitecture: {{arch}}`nVersion: {{version}}`nCPU cores: {{cpu_count}}`nDefault build type: {{default_build_type}}"

[unix]
info:
    @echo "JucyAudio Build Information"
    @echo "============================"
    @echo "OS: {{os}}"
    @echo "Architecture: {{arch}}"
    @echo "Version: {{version}}"
    @echo "CPU cores: {{cpu_count}}"
    @echo "Default build type: {{default_build_type}}"

# Exit-status checks for scripts/refcountd. Not part of `just selftest`, which is the C++ binary -
# this is the companion Python tool, and it has its own checks because its exit status is what a
# script reads. Needs uv on PATH; no network, no build.
test-refcountd:
    uv run --project scripts/refcountd python scripts/refcountd/test_refcountd.py

# List available recipes
help:
    @just --list
