cmake_minimum_required(VERSION 3.28)
project(jucyaudio VERSION 2.3.0)

# On Apple, JUCE compiles its modules as Objective-C++ (.mm) sources inside the
# jucyaudio target. Enable OBJC/OBJCXX so CMake classifies those sources as
# OBJCXX/OBJC instead of CXX. This is what makes the precompiled-header guard
# "$<$<COMPILE_LANGUAGE:CXX>:pch.h>" correctly exclude .mm files; otherwise the
# C++ PCH (Objective-C disabled) is force-included into Objective-C++ compiles,
# producing "Objective-C was disabled in precompiled file ... but is currently enabled".
if(APPLE)
    enable_language(OBJC)
    enable_language(OBJCXX)
endif()

# Enable export of compile commands for IDEs
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Add custom CMake modules (for custom Find*.cmake files)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# ============================================================================
# Build Configuration
# ============================================================================

# Enable debug info in Release builds for better debugging while maintaining performance
if(MSVC)
    # Visual Studio: Add debug info to Release builds
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /Zi")
    # /DEBUG turns off the linker's /OPT:REF and /OPT:ICF unless they are asked for explicitly, which
    # left unreferenced functions and duplicate COMDATs in the release binary (#99).
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} /DEBUG /OPT:REF /OPT:ICF")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "/O2 /Zi /DNDEBUG")
    set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "/DEBUG")
elseif(APPLE)
    # ThinLTO for every language the app is built from (#157): C (sqlite3.c, LAME, projectM's C parts),
    # C++, and Objective-C/C++ (the JUCE modules), not only C++. These variables are global, so the
    # fetched dependencies pick them up too. The linker flags make each link run the LTO step for
    # bitcode from all of them, the app and libprojectM-4.dylib alike.
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG -flto=thin")
    foreach(lang C OBJC OBJCXX)
        string(APPEND CMAKE_${lang}_FLAGS_RELEASE " -flto=thin")
    endforeach()
    string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " -flto=thin")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS_RELEASE " -flto=thin")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g -DNDEBUG")
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g")
else()
    # Linux: optimized builds; RelWithDebInfo and Debug carry debug info
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG -flto")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g -DNDEBUG")
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g")
endif()

# Set default build type to RelWithDebInfo if not specified
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "Setting build type to 'RelWithDebInfo' as none was specified.")
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Choose the type of build.")
  # Set the possible values of build type for cmake-gui
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

# C++20 requirement
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ============================================================================
# Architecture Detection and Output Directories
# ============================================================================

# Architecture detection for output directories and the package name. On Windows the label comes
# from the generator platform (the -A argument / the preset's architecture), because pointer size
# cannot tell x64 from ARM64: both are 64-bit, and an ARM64 tree used to write into x64-Release and
# package as Windows-x64. The names match the CMakePresets (x64, x86, arm64).
if(APPLE)
    if(CMAKE_OSX_ARCHITECTURES)
        string(REPLACE ";" "_" ARCH_DIR "${CMAKE_OSX_ARCHITECTURES}")
    else()
        set(ARCH_DIR "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
elseif(WIN32 AND CMAKE_GENERATOR_PLATFORM)
    string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _generator_platform)
    if(_generator_platform STREQUAL "win32")
        set(ARCH_DIR "x86")
    else()
        set(ARCH_DIR "${_generator_platform}")
    endif()
    unset(_generator_platform)
