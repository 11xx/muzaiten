add_executable(test_legacy_bridge_caller ../../src/bridge/native.cpp preview_caller.cpp)
set_target_properties(test_legacy_bridge_caller PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
muzaiten_configure_executable(test_legacy_bridge_caller)
target_include_directories(test_legacy_bridge_caller PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../domain" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_legacy_bridge_caller PRIVATE testlib::domain testlib::runtime ${MUZAITEN_SQLITE_TARGET})
muzaiten_require_qt_free(test_legacy_bridge_caller "")

add_test(NAME test_legacy_bridge
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_bridge.py"
        "$<TARGET_FILE:test_legacy_bridge_caller>" "$<TARGET_FILE:mdm-conform>"
        "${MUZAITEN_MUSICDATA_CONTRACT}" "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:test_domain_file_placement_caller>")
set_tests_properties(test_legacy_bridge PROPERTIES TIMEOUT 90)

set_tests_properties(test_legacy_bridge PROPERTIES LABELS publication)

add_test(NAME test_legacy_source
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_source.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_source PROPERTIES TIMEOUT 60 LABELS publication)

add_test(NAME test_legacy_preparation
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_prepare.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_preparation PROPERTIES TIMEOUT 240 LABELS publication)

muzaiten_add_native_helper(
    TARGET test_legacy_delivery_authority
    LINK_TEST_RUNNER
    SOURCES delivery_authority.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::runtime testlib::domain
)

add_test(NAME test_legacy_delivery
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_delivery.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_legacy_delivery_authority>")
set_tests_properties(test_legacy_delivery PROPERTIES TIMEOUT 150 LABELS publication
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QPA_PLATFORMTHEME=")

muzaiten_add_native_helper(
    TARGET test_migrated_playback_caller
    LINK_TEST_RUNNER
    SOURCES migrated_playback.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::runtime testlib::domain testlib::search testlib::reco
)

add_test(NAME test_migrated_playback
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_migrated_playback.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_migrated_playback_caller>")
set_tests_properties(test_migrated_playback PROPERTIES TIMEOUT 90 LABELS publication)

add_test(NAME test_history_wal_startup
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_history_startup.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_history_wal_startup PROPERTIES TIMEOUT 120)
