cmake_minimum_required(VERSION 4.0)

include(cmake/LastFmBuildCredentials.cmake)
include(cmake/MuzaitenVersion.cmake)

project(muzaiten
    VERSION ${MUZAITEN_PROJECT_VERSION}
    DESCRIPTION "Native Linux music player inspired by MusicBee and ncmpcpp"
    LANGUAGES C CXX
)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC OFF)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# No source is a C++ module. Scanning for them costs an extra preprocessor pass
# per file and adds module-mapper flags that make every object uncacheable.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Paths inside the checkout are recorded relative to its root, in debug info and
# in __FILE__ alike, so an object does not depend on where its checkout lives
# and a compiler cache can hand it to every other checkout.
add_compile_options(
    $<$<AND:$<COMPILE_LANGUAGE:C>,$<C_COMPILER_ID:GNU,Clang>>:-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=>
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=>
)

# RelWithDebInfo emits compact line-table DWARF (-g1) and compressed debug
# sections (-gz=zstd) by default so dev objects, archives, and links stay small
# while preserving clean stack traces. Release does not emit debug info.
include(CheckCCompilerFlag)
include(CheckCXXCompilerFlag)
option(MUZAITEN_FULL_DEBUG_INFO "Emit full DWARF debug info in RelWithDebInfo builds" OFF)
option(MUZAITEN_PCH "Enable shared C++26 precompiled header for production targets" ON)
option(MUZAITEN_UNITY_BUILD "Enable curated Unity builds on homogeneous C++ libraries" OFF)
option(MUZAITEN_FAST_DEV "Use -O1 -g1 for C++ RelWithDebInfo dev builds while keeping hot DSP, search, and render targets optimized" OFF)
option(MUZAITEN_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(NOT MUZAITEN_FULL_DEBUG_INFO)
    add_compile_options(
        $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:C>,$<C_COMPILER_ID:GNU,Clang>>:-g1>
        $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-g1>
    )
endif()
if(MUZAITEN_FAST_DEV)
    add_compile_options(
        $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-O1>
    )
endif()
foreach(codec zstd zlib)
    check_c_compiler_flag("-gz=${codec}" MUZAITEN_C_DEBUG_GZ_${codec})
    if(MUZAITEN_C_DEBUG_GZ_${codec})
        add_compile_options(
            $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:C>>:-gz=${codec}>
        )
        break()
    endif()
endforeach()
foreach(codec zstd zlib)
    check_cxx_compiler_flag("-gz=${codec}" MUZAITEN_CXX_DEBUG_GZ_${codec})
    if(MUZAITEN_CXX_DEBUG_GZ_${codec})
        add_compile_options(
            $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:CXX>>:-gz=${codec}>
        )
        break()
    endif()
endforeach()

# Compress DWARF debug sections in linked binaries and test helpers (saves ~400 MB
# in build outputs for ~50 ms of link time with mold).
include(CheckLinkerFlag)
foreach(codec zstd zlib)
    check_linker_flag(CXX "LINKER:--compress-debug-sections=${codec}" MUZAITEN_LINK_DEBUG_${codec})
    if(MUZAITEN_LINK_DEBUG_${codec})
        add_link_options("LINKER:--compress-debug-sections=${codec}")
        break()
    endif()
endforeach()

include(CheckPIESupported)
check_pie_supported()

if(MUZAITEN_SANITIZERS)
    if(NOT (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
        message(FATAL_ERROR "MUZAITEN_SANITIZERS=ON requires GCC or Clang")
    endif()
    add_compile_options(
        $<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=address,undefined>
        $<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>
    )
    add_link_options(-fsanitize=address,undefined)
    message(STATUS "Muzaiten sanitizers: AddressSanitizer + UndefinedBehaviorSanitizer")
endif()

option(BUILD_TESTING "Build the verification suite" OFF)
include(CTest)
find_package(PNG REQUIRED)
find_package(JPEG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WEBP IMPORTED_TARGET libwebp)
pkg_check_modules(JXL IMPORTED_TARGET libjxl)
pkg_check_modules(JXL_THREADS IMPORTED_TARGET libjxl_threads)
function(muzaiten_detect_soname out_var libdir stem fallback_version)
    set(_soname "")
    if(libdir AND EXISTS "${libdir}/${stem}.so")
        execute_process(
            COMMAND readelf -d "${libdir}/${stem}.so"
            OUTPUT_VARIABLE _readelf_out
            ERROR_QUIET
            RESULT_VARIABLE _readelf_rc
        )
        if(_readelf_rc EQUAL 0 AND _readelf_out MATCHES "SONAME[^\\[]*\\[([^]]+)\\]")
            set(_soname "${CMAKE_MATCH_1}")
        endif()
    endif()
    if(NOT _soname AND fallback_version MATCHES "^([0-9]+\\.[0-9]+)")
        set(_soname "${stem}.so.${CMAKE_MATCH_1}")
    endif()
    if(NOT _soname)
        set(_soname "${stem}.so")
    endif()
    set(${out_var} "${_soname}" PARENT_SCOPE)
endfunction()
if(JXL_FOUND)
    muzaiten_detect_soname(MUZAITEN_JXL_SONAME "${JXL_LIBDIR}" "libjxl" "${JXL_VERSION}")
endif()
if(JXL_THREADS_FOUND)
    muzaiten_detect_soname(MUZAITEN_JXL_THREADS_SONAME "${JXL_THREADS_LIBDIR}" "libjxl_threads" "${JXL_THREADS_VERSION}")
endif()
pkg_check_modules(TIFF IMPORTED_TARGET libtiff-4)
find_package(GIF)

if(DEFINED MUZAITEN_BUILD_UMBER AND NOT MUZAITEN_BUILD_UMBER)
    message(FATAL_ERROR "The desktop requires Umber. Remove -DMUZAITEN_BUILD_UMBER=OFF.")
endif()
option(MUZAITEN_UMBER_DEV_TOOLS "Build Umber Studio, Inspector, and Spatial Pins dev tools" ON)
include(cmake/UmberStack.cmake)
if(NOT SYSTEMD_FOUND)
    pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
endif()

pkg_check_modules(TAGLIB REQUIRED IMPORTED_TARGET taglib)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavformat
    libavcodec
    libavutil
)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0)
pkg_check_modules(SECRET REQUIRED IMPORTED_TARGET libsecret-1)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium>=1.0.13)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(UTF8PROC REQUIRED IMPORTED_TARGET libutf8proc)
pkg_check_modules(Chromaprint REQUIRED IMPORTED_TARGET libchromaprint)
muzaiten_detect_soname(MUZAITEN_CHROMAPRINT_SONAME "${Chromaprint_LIBDIR}" "libchromaprint" "${Chromaprint_VERSION}")
# Optional: lets the native PipeWire transport follow its stream's links, so
# a mixer move is kept for the next stream. Without it, Auto prefers the
# PulseAudio transport, which reports moves itself.
pkg_check_modules(PIPEWIRE IMPORTED_TARGET libpipewire-0.3)
set(MUZAITEN_ALLOCATOR "AUTO" CACHE STRING "Memory allocator: AUTO, MIMALLOC, JEMALLOC, SYSTEM")
set_property(CACHE MUZAITEN_ALLOCATOR PROPERTY STRINGS AUTO MIMALLOC JEMALLOC SYSTEM)
string(TOUPPER "${MUZAITEN_ALLOCATOR}" MUZAITEN_ALLOCATOR_UPPER)
if(NOT MUZAITEN_ALLOCATOR_UPPER MATCHES "^(AUTO|MIMALLOC|JEMALLOC|SYSTEM)$")
    message(FATAL_ERROR "Invalid MUZAITEN_ALLOCATOR='${MUZAITEN_ALLOCATOR}' (expected AUTO, MIMALLOC, JEMALLOC, or SYSTEM)")
endif()
if(MUZAITEN_SANITIZERS)
    if(MUZAITEN_ALLOCATOR_UPPER STREQUAL "MIMALLOC" OR MUZAITEN_ALLOCATOR_UPPER STREQUAL "JEMALLOC")
        message(FATAL_ERROR "MUZAITEN_ALLOCATOR=${MUZAITEN_ALLOCATOR} is incompatible with MUZAITEN_SANITIZERS=ON; use SYSTEM or AUTO")
    endif()
    if(MUZAITEN_ALLOCATOR_UPPER STREQUAL "AUTO")
        message(STATUS "MUZAITEN_SANITIZERS=ON: forcing system allocator (custom allocators conflict with ASan)")
    endif()
    set(MUZAITEN_ALLOCATOR_UPPER "SYSTEM")
endif()
set(MUZAITEN_ACTIVE_ALLOCATOR "system")
set(MUZAITEN_ALLOCATOR_TARGET "")
if(MUZAITEN_ALLOCATOR_UPPER STREQUAL "AUTO" OR MUZAITEN_ALLOCATOR_UPPER STREQUAL "MIMALLOC")
    pkg_check_modules(MIMALLOC IMPORTED_TARGET mimalloc)
    if(MIMALLOC_FOUND)
        set(MUZAITEN_ACTIVE_ALLOCATOR "mimalloc")
        set(MUZAITEN_ALLOCATOR_TARGET PkgConfig::MIMALLOC)
    elseif(MUZAITEN_ALLOCATOR_UPPER STREQUAL "MIMALLOC")
        message(FATAL_ERROR "MUZAITEN_ALLOCATOR=MIMALLOC requested, but pkg-config could not find mimalloc")
    endif()
endif()
if(MUZAITEN_ACTIVE_ALLOCATOR STREQUAL "system"
   AND (MUZAITEN_ALLOCATOR_UPPER STREQUAL "AUTO" OR MUZAITEN_ALLOCATOR_UPPER STREQUAL "JEMALLOC"))
    pkg_check_modules(JEMALLOC IMPORTED_TARGET jemalloc)
    if(JEMALLOC_FOUND)
        set(MUZAITEN_ACTIVE_ALLOCATOR "jemalloc")
        set(MUZAITEN_ALLOCATOR_TARGET PkgConfig::JEMALLOC)
    elseif(MUZAITEN_ALLOCATOR_UPPER STREQUAL "JEMALLOC")
        message(FATAL_ERROR "MUZAITEN_ALLOCATOR=JEMALLOC requested, but pkg-config could not find jemalloc")
    endif()
endif()
message(STATUS "Muzaiten memory allocator: ${MUZAITEN_ACTIVE_ALLOCATOR}")
pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET
    gstreamer-1.0
    gstreamer-app-1.0
    gstreamer-audio-1.0
    gstreamer-pbutils-1.0
    glib-2.0
    gobject-2.0
)