elseif(WIN32 AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
    # A single-config generator (Ninja) has no generator platform. CMAKE_SYSTEM_PROCESSOR would be
    # wrong here too: on Windows it names the host, so an x64 build from an ARM64 Developer shell
    # would be labelled arm64. The compiler's own architecture id names the target: MSVC reports
    # x64, X86 or ARM64.
    string(TOLOWER "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}" ARCH_DIR)
elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(ARCH_DIR "x64")
else()
    set(ARCH_DIR "x86")
endif()

# Set output directories based on architecture and configuration
if(CMAKE_CONFIGURATION_TYPES)
    # Multi-config generator (Xcode, Visual Studio)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${ARCH_DIR}-$<CONFIG>")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${ARCH_DIR}-$<CONFIG>")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${ARCH_DIR}-$<CONFIG>")
else()
    # Single-config generator (Unix Makefiles, Ninja)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${ARCH_DIR}-${CMAKE_BUILD_TYPE}")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${ARCH_DIR}-${CMAKE_BUILD_TYPE}")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${ARCH_DIR}-${CMAKE_BUILD_TYPE}")
endif()

# Find or fetch JUCE
include(FetchContent)

# Offline build support: Set FETCHCONTENT_UPDATES_DISCONNECTED to prevent git fetch attempts
# This allows builds to work in airplane mode if dependencies were previously downloaded
# Set via: cmake -DFETCHCONTENT_UPDATES_DISCONNECTED=ON ...
# Or: export FETCHCONTENT_UPDATES_DISCONNECTED=ON before running cmake
if(DEFINED ENV{JUCYAUDIO_OFFLINE_BUILD} OR JUCYAUDIO_OFFLINE_BUILD)
    message(STATUS "Offline build mode enabled - FetchContent will not attempt updates")
    set(FETCHCONTENT_UPDATES_DISCONNECTED ON)
    set(FETCHCONTENT_FULLY_DISCONNECTED ON)
endif()

# Refcount debugging: makes every navigation-node retain and release log where it came from, which is
# what scripts/refcountd reads. Off by default because it writes a line per call and a session
# produces a great many.
#
# It has to be a switch rather than a thing you can only get by editing a header, because manual
# retain/release is one of the few things here with no compiler or test to catch a mistake - see the
# navigation node section of CLAUDE.md - and a debugging aid nobody can turn on is one nobody uses.
# It had rotted for exactly that reason: six call sites had drifted away from the macro, so defining
# this did not build at all until 2026-09-15.
#
#   cmake --preset x64-release -DJUCYAUDIO_REFCOUNT_DEBUGGING=ON
option(JUCYAUDIO_REFCOUNT_DEBUGGING "Log every navigation-node retain/release, for scripts/refcountd" OFF)

# A sanitizer build of the whole tree, for running the self test under it (#165): `just selftest-asan`.
# Empty (the default) changes nothing. Set here, before the dependencies are declared, so that they are
# compiled with it too: MSVC refuses to link objects built with /fsanitize=address against C++ static
# libraries built without it (LNK2038, the annotate_vector and annotate_string mismatches).
#   address - MSVC (x64) and clang
#   thread  - clang only
set(JUCYAUDIO_SANITIZER "" CACHE STRING "Build everything with a sanitizer: address or thread")
set_property(CACHE JUCYAUDIO_SANITIZER PROPERTY STRINGS "" "address" "thread")
if(JUCYAUDIO_SANITIZER)
    if(NOT JUCYAUDIO_SANITIZER MATCHES "^(address|thread)$")
        message(FATAL_ERROR "JUCYAUDIO_SANITIZER is '${JUCYAUDIO_SANITIZER}'; it must be address or thread.")
    endif()
    message(STATUS "Sanitizer build: ${JUCYAUDIO_SANITIZER}")
    if(MSVC)
        if(NOT JUCYAUDIO_SANITIZER STREQUAL "address")
            message(FATAL_ERROR "MSVC has no ${JUCYAUDIO_SANITIZER} sanitizer; only address.")
        endif()
        add_compile_options(/fsanitize=address)
        # Unoptimized. With /O2 the compiler reads the storage of an empty std::optional before it has
        # tested has_value() - harmless, the result is discarded - and the standard library, which
        # poisons that storage under AddressSanitizer, reports it as use-after-poison: the self test
        # stopped in SqliteAlbumManager::findOrCreateAlbum, on a ternary of std::nullopt and an optional.
        # The preset builds RelWithDebInfo, so those are the flags changed.
        foreach(flags CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_RELWITHDEBINFO)
            string(REGEX REPLACE "/O[12x]" "/Od" ${flags} "${${flags}}")
            string(REGEX REPLACE "/Ob[0-9]" "" ${flags} "${${flags}}")
        endforeach()
        # RelWithDebInfo and nothing else. AddressSanitizer does not go with /RTC1, which a Debug
        # configuration compiles with, and a Visual Studio tree holds every configuration it is not told
        # to leave out; the x64-asan preset leaves the others out.
        if(CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_CONFIGURATION_TYPES STREQUAL "RelWithDebInfo")
            message(FATAL_ERROR "An AddressSanitizer tree must be configured with -DCMAKE_CONFIGURATION_TYPES=RelWithDebInfo "
                                "(the x64-asan preset does); it has '${CMAKE_CONFIGURATION_TYPES}'.")
        endif()
        # Nor with incremental linking, which RelWithDebInfo asks for by default: for the application and
        # for the DLLs built with it (projectM, GLEW).
        foreach(flags CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO CMAKE_MODULE_LINKER_FLAGS_RELWITHDEBINFO)
            string(REGEX REPLACE "/INCREMENTAL(:YES|:NO)?" "" ${flags} "${${flags}}")
            set(${flags} "${${flags}} /INCREMENTAL:NO")
        endforeach()
    else()
        add_compile_options(-fsanitize=${JUCYAUDIO_SANITIZER} -fno-omit-frame-pointer)
        add_link_options(-fsanitize=${JUCYAUDIO_SANITIZER})
    endif()
endif()

FetchContent_Declare(
    JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 9.0.7
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add nlohmann/json
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add tabulate for pretty table printing
FetchContent_Declare(
    tabulate
    GIT_REPOSITORY https://github.com/p-ranav/tabulate.git
    GIT_TAG v1.5
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add spdlog with std::format support
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.17.0
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Configure spdlog to use std::format and build as compiled static library
set(SPDLOG_USE_STD_FORMAT ON CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(SPDLOG_ENABLE_PCH ON CACHE BOOL "" FORCE)
set(SPDLOG_WCHAR_SUPPORT OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

# Add tomlplusplus for configuration file parsing
FetchContent_Declare(
    tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG v3.5.1
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add taglib for ID3 tag reading
FetchContent_Declare(
    taglib
    GIT_REPOSITORY https://github.com/taglib/taglib.git
    GIT_TAG v2.3.2
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add SoundTouch for BPM detection
FetchContent_Declare(
    soundtouch
    GIT_REPOSITORY https://codeberg.org/soundtouch/soundtouch.git
    GIT_TAG 2.4.1
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add LAME for MP3 encoding (properly-scoped CMake wrapper)
FetchContent_Declare(
    lame
    GIT_REPOSITORY https://github.com/gersonkurz/lamers-paradise.git
    GIT_TAG main
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add GLEW for OpenGL extension loading (required by projectM on Windows)
if(WIN32)
    FetchContent_Declare(
        glew
        GIT_REPOSITORY https://github.com/Perlmint/glew-cmake.git
        GIT_TAG glew-cmake-2.3.1
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL
    )
endif()

# Add projectM for music visualization
FetchContent_Declare(
    projectm
    GIT_REPOSITORY https://github.com/projectM-visualizer/projectm.git
    GIT_TAG v4.1.8
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Add projectM curated presets (Cream of the Crop - best of the best)
FetchContent_Declare(
    projectm_presets
    GIT_REPOSITORY https://github.com/projectM-visualizer/presets-cream-of-the-crop.git
    GIT_TAG master
    GIT_SHALLOW TRUE
    EXCLUDE_FROM_ALL
)

# Allow SoundTouch's older CMake version requirement
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)

# Configure taglib options (must be before MakeAvailable)
set(BUILD_SHARED_LIBS_SAVED ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
set(TAGLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(TAGLIB_BUILD_BINDINGS OFF CACHE BOOL "" FORCE)

# Configure SoundTouch options
set(SOUNDTOUCH_DLL OFF CACHE BOOL "" FORCE)
set(SOUNDSTRETCH OFF CACHE BOOL "" FORCE)

# Configure GLEW options (Windows only - required by projectM)
# IMPORTANT: Build as shared library so both our app and projectM DLL use the same GLEW
if(WIN32)
    set(glew-cmake_BUILD_SHARED ON CACHE BOOL "" FORCE)
    set(glew-cmake_BUILD_STATIC OFF CACHE BOOL "" FORCE)
    set(ONLY_LIBS ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(glew)
endif()

# Fetch most dependencies with static linking
FetchContent_MakeAvailable(JUCE nlohmann_json tabulate spdlog tomlplusplus taglib soundtouch lame projectm_presets)

# SoundTouch's CMake hands its MSVC flags "/O2 /fp:fast" to target_compile_definitions, where they are not
# compiler options, so an MSVC build got neither (#156). /O2 comes from the Release configuration anyway. With
# /fp:fast, BPM analysis of 118 MP3s took 32 s instead of 38 s on x64, and no stored BPM changed.
if(MSVC)
    target_compile_options(SoundTouch PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/fp:fast>)
endif()

# Configure projectM options - shared library for LGPL compliance
set(ENABLE_SDL_UI OFF CACHE BOOL "" FORCE)
set(ENABLE_PLAYLIST ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS_SAVED2 ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS ON)
FetchContent_MakeAvailable(projectm)
set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_SAVED2})

# Get SoundTouch source directory for include paths
FetchContent_GetProperties(soundtouch)
if(soundtouch_POPULATED)
    set(SOUNDTOUCH_INCLUDE_DIRS ${soundtouch_SOURCE_DIR}/include)
endif()


# Restore BUILD_SHARED_LIBS
if(DEFINED BUILD_SHARED_LIBS_SAVED)
    set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_SAVED})
else()
    unset(BUILD_SHARED_LIBS)
endif()

# Get taglib source and binary directories for include paths
FetchContent_GetProperties(taglib)
if(taglib_POPULATED)
    # Add taglib include directories
    # Include the parent directory so that #include <taglib/fileref.h> works
    # Also include taglib/ subdirectory for internal taglib headers that use relative includes
    set(TAGLIB_INCLUDE_DIRS
        ${taglib_SOURCE_DIR}
        ${taglib_SOURCE_DIR}/taglib
        ${taglib_SOURCE_DIR}/taglib/toolkit
        ${taglib_SOURCE_DIR}/taglib/mpeg
        ${taglib_SOURCE_DIR}/taglib/mpeg/id3v2
        ${taglib_BINARY_DIR}
    )
endif()

# Give TagLib a zlib on Windows, so it can read a compressed ID3v2 frame.
#
# TagLib's find_package(ZLIB) finds nothing here - there is no system zlib to find - so its config.h
# gets /* #undef HAVE_ZLIB */, zlib::isAvailable() returns false, and a compressed frame is handed
# back as an UnknownFrame whose text is empty. The scanner then copies an empty title and still
# reports the tag as read, which is silent data loss on a scan that says it succeeded (issue #58).
#
# The zlib it needs is already here. JUCE compiles a complete zlib 1.3.2 into this executable on
# Windows, as C since 9.0.1, so inflate, inflateEnd and inflateInit_ are plain external symbols in
# juce_core_zlib.obj. TagLib's decompressor uses only those three (taglib/toolkit/tzlib.cpp) - it
# never calls uncompress(), which matters, because uncompr.c is one of the two files JUCE leaves out.
# So the define below compiles TagLib's decoder and the calls resolve at the final link. Nothing is
# downloaded, nothing else is compiled, and the executable still holds exactly one zlib.
#
# Only tzlib.cpp tests HAVE_ZLIB, and config.h's "/* #undef HAVE_ZLIB */" is a comment rather than a
# real #undef, so defining it here is not overridden when that header is included.
#
# macOS does the same thing from the other side: there TagLib finds the SDK's libz and JUCE is told
# to use it too (JUCE_INCLUDE_ZLIB_CODE=0, below), so both callers share one zlib. This is that
# arrangement with the roles swapped - here JUCE owns the copy and TagLib borrows it.
if(WIN32 AND TARGET tag)
    FetchContent_GetProperties(JUCE)
    target_compile_definitions(tag PRIVATE HAVE_ZLIB)
    target_include_directories(tag PRIVATE ${juce_SOURCE_DIR}/modules/juce_core/zip/zlib)
endif()

# Get projectM source directory for library paths
FetchContent_GetProperties(projectm)
if(projectm_POPULATED)
    set(PROJECTM_SOURCE_DIR ${projectm_SOURCE_DIR})
endif()

# Get projectM community presets source directory
FetchContent_GetProperties(projectm_presets)
if(projectm_presets_POPULATED)
    set(PROJECTM_PRESETS_SOURCE_DIR ${projectm_presets_SOURCE_DIR})
endif()

# Global compile definitions
add_compile_definitions(
    SQLITE_ENABLE_FTS5
    SQLITE_ENABLE_JSON1
    SQLITE_ENABLE_STAT4
    SQLITE_DQS=0
    SQLITE_THREADSAFE=1  # Use native OS mutex (Win32 CRITICAL_SECTION / pthreads)
    SPDLOG_USE_STD_FORMAT
)

if(WIN32)
    add_compile_definitions(
        SPDLOG_COMPILED_LIB
        SPDLOG_MSVC_UTF8
        TAGLIB_STATIC
    )
endif()

# Platform-specific includes (LAME headers come from mp3lame-static target)
set(EXTERNAL_INCLUDES
    ${SOUNDTOUCH_INCLUDE_DIRS}
    ${TAGLIB_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# Create the main application
juce_add_gui_app(jucyaudio
    PRODUCT_NAME "JucyAudio"
    BUNDLE_ID "com.p-nand-q.jucyaudio"
    VERSION ${PROJECT_VERSION}
    COMPANY_NAME "P-nand-Q"
    COMPANY_COPYRIGHT "Copyright (c) 2025 P-nand-Q"
)

# Add Windows resource file for icon
if(WIN32)
    target_sources(jucyaudio PRIVATE windows_icon.rc )
endif()

# Add all source files
target_sources(jucyaudio PRIVATE
    # Config files
    Config/section.cpp
    Config/config_backend.h
    Config/toml_backend.h
    Config/section.h
    Config/typed_value.h
    Config/typed_vector_value.h
    Config/value_interface.h
    
    # Audio files
    Audio/ExportMixToWav.cpp
    Audio/AudioLibrary.h
    Audio/ExportMixImplementation.cpp
    Audio/ExportMixImplementation.h
    Audio/ExportMixToMp3.cpp
    Audio/ExportMixToMp3.h
    Audio/ExportMixToM3U.cpp
    Audio/MixRecoveryM3U.cpp
    Audio/ExportMixToM3U.h
    Audio/MixRecoveryM3U.h
    Audio/ExportMixToWav.cpp
    Audio/ExportMixToWav.h
    Audio/MixExporter.cpp
    Audio/MixExporter.h
    Audio/Includes/IMixExporter.h
    Audio/MixProjectLoader.cpp
    Audio/MixProjectLoader.h
    Audio/MixPlaybackEngine.cpp
    Audio/MixPlaybackEngine.h
    Audio/AudioVisualizerFIFO.cpp
    Audio/AudioVisualizerFIFO.h
    Audio/Equalizer.cpp
    Audio/Equalizer.h
    Audio/Reverb.cpp
    Audio/Reverb.h
    Audio/Model/EQSettings.cpp
    Audio/Model/EQSettings.h
    Audio/Model/ReverbSettings.h
    Audio/Plugins/PluginChain.cpp
    Audio/Plugins/PluginChain.h
    Audio/Plugins/MasterPluginChainPersistence.cpp
    Audio/Plugins/MasterPluginChainPersistence.h
    Audio/Plugins/PluginManagerService.cpp
    Audio/Plugins/PluginManagerService.h
    
    # Utils files
    Utils/AssortedUtils.cpp
    Utils/UiUtils.cpp
    Utils/LoggingUtils.cpp
    Utils/FilterParser.cpp
    Utils/AssortedUtils.h
    Utils/StringWriter.h
    Utils/UiUtils.h
    Utils/FilterParser.h
    
    # Database files
    Database/TrackLibrary.cpp
    Database/TrackScanner.cpp
    Database/TrackLibrary.h
    Database/TrackScanner.h
    Database/DatabaseBackupManager.cpp
    Database/DatabaseBackupManager.h
    Database/UndoManager.cpp
    Database/UndoManager.h
    
    # Background Tasks
    Database/BackgroundTasks/BpmAnalysisTask.cpp
    Database/BackgroundTasks/BpmAnalysisTask.h
    Database/BackgroundTasks/Mp3QuickCheck.cpp
    Database/BackgroundTasks/Mp3QuickCheck.h
    Database/BackgroundTasks/AudioAnalysis.cpp
    Database/BackgroundTasks/AudioAnalysis.h
    Database/BackgroundTasks/EnergyAnalyzer.cpp
    Database/BackgroundTasks/EnergyAnalyzer.h
    Database/BackgroundTasks/EnergyAnalysisTask.cpp
    Database/BackgroundTasks/EnergyAnalysisTask.h
    Database/BackgroundTasks/TransitionCalculator.cpp
    Database/BackgroundTasks/TransitionCalculator.h
    Database/BackgroundTasks/WaveformLoadingTask.cpp
    Database/BackgroundTasks/MissingFileCheckTask.cpp
    Database/BackgroundTasks/WaveformLoadingTask.h
    Database/BackgroundTasks/MissingFileCheckTask.h
    
    # Database includes
    UI/ILongRunningTask.h
    Database/Includes/Constants.h
    Database/Includes/AlbumInfo.h
    Database/Includes/DataColumn.h
    Database/Includes/FolderInfo.h
    Database/Includes/IAlbumManager.h
    Database/Includes/IEQPresetManager.h
    Database/Includes/IReverbPresetManager.h
    Database/Includes/IFolderDatabase.h
    Database/Includes/IMixManager.h
    Database/Includes/IMarkerManager.h
    Database/Includes/IMixMarkerManager.h
    Database/Includes/INavigationNode.h
    
    Database/Includes/IRefCounted.h
    Database/Includes/ITagManager.h
    Database/Includes/ITrackDatabase.h
    Database/Includes/ITrackInfoScanner.h
    Database/Includes/IWorkingSetManager.h
    Database/Includes/MixInfo.h
    Database/Includes/MixRecoveryEntry.h
    Database/Includes/ExportFolderInfo.h
    Database/Includes/TrackInfo.h
    Database/Includes/TrackMarker.h
    Database/Includes/MixMarker.h
    Database/Includes/TrackQueryArgs.h
    Database/Includes/EQPreset.h
    Database/Includes/ReverbPreset.h
    Database/Includes/MasterPluginChainEntry.h
    
    # SQLite files
    Database/Sqlite/sqlite3.c
    Database/Sqlite/sqlite3.h
    Database/Sqlite/sqlite3ext.h
    Database/Sqlite/SqliteDatabase.cpp
    Database/Sqlite/SqliteDatabase.h
    Database/Sqlite/SqliteFolderDatabase.cpp
    Database/Sqlite/SqliteFolderDatabase.h
    Database/Sqlite/SqliteMixManager.cpp
    Database/Sqlite/SqliteMixManager.h
    
    
    Database/Sqlite/SqliteMarkerManager.cpp
    Database/Sqlite/SqliteMarkerManager.h
    Database/Sqlite/SqliteMixMarkerManager.cpp
    Database/Sqlite/SqliteMixMarkerManager.h
    
    
    Database/Sqlite/SqliteStatement.cpp
    Database/Sqlite/SqliteStatement.h
    Database/Sqlite/SqliteStatementConstruction.cpp
    Database/Sqlite/SqliteStatementConstruction.h
    Database/Sqlite/SqliteTagManager.cpp
    Database/Sqlite/SqliteTagManager.h
    Database/Sqlite/SqliteTrackDatabase.cpp
    Database/Sqlite/SqliteTrackDatabase.h
    Database/Sqlite/SqliteTransaction.cpp
    Database/Sqlite/SqliteTransaction.h
    Database/Sqlite/SqliteWorkingSetManager.cpp
    Database/Sqlite/SqliteWorkingSetManager.h
    Database/Sqlite/SqliteAlbumManager.cpp
    Database/Sqlite/SqliteAlbumManager.h
    Database/Sqlite/SqliteEQPresetManager.cpp
    Database/Sqlite/SqliteEQPresetManager.h
    Database/Sqlite/SqliteReverbPresetManager.cpp
    Database/Sqlite/SqliteReverbPresetManager.h
    Database/Sqlite/SqliteMasterPluginChainManager.cpp
    Database/Sqlite/SqliteMasterPluginChainManager.h
    
    # Database Nodes
    Database/Nodes/WorkingSetsOverview.cpp
    Database/Nodes/BaseNode.cpp
    Database/Nodes/LibraryNode.cpp
    Database/Nodes/AlbumsNode.cpp
    Database/Nodes/MixesOverview.cpp
    Database/Nodes/VirtualFolderNode.cpp
    Database/Nodes/VirtualFoldersOverview.cpp
    Database/Nodes/MixNode.cpp
    Database/Nodes/RootNode.cpp
    Database/Nodes/WorkingSetNode.cpp
    Database/Nodes/ExportedRootNode.cpp
    Database/Nodes/ExportFolderNode.cpp
    Database/Nodes/ExportYearNode.cpp
    Database/Nodes/ExportMonthNode.cpp
    Database/Nodes/TypedItemsOverview.h
    Database/Nodes/TypedOverviewNode.h
    Database/Nodes/WorkingSetsOverview.h
    Database/Nodes/BaseNode.h
    Database/Nodes/LibraryNode.h
    Database/Nodes/AlbumsNode.h
    Database/Nodes/VirtualFolderNode.h
    Database/Nodes/VirtualFoldersOverview.h
    Database/Nodes/MixesOverview.h
    Database/Nodes/MixNode.h
    Database/Nodes/RootNode.h
    Database/Nodes/TypedContainerNode.h
    Database/Nodes/WorkingSetNode.h
    Database/Nodes/ExportedRootNode.h
    Database/Nodes/ExportFolderNode.h
    Database/Nodes/ExportYearNode.h
    Database/Nodes/ExportMonthNode.h
    
    # Database Scanners
    Database/Scanners/Id3TagScanner.cpp
    Database/Scanners/Id3TagScanner.h
    
    # UI files
    UI/ColumnConfiguratorDialog.cpp
    UI/DynamicColumnManager.cpp
    UI/Settings.cpp
    UI/CreateMixDialogComponent.cpp
    UI/CreateWorkingSetDialogComponent.cpp
    UI/DataViewComponent.cpp
    UI/DividerComponent.cpp
    UI/DynamicToolbarComponent.cpp
    UI/SettingsDialog.cpp
    UI/SkippedTracksDialog.cpp
    Database/Sqlite/SqliteMixSummary.cpp
    Database/Sqlite/SqliteMixTrackCodec.cpp
    Tests/MixDurationRepair.cpp
    Tests/MixRecoveryBackfill.cpp
    Tests/SelfTests.cpp
    Tests/SelfTestsScan.cpp
    Tests/SelfTestsMixRecovery.cpp
    Tests/SelfTestsTimeline.cpp
    Tests/SelfTestsDatabase.cpp
    Tests/SelfTestsWindows.cpp
    UI/JucyLookAndFeel.cpp
    UI/JucyLookAndFeel.h
    UI/TaskDialog.cpp
    UI/Main.cpp
    UI/MainComponent.cpp
    UI/MainComponentActions.cpp
    UI/MainComponentDialogs.cpp
    UI/GenreCloudComponent.cpp
    UI/MainPlaybackAndStatusComponent.cpp
    UI/TimerMultiplexer.cpp
    UI/NavigationPanelComponent.cpp
    UI/PlaybackController.cpp
    UI/EnhancedPlayerComponent.cpp
    UI/EqualizerComponent.cpp
    UI/EqualizerDialog.cpp
    UI/ReverbComponent.cpp
    UI/ReverbDialog.cpp
    UI/LibraryRootsComponent.cpp
    UI/ColumnConfiguratorDialog.h
    UI/DynamicColumnManager.h
    UI/Settings.h
    UI/CreateMixDialogComponent.h
    UI/CreateWorkingSetDialogComponent.h
    UI/DataViewComponent.h
    UI/ViewTotals.h
    UI/DividerComponent.h
    UI/DynamicToolbarComponent.h
    UI/SettingsDialog.h
    UI/SkippedTracksDialog.h
    Database/Includes/MixSummary.h
    Database/Sqlite/SqliteMixSummary.h
    Database/Sqlite/SqliteMixTrackCodec.h
    Tests/MixDurationRepair.h
    Tests/MixRecoveryBackfill.h
    Tests/SelfTests.h
    Tests/SchemaV12Fixture.h
    UI/SingletonDialog.h
    UI/TaskDialog.h
    UI/MainComponent.h
    UI/GenreCloudComponent.h
    UI/MainPlaybackAndStatusComponent.h
    UI/NavigationPanelComponent.h
    UI/PlaybackController.h
    UI/EnhancedPlayerComponent.h
    UI/EqualizerComponent.h
    UI/ReverbComponent.h
    UI/LibraryRootsComponent.h
    UI/CheckboxLookAndFeel.h
    UI/ConfirmBox.h
    UI/CheckboxLookAndFeel.cpp
    UI/ThemeManager.cpp
    UI/ThemeManager.h
    UI/ThemeBrowserDialog.cpp
    UI/ThemeBrowserDialog.h
    UI/Plugins/PluginScanDialog.cpp
    UI/Plugins/PluginScanDialog.h
    UI/Plugins/PluginChainEditor.cpp
    UI/Plugins/PluginChainEditor.h
    UI/Plugins/PluginWindow.cpp
    UI/Plugins/PluginWindow.h
    UI/MenuManager.cpp
    UI/MenuManager.h
    UI/AboutDialog.cpp
    UI/AboutDialog.h
    UI/DatabaseMaintenanceDialog.cpp
    UI/DatabaseMaintenanceDialog.h
    UI/TrackDetailsDialog.cpp
    UI/TrackDetailsDialog.h
    UI/MenuPresenter.cpp
    UI/MenuPresenter.h
    UI/MixEditorComponent.cpp
    UI/MixEditorComponent.h
    UI/MarkerRulerComponent.cpp
    UI/MarkerRulerComponent.h
    UI/MixTrackComponent.cpp
    UI/MixTrackComponent.h
    UI/TimelineComponent.cpp
    UI/TimelineComponent.h
    UI/OverlayComponent.cpp
    UI/OverlayComponent.h
    UI/TrackRenderer.cpp
    UI/TrackRenderer.h
    UI/EditWorkingSetMetaDataDialog.cpp
    UI/EditWorkingSetMetaDataDialog.h
    UI/MarkerEditDialog.cpp
    UI/MarkerEditDialog.h
    UI/NavigationTree.cpp
    UI/NavigationTree.h
    UI/EditMixMetaDataDialog.cpp
    UI/EditMixMetaDataDialog.h
    Database/Includes/WorkingSetInfo.h
    Database/Includes/LibraryRootInfo.h
    Database/Includes/ILibraryRootManager.h
    Database/Sqlite/SqliteLibraryRootManager.h
    Database/Sqlite/SqliteLibraryRootManager.cpp
    UI/SplashScreenComponent.h
    UI/SplashScreenComponent.cpp
    UI/DialogStyle.h
    UI/ExportMixDialog.h
    UI/ExportMixDialog.cpp
    UI/BatchExportDialog.h
    UI/BatchExportDialog.cpp
    UI/BatchExportProgressDialog.h
    UI/BatchExportProgressDialog.cpp
    UI/VUMeterComponent.h
    UI/VUMeterComponent.cpp
    UI/StatusBarComponent.h
    UI/StatusBarComponent.cpp
    UI/Visualizer/ProjectMComponent.h
    UI/Visualizer/ProjectMComponent.cpp
    UI/Visualizer/GlewInitializer.h
    UI/Visualizer/GlewInitializer.cpp
    Audio/Includes/ActiveExportSettings.h)

# Precompiled headers (cross-platform).
target_precompile_headers(jucyaudio PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:pch.h>"
)

# Add Windows-specific manifest
if(WIN32)
    target_sources(jucyaudio PRIVATE app.manifest)
endif()

# Add binary resources (SVG files and images)
juce_add_binary_data(jucyaudio_assets
    SOURCES
        Assets/pause.svg
        Assets/play_arrow.svg
        Assets/stop.svg
        Assets/prev.svg
        Assets/next.svg
        Assets/orange-jucyaudio-logo.jpg
        Assets/orange-jucyaudio-small.png
        Assets/mute.svg
        Assets/high-audio.svg
        Assets/low-audio.svg
        Assets/shuffle.svg
        Assets/repeat.svg
        Assets/create_working_set.svg
        Assets/create_mix.svg
        Assets/show_mix_editor.svg
        Assets/show_track_editor.svg
        Assets/export_mix.svg
        Assets/delete.svg
        Assets/remove_tracks.svg
        Assets/show_in_folder.svg
        Assets/remove_duplicates.svg
        Assets/run_bpm_analysis.svg
        Assets/show_details.svg
        Assets/edit_mix_metadata.svg
        Assets/edit_workingset_metadata.svg
        Assets/settings.svg
        Assets/scan_folders.svg
        Assets/equalizer.svg
        Assets/reverb.svg
        Assets/plugins.svg
        Assets/bypass.svg
)

# Platform-specific library linking
if(WIN32)
    target_link_libraries(jucyaudio PRIVATE
        # JUCE modules
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_core
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_gui_extra
        juce::juce_opengl

        # Binary resources
        jucyaudio_assets

        # nlohmann/json
        nlohmann_json::nlohmann_json

        # tabulate
        tabulate::tabulate

        # tomlplusplus
        tomlplusplus::tomlplusplus

        # External libraries (Windows)
        SoundTouch
        spdlog::spdlog
        tag
        mp3lame-static
        libprojectM::projectM
        libglew_shared
    )
else()
    target_link_libraries(jucyaudio PRIVATE
        # JUCE modules
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_core
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_gui_extra
        juce::juce_opengl

        # Binary resources
        jucyaudio_assets

        # nlohmann/json
        nlohmann_json::nlohmann_json

        # tabulate
        tabulate::tabulate

        # tomlplusplus
        tomlplusplus::tomlplusplus

        # External libraries (macOS/Linux)
        SoundTouch
        spdlog::spdlog_header_only
        tag
        mp3lame-static
        libprojectM::projectM

        z  # zlib - the SDK's libz, shared by TagLib and JUCE (see JUCE_INCLUDE_ZLIB_CODE below)

        # CoreFoundation for Unicode normalization/case folding
        "-framework CoreFoundation"
    )
endif()

# --- Post-Build Step: Force-inject the macOS Icon (Manual Override) ---
if(APPLE)
    # Define paths using CMake generator expressions to get the final build locations
    set(APP_BUNDLE_PATH "$<TARGET_BUNDLE_DIR:jucyaudio>")
    set(PLIST_PATH "${APP_BUNDLE_PATH}/Contents/Info.plist")
    set(RESOURCES_PATH "${APP_BUNDLE_PATH}/Contents/Resources")
    set(SOURCE_ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/Assets/JucyAudio.icns")

    add_custom_command(
        TARGET jucyaudio POST_BUILD
        
        # COMMAND 1: Forcibly copy our correct icon into the app bundle's Resources folder.
        # This will overwrite any garbage file JUCE may have created.
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SOURCE_ICON_PATH}"
                "${RESOURCES_PATH}/JucyAudio.icns"
        
        # COMMAND 2: Use Apple's 'plutil' tool to directly modify the Info.plist file.
        # This will set the icon file key to the correct name.
        COMMAND /usr/bin/plutil -replace CFBundleIconFile -string "JucyAudio.icns" "${PLIST_PATH}"
        
        COMMENT "Manually fixing macOS application icon..."
    )
endif()

# Include directories
target_include_directories(jucyaudio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${EXTERNAL_INCLUDES}
    # fkYAML - header-only YAML reader (vendored, single header) for loading base16 .yaml themes.
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fkYAML/include
)

# Platform-specific preprocessor definitions
if(WIN32)
    target_compile_definitions(jucyaudio PRIVATE
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:jucyaudio,JUCE_PRODUCT_NAME>"
        JUCE_APPLICATION_VERSION_STRING="$<TARGET_PROPERTY:jucyaudio,JUCE_VERSION>"
        JUCE_MODAL_LOOPS_PERMITTED=1
        JUCE_STRICT_REFCOUNTEDPOINTER=1
        JUCE_USE_MP3AUDIOFORMAT=1
        JUCE_PLUGINHOST_VST3=1
        JUCE_PLUGINHOST_VST=0
        PROJECT_NAME="${PROJECT_NAME}"
        PROJECT_VERSION="${PROJECT_VERSION}"
        # Disable JUCE assertions in Debug builds to avoid overly strict thread checking
        $<$<CONFIG:Debug>:JUCE_DISABLE_ASSERTIONS=1>
    )
    
    # Windows-specific compiler flags
    target_compile_options(jucyaudio PRIVATE
        /utf-8
    )
else()
    target_compile_definitions(jucyaudio PRIVATE
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:jucyaudio,JUCE_PRODUCT_NAME>"
        JUCE_APPLICATION_VERSION_STRING="$<TARGET_PROPERTY:jucyaudio,JUCE_VERSION>"
        JUCE_MODAL_LOOPS_PERMITTED=1
        JUCE_STRICT_REFCOUNTEDPOINTER=1
        JUCE_USE_MP3AUDIOFORMAT=1
        JUCE_PLUGINHOST_VST3=1
        JUCE_PLUGINHOST_VST=0
        PROJECT_NAME="${PROJECT_NAME}"
        PROJECT_VERSION="${PROJECT_VERSION}"
        # Disable JUCE assertions in Debug builds to avoid overly strict thread checking
        $<$<CONFIG:Debug>:JUCE_DISABLE_ASSERTIONS=1>
    )
endif()

# An MSVC AddressSanitizer build loads its runtime from a DLL that lives next to the compiler and is on
# PATH only inside a Developer shell. Copied next to the executable so the build runs from anywhere.
if(MSVC AND JUCYAUDIO_SANITIZER STREQUAL "address")
    get_filename_component(JUCYAUDIO_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    file(GLOB JUCYAUDIO_ASAN_RUNTIME "${JUCYAUDIO_COMPILER_DIR}/clang_rt.asan_dynamic-*.dll")
    if(NOT JUCYAUDIO_ASAN_RUNTIME)
        message(FATAL_ERROR "No clang_rt.asan_dynamic-*.dll next to ${CMAKE_CXX_COMPILER}; is the C++ AddressSanitizer component of Visual Studio installed?")
    endif()
    add_custom_command(
        TARGET jucyaudio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${JUCYAUDIO_ASAN_RUNTIME} "$<TARGET_FILE_DIR:jucyaudio>"
        COMMENT "Copying the AddressSanitizer runtime to the application directory..."
    )
endif()

# JUCE's assertions, logged instead of compiled out, for a self test run that looks for one: the
# waveform task's check counts what reaches juce::Logger while the task runs on a worker thread (#193).
# No ordinary build has them: Release compiles them out, and Debug sets JUCE_DISABLE_ASSERTIONS above.
# With this they are evaluated everywhere, so the build is slower; it is for that run, in a tree of
# its own:
#
#   cmake --preset x64-release -B build-x64-jassert -DJUCYAUDIO_LOG_JUCE_ASSERTIONS=ON
option(JUCYAUDIO_LOG_JUCE_ASSERTIONS "Compile JUCE's assertions in and send them to juce::Logger" OFF)
if(JUCYAUDIO_LOG_JUCE_ASSERTIONS)
    message(STATUS "JUCE assertions are logged (JUCE_LOG_ASSERTIONS=1)")
    target_compile_definitions(jucyaudio PRIVATE JUCE_LOG_ASSERTIONS=1)
endif()

# One definition for both platforms, so the switch means the same thing everywhere.
if(JUCYAUDIO_REFCOUNT_DEBUGGING)
message(STATUS "Refcount debugging enabled - every node retain/release will be logged")
    target_compile_definitions(jucyaudio PRIVATE USE_REFCOUNT_DEBUGGING)
endif()

# Platform-specific settings
if(APPLE)
    target_compile_definitions(jucyaudio PRIVATE
        JUCE_USE_OGGVORBIS=1
        # One zlib in the binary. TagLib's find_package(ZLIB) finds the SDK's libz here and builds
        # its compressed-frame decoder against it, so libz is on the link line regardless. Since
        # JUCE 9.0.1 the copy JUCE embeds compiles as C, which puts a second inflate/deflate/crc32
        # into the executable as plain global symbols next to the ones libz exports - the ODR
        # conflict BREAKING_CHANGES.md warns about. So JUCE reads zlib.h from the SDK and calls
        # libz too, and the executable defines none of those symbols itself. Windows reaches the
        # same place from the other side: nothing there answers find_package(ZLIB), so JUCE keeps its
        # embedded copy and TagLib is pointed at it instead - see the HAVE_ZLIB block above. Either
        # way there is one zlib and both callers use it.
        JUCE_INCLUDE_ZLIB_CODE=0
    )

    # What that definition buys, checked after every link rather than trusted. The self test can show
    # that both users inflate and deflate correctly, but not whether the executable still carries a
    # second copy; only the symbol table shows that. The script fails the build on a defined _inflate,
    # and also when it could not inspect the executable at all.
    add_custom_command(TARGET jucyaudio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DEXECUTABLE=$<TARGET_FILE:jucyaudio> -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckSingleZlib.cmake
        VERBATIM
        COMMENT "Checking that the executable links exactly one zlib"
    )
endif()

# Compiler flags for non-Windows platforms
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(jucyaudio PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wno-unused-parameter
    )
endif()

# Special handling for sqlite3.c to avoid warnings
set_source_files_properties(Database/Sqlite/sqlite3.c PROPERTIES
    COMPILE_FLAGS "$<IF:$<PLATFORM_ID:Windows>,-w,-w>"
    # Two of SQLite's recommended compile-time options (sqlite.org/compile.html#recommended_compile_time_options),
    # neither of which changes what a query returns (#99). MEMSTATUS=0 stops every sqlite3_malloc and
    # sqlite3_free taking a global mutex to keep allocation statistics nothing here reads; USE_ALLOCA
    # takes some short-lived buffers from the stack instead of the heap.
    COMPILE_DEFINITIONS "SQLITE_DEFAULT_MEMSTATUS=0;SQLITE_USE_ALLOCA"
)

# --- Post-Build Step: Copy Resources (Modern Approach) ---

# Define a variable for the source directory for clarity
# Themes, as Git has it: a case-sensitive file system does not find "themes" (#241). Copied to "themes" below.
set(THEMES_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Themes")

if(APPLE)
    # On macOS, the generator expression for the Resources directory is clean.
    set(THEMES_DEST_DIR "$<TARGET_FILE_DIR:jucyaudio>/../Resources/themes")
elseif(WIN32)
    # On Windows, we want it next to the .exe file.
    set(THEMES_DEST_DIR "$<TARGET_FILE_DIR:jucyaudio>/themes")
else()
    # Sensible Linux fallback
    set(THEMES_DEST_DIR "$<TARGET_FILE_DIR:jucyaudio>/themes")
endif()

# Add a custom command that runs after the build.
# It uses generator expressions to get the final paths at build time.
add_custom_command(
    TARGET jucyaudio POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${THEMES_DEST_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_newer
            "${THEMES_SOURCE_DIR}" # Source
            "${THEMES_DEST_DIR}"   # Destination
    COMMENT "Copying themes to application bundle (if newer)..."
)

# --- Post-Build Step: Copy projectM community presets ---
if(projectm_presets_POPULATED)
    if(APPLE)
        set(PROJECTM_PRESETS_DEST_DIR "$<TARGET_FILE_DIR:jucyaudio>/../Resources/presets")
    elseif(WIN32)
        set(PROJECTM_PRESETS_DEST_DIR "$<TARGET_FILE_DIR:jucyaudio>/presets")
    else()
        set(PROJECTM_PRESETS_DEST_DIR "$<TARGET_FILE_DIR:jucyaudio>/presets")
    endif()

    add_custom_command(
        TARGET jucyaudio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PROJECTM_PRESETS_DEST_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory_if_newer
                "${PROJECTM_PRESETS_SOURCE_DIR}"
                "${PROJECTM_PRESETS_DEST_DIR}"
        # Remove .git directory from copied presets (not needed, causes permission issues)
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${PROJECTM_PRESETS_DEST_DIR}/.git"
        COMMENT "Copying projectM community presets to application bundle (if newer)..."
    )
endif()

# --- Post-Build Step: Copy projectM DLL (Windows only) ---
if(WIN32 AND TARGET projectM)
    add_custom_command(
        TARGET jucyaudio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:projectM>"
                "$<TARGET_FILE_DIR:jucyaudio>"
        COMMENT "Copying projectM DLL to application directory..."
    )
endif()

# --- Post-Build Step: Copy GLEW DLL (Windows only) ---
if(WIN32 AND TARGET libglew_shared)
    add_custom_command(
        TARGET jucyaudio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:libglew_shared>"
                "$<TARGET_FILE_DIR:jucyaudio>"
        COMMENT "Copying GLEW DLL to application directory..."
    )
endif()

# ============================================================================
# macOS Bundle Dependencies - Bundle all dylibs into the .app
# ============================================================================
if(APPLE)
    # The POST_BUILD dylibbundler step (below) copies every dependent dylib into
    # Contents/libs and rewrites the executable's rpath to @executable_path/../libs.
    # Build the binary with that final rpath up front and disable CMake's own
    # install-time rpath rewriting: otherwise install(TARGETS jucyaudio BUNDLE)
    # runs `install_name_tool -delete_rpath <build-tree dir>`, but dylibbundler has
    # already removed that rpath, so cpack/DragNDrop aborts with
    # "no LC_RPATH load command with path ... found".
    set_target_properties(jucyaudio PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../libs")

    # Find dylibbundler
    find_program(DYLIBBUNDLER dylibbundler)

    if(DYLIBBUNDLER)
        message(STATUS "Found dylibbundler: ${DYLIBBUNDLER}")

        # A sanitizer build links clang's runtime (libclang_rt.tsan_osx_dynamic.dylib or the asan one)
        # through @rpath. dylibbundler has to find it to copy it into the bundle; a library it cannot find
        # fails the build (below).
        set(DYLIBBUNDLER_SANITIZER_SEARCH "")
        if(JUCYAUDIO_SANITIZER)
            if(JUCYAUDIO_SANITIZER STREQUAL "thread")
                set(SANITIZER_RUNTIME "libclang_rt.tsan_osx_dynamic.dylib")
            else()
                set(SANITIZER_RUNTIME "libclang_rt.asan_osx_dynamic.dylib")
            endif()
            execute_process(
                COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=${SANITIZER_RUNTIME}
                OUTPUT_VARIABLE SANITIZER_RUNTIME_PATH
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(NOT IS_ABSOLUTE "${SANITIZER_RUNTIME_PATH}" OR NOT EXISTS "${SANITIZER_RUNTIME_PATH}")
                message(FATAL_ERROR "The compiler does not know where ${SANITIZER_RUNTIME} is ('${SANITIZER_RUNTIME_PATH}').")
            endif()
            get_filename_component(SANITIZER_RUNTIME_DIR "${SANITIZER_RUNTIME_PATH}" DIRECTORY)
            set(DYLIBBUNDLER_SANITIZER_SEARCH -s "${SANITIZER_RUNTIME_DIR}")
        endif()

        # Add custom command to bundle dependencies after build
        add_custom_command(TARGET jucyaudio POST_BUILD
            # Clean extended attributes that interfere with codesigning
            COMMAND xattr -cr "$<TARGET_BUNDLE_DIR:jucyaudio>"
            # Bundle dependencies. A library dylibbundler cannot find makes it ask for its directory on stdin,
            # and at end of input it asks again, forever (#245). Answering "quit" makes it exit with 1, so a
            # missing library fails the build, after dylibbundler's "can't get path for '<library>'".
            COMMAND sh -c "yes quit | \"$0\" \"$@\"" ${DYLIBBUNDLER}
                -od -b
                -x "$<TARGET_FILE:jucyaudio>"
                -d "$<TARGET_BUNDLE_DIR:jucyaudio>/Contents/libs/"
                -p "@executable_path/../libs/"
                -s "${CMAKE_BINARY_DIR}"
                -s "${CMAKE_BINARY_DIR}/$<CONFIG>"
                -s "${CMAKE_BINARY_DIR}/${ARCH_DIR}-$<CONFIG>"
                -s "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
                ${DYLIBBUNDLER_SANITIZER_SEARCH}
            COMMENT "Bundling dependencies into .app..."
            VERBATIM
        )
        if(JUCYAUDIO_SANITIZER)
            # dylibbundler turned clang's two sanitizer rpaths into copies of its own, in the executable and in
            # libprojectM; dyld refuses those.
            add_custom_command(TARGET jucyaudio POST_BUILD
                COMMAND ${CMAKE_COMMAND}
                    -DEXECUTABLE=$<TARGET_FILE:jucyaudio>
                    -DLIBS_DIR=$<TARGET_BUNDLE_DIR:jucyaudio>/Contents/libs
                    -DRPATH=@executable_path/../libs/
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RemoveDuplicateRpaths.cmake"
                COMMENT "Removing duplicate rpaths from the sanitizer build..."
                VERBATIM
            )
        endif()
    else()
        message(WARNING "dylibbundler not found. Install with: brew install dylibbundler")
        message(WARNING "The .app will require Homebrew libraries to be installed.")
    endif()
endif()

# ============================================================================
# Installation Rules
# ============================================================================
include(GNUInstallDirs)

if(APPLE)
    # macOS Bundle Installation
    install(TARGETS jucyaudio BUNDLE DESTINATION .)

    # Install themes to the bundle
    # The trailing slash copies the folder's contents, so the installed folder is "themes" as the app expects (#241).
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Themes/"
            DESTINATION "JucyAudio.app/Contents/Resources/themes")

    # Install projectM community presets to the bundle
    if(projectm_presets_POPULATED)
        install(DIRECTORY "${PROJECTM_PRESETS_SOURCE_DIR}/"
                DESTINATION "JucyAudio.app/Contents/Resources/presets"
                PATTERN ".git" EXCLUDE)
    endif()

    # Install license notices to the bundle
    install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
            "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt"
            DESTINATION "JucyAudio.app/Contents/Resources/licenses")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/licenses"
            DESTINATION "JucyAudio.app/Contents/Resources")

    # Code signing support (optional)
    if(DEFINED ENV{MACOS_CODESIGN_IDENTITY})
        set(CODESIGN_IDENTITY "$ENV{MACOS_CODESIGN_IDENTITY}")
        message(STATUS "Will sign with identity: ${CODESIGN_IDENTITY}")

        # NOTE: this MUST be a double-quoted install(CODE "...") block, not a
        # bracket [[ ... ]] block. Bracket arguments do no variable expansion, so
        # ${CODESIGN_IDENTITY} would be written literally into cmake_install.cmake
        # and evaluate to empty at install time -> `codesign --sign \"\"` -> "no
        # identity found" -> the bundled dylibs keep dylibbundler's ad-hoc
        # signature, giving them a different Team ID than the Developer-ID-signed
        # executable, which makes dyld refuse to load them at launch.
        # codesign --deep on the .app below does NOT descend into the non-standard
        # Contents/libs directory, so these dylibs must be signed explicitly here,
        # inside-out (dylibs first, then the app).
        install(CODE "
            file(GLOB dylibs \"\${CMAKE_INSTALL_PREFIX}/JucyAudio.app/Contents/libs/*.dylib\")
            foreach(dylib \${dylibs})
                execute_process(
                    COMMAND codesign --force --verify --verbose
                            --sign \"${CODESIGN_IDENTITY}\"
                            --options runtime
                            \"\${dylib}\"
                    RESULT_VARIABLE result
                    OUTPUT_VARIABLE output
                    ERROR_VARIABLE error
                )
                if(NOT result EQUAL 0)
                    message(WARNING \"Code signing dylib failed: \${dylib} \${error}\")
                endif()
            endforeach()
        ")

        install(CODE "
            execute_process(
                COMMAND codesign --deep --force --verify --verbose
                        --sign \"${CODESIGN_IDENTITY}\"
                        --options runtime
                        \"\${CMAKE_INSTALL_PREFIX}/JucyAudio.app\"
                RESULT_VARIABLE result
                OUTPUT_VARIABLE output
                ERROR_VARIABLE error
            )
            if(NOT result EQUAL 0)
                message(WARNING \"Code signing failed: \${error}\")
            else()
                message(STATUS \"Code signing successful\")
            endif()
        ")
    endif()

elseif(WIN32)
    install(TARGETS jucyaudio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(TARGET projectM)
        install(TARGETS projectM RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    if(TARGET libglew_shared)
        install(TARGETS libglew_shared RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Themes/" DESTINATION ${CMAKE_INSTALL_BINDIR}/themes)
    if(projectm_presets_POPULATED)
        install(DIRECTORY "${PROJECTM_PRESETS_SOURCE_DIR}/" DESTINATION ${CMAKE_INSTALL_BINDIR}/presets
                PATTERN ".git" EXCLUDE)
    endif()
    install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
            "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt"
            DESTINATION ${CMAKE_INSTALL_BINDIR}/licenses)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/licenses"
            DESTINATION ${CMAKE_INSTALL_BINDIR})
else()
    install(TARGETS jucyaudio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Themes/" DESTINATION ${CMAKE_INSTALL_BINDIR}/themes)
    if(projectm_presets_POPULATED)
        install(DIRECTORY "${PROJECTM_PRESETS_SOURCE_DIR}/" DESTINATION ${CMAKE_INSTALL_BINDIR}/presets
                PATTERN ".git" EXCLUDE)
    endif()
    install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
            "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt"
            DESTINATION ${CMAKE_INSTALL_BINDIR}/licenses)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/licenses"
            DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# ============================================================================
# CPack Configuration - Creates DMG on macOS, ZIP on Windows
# ============================================================================
# Skip InstallRequiredSystemLibraries on macOS - we bundle everything in the .app
if(NOT APPLE)
    include(InstallRequiredSystemLibraries)
endif()

set(CPACK_PACKAGE_NAME "JucyAudio")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_VENDOR "P-nand-Q")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "JucyAudio - Professional Audio Curation & Mixing")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "JucyAudio")

if(APPLE)
    set(CPACK_GENERATOR "DragNDrop")
    set(CPACK_DMG_VOLUME_NAME "JucyAudio ${PROJECT_VERSION}")
    set(CPACK_DMG_FORMAT "UDZO")  # Compressed

    # Only include the .app bundle, not bin/lib/include directories
    set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};${PROJECT_NAME};ALL;/")

    # Package filename includes architecture
    if(CMAKE_OSX_ARCHITECTURES)
        string(REPLACE ";" "_" ARCH_STRING "${CMAKE_OSX_ARCHITECTURES}")
        set(CPACK_PACKAGE_FILE_NAME "JucyAudio-${PROJECT_VERSION}-macOS-${ARCH_STRING}")
    else()
        set(CPACK_PACKAGE_FILE_NAME "JucyAudio-${PROJECT_VERSION}-macOS-${CMAKE_SYSTEM_PROCESSOR}")
    endif()

    # Optional: Custom DMG appearance
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Assets/dmg-background.png")
        set(CPACK_DMG_BACKGROUND_IMAGE "${CMAKE_CURRENT_SOURCE_DIR}/Assets/dmg-background.png")
    endif()
elseif(WIN32)
    set(CPACK_GENERATOR "ZIP")
    set(CPACK_PACKAGE_FILE_NAME "JucyAudio-${PROJECT_VERSION}-Windows-${ARCH_DIR}")
else()
    set(CPACK_GENERATOR "TGZ")
    set(CPACK_PACKAGE_FILE_NAME "JucyAudio-${PROJECT_VERSION}-Linux-${CMAKE_SYSTEM_PROCESSOR}")
endif()

# Include CPack AFTER setting all variables
include(CPack)

# ============================================================================
# Status Messages
# ============================================================================
message(STATUS "=====================================")
message(STATUS "Project: ${PROJECT_NAME} v${PROJECT_VERSION}")
message(STATUS "Build Type: ${CMAKE_BUILD_TYPE}")
message(STATUS "C++ Standard: ${CMAKE_CXX_STANDARD}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    message(STATUS "Target Architecture: ${CMAKE_OSX_ARCHITECTURES}")
endif()
message(STATUS "=====================================")
