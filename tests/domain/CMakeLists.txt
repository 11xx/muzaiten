muzaiten_add_native_helper(
    TARGET test_domain_core_caller
    SOURCES core_caller.cpp view_caller.cpp history_caller.cpp
    LIBS testlib::domain PkgConfig::GLIB
)
add_test(NAME test_domain_core
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_core.py"
            "$<TARGET_FILE:test_domain_core_caller>")
add_test(NAME test_domain_core_parity
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/compare_core.py"
            "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:test_musicdata_codec>" "$<TARGET_FILE:mdm-conform>")
add_test(NAME test_domain_core_assertions
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_assertions.py"
            "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:mdm-conform>"
            "${CMAKE_CURRENT_SOURCE_DIR}/../musicdata/contract.tar.gz")
add_test(NAME test_domain_core_views
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_views.py"
            "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:test_musicdata_codec>" "$<TARGET_FILE:mdm-conform>"
            "${CMAKE_CURRENT_SOURCE_DIR}/../musicdata/contract.tar.gz")
add_test(NAME test_domain_history
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_history.py"
            "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:test_musicdata_codec>" "$<TARGET_FILE:mdm-conform>"
            "${CMAKE_CURRENT_SOURCE_DIR}/../musicdata/contract.tar.gz")

muzaiten_add_native_helper(
    TARGET test_domain_coordinator_caller
    SOURCES coordinator_caller.cpp
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_coordinator
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_coordinator.py"
        "$<TARGET_FILE:test_domain_coordinator_caller>" "$<TARGET_FILE:test_domain_core_caller>"
        "$<TARGET_FILE:test_musicdata_codec>" "$<TARGET_FILE:mdm-conform>")

muzaiten_add_native_helper(
    TARGET test_domain_paired_caller
    SOURCES paired_caller.cpp count_caller.cpp
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_paired
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_paired.py"
        "$<TARGET_FILE:test_domain_paired_caller>" "$<TARGET_FILE:test_domain_coordinator_caller>"
        "$<TARGET_FILE:test_domain_core_caller>")
add_test(NAME test_domain_counts
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_counts.py"
        "$<TARGET_FILE:test_domain_paired_caller>" "$<TARGET_FILE:test_domain_coordinator_caller>"
        "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:mdm-conform>"
        "${CMAKE_CURRENT_SOURCE_DIR}/../musicdata/contract.tar.gz")

muzaiten_add_native_helper(
    TARGET test_domain_source_index
    LINK_TEST_RUNNER
    SOURCES source_index_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::runtime testlib::domain PNG::PNG ${MUZAITEN_SQLITE_TARGET} PkgConfig::TAGLIB
)
add_test(NAME test_domain_source_index COMMAND test_domain_source_index)
add_test(NAME test_domain_core_scanner COMMAND test_domain_source_index --core-scan)
add_test(NAME test_domain_restored_library COMMAND test_domain_source_index --restored-library)
add_test(NAME test_domain_rating_intents COMMAND test_domain_source_index --rating-intents)
add_test(NAME test_domain_rating_publication
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/../scanner/check_rating_publication.py"
        "$<TARGET_FILE:test_domain_source_index>")
set_tests_properties(test_domain_rating_publication PROPERTIES TIMEOUT 120)
add_test(NAME test_domain_catalogue_migration
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_catalogue_migration.py"
        "$<TARGET_FILE:test_domain_source_index>" "$<TARGET_FILE:test_domain_playlists>" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_domain_scanner_migration
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_scanner_migration.py"
        "$<TARGET_FILE:test_domain_source_index>")
add_test(NAME test_domain_core_bindings COMMAND test_domain_source_index --core-bindings
    "$<TARGET_FILE:test_legacy_bridge_caller>")
add_test(NAME test_domain_binding_backlog COMMAND test_domain_source_index --binding-backlog)
add_test(NAME test_domain_large_file_moves COMMAND test_domain_source_index --large-file-moves)
add_test(NAME test_domain_binding_root_coverage COMMAND test_domain_source_index --binding-root-coverage)
add_test(NAME test_domain_source_migration
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_source_migration.py"
        "$<TARGET_FILE:test_domain_source_index>" "$<TARGET_FILE:test_domain_paired_caller>")

muzaiten_add_native_helper(
    TARGET test_domain_file_placement_caller
    SOURCES file_placement_caller.cpp
    LIBS testlib::domain testlib::scanner ${MUZAITEN_SQLITE_TARGET}
)
add_test(NAME test_domain_file_placement
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_file_placement.py"
        "$<TARGET_FILE:test_domain_file_placement_caller>")
