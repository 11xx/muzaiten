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
if(NOT MUZAITEN_FULL_DEBUG_INFO)
    add_compile_options(
        $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:C>,$<C_COMPILER_ID:GNU,Clang>>:-g1>
        $<$<AND:$<CONFIG:RelWithDebInfo>,$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-g1>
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

# Compress DWARF debug sections in linked binaries and test helpers. Check the
# actual linker selected for this configuration, including the fast linker.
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

option(BUILD_TESTING "Build the verification suite and historical UI fixtures" OFF)
include(CTest)
find_package(Qt6 6.11 REQUIRED COMPONENTS Concurrent Core DBus Network Sql)
if(BUILD_TESTING)
    find_package(Qt6 6.11 REQUIRED COMPONENTS Gui Multimedia Widgets Test)
endif()
find_package(PNG REQUIRED)
find_package(JPEG REQUIRED)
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
find_package(nlohmann_json REQUIRED)
pkg_check_modules(Chromaprint REQUIRED IMPORTED_TARGET libchromaprint)
# Optional: lets the native PipeWire transport follow its stream's links, so
# a mixer move is kept for the next stream. Without it, Auto prefers the
# PulseAudio transport, which reports moves itself.
pkg_check_modules(PIPEWIRE IMPORTED_TARGET libpipewire-0.3)
set(MUZAITEN_ALLOCATOR "AUTO" CACHE STRING "Memory allocator: AUTO, MIMALLOC, JEMALLOC, SYSTEM")
set_property(CACHE MUZAITEN_ALLOCATOR PROPERTY STRINGS AUTO MIMALLOC JEMALLOC SYSTEM)
string(TOUPPER "${MUZAITEN_ALLOCATOR}" MUZAITEN_ALLOCATOR_UPPER)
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
if(NOT MUZAITEN_ALLOCATOR_UPPER MATCHES "^(AUTO|MIMALLOC|JEMALLOC|SYSTEM)$")
    message(FATAL_ERROR "Invalid MUZAITEN_ALLOCATOR='${MUZAITEN_ALLOCATOR}' (expected AUTO, MIMALLOC, JEMALLOC, or SYSTEM)")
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
target_link_libraries(muzaiten_musicdata_adapter PUBLIC muzaiten_musicdata PRIVATE ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB)

add_executable(mdm-conform src/musicdata/AdapterCommand.cpp src/musicdata/Conform.cpp src/musicdata/TransformCommand.cpp)
set_target_properties(mdm-conform PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(mdm-conform PRIVATE muzaiten_musicdata_adapter)

# Object files carry the ABI of the compiler and the Qt headers they saw, but a
# build tool decides what to recompile by comparing timestamps, and a package
# manager restores headers with their upstream build time. Upgrade Qt or the
# compiler and the new headers can be *older* than the objects built from the
# previous ones, so nothing recompiles, the stale objects link against the new
# libraries, and the result crashes inside untouched code. Recording the
# toolchain each configure turns that into a detectable fact: the marker file
# tells the build wrapper to recompile from scratch, and CMake reruns here
# whenever it reconfigures. The packaged dependencies are part of the identity
# because their headers carry the same timestamp hazard. Full version strings
# are deliberate: a spurious from-scratch build costs minutes, a stale-object
# crash costs a debugging session. A multi-module pkg-config lookup exposes each
# module's version as <PREFIX>_<module>_VERSION.
string(CONCAT MUZAITEN_TOOLCHAIN_ID
    "${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}-Qt${Qt6_VERSION}"
    "-TagLib${TAGLIB_VERSION}"
    "-AVFormat${FFMPEG_libavformat_VERSION}"
    "-AVCodec${FFMPEG_libavcodec_VERSION}"
    "-AVUtil${FFMPEG_libavutil_VERSION}"
    "-libsecret${SECRET_VERSION}"
    "-libsodium${SODIUM_VERSION}"
    "-Curl${CURL_VERSION}"
    "-Utf8proc${UTF8PROC_VERSION}"
    "-NlohmannJson${nlohmann_json_VERSION}"
    "-zstd${ZSTD_VERSION}"
    "-Chromaprint${Chromaprint_VERSION}"
    "-GStreamer${GSTREAMER_gstreamer-1.0_VERSION}"
    "-GStreamerAudio${GSTREAMER_gstreamer-audio-1.0_VERSION}"
    "-GStreamerPbutils${GSTREAMER_gstreamer-pbutils-1.0_VERSION}"
    "-GLib${GSTREAMER_glib-2.0_VERSION}"
    "-GObject${GSTREAMER_gobject-2.0_VERSION}"
    "-Allocator${MUZAITEN_ACTIVE_ALLOCATOR}")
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
    "Compiler, Qt, and packaged dependency versions the objects in this build directory were compiled against")

configure_file(
    src/core/Version.cpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/Version.cpp
    @ONLY
)

set(MUZAITEN_SOURCES
    src/app/main.cpp
    src/app/AppCore.cpp
    src/app/AppCore_Extensions.cpp
    src/app/AppCore_Ipc.cpp
    src/app/AppCore_Queue.cpp
    src/app/SelectedHistory.cpp
    src/app/RadioPreparation.cpp
    src/app/StartupStorage.cpp
    src/app/LegacySource.cpp
    src/app/LegacyConversion.cpp
    src/app/DemoScreens.cpp
    src/app/MuzaitenApplication.cpp
    src/app/ShutdownSignalGuard.cpp
    src/runtime/RuntimeIpcV2.cpp
    src/runtime/RuntimeIpcV2_Artwork.cpp
    src/runtime/RuntimeIpcV2_Extensions.cpp
    src/runtime/RuntimeIpcV2_Playlists.cpp
    src/runtime/RuntimeIpcV2_Queue.cpp
    src/runtime/RuntimeIpcV2_Scrobble.cpp
    src/core/AsyncResult.cpp
    src/core/GenreTags.cpp
    src/core/HumanQuantity.cpp
    src/core/AllocatorTuning.cpp
    src/core/MetadataBlob.cpp
    src/core/MusicSort.cpp
    src/core/Rating.cpp
    src/core/StreamRepresentation.cpp
    src/core/FileRatingObservation.cpp
    src/core/QueuePlaylistDiff.cpp
    src/core/SecretRedactor.cpp
    src/core/TrackDisplay.cpp
    src/projections/MappedProjection.cpp
    src/projections/FeaturesProjection.cpp
    src/db/Database.cpp
    src/db/SearchRevision.cpp
    src/db/PlaylistDatabase.cpp
    src/db/SettingsStore.cpp
    src/db/SqlUtil.cpp
    src/db/WalCheckpointer.cpp
    src/features/AnalysisSource.cpp
    src/features/AudioAnalysisData.cpp
    src/features/FeatureStore.cpp
    src/features/FeatureStoreLock.cpp
    src/features/FeatureStoreProvenance.cpp
    src/features/QualityRank.cpp
    src/features/QueryVectorCache.cpp
    src/features/SongIdentity.cpp
    src/fs/FilePublish.cpp
    src/fs/MediaProbe.cpp
    src/fs/PathResolver.cpp
    src/mpd/MpdConfig.cpp
    src/mpd/MpdClient.cpp
    src/mpd/MpdImportWorker.cpp
    src/ipc/IpcPolicy.cpp
    src/ipc/IpcServer.cpp
    src/ipc/IpcSocket.cpp
    src/ipc/RuntimeIpcClient.cpp
    src/mpris/MprisService.cpp
    src/player/PlaybackSourceBreaker.cpp
    src/player/PlayerCore.cpp
    src/projections/HistoryAffinityProjection.cpp
    src/reco/AffinityPool.cpp
    src/reco/ArtistRadio.cpp
    src/reco/RadioFilters.cpp
    src/reco/RadioMix.cpp
    src/reco/RadioProfile.cpp
    src/reco/RadioProfileExchange.cpp
    src/reco/RadioSession.cpp
    src/reco/ReasonText.cpp
    src/reco/GenreCuration.cpp
    src/reco/TasteProfile.cpp
    src/reco/RadioHistory.cpp
    src/reco/SelectedRadioLibrary.cpp
    src/reco/TasteProfileData.cpp
    src/reco/TrackScorer.cpp
    src/reco/WeightLearner.cpp
    src/reco/WeightLearnerData.cpp
    src/playback/AudioDeviceControl.cpp
    src/playback/DirectDeviceResolver.cpp
    src/playback/GStreamerInit.cpp
    src/playback/GStreamerPlaybackBackend.cpp
    src/playback/GstPlaybackAnalysis.cpp
    src/playback/GstPlaybackTiming.cpp
    src/playback/HostStreamFetcher.cpp
    src/playback/OutputEndpointMonitor.cpp
    src/playback/PipeWireStreamWatch.cpp
    src/playback/PlaybackProfileJson.cpp
    src/playback/QtPlaybackBackend.cpp
    src/playback/StreamByteBuffer.cpp
    src/playback/StreamWatermarks.cpp
    src/scanner/DirectoryExclusion.cpp
    src/scanner/DirectoryWalker.cpp
    src/scanner/PathMetadataGuesser.cpp
    src/scanner/ScanPipeline.cpp
    src/scanner/ArtworkCache.cpp
    src/scanner/ArtworkCodec.cpp
    src/scanner/LibraryScanner.cpp
    src/scanner/RatingTagSyncWorker.cpp
    src/scanner/TagRating.cpp
    src/scanner/FileRatingContainer.cpp
    src/scanner/FileRatingMirror.cpp
    src/scanner/TagReader.cpp
    src/scanner/TagRatingWriter.cpp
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
    src/search/SearchWorker.cpp
    src/ui/AlbumGrid.cpp
    src/ui/AlbumArtView.cpp
    src/ui/AudioAnalysisDialogs.cpp
    src/ui/ConditionEditor.cpp
    src/ui/NeighborColumnResizer.cpp
    src/ui/ResponsiveColumnLayout.cpp
    src/ui/ResponsiveColumnOptionsDialog.cpp
    src/ui/OverlayScrollBar.cpp
    src/ui/SmoothScroller.cpp
    src/ui/AlbumGridDelegate.cpp
    src/ui/AlbumArtFallback.cpp
    src/ui/ArtistSidebar.cpp
    src/ui/DenseTableDelegate.cpp
    src/ui/FileExplorerView.cpp
    src/ui/FileExplorerKeybindings.cpp
    src/ui/KeybindCatalog.cpp
    src/ui/KeybindingsDialog.cpp
    src/ui/TasteProfileDialog.cpp
    src/ui/GenreCurationDialog.cpp
    src/ui/LinkRootsDialog.cpp
    src/ui/ListeningHistoryPanel.cpp
    src/ui/MainWindow.cpp
    src/ui/NavigationBar.cpp
    src/ui/RecoveryFolderDialog.cpp
    src/ui/CheckpointRestoreDialog.cpp
    src/ui/LegacyAdoptionDialog.cpp
    src/ui/ScanController.cpp
    src/ui/ScrobblersPanel.cpp
    src/ui/ScrobblingDialog.cpp
    src/ui/MenuHighlightStyle.cpp
    src/ui/StickyMenu.cpp
    src/ui/ToggleSwitch.cpp
    src/ui/ScrobbleUploadDispatcher.cpp
    src/ui/RatingSyncController.cpp
    src/ui/ViewStatePersistence.cpp
    src/ui/QueueSnapshotStore.cpp
    src/ui/MusicExplorerView.cpp
    src/playlist/PlaylistExport.cpp
    src/playlist/PlaylistImport.cpp
    src/playlist/PlaylistImportWorker.cpp
    src/playlist/PlaylistParseWorker.cpp
    src/playlist/PlaylistDropImportWorker.cpp
    src/playlist/PlaylistMatchIndex.cpp
    src/playlist/PlaylistMatcher.cpp
    src/playlist/import/YouTubeImport.cpp
    src/ui/MainPanelKeybindings.cpp
    src/ui/NavigableTableView.cpp
    src/ui/PanelOrderDialog.cpp
    src/ui/PlaybackProfileDialog.cpp
    src/ui/PlaybackResumeDialog.cpp
    src/ui/ArtworkCacheDialog.cpp
    src/ui/StopAfterDialog.cpp
    src/ui/PanelSearchBar.cpp
    src/ui/PanelSearchController.cpp
    src/ui/PlayerBar.cpp
    src/ui/RadioCustomizationDialog.cpp
    src/ui/PlaylistAddDialog.cpp
    src/ui/PlaylistImportDialog.cpp
    src/ui/QueuePlaylistDiffDialog.cpp
    src/ui/PlaylistView.cpp
    src/ui/QueueKeybindings.cpp
    src/ui/QueueScreen.cpp
    src/ui/QueueStore.cpp
    src/ui/QueueTable.cpp
    src/ui/ReadFailureBanner.cpp
    src/ui/RemoteRuntimeShell.cpp
    src/ui/RemoteRuntimeWindow.cpp
    src/ui/RankingDialog.cpp
    src/ui/ReorderableTableWidget.cpp
    src/ui/RowReorderSupport.cpp
    src/ui/RightSidebar.cpp
    src/ui/SettingsDialogSupport.cpp
    src/ui/SearchResultDelegate.cpp
    src/ui/SearchResultsModel.cpp
    src/ui/SearchView.cpp
    src/ui/SemanticSearchData.cpp
    src/ui/SemanticSearchDialog.cpp
    src/features/QueryEmbedding.cpp
    src/ui/SourceDirectoriesDialog.cpp
    src/ui/StarRating.cpp
    src/ui/StarRatingDelegate.cpp
    src/ui/TableViewState.cpp
    src/ui/TrackMenuSections.cpp
    src/ui/TrackPropertiesDialog.cpp
    src/ui/TrackTable.cpp
    src/ui/ViewKeyReferences.cpp
    src/ui/trackinfo/TrackInfoPanel.cpp
    src/ui/trackinfo/TrackInfoSettings.cpp
    src/ui/trackinfo/TrackInfoSettingsDialog.cpp
    resources/resources.qrc
)

set(MUZAITEN_HEADERS
    src/app/AppCore.h
    src/app/RadioPreparation.h
    src/app/AppPaths.h
    src/app/DemoScreens.h
    src/app/MuzaitenApplication.h
    src/app/ShutdownSignalGuard.h
    src/runtime/RuntimeIpcV2.h
    src/core/Album.h
    src/core/Artist.h
    src/core/GenreTags.h
    src/core/HumanQuantity.h
    src/core/MetadataBlob.h
    src/core/MusicBrainzIds.h
    src/core/MusicSort.h
    src/core/Playlist.h
    src/core/Rating.h
    src/core/ScanRoot.h
    src/core/Track.h
    src/db/Database.h
    src/db/PlaylistDatabase.h
    src/db/SettingsStore.h
    src/db/Schema.h
    src/db/WalCheckpointer.h
    src/features/AudioAnalysisData.h
    src/features/FeatureStore.h
    src/features/FeatureStoreIndexes.h
    src/features/FeatureStoreLock.h
    src/features/QualityRank.h
    src/features/SongIdentity.h
    src/fs/FilePublish.h
    src/fs/LinkRoot.h
    src/mpd/MpdConfig.h
    src/mpd/MpdClient.h
    src/mpd/MpdTrack.h
    src/mpd/MpdImportWorker.h
    src/ipc/IpcPolicy.h
    src/ipc/IpcServer.h
    src/ipc/IpcSocket.h
    src/mpris/MprisService.h
    src/player/PlayerCore.h
    src/playback/AudioDeviceControl.h
    src/playback/DirectDeviceResolver.h
    src/playback/OutputEndpointMonitor.h
    src/playback/PipeWireStreamWatch.h
    src/playback/PlaybackBackend.h
    src/playback/PlaybackProfileJson.h
    src/playback/PlaybackTypes.h
    src/playback/GStreamerInit.h
    src/playback/GStreamerPlaybackBackend.h
    src/playback/HostStreamFetcher.h
    src/playback/QtPlaybackBackend.h
    src/playback/StreamByteBuffer.h
    src/playback/StreamWatermarks.h
    src/reco/AffinityPool.h
    src/reco/ArtistRadio.h
    src/reco/GenreCuration.h
    src/reco/RadioMix.h
    src/reco/TasteProfile.h
    src/reco/TrackScorer.h
    src/reco/WeightLearner.h
    src/reco/WeightLearnerData.h
    src/scanner/ArtworkCache.h
    src/scanner/ArtworkCodec.h
    src/scanner/ArtworkImage.h
    src/scanner/ArtworkSizing.h
    src/scanner/DirectoryWalker.h
    src/scanner/LibraryScanner.h
    src/scanner/PathMetadataGuesser.h
    src/scanner/RatingTagSyncWorker.h
    src/scanner/ScanPipeline.h
    src/scanner/TagRating.h
    src/scanner/TagReader.h
    src/scanner/TagRatingWriter.h
    src/playlist/PlaylistImport.h
    src/playlist/PlaylistImportWorker.h
    src/playlist/PlaylistParseWorker.h
    src/playlist/PlaylistMatcher.h
    src/playlist/import/YouTubeImport.h
    src/scrobble/BackfillParse.h
    src/scrobble/LastFmApi.h
    src/scrobble/LastFmCredentials.h
    src/scrobble/LastFmScrobbler.h
    src/scrobble/ListenBrainzHub.h
    src/scrobble/ListenBrainzScrobbler.h
    src/scrobble/ListenBrainzUrl.h
    src/scrobble/ScrobbleDestination.h
    src/ui/ScrobblersPanel.h
    src/ui/ScrobblingDialog.h
    src/ui/MenuHighlightStyle.h
    src/ui/StickyMenu.h
    src/ui/ToggleSwitch.h
    src/ui/ScrobbleUploadDispatcher.h
    src/scrobble/ListenHistoryStore.h
    src/scrobble/ListenTracker.h
    src/scrobble/ScrobbleBackfill.h
    src/search/Exclusion.h
    src/search/FuzzyMatch.h
    src/search/IndexCache.h
    src/search/RankConfig.h
    src/search/ResultRanker.h
    src/search/SearchIndex.h
    src/search/NarrowingCache.h
    src/search/SearchMatcher.h
    src/search/SearchQuery.h
    src/search/SearchRecord.h
    src/search/SearchWorker.h
    src/ui/AlbumGrid.h
    src/ui/AlbumGridDelegate.h
    src/ui/AlbumArtView.h
    src/ui/AudioAnalysisDialogs.h
    src/ui/ConditionEditor.h
    src/ui/NeighborColumnResizer.h
    src/ui/ResponsiveColumnLayout.h
    src/ui/ResponsiveColumnOptionsDialog.h
    src/ui/OverlayScrollBar.h
    src/ui/SmoothScroller.h
    src/ui/AlbumArtFallback.h
    src/ui/ArtistSidebar.h
    src/ui/DenseTableDelegate.h
    src/ui/FileExplorerView.h
    src/ui/FileExplorerKeybindings.h
    src/ui/KeybindingsDialog.h
    src/ui/TasteProfileDialog.h
    src/ui/GenreCurationDialog.h
    src/ui/LinkRootsDialog.h
    src/ui/ListeningHistoryPanel.h
    src/ui/KeyBindingTypes.h
    src/ui/MainWindow.h
    src/ui/MusicExplorerView.h
    src/ui/MainPanelKeybindings.h
    src/ui/NavigableTableView.h
    src/ui/PanelSearchBar.h
    src/ui/PanelSearchController.h
    src/ui/PanelOrderDialog.h
    src/ui/PlaybackProfileDialog.h
    src/ui/PlaybackResumeDialog.h
    src/ui/ArtworkCacheDialog.h
    src/ui/ArtworkImageQt.h
    src/ui/StopAfterDialog.h
    src/ui/PlayerBar.h
    src/ui/RadioCustomizationDialog.h
    src/reco/RadioProfile.h
    src/reco/RadioProfileExchange.h
    src/ui/PlaylistAddDialog.h
    src/ui/HeaderLabelStyle.h
    src/ui/PanelBorderStyle.h
    src/ui/PlaylistImportDialog.h
    src/ui/QueuePlaylistDiffDialog.h
    src/ui/PlaylistView.h
    src/ui/QueueKeybindings.h
    src/ui/QueueScreen.h
    src/ui/QueueStore.h
    src/ui/QueueTable.h
    src/ui/ReadFailureBanner.h
    src/ui/RemoteRuntimeShell.h
    src/ui/RemoteRuntimeWindow.h
    src/ui/RankingDialog.h
    src/ui/ReorderableTableWidget.h
    src/ui/RightSidebar.h
    src/ui/SettingsDialogSupport.h
    src/ui/SearchResultDelegate.h
    src/ui/SearchResultsModel.h
    src/ui/SearchView.h
    src/ui/SourceDirectoriesDialog.h
    src/ui/SplitterPersistence.h
    src/ui/StarRating.h
    src/ui/StarRatingDelegate.h
    src/ui/TableViewState.h
    src/ui/TrackPropertiesDialog.h
    src/ui/TrackTable.h
    src/ui/UiMetrics.h
    src/ui/trackinfo/TrackInfoPanel.h
    src/ui/trackinfo/TrackInfoSettings.h
    src/ui/trackinfo/TrackInfoSettingsDialog.h
)

set(MUZAITEN_CORE_SOURCES
    src/core/TimingHistory.cpp
    src/app/ShutdownSignalGuard.cpp
    src/app/StoreGeneration.cpp
    src/core/AsyncResult.h
    src/core/AsyncResult.cpp
    src/core/MediaRef.cpp
    src/core/PlainText.cpp
    src/core/ThreadGuard.cpp
    src/core/GenreTags.cpp
    src/core/HumanQuantity.cpp
    src/core/AllocatorTuning.cpp
    src/core/MetadataBlob.cpp
    src/core/MusicSort.cpp
    src/core/Rating.cpp
    src/core/StreamRepresentation.cpp
    src/core/FileRatingObservation.cpp
    src/core/QueuePlaylistDiff.cpp
    src/core/SecretRedactor.cpp
    src/core/TrackDisplay.cpp
    src/projections/MappedProjection.cpp
    src/fs/FilePublish.cpp
    src/fs/MediaProbe.cpp
    src/fs/PathResolver.cpp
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

set(MUZAITEN_MPD_SOURCES
    src/mpd/MpdClient.cpp
    src/mpd/MpdConfig.cpp
    src/mpd/MpdImportWorker.cpp
)

set(MUZAITEN_MPRIS_SOURCES
    src/mpris/MprisService.cpp
)

# These sources have narrow, reusable UI dependencies. Keeping them separate
# lets widget tests link delegates, navigation helpers, and data adapters
# without pulling in the application's view hierarchy.
set(MUZAITEN_UI_SUPPORT_SOURCES
    src/ui/AlbumArtFallback.cpp
    src/ui/ConditionEditor.cpp
    src/ui/DenseTableDelegate.cpp
    src/ui/FileExplorerKeybindings.cpp
    src/ui/KeybindCatalog.cpp
    src/ui/MainPanelKeybindings.cpp
    src/ui/MenuHighlightStyle.cpp
    src/ui/NavigableTableView.cpp
    src/ui/NeighborColumnResizer.cpp
    src/ui/OverlayScrollBar.cpp
    src/ui/SmoothScroller.cpp
    src/ui/QueueKeybindings.cpp
    src/ui/ReadFailureBanner.cpp
    src/ui/ReorderableTableWidget.cpp
    src/ui/ResponsiveColumnLayout.cpp
    src/ui/ResponsiveColumnOptionsDialog.cpp
    src/ui/RowReorderSupport.cpp
    src/ui/ScrobbleUploadDispatcher.cpp
    src/ui/SemanticSearchData.cpp
    src/ui/SettingsDialogSupport.cpp
    src/ui/StarRating.cpp
    src/ui/StarRatingDelegate.cpp
    src/ui/StickyMenu.cpp
    src/ui/TableViewState.cpp
    src/ui/ToggleSwitch.cpp
    src/ui/trackinfo/TrackInfoSettings.cpp
    src/ui/trackinfo/TrackInfoSettingsDialog.cpp
    src/ui/TrackMenuSections.cpp
)

set(MUZAITEN_UI_LIBRARY_SOURCES
    src/ui/AlbumGrid.cpp
    src/ui/AlbumGridDelegate.cpp
    src/ui/MusicExplorerView.cpp
)

set(MUZAITEN_UI_TABLE_SOURCES
    src/ui/CatalogueTrackTable.cpp
    src/ui/PlaylistView.cpp
    src/ui/QueueScreen.cpp
    src/ui/QueueStore.cpp
    src/ui/QueueTable.cpp
    src/ui/TrackTable.cpp
)

set(MUZAITEN_UI_SEARCH_SOURCES
    src/ui/PanelSearchBar.cpp
    src/ui/PanelSearchController.cpp
    src/ui/SearchResultDelegate.cpp
    src/ui/SearchResultsModel.cpp
    src/ui/SearchView.cpp
)

set(MUZAITEN_UI_SCROBBLE_SOURCES
    src/ui/ListeningHistoryPanel.cpp
    src/ui/ScrobblersPanel.cpp
    src/ui/ScrobblingDialog.cpp
)

set(MUZAITEN_UI_DIALOG_SOURCES
    src/ui/AudioAnalysisDialogs.cpp
    src/ui/TasteProfileDialog.cpp
    src/ui/GenreCurationDialog.cpp
    src/ui/KeybindingsDialog.cpp
    src/ui/LinkRootsDialog.cpp
    src/ui/PanelOrderDialog.cpp
    src/ui/PlaybackProfileDialog.cpp
    src/ui/PlaybackResumeDialog.cpp
    src/ui/PlaylistAddDialog.cpp
    src/ui/PlaylistImportDialog.cpp
    src/ui/QueuePlaylistDiffDialog.cpp
    src/ui/RankingDialog.cpp
    src/ui/SemanticSearchDialog.cpp
    src/ui/SourceDirectoriesDialog.cpp
    src/ui/ArtworkCacheDialog.cpp
    src/ui/StopAfterDialog.cpp
    src/ui/TrackPropertiesDialog.cpp
    src/ui/ViewKeyReferences.cpp
    src/ui/trackinfo/TrackInfoPanel.cpp
)

set(MUZAITEN_UI_SOURCES)
set(MUZAITEN_UI_APP_SOURCES
    src/ui/DesktopShell.cpp
    src/ui/ExtensionsDialog.cpp
    src/ui/ExtensionCatalogueView.cpp
    src/ui/ScrobbleCredentialsDialog.cpp
    src/ui/VaultPrompt.cpp
    src/ui/StallProbe.cpp
    src/ui/AsyncUiWork.h
    src/ui/AlbumArtView.cpp
    src/ui/ArtistSidebar.cpp
    src/ui/FileExplorerView.cpp
    src/ui/MainWindow.cpp
    src/ui/NavigationBar.cpp
    src/ui/RecoveryFolderDialog.cpp
    src/ui/CheckpointRestoreDialog.cpp
    src/ui/LegacyAdoptionDialog.cpp
    src/ui/PlayerBar.cpp
    src/ui/QueueSnapshotStore.cpp
    src/ui/RadioCustomizationDialog.cpp
    src/ui/RatingSyncController.cpp
    src/ui/RemoteRuntimeShell.cpp
    src/ui/RemoteRuntimeWindow.cpp
    src/ui/RightSidebar.cpp
    src/ui/ScanController.cpp
    src/ui/ViewStatePersistence.cpp
)
foreach(_source IN LISTS MUZAITEN_SOURCES)
    if(_source MATCHES "^src/ui/.*\\.cpp$")
        list(APPEND MUZAITEN_UI_SOURCES "${_source}")
    endif()
endforeach()
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_SUPPORT_SOURCES})
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_LIBRARY_SOURCES})
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_TABLE_SOURCES})
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_SEARCH_SOURCES})
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_SCROBBLE_SOURCES})
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_DIALOG_SOURCES})
list(REMOVE_ITEM MUZAITEN_UI_SOURCES ${MUZAITEN_UI_APP_SOURCES})
if(MUZAITEN_UI_SOURCES)
    message(FATAL_ERROR "UI sources have no library owner: ${MUZAITEN_UI_SOURCES}")
