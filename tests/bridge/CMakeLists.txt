add_executable(test_legacy_bridge_caller ../../src/bridge/native.cpp preview_caller.cpp)
set_target_properties(test_legacy_bridge_caller PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
muzaiten_configure_executable(test_legacy_bridge_caller)
target_compile_options(test_legacy_bridge_caller PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
target_include_directories(test_legacy_bridge_caller PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../domain" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_legacy_bridge_caller PRIVATE testlib::domain testlib::runtime ${MUZAITEN_SQLITE_TARGET})
muzaiten_require_qt_free(test_legacy_bridge_caller "")

add_test(NAME test_legacy_source
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_source.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_source PROPERTIES TIMEOUT 60 LABELS publication)

add_test(NAME test_legacy_settled
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_settled.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_settled PROPERTIES TIMEOUT 300 LABELS publication)

add_test(NAME test_legacy_playable_at_once
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_playable_at_once.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}")
set_tests_properties(test_legacy_playable_at_once PROPERTIES TIMEOUT 180 LABELS publication
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")

add_test(NAME test_legacy_album_ratings
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_album_ratings.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_legacy_album_ratings PROPERTIES TIMEOUT 90)

muzaiten_add_native_helper(
    TARGET test_legacy_delivery_authority
    LINK_TEST_RUNNER
    SOURCES delivery_authority.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::runtime testlib::domain
)

muzaiten_add_native_helper(
    TARGET test_migrated_playback_caller
    LINK_TEST_RUNNER
    SOURCES migrated_playback.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::runtime testlib::domain testlib::search testlib::reco
)

muzaiten_add_native_helper(
    TARGET test_legacy_return_caller
    LINK_TEST_RUNNER
    SOURCES legacy_return.cpp
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/.."
    LIBS testlib::runtime testlib::domain
)

# Each part is a class of its own, so they run beside each other.
foreach(part Edits Exchange Delivery RoundTrip)
    add_test(NAME test_legacy_return_${part}
        COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_return.py"
            "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
            "$<TARGET_FILE:test_legacy_delivery_authority>" "$<TARGET_FILE:test_legacy_return_caller>" LegacyReturn${part})
    set_tests_properties(test_legacy_return_${part} PROPERTIES TIMEOUT 240 LABELS publication)
    if(MUZAITEN_SANITIZERS)
        set_tests_properties(test_legacy_return_${part} PROPERTIES
            ENVIRONMENT "MUZAITEN_TEST_TIMEOUT_SCALE=${MUZAITEN_SANITIZER_TIMEOUT_SCALE}")
    endif()
endforeach()

add_test(NAME test_legacy_migration_e2e
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_migration_e2e.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_legacy_delivery_authority>"
        "$<TARGET_FILE:test_migrated_playback_caller>")
set_tests_properties(test_legacy_migration_e2e PROPERTIES TIMEOUT 240 LABELS publication)
if(MUZAITEN_SANITIZERS)
    set_tests_properties(test_legacy_migration_e2e PROPERTIES
        ENVIRONMENT "MUZAITEN_TEST_TIMEOUT_SCALE=${MUZAITEN_SANITIZER_TIMEOUT_SCALE}")
endif()

muzaiten_add_native_helper(
    TARGET test_legacy_upgrade_library
    SOURCES upgrade_library.cpp
    LIBS testlib::runtime testlib::domain testlib::db
)

muzaiten_add_native_helper(
    TARGET test_legacy_upgrade_caller
    SOURCES upgrade_caller.cpp
    LIBS testlib::runtime testlib::domain testlib::db
)

add_library(test_legacy_upgrade_faults MODULE upgrade_faults.c)
target_link_libraries(test_legacy_upgrade_faults PRIVATE ${CMAKE_DL_LIBS})

add_test(NAME test_legacy_upgrade
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_upgrade.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_legacy_upgrade_caller>"
        "$<TARGET_FILE:test_legacy_upgrade_faults>" "$<TARGET_FILE:test_legacy_return_caller>")
# The fault library must be preloaded, which a sanitizer runtime refuses.
set_tests_properties(test_legacy_upgrade PROPERTIES TIMEOUT 240 LABELS "publication;no-sanitizer")

# Each part is a class of its own, so they run beside each other.
foreach(part Listening Outcomes Interrupted Window)
    set(display)
    if(part STREQUAL Window)
        set(display xvfb-run -a -s "-screen 0 1440x900x24 -nolisten tcp -extension GLX -noreset")
    endif()
    add_test(NAME test_legacy_upgrade_at_start_${part}
        COMMAND ${display} "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_upgrade_at_start.py"
            "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "$<TARGET_FILE:test_legacy_upgrade_caller>"
            "$<TARGET_FILE:test_legacy_upgrade_faults>" "$<TARGET_FILE:test_legacy_return_caller>" ${part})
    set_tests_properties(test_legacy_upgrade_at_start_${part} PROPERTIES TIMEOUT 240 LABELS "publication;no-sanitizer"
        ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")
endforeach()
# Displays that start at the same moment can take the same number.
set_tests_properties(test_legacy_upgrade_at_start_Window PROPERTIES RUN_SERIAL TRUE)

foreach(part Removal Refusals Settings)
    set(display)
    if(part STREQUAL Settings)
        set(display xvfb-run -a -s "-screen 0 1440x900x24 -nolisten tcp -extension GLX -noreset")
    endif()
    add_test(NAME test_older_databases_${part}
        COMMAND ${display} "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_older_databases.py"
            "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "$<TARGET_FILE:test_legacy_upgrade_caller>"
            "$<TARGET_FILE:test_legacy_upgrade_faults>" "$<TARGET_FILE:test_legacy_return_caller>" ${part})
    set_tests_properties(test_older_databases_${part} PROPERTIES TIMEOUT 240 LABELS "publication;no-sanitizer"
        ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")
endforeach()
set_tests_properties(test_older_databases_Settings PROPERTIES RUN_SERIAL TRUE)

# Each part spoils a third of the disk operations, about a minute of work.
foreach(kind IN ITEMS kill error)
    foreach(part RANGE 1 3)
        add_test(NAME test_legacy_upgrade_${kind}_${part}
            COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_upgrade_faults.py"
                "$<TARGET_FILE:test_legacy_upgrade_caller>" "$<TARGET_FILE:test_legacy_upgrade_faults>"
                ${kind} ${part}/3)
        list(APPEND upgrade_fault_tests test_legacy_upgrade_${kind}_${part})
    endforeach()
endforeach()
foreach(kind IN ITEMS full freed)
    add_test(NAME test_legacy_upgrade_${kind}_disk
        COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/check_upgrade_faults.py"
            "$<TARGET_FILE:test_legacy_upgrade_caller>" "$<TARGET_FILE:test_legacy_upgrade_faults>" ${kind})
    list(APPEND upgrade_fault_tests test_legacy_upgrade_${kind}_disk)
endforeach()
set_tests_properties(${upgrade_fault_tests} PROPERTIES
    TIMEOUT 300 PROCESSORS 4 LABELS "publication;no-sanitizer")