set(MUZAITEN_MUSICDATA_CONTRACT "${CMAKE_CURRENT_SOURCE_DIR}/tests/musicdata/contract.tar.gz")
set(MUZAITEN_MUSICDATA_SCHEMA "${CMAKE_CURRENT_BINARY_DIR}/musicdata/Shapes.inc")
set(MUZAITEN_MUSICDATA_SEMANTICS "${CMAKE_CURRENT_BINARY_DIR}/musicdata/Semantics.inc")
add_custom_command(
    OUTPUT "${MUZAITEN_MUSICDATA_SCHEMA}" "${MUZAITEN_MUSICDATA_SEMANTICS}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/musicdata"
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tools/musicdata_schema.py"
        "${MUZAITEN_MUSICDATA_CONTRACT}" "${MUZAITEN_MUSICDATA_SCHEMA}" "${MUZAITEN_MUSICDATA_SEMANTICS}"
    DEPENDS "${MUZAITEN_MUSICDATA_CONTRACT}" tools/musicdata_schema.py
    VERBATIM
)
add_library(muzaiten_musicdata STATIC
    src/musicdata/BundleExtract.cpp
    src/musicdata/RecordMerge.cpp
    src/musicdata/Cbor.cpp
    src/musicdata/ClaimGraph.cpp
    src/musicdata/DocumentReader.cpp
    src/musicdata/DocumentStructure.cpp
    src/musicdata/DocumentTransform.cpp
    src/musicdata/TransformIO.cpp
    src/musicdata/TransformRecords.cpp
    src/musicdata/Framing.cpp
    src/musicdata/RecordShape.cpp
    src/musicdata/SharingProjection.cpp
    src/musicdata/ReaderRules.cpp
    src/musicdata/PlaylistHistory.cpp
    src/musicdata/PortableInput.cpp
    src/musicdata/Twin.cpp
    src/musicdata/TypeId.cpp
    "${MUZAITEN_MUSICDATA_SCHEMA}"
    "${MUZAITEN_MUSICDATA_SEMANTICS}"
)
set_target_properties(muzaiten_musicdata PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(muzaiten_musicdata PUBLIC src)
target_include_directories(muzaiten_musicdata PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/musicdata")
target_compile_features(muzaiten_musicdata PUBLIC cxx_std_26)
target_compile_options(muzaiten_musicdata PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
target_link_libraries(muzaiten_musicdata PRIVATE PkgConfig::ZSTD PkgConfig::GLIB)

find_package(SQLite3 3.31 REQUIRED)
if(TARGET SQLite3::SQLite3)
    set(MUZAITEN_SQLITE_TARGET SQLite3::SQLite3)
else()
    set(MUZAITEN_SQLITE_TARGET SQLite::SQLite3)
endif()
add_library(muzaiten_musicdata_adapter STATIC
    src/musicdata/AdapterDatabase.cpp
    src/musicdata/AdapterExport.cpp
    src/musicdata/AdapterHistoryExport.cpp
    src/musicdata/AdapterIndex.cpp
    src/musicdata/AdapterRequest.cpp
    src/musicdata/AdapterStore.cpp
    src/musicdata/AdapterView.cpp
    src/musicdata/AdapterListenView.cpp
    src/musicdata/AdapterIdentifierView.cpp
    src/musicdata/AdapterMetadataView.cpp
    src/musicdata/AdapterViewGraph.cpp
    src/musicdata/AdapterWrite.cpp
)
set_target_properties(muzaiten_musicdata_adapter PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_compile_options(muzaiten_musicdata_adapter PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
target_link_libraries(muzaiten_musicdata_adapter PUBLIC muzaiten_musicdata PRIVATE ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB)

add_executable(mdm-conform src/musicdata/AdapterCommand.cpp src/musicdata/Conform.cpp src/musicdata/TransformCommand.cpp)
set_target_properties(mdm-conform PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(mdm-conform PRIVATE muzaiten_musicdata_adapter)

# Object files carry the ABI of the compiler and packaged library headers they
# saw, but a build tool decides what to recompile by comparing timestamps, and
# a package manager restores headers with their upstream build time. Upgrade
# the compiler or a library and the new headers can be *older* than the objects
# built from the previous ones, so nothing recompiles, the stale objects link
# against the new libraries, and the result crashes inside untouched code.
# Recording the toolchain each configure turns that into a detectable fact: the
# marker file tells the build wrapper to recompile from scratch, and CMake
# reruns here whenever it reconfigures. The packaged dependencies are part of
# the identity because their headers carry the same timestamp hazard. Full
# version strings are deliberate: a spurious from-scratch build costs minutes,
# a stale-object crash costs a debugging session. A multi-module pkg-config
# lookup exposes each module's version as <PREFIX>_<module>_VERSION.
string(CONCAT MUZAITEN_TOOLCHAIN_ID
    "${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}"
    "-TagLib${TAGLIB_VERSION}"
    "-AVFormat${FFMPEG_libavformat_VERSION}"
    "-AVCodec${FFMPEG_libavcodec_VERSION}"
    "-AVUtil${FFMPEG_libavutil_VERSION}"
    "-libsecret${SECRET_VERSION}"
    "-libsodium${SODIUM_VERSION}"
    "-Curl${CURL_VERSION}"
    "-Utf8proc${UTF8PROC_VERSION}"
    "-zstd${ZSTD_VERSION}"
    "-Chromaprint${Chromaprint_VERSION}"
    "-GStreamer${GSTREAMER_gstreamer-1.0_VERSION}"
    "-GStreamerAudio${GSTREAMER_gstreamer-audio-1.0_VERSION}"
    "-GStreamerPbutils${GSTREAMER_gstreamer-pbutils-1.0_VERSION}"
    "-GLib${GSTREAMER_glib-2.0_VERSION}"
    "-GObject${GSTREAMER_gobject-2.0_VERSION}"
    "-Allocator${MUZAITEN_ACTIVE_ALLOCATOR}")
if(MUZAITEN_SANITIZERS)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-SanitizersON")
endif()
if(PNG_VERSION_STRING)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-PNG${PNG_VERSION_STRING}")
endif()
if(JPEG_VERSION)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-JPEG${JPEG_VERSION}")
endif()
if(WEBP_FOUND)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-WebP${WEBP_VERSION}")
endif()
if(JXL_FOUND)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-JXL${JXL_VERSION}")
endif()
if(TIFF_FOUND)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-TIFF${TIFF_VERSION}")
endif()
if(GIF_FOUND)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-GIF${GIF_VERSION}")
endif()
string(APPEND MUZAITEN_TOOLCHAIN_ID
    "-C${CMAKE_C_COMPILER_ID}-${CMAKE_C_COMPILER_VERSION}"
    "-SDL3${SDL3_VERSION}"
    "-Umber${UMBER_VERSION}"
    "-UmberShellHost${UMBER_SHELL_HOST_VERSION}"
    "-Gishur${GISHUR_VERSION}"
    "-UmberDev${MUZAITEN_UMBER_DEV_TOOLS}")
if(SYSTEMD_FOUND)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-Systemd${SYSTEMD_VERSION}")
endif()
if(FONTCONFIG_FOUND)
    string(APPEND MUZAITEN_TOOLCHAIN_ID "-Fontconfig${FONTCONFIG_VERSION}")
endif()
set(MUZAITEN_TOOLCHAIN_MARKER "${CMAKE_BINARY_DIR}/toolchain-changed.stamp")
if(DEFINED CACHE{MUZAITEN_TOOLCHAIN_CONFIGURED}
   AND NOT "$CACHE{MUZAITEN_TOOLCHAIN_CONFIGURED}" STREQUAL "${MUZAITEN_TOOLCHAIN_ID}")
    message(STATUS
        "Toolchain changed ($CACHE{MUZAITEN_TOOLCHAIN_CONFIGURED} -> ${MUZAITEN_TOOLCHAIN_ID}); "
        "objects in ${CMAKE_BINARY_DIR} are stale and will be rebuilt from scratch.")
    file(WRITE "${MUZAITEN_TOOLCHAIN_MARKER}" "${MUZAITEN_TOOLCHAIN_ID}\n")
endif()
set(MUZAITEN_TOOLCHAIN_CONFIGURED "${MUZAITEN_TOOLCHAIN_ID}" CACHE INTERNAL
    "Compiler and packaged dependency versions the objects in this build directory were compiled against")

configure_file(
    src/core/Version.cpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/Version.cpp
    @ONLY
)

set(MUZAITEN_CORE_NATIVE_SOURCES
    src/core/AllocatorTuning.cpp
    src/core/FileRatingObservation.cpp
    src/core/GenreTags.cpp
    src/core/MetadataBlob.cpp
    src/core/Rating.cpp
    src/core/SecretRedactor.cpp
    src/core/StreamRepresentation.cpp
    src/core/ThreadGuard.cpp
    src/core/TimingHistory.cpp
    src/projections/MappedProjection.cpp
)

set(MUZAITEN_FS_SOURCES
    src/fs/FilePublish.cpp
    src/fs/MediaProbe.cpp
    src/fs/PathResolver.cpp
)

set(MUZAITEN_CORE_SOURCES
    src/app/ShutdownSignalGuard.cpp
    src/core/AsyncResult.h
    src/core/AsyncResult.cpp
    src/core/MediaRef.cpp
    src/core/PlainText.cpp
    src/core/HumanQuantity.cpp
    src/core/MusicSort.cpp
    src/core/QueuePlaylistDiff.cpp
    src/core/TrackDisplay.cpp
    src/core/TrackJson.cpp
)

set(MUZAITEN_SEARCH_SOURCES
    src/projections/CatalogueSnapshot.cpp
    src/search/Exclusion.cpp
    src/search/fold/Fold.cpp
    src/search/fold/FoldAbjad.cpp
    src/search/fold/FoldAlphabets.cpp
    src/search/fold/FoldBrahmic.cpp
    src/search/fold/FoldData.cpp
    src/search/fold/FoldJapanese.cpp
    src/search/fold/FoldKorean.cpp
    src/search/fold/FoldThai.cpp
    src/search/fold/FoldTibetan.cpp
    src/search/FuzzyMatch.cpp
    src/search/IndexCache.cpp
    src/search/NarrowingCache.cpp
    src/search/RankConfig.cpp
    src/search/ResultRanker.cpp
    src/search/SearchIndex.cpp
    src/search/SearchMatcher.cpp
    src/search/SearchQuery.cpp
    src/search/SearchRecord.cpp
)

set(MUZAITEN_DB_SOURCES
    src/db/Database.cpp
    src/db/SearchRevision.cpp
    src/db/PlaylistDatabase.cpp
    src/db/SettingsStore.cpp
    src/db/SettingsMirror.cpp
    src/db/AsyncStoreWorker.h
)

set(MUZAITEN_SQL_SOURCES src/db/SqlUtil.cpp src/db/WalCheckpointer.cpp)

set(MUZAITEN_FEATURES_SOURCES
    src/features/AnalysisSource.cpp
    src/features/ArtworkPdq.cpp
    src/features/ArtworkSignatures.cpp
    src/features/FeatureStore.cpp
    src/features/FeatureStoreLock.cpp
    src/features/FeatureStoreProvenance.cpp
    src/features/ProviderClient.cpp
    src/features/QualityRank.cpp
    src/features/QueryEmbedding.cpp
    src/features/QueryVectorCache.cpp
    src/features/Sha256Stream.cpp
    src/features/SongIdentity.cpp
    src/projections/FeaturesProjection.cpp
)

set(MUZAITEN_RECO_SOURCES
    src/features/AudioAnalysisData.cpp
    src/projections/HistoryAffinityProjection.cpp
    src/reco/AffinityPool.cpp
    src/reco/ArtistRadio.cpp
    src/reco/GenreCuration.cpp
    src/reco/RadioFilters.cpp
    src/reco/RadioMix.cpp
    src/reco/RadioProfile.cpp
    src/reco/RadioProfileExchange.cpp
    src/reco/RadioSession.cpp
    src/reco/ReasonText.cpp
    src/reco/TasteProfile.cpp
    src/reco/RadioHistory.cpp
    src/reco/SelectedRadioLibrary.cpp
    src/reco/TasteProfileData.cpp
    src/reco/TrackScorer.cpp
    src/reco/WeightLearner.cpp
    src/reco/WeightLearnerData.cpp
)

set(MUZAITEN_SCROBBLE_SOURCES
    src/scrobble/HistoryWriter.cpp
    src/scrobble/BackfillParse.cpp
    src/scrobble/LastFmApi.cpp
    src/scrobble/LastFmScrobbler.cpp
    src/scrobble/ListenBrainzHub.cpp
    src/scrobble/ListenBrainzScrobbler.cpp
    src/scrobble/ListenBrainzUrl.cpp
    src/scrobble/ListenHistoryStore.cpp
    src/scrobble/ScrobbleDeliveryStore.cpp
    src/scrobble/ListenTracker.cpp
    src/scrobble/PlayEventRecorder.cpp
    src/scrobble/ScrobbleBackfill.cpp
    src/scrobble/ScrobbleDestination.cpp
)

set(MUZAITEN_PLAYLIST_SOURCES
    src/playlist/PlaylistDropImportWorker.cpp
    src/playlist/PlaylistExport.cpp
    src/playlist/PlaylistImport.cpp
    src/playlist/PlaylistImportWorker.cpp
    src/playlist/PlaylistParseWorker.cpp
    src/playlist/PlaylistMatchIndex.cpp
    src/playlist/PlaylistMatcher.cpp
    src/playlist/import/YouTubeImport.cpp
)

set(MUZAITEN_PLAYER_SOURCES
    src/player/PlaybackSourceBreaker.cpp
    src/player/PlayerCore.cpp
    src/player/LocalMediaResolver.cpp
    src/player/PlaybackSessionTracker.cpp
    src/extensions/ServiceRouting.cpp
)

set(MUZAITEN_PLAYBACK_SOURCES
    src/playback/AudioDeviceControl.cpp
    src/playback/DirectDeviceResolver.cpp
    src/playback/DirectDeviceResolver.h
    src/playback/GStreamerInit.cpp
    src/playback/GStreamerPlaybackBackend.cpp
    src/playback/GstPlaybackAnalysis.cpp
    src/playback/GstPlaybackTiming.cpp
    src/playback/HostStreamFetcher.cpp
    src/playback/HostStreamFetcher.h
    src/playback/OutputEndpointMonitor.cpp
    src/playback/OutputEndpointMonitor.h
    src/playback/PipeWireStreamWatch.cpp
    src/playback/PipeWireStreamWatch.h
    src/playback/PlaybackBackend.h
    src/playback/PlaybackProfileJson.cpp
    src/playback/StreamByteBuffer.cpp
    src/playback/StreamWatermarks.cpp
)

set(MUZAITEN_SCANNER_SOURCES
    src/scanner/DirectoryExclusion.cpp
    src/scanner/DirectoryWalker.cpp
    src/scanner/LibraryScanner.cpp
    src/scanner/PathMetadataGuesser.cpp
    src/scanner/RatingTagSyncWorker.cpp
    src/scanner/ScanDelivery.cpp
    src/scanner/ScanIngestService.cpp
    src/scanner/CoreScanStore.cpp
    src/scanner/CoreRatingMirror.cpp
    src/scanner/RatingFilePublication.cpp
    src/scanner/LegacyScanStore.cpp
    src/scanner/ScanStore.cpp
    src/scanner/ScanPipeline.cpp
    src/scanner/TagRating.cpp
    src/scanner/FileRatingContainer.cpp
    src/scanner/FileRatingMirror.cpp
    src/scanner/TagRatingWriter.cpp
    src/scanner/TagReader.cpp
)

set(MUZAITEN_IPC_SOURCES
    src/ipc/PortableReply.cpp
    src/ipc/IpcPolicy.cpp
    src/ipc/IpcServer.cpp
    src/ipc/IpcSocket.cpp
    src/ipc/RuntimeIpcClient.cpp
)

set(MUZAITEN_MPD_CLIENT_SOURCES
    src/mpd/MpdClient.cpp
    src/mpd/MpdConfig.cpp
)

set(MUZAITEN_MPD_SOURCES
    src/mpd/MpdImportWorker.cpp
)

set(MUZAITEN_MPRIS_SOURCES
    src/mpris/MprisService.cpp
)

set(MUZAITEN_RUNTIME_SOURCES
    src/app/DesktopControl.cpp
    src/app/PortableIpc.cpp
    src/app/RecoveryFolder.cpp
    src/app/AppCore.cpp
    src/app/AppCore_Extensions.cpp
    src/app/AppCore_Ipc.cpp
    src/app/AppCore_Queue.cpp
    src/app/SelectedHistory.cpp
    src/app/RadioPreparation.cpp
    src/app/StartupStorage.cpp
    src/app/LegacySource.cpp
    src/app/LegacyConversion.cpp
    src/runtime/AnalysisService.cpp
    src/runtime/ArtworkTelemetry.cpp
    src/runtime/CoreClient.cpp
    src/runtime/ImportService.cpp
    src/runtime/FilesListing.cpp
    src/runtime/HistoryFilterIndex.cpp
    src/runtime/LibraryReader.cpp
    src/runtime/LibraryWriter.cpp
    src/runtime/LocalFileError.cpp
    src/runtime/OutputController.cpp
    src/runtime/ObservedPlaylists.cpp
    src/runtime/ObservedDraft.cpp
    src/runtime/RemotePlaylist.cpp
    src/runtime/PlaybackStateKeeper.cpp
    src/runtime/PlaybackSources.cpp
    src/runtime/QueueSession.cpp
    src/runtime/RatingSyncService.cpp
    src/runtime/CoreRatingWorker.cpp
    src/runtime/RuntimeHost.cpp
    src/runtime/RuntimeIpcV2.cpp
    src/runtime/RuntimeIpcV2_Artwork.cpp
    src/runtime/RuntimeIpcV2_Extensions.cpp
    src/runtime/RuntimeIpcV2_Playlists.cpp
    src/runtime/RuntimeIpcV2_Queue.cpp
    src/runtime/RuntimeIpcV2_Scrobble.cpp
    src/runtime/ScanService.cpp
    src/runtime/SnapshotPublisher.cpp
    src/extensions/CatalogueObservation.cpp
    src/extensions/ExtensionAuth.cpp
    src/extensions/ExtensionActivationCheck.cpp
    src/extensions/ExtensionArtworkWorker.cpp
    src/extensions/ExtensionHost.cpp
    src/extensions/ExtensionHost_Catalogue.cpp
    src/extensions/ExtensionHost_Playlists.cpp
    src/extensions/ExtensionReleaseStore.cpp
    src/extensions/ExtensionCatalogueWire.cpp
    src/extensions/ExtensionLibrary.cpp
    src/extensions/ExtensionSecrets.cpp
    src/scrobble/ScrobbleSessions.cpp
    src/extensions/ExtensionSecretVault.cpp
    src/extensions/ExtensionManifest.cpp
    src/extensions/ExtensionMediaResolver.cpp
    src/extensions/ExtensionOutbox.cpp
    src/extensions/ExtensionProcess.cpp
    src/extensions/ExtensionSettings.cpp
    src/extensions/ExtensionTypes.cpp
    src/extensions/ObservationLookup.cpp
)

set(MUZAITEN_ARTWORK_SOURCES
    src/scanner/ArtworkCache.cpp
    src/scanner/ArtworkCodec.cpp
)

function(muzaiten_configure_library target)
    target_include_directories(${target} PUBLIC
        src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_compile_features(${target} PUBLIC cxx_std_26)
    target_compile_options(${target} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
endfunction()

function(muzaiten_configure_executable target)
    target_include_directories(${target} PRIVATE
        src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_compile_features(${target} PRIVATE cxx_std_26)
    target_compile_options(${target} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
endfunction()

# Shared C++26 precompiled header anchor covering the top transitive standard
# and stable internal headers across production C++ translation units. An OBJECT
# library keeps it out of TestLibraries.cmake's STATIC_LIBRARY archive collection.
set(MUZAITEN_PCH_HEADERS
    <algorithm>
    <atomic>
    <chrono>
    <cmath>
    <cstdint>
    <cstring>
    <deque>
    <expected>
    <filesystem>
    <format>
    <functional>
    <map>
    <memory>
    <mutex>
    <optional>
    <queue>
    <ranges>
    <set>
    <shared_mutex>
    <string>
    <string_view>
    <unordered_map>
    <unordered_set>
    <variant>
    <vector>
    <native/Utf8.h>
    <native/Json.h>
    <native/EventLoop.h>
    <native/SqliteDb.h>
    <native/Signal.h>
    <native/Fs.h>
    <native/ScopeGuard.h>
    <core/Track.h>
)
if(MUZAITEN_PCH)
    set(MUZAITEN_PCH_ANCHOR "${CMAKE_CURRENT_BINARY_DIR}/generated/MuzaitenPchAnchor.cpp")
    if(NOT EXISTS "${MUZAITEN_PCH_ANCHOR}")
        file(WRITE "${MUZAITEN_PCH_ANCHOR}" "// Anchor TU for shared C++26 precompiled header.\n")
    endif()
    add_library(muzaiten_pch_base OBJECT "${MUZAITEN_PCH_ANCHOR}")
    set_target_properties(muzaiten_pch_base PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    target_include_directories(muzaiten_pch_base PRIVATE src)
    target_compile_features(muzaiten_pch_base PUBLIC cxx_std_26)
    target_compile_options(muzaiten_pch_base PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
    target_precompile_headers(muzaiten_pch_base PRIVATE ${MUZAITEN_PCH_HEADERS})
endif()

function(muzaiten_enable_pch target)
    if(NOT MUZAITEN_PCH)
        return()
    endif()
    cmake_parse_arguments(_PCH "STANDALONE" "" "" ${ARGN})
    if(_PCH_STANDALONE)
        target_precompile_headers(${target} PRIVATE ${MUZAITEN_PCH_HEADERS})
    else()
        target_precompile_headers(${target} REUSE_FROM muzaiten_pch_base)
    endif()
endfunction()

add_library(muzaiten_version STATIC "${CMAKE_CURRENT_BINARY_DIR}/generated/Version.cpp")
set_target_properties(muzaiten_version PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(muzaiten_version PRIVATE src)

# Sole consumer of the private generated Last.fm credential header. Disabling
# the compiler launcher keeps credential-bearing objects out of shared ccache.
add_library(muzaiten_lastfm_credentials STATIC src/scrobble/LastFmCredentials.cpp)
set_target_properties(muzaiten_lastfm_credentials PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    CXX_COMPILER_LAUNCHER ""
)
target_include_directories(muzaiten_lastfm_credentials
    PUBLIC src
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/private"
)
target_compile_features(muzaiten_lastfm_credentials PUBLIC cxx_std_26)
target_compile_options(muzaiten_lastfm_credentials PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)

add_library(muzaiten_core_native STATIC ${MUZAITEN_CORE_NATIVE_SOURCES})
set_target_properties(muzaiten_core_native PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_core_native)
target_link_libraries(muzaiten_core_native
    PUBLIC muzaiten_native ${MUZAITEN_ALLOCATOR_TARGET}
    PRIVATE PkgConfig::ZSTD
)
if(MUZAITEN_ACTIVE_ALLOCATOR STREQUAL "mimalloc")
    target_compile_definitions(muzaiten_core_native PUBLIC MUZAITEN_HAVE_MIMALLOC=1)
elseif(MUZAITEN_ACTIVE_ALLOCATOR STREQUAL "jemalloc")
    target_compile_definitions(muzaiten_core_native PUBLIC MUZAITEN_HAVE_JEMALLOC=1)
endif()

add_library(muzaiten_fs STATIC ${MUZAITEN_FS_SOURCES})
set_target_properties(muzaiten_fs PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_fs)
target_link_libraries(muzaiten_fs PUBLIC muzaiten_native)

add_library(muzaiten_store_paths STATIC
    src/app/AppPaths.cpp
    src/app/StoreGeneration.cpp
    src/app/StorePathChecks.cpp
    src/domain/CorePath.cpp
)
set_target_properties(muzaiten_store_paths PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_store_paths)
target_link_libraries(muzaiten_store_paths PRIVATE muzaiten_musicdata muzaiten_native ${MUZAITEN_SQLITE_TARGET})

add_library(muzaiten_domain STATIC
    src/domain/CoreStore.cpp
    src/domain/CoreCommands.cpp
    src/domain/IdentityConversion.cpp
    src/domain/CheckpointGenreSettings.cpp
    src/domain/CorePlaylists.cpp
    src/domain/RatingIntents.cpp
    src/domain/AudioVerifyLoader.cpp
    src/domain/RatingPublicationProof.cpp
    src/domain/FilePlacements.cpp
    src/domain/FileCaptures.cpp
    src/scanner/FileTagObservation.cpp
    src/domain/GenerationLease.cpp
    src/domain/DomainCoordinator.cpp
    src/domain/PortableReadBarrier.cpp
    src/domain/PairProtocol.cpp
    src/domain/Checkpoint.cpp
    src/domain/CheckpointRestore.cpp
    src/domain/CheckpointRestoreRecords.cpp
    src/domain/CheckpointSurvivor.cpp
    src/domain/CheckpointSurvivorJson.cpp
    src/domain/CheckpointInventory.cpp
    src/domain/PortableStage.cpp
    src/domain/PortableImport.cpp
    src/domain/PortableMatch.cpp
    src/domain/PublicListingIdentity.cpp
    src/domain/PortableExport.cpp
    src/domain/Catalogue.cpp
    src/domain/CoreAssertions.cpp
    src/domain/CoreViews.cpp
    src/domain/CoreViewIndexes.cpp
    src/domain/CorePersonalViews.cpp
    src/domain/CoreCatalogueViews.cpp
    src/domain/SourceIndex.cpp
    src/domain/CoreAliases.cpp
    src/domain/binding/RecordingBinding.cpp
    src/domain/binding/BindingWriter.cpp
    src/domain/HistoryStore.cpp
    src/domain/HistoryRecords.cpp
    src/domain/HistoryCounts.cpp
    src/domain/HistoryCountGraph.cpp
)
set_target_properties(muzaiten_domain PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_domain)
target_link_libraries(muzaiten_domain
    PUBLIC muzaiten_musicdata muzaiten_store_paths muzaiten_native muzaiten_core_native
    PRIVATE ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB PkgConfig::TAGLIB muzaiten_helper_paths ${CMAKE_DL_LIBS}
)

# On-demand FFmpeg audio frame verification module loaded lazily via dlopen so
# muzaiten and muzaiten-runtime avoid eager libavformat/libavcodec/libicudata
# startup linkage while keeping per-file scan verification in-process.
add_library(muzaiten-audio-verify MODULE
    src/domain/AudioVerifyModule.cpp
)
set_target_properties(muzaiten-audio-verify PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    PREFIX "lib"
    OUTPUT_NAME "muzaiten-audio-verify"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_include_directories(muzaiten-audio-verify PRIVATE src)
target_compile_features(muzaiten-audio-verify PRIVATE cxx_std_26)
target_compile_options(muzaiten-audio-verify PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
target_link_libraries(muzaiten-audio-verify PRIVATE PkgConfig::FFMPEG)
add_dependencies(muzaiten_domain muzaiten-audio-verify)

function(muzaiten_require_headless target visited)
    if(visited STREQUAL "")
        set_property(GLOBAL PROPERTY _MUZAITEN_HEADLESS_SEEN "")
    endif()
    get_property(_seen GLOBAL PROPERTY _MUZAITEN_HEADLESS_SEEN)
    if(target IN_LIST _seen)
        return()
    endif()
    set_property(GLOBAL APPEND PROPERTY _MUZAITEN_HEADLESS_SEEN "${target}")
    foreach(property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
        get_target_property(dependencies "${target}" "${property}")
        if(NOT dependencies)
            continue()
        endif()
        foreach(dependency IN LISTS dependencies)
            if(dependency MATCHES "Qt6?::(Gui|Widgets|Multimedia)([^A-Za-z]|$)")
                message(FATAL_ERROR "Headless runtime dependency ${target} links ${dependency}")
            endif()
            string(REGEX REPLACE "^\\$<LINK_ONLY:([^>]+)>$" "\\1" dependency "${dependency}")
            if(TARGET "${dependency}")
                muzaiten_require_headless("${dependency}" "recurse")
            endif()
        endforeach()
    endforeach()
endfunction()

function(muzaiten_require_qt_free target visited)
    if(visited STREQUAL "")
        set_property(GLOBAL PROPERTY _MUZAITEN_QT_FREE_SEEN "")
    endif()
    get_property(_seen GLOBAL PROPERTY _MUZAITEN_QT_FREE_SEEN)
    if(target IN_LIST _seen)
        return()
    endif()
    set_property(GLOBAL APPEND PROPERTY _MUZAITEN_QT_FREE_SEEN "${target}")
    foreach(property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
        get_target_property(dependencies "${target}" "${property}")
        if(NOT dependencies)
            continue()
        endif()
        foreach(dependency IN LISTS dependencies)
            if(dependency MATCHES "Qt6?::" OR dependency MATCHES "(^|[/\\\\])libQt6?")
                message(FATAL_ERROR "Qt-free target ${target} links ${dependency}")
            endif()
            string(REGEX REPLACE "^\\$<LINK_ONLY:([^>]+)>$" "\\1" dependency "${dependency}")
            if(TARGET "${dependency}")
                muzaiten_require_qt_free("${dependency}" "recurse")
            endif()
        endforeach()
    endforeach()
endfunction()

add_library(muzaiten_helper_paths STATIC src/core/HelperPaths.cpp)
set_target_properties(muzaiten_helper_paths PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_helper_paths)
target_compile_definitions(muzaiten_helper_paths PRIVATE
    MUZAITEN_INSTALL_LIBEXECDIR="${CMAKE_INSTALL_FULL_LIBEXECDIR}/muzaiten"
    MUZAITEN_INSTALL_LIBEXEC_REL="${CMAKE_INSTALL_LIBEXECDIR}/muzaiten"
)
muzaiten_require_qt_free(muzaiten_helper_paths "")

# Vendored MIT yyjson parser (reader-only) kept strictly private to muzaiten_native.
add_library(muzaiten_vendored_yyjson STATIC
    third_party/yyjson/yyjson.c
)
set_target_properties(muzaiten_vendored_yyjson PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
set_source_files_properties(third_party/yyjson/yyjson.c PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON
    SKIP_UNITY_BUILD_INCLUSION ON
)
target_include_directories(muzaiten_vendored_yyjson PUBLIC third_party/yyjson)
target_compile_definitions(muzaiten_vendored_yyjson PUBLIC
    YYJSON_DISABLE_WRITER=1
    YYJSON_DISABLE_INCR_READER=1
    YYJSON_DISABLE_FILE=1
    YYJSON_DISABLE_UTILS=1
    YYJSON_DISABLE_NON_STANDARD=1
)
target_compile_options(muzaiten_vendored_yyjson PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-w>
)
muzaiten_require_qt_free(muzaiten_vendored_yyjson "")

add_library(muzaiten_native STATIC
    src/native/BackgroundHttpClient.cpp
    src/native/Crypto.cpp
    src/native/EventLoop.cpp
    src/native/Fs.cpp
    src/native/HttpClient.cpp
    src/native/Json.cpp
    src/native/Log.cpp
    src/native/NetAddr.cpp
    src/native/Process.cpp
    src/native/Sockets.cpp
    src/native/SqliteDb.cpp
    src/native/ThreadPool.cpp
    src/native/Utf8.cpp
)
set_target_properties(muzaiten_native PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_native)
target_link_libraries(muzaiten_native
    PRIVATE
        muzaiten_vendored_yyjson
        ${MUZAITEN_SQLITE_TARGET}
        PkgConfig::CURL
        PkgConfig::SODIUM
        PkgConfig::UTF8PROC
        ZLIB::ZLIB
        pthread
)
muzaiten_require_qt_free(muzaiten_native "")
muzaiten_require_qt_free(muzaiten_core_native "")
muzaiten_require_qt_free(muzaiten_fs "")
muzaiten_require_qt_free(muzaiten_store_paths "")
muzaiten_require_qt_free(muzaiten_domain "")
muzaiten_require_qt_free(muzaiten-audio-verify "")

add_library(muzaiten_core STATIC ${MUZAITEN_CORE_SOURCES})
set_target_properties(muzaiten_core PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_core)
target_link_libraries(muzaiten_core PUBLIC muzaiten_core_native muzaiten_fs muzaiten_helper_paths muzaiten_store_paths muzaiten_native)
muzaiten_require_qt_free(muzaiten_core "")

# The search fold's per-code-point tables are compiled from the hand-authored
# tables and the Han reading data by tools/foldgen.py.
file(GLOB MUZAITEN_FOLD_TABLES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/search/fold/tables/*.json)
file(GLOB MUZAITEN_FOLD_HAN_TABLES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/search/fold/tables/han/*.tsv)
file(GLOB MUZAITEN_UNIHAN_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/search/fold/unihan/*)
set(MUZAITEN_FOLD_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/generated/FoldTables.inc)
add_custom_command(
    OUTPUT ${MUZAITEN_FOLD_GENERATED}
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tools/foldgen.py
            ${CMAKE_CURRENT_SOURCE_DIR}/src/search/fold/tables ${MUZAITEN_FOLD_GENERATED}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/foldgen.py
            ${MUZAITEN_FOLD_TABLES}
            ${MUZAITEN_FOLD_HAN_TABLES}
            ${MUZAITEN_UNIHAN_FILES}
    COMMENT "Compiling search fold tables"
    VERBATIM
)
set_source_files_properties(src/search/fold/FoldData.cpp PROPERTIES OBJECT_DEPENDS ${MUZAITEN_FOLD_GENERATED})

add_library(muzaiten_search STATIC ${MUZAITEN_SEARCH_SOURCES} ${MUZAITEN_FOLD_GENERATED})
set_target_properties(muzaiten_search PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_search)
if(MUZAITEN_FAST_DEV)
    target_compile_options(muzaiten_search PRIVATE
        $<$<AND:$<CONFIG:RelWithDebInfo>,$<CXX_COMPILER_ID:GNU,Clang>>:-O2>
    )
endif()
target_link_libraries(muzaiten_search PUBLIC muzaiten_core muzaiten_native)
muzaiten_require_qt_free(muzaiten_search "")

add_library(muzaiten_sql STATIC ${MUZAITEN_SQL_SOURCES})
set_target_properties(muzaiten_sql PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_sql)
target_link_libraries(muzaiten_sql PUBLIC muzaiten_native muzaiten_core_native muzaiten_store_paths PRIVATE ${MUZAITEN_SQLITE_TARGET})
muzaiten_require_qt_free(muzaiten_sql "")

add_library(muzaiten_db STATIC ${MUZAITEN_DB_SOURCES})
set_target_properties(muzaiten_db PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_db)
target_link_libraries(muzaiten_db PUBLIC muzaiten_core muzaiten_native muzaiten_search muzaiten_sql)
muzaiten_require_qt_free(muzaiten_db "")

add_library(muzaiten_features STATIC ${MUZAITEN_FEATURES_SOURCES})
set_target_properties(muzaiten_features PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_features)
target_link_libraries(muzaiten_features PUBLIC muzaiten_core muzaiten_native PRIVATE muzaiten_sql PkgConfig::SODIUM)
muzaiten_require_qt_free(muzaiten_features "")

add_library(muzaiten_audio_fingerprint STATIC src/features/AudioFingerprint.cpp)
set_target_properties(muzaiten_audio_fingerprint PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_audio_fingerprint)
target_compile_definitions(muzaiten_audio_fingerprint PRIVATE
    MUZAITEN_CHROMAPRINT_SONAME="${MUZAITEN_CHROMAPRINT_SONAME}"
)
target_link_libraries(muzaiten_audio_fingerprint PRIVATE muzaiten_native ${MUZAITEN_SQLITE_TARGET} ${CMAKE_DL_LIBS})
muzaiten_require_qt_free(muzaiten_audio_fingerprint "")

add_library(muzaiten_authority STATIC src/authority/AuthorityClient.cpp)
set_target_properties(muzaiten_authority PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_authority)
target_link_libraries(muzaiten_authority PUBLIC muzaiten_audio_fingerprint muzaiten_musicdata PRIVATE muzaiten_native muzaiten_version PkgConfig::GLIB)
muzaiten_require_qt_free(muzaiten_authority "")

add_library(muzaiten_reco STATIC ${MUZAITEN_RECO_SOURCES})
set_target_properties(muzaiten_reco PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_reco)
target_link_libraries(muzaiten_reco PUBLIC muzaiten_core muzaiten_native PRIVATE muzaiten_catalogue_search muzaiten_db muzaiten_domain muzaiten_features PkgConfig::GLIB)
muzaiten_require_qt_free(muzaiten_reco "")

add_library(muzaiten_scrobble STATIC ${MUZAITEN_SCROBBLE_SOURCES})
set_target_properties(muzaiten_scrobble PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_scrobble)
target_link_libraries(muzaiten_scrobble
    PUBLIC muzaiten_core muzaiten_native
    PRIVATE muzaiten_version muzaiten_sql muzaiten_musicdata)
muzaiten_require_qt_free(muzaiten_scrobble "")

add_library(muzaiten_playlist STATIC ${MUZAITEN_PLAYLIST_SOURCES})
set_target_properties(muzaiten_playlist PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_playlist)
target_link_libraries(muzaiten_playlist PUBLIC
    muzaiten_core
    muzaiten_native
    muzaiten_search
    muzaiten_db
)
muzaiten_require_qt_free(muzaiten_playlist "")

add_library(muzaiten_player STATIC ${MUZAITEN_PLAYER_SOURCES})
set_target_properties(muzaiten_player PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_player)
target_link_libraries(muzaiten_player PUBLIC muzaiten_core PRIVATE muzaiten_musicdata muzaiten_native PkgConfig::GLIB)
muzaiten_require_qt_free(muzaiten_player "")

add_library(muzaiten_playback STATIC ${MUZAITEN_PLAYBACK_SOURCES})
set_target_properties(muzaiten_playback PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_playback)
target_link_libraries(muzaiten_playback PUBLIC muzaiten_core_native muzaiten_native PRIVATE muzaiten_audio_fingerprint PkgConfig::GSTREAMER)
if(PIPEWIRE_FOUND)
    target_link_libraries(muzaiten_playback PRIVATE PkgConfig::PIPEWIRE)
    target_compile_definitions(muzaiten_playback PRIVATE MUZAITEN_HAVE_PIPEWIRE=1)
endif()
muzaiten_require_qt_free(muzaiten_playback "")

add_library(muzaiten_scanner STATIC ${MUZAITEN_SCANNER_SOURCES}
    src/domain/binding/LocalFileBinding.cpp)
set_target_properties(muzaiten_scanner PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_scanner)
target_link_libraries(muzaiten_scanner PUBLIC
    muzaiten_core
    muzaiten_db
    muzaiten_native
    PRIVATE PkgConfig::TAGLIB PkgConfig::GLIB PkgConfig::SODIUM muzaiten_domain muzaiten_musicdata
)
muzaiten_require_qt_free(muzaiten_scanner "")

add_library(muzaiten_ipc STATIC ${MUZAITEN_IPC_SOURCES})
set_target_properties(muzaiten_ipc PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_ipc)
target_link_libraries(muzaiten_ipc PUBLIC muzaiten_core_native muzaiten_store_paths muzaiten_native PRIVATE muzaiten_domain)
muzaiten_require_qt_free(muzaiten_ipc "")

add_library(muzaiten_mpd_client STATIC ${MUZAITEN_MPD_CLIENT_SOURCES})
set_target_properties(muzaiten_mpd_client PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_mpd_client)
target_link_libraries(muzaiten_mpd_client PUBLIC muzaiten_native)
muzaiten_require_qt_free(muzaiten_mpd_client "")

add_library(muzaiten_mpd STATIC ${MUZAITEN_MPD_SOURCES})
set_target_properties(muzaiten_mpd PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_mpd)
target_link_libraries(muzaiten_mpd PUBLIC muzaiten_mpd_client muzaiten_core muzaiten_native PRIVATE muzaiten_db)
muzaiten_require_qt_free(muzaiten_mpd "")

add_library(muzaiten_mpris STATIC ${MUZAITEN_MPRIS_SOURCES})
set_target_properties(muzaiten_mpris PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_mpris)
target_link_libraries(muzaiten_mpris PUBLIC muzaiten_core muzaiten_player PRIVATE muzaiten_db muzaiten_native PkgConfig::SYSTEMD)
muzaiten_require_qt_free(muzaiten_mpris "")

add_library(muzaiten_catalogue_search STATIC
    src/projections/CatalogueCompiler.cpp
    src/runtime/LocalCatalogue.cpp
    src/search/SearchSource.cpp
    src/search/SearchWorker.cpp
)
set_target_properties(muzaiten_catalogue_search PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_catalogue_search)
target_link_libraries(muzaiten_catalogue_search
    PUBLIC muzaiten_db muzaiten_domain muzaiten_scanner muzaiten_search
    PRIVATE PkgConfig::GLIB
)
muzaiten_require_qt_free(muzaiten_catalogue_search "")

# Pure Qt-free C++20 artwork engine (content-addressed file store + SQLite WAL
# index + explicit mutex-guarded priority worker pool + sandboxed signer client).
add_library(muzaiten_artwork_engine STATIC
    src/artwork/ArtworkEncoder.cpp
    src/artwork/ArtworkSignerClient.cpp
    src/artwork/ArtworkStore.cpp
)
set_target_properties(muzaiten_artwork_engine PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_artwork_engine)
target_link_libraries(muzaiten_artwork_engine
    PRIVATE
        muzaiten_helper_paths
        ${MUZAITEN_SQLITE_TARGET}
        PkgConfig::TAGLIB
        PkgConfig::SODIUM
        PNG::PNG
        JPEG::JPEG
        pthread
)
if(WEBP_FOUND)
    target_link_libraries(muzaiten_artwork_engine PRIVATE PkgConfig::WEBP)
    target_compile_definitions(muzaiten_artwork_engine PRIVATE MUZAITEN_HAVE_WEBP=1)
endif()
if(JXL_FOUND)
    target_include_directories(muzaiten_artwork_engine PRIVATE ${JXL_INCLUDE_DIRS})
    target_compile_definitions(muzaiten_artwork_engine PRIVATE
        MUZAITEN_HAVE_JXL=1
        MUZAITEN_JXL_SONAME="${MUZAITEN_JXL_SONAME}"
    )
    target_link_libraries(muzaiten_artwork_engine PRIVATE ${CMAKE_DL_LIBS})
endif()
if(TIFF_FOUND)
    target_link_libraries(muzaiten_artwork_engine PRIVATE PkgConfig::TIFF)
    target_compile_definitions(muzaiten_artwork_engine PRIVATE MUZAITEN_HAVE_TIFF=1)
endif()
if(GIF_FOUND)
    target_link_libraries(muzaiten_artwork_engine PRIVATE GIF::GIF)
    target_compile_definitions(muzaiten_artwork_engine PRIVATE MUZAITEN_HAVE_GIF=1)
endif()
muzaiten_require_qt_free(muzaiten_artwork_engine "")

# Sandboxed Qt-free artwork signature subprocess (scalar stb_image 2.30 + Draft 6
# pdq/2, placeholder/1, palette/1). Compiles sources directly without creating a
# new STATIC_LIBRARY target.
add_executable(muzaiten-artwork-signer
    src/artwork/SignerMain.cpp
    src/features/ArtworkPdq.cpp
    src/features/ArtworkSignatures.cpp
)
set_target_properties(muzaiten-artwork-signer PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(muzaiten-artwork-signer PRIVATE src third_party/stb)
target_compile_features(muzaiten-artwork-signer PRIVATE cxx_std_26)
target_compile_options(muzaiten-artwork-signer PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
target_link_libraries(muzaiten-artwork-signer PRIVATE PkgConfig::SODIUM)
muzaiten_require_qt_free(muzaiten-artwork-signer "")

add_library(muzaiten_artwork STATIC ${MUZAITEN_ARTWORK_SOURCES})
set_target_properties(muzaiten_artwork PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_artwork)
target_link_libraries(muzaiten_artwork
    PUBLIC muzaiten_core muzaiten_native
    PRIVATE muzaiten_sql PkgConfig::TAGLIB PNG::PNG JPEG::JPEG
)
if(WEBP_FOUND)
    target_link_libraries(muzaiten_artwork PRIVATE PkgConfig::WEBP)
    target_compile_definitions(muzaiten_artwork PRIVATE MUZAITEN_HAVE_WEBP=1)
endif()
if(JXL_FOUND)
    target_include_directories(muzaiten_artwork PRIVATE ${JXL_INCLUDE_DIRS})
    target_compile_definitions(muzaiten_artwork PRIVATE
        MUZAITEN_HAVE_JXL=1
        MUZAITEN_JXL_SONAME="${MUZAITEN_JXL_SONAME}"
    )
    target_link_libraries(muzaiten_artwork PRIVATE ${CMAKE_DL_LIBS})
endif()
if(TIFF_FOUND)
    target_link_libraries(muzaiten_artwork PRIVATE PkgConfig::TIFF)
    target_compile_definitions(muzaiten_artwork PRIVATE MUZAITEN_HAVE_TIFF=1)
endif()
if(GIF_FOUND)
    target_link_libraries(muzaiten_artwork PRIVATE GIF::GIF)
    target_compile_definitions(muzaiten_artwork PRIVATE MUZAITEN_HAVE_GIF=1)
endif()
muzaiten_require_qt_free(muzaiten_artwork "")
muzaiten_require_headless(muzaiten_artwork "")

set(MUZAITEN_RELEASE_WORKER_EMBED "${CMAKE_CURRENT_BINARY_DIR}/generated/ExtensionReleaseWorkerEmbed.cpp")
add_custom_command(
    OUTPUT "${MUZAITEN_RELEASE_WORKER_EMBED}"
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_file.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/extensions/release_worker.py"
        "${MUZAITEN_RELEASE_WORKER_EMBED}"
        "muzaiten::extensions"
        "embeddedExtensionReleaseWorker"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/extensions/release_worker.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_file.py"
    VERBATIM
)
add_library(muzaiten_runtime STATIC
    ${MUZAITEN_RUNTIME_SOURCES}
    "${MUZAITEN_RELEASE_WORKER_EMBED}"
)
muzaiten_configure_library(muzaiten_runtime)
target_link_libraries(muzaiten_runtime PUBLIC
    muzaiten_artwork
    muzaiten_artwork_engine
    muzaiten_core muzaiten_audio_fingerprint muzaiten_catalogue_search muzaiten_db muzaiten_features muzaiten_ipc muzaiten_mpd
    muzaiten_mpris muzaiten_native muzaiten_player muzaiten_playback muzaiten_playlist
    muzaiten_reco muzaiten_scanner muzaiten_scrobble muzaiten_search
    PkgConfig::GSTREAMER PkgConfig::TAGLIB PkgConfig::ZSTD
    PRIVATE muzaiten_version muzaiten_lastfm_credentials PkgConfig::SECRET PkgConfig::SODIUM PkgConfig::SYSTEMD
            PNG::PNG JPEG::JPEG muzaiten_domain ${MUZAITEN_SQLITE_TARGET}
)
muzaiten_require_headless(muzaiten_runtime "")
muzaiten_require_qt_free(muzaiten_runtime "")

# Command-line client and multicall headless runtime (`muzaiten` / `muzaiten-runtime` /
# `muzaiten features`). Shares the state-path resolution (AppPaths) so it always
# finds the instance matching its environment. `search` runs standalone: it
# opens the library DB and the folded-index cache directly (no running instance
# needed), so the binary links the DB and search engine alongside the IPC socket.
add_library(muzaiten_cli STATIC src/cli/SearchCli.cpp)
muzaiten_configure_library(muzaiten_cli)
target_link_libraries(muzaiten_cli PUBLIC muzaiten_catalogue_search muzaiten_native)
muzaiten_require_qt_free(muzaiten_cli "")

add_executable(muzaiten
    src/app/RuntimeMain.cpp
    src/cli/StorageCheck.cpp
    src/cli/DesktopControlCli.cpp
    src/cli/ForceQuit.cpp
    src/cli/MuzaitenCtl.cpp
    src/cli/PortableCli.cpp
    src/cli/CheckpointSurvivorCli.cpp
    src/cli/LegacyBridgeCli.cpp
    src/cli/IdentityCli.cpp
    src/cli/AuthorityCli.cpp
    src/indexer/FeaturesMain.cpp
    src/indexer/FeaturesPack.cpp
)
muzaiten_configure_executable(muzaiten)
target_link_libraries(muzaiten PRIVATE
    muzaiten_runtime
    muzaiten_version
    muzaiten_cli
    muzaiten_features
    muzaiten_audio_fingerprint
    muzaiten_authority
    muzaiten_ipc
    muzaiten_native
    muzaiten_reco
    muzaiten_scrobble
    muzaiten_core
)
muzaiten_require_qt_free(muzaiten "")

# Build-tree multicall symlink so build/muzaiten-runtime invokes muzaiten as
# muzaiten-runtime without duplicating a second linked binary.
set(MUZAITEN_RUNTIME_SYMLINK "${CMAKE_CURRENT_BINARY_DIR}/muzaiten-runtime")
add_custom_command(TARGET muzaiten POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E rm -f "${MUZAITEN_RUNTIME_SYMLINK}"
    COMMAND ${CMAKE_COMMAND} -E create_symlink muzaiten "${MUZAITEN_RUNTIME_SYMLINK}"
    COMMENT "Creating muzaiten-runtime multicall symlink"
    VERBATIM
)
add_custom_target(muzaiten-runtime ALL
    COMMAND ${CMAKE_COMMAND} -E create_symlink muzaiten "${MUZAITEN_RUNTIME_SYMLINK}"
    DEPENDS muzaiten
    VERBATIM
)
set_target_properties(muzaiten-runtime PROPERTIES MUZAITEN_OUTPUT_PATH "${MUZAITEN_RUNTIME_SYMLINK}")

# The scalar analyzer is its own target so every consumer (indexer, tests,
# bench) compiles ONE translation unit with pinned floating-point behavior:
# -ffp-contract=off forbids FMA contraction, which would otherwise let a
# user's ambient -march=native (AUR muzaiten-git/-dev builds honor their
# CXXFLAGS) produce different scalar bits for the same audio at the same
# dsp_version. Determinism here is a correctness property of the versioned
# feature store, not an optimization preference.
add_library(muzaiten_dsp STATIC
    src/indexer/Dsp.cpp
    src/indexer/Fft.cpp
)
target_include_directories(muzaiten_dsp PUBLIC src)
target_compile_features(muzaiten_dsp PUBLIC cxx_std_26)
target_compile_options(muzaiten_dsp PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-ffp-contract=off -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    $<$<AND:$<CXX_COMPILER_ID:GNU,Clang>,$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>>:-O3>
)
muzaiten_require_qt_free(muzaiten_dsp "")

target_link_libraries(muzaiten PRIVATE muzaiten_dsp)
target_link_libraries(muzaiten_playback PRIVATE muzaiten_dsp)
add_dependencies(muzaiten muzaiten-audio-verify)
muzaiten_require_headless(muzaiten "")

add_library(muzaiten_p6 STATIC
    src/umber/p6/p6_utf8.c
    src/umber/p6/p6_password.c
    src/umber/p6/p6_forms.c
    src/umber/p6/p6_text_input.c
)
set_target_properties(muzaiten_p6 PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_include_directories(muzaiten_p6 PUBLIC src/umber/p6)
target_compile_definitions(muzaiten_p6 PRIVATE _XOPEN_SOURCE=700)
target_compile_options(muzaiten_p6 PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion>
    $<$<AND:$<BOOL:${MUZAITEN_SANITIZERS}>,$<C_COMPILER_ID:GNU>>:-Wno-maybe-uninitialized>
)
target_link_libraries(muzaiten_p6 PUBLIC
    muzaiten::gishur
    muzaiten::umber
    muzaiten::umber_shell_host
    PkgConfig::SDL3
)

# The design library can load editable packages in every desktop build.
# Built-in plans, their source text and validated GPU modules ship together.
set(ushpar third_party/ushpar)
add_library(muzaiten_ushpar STATIC
    ${ushpar}/src/compiler.c
    ${ushpar}/src/edit.c
    ${ushpar}/src/evaluation.c
    ${ushpar}/src/emit.c
    ${ushpar}/src/expr.c
    ${ushpar}/src/expr_compile.c
    ${ushpar}/src/gesture.c
    ${ushpar}/src/package.c
    ${ushpar}/src/palette.c
    ${ushpar}/src/program.c
    ${ushpar}/src/quality.c
    ${ushpar}/src/surface.c
    ${ushpar}/src/thaw.c
    ${ushpar}/player/src/art.c
    ${ushpar}/player/src/builtins.c
    ${ushpar}/player/src/carousel.c
    ${ushpar}/player/src/edition_cpu.c
    ${ushpar}/player/src/gpu.c
    ${ushpar}/player/src/gw_program.c
    ${ushpar}/player/src/input.c
    ${ushpar}/player/src/labels.c
    ${ushpar}/player/src/layout.c
    ${ushpar}/player/src/loupe.c
    ${ushpar}/player/src/platter.c
    ${ushpar}/player/src/profile.c
    ${ushpar}/player/src/schema.c
    ${ushpar}/player/src/software.c
    ${ushpar}/player/src/view.c
    ${ushpar}/player/src/viscous.c
    ${ushpar}/generated/aurora.c
    ${ushpar}/generated/glasswave.c
    ${ushpar}/generated/groove.c
    ${ushpar}/generated/sleeve.c
    ${ushpar}/generated/sources.c
)
if(MUZAITEN_UMBER_DEV_TOOLS)
    find_package(ZLIB REQUIRED)
    target_sources(muzaiten_ushpar PRIVATE ${ushpar}/player/src/replay.c)
    target_link_libraries(muzaiten_ushpar PRIVATE ZLIB::ZLIB)
endif()
set_target_properties(muzaiten_ushpar PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF
    C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(muzaiten_ushpar
    PUBLIC ${ushpar}/include ${ushpar}/player/src
    PRIVATE ${ushpar}/player/vendor ${ushpar}/generated)
target_compile_definitions(muzaiten_ushpar PRIVATE _XOPEN_SOURCE=700)
target_compile_options(muzaiten_ushpar PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-ffp-contract=off -Wall -Wextra -Wpedantic -Werror>
    $<$<AND:$<BOOL:${MUZAITEN_SANITIZERS}>,$<C_COMPILER_ID:GNU>>:-Wno-maybe-uninitialized>)
target_link_libraries(muzaiten_ushpar PUBLIC PkgConfig::SDL3 PRIVATE
    muzaiten::umber_shell_host muzaiten::umber m)

add_executable(muzaiten-umber
    src/umber/sha1.c
    src/umber/sha256.c
    src/umber/desktop_control.c
    src/umber/json.c
    src/umber/mzt_paths.c
    src/umber/mzt_columns.c
    src/umber/mzt_scroll.c
    src/umber/layout_config.c
    src/umber/mzt_layout_dsl.c
    src/umber/mzt_keybinds.c
    src/umber/mzt_skin.c
    src/umber/mzt_workspace_state.c
    src/umber/ipc.c
    src/umber/ui_catalogue_cache.c
    src/umber/tray.c
    src/umber/renderer.c
    src/umber/ui_theme.c
    src/umber/ui_icons.c
    src/umber/ui_core.c
    src/umber/ui_build.c
    src/umber/ui_files.c
    src/umber/ui_files_views.c
    src/umber/ui_sheets.c
    src/umber/ui_settings.c
    src/umber/ui_dialogs.c
    src/umber/ui_input.c
    src/umber/ui_access.c
    src/umber/ui_access_actions.c
    src/umber/now_art.c
    src/umber/now_access.c
    src/umber/now_canvas.c
    src/umber/now_library.c
    src/umber/now_picker.c
    src/umber/now_playing.c
    src/umber/access_host.c
    src/umber/main.c
)
if(BUILD_TESTING)
    target_sources(muzaiten-umber PRIVATE src/umber/ui_smoke.c)
    target_compile_definitions(muzaiten-umber PRIVATE MUZAITEN_UMBER_SMOKE=1)
endif()
if(MUZAITEN_UMBER_DEV_TOOLS)
    target_sources(muzaiten-umber PRIVATE src/umber/studio_bridge.c
        src/umber/now_pins.c src/umber/now_studio.c)
endif()
set_target_properties(muzaiten-umber PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
# Raster of packaging/org.11xx.muzaiten.svg made with rsvg-convert --width 64.
set(umber_icon "${CMAKE_CURRENT_SOURCE_DIR}/packaging/org.11xx.muzaiten.png")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${umber_icon}")
file(READ "${umber_icon}" icon_hex HEX)
string(REGEX REPLACE "(..)" "0x\\1," icon_bytes "${icon_hex}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/muzaiten_icon.inc" CONTENT "${icon_bytes}")
target_include_directories(muzaiten-umber PRIVATE src/umber "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(muzaiten-umber PRIVATE
    _XOPEN_SOURCE=700
    MUZAITEN_UMBER_DEV_TOOLS=$<BOOL:${MUZAITEN_UMBER_DEV_TOOLS}>
    MUZAITEN_VERSION="${MUZAITEN_VERSION}"
    MUZAITEN_INSTALL_LIBEXECDIR="${CMAKE_INSTALL_FULL_LIBEXECDIR}/muzaiten"
    MUZAITEN_INSTALL_LIBEXEC_REL="${CMAKE_INSTALL_LIBEXECDIR}/muzaiten"
)
target_compile_options(muzaiten-umber PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion>
    $<$<AND:$<BOOL:${MUZAITEN_SANITIZERS}>,$<C_COMPILER_ID:GNU>>:-Wno-maybe-uninitialized>
)
target_link_libraries(muzaiten-umber PRIVATE
    muzaiten_ushpar
    muzaiten_p6
    muzaiten::gishur
    muzaiten::umber
    muzaiten::umber_shell_host
    PkgConfig::FREETYPE2
    PkgConfig::HARFBUZZ
    PNG::PNG
    PkgConfig::SDL3
    pthread
    m
    dl
)
if(JXL_FOUND AND JXL_THREADS_FOUND)
    target_include_directories(muzaiten-umber PRIVATE ${JXL_INCLUDE_DIRS} ${JXL_THREADS_INCLUDE_DIRS})
    target_compile_definitions(muzaiten-umber PRIVATE
        MUZAITEN_HAVE_JXL=1
        MUZAITEN_JXL_SONAME="${MUZAITEN_JXL_SONAME}"
        MUZAITEN_JXL_THREADS_SONAME="${MUZAITEN_JXL_THREADS_SONAME}"
    )
endif()
if(MUZAITEN_UMBER_DEV_TOOLS)
    target_link_libraries(muzaiten-umber PRIVATE
        muzaiten::umber_dev_tools
    )
endif()
if(SYSTEMD_FOUND)
    target_link_libraries(muzaiten-umber PRIVATE PkgConfig::SYSTEMD)
    target_compile_definitions(muzaiten-umber PRIVATE MUZAITEN_HAVE_SDBUS=1)
endif()
if(FONTCONFIG_FOUND)
    target_link_libraries(muzaiten-umber PRIVATE PkgConfig::FONTCONFIG)
    target_compile_definitions(muzaiten-umber PRIVATE MUZAITEN_HAVE_FONTCONFIG=1)
endif()
muzaiten_require_qt_free(muzaiten-umber "")

# Shared C++26 PCH wiring for compatible production targets. Excludes C11
# targets, vendored libraries, credentials (muzaiten_lastfm_credentials),
# deterministic DSP (muzaiten_dsp), generated sources, release-fixture sources,
# hidden-visibility modules, and all test targets.
if(MUZAITEN_PCH)
    set_source_files_properties(
        "${MUZAITEN_RELEASE_WORKER_EMBED}"
        src/extensions/ExtensionReleaseStore.cpp
        src/extensions/ExtensionActivationCheck.cpp
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON
    )
    foreach(_pch_target IN ITEMS
        muzaiten_musicdata
        muzaiten_musicdata_adapter
        muzaiten_core_native
        muzaiten_fs
        muzaiten_store_paths
        muzaiten_domain
        muzaiten_helper_paths
        muzaiten_native
        muzaiten_core
        muzaiten_sql
        muzaiten_db
        muzaiten_features
        muzaiten_audio_fingerprint
        muzaiten_authority
        muzaiten_reco
        muzaiten_scrobble
        muzaiten_playlist
        muzaiten_player
        muzaiten_playback
        muzaiten_scanner
        muzaiten_ipc
        muzaiten_mpd_client
        muzaiten_mpd
        muzaiten_mpris
        muzaiten_catalogue_search
        muzaiten_artwork_engine
        muzaiten_artwork
        muzaiten_runtime
        muzaiten_cli
    )
        muzaiten_enable_pch(${_pch_target})
    endforeach()
    if(MUZAITEN_FAST_DEV)
        # muzaiten_search stays at -O2 while muzaiten_pch_base compiles at -O1.
        muzaiten_enable_pch(muzaiten_search STANDALONE)
    else()
        muzaiten_enable_pch(muzaiten_search)
    endif()
    # Executables compile with -fPIE and cannot reuse a -fPIC PCH.
    muzaiten_enable_pch(muzaiten STANDALONE)
endif()

# Opt-in curated Unity builds using explicit UNITY_BUILD_MODE GROUP batches on
# homogeneous C++ targets. Every group has disjoint anonymous-namespace and
# file-scope symbols, avoids merging large standalone translation units, and
# excludes C11, vendored, generated, credential, DSP, and release-fixture files.
if(MUZAITEN_UNITY_BUILD)
    function(muzaiten_unity_group group_name)
        set_source_files_properties(${ARGN} PROPERTIES UNITY_GROUP "${group_name}")
    endfunction()

    # GCC treats #include'd .cpp files inside CMake-generated Unity sources as
    # headers when checking -Wsubobject-linkage on anonymous-namespace members.
    function(muzaiten_enable_unity_target target)
        set_target_properties(${target} PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP)
        target_compile_options(${target} PRIVATE
            $<$<CXX_COMPILER_ID:GNU>:-Wno-subobject-linkage>
        )
    endfunction()

    set_source_files_properties(
        "${MUZAITEN_RELEASE_WORKER_EMBED}"
        src/extensions/ExtensionReleaseStore.cpp
        src/extensions/ExtensionActivationCheck.cpp
        src/search/fold/FoldData.cpp
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
    )

    muzaiten_enable_unity_target(muzaiten)
    muzaiten_unity_group(muzaiten_g1 src/cli/StorageCheck.cpp src/indexer/FeaturesPack.cpp)
    muzaiten_unity_group(muzaiten_g2 src/cli/CheckpointSurvivorCli.cpp src/cli/PortableCli.cpp)

    muzaiten_enable_unity_target(muzaiten_artwork)
    muzaiten_unity_group(muzaiten_artwork_g1 src/scanner/ArtworkCache.cpp src/scanner/ArtworkCodec.cpp)

    muzaiten_enable_unity_target(muzaiten_core)
    muzaiten_unity_group(muzaiten_core_g1
        src/app/ShutdownSignalGuard.cpp src/core/AsyncResult.cpp src/core/HumanQuantity.cpp
        src/core/MediaRef.cpp src/core/MusicSort.cpp src/core/QueuePlaylistDiff.cpp
        src/core/TrackDisplay.cpp src/core/TrackJson.cpp)

    muzaiten_enable_unity_target(muzaiten_core_native)
    muzaiten_unity_group(muzaiten_core_native_g1
        src/core/AllocatorTuning.cpp src/core/FileRatingObservation.cpp src/core/GenreTags.cpp
        src/core/MetadataBlob.cpp src/core/SecretRedactor.cpp src/core/StreamRepresentation.cpp
        src/core/TimingHistory.cpp src/projections/MappedProjection.cpp)
    muzaiten_unity_group(muzaiten_core_native_g2 src/core/Rating.cpp src/core/ThreadGuard.cpp)

    muzaiten_enable_unity_target(muzaiten_db)
    muzaiten_unity_group(muzaiten_db_g1
        src/db/PlaylistDatabase.cpp src/db/SearchRevision.cpp src/db/SettingsMirror.cpp)

    muzaiten_enable_unity_target(muzaiten_domain)
    muzaiten_unity_group(muzaiten_domain_g1
        src/domain/DomainCoordinator.cpp src/domain/HistoryCounts.cpp
        src/domain/PortableReadBarrier.cpp src/domain/RatingPublicationProof.cpp)
    muzaiten_unity_group(muzaiten_domain_g2 src/domain/Checkpoint.cpp src/domain/PortableMatch.cpp)
    muzaiten_unity_group(muzaiten_domain_g3
        src/domain/CheckpointGenreSettings.cpp src/domain/CoreCatalogueViews.cpp
        src/domain/FileCaptures.cpp src/domain/RatingIntents.cpp)
    muzaiten_unity_group(muzaiten_domain_g4
        src/domain/CoreViewIndexes.cpp src/domain/CoreViews.cpp src/domain/HistoryCountGraph.cpp
        src/domain/PairProtocol.cpp src/domain/PublicListingIdentity.cpp)
    muzaiten_unity_group(muzaiten_domain_g5
        src/domain/AudioVerifyLoader.cpp src/domain/CheckpointSurvivorJson.cpp src/domain/CoreAliases.cpp
        src/domain/FilePlacements.cpp src/domain/GenerationLease.cpp)

    muzaiten_enable_unity_target(muzaiten_features)
    muzaiten_unity_group(muzaiten_features_g1
        src/features/ArtworkSignatures.cpp src/features/FeatureStore.cpp src/features/FeatureStoreLock.cpp
        src/features/FeatureStoreProvenance.cpp src/features/ProviderClient.cpp src/features/QualityRank.cpp
        src/features/Sha256Stream.cpp src/projections/FeaturesProjection.cpp)
    muzaiten_unity_group(muzaiten_features_g2
        src/features/AnalysisSource.cpp src/features/ArtworkPdq.cpp src/features/QueryEmbedding.cpp
        src/features/QueryVectorCache.cpp src/features/SongIdentity.cpp)

    muzaiten_enable_unity_target(muzaiten_fs)
    muzaiten_unity_group(muzaiten_fs_g1 src/fs/FilePublish.cpp src/fs/MediaProbe.cpp src/fs/PathResolver.cpp)

    muzaiten_enable_unity_target(muzaiten_ipc)
    muzaiten_unity_group(muzaiten_ipc_g1
        src/ipc/IpcPolicy.cpp src/ipc/IpcServer.cpp src/ipc/IpcSocket.cpp src/ipc/RuntimeIpcClient.cpp)

    muzaiten_enable_unity_target(muzaiten_mpd_client)
    muzaiten_unity_group(muzaiten_mpd_client_g1 src/mpd/MpdClient.cpp src/mpd/MpdConfig.cpp)

    muzaiten_enable_unity_target(muzaiten_musicdata)
    muzaiten_unity_group(muzaiten_musicdata_g1
        src/musicdata/Cbor.cpp src/musicdata/PortableInput.cpp src/musicdata/RecordMerge.cpp
        src/musicdata/SharingProjection.cpp src/musicdata/TransformIO.cpp
        src/musicdata/Twin.cpp src/musicdata/TypeId.cpp)
    muzaiten_unity_group(muzaiten_musicdata_g2
        src/musicdata/ClaimGraph.cpp src/musicdata/DocumentTransform.cpp
        src/musicdata/Framing.cpp src/musicdata/PlaylistHistory.cpp)

    muzaiten_enable_unity_target(muzaiten_musicdata_adapter)
    muzaiten_unity_group(muzaiten_musicdata_adapter_g1
        src/musicdata/AdapterDatabase.cpp src/musicdata/AdapterIndex.cpp
        src/musicdata/AdapterRequest.cpp src/musicdata/AdapterViewGraph.cpp)

    muzaiten_enable_unity_target(muzaiten_native)
    muzaiten_unity_group(muzaiten_native_g1
        src/native/EventLoop.cpp src/native/HttpClient.cpp src/native/Json.cpp src/native/Process.cpp
        src/native/Sockets.cpp src/native/SqliteDb.cpp src/native/ThreadPool.cpp src/native/Utf8.cpp)
    muzaiten_unity_group(muzaiten_native_g2
        src/native/BackgroundHttpClient.cpp src/native/Crypto.cpp src/native/Fs.cpp
        src/native/Log.cpp src/native/NetAddr.cpp)

    muzaiten_enable_unity_target(muzaiten_playback)
    muzaiten_unity_group(muzaiten_playback_g1
        src/playback/AudioDeviceControl.cpp src/playback/GStreamerInit.cpp src/playback/GstPlaybackAnalysis.cpp
        src/playback/GstPlaybackTiming.cpp src/playback/HostStreamFetcher.cpp src/playback/OutputEndpointMonitor.cpp
        src/playback/PipeWireStreamWatch.cpp src/playback/StreamWatermarks.cpp)
    muzaiten_unity_group(muzaiten_playback_g2
        src/playback/DirectDeviceResolver.cpp src/playback/PlaybackProfileJson.cpp src/playback/StreamByteBuffer.cpp)

    muzaiten_enable_unity_target(muzaiten_player)
    muzaiten_unity_group(muzaiten_player_g1
        src/extensions/ServiceRouting.cpp src/player/LocalMediaResolver.cpp
        src/player/PlaybackSessionTracker.cpp src/player/PlaybackSourceBreaker.cpp)

    muzaiten_enable_unity_target(muzaiten_playlist)
    muzaiten_unity_group(muzaiten_playlist_g1
        src/playlist/PlaylistDropImportWorker.cpp src/playlist/PlaylistExport.cpp src/playlist/PlaylistImport.cpp
        src/playlist/PlaylistImportWorker.cpp src/playlist/PlaylistMatchIndex.cpp src/playlist/PlaylistMatcher.cpp
        src/playlist/PlaylistParseWorker.cpp src/playlist/import/YouTubeImport.cpp)

    muzaiten_enable_unity_target(muzaiten_reco)
    muzaiten_unity_group(muzaiten_reco_g1
        src/features/AudioAnalysisData.cpp src/reco/AffinityPool.cpp src/reco/GenreCuration.cpp
        src/reco/RadioSession.cpp src/reco/ReasonText.cpp src/reco/TasteProfileData.cpp
        src/reco/TrackScorer.cpp src/reco/WeightLearner.cpp)
    muzaiten_unity_group(muzaiten_reco_g2
        src/reco/ArtistRadio.cpp src/reco/RadioFilters.cpp src/reco/RadioMix.cpp src/reco/TasteProfile.cpp)

    muzaiten_enable_unity_target(muzaiten_runtime)
    muzaiten_unity_group(muzaiten_runtime_g1
        src/runtime/ImportService.cpp src/runtime/ArtworkTelemetry.cpp src/runtime/RuntimeIpcV2_Scrobble.cpp)
    muzaiten_unity_group(muzaiten_runtime_g2
        src/app/RadioPreparation.cpp src/extensions/ExtensionProcess.cpp src/extensions/ExtensionSecretVault.cpp)
    muzaiten_unity_group(muzaiten_runtime_g3
        src/app/LegacySource.cpp src/extensions/ExtensionCatalogueWire.cpp src/runtime/ObservedPlaylists.cpp)
    muzaiten_unity_group(muzaiten_runtime_g4
        src/app/StartupStorage.cpp src/extensions/ExtensionHost_Playlists.cpp
        src/extensions/ExtensionOutbox.cpp src/runtime/ObservedDraft.cpp)
    muzaiten_unity_group(muzaiten_runtime_g5
        src/extensions/ExtensionSecrets.cpp src/extensions/ObservationLookup.cpp
        src/runtime/OutputController.cpp src/runtime/RatingSyncService.cpp)
    muzaiten_unity_group(muzaiten_runtime_g6
        src/extensions/ExtensionArtworkWorker.cpp src/extensions/ExtensionManifest.cpp
        src/extensions/ExtensionMediaResolver.cpp src/runtime/RemotePlaylist.cpp
        src/runtime/ScanService.cpp src/scrobble/ScrobbleSessions.cpp)
    muzaiten_unity_group(muzaiten_runtime_g7
        src/app/DesktopControl.cpp src/app/SelectedHistory.cpp src/extensions/ExtensionSettings.cpp
        src/extensions/ExtensionTypes.cpp src/runtime/AnalysisService.cpp src/runtime/LibraryWriter.cpp
        src/runtime/PlaybackStateKeeper.cpp src/runtime/SnapshotPublisher.cpp)

    muzaiten_enable_unity_target(muzaiten_scanner)
    muzaiten_unity_group(muzaiten_scanner_g1
        src/domain/binding/LocalFileBinding.cpp src/scanner/FileRatingContainer.cpp src/scanner/PathMetadataGuesser.cpp
        src/scanner/RatingFilePublication.cpp src/scanner/RatingTagSyncWorker.cpp src/scanner/ScanDelivery.cpp
        src/scanner/ScanPipeline.cpp src/scanner/TagReader.cpp)
    muzaiten_unity_group(muzaiten_scanner_g2
        src/scanner/DirectoryExclusion.cpp src/scanner/DirectoryWalker.cpp src/scanner/FileRatingMirror.cpp
        src/scanner/LegacyScanStore.cpp src/scanner/ScanIngestService.cpp src/scanner/ScanStore.cpp
        src/scanner/TagRating.cpp src/scanner/TagRatingWriter.cpp)

    muzaiten_enable_unity_target(muzaiten_scrobble)
    muzaiten_unity_group(muzaiten_scrobble_g1
        src/scrobble/BackfillParse.cpp src/scrobble/HistoryWriter.cpp src/scrobble/LastFmApi.cpp
        src/scrobble/LastFmScrobbler.cpp src/scrobble/ListenBrainzHub.cpp src/scrobble/ListenBrainzUrl.cpp
        src/scrobble/ScrobbleDeliveryStore.cpp src/scrobble/ScrobbleDestination.cpp)
    muzaiten_unity_group(muzaiten_scrobble_g2
        src/scrobble/ListenBrainzScrobbler.cpp src/scrobble/PlayEventRecorder.cpp)

    muzaiten_enable_unity_target(muzaiten_search)
    muzaiten_unity_group(muzaiten_search_g1
        src/projections/CatalogueSnapshot.cpp src/search/IndexCache.cpp src/search/NarrowingCache.cpp
        src/search/SearchMatcher.cpp src/search/SearchQuery.cpp
        src/search/fold/FoldJapanese.cpp src/search/fold/FoldThai.cpp)
    muzaiten_unity_group(muzaiten_search_g2
        src/search/Exclusion.cpp src/search/RankConfig.cpp src/search/ResultRanker.cpp
        src/search/SearchIndex.cpp src/search/fold/FoldAbjad.cpp src/search/fold/FoldAlphabets.cpp
        src/search/fold/FoldKorean.cpp src/search/fold/FoldTibetan.cpp)
    muzaiten_unity_group(muzaiten_search_g3
        src/search/FuzzyMatch.cpp src/search/SearchRecord.cpp src/search/fold/FoldBrahmic.cpp)

    muzaiten_enable_unity_target(muzaiten_sql)
    muzaiten_unity_group(muzaiten_sql_g1 src/db/SqlUtil.cpp src/db/WalCheckpointer.cpp)

    muzaiten_enable_unity_target(muzaiten_store_paths)
    muzaiten_unity_group(muzaiten_store_paths_g1
        src/app/StoreGeneration.cpp src/app/StorePathChecks.cpp src/domain/CorePath.cpp)
endif()

# Installation (freedesktop integration). Lets distro packaging and `make dev`
# alike drop the binary plus a desktop entry, icon, and AppStream metadata into
# the standard prefix.
include(cmake/HanNotices.cmake)
muzaiten_install_han_notices("${CMAKE_CURRENT_SOURCE_DIR}" "${Python3_EXECUTABLE}")

install(TARGETS muzaiten
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
install(TARGETS muzaiten-artwork-signer muzaiten-umber
    RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/muzaiten"
)
install(TARGETS muzaiten-audio-verify
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/muzaiten"
)
file(RELATIVE_PATH MUZAITEN_RUNTIME_INSTALL_REL
    "/${CMAKE_INSTALL_LIBEXECDIR}/muzaiten"
    "/${CMAKE_INSTALL_BINDIR}/muzaiten"
)
install(CODE "
    set(_mzt_libexec_dir \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBEXECDIR}/muzaiten\")
    set(_mzt_link \"\${_mzt_libexec_dir}/muzaiten-runtime\")
    file(MAKE_DIRECTORY \"\${_mzt_libexec_dir}\")
    file(REMOVE \"\${_mzt_link}\")
    execute_process(
        COMMAND \"${CMAKE_COMMAND}\" -E create_symlink \"${MUZAITEN_RUNTIME_INSTALL_REL}\" \"\${_mzt_link}\"
        RESULT_VARIABLE _mzt_rc
    )
    if(NOT _mzt_rc EQUAL 0)
        message(FATAL_ERROR \"Failed to create muzaiten-runtime symlink at \${_mzt_link}\")
    endif()
    list(APPEND CMAKE_INSTALL_MANIFEST_FILES \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBEXECDIR}/muzaiten/muzaiten-runtime\")
")
# The standalone playlist-import helper (convert/youtube subcommands). Deployed
# to bin/ alongside the binaries so it shares the muzaiten* namespace and turns
# up under `muzaiten<Tab>`. PROGRAMS (not FILES) preserves its executable bit; a
# pure Python single-file tool, so no build target — just copied as-is.
install(PROGRAMS tools/playlist-import/muzaiten-import
    DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES packaging/org.11xx.muzaiten.desktop
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications
)
install(FILES packaging/org.11xx.muzaiten.metainfo.xml
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/metainfo
)
install(FILES packaging/org.11xx.muzaiten.svg
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps
)

# Uninstall: reverse the last `cmake --install` by deleting the files it
# recorded in install_manifest.txt. CMake ships no uninstall target, so wire up
# the conventional manifest-driven one. Prefix-agnostic — cleans whatever prefix
# was installed into (the user-space ~/.local default, /usr, a custom PREFIX).
if(NOT TARGET uninstall)
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmake_uninstall.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake
        IMMEDIATE @ONLY
    )
    add_custom_target(uninstall
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake
        COMMENT "Uninstalling files recorded in install_manifest.txt"
    )
endif()

option(MUZAITEN_RELEASE_FIXTURES "Use isolated test release keys and loopback transport" OFF)
if(MUZAITEN_RELEASE_FIXTURES)
    if(NOT BUILD_TESTING)
        message(FATAL_ERROR "Release fixtures require a test build")
    endif()
    set_property(SOURCE src/extensions/ExtensionReleaseStore.cpp
                        src/extensions/ExtensionActivationCheck.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS MUZAITEN_RELEASE_FIXTURES)
endif()
if(BUILD_TESTING)
    set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
    # Compile C++ test targets and test harnesses at -O1 (plus -g1 unless
    # MUZAITEN_FULL_DEBUG_INFO is ON, and never overriding Debug) so test
    # compilation stays fast and compact while production libraries keep their
    # configured optimization level.
    set(MUZAITEN_TEST_CXX_OPT_FLAGS
        $<$<AND:$<NOT:$<CONFIG:Debug>>,$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-O1>
    )
    if(NOT MUZAITEN_FULL_DEBUG_INFO)
        list(APPEND MUZAITEN_TEST_CXX_OPT_FLAGS
            $<$<AND:$<NOT:$<CONFIG:Debug>>,$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-g1>
        )
    endif()
    include(cmake/TestLibraries.cmake)
    add_subdirectory(tests)
    muzaiten_add_native_test(
        TARGET test_local_file_errors
        SOURCES tests/test_local_file_errors.cpp
        LIBS testlib::runtime
    )
    add_subdirectory(tests/musicdata)
    add_subdirectory(tests/domain)
    add_subdirectory(tests/bridge)
    include(tests/landing.cmake)
    add_dependencies(landing-inputs muzaiten-audio-verify)
    if(TARGET muzaiten_test_domain)
        add_dependencies(muzaiten_test_domain muzaiten-audio-verify)
    endif()
endif()