endif()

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
set(MUZAITEN_APPLICATION_SOURCES
    src/app/DemoScreens.cpp
    src/app/MuzaitenApplication.cpp
)

set(MUZAITEN_UNASSIGNED_SOURCES ${MUZAITEN_SOURCES})
list(REMOVE_ITEM MUZAITEN_UNASSIGNED_SOURCES
    src/app/main.cpp
    src/extensions/CatalogueObservation.cpp
    resources/resources.qrc
    ${MUZAITEN_CORE_SOURCES}
    ${MUZAITEN_SEARCH_SOURCES}
    src/search/SearchWorker.cpp
    ${MUZAITEN_DB_SOURCES}
    ${MUZAITEN_SQL_SOURCES}
    ${MUZAITEN_FEATURES_SOURCES}
    ${MUZAITEN_RECO_SOURCES}
    ${MUZAITEN_SCROBBLE_SOURCES}
    ${MUZAITEN_PLAYLIST_SOURCES}
    ${MUZAITEN_PLAYER_SOURCES}
    ${MUZAITEN_PLAYBACK_SOURCES}
    ${MUZAITEN_SCANNER_SOURCES}
    ${MUZAITEN_IPC_SOURCES}
    ${MUZAITEN_MPD_SOURCES}
    ${MUZAITEN_MPRIS_SOURCES}
    ${MUZAITEN_UI_SUPPORT_SOURCES}
    ${MUZAITEN_UI_LIBRARY_SOURCES}
    ${MUZAITEN_UI_TABLE_SOURCES}
    ${MUZAITEN_UI_SEARCH_SOURCES}
    ${MUZAITEN_UI_SCROBBLE_SOURCES}
    ${MUZAITEN_UI_DIALOG_SOURCES}
    ${MUZAITEN_UI_APP_SOURCES}
    ${MUZAITEN_APPLICATION_SOURCES}
    ${MUZAITEN_RUNTIME_SOURCES}
    ${MUZAITEN_ARTWORK_SOURCES}
    src/playback/QtPlaybackBackend.cpp
)
if(MUZAITEN_UNASSIGNED_SOURCES)
    message(FATAL_ERROR "Application sources have no library owner: ${MUZAITEN_UNASSIGNED_SOURCES}")
