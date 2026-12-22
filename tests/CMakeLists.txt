# No test locates data through QFINDTESTDATA, so none needs Qt Test's absolute
# source and build directories compiled in. Without them a test object is the
# same in every checkout, and the compiler cache shares it.
set(QT_SKIP_DEFAULT_TESTCASE_DIRS TRUE)

# Qt's -testability hook drives the normal desktop without linking a test driver into it.
add_library(startup_navigation MODULE startup/BootNavigation.cpp)
set_target_properties(startup_navigation PROPERTIES OUTPUT_NAME qttestability
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/startup")
target_link_libraries(startup_navigation PRIVATE Qt6::Widgets Qt6::Test)
add_library(startup_comparisons MODULE startup/OccurrenceComparisons.cpp)
target_link_libraries(startup_comparisons PRIVATE Qt6::Core ${CMAKE_DL_LIBS} ${MUZAITEN_SQLITE_TARGET})
add_library(shutdown_actions MODULE startup/ShutdownActions.cpp)
set_target_properties(shutdown_actions PROPERTIES OUTPUT_NAME qttestability
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shutdown")
target_link_libraries(shutdown_actions PRIVATE Qt6::Widgets)
add_test(NAME test_shutdown_races COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_shutdown_races.py" "${PROJECT_BINARY_DIR}"
    "$<TARGET_FILE:shutdown_actions>" --result "${PROJECT_BINARY_DIR}/shutdown-races.json")
set_tests_properties(test_shutdown_races PROPERTIES TIMEOUT 180)
set(boot_check "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/startup/check.py"
    "${PROJECT_BINARY_DIR}" "$<TARGET_FILE:startup_navigation>" "$<TARGET_FILE:startup_comparisons>")
add_test(NAME test_startup_long_queue COMMAND ${boot_check} queue
    --result "${PROJECT_BINARY_DIR}/startup-long-queue.json")
add_test(NAME test_startup_idle_helper COMMAND ${boot_check} helper
    --result "${PROJECT_BINARY_DIR}/startup-idle-helper.json")
add_test(NAME test_startup_interrupted COMMAND ${boot_check} helper --probe shutdown
    --result "${PROJECT_BINARY_DIR}/startup-interrupted.json")
add_test(NAME test_startup_middle_wal COMMAND ${boot_check} helper --probe middle-wal
    --result "${PROJECT_BINARY_DIR}/startup-middle-wal.json")
set_tests_properties(test_startup_long_queue test_startup_idle_helper
    test_startup_interrupted test_startup_middle_wal PROPERTIES TIMEOUT 60)

add_library(muzaiten_playback_qt STATIC
    ../src/playback/QtPlaybackBackend.cpp
    ../src/playback/QtPlaybackBackend.h
)
set_target_properties(muzaiten_playback_qt PROPERTIES AUTOMOC ON)
target_include_directories(muzaiten_playback_qt PUBLIC ../src)
target_link_libraries(muzaiten_playback_qt PUBLIC testlib::playback PRIVATE Qt6::Multimedia)
target_compile_features(muzaiten_playback_qt PUBLIC cxx_std_26)
muzaiten_use_qt_pch(muzaiten_playback_qt)

add_executable(test_runtime_values test_runtime_values.cpp)
target_link_libraries(test_runtime_values PRIVATE testlib::player testlib::playback Qt6::Core Qt6::Test)
target_compile_features(test_runtime_values PRIVATE cxx_std_26)
add_test(NAME test_runtime_values COMMAND test_runtime_values)

add_executable(test_history_writer test_history_writer.cpp)
target_link_libraries(test_history_writer PRIVATE testlib::scrobble Qt6::Core Qt6::Test)
target_compile_features(test_history_writer PRIVATE cxx_std_26)
add_test(NAME test_history_writer COMMAND test_history_writer)

add_subdirectory(legacy_parity)

foreach(extension_test protocol outbox host)
    set(extension_target "test_extension_${extension_test}")
    add_executable(${extension_target} "${extension_target}.cpp")
    target_include_directories(${extension_target} PRIVATE ../src)
    target_link_libraries(${extension_target} PRIVATE testlib::runtime Qt6::Core Qt6::Sql Qt6::Network Qt6::Test)
    target_compile_features(${extension_target} PRIVATE cxx_std_26)
    add_test(NAME ${extension_target} COMMAND ${extension_target})
    set_tests_properties(${extension_target} PROPERTIES
        ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py")
endforeach()
add_executable(test_extension_fault_modes test_extension_fault_modes.cpp)
target_include_directories(test_extension_fault_modes PRIVATE ../src)
target_link_libraries(test_extension_fault_modes PRIVATE testlib::runtime Qt6::Core Qt6::Sql Qt6::Network Qt6::Test)
target_compile_features(test_extension_fault_modes PRIVATE cxx_std_26)
add_dependencies(test_extension_fault_modes muzaiten muzaiten-runtime)
add_test(NAME test_extension_fault_modes COMMAND test_extension_fault_modes)
set_tests_properties(test_extension_fault_modes PROPERTIES
    TIMEOUT 90
    ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MUZAITEN_RUNTIME_BINARY=${PROJECT_BINARY_DIR}/muzaiten-runtime")
add_executable(test_extension_activation_check test_extension_activation_check.cpp)
target_include_directories(test_extension_activation_check PRIVATE ../src)
target_link_libraries(test_extension_activation_check PRIVATE testlib::runtime Qt6::Core Qt6::Sql Qt6::Network Qt6::Test)
target_compile_features(test_extension_activation_check PRIVATE cxx_std_26)
add_test(NAME test_extension_activation_check COMMAND test_extension_activation_check)
set_tests_properties(test_extension_activation_check PROPERTIES TIMEOUT 30)

add_executable(test_playback_source_breaker test_playback_source_breaker.cpp)
target_include_directories(test_playback_source_breaker PRIVATE ../src)
target_link_libraries(test_playback_source_breaker PRIVATE testlib::runtime testlib::player testlib::playback Qt6::Core Qt6::Sql Qt6::Network Qt6::Test)
target_compile_features(test_playback_source_breaker PRIVATE cxx_std_26)
add_test(NAME test_playback_source_breaker COMMAND test_playback_source_breaker)
set_tests_properties(test_playback_source_breaker PROPERTIES TIMEOUT 60)
add_test(NAME test_s1_manifest_service_validation COMMAND test_extension_host manifestServicesAndServiceItemsValidation)
add_test(NAME test_extension_settings_host COMMAND test_extension_host manifestSettingsValidation extensionSettingsPersistenceUpgradeAndRestart)
add_test(NAME test_stream_gateway_fixture COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/extension_conformance/stream_gateway_cases.py")
add_test(NAME test_stream_host_conformance COMMAND test_extension_leases_reporting speculativeCapacityAndPushback)
add_test(NAME test_stream_gateway_conformance COMMAND test_host_stream_fetcher
    rangedJoinAndValidatorMismatchRefused heldContinuationDetectedWhileBufferIsFull)
set_tests_properties(test_s1_manifest_service_validation PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py")
set_tests_properties(test_extension_settings_host PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py")

add_executable(test_extension_catalogue test_extension_catalogue.cpp)
target_link_libraries(test_extension_catalogue PRIVATE testlib::app testlib::ui_app testlib::domain Qt6::Test ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_extension_catalogue PRIVATE cxx_std_26)
add_test(NAME test_extension_catalogue COMMAND test_extension_catalogue)
set_tests_properties(test_extension_catalogue PROPERTIES
    TIMEOUT 90 ENVIRONMENT "MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_fenced_extension_annotation COMMAND test_extension_catalogue fencedExtensionAnnotation)
set_tests_properties(test_fenced_extension_annotation PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s0_liked_songs_finite COMMAND test_extension_catalogue likedSongsFiniteCollectionAndTotalCount)
set_tests_properties(test_s0_liked_songs_finite PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s0_auth_expired COMMAND test_extension_catalogue authExpiredAllowedAndSurfacedLikeNeedsSignIn)
set_tests_properties(test_s0_auth_expired PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s0_backfill_connection_isolation COMMAND test_extension_catalogue catalogueBackfillMatchesConnectionAndItem)
set_tests_properties(test_s0_backfill_connection_isolation PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s0_feedback_connection_isolation COMMAND test_extension_catalogue feedbackNeverWritesToWrongConnection)
set_tests_properties(test_s0_feedback_connection_isolation PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s1_itemless_catalogue_metadata COMMAND test_extension_catalogue coreCatalogueViewsReadsItemlessCatalogueMetadata)
set_tests_properties(test_s1_itemless_catalogue_metadata PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s1_mahaf_playlist_routing COMMAND test_extension_catalogue mahafPlaylistRoutingThroughManifestServices)
set_tests_properties(test_s1_mahaf_playlist_routing PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s1_mahaf_public_convergence COMMAND test_extension_catalogue mahafPublicVideoConvergesBothOrders)
set_tests_properties(test_s1_mahaf_public_convergence PROPERTIES
    TIMEOUT 60 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s1_routing_failure_states COMMAND test_extension_catalogue serviceRoutingAmbiguousDisabledAndNoProvider)
set_tests_properties(test_s1_routing_failure_states PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s1_account_connection_pin COMMAND test_extension_catalogue accountListingConnectionPinIsolation)
set_tests_properties(test_s1_account_connection_pin PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_s1_catalogue_detail_service COMMAND test_extension_catalogue catalogueDetailPreservesDeclaredServiceAcrossPageAndResume)
set_tests_properties(test_s1_catalogue_detail_service PROPERTIES
    TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_CATALOGUE_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

add_executable(test_s1_identity_conversion test_s1_identity_conversion.cpp)
target_include_directories(test_s1_identity_conversion PRIVATE ../src)
target_link_libraries(test_s1_identity_conversion PRIVATE testlib::runtime testlib::domain testlib::db Qt6::Core Qt6::Sql Qt6::Network Qt6::Test ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_s1_identity_conversion PRIVATE cxx_std_26)
add_dependencies(test_s1_identity_conversion muzaiten)
add_test(NAME test_s1_identity_conversion COMMAND test_s1_identity_conversion)
set_tests_properties(test_s1_identity_conversion PROPERTIES
    TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>")

add_executable(test_extension_leases_reporting test_extension_leases_reporting.cpp)
target_include_directories(test_extension_leases_reporting PRIVATE ../src)
target_link_libraries(test_extension_leases_reporting PRIVATE testlib::app testlib::domain testlib::runtime Qt6::Core Qt6::Sql Qt6::Network Qt6::Test ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_extension_leases_reporting PRIVATE cxx_std_26)
add_test(NAME test_extension_leases_reporting COMMAND test_extension_leases_reporting)
add_test(NAME test_extension_compatibility COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_compatibility.py" "${CMAKE_BINARY_DIR}")
set_tests_properties(test_extension_compatibility PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
if(NOT MUZAITEN_RELEASE_FIXTURES)
    set(release_test_policy --shipping)
endif()
add_test(NAME test_extension_releases_cli COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_releases.py" "${CMAKE_BINARY_DIR}" ${release_test_policy})
set_tests_properties(test_extension_releases_cli PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 90)
if(MUZAITEN_RELEASE_FIXTURES)
    add_test(NAME test_extension_auto_updates COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_releases.py" "${CMAKE_BINARY_DIR}" --automatic)
    set_tests_properties(test_extension_auto_updates PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 90)
    add_test(NAME test_extension_release_channels COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_releases.py" "${CMAKE_BINARY_DIR}" --channels)
    set_tests_properties(test_extension_release_channels PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 90)
endif()
configure_file(check_auto_update_policy.py "${CMAKE_BINARY_DIR}/check_auto_update_policy.py" COPYONLY)
add_test(NAME test_extension_auto_update_policy COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_BINARY_DIR}/check_auto_update_policy.py" "${CMAKE_BINARY_DIR}")
set_tests_properties(test_extension_auto_update_policy PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
add_test(NAME test_extension_update_cli COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_update.py" "${CMAKE_BINARY_DIR}")
set_tests_properties(test_extension_update_cli PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
add_test(NAME test_desktop_control COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_desktop_control.py" "${CMAKE_BINARY_DIR}")
set_tests_properties(test_desktop_control PROPERTIES TIMEOUT 75)
add_test(NAME test_agent_drive_navigation COMMAND "${Python3_EXECUTABLE}" -IB
    ${CMAKE_CURRENT_SOURCE_DIR}/check_agent_drive_probe.py ${CMAKE_BINARY_DIR})
set_tests_properties(test_agent_drive_navigation PROPERTIES TIMEOUT 45)
# Window ownership requires a display driver with a desktop lease.
set(umber_display xvfb-run -a -s "-screen 0 1440x900x24 -nolisten tcp -extension GLX")
add_test(NAME test_startup_probe COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    ${CMAKE_CURRENT_SOURCE_DIR}/check_startup_probe.py ${CMAKE_BINARY_DIR})
set_tests_properties(test_startup_probe PROPERTIES TIMEOUT 120)
foreach(mode IN ITEMS boot-only boot-mid boot-paused-zero quit-during-retirement exclusive)
    add_test(NAME test_extension_switch_${mode} COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_switch_stall.py" "${CMAKE_BINARY_DIR}" "--${mode}")
endforeach()
foreach(mode IN ITEMS boundary local stop skip seek queue commit lease chain claimed)
    add_test(NAME test_extension_service_gapless_${mode} COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_service_gapless.py" "${CMAKE_BINARY_DIR}" ${mode})
endforeach()
add_test(NAME test_extension_switch_stall COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_switch_stall.py" "${CMAKE_BINARY_DIR}")
set_tests_properties(test_extension_switch_stall PROPERTIES TIMEOUT 30)
add_test(NAME test_extension_service_seek COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_service_seek.py" "${CMAKE_BINARY_DIR}")
set_tests_properties(test_extension_service_seek PROPERTIES TIMEOUT 180)
add_test(NAME test_playback_timing COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_playback_timing.py" $<TARGET_FILE:test_extension_leases_reporting> $<TARGET_FILE:test_gstreamer_playback>)
set_tests_properties(test_extension_leases_reporting PROPERTIES
    TIMEOUT 90 ENVIRONMENT "MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_s0_cold_start_secrets_flush COMMAND test_extension_leases_reporting coldStartScopedWaitsForSecrets)
set_tests_properties(test_s0_cold_start_secrets_flush PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_s0_queued_scoped_deadlines COMMAND test_extension_leases_reporting coldStartQueuedRequestsKeepDeadlines)
set_tests_properties(test_s0_queued_scoped_deadlines PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_s6_prospective_gapless_start COMMAND test_extension_leases_reporting prospectiveGaplessStartWireMarkerAndSettlement)
set_tests_properties(test_s6_prospective_gapless_start PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")

add_executable(test_extension_playlists_radio test_extension_playlists_radio.cpp)
target_include_directories(test_extension_playlists_radio PRIVATE ../src)
target_link_libraries(test_extension_playlists_radio PRIVATE testlib::runtime testlib::ui_tables Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Network Qt6::Test)
target_compile_features(test_extension_playlists_radio PRIVATE cxx_std_26)
add_test(NAME test_extension_playlists_radio COMMAND test_extension_playlists_radio)
set_tests_properties(test_extension_playlists_radio PROPERTIES
    TIMEOUT 60 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_PLAYLISTS_RADIO_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_playlists_radio_fixture.py")

add_executable(test_extension_destination test_extension_destination.cpp ../resources/resources.qrc)
add_dependencies(test_extension_destination muzaiten)
target_link_libraries(test_extension_destination PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(test_extension_destination PRIVATE cxx_std_26)
add_test(NAME test_extension_destination COMMAND test_extension_destination journey guardedReopen catalogueSelectionDuringStartup startupStatus
    artworkCache artworkJourney artworkOwnership artworkVisibleWindow catalogueTabViewportHeights
    tabSwitchPreservesActiveExtensionPage nowPlayingQuality)
set_tests_properties(test_extension_destination PROPERTIES
    TIMEOUT 50 ENVIRONMENT "MUZAITEN_DESTINATION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_destination_fixture.py")
add_test(NAME test_now_playing_artwork COMMAND test_extension_destination nowPlayingArtwork playbackArtworkWarmupReused shutdownRetiresPlaybackArtwork)
set_tests_properties(test_now_playing_artwork PROPERTIES TIMEOUT 50 ENVIRONMENT
    "MUZAITEN_DESTINATION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_destination_fixture.py;MUZAITEN_DEMO_SILENT_AUDIO=1")

add_executable(test_extension_sign_in test_extension_sign_in.cpp)
target_link_libraries(test_extension_sign_in PRIVATE testlib::app testlib::ui_app Qt6::Network Qt6::Test)
target_compile_features(test_extension_sign_in PRIVATE cxx_std_26)
add_test(NAME test_extension_sign_in COMMAND test_extension_sign_in)
set_tests_properties(test_extension_sign_in PROPERTIES
    ENVIRONMENT "MUZAITEN_AUTH_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_auth_fixture.py")

add_executable(test_extension_secrets test_extension_secrets.cpp)
target_link_libraries(test_extension_secrets PRIVATE testlib::app testlib::ui_app Qt6::Concurrent Qt6::DBus Qt6::Test)
target_compile_features(test_extension_secrets PRIVATE cxx_std_26)
add_library(extension_secret_reread_fixture MODULE fixtures/extension_secret_reread.cpp)
target_link_libraries(extension_secret_reread_fixture PRIVATE PkgConfig::SECRET ${CMAKE_DL_LIBS})
add_dependencies(test_extension_secrets extension_secret_reread_fixture)
foreach(secret_test memory daemon fake vault host-vault host-keyring host-removal)
    add_test(NAME test_extension_secrets_${secret_test}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_extension_secrets.py
        $<TARGET_FILE:test_extension_secrets> ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py
        ${secret_test} $<TARGET_FILE:extension_secret_reread_fixture>)
    set_tests_properties(test_extension_secrets_${secret_test} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
endforeach()

function(add_muzaiten_test name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE
        ../src
        ${CMAKE_CURRENT_BINARY_DIR}/../generated
    )
    target_link_libraries(${name} PRIVATE
        testlib::core
        testlib::ui_support
        Qt6::Core
        Qt6::Gui
        Qt6::Test
    )
    target_compile_features(${name} PRIVATE cxx_std_26)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# Every test executable in this directory draws offscreen, however it is
# declared: the deferred hook runs once all of the directory's targets exist,
# and also opts QTest executables into AUTOMOC and .qrc targets into AUTORCC.
add_library(muzaiten_test_offscreen OBJECT TestOffscreenPlatform.cpp)
target_link_libraries(muzaiten_test_offscreen PUBLIC Qt6::Core)
target_compile_features(muzaiten_test_offscreen PRIVATE cxx_std_26)
function(configure_muzaiten_test_targets)
    get_property(test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(test_target IN LISTS test_targets)
        get_target_property(test_target_type ${test_target} TYPE)
        get_target_property(test_qt_free ${test_target} MUZAITEN_QT_FREE)
        if(test_target_type STREQUAL "EXECUTABLE" AND NOT test_qt_free)
            target_link_libraries(${test_target} PRIVATE muzaiten_test_offscreen)
            get_target_property(test_links ${test_target} LINK_LIBRARIES)
            if(test_target MATCHES "^test_" AND "Qt6::Test" IN_LIST test_links)
                set_target_properties(${test_target} PROPERTIES AUTOMOC ON)
            endif()
        endif()
        get_target_property(test_sources ${test_target} SOURCES)
        if(test_sources)
            foreach(test_src IN LISTS test_sources)
                if(test_src MATCHES "\\.qrc$")
                    set_target_properties(${test_target} PROPERTIES AUTORCC ON)
                    break()
                endif()
            endforeach()
        endif()
    endforeach()
endfunction()
cmake_language(DEFER CALL configure_muzaiten_test_targets)

add_muzaiten_test(test_rating test_rating.cpp)
foreach(collection_test observed_playlists observed_draft observed_playback remote_playlist)
    set(collection_target "test_${collection_test}")
    add_executable(${collection_target} "${collection_target}.cpp")
    target_link_libraries(${collection_target} PRIVATE testlib::runtime testlib::domain Qt6::Core)
    target_compile_features(${collection_target} PRIVATE cxx_std_26)
    add_test(NAME ${collection_target} COMMAND ${collection_target})
endforeach()
foreach(playback_test test_observed_draft test_observed_playback)
    target_link_libraries(${playback_test} PRIVATE testlib::player testlib::db testlib::playback Qt6::Sql)
endforeach()

add_executable(test_queue_playlist_diff test_queue_playlist_diff.cpp)
target_include_directories(test_queue_playlist_diff PRIVATE ../src)
target_link_libraries(test_queue_playlist_diff PRIVATE testlib::runtime testlib::ui_dialogs Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Test)
target_compile_features(test_queue_playlist_diff PRIVATE cxx_std_26)
add_test(NAME test_queue_playlist_diff COMMAND test_queue_playlist_diff)
set_tests_properties(test_queue_playlist_diff PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
add_executable(test_index_cache test_index_cache.cpp)
target_include_directories(test_index_cache PRIVATE ../src)
target_link_libraries(test_index_cache PRIVATE testlib::search testlib::db Qt6::Core Qt6::Test)
target_compile_features(test_index_cache PRIVATE cxx_std_26)
add_test(NAME test_index_cache COMMAND test_index_cache)

add_executable(test_artwork_cache
    test_artwork_cache.cpp
)
target_include_directories(test_artwork_cache PRIVATE ../src)
target_link_libraries(test_artwork_cache PRIVATE "$<LINK_ONLY:testlib::artwork>" Qt6::Core Qt6::Gui Qt6::Sql Qt6::Test PkgConfig::TAGLIB PNG::PNG JPEG::JPEG)
if(WEBP_FOUND)
    target_link_libraries(test_artwork_cache PRIVATE PkgConfig::WEBP)
    target_compile_definitions(test_artwork_cache PRIVATE MUZAITEN_HAVE_WEBP=1)
endif()
if(JXL_FOUND)
    target_link_libraries(test_artwork_cache PRIVATE PkgConfig::JXL)
    target_compile_definitions(test_artwork_cache PRIVATE MUZAITEN_HAVE_JXL=1)
endif()
if(TIFF_FOUND)
    target_link_libraries(test_artwork_cache PRIVATE PkgConfig::TIFF)
    target_compile_definitions(test_artwork_cache PRIVATE MUZAITEN_HAVE_TIFF=1)
endif()
if(GIF_FOUND)
    target_link_libraries(test_artwork_cache PRIVATE GIF::GIF)
    target_compile_definitions(test_artwork_cache PRIVATE MUZAITEN_HAVE_GIF=1)
endif()
target_compile_features(test_artwork_cache PRIVATE cxx_std_26)
add_test(NAME test_artwork_cache COMMAND test_artwork_cache)

add_executable(test_artwork_store test_artwork_store.cpp)
set_target_properties(test_artwork_store PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
target_include_directories(test_artwork_store PRIVATE ../src)
target_link_libraries(test_artwork_store PRIVATE muzaiten_artwork_engine ${MUZAITEN_SQLITE_TARGET} PkgConfig::TAGLIB JPEG::JPEG PNG::PNG pthread)
target_compile_features(test_artwork_store PRIVATE cxx_std_26)
target_compile_options(test_artwork_store PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_require_qt_free(test_artwork_store "")
add_test(NAME test_artwork_store COMMAND test_artwork_store)

add_executable(test_artwork_sizing test_artwork_sizing.cpp)
target_include_directories(test_artwork_sizing PRIVATE ../src)
target_link_libraries(test_artwork_sizing PRIVATE Qt6::Core Qt6::Test)
target_compile_features(test_artwork_sizing PRIVATE cxx_std_26)
add_test(NAME test_artwork_sizing COMMAND test_artwork_sizing)

add_executable(test_search_worker test_search_worker.cpp)
target_include_directories(test_search_worker PRIVATE ../src)
target_link_libraries(test_search_worker PRIVATE testlib::catalogue_search Qt6::Core Qt6::Test)
target_compile_features(test_search_worker PRIVATE cxx_std_26)
add_test(NAME test_search_worker COMMAND test_search_worker)
set_tests_properties(test_rating PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_track_menu_sections
    test_track_menu_sections.cpp
)
target_include_directories(test_track_menu_sections PRIVATE ../src)
target_link_libraries(test_track_menu_sections PRIVATE testlib::ui_support Qt6::Core Qt6::Widgets Qt6::Test)
target_compile_features(test_track_menu_sections PRIVATE cxx_std_26)
add_test(NAME test_track_menu_sections COMMAND test_track_menu_sections)
# Exercise widget startup and the menu in the same process.
set_tests_properties(test_track_menu_sections PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=muzaiten-no-such-platform"
    ENVIRONMENT_MODIFICATION "MUZAITEN_TEST_DISPLAY=unset:")

add_executable(test_track_info_settings
    test_track_info_settings.cpp
)
target_include_directories(test_track_info_settings PRIVATE ../src)
target_link_libraries(test_track_info_settings PRIVATE testlib::core testlib::ui_support Qt6::Core Qt6::Gui Qt6::Test)
target_compile_features(test_track_info_settings PRIVATE cxx_std_26)
add_test(NAME test_track_info_settings COMMAND test_track_info_settings)
set_tests_properties(test_track_info_settings PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_metadata_blob
    test_metadata_blob.cpp
)
target_include_directories(test_metadata_blob PRIVATE ../src)
target_link_libraries(test_metadata_blob PRIVATE testlib::core Qt6::Core Qt6::Test)
target_compile_features(test_metadata_blob PRIVATE cxx_std_26)
add_test(NAME test_metadata_blob COMMAND test_metadata_blob)

add_executable(test_sql_util
    test_sql_util.cpp
)
target_include_directories(test_sql_util PRIVATE ../src)
target_link_libraries(test_sql_util PRIVATE testlib::db Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_sql_util PRIVATE cxx_std_26)
add_test(NAME test_sql_util COMMAND test_sql_util)

add_executable(test_schema
    test_schema.cpp
)
target_include_directories(test_schema PRIVATE ../src)
target_link_libraries(test_schema PRIVATE testlib::db Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_schema PRIVATE cxx_std_26)
add_test(NAME test_schema COMMAND test_schema)

# Standalone CLI search path (build/load/refresh the cache, query the engine).
add_executable(test_search_cli
    test_search_cli.cpp
)
target_include_directories(test_search_cli PRIVATE ../src)
target_link_libraries(test_search_cli PRIVATE
    testlib::cli
    testlib::reco
    testlib::scrobble
    Qt6::Core
    Qt6::Sql
    Qt6::Test
)
target_compile_features(test_search_cli PRIVATE cxx_std_26)
add_dependencies(test_search_cli muzaiten)
add_test(NAME test_search_cli COMMAND test_search_cli)

add_executable(test_playlist_database
    test_playlist_database.cpp
)
target_include_directories(test_playlist_database PRIVATE ../src)
target_link_libraries(test_playlist_database PRIVATE testlib::db Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_playlist_database PRIVATE cxx_std_26)
add_test(NAME test_playlist_database COMMAND test_playlist_database)
set_tests_properties(test_playlist_database PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_listen_history
    test_listen_history.cpp
)
target_include_directories(test_listen_history PRIVATE ../src)
target_link_libraries(test_listen_history PRIVATE testlib::scrobble Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_listen_history PRIVATE cxx_std_26)
add_test(NAME test_listen_history COMMAND test_listen_history)
set_tests_properties(test_listen_history PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_listen_tracker
    test_listen_tracker.cpp
)
target_include_directories(test_listen_tracker PRIVATE ../src)
target_link_libraries(test_listen_tracker PRIVATE testlib::scrobble Qt6::Core Qt6::Test)
target_compile_features(test_listen_tracker PRIVATE cxx_std_26)
add_test(NAME test_listen_tracker COMMAND test_listen_tracker)
set_tests_properties(test_listen_tracker PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_wal_checkpointer
    test_wal_checkpointer.cpp
)
target_include_directories(test_wal_checkpointer PRIVATE ../src)
target_link_libraries(test_wal_checkpointer PRIVATE testlib::db testlib::scrobble Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_wal_checkpointer PRIVATE cxx_std_26)
add_test(NAME test_wal_checkpointer COMMAND test_wal_checkpointer)
set_tests_properties(test_wal_checkpointer PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_library_wal test_library_wal.cpp)
target_include_directories(test_library_wal PRIVATE ../src)
target_link_libraries(test_library_wal PRIVATE testlib::app testlib::ui_app Qt6::Sql Qt6::Test)
target_compile_features(test_library_wal PRIVATE cxx_std_26)
add_test(NAME test_library_wal COMMAND test_library_wal)
set_tests_properties(test_library_wal PROPERTIES TIMEOUT 120)

add_executable(test_semantic_search_data
    test_semantic_search_data.cpp
)
target_include_directories(test_semantic_search_data PRIVATE ../src)
target_link_libraries(test_semantic_search_data PRIVATE testlib::core testlib::ui_support Qt6::Core Qt6::Gui Qt6::Test)
target_compile_features(test_semantic_search_data PRIVATE cxx_std_26)
add_test(NAME test_semantic_search_data COMMAND test_semantic_search_data)
set_tests_properties(test_semantic_search_data PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_decode_gate
    test_decode_gate.cpp
)
target_include_directories(test_decode_gate PRIVATE ../src)
target_link_libraries(test_decode_gate PRIVATE testlib::core Qt6::Core Qt6::Test)
target_compile_features(test_decode_gate PRIVATE cxx_std_26)
add_test(NAME test_decode_gate COMMAND test_decode_gate)
set_tests_properties(test_decode_gate PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_staging_buffer
    test_staging_buffer.cpp
)
target_include_directories(test_staging_buffer PRIVATE ../src)
target_link_libraries(test_staging_buffer PRIVATE Qt6::Core Qt6::Test)
target_compile_features(test_staging_buffer PRIVATE cxx_std_26)
add_test(NAME test_staging_buffer COMMAND test_staging_buffer)
set_tests_properties(test_staging_buffer PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_query_vector_cache
    test_query_vector_cache.cpp
)
target_include_directories(test_query_vector_cache PRIVATE ../src)
target_link_libraries(test_query_vector_cache PRIVATE testlib::features Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_query_vector_cache PRIVATE cxx_std_26)
add_test(NAME test_query_vector_cache COMMAND test_query_vector_cache)
set_tests_properties(test_query_vector_cache PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_feature_store
    test_feature_store.cpp
)
target_include_directories(test_feature_store PRIVATE ../src)
target_link_libraries(test_feature_store PRIVATE testlib::features Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_feature_store PRIVATE cxx_std_26)
add_test(NAME test_feature_store COMMAND test_feature_store)
set_tests_properties(test_feature_store PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_reboot_fs_identity
    test_reboot_fs_identity.cpp
)
target_include_directories(test_reboot_fs_identity PRIVATE ../src)
target_link_libraries(test_reboot_fs_identity PRIVATE testlib::app testlib::domain testlib::features Qt6::Core Qt6::Sql Qt6::Test ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_reboot_fs_identity PRIVATE cxx_std_26)
add_dependencies(test_reboot_fs_identity muzaiten-umber)
add_test(NAME test_reboot_fs_identity COMMAND test_reboot_fs_identity)
set_tests_properties(test_reboot_fs_identity PROPERTIES
    TIMEOUT 60
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_UMBER_BINARY=$<TARGET_FILE:muzaiten-umber>")

add_executable(test_mapped_projection
    test_mapped_projection.cpp
)
target_include_directories(test_mapped_projection PRIVATE ../src)
target_link_libraries(test_mapped_projection PRIVATE testlib::core Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_mapped_projection PRIVATE cxx_std_26)
add_test(NAME test_mapped_projection COMMAND test_mapped_projection)
set_tests_properties(test_mapped_projection PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_features_projection
    test_features_projection.cpp
)
target_include_directories(test_features_projection PRIVATE ../src)
target_link_libraries(test_features_projection PRIVATE testlib::features Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_features_projection PRIVATE cxx_std_26)
add_test(NAME test_features_projection COMMAND test_features_projection)
set_tests_properties(test_features_projection PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_feature_store_lock
    test_feature_store_lock.cpp
)
target_include_directories(test_feature_store_lock PRIVATE ../src)
target_link_libraries(test_feature_store_lock PRIVATE testlib::features Qt6::Core Qt6::Test)
target_compile_features(test_feature_store_lock PRIVATE cxx_std_26)
add_test(NAME test_feature_store_lock COMMAND test_feature_store_lock)

add_executable(test_curation_dialog_data
    test_curation_dialog_data.cpp
)
target_include_directories(test_curation_dialog_data PRIVATE ../src)
target_link_libraries(test_curation_dialog_data PRIVATE testlib::reco Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_curation_dialog_data PRIVATE cxx_std_26)
add_test(NAME test_curation_dialog_data COMMAND test_curation_dialog_data)
set_tests_properties(test_curation_dialog_data PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_song_identity
    test_song_identity.cpp
)
target_include_directories(test_song_identity PRIVATE ../src)
target_link_libraries(test_song_identity PRIVATE testlib::features Qt6::Core Qt6::Test)
target_compile_features(test_song_identity PRIVATE cxx_std_26)
add_test(NAME test_song_identity COMMAND test_song_identity)

# The DSP oracle instruments generate fixture audio in float expressions
# (e.g. makeMix's multiply-add chains), so they need the same FMA-contraction
# pin as muzaiten_dsp itself: without it, an ambient -march=native build
# contracts the GENERATOR and shifts the fixture audio by ULPs, which reads
# as (bounded, gate-passing) golden drift that the analyzer never caused.
set(MUZAITEN_DSP_ORACLE_FLAGS
    $<$<CXX_COMPILER_ID:GNU,Clang>:-ffp-contract=off>)

add_executable(test_dsp
    test_dsp.cpp
)
target_include_directories(test_dsp PRIVATE ../src)
target_link_libraries(test_dsp PRIVATE testlib::dsp Qt6::Core Qt6::Test)
target_compile_features(test_dsp PRIVATE cxx_std_26)
target_compile_options(test_dsp PRIVATE ${MUZAITEN_DSP_ORACLE_FLAGS})
add_test(NAME test_dsp COMMAND test_dsp)

# DSP stage benchmark + v1 oracle printer. Built by default so it can never
# silently rot, but NOT a registered test: its timings are only meaningful on
# an otherwise idle machine, and its --goldens output is a diff artifact.
add_executable(bench_dsp
    bench_dsp.cpp
)
target_include_directories(bench_dsp PRIVATE ../src)
target_link_libraries(bench_dsp PRIVATE testlib::dsp)
target_compile_features(bench_dsp PRIVATE cxx_std_26)
target_compile_options(bench_dsp PRIVATE ${MUZAITEN_DSP_ORACLE_FLAGS})

# Fixed-size clean-room real-FFT probe. Like bench_dsp, it is built by default
# but not registered with CTest because timing is a product decision, not a
# hermetic pass/fail test.
add_executable(bench_fft
    bench_fft.cpp
)
target_include_directories(bench_fft PRIVATE ../src)
target_link_libraries(bench_fft PRIVATE testlib::dsp)
target_compile_features(bench_fft PRIVATE cxx_std_26)
target_compile_options(bench_fft PRIVATE ${MUZAITEN_DSP_ORACLE_FLAGS})

# Radio context/fill benchmark. Built by default but not registered with CTest:
# its timings are a product-decision artifact, not a hermetic pass/fail test.
add_executable(bench_radio_context
    bench_radio_context.cpp
)
target_include_directories(bench_radio_context PRIVATE ../src)
target_link_libraries(bench_radio_context PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(bench_radio_context PRIVATE cxx_std_26)

# Search latency benchmark. Built by default but not registered with CTest:
# timings need an explicit library copy and an otherwise idle machine.
add_executable(bench_search bench_search.cpp)
target_include_directories(bench_search PRIVATE ../src)
target_link_libraries(bench_search PRIVATE testlib::catalogue_search Qt6::Core)
target_compile_features(bench_search PRIVATE cxx_std_26)

# Queue-state save benchmark. Built by default but not registered with CTest:
# it times persisted-document writes, a product-decision artifact, not a gate.
add_executable(bench_queue_state
    bench_queue_state.cpp
)
target_include_directories(bench_queue_state PRIVATE ../src)
target_link_libraries(bench_queue_state PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(bench_queue_state PRIVATE cxx_std_26)

add_executable(test_features_refresh
    test_features_refresh.cpp
)
add_executable(features_cancel_fixture
    features_cancel_fixture.cpp
    ../src/indexer/FeaturesPack.cpp
)
target_include_directories(features_cancel_fixture PRIVATE ../src)
target_link_libraries(features_cancel_fixture PRIVATE
    testlib::version
    testlib::core testlib::dsp testlib::features testlib::audio_fingerprint Qt6::Core Qt6::Sql PkgConfig::Chromaprint
)
target_compile_features(features_cancel_fixture PRIVATE cxx_std_26)
target_compile_options(features_cancel_fixture PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
target_include_directories(test_features_refresh PRIVATE ../src)
target_link_libraries(test_features_refresh PRIVATE Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_features_refresh PRIVATE cxx_std_26)
add_dependencies(test_features_refresh muzaiten features_cancel_fixture)
add_test(NAME test_features_refresh COMMAND test_features_refresh)

add_executable(test_quality_rank
    test_quality_rank.cpp
)
target_include_directories(test_quality_rank PRIVATE ../src)
target_link_libraries(test_quality_rank PRIVATE testlib::features Qt6::Core Qt6::Test)
target_compile_features(test_quality_rank PRIVATE cxx_std_26)
add_test(NAME test_quality_rank COMMAND test_quality_rank)

add_executable(test_play_events
    test_play_events.cpp
)
target_include_directories(test_play_events PRIVATE ../src)
target_link_libraries(test_play_events PRIVATE testlib::scrobble Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_play_events PRIVATE cxx_std_26)
add_test(NAME test_play_events COMMAND test_play_events)
set_tests_properties(test_play_events PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_radio
    test_radio.cpp
)
target_include_directories(test_radio PRIVATE ../src)
target_link_libraries(test_radio PRIVATE
    testlib::db
    testlib::features
    testlib::reco
    testlib::scrobble
    Qt6::Core
    Qt6::Sql
    Qt6::Test
)
target_compile_features(test_radio PRIVATE cxx_std_26)
add_test(NAME test_radio COMMAND test_radio)
set_tests_properties(test_radio PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_radio_profile
    test_radio_profile.cpp
)
target_include_directories(test_radio_profile PRIVATE ../src)
target_link_libraries(test_radio_profile PRIVATE testlib::reco Qt6::Core Qt6::Test)
target_compile_features(test_radio_profile PRIVATE cxx_std_26)
add_test(NAME test_radio_profile COMMAND test_radio_profile)

add_executable(test_file_publish test_file_publish.cpp)
target_include_directories(test_file_publish PRIVATE ../src)
target_link_libraries(test_file_publish PRIVATE testlib::core Qt6::Core Qt6::Test)
target_compile_features(test_file_publish PRIVATE cxx_std_26)
add_test(NAME test_file_publish COMMAND test_file_publish)

add_executable(test_features_pack_publish
    test_features_pack_publish.cpp
    ../src/indexer/FeaturesPack.cpp
)
target_include_directories(test_features_pack_publish PRIVATE ../src)
target_link_libraries(test_features_pack_publish PRIVATE testlib::core testlib::features Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_features_pack_publish PRIVATE cxx_std_26)
add_test(NAME test_features_pack_publish COMMAND test_features_pack_publish)
set_tests_properties(test_features_pack_publish PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_scrobble_backfill
    test_scrobble_backfill.cpp
)
target_include_directories(test_scrobble_backfill PRIVATE ../src)
target_link_libraries(test_scrobble_backfill PRIVATE testlib::runtime testlib::domain Qt6::Test)
target_compile_features(test_scrobble_backfill PRIVATE cxx_std_26)
add_test(NAME test_scrobble_backfill COMMAND test_scrobble_backfill)
set_tests_properties(test_scrobble_backfill PROPERTIES ENVIRONMENT
    "QT_QPA_PLATFORM=offscreen;MUZAITEN_BACKFILL_CONTRACT=${CMAKE_CURRENT_SOURCE_DIR}/musicdata/contract.tar.gz")

add_executable(test_path_guesser
    test_path_guesser.cpp
)
target_include_directories(test_path_guesser PRIVATE ../src)
target_link_libraries(test_path_guesser PRIVATE testlib::scanner Qt6::Core Qt6::Test)
target_compile_features(test_path_guesser PRIVATE cxx_std_26)
add_test(NAME test_path_guesser COMMAND test_path_guesser)

add_executable(test_scan_pipeline
    test_scan_pipeline.cpp
)
target_include_directories(test_scan_pipeline PRIVATE ../src)
target_link_libraries(test_scan_pipeline PRIVATE testlib::scanner Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_scan_pipeline PRIVATE cxx_std_26)
add_test(NAME test_scan_pipeline COMMAND test_scan_pipeline)

add_executable(file_observation_caller scanner/file_observation_caller.cpp)
set_target_properties(file_observation_caller PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_executable(file_observation_caller)
target_include_directories(file_observation_caller PRIVATE .)
target_link_libraries(file_observation_caller PRIVATE
    testlib::scanner testlib::domain PkgConfig::GLIB PkgConfig::TAGLIB)
add_test(NAME test_file_observations
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scanner/check_file_observations.py"
        "$<TARGET_FILE:file_observation_caller>")
set_tests_properties(test_file_observations PROPERTIES TIMEOUT 90)

add_executable(file_rating_mirror_caller scanner/file_rating_mirror_caller.cpp)
set_target_properties(file_rating_mirror_caller PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_executable(file_rating_mirror_caller)
target_link_libraries(file_rating_mirror_caller PRIVATE testlib::scanner)
add_test(NAME test_file_rating_mirrors
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scanner/check_file_rating_mirrors.py"
        "$<TARGET_FILE:file_rating_mirror_caller>" "$<TARGET_FILE:test_domain_source_index>")
set_tests_properties(test_file_rating_mirrors PROPERTIES TIMEOUT 90)

add_executable(test_scan_ingest_service
    test_scan_ingest_service.cpp
)
target_include_directories(test_scan_ingest_service PRIVATE ../src)
target_link_libraries(test_scan_ingest_service PRIVATE testlib::scanner Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_scan_ingest_service PRIVATE cxx_std_26)
add_test(NAME test_scan_ingest_service COMMAND test_scan_ingest_service)

add_executable(test_scan_delivery
    test_scan_delivery.cpp
    ../resources/resources.qrc
)
target_include_directories(test_scan_delivery PRIVATE ../src)
target_link_libraries(test_scan_delivery PRIVATE testlib::app testlib::ui_app Qt6::Core Qt6::Gui Qt6::Sql Qt6::Widgets Qt6::Test)
target_compile_features(test_scan_delivery PRIVATE cxx_std_26)
add_test(NAME test_scan_delivery COMMAND test_scan_delivery)
set_tests_properties(test_scan_delivery PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_tag_rating
    test_tag_rating.cpp
)
target_include_directories(test_tag_rating PRIVATE ../src)
target_link_libraries(test_tag_rating PRIVATE testlib::scanner Qt6::Core Qt6::Test)
target_compile_features(test_tag_rating PRIVATE cxx_std_26)
add_test(NAME test_tag_rating COMMAND test_tag_rating)

add_executable(test_path_resolver
    test_path_resolver.cpp
)
target_include_directories(test_path_resolver PRIVATE ../src)
target_link_libraries(test_path_resolver PRIVATE testlib::core Qt6::Core Qt6::Test)
target_compile_features(test_path_resolver PRIVATE cxx_std_26)
add_test(NAME test_path_resolver COMMAND test_path_resolver)

add_executable(test_media_probe
    test_media_probe.cpp
)
target_include_directories(test_media_probe PRIVATE ../src)
target_link_libraries(test_media_probe PRIVATE testlib::core Qt6::Core Qt6::Test)
target_compile_features(test_media_probe PRIVATE cxx_std_26)
add_test(NAME test_media_probe COMMAND test_media_probe)

add_executable(test_settings_mirror
    test_settings_mirror.cpp
)
target_include_directories(test_settings_mirror PRIVATE ../src)
target_link_libraries(test_settings_mirror PRIVATE testlib::db Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_settings_mirror PRIVATE cxx_std_26)
add_test(NAME test_settings_mirror COMMAND test_settings_mirror)

add_executable(test_domain_portable_read_barrier
    test_domain_portable_read_barrier.cpp
)
target_include_directories(test_domain_portable_read_barrier PRIVATE ../src)
target_link_libraries(test_domain_portable_read_barrier PRIVATE testlib::domain Qt6::Core Qt6::Test)
target_compile_features(test_domain_portable_read_barrier PRIVATE cxx_std_26)
add_test(NAME test_domain_portable_read_barrier COMMAND test_domain_portable_read_barrier)

add_executable(test_mpd_config
    test_mpd_config.cpp
)
target_include_directories(test_mpd_config PRIVATE ../src)
target_link_libraries(test_mpd_config PRIVATE testlib::mpd Qt6::Core Qt6::Test)
target_compile_features(test_mpd_config PRIVATE cxx_std_26)
add_test(NAME test_mpd_config COMMAND test_mpd_config)

add_executable(test_mpd_client
    test_mpd_client.cpp
)
target_include_directories(test_mpd_client PRIVATE ../src)
target_link_libraries(test_mpd_client PRIVATE testlib::mpd Qt6::Core Qt6::Network Qt6::Test)
target_compile_features(test_mpd_client PRIVATE cxx_std_26)
add_test(NAME test_mpd_client COMMAND test_mpd_client)

add_executable(test_mpd_import_worker
    test_mpd_import_worker.cpp
)
target_include_directories(test_mpd_import_worker PRIVATE ../src)
target_link_libraries(test_mpd_import_worker PRIVATE testlib::mpd testlib::db Qt6::Core Qt6::Network Qt6::Sql Qt6::Test)
target_compile_features(test_mpd_import_worker PRIVATE cxx_std_26)
add_test(NAME test_mpd_import_worker COMMAND test_mpd_import_worker)

add_executable(test_listenbrainz_url
    test_listenbrainz_url.cpp
)
target_include_directories(test_listenbrainz_url PRIVATE ../src)
target_link_libraries(test_listenbrainz_url PRIVATE testlib::scrobble Qt6::Core Qt6::Test)
target_compile_features(test_listenbrainz_url PRIVATE cxx_std_26)
add_test(NAME test_listenbrainz_url COMMAND test_listenbrainz_url)

add_executable(test_listenbrainz_multi_destination
    test_listenbrainz_multi_destination.cpp
)
target_include_directories(test_listenbrainz_multi_destination PRIVATE
    ../src
    ${CMAKE_CURRENT_BINARY_DIR}/../generated
)
target_link_libraries(test_listenbrainz_multi_destination PRIVATE testlib::scrobble Qt6::Core Qt6::Network Qt6::Sql Qt6::Test)
target_compile_features(test_listenbrainz_multi_destination PRIVATE cxx_std_26)
add_test(NAME test_listenbrainz_multi_destination COMMAND test_listenbrainz_multi_destination)

add_executable(test_scrobble_destinations
    test_scrobble_destinations.cpp
)
target_include_directories(test_scrobble_destinations PRIVATE ../src)
target_link_libraries(test_scrobble_destinations PRIVATE testlib::scrobble testlib::ui_support Qt6::Core Qt6::Test)
target_compile_features(test_scrobble_destinations PRIVATE cxx_std_26)
add_test(NAME test_scrobble_destinations COMMAND test_scrobble_destinations)

add_executable(test_scrobble_sessions
    test_scrobble_sessions.cpp
)
target_include_directories(test_scrobble_sessions PRIVATE ../src)
target_link_libraries(test_scrobble_sessions PRIVATE testlib::runtime Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_scrobble_sessions PRIVATE cxx_std_26)
add_test(NAME test_scrobble_sessions COMMAND test_scrobble_sessions)

add_executable(test_scrobblers_panel
    test_scrobblers_panel.cpp
)
target_include_directories(test_scrobblers_panel PRIVATE ../src)
target_link_libraries(test_scrobblers_panel PRIVATE testlib::ui_scrobble testlib::scrobble Qt6::Core Qt6::Sql Qt6::Widgets Qt6::Test)
target_compile_features(test_scrobblers_panel PRIVATE cxx_std_26)
add_test(NAME test_scrobblers_panel COMMAND test_scrobblers_panel)
set_tests_properties(test_scrobblers_panel PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_lastfm_api
    test_lastfm_api.cpp
)
target_include_directories(test_lastfm_api PRIVATE ../src)
target_link_libraries(test_lastfm_api PRIVATE testlib::scrobble Qt6::Core Qt6::Network Qt6::Test)
target_compile_features(test_lastfm_api PRIVATE cxx_std_26)
add_test(NAME test_lastfm_api COMMAND test_lastfm_api)

# Search engine tests (no Qt Widgets dependency)
add_executable(test_search_query
    test_search_query.cpp
)
target_include_directories(test_search_query PRIVATE ../src)
target_link_libraries(test_search_query PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_search_query PRIVATE cxx_std_26)
add_test(NAME test_search_query COMMAND test_search_query)

add_executable(test_fuzzy_match
    test_fuzzy_match.cpp
)
target_include_directories(test_fuzzy_match PRIVATE ../src)
target_link_libraries(test_fuzzy_match PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_fuzzy_match PRIVATE cxx_std_26)
add_test(NAME test_fuzzy_match COMMAND test_fuzzy_match)

add_executable(test_fold
    test_fold.cpp
)
target_include_directories(test_fold PRIVATE ../src)
target_link_libraries(test_fold PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_fold PRIVATE cxx_std_26)
target_compile_definitions(test_fold PRIVATE
    FOLD_CASES_PATH="${CMAKE_SOURCE_DIR}/src/search/fold/fold_cases.tsv"
    FOLD_HAN_DATA_PATH="${CMAKE_SOURCE_DIR}/src/search/fold"
)
add_test(NAME test_fold COMMAND test_fold)

add_executable(test_search_matcher_bounds test_search_matcher_bounds.cpp)
target_include_directories(test_search_matcher_bounds PRIVATE ../src)
target_link_libraries(test_search_matcher_bounds PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_search_matcher_bounds PRIVATE cxx_std_26)
add_test(NAME test_search_matcher_bounds COMMAND test_search_matcher_bounds)

add_executable(test_search_index
    test_search_index.cpp
)
target_include_directories(test_search_index PRIVATE ../src)
target_link_libraries(test_search_index PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_search_index PRIVATE cxx_std_26)
add_test(NAME test_search_index COMMAND test_search_index)

add_executable(test_narrowing_cache test_narrowing_cache.cpp)
target_include_directories(test_narrowing_cache PRIVATE ../src)
target_link_libraries(test_narrowing_cache PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_narrowing_cache PRIVATE cxx_std_26)
add_test(NAME test_narrowing_cache COMMAND test_narrowing_cache)

add_executable(test_search_matcher
    test_search_matcher.cpp
)
target_include_directories(test_search_matcher PRIVATE ../src)
target_link_libraries(test_search_matcher PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_search_matcher PRIVATE cxx_std_26)
add_test(NAME test_search_matcher COMMAND test_search_matcher)

add_executable(test_rank_config
    test_rank_config.cpp
)
target_include_directories(test_rank_config PRIVATE ../src)
target_link_libraries(test_rank_config PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_rank_config PRIVATE cxx_std_26)
add_test(NAME test_rank_config COMMAND test_rank_config)

add_executable(test_exclusion
    test_exclusion.cpp
)
target_include_directories(test_exclusion PRIVATE ../src)
target_link_libraries(test_exclusion PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_exclusion PRIVATE cxx_std_26)
add_test(NAME test_exclusion COMMAND test_exclusion)

add_executable(test_result_ranker
    test_result_ranker.cpp
)
target_include_directories(test_result_ranker PRIVATE ../src)
target_link_libraries(test_result_ranker PRIVATE testlib::search Qt6::Core Qt6::Test)
target_compile_features(test_result_ranker PRIVATE cxx_std_26)
add_test(NAME test_result_ranker COMMAND test_result_ranker)

add_executable(test_main_panel_keybindings
    test_main_panel_keybindings.cpp
)
target_include_directories(test_main_panel_keybindings PRIVATE ../src)
target_link_libraries(test_main_panel_keybindings PRIVATE testlib::ui_support Qt6::Core Qt6::Gui Qt6::Test)
target_compile_features(test_main_panel_keybindings PRIVATE cxx_std_26)
add_test(NAME test_main_panel_keybindings COMMAND test_main_panel_keybindings)

add_executable(test_navigation_scroll
    test_navigation_scroll.cpp
)
target_include_directories(test_navigation_scroll PRIVATE ../src)
target_link_libraries(test_navigation_scroll PRIVATE testlib::ui_support Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_navigation_scroll PRIVATE cxx_std_26)
add_test(NAME test_navigation_scroll COMMAND test_navigation_scroll)
set_tests_properties(test_navigation_scroll PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_panel_border_style
    test_panel_border_style.cpp
)
target_include_directories(test_panel_border_style PRIVATE ../src)
target_link_libraries(test_panel_border_style PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_panel_border_style PRIVATE cxx_std_26)
add_test(NAME test_panel_border_style COMMAND test_panel_border_style)

add_executable(test_queue_table
    test_queue_table.cpp
)
target_include_directories(test_queue_table PRIVATE ../src)
target_link_libraries(test_queue_table PRIVATE testlib::ui_tables Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_queue_table PRIVATE cxx_std_26)
add_test(NAME test_queue_table COMMAND test_queue_table)
set_tests_properties(test_queue_table PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_playlist_view
    test_playlist_view.cpp
)
target_include_directories(test_playlist_view PRIVATE ../src)
target_link_libraries(test_playlist_view PRIVATE testlib::ui_tables Qt6::Core Qt6::Sql Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_playlist_view PRIVATE cxx_std_26)
add_test(NAME test_playlist_view COMMAND test_playlist_view)
set_tests_properties(test_playlist_view PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_responsive_column_layout
    test_responsive_column_layout.cpp
)
target_include_directories(test_responsive_column_layout PRIVATE ../src)
target_link_libraries(test_responsive_column_layout PRIVATE testlib::ui_tables Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_responsive_column_layout PRIVATE cxx_std_26)
add_test(NAME test_responsive_column_layout COMMAND test_responsive_column_layout)
set_tests_properties(test_responsive_column_layout PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_playlist_import
    test_playlist_import.cpp
)
target_include_directories(test_playlist_import PRIVATE ../src)
target_link_libraries(test_playlist_import PRIVATE testlib::playlist Qt6::Core Qt6::Test)
target_compile_features(test_playlist_import PRIVATE cxx_std_26)
add_test(NAME test_playlist_import COMMAND test_playlist_import)

add_executable(test_playlist_import_dialog
    test_playlist_import_dialog.cpp
)
target_include_directories(test_playlist_import_dialog PRIVATE ../src)
target_link_libraries(test_playlist_import_dialog PRIVATE "$<LINK_ONLY:testlib::ui_dialogs>" testlib::playlist Qt6::Widgets Qt6::Test)
target_compile_features(test_playlist_import_dialog PRIVATE cxx_std_26)
add_test(NAME test_playlist_import_dialog COMMAND test_playlist_import_dialog)
set_tests_properties(test_playlist_import_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME test_extension_service_exchange
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/extension_service_exchange.py
)
add_test(NAME test_features_pack
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_features_pack.py $<TARGET_FILE:muzaiten>
            --scratch ${CMAKE_CURRENT_BINARY_DIR}/test_features_pack)
set_tests_properties(test_features_pack PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
add_test(NAME test_version
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_version.py
)
add_test(NAME test_features_status
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_features_status.py $<TARGET_FILE:muzaiten>
)
add_test(NAME test_features_indexes
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_features_indexes.py $<TARGET_FILE:muzaiten>
)
add_test(NAME test_umber_scrobblers COMMAND muzaiten-umber --backend cpu --smoke-scrobblers)
set_tests_properties(test_umber_scrobblers PROPERTIES ENVIRONMENT
    "SDL_VIDEO_DRIVER=offscreen;SDL_AUDIO_DRIVER=dummy;MUZAITEN_DEMO_SILENT_AUDIO=1")
add_test(NAME test_gui_launcher COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_gui_launcher.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_storage_cli COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_storage_cli.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_runtime_timing COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_runtime_timing.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_umber_control COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_control.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_umber_boot COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_boot.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_cli_version
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_version.py
            ${CMAKE_COMMAND} ${CMAKE_BINARY_DIR} "${MUZAITEN_VERSION}"
)
add_test(NAME test_vendored_stack_integrity
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_vendored_stack_integrity.py
            "${CMAKE_SOURCE_DIR}"
)
add_test(NAME test_front_command
    COMMAND ${umber_display} ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_front_command.py $<TARGET_FILE:muzaiten>
)
add_test(NAME test_startup_storage
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_startup_storage.py $<TARGET_FILE:muzaiten-qt-fixture>
)
add_test(NAME test_store_generation
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_store_generation.py
            $<TARGET_FILE:muzaiten-qt-fixture> $<TARGET_FILE:muzaiten> $<TARGET_FILE:muzaiten>
)
add_test(NAME test_demo_screens
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_demo_screens.py
)
add_test(NAME test_playlist_converter
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_playlist_converter.py
            ${CMAKE_SOURCE_DIR}/tools/playlist-import/muzaiten-import)
add_test(NAME test_arch_provider_gate
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_arch_provider_gate.py
            ${CMAKE_SOURCE_DIR}/packaging/features-clap/check-arch-gate.py)
add_test(NAME test_fold_sweep
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_fold_sweep.py)
add_test(NAME test_fold_han_data
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_fold_han_data.py ${CMAKE_SOURCE_DIR})
add_test(NAME test_fold_han_rare
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_fold_han_rare.py)

add_executable(test_idle_timers
    test_idle_timers.cpp
)
target_include_directories(test_idle_timers PRIVATE ../src .)
target_link_libraries(test_idle_timers PRIVATE testlib::runtime testlib::ui_app Qt6::Core Qt6::Widgets Qt6::Test)
target_compile_features(test_idle_timers PRIVATE cxx_std_26)
add_test(NAME test_idle_timers COMMAND test_idle_timers)
set_tests_properties(test_idle_timers PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_allocator_and_lazy_history
    test_allocator_and_lazy_history.cpp
)
target_include_directories(test_allocator_and_lazy_history PRIVATE ../src)
target_link_libraries(test_allocator_and_lazy_history PRIVATE testlib::core testlib::domain testlib::scrobble Qt6::Core Qt6::Test)
target_compile_features(test_allocator_and_lazy_history PRIVATE cxx_std_26)
add_test(NAME test_allocator_and_lazy_history COMMAND test_allocator_and_lazy_history)

add_executable(test_keybindings_dialog
    test_keybindings_dialog.cpp
)
target_include_directories(test_keybindings_dialog PRIVATE ../src)
target_link_libraries(test_keybindings_dialog PRIVATE testlib::ui_dialogs Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_keybindings_dialog PRIVATE cxx_std_26)
add_test(NAME test_keybindings_dialog COMMAND test_keybindings_dialog)
set_tests_properties(test_keybindings_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_album_grid
    test_album_grid.cpp
    ArtworkCacheStub.cpp
    ../src/scanner/ArtworkCache.h
    ../resources/resources.qrc
)
target_include_directories(test_album_grid PRIVATE ../src ${CMAKE_CURRENT_BINARY_DIR}/../generated)
target_link_libraries(test_album_grid PRIVATE testlib::ui_library Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Test)
target_compile_features(test_album_grid PRIVATE cxx_std_26)
add_test(NAME test_album_grid COMMAND test_album_grid)
set_tests_properties(test_album_grid PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_music_explorer_view
    test_music_explorer_view.cpp
    ArtworkCacheStub.cpp
    ../src/scanner/ArtworkCache.h
    ../resources/resources.qrc
)
target_include_directories(test_music_explorer_view PRIVATE ../src ${CMAKE_CURRENT_BINARY_DIR}/../generated)
target_link_libraries(test_music_explorer_view PRIVATE testlib::ui_library Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Test)
target_compile_features(test_music_explorer_view PRIVATE cxx_std_26)
add_test(NAME test_music_explorer_view COMMAND test_music_explorer_view)
set_tests_properties(test_music_explorer_view PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_view_artwork_size
    test_view_artwork_size.cpp
    ../resources/resources.qrc
)
target_include_directories(test_view_artwork_size PRIVATE ../src ${CMAKE_CURRENT_BINARY_DIR}/../generated)
target_link_libraries(test_view_artwork_size PRIVATE "$<LINK_ONLY:testlib::artwork>" testlib::ui_library Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Test PkgConfig::TAGLIB)
target_compile_features(test_view_artwork_size PRIVATE cxx_std_26)
add_test(NAME test_view_artwork_size COMMAND test_view_artwork_size)
set_tests_properties(test_view_artwork_size PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
add_test(NAME test_view_artwork_size_hidpi COMMAND test_view_artwork_size)
set_tests_properties(test_view_artwork_size_hidpi PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=2")

add_executable(test_panel_search_bar
    test_panel_search_bar.cpp
)
target_include_directories(test_panel_search_bar PRIVATE ../src ${CMAKE_CURRENT_BINARY_DIR}/../generated)
target_link_libraries(test_panel_search_bar PRIVATE testlib::ui_search Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_panel_search_bar PRIVATE cxx_std_26)
add_test(NAME test_panel_search_bar COMMAND test_panel_search_bar)
set_tests_properties(test_panel_search_bar PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_panel_search
    test_panel_search.cpp
)
target_include_directories(test_panel_search PRIVATE ../src ${CMAKE_CURRENT_BINARY_DIR}/../generated)
target_link_libraries(test_panel_search PRIVATE testlib::ui_search Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_panel_search PRIVATE cxx_std_26)
add_test(NAME test_panel_search COMMAND test_panel_search)
set_tests_properties(test_panel_search PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_player_core
    test_player_core.cpp
)
target_include_directories(test_player_core PRIVATE ../src)
target_link_libraries(test_player_core PRIVATE testlib::player testlib::playback Qt6::Core Qt6::Test)
target_compile_features(test_player_core PRIVATE cxx_std_26)
add_test(NAME test_player_core COMMAND test_player_core)
set_tests_properties(test_player_core PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
add_test(NAME test_s0_fresh_like_state COMMAND test_player_core freshServiceLikeStateReplacesExisting)
set_tests_properties(test_s0_fresh_like_state PROPERTIES TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_playback_analysis test_playback_analysis.cpp)
target_include_directories(test_playback_analysis PRIVATE ../src)
target_link_libraries(test_playback_analysis PRIVATE testlib::playback Qt6::Core Qt6::Network Qt6::Test PkgConfig::GSTREAMER)
target_compile_features(test_playback_analysis PRIVATE cxx_std_26)
add_test(NAME test_playback_analysis COMMAND test_playback_analysis)
set_tests_properties(test_playback_analysis PROPERTIES ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")

add_executable(test_gstreamer_playback
    test_gstreamer_playback.cpp
)
target_include_directories(test_gstreamer_playback PRIVATE ../src)
target_link_libraries(test_gstreamer_playback PRIVATE testlib::player testlib::playback muzaiten_playback_qt Qt6::Core Qt6::Network Qt6::Test PkgConfig::GSTREAMER)
target_compile_features(test_gstreamer_playback PRIVATE cxx_std_26)
add_test(NAME test_gstreamer_playback COMMAND test_gstreamer_playback)
set_tests_properties(test_gstreamer_playback PROPERTIES ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")

add_executable(test_host_stream_fetcher
    test_host_stream_fetcher.cpp
)
target_include_directories(test_host_stream_fetcher PRIVATE ../src)
target_link_libraries(test_host_stream_fetcher PRIVATE testlib::player testlib::playback Qt6::Core Qt6::Network Qt6::Test PkgConfig::GSTREAMER)
target_compile_features(test_host_stream_fetcher PRIVATE cxx_std_26)
add_test(NAME test_host_stream_fetcher COMMAND test_host_stream_fetcher)
set_tests_properties(test_host_stream_fetcher PROPERTIES ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")

add_executable(test_audio_device_control
    test_audio_device_control.cpp
    AudioDeviceFixtures.h
)
target_include_directories(test_audio_device_control PRIVATE ../src)
target_link_libraries(test_audio_device_control PRIVATE testlib::playback Qt6::Core Qt6::Test)
target_compile_features(test_audio_device_control PRIVATE cxx_std_26)
add_test(NAME test_audio_device_control COMMAND test_audio_device_control)

add_executable(test_playback_profile_dialog
    test_playback_profile_dialog.cpp
)
target_include_directories(test_playback_profile_dialog PRIVATE ../src)
target_link_libraries(test_playback_profile_dialog PRIVATE testlib::ui_dialogs testlib::playback Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_playback_profile_dialog PRIVATE cxx_std_26)
add_test(NAME test_playback_profile_dialog COMMAND test_playback_profile_dialog)

add_executable(test_artwork_cache_dialog test_artwork_cache_dialog.cpp)
target_include_directories(test_artwork_cache_dialog PRIVATE ../src)
target_link_libraries(test_artwork_cache_dialog PRIVATE testlib::ui_dialogs Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Test)
target_compile_features(test_artwork_cache_dialog PRIVATE cxx_std_26)
add_test(NAME test_artwork_cache_dialog COMMAND test_artwork_cache_dialog)
set_tests_properties(test_artwork_cache_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_legacy_adoption_dialog test_legacy_adoption_dialog.cpp)
target_include_directories(test_legacy_adoption_dialog PRIVATE ../src)
target_link_libraries(test_legacy_adoption_dialog PRIVATE testlib::ui_app testlib::musicdata Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_legacy_adoption_dialog PRIVATE cxx_std_26)
add_test(NAME test_legacy_adoption_dialog COMMAND test_legacy_adoption_dialog)
set_tests_properties(test_legacy_adoption_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_checkpoint_restore_dialog test_checkpoint_restore_dialog.cpp)
target_include_directories(test_checkpoint_restore_dialog PRIVATE ../src domain)
target_link_libraries(test_checkpoint_restore_dialog PRIVATE testlib::ui_app testlib::domain testlib::runtime Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_checkpoint_restore_dialog PRIVATE cxx_std_26)
add_test(NAME test_checkpoint_restore_dialog COMMAND test_checkpoint_restore_dialog)
set_tests_properties(test_checkpoint_restore_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)

add_test(NAME test_ordinary_checkpoint_successor
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/test_ordinary_checkpoint_successor.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten-qt-fixture>" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_domain_checkpoint_caller>")
set_tests_properties(test_ordinary_checkpoint_successor PROPERTIES TIMEOUT 120 LABELS publication
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QPA_PLATFORMTHEME=")

add_executable(test_shared_output_routing
    test_shared_output_routing.cpp
    PrivateAudioGraph.h
)
target_include_directories(test_shared_output_routing PRIVATE ../src)
target_link_libraries(test_shared_output_routing PRIVATE testlib::playback Qt6::Core Qt6::Test PkgConfig::GSTREAMER)
target_compile_features(test_shared_output_routing PRIVATE cxx_std_26)
add_test(NAME test_shared_output_routing COMMAND test_shared_output_routing)

add_executable(test_ipc_server
    test_ipc_server.cpp
)
target_include_directories(test_ipc_server PRIVATE ../src)
target_link_libraries(test_ipc_server PRIVATE testlib::ipc Qt6::Core Qt6::Network Qt6::Test)
target_compile_features(test_ipc_server PRIVATE cxx_std_26)
add_test(NAME test_ipc_server COMMAND test_ipc_server)
set_tests_properties(test_ipc_server PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_shutdown_signal_guard
    test_shutdown_signal_guard.cpp
)
target_include_directories(test_shutdown_signal_guard PRIVATE ../src)
target_link_libraries(test_shutdown_signal_guard PRIVATE testlib::core Qt6::Core Qt6::Test)
target_compile_features(test_shutdown_signal_guard PRIVATE cxx_std_26)
add_test(NAME test_shutdown_signal_guard COMMAND test_shutdown_signal_guard)

add_executable(test_menu_highlight_style test_menu_highlight_style.cpp)
target_include_directories(test_menu_highlight_style PRIVATE ../src)
target_link_libraries(test_menu_highlight_style PRIVATE testlib::ui_support Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_menu_highlight_style PRIVATE cxx_std_26)
add_test(NAME test_menu_highlight_style COMMAND test_menu_highlight_style)
set_tests_properties(test_menu_highlight_style PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_scrobbling_dialog test_scrobbling_dialog.cpp)
target_include_directories(test_scrobbling_dialog PRIVATE ../src)
target_link_libraries(test_scrobbling_dialog PRIVATE testlib::ui_scrobble testlib::scrobble Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_scrobbling_dialog PRIVATE cxx_std_26)
add_test(NAME test_scrobbling_dialog COMMAND test_scrobbling_dialog)
set_tests_properties(test_scrobbling_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_listening_history_panel test_listening_history_panel.cpp)
target_include_directories(test_listening_history_panel PRIVATE ../src)
target_link_libraries(test_listening_history_panel PRIVATE testlib::ui_scrobble testlib::scrobble Qt6::Core Qt6::Gui Qt6::Sql Qt6::Widgets Qt6::Test)
target_compile_features(test_listening_history_panel PRIVATE cxx_std_26)
add_test(NAME test_listening_history_panel COMMAND test_listening_history_panel)
set_tests_properties(test_listening_history_panel PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_main_window_navigation
    test_main_window_navigation.cpp
    ../resources/resources.qrc
)
add_executable(semantic_status_fixture
    semantic_status_fixture.cpp
    ../src/features/ProviderClient.cpp
)
target_include_directories(semantic_status_fixture PRIVATE ../src)
target_link_libraries(semantic_status_fixture PRIVATE Qt6::Core)
target_compile_features(semantic_status_fixture PRIVATE cxx_std_26)
target_compile_options(semantic_status_fixture PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
add_dependencies(test_main_window_navigation semantic_status_fixture)
add_executable(test_semantic_status_process test_semantic_status_process.cpp)
target_include_directories(test_semantic_status_process PRIVATE ../src)
target_link_libraries(test_semantic_status_process PRIVATE Qt6::Core Qt6::Test)
target_compile_features(test_semantic_status_process PRIVATE cxx_std_26)
target_compile_options(test_semantic_status_process PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
add_dependencies(test_semantic_status_process semantic_status_fixture)
add_test(NAME test_semantic_status_process COMMAND test_semantic_status_process)
target_include_directories(test_main_window_navigation PRIVATE ../src)
target_link_libraries(test_main_window_navigation PRIVATE testlib::app testlib::ui_app Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_main_window_navigation PRIVATE cxx_std_26)
add_test(NAME test_main_window_navigation COMMAND test_main_window_navigation)
set_tests_properties(test_main_window_navigation PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
add_test(NAME test_s0_sidebar_add_to_playlist COMMAND test_main_window_navigation sidebarQueueForwardsAddToPlaylist)
set_tests_properties(test_s0_sidebar_add_to_playlist PROPERTIES TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
add_test(NAME test_s0_lazy_queue_screen_hydration COMMAND test_main_window_navigation lazyQueueScreenReceivesRadioAndDiffState)
set_tests_properties(test_s0_lazy_queue_screen_hydration PROPERTIES TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
add_test(NAME test_s0_extensions_dialog_update_banner COMMAND test_main_window_navigation updateBannerPreservesAccountAndRowsOnRefresh)
set_tests_properties(test_s0_extensions_dialog_update_banner PROPERTIES TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_local_file_explorer test_local_file_explorer.cpp ../resources/resources.qrc)
target_link_libraries(test_local_file_explorer PRIVATE testlib::app testlib::ui_app testlib::cli Qt6::Test
    PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_local_file_explorer PRIVATE cxx_std_26)
add_test(NAME test_local_file_explorer COMMAND test_local_file_explorer
    selectedDesktopJourney pendingExplorerPlaybackRefusalAndSupersession measuredNarrowAndWideReads selectedCataloguePanels freshAlbum selectedSearch personalRatingControls playerBarPersonalEditsSurviveFrontierAdvances optimisticCoalescedRatingUx ratingsAfterTagPublishAvoidRebuildsAndStaleErrors bulkRatingAndFlagPacingAndShutdownFlush coreAlbumRatingsAndSorting unknownAndAlbumlessGrouping multiArtistSplitAndSidebarGrouping fileSummaryBackfillAndActiveRatingsParity)
add_test(NAME test_large_catalogue_projection COMMAND test_local_file_explorer largeCatalogueProjection)
set_tests_properties(test_large_catalogue_projection PROPERTIES TIMEOUT 90)
add_test(NAME test_boot_and_browse_perf COMMAND test_local_file_explorer bootAndBrowsePerformanceRegressions)
set_tests_properties(test_boot_and_browse_perf PROPERTIES TIMEOUT 90)
add_test(NAME test_selected_mpd_import COMMAND test_local_file_explorer selectedMpdImport)
set_tests_properties(test_selected_mpd_import PROPERTIES TIMEOUT 60)
add_test(NAME test_core_playlist_parity COMMAND test_local_file_explorer corePlaylistParity sharingPrivacyOccurrenceExtensions corePlaylistLazyLoading)
add_test(NAME test_playlist_match_picker COMMAND test_local_file_explorer playlistPickerActivation playlistOriginalCandidates)
add_test(NAME test_core_queue_parity COMMAND test_local_file_explorer coreQueueParity)
add_test(NAME test_core_history_parity COMMAND test_local_file_explorer coreHistoryParity)
add_test(NAME test_core_flags_parity COMMAND test_local_file_explorer coreFlagsParity)
add_test(NAME test_portable_track_annotations COMMAND test_local_file_explorer portableTrackAnnotationsRequireAcceptedFile)
set_tests_properties(test_portable_track_annotations PROPERTIES TIMEOUT 40)
add_test(NAME test_core_radio_parity COMMAND test_local_file_explorer coreRadioParity)
add_test(NAME test_core_radio_runtime_point_lookups COMMAND test_local_file_explorer coreRadioRuntimePointLookups)
set_tests_properties(test_core_radio_runtime_point_lookups PROPERTIES TIMEOUT 60)
add_library(test_portable_sql_guard SHARED fixtures/portable_sql_guard.cpp)
set_target_properties(test_portable_sql_guard PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_portable_sql_guard PRIVATE ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_portable_sql_guard PRIVATE cxx_std_26)
add_dependencies(test_local_file_explorer test_portable_sql_guard)
add_test(NAME test_portable_import_desktop COMMAND test_local_file_explorer portableImportDesktop)
add_test(NAME test_legacy_playlist_ingress COMMAND test_local_file_explorer legacyPlaylistIngress)
add_test(NAME test_core_portable_controls COMMAND test_local_file_explorer portableControls remoteMetadataRedaction)
set_tests_properties(test_core_portable_controls PROPERTIES TIMEOUT 60)

add_executable(test_ui_refusals_and_duplicates
    test_ui_refusals_and_duplicates.cpp
    ../resources/resources.qrc)
target_include_directories(test_ui_refusals_and_duplicates PRIVATE ../src)
target_link_libraries(test_ui_refusals_and_duplicates PRIVATE
    testlib::app testlib::ui_app testlib::domain Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Test
    ${MUZAITEN_SQLITE_TARGET} PkgConfig::TAGLIB)
target_compile_features(test_ui_refusals_and_duplicates PRIVATE cxx_std_26)
add_test(NAME test_ui_refusals_and_duplicates COMMAND test_ui_refusals_and_duplicates)
set_tests_properties(test_ui_refusals_and_duplicates PROPERTIES TIMEOUT 120)

add_executable(test_core_adhoc_files
    test_core_adhoc_files.cpp
    ../resources/resources.qrc)
target_include_directories(test_core_adhoc_files PRIVATE ../src)
target_link_libraries(test_core_adhoc_files PRIVATE
    testlib::app testlib::ui_app testlib::domain Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Sql Qt6::Network Qt6::Test
    ${MUZAITEN_SQLITE_TARGET} PkgConfig::TAGLIB)
target_compile_features(test_core_adhoc_files PRIVATE cxx_std_26)
add_test(NAME test_core_adhoc_files COMMAND test_core_adhoc_files)
set_tests_properties(test_core_adhoc_files PROPERTIES TIMEOUT 120)

add_test(NAME test_core_history_desktop COMMAND test_local_file_explorer coreHistoryDesktop)
set_tests_properties(test_core_history_desktop PROPERTIES TIMEOUT 50)
add_test(NAME test_core_queue_desktop COMMAND test_local_file_explorer coreQueueDesktop)
set_tests_properties(test_core_queue_desktop PROPERTIES TIMEOUT 50)
add_test(NAME test_core_queue_ratings COMMAND test_local_file_explorer coreQueueRatingsAndLegacyPaths)
set_tests_properties(test_core_queue_ratings PROPERTIES TIMEOUT 60)
add_test(NAME test_checkpoint_queue_listens COMMAND test_local_file_explorer checkpointQueueListens)
set_tests_properties(test_checkpoint_queue_listens PROPERTIES TIMEOUT 45)
set_tests_properties(test_local_file_explorer PROPERTIES TIMEOUT 150)
set_tests_properties(test_core_playlist_parity test_core_queue_parity test_core_history_parity test_core_flags_parity test_core_radio_parity PROPERTIES TIMEOUT 40
    ENVIRONMENT "MUZAITEN_PARITY_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/legacy_parity/expected.json")

add_executable(test_recovery_directory test_recovery_directory.cpp)
target_link_libraries(test_recovery_directory PRIVATE testlib::runtime testlib::domain Qt6::Test)
target_compile_features(test_recovery_directory PRIVATE cxx_std_26)
add_test(NAME test_recovery_directory COMMAND test_recovery_directory)
set_tests_properties(test_recovery_directory PROPERTIES TIMEOUT 30)


add_executable(test_semantic_status_navigation
    test_semantic_status_navigation.cpp
    ../resources/resources.qrc)
target_include_directories(test_semantic_status_navigation PRIVATE ../src)
target_link_libraries(test_semantic_status_navigation PRIVATE
    testlib::app testlib::ui_app Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
target_compile_features(test_semantic_status_navigation PRIVATE cxx_std_26)
add_dependencies(test_semantic_status_navigation semantic_status_fixture muzaiten)
add_test(NAME test_semantic_status_navigation COMMAND test_semantic_status_navigation)
set_tests_properties(test_semantic_status_navigation PROPERTIES ENVIRONMENT
    "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>")

foreach(navigation_part output scan)
    set(navigation_target "test_${navigation_part}_navigation")
    add_executable(${navigation_target} "${navigation_target}.cpp" ../resources/resources.qrc)
    target_include_directories(${navigation_target} PRIVATE ../src)
    target_link_libraries(${navigation_target} PRIVATE
        testlib::app testlib::ui_app Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
    target_compile_features(${navigation_target} PRIVATE cxx_std_26)
    add_test(NAME ${navigation_target} COMMAND ${navigation_target})
    set_tests_properties(${navigation_target} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endforeach()

add_executable(test_feature_index_maintenance test_feature_index_maintenance.cpp)
add_dependencies(test_feature_index_maintenance muzaiten)
target_include_directories(test_feature_index_maintenance PRIVATE ../src)
target_link_libraries(test_feature_index_maintenance PRIVATE testlib::app testlib::ui_app Qt6::Core Qt6::Gui Qt6::Sql Qt6::Widgets Qt6::Test)
target_compile_features(test_feature_index_maintenance PRIVATE cxx_std_26)
add_test(NAME test_feature_index_maintenance COMMAND test_feature_index_maintenance)
set_tests_properties(test_feature_index_maintenance PROPERTIES ENVIRONMENT
    "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>")

# Offline matcher benchmark tool (dev only; not a registered test). Needs a real
# library.sqlite copy: ./playlist_match_bench <library.sqlite> <playlist.jsonl ...>
# Off by default so a normal build pays nothing; enable with
#   cmake -DMUZAITEN_BUILD_MATCH_BENCH=ON
option(MUZAITEN_BUILD_MATCH_BENCH "Build the offline playlist-matcher benchmark tool" OFF)
if(MUZAITEN_BUILD_MATCH_BENCH)
add_executable(playlist_match_bench
    ../tools/playlist-import/match_bench.cpp
)
target_include_directories(playlist_match_bench PRIVATE ../src)
target_link_libraries(playlist_match_bench PRIVATE testlib::playlist Qt6::Core Qt6::Sql)
target_compile_features(playlist_match_bench PRIVATE cxx_std_26)
endif()

add_test(NAME test_headless_runtime_sliced_ipc
    COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_headless_runtime.py"
        "${MUZAITEN_RUNTIME_SYMLINK}"
        "$<TARGET_FILE:muzaiten>"
)
set_tests_properties(test_headless_runtime_sliced_ipc PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

add_test(NAME test_desktop_remote_attach
    COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_desktop_remote_attach.py"
        "${MUZAITEN_RUNTIME_SYMLINK}"
        "$<TARGET_FILE:muzaiten-qt-fixture>"
        "$<TARGET_FILE:muzaiten>"
)
set_tests_properties(test_desktop_remote_attach PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

add_executable(test_runtime_ipc_client test_runtime_ipc_client.cpp)
add_dependencies(test_runtime_ipc_client muzaiten-runtime)
target_include_directories(test_runtime_ipc_client PRIVATE ../src)
target_link_libraries(test_runtime_ipc_client PRIVATE testlib::ipc Qt6::Core Qt6::Network Qt6::Test)
target_compile_features(test_runtime_ipc_client PRIVATE cxx_std_26)
add_test(NAME test_runtime_ipc_client COMMAND test_runtime_ipc_client)
set_tests_properties(test_runtime_ipc_client PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

add_executable(test_runtime_ipc_v2 test_runtime_ipc_v2.cpp)
add_dependencies(test_runtime_ipc_v2 muzaiten-runtime muzaiten-artwork-signer)
target_include_directories(test_runtime_ipc_v2 PRIVATE ../src)
target_link_libraries(test_runtime_ipc_v2 PRIVATE testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core Qt6::Core Qt6::Network Qt6::Sql Qt6::Test PkgConfig::TAGLIB)
target_compile_features(test_runtime_ipc_v2 PRIVATE cxx_std_26)
target_compile_options(test_runtime_ipc_v2 PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
add_test(NAME test_runtime_ipc_v2 COMMAND test_runtime_ipc_v2)
# The end-to-end cases start separate legacy and Core runtimes and wait for clean shutdown.
set_tests_properties(test_runtime_ipc_v2 PROPERTIES
    TIMEOUT 150
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_PREFERENCES_SAMPLE_MANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_preferences_sample.extension.json;MUZAITEN_DEMO_SILENT_AUDIO=1"
)
add_test(NAME test_extension_settings_ipc COMMAND test_runtime_ipc_v2 extensionSettingsIpcContract)
set_tests_properties(test_extension_settings_ipc PROPERTIES
    TIMEOUT 45
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_PREFERENCES_SAMPLE_MANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_preferences_sample.extension.json;MUZAITEN_DEMO_SILENT_AUDIO=1"
)
add_test(NAME test_scrobble_threshold_ipc COMMAND test_runtime_ipc_v2 scrobbleThresholdIpcAndPersistence)
set_tests_properties(test_scrobble_threshold_ipc PROPERTIES
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_DEMO_SILENT_AUDIO=1"
)

# Cross the compact-page threshold so that the first scan cannot rely on
# materializing every track to obtain its title and sort key.
add_test(NAME test_library_compact_restart COMMAND test_runtime_ipc_v2 libraryProjectionAcrossRestarts)
set_tests_properties(test_library_compact_restart PROPERTIES TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_LIBRARY_SCALE=2100")

add_executable(test_startup_stall_regression test_startup_stall_regression.cpp)
add_dependencies(test_startup_stall_regression muzaiten-runtime)
target_include_directories(test_startup_stall_regression PRIVATE ../src)
target_link_libraries(test_startup_stall_regression PRIVATE testlib::runtime testlib::ipc testlib::playback testlib::domain Qt6::Core Qt6::Network Qt6::Test)
target_compile_features(test_startup_stall_regression PRIVATE cxx_std_26)
add_test(NAME test_startup_stall_regression COMMAND test_startup_stall_regression)
set_tests_properties(test_startup_stall_regression PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

get_property(MUZAITEN_REGISTERED_TESTS DIRECTORY PROPERTY TESTS)
foreach(registered_test IN LISTS MUZAITEN_REGISTERED_TESTS)
    get_property(test_environment TEST ${registered_test} PROPERTY ENVIRONMENT)
    set(has_qpa_platform FALSE)
    foreach(entry IN LISTS test_environment)
        if(entry MATCHES "^QT_QPA_PLATFORM=")
            set(has_qpa_platform TRUE)
            break()
        endif()
    endforeach()
    if(has_qpa_platform)
        set_property(TEST ${registered_test} APPEND PROPERTY ENVIRONMENT "QT_QPA_PLATFORMTHEME=")
    else()
        set_property(TEST ${registered_test} APPEND PROPERTY
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" "QT_QPA_PLATFORMTHEME=")
    endif()
endforeach()

add_executable(test_taste_profile test_taste_profile.cpp)
target_include_directories(test_taste_profile PRIVATE ../src)
target_link_libraries(test_taste_profile PRIVATE testlib::db testlib::features testlib::reco Qt6::Core Qt6::Sql Qt6::Test)
target_compile_features(test_taste_profile PRIVATE cxx_std_26)
add_dependencies(test_taste_profile muzaiten)
add_test(NAME test_taste_profile COMMAND test_taste_profile)

add_executable(test_taste_profile_dialog
    test_taste_profile_dialog.cpp
)
target_include_directories(test_taste_profile_dialog PRIVATE ../src)
target_link_libraries(test_taste_profile_dialog PRIVATE "$<LINK_ONLY:testlib::ui_dialogs>" testlib::db testlib::reco Qt6::Concurrent Qt6::Core Qt6::Widgets Qt6::Sql Qt6::Test)
target_compile_features(test_taste_profile_dialog PRIVATE cxx_std_26)
add_test(NAME test_taste_profile_dialog COMMAND test_taste_profile_dialog)
set_tests_properties(test_taste_profile_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45)

add_executable(test_taste_radio_appcore test_taste_radio_appcore.cpp)
target_include_directories(test_taste_radio_appcore PRIVATE ../src)
target_link_libraries(test_taste_radio_appcore PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(test_taste_radio_appcore PRIVATE cxx_std_26)
add_test(NAME test_taste_radio_appcore COMMAND test_taste_radio_appcore)
set_tests_properties(test_taste_radio_appcore PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45)

add_executable(test_core_exact_content_identity test_core_exact_content_identity.cpp)
target_include_directories(test_core_exact_content_identity PRIVATE ../src)
target_link_libraries(test_core_exact_content_identity PRIVATE testlib::app testlib::ui_app Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_exact_content_identity PRIVATE cxx_std_26)
add_test(NAME test_core_exact_content_identity COMMAND test_core_exact_content_identity)
set_tests_properties(test_core_exact_content_identity PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 90)

add_executable(test_core_chromaprint_evidence test_core_chromaprint_evidence.cpp)
target_include_directories(test_core_chromaprint_evidence PRIVATE ../src)
target_link_libraries(test_core_chromaprint_evidence PRIVATE testlib::app testlib::ui_app testlib::audio_fingerprint Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_chromaprint_evidence PRIVATE cxx_std_26)
add_dependencies(test_core_chromaprint_evidence muzaiten mdm-conform)
add_test(NAME test_core_chromaprint_evidence COMMAND test_core_chromaprint_evidence)
set_tests_properties(test_core_chromaprint_evidence PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
    TIMEOUT 120)

add_executable(test_core_local_audio_match test_core_local_audio_match.cpp)
target_include_directories(test_core_local_audio_match PRIVATE ../src)
target_link_libraries(test_core_local_audio_match PRIVATE testlib::app testlib::ui_app testlib::audio_fingerprint Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_local_audio_match PRIVATE cxx_std_26)
add_dependencies(test_core_local_audio_match muzaiten mdm-conform)
add_test(NAME test_core_local_audio_match COMMAND test_core_local_audio_match)
set_tests_properties(test_core_local_audio_match PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
    TIMEOUT 120)

add_executable(test_core_authority_resolver test_core_authority_resolver.cpp)
target_include_directories(test_core_authority_resolver PRIVATE ../src)
target_link_libraries(test_core_authority_resolver PRIVATE testlib::app testlib::ui_app testlib::authority testlib::audio_fingerprint Qt6::Network Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_authority_resolver PRIVATE cxx_std_26)
add_dependencies(test_core_authority_resolver muzaiten mdm-conform)
add_test(NAME test_core_authority_resolver COMMAND test_core_authority_resolver)
set_tests_properties(test_core_authority_resolver PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
    TIMEOUT 120)

add_executable(test_radio_jit test_radio_jit.cpp)
target_include_directories(test_radio_jit PRIVATE ../src)
target_link_libraries(test_radio_jit PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(test_radio_jit PRIVATE cxx_std_26)
add_test(NAME test_radio_jit COMMAND test_radio_jit)
set_tests_properties(test_radio_jit PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45)

add_executable(test_queue_autoplay test_queue_autoplay.cpp)
target_include_directories(test_queue_autoplay PRIVATE ../src)
target_link_libraries(test_queue_autoplay PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(test_queue_autoplay PRIVATE cxx_std_26)
add_dependencies(test_queue_autoplay muzaiten)
add_test(NAME test_queue_autoplay COMMAND test_queue_autoplay)
set_tests_properties(test_queue_autoplay PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)

add_executable(test_radio_start_preparation test_radio_start_preparation.cpp)
target_include_directories(test_radio_start_preparation PRIVATE ../src)
target_link_libraries(test_radio_start_preparation PRIVATE testlib::app testlib::ui_app Qt6::Test)
target_compile_features(test_radio_start_preparation PRIVATE cxx_std_26)
add_dependencies(test_radio_start_preparation muzaiten)
add_test(NAME test_radio_start_preparation COMMAND test_radio_start_preparation)
set_tests_properties(test_radio_start_preparation PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)

add_executable(test_lastfm_build_credentials test_lastfm_build_credentials.cpp)
set_target_properties(test_lastfm_build_credentials PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_lastfm_build_credentials PRIVATE testlib::lastfm_credentials)
target_compile_features(test_lastfm_build_credentials PRIVATE cxx_std_26)
target_compile_options(test_lastfm_build_credentials PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
add_test(NAME test_lastfm_build_credentials COMMAND test_lastfm_build_credentials)

add_test(NAME test_lastfm_build_inputs
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_lastfm_build_inputs.py)
set_tests_properties(test_lastfm_build_inputs PROPERTIES TIMEOUT 120)

add_test(NAME test_fold_han_notice
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_fold_han_notice.py)

add_executable(test_catalogue_projection test_catalogue_projection.cpp)
target_include_directories(test_catalogue_projection PRIVATE ../src)
target_link_libraries(test_catalogue_projection PRIVATE testlib::catalogue_search Qt6::Core Qt6::Test)
target_compile_features(test_catalogue_projection PRIVATE cxx_std_26)
add_test(NAME test_catalogue_projection COMMAND test_catalogue_projection)

add_executable(test_history_affinity_projection test_history_affinity_projection.cpp)
target_include_directories(test_history_affinity_projection PRIVATE ../src)
target_link_libraries(test_history_affinity_projection PRIVATE testlib::reco testlib::search testlib::domain testlib::musicdata Qt6::Core Qt6::Test)
target_compile_features(test_history_affinity_projection PRIVATE cxx_std_26)
add_test(NAME test_history_affinity_projection COMMAND test_history_affinity_projection)

add_executable(test_local_catalogue_browse_scale test_local_catalogue_browse_scale.cpp)
target_include_directories(test_local_catalogue_browse_scale PRIVATE ../src)
target_link_libraries(test_local_catalogue_browse_scale PRIVATE testlib::runtime testlib::domain testlib::musicdata testlib::core Qt6::Core Qt6::Test ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_local_catalogue_browse_scale PRIVATE cxx_std_26)
add_test(NAME test_local_catalogue_browse_scale COMMAND test_local_catalogue_browse_scale
    highMetadataBrowseInvariants rejectTrailingEvidence)

add_executable(test_artwork_signatures
    test_artwork_signatures.cpp
    ../src/features/ArtworkPdq.cpp
    ../src/features/ArtworkSignatures.cpp
)
set_target_properties(test_artwork_signatures PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_artwork_signatures PRIVATE ../src)
if(PNG_FOUND)
    target_link_libraries(test_artwork_signatures PRIVATE PNG::PNG)
    target_compile_definitions(test_artwork_signatures PRIVATE MUZAITEN_HAS_LIBPNG=1)
endif()
target_compile_features(test_artwork_signatures PRIVATE cxx_std_26)
target_compile_options(test_artwork_signatures PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
add_test(NAME test_artwork_signatures COMMAND test_artwork_signatures)

add_executable(test_artwork_signer
    test_artwork_signer.cpp
    ../src/features/ArtworkPdq.cpp
    ../src/features/ArtworkSignatures.cpp
)
add_dependencies(test_artwork_signer muzaiten-artwork-signer)
set_target_properties(test_artwork_signer PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_artwork_signer PRIVATE ../src)
target_link_libraries(test_artwork_signer PRIVATE muzaiten_artwork_engine PkgConfig::SODIUM pthread)
target_compile_features(test_artwork_signer PRIVATE cxx_std_26)
target_compile_options(test_artwork_signer PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_require_qt_free(test_artwork_signer "")
add_test(NAME test_artwork_signer COMMAND test_artwork_signer)
set_tests_properties(test_artwork_signer PROPERTIES
    TIMEOUT 30
    ENVIRONMENT "MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>"
)

add_executable(test_helper_paths test_helper_paths.cpp)
set_target_properties(test_helper_paths PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(test_helper_paths PRIVATE ../src)
target_link_libraries(test_helper_paths PRIVATE muzaiten_helper_paths muzaiten_artwork_engine pthread)
target_compile_features(test_helper_paths PRIVATE cxx_std_26)
target_compile_options(test_helper_paths PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_require_qt_free(test_helper_paths "")
add_test(NAME test_helper_paths COMMAND test_helper_paths)
set_tests_properties(test_helper_paths PROPERTIES TIMEOUT 30)

add_executable(test_native_foundation test_native_foundation.cpp)
set_target_properties(test_native_foundation PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
target_include_directories(test_native_foundation PRIVATE ../src)
target_link_libraries(test_native_foundation PRIVATE muzaiten_native pthread)
target_compile_features(test_native_foundation PRIVATE cxx_std_26)
target_compile_options(test_native_foundation PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_require_qt_free(test_native_foundation "")
add_test(NAME test_native_foundation COMMAND test_native_foundation)
set_tests_properties(test_native_foundation PROPERTIES TIMEOUT 60)

add_subdirectory(p4)

set_tests_properties(test_version test_cli_version test_fold_han_notice test_arch_provider_gate
    test_gui_launcher test_storage_cli test_runtime_timing test_umber_boot test_umber_control test_front_command
    test_lastfm_build_credentials test_lastfm_build_inputs
    PROPERTIES LABELS publication)