add_test(NAME test_domain_local_binding
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_local_binding.py"
        "$<TARGET_FILE:test_domain_file_placement_caller>")
set_tests_properties(test_domain_local_binding PROPERTIES TIMEOUT 90)
add_test(NAME test_domain_local_binding_budget
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_local_binding_budget.py"
        "$<TARGET_FILE:test_domain_file_placement_caller>")
set_tests_properties(test_domain_local_binding_budget PROPERTIES TIMEOUT 30)
add_test(NAME test_domain_file_placement_migration
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_file_placement_migration.py"
        "$<TARGET_FILE:test_domain_file_placement_caller>" "$<TARGET_FILE:test_domain_source_index>"
        "$<TARGET_FILE:test_domain_paired_caller>")

set_tests_properties(test_domain_rating_publication PROPERTIES LABELS publication)

muzaiten_add_native_helper(
    TARGET test_domain_playlists
    LINK_TEST_RUNNER
    SOURCES playlist_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_playlists COMMAND test_domain_playlists)
add_test(NAME test_domain_queues COMMAND test_domain_playlists --queues)

muzaiten_add_native_helper(
    TARGET test_domain_playlist_full_history
    LINK_TEST_RUNNER
    SOURCES playlist_full_history_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_playlist_full_history COMMAND test_domain_playlist_full_history)

muzaiten_add_native_helper(
    TARGET test_domain_playlist_history_places
    LINK_TEST_RUNNER
    SOURCES playlist_history_places_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_playlist_history_places COMMAND test_domain_playlist_history_places)

muzaiten_add_native_helper(
    TARGET test_domain_queue_replacement
    LINK_TEST_RUNNER
    SOURCES queue_replacement_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_queue_replacement COMMAND test_domain_queue_replacement)

muzaiten_add_native_helper(
    TARGET test_domain_playlist_undo_import
    LINK_TEST_RUNNER
    SOURCES playlist_undo_import_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_playlist_undo_import COMMAND test_domain_playlist_undo_import)

muzaiten_add_native_helper(
    TARGET test_domain_playlist_full_songs
    LINK_TEST_RUNNER
    SOURCES playlist_full_songs_caller.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_playlist_full_songs COMMAND test_domain_playlist_full_songs)

muzaiten_add_native_helper(
    TARGET test_domain_checkpoint_caller
    SOURCES checkpoint_caller.cpp
    LIBS testlib::domain PkgConfig::GLIB
)
add_test(NAME test_domain_checkpoint
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_checkpoint.py"
        "$<TARGET_FILE:test_domain_checkpoint_caller>" "$<TARGET_FILE:test_domain_core_caller>"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:mdm-conform>" "${MUZAITEN_RUNTIME_SYMLINK}")
set_tests_properties(test_domain_checkpoint PROPERTIES TIMEOUT 600)
# Baseline preview RSS check (<128 MiB) cannot hold under ASan's ~1 GiB shadow
# and quarantine footprint.
set_property(TEST test_domain_checkpoint APPEND PROPERTY LABELS no-sanitizer)

muzaiten_add_native_helper(
    TARGET test_domain_survivor_caller
    SOURCES survivor_caller.cpp
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)
add_test(NAME test_domain_survivor
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_survivor.py"
        "$<TARGET_FILE:test_domain_survivor_caller>" "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:mdm-conform>")

add_test(NAME test_domain_portable
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_portable.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}"
        "$<TARGET_FILE:test_domain_paired_caller>" "$<TARGET_FILE:test_domain_core_caller>"
        "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>"
        "${CMAKE_CURRENT_SOURCE_DIR}/../musicdata/contract.tar.gz")
set_tests_properties(test_domain_portable PROPERTIES TIMEOUT 120)

add_test(NAME test_domain_portable_scopes
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_portable_scopes.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:test_domain_paired_caller>"
        "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>")
set_tests_properties(test_domain_portable_scopes PROPERTIES TIMEOUT 120)

add_test(NAME test_domain_checkpoint_genre_settings
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_genre_settings.py"
        "$<TARGET_FILE:test_domain_checkpoint_caller>" "$<TARGET_FILE:test_domain_core_caller>"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:mdm-conform>" "${MUZAITEN_RUNTIME_SYMLINK}")
set_tests_properties(test_domain_checkpoint_genre_settings PROPERTIES TIMEOUT 40)

add_test(NAME test_selected_analysis_retention
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_analysis_retention.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten>"
        "$<TARGET_FILE:test_domain_source_index>" "$<TARGET_FILE:test_domain_file_placement_caller>")
set_tests_properties(test_selected_analysis_retention PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