endif()

function(muzaiten_configure_library target)
    target_include_directories(${target} PUBLIC
        src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_compile_features(${target} PUBLIC cxx_std_26)
    target_compile_options(${target} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
endfunction()

function(muzaiten_configure_executable target)
    target_include_directories(${target} PRIVATE
        src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_compile_features(${target} PRIVATE cxx_std_26)
    target_compile_options(${target} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
endfunction()

# Shared precompiled header anchor for Qt6-bearing C++ libraries (-fPIC).
# Kept as an OBJECT library so it produces no archive and stays out of
# TestLibraries.cmake. The anchor source is written only when missing so
# reconfiguring does not bump its timestamp and invalidate the PCH.
set(MUZAITEN_QT_PCH_ANCHOR "${CMAKE_CURRENT_BINARY_DIR}/generated/qt_pch_anchor.cpp")
if(NOT EXISTS "${MUZAITEN_QT_PCH_ANCHOR}")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
    file(WRITE "${MUZAITEN_QT_PCH_ANCHOR}"
        "// Anchor translation unit for the shared Qt6 Core precompiled header.\n")
endif()
add_library(muzaiten_qt_pch OBJECT "${MUZAITEN_QT_PCH_ANCHOR}")
muzaiten_configure_library(muzaiten_qt_pch)
target_link_libraries(muzaiten_qt_pch PRIVATE Qt6::Core)
target_compile_options(muzaiten_qt_pch PRIVATE
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-pthread>
)
target_precompile_headers(muzaiten_qt_pch PRIVATE
    <QByteArray>
    <QCryptographicHash>
    <QDateTime>
    <QDir>
    <QFile>
    <QFileInfo>
    <QHash>
    <QJsonArray>
    <QJsonDocument>
    <QJsonObject>
    <QJsonValue>
    <QList>
    <QMap>
    <QObject>
    <QPointer>
    <QRegularExpression>
    <QSet>
    <QString>
    <QStringList>
    <QTimer>
    <QUrl>
    <QUuid>
    <QVector>
    <algorithm>
    <cstdint>
    <filesystem>
    <functional>
    <memory>
    <optional>
    <string>
    <string_view>
    <unordered_map>
    <variant>
    <vector>
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
    target_compile_options(muzaiten_qt_pch PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fpch-preprocess>)
endif()

function(muzaiten_use_qt_pch target)
    target_precompile_headers(${target} REUSE_FROM muzaiten_qt_pch)
    target_compile_options(${target} PRIVATE
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU,Clang>>:-pthread>
    )
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fpch-preprocess>)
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

add_library(muzaiten_store_paths STATIC
    src/app/AppPaths.cpp src/app/StorePathChecks.cpp src/domain/CorePath.cpp)
muzaiten_configure_library(muzaiten_store_paths)
muzaiten_use_qt_pch(muzaiten_store_paths)
target_link_libraries(muzaiten_store_paths PUBLIC Qt6::Core PRIVATE muzaiten_musicdata ${MUZAITEN_SQLITE_TARGET})

add_library(muzaiten_domain STATIC
    src/domain/CoreStore.cpp
    src/domain/CoreCommands.cpp
    src/domain/IdentityConversion.cpp
    src/domain/CheckpointGenreSettings.cpp
    src/domain/CorePlaylists.cpp
    src/domain/RatingIntents.cpp
    src/domain/RatingPublicationProof.cpp
    src/domain/FilePlacements.cpp
    src/domain/FileCaptures.cpp
    src/scanner/FileTagObservation.cpp
    src/extensions/CatalogueObservation.cpp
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
muzaiten_configure_library(muzaiten_domain)
muzaiten_use_qt_pch(muzaiten_domain)
target_link_libraries(muzaiten_domain PUBLIC muzaiten_musicdata muzaiten_store_paths
    PRIVATE muzaiten_core ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB PkgConfig::TAGLIB PkgConfig::FFMPEG)

function(muzaiten_require_headless target visited)
    if(target IN_LIST visited)
        return()
    endif()
    list(APPEND visited "${target}")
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
                muzaiten_require_headless("${dependency}" "${visited}")
            endif()
        endforeach()
    endforeach()
endfunction()

function(muzaiten_require_qt_free target visited)
    if(target IN_LIST visited)
        return()
    endif()
    list(APPEND visited "${target}")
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
                muzaiten_require_qt_free("${dependency}" "${visited}")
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

add_library(muzaiten_native STATIC
    src/native/Crypto.cpp
    src/native/EventLoop.cpp
    src/native/Fs.cpp
    src/native/HttpClient.cpp
    src/native/Process.cpp
    src/native/SqliteDb.cpp
    src/native/ThreadPool.cpp
    src/native/Utf8.cpp
)
set_target_properties(muzaiten_native PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_library(muzaiten_native)
target_link_libraries(muzaiten_native
    PUBLIC
        nlohmann_json::nlohmann_json
    PRIVATE
        ${MUZAITEN_SQLITE_TARGET}
        PkgConfig::CURL
        PkgConfig::SODIUM
        PkgConfig::UTF8PROC
        pthread
)
muzaiten_require_qt_free(muzaiten_native "")

add_library(muzaiten_core STATIC ${MUZAITEN_CORE_SOURCES})
set_target_properties(muzaiten_core PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_core)
muzaiten_use_qt_pch(muzaiten_core)
target_link_libraries(muzaiten_core PUBLIC muzaiten_helper_paths muzaiten_store_paths Qt6::Core ${MUZAITEN_ALLOCATOR_TARGET} PRIVATE PkgConfig::ZSTD)
if(MUZAITEN_ACTIVE_ALLOCATOR STREQUAL "mimalloc")
    target_compile_definitions(muzaiten_core PUBLIC MUZAITEN_HAVE_MIMALLOC=1)
elseif(MUZAITEN_ACTIVE_ALLOCATOR STREQUAL "jemalloc")
    target_compile_definitions(muzaiten_core PUBLIC MUZAITEN_HAVE_JEMALLOC=1)
endif()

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
muzaiten_configure_library(muzaiten_search)
muzaiten_use_qt_pch(muzaiten_search)
target_link_libraries(muzaiten_search PUBLIC muzaiten_core Qt6::Core PRIVATE Qt6::Sql)

add_library(muzaiten_sql STATIC ${MUZAITEN_SQL_SOURCES})
muzaiten_configure_library(muzaiten_sql)
muzaiten_use_qt_pch(muzaiten_sql)
target_link_libraries(muzaiten_sql PUBLIC Qt6::Core Qt6::Sql PRIVATE ${MUZAITEN_SQLITE_TARGET})

add_library(muzaiten_db STATIC ${MUZAITEN_DB_SOURCES})
set_target_properties(muzaiten_db PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_db)
muzaiten_use_qt_pch(muzaiten_db)
target_link_libraries(muzaiten_db PUBLIC muzaiten_core muzaiten_search muzaiten_sql Qt6::Core Qt6::Sql)

add_library(muzaiten_features STATIC ${MUZAITEN_FEATURES_SOURCES})
muzaiten_configure_library(muzaiten_features)
muzaiten_use_qt_pch(muzaiten_features)
target_link_libraries(muzaiten_features PUBLIC muzaiten_core Qt6::Core Qt6::Sql PRIVATE muzaiten_sql)

add_library(muzaiten_audio_fingerprint STATIC src/features/AudioFingerprint.cpp)
muzaiten_configure_library(muzaiten_audio_fingerprint)
muzaiten_use_qt_pch(muzaiten_audio_fingerprint)
target_link_libraries(muzaiten_audio_fingerprint PUBLIC Qt6::Core PRIVATE PkgConfig::Chromaprint ${MUZAITEN_SQLITE_TARGET})

add_library(muzaiten_authority STATIC src/authority/AuthorityClient.cpp)
muzaiten_configure_library(muzaiten_authority)
muzaiten_use_qt_pch(muzaiten_authority)
target_link_libraries(muzaiten_authority PUBLIC muzaiten_domain muzaiten_audio_fingerprint Qt6::Core Qt6::Network PRIVATE muzaiten_version PkgConfig::GLIB)

add_library(muzaiten_reco STATIC ${MUZAITEN_RECO_SOURCES})
muzaiten_configure_library(muzaiten_reco)
muzaiten_use_qt_pch(muzaiten_reco)
target_link_libraries(muzaiten_reco PUBLIC muzaiten_core Qt6::Core PRIVATE muzaiten_catalogue_search muzaiten_db muzaiten_domain muzaiten_features Qt6::Sql PkgConfig::GLIB)

add_library(muzaiten_scrobble STATIC ${MUZAITEN_SCROBBLE_SOURCES})
set_target_properties(muzaiten_scrobble PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_scrobble)
muzaiten_use_qt_pch(muzaiten_scrobble)
target_link_libraries(muzaiten_scrobble
    PUBLIC muzaiten_core muzaiten_native Qt6::Core Qt6::Network
    PRIVATE muzaiten_version muzaiten_sql muzaiten_musicdata)

add_library(muzaiten_playlist STATIC ${MUZAITEN_PLAYLIST_SOURCES})
set_target_properties(muzaiten_playlist PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_playlist)
muzaiten_use_qt_pch(muzaiten_playlist)
target_link_libraries(muzaiten_playlist PUBLIC
    muzaiten_core
    muzaiten_search
    muzaiten_db
    Qt6::Core
)

add_library(muzaiten_player STATIC ${MUZAITEN_PLAYER_SOURCES})
set_target_properties(muzaiten_player PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_player)
muzaiten_use_qt_pch(muzaiten_player)
target_link_libraries(muzaiten_player PUBLIC muzaiten_core Qt6::Core PRIVATE muzaiten_musicdata PkgConfig::GLIB)

add_library(muzaiten_playback STATIC ${MUZAITEN_PLAYBACK_SOURCES})
set_target_properties(muzaiten_playback PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_playback)
muzaiten_use_qt_pch(muzaiten_playback)
target_link_libraries(muzaiten_playback PUBLIC muzaiten_core Qt6::Core PRIVATE muzaiten_audio_fingerprint Qt6::Network PkgConfig::GSTREAMER)
if(PIPEWIRE_FOUND)
    target_link_libraries(muzaiten_playback PRIVATE PkgConfig::PIPEWIRE)
    target_compile_definitions(muzaiten_playback PRIVATE MUZAITEN_HAVE_PIPEWIRE=1)
endif()

add_library(muzaiten_scanner STATIC ${MUZAITEN_SCANNER_SOURCES}
    src/domain/binding/LocalFileBinding.cpp)
set_target_properties(muzaiten_scanner PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_scanner)
muzaiten_use_qt_pch(muzaiten_scanner)
target_link_libraries(muzaiten_scanner PUBLIC
    muzaiten_core
    muzaiten_db
    Qt6::Core
    Qt6::Sql
    PRIVATE PkgConfig::TAGLIB PkgConfig::GLIB muzaiten_domain muzaiten_musicdata
)

add_library(muzaiten_ipc STATIC ${MUZAITEN_IPC_SOURCES})
set_target_properties(muzaiten_ipc PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_ipc)
muzaiten_use_qt_pch(muzaiten_ipc)
target_link_libraries(muzaiten_ipc PUBLIC muzaiten_core Qt6::Core Qt6::Network)

add_library(muzaiten_mpd STATIC ${MUZAITEN_MPD_SOURCES})
set_target_properties(muzaiten_mpd PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_mpd)
muzaiten_use_qt_pch(muzaiten_mpd)
target_link_libraries(muzaiten_mpd PUBLIC muzaiten_core Qt6::Core Qt6::Network PRIVATE muzaiten_db)

add_library(muzaiten_mpris STATIC ${MUZAITEN_MPRIS_SOURCES})
set_target_properties(muzaiten_mpris PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_mpris)
muzaiten_use_qt_pch(muzaiten_mpris)
target_link_libraries(muzaiten_mpris PUBLIC muzaiten_core muzaiten_player Qt6::Core Qt6::DBus PRIVATE muzaiten_db)

add_library(muzaiten_catalogue_search STATIC
    src/projections/CatalogueCompiler.cpp
    src/runtime/LocalCatalogue.cpp
    src/search/SearchSource.cpp
    src/search/SearchWorker.cpp
)
set_target_properties(muzaiten_catalogue_search PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_catalogue_search)
muzaiten_use_qt_pch(muzaiten_catalogue_search)
target_link_libraries(muzaiten_catalogue_search
    PUBLIC muzaiten_db muzaiten_domain muzaiten_scanner muzaiten_search
    PRIVATE PkgConfig::GLIB
)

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
set_target_properties(muzaiten_artwork PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_artwork)
muzaiten_use_qt_pch(muzaiten_artwork)
target_link_libraries(muzaiten_artwork
    PUBLIC muzaiten_core Qt6::Core Qt6::Sql
    PRIVATE PkgConfig::TAGLIB PNG::PNG JPEG::JPEG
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
muzaiten_require_headless(muzaiten_artwork "")

# ExtensionSecrets.cpp must include <libsecret/secret.h> (GLib/GIO, whose
# structs use a `signals` field) before Qt's keyword macros are defined.
set_source_files_properties(src/extensions/ExtensionSecrets.cpp PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON
)
add_library(muzaiten_runtime STATIC ${MUZAITEN_RUNTIME_SOURCES})
set_target_properties(muzaiten_runtime PROPERTIES AUTOMOC ON)
muzaiten_configure_library(muzaiten_runtime)
muzaiten_use_qt_pch(muzaiten_runtime)
qt_add_resources(muzaiten_runtime extension_release_worker PREFIX "/release"
    BASE src/extensions FILES src/extensions/release_worker.py)
target_link_libraries(muzaiten_runtime PUBLIC
    muzaiten_artwork
    muzaiten_artwork_engine
    muzaiten_core muzaiten_audio_fingerprint muzaiten_catalogue_search muzaiten_db muzaiten_features muzaiten_ipc muzaiten_mpd
    muzaiten_mpris muzaiten_native muzaiten_player muzaiten_playback muzaiten_playlist
    muzaiten_reco muzaiten_scanner muzaiten_scrobble muzaiten_search
    Qt6::Core Qt6::Concurrent Qt6::DBus Qt6::Network Qt6::Sql
    PkgConfig::GSTREAMER PkgConfig::TAGLIB PkgConfig::ZSTD
    PRIVATE muzaiten_version muzaiten_lastfm_credentials PkgConfig::SECRET PkgConfig::SODIUM
            PNG::PNG JPEG::JPEG muzaiten_domain ${MUZAITEN_SQLITE_TARGET}
)
muzaiten_require_headless(muzaiten_runtime "")

# Command-line client and multicall headless runtime (`muzaiten` / `muzaiten-runtime` /
# `muzaiten features`). Shares the state-path resolution (AppPaths) so it always
# finds the instance matching its environment. `search` runs standalone: it
# opens the library DB and the folded-index cache directly (no running instance
# needed), so the binary links the DB and search engine alongside the IPC socket.
add_library(muzaiten_cli STATIC src/cli/SearchCli.cpp)
muzaiten_configure_library(muzaiten_cli)
muzaiten_use_qt_pch(muzaiten_cli)
target_link_libraries(muzaiten_cli PUBLIC muzaiten_catalogue_search Qt6::Core)

add_executable(muzaiten
    src/app/RuntimeMain.cpp
    src/cli/StorageCheck.cpp
    src/cli/DesktopControlCli.cpp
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
    muzaiten_reco
    muzaiten_scrobble
    muzaiten_core
    Qt6::Core
    Qt6::Network
    Qt6::Sql
    PkgConfig::Chromaprint
)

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

target_link_libraries(muzaiten PRIVATE muzaiten_dsp)
target_link_libraries(muzaiten_playback PRIVATE muzaiten_dsp)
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
    $<$<C_COMPILER_ID:GNU,Clang>:-ffp-contract=off -Wall -Wextra -Wpedantic -Werror>)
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
    src/umber/ui_smoke.c
    src/umber/main.c
)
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
    include(tests/qt-reference.cmake)
    include(cmake/TestLibraries.cmake)
    add_executable(test_local_file_errors tests/test_local_file_errors.cpp)
    set_target_properties(test_local_file_errors PROPERTIES AUTOMOC ON)
    target_include_directories(test_local_file_errors PRIVATE src)
    target_link_libraries(test_local_file_errors PRIVATE testlib::runtime Qt6::Core Qt6::Test)
    target_compile_features(test_local_file_errors PRIVATE cxx_std_26)
    target_compile_options(test_local_file_errors PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
    add_test(NAME test_local_file_errors COMMAND test_local_file_errors)
    add_subdirectory(tests)
    add_subdirectory(tests/musicdata)
    add_subdirectory(tests/domain)
    add_subdirectory(tests/bridge)
    include(tests/landing.cmake)
endif()
