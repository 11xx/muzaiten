add_executable(test_legacy_bridge_caller ../../src/bridge/native.cpp preview_caller.cpp)
set_target_properties(test_legacy_bridge_caller PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
muzaiten_configure_executable(test_legacy_bridge_caller)
target_include_directories(test_legacy_bridge_caller PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../domain" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_legacy_bridge_caller PRIVATE testlib::domain testlib::runtime ${MUZAITEN_SQLITE_TARGET})

add_test(NAME test_legacy_bridge
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_bridge.py"
        "$<TARGET_FILE:test_legacy_bridge_caller>" "$<TARGET_FILE:mdm-conform>"
        "${MUZAITEN_MUSICDATA_CONTRACT}" "$<TARGET_FILE:test_domain_core_caller>" "$<TARGET_FILE:test_domain_file_placement_caller>")
set_tests_properties(test_legacy_bridge PROPERTIES TIMEOUT 90)

set_tests_properties(test_legacy_bridge PROPERTIES LABELS publication)

add_test(NAME test_legacy_source
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_source.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten-qt-fixture>" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_source PROPERTIES TIMEOUT 60 LABELS publication)

add_test(NAME test_legacy_preparation
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_prepare.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten-qt-fixture>" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_preparation PROPERTIES TIMEOUT 240 LABELS publication)

add_executable(test_legacy_delivery_authority delivery_authority.cpp)
set_target_properties(test_legacy_delivery_authority PROPERTIES AUTOMOC ON)
target_include_directories(test_legacy_delivery_authority PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(test_legacy_delivery_authority PRIVATE testlib::app testlib::ui_app testlib::domain Qt6::Test)
target_compile_features(test_legacy_delivery_authority PRIVATE cxx_std_26)

add_test(NAME test_legacy_delivery
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_delivery.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten-qt-fixture>" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_legacy_delivery_authority>")
set_tests_properties(test_legacy_delivery PROPERTIES TIMEOUT 150 LABELS publication
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QPA_PLATFORMTHEME=")

add_executable(test_migrated_playback_caller migrated_playback.cpp)
set_target_properties(test_migrated_playback_caller PROPERTIES AUTOMOC ON)
target_include_directories(test_migrated_playback_caller PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(test_migrated_playback_caller PRIVATE testlib::runtime testlib::domain testlib::search testlib::reco Qt6::Test)
target_compile_features(test_migrated_playback_caller PRIVATE cxx_std_26)

add_test(NAME test_migrated_playback
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_migrated_playback.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten-qt-fixture>" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_migrated_playback_caller>")
set_tests_properties(test_migrated_playback PROPERTIES TIMEOUT 90 LABELS publication)

add_test(NAME test_history_wal_startup
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_history_startup.py"
        "$<TARGET_FILE:muzaiten>" "$<TARGET_FILE:muzaiten-qt-fixture>" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_history_wal_startup PROPERTIES TIMEOUT 120)
