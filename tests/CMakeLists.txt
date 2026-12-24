# No test locates data through QFINDTESTDATA, so none needs Qt Test's absolute
# source and build directories compiled in. Without them a test object is the
# same in every checkout, and the compiler cache shares it.
set(QT_SKIP_DEFAULT_TESTCASE_DIRS TRUE)

add_library(startup_comparisons MODULE startup/OccurrenceComparisons.cpp)
target_link_libraries(startup_comparisons PRIVATE ${CMAKE_DL_LIBS} ${MUZAITEN_SQLITE_TARGET})
set(boot_check "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/startup/check.py"
    "${PROJECT_BINARY_DIR}" "$<TARGET_FILE:startup_comparisons>")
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

add_executable(test_runtime_values test_runtime_values.cpp)
set_target_properties(test_runtime_values PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_runtime_values PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_runtime_values PRIVATE muzaiten_native_test testlib::player testlib::playback)
target_compile_features(test_runtime_values PRIVATE cxx_std_26)
target_compile_options(test_runtime_values PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_runtime_values "")
add_test(NAME test_runtime_values COMMAND test_runtime_values)

add_executable(test_history_writer test_history_writer.cpp)
set_target_properties(test_history_writer PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_history_writer PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_history_writer PRIVATE muzaiten_native_test testlib::scrobble)
target_compile_features(test_history_writer PRIVATE cxx_std_26)
target_compile_options(test_history_writer PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_history_writer "")
add_test(NAME test_history_writer COMMAND test_history_writer)

add_subdirectory(legacy_parity)

foreach(extension_test protocol outbox host)
    set(extension_target "test_extension_${extension_test}")
    add_executable(${extension_target} "${extension_target}.cpp")
    set_target_properties(${extension_target} PROPERTIES
        AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
    target_include_directories(${extension_target} PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(${extension_target} PRIVATE muzaiten_native_test testlib::runtime)
    target_compile_features(${extension_target} PRIVATE cxx_std_26)
    target_compile_options(${extension_target} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
    muzaiten_require_qt_free(${extension_target} "")
    add_test(NAME ${extension_target} COMMAND ${extension_target})
    set_tests_properties(${extension_target} PROPERTIES
        ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py")
endforeach()
add_executable(test_extension_fault_modes test_extension_fault_modes.cpp)
set_target_properties(test_extension_fault_modes PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_fault_modes PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_fault_modes PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_fault_modes PRIVATE cxx_std_26)
target_compile_options(test_extension_fault_modes PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_extension_fault_modes "")
add_dependencies(test_extension_fault_modes muzaiten muzaiten-runtime)
add_test(NAME test_extension_fault_modes COMMAND test_extension_fault_modes)
set_tests_properties(test_extension_fault_modes PROPERTIES
    TIMEOUT 90
    ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MUZAITEN_RUNTIME_BINARY=${PROJECT_BINARY_DIR}/muzaiten-runtime")
add_executable(test_extension_activation_check test_extension_activation_check.cpp)
set_target_properties(test_extension_activation_check PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_activation_check PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_activation_check PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_activation_check PRIVATE cxx_std_26)
target_compile_options(test_extension_activation_check PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_extension_activation_check "")
add_test(NAME test_extension_activation_check COMMAND test_extension_activation_check)
set_tests_properties(test_extension_activation_check PROPERTIES TIMEOUT 30)

add_executable(test_playback_source_breaker test_playback_source_breaker.cpp)
set_target_properties(test_playback_source_breaker PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_playback_source_breaker PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_playback_source_breaker PRIVATE muzaiten_native_test testlib::runtime testlib::player testlib::playback)
target_compile_features(test_playback_source_breaker PRIVATE cxx_std_26)
target_compile_options(test_playback_source_breaker PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_playback_source_breaker "")
add_test(NAME test_playback_source_breaker COMMAND test_playback_source_breaker)
set_tests_properties(test_playback_source_breaker PROPERTIES TIMEOUT 60)
add_test(NAME test_s1_manifest_service_validation COMMAND test_extension_host manifestServicesAndServiceItemsValidation)
add_test(NAME test_extension_settings_host COMMAND test_extension_host manifestSettingsValidation extensionSettingsPersistenceUpgradeAndRestart)
add_test(NAME test_stream_gateway_fixture COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/extension_conformance/stream_gateway_cases.py")
add_test(NAME test_stream_host_conformance COMMAND test_extension_leases_reporting speculativeCapacityAndPushback)
set_tests_properties(test_stream_host_conformance PROPERTIES
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_stream_gateway_conformance COMMAND test_host_stream_fetcher
    rangedJoinAndValidatorMismatchRefused heldContinuationDetectedWhileBufferIsFull)
set_tests_properties(test_s1_manifest_service_validation PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py")
set_tests_properties(test_extension_settings_host PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py")

add_executable(test_s1_identity_conversion test_s1_identity_conversion.cpp)
set_target_properties(test_s1_identity_conversion PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_s1_identity_conversion PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_s1_identity_conversion PRIVATE muzaiten_native_test testlib::runtime testlib::domain testlib::db ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_s1_identity_conversion PRIVATE cxx_std_26)
target_compile_options(test_s1_identity_conversion PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_s1_identity_conversion "")
add_dependencies(test_s1_identity_conversion muzaiten)
add_test(NAME test_s1_identity_conversion COMMAND test_s1_identity_conversion)
set_tests_properties(test_s1_identity_conversion PROPERTIES
    TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>")

add_executable(test_extension_leases_reporting test_extension_leases_reporting.cpp)
set_target_properties(test_extension_leases_reporting PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_leases_reporting PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_leases_reporting PRIVATE muzaiten_native_test testlib::domain testlib::runtime ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_extension_leases_reporting PRIVATE cxx_std_26)
target_compile_options(test_extension_leases_reporting PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_extension_leases_reporting "")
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
    TIMEOUT 90 ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_s0_cold_start_secrets_flush COMMAND test_extension_leases_reporting coldStartScopedWaitsForSecrets)
set_tests_properties(test_s0_cold_start_secrets_flush PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_s0_queued_scoped_deadlines COMMAND test_extension_leases_reporting coldStartQueuedRequestsKeepDeadlines)
set_tests_properties(test_s0_queued_scoped_deadlines PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")
add_test(NAME test_s6_prospective_gapless_start COMMAND test_extension_leases_reporting prospectiveGaplessStartWireMarkerAndSettlement)
set_tests_properties(test_s6_prospective_gapless_start PROPERTIES
    TIMEOUT 30 ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_E1B_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_e1b_fixture.py;MUZAITEN_EXTENSION_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_fixture.py;MUZAITEN_SECRETS_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_secrets_fixture.py")

add_executable(test_extension_playlists_radio test_extension_playlists_radio.cpp)
set_target_properties(test_extension_playlists_radio PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_playlists_radio PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_playlists_radio PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_playlists_radio PRIVATE cxx_std_26)
target_compile_options(test_extension_playlists_radio PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_extension_playlists_radio "")
add_test(NAME test_extension_playlists_radio COMMAND test_extension_playlists_radio)
set_tests_properties(test_extension_playlists_radio PROPERTIES
    TIMEOUT 60 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_PLAYLISTS_RADIO_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_playlists_radio_fixture.py")

add_executable(test_extension_sign_in test_extension_sign_in.cpp)
set_target_properties(test_extension_sign_in PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_sign_in PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_sign_in PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_sign_in PRIVATE cxx_std_26)
target_compile_options(test_extension_sign_in PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>)
muzaiten_require_qt_free(test_extension_sign_in "")
add_test(NAME test_extension_sign_in COMMAND test_extension_sign_in)
set_tests_properties(test_extension_sign_in PROPERTIES
    ENVIRONMENT "MUZAITEN_AUTH_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_auth_fixture.py")

function(add_muzaiten_test name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE
        ../src
        ${CMAKE_CURRENT_BINARY_DIR}/../generated
    )
    target_link_libraries(${name} PRIVATE
        testlib::core
        Qt6::Core
        Qt6::Test
    )
    target_compile_features(${name} PRIVATE cxx_std_26)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# Qt-free native C++26 test runner library and target helper.
add_library(muzaiten_native_test STATIC
    native_test/NativeTestMain.cpp
    native_test/NativeTestSupport.cpp
)
set_target_properties(muzaiten_native_test PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
target_include_directories(muzaiten_native_test PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/native_test"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(muzaiten_native_test PUBLIC testlib::native)
target_compile_features(muzaiten_native_test PUBLIC cxx_std_26)
target_compile_options(muzaiten_native_test PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_require_qt_free(muzaiten_native_test "")

function(muzaiten_add_native_test)
    cmake_parse_arguments(NT "NO_CTEST" "TARGET;TIMEOUT"
        "SOURCES;LIBS;INCLUDES;COMPILE_DEFINITIONS;COMPILE_OPTIONS;DEPENDS;ENVIRONMENT;LABELS" ${ARGN})
    if(NOT NT_TARGET)
        message(FATAL_ERROR "muzaiten_add_native_test requires TARGET")
    endif()
    if(NOT NT_SOURCES)
        message(FATAL_ERROR "muzaiten_add_native_test(${NT_TARGET}) requires SOURCES")
    endif()

    add_executable(${NT_TARGET} ${NT_SOURCES})
    set_target_properties(${NT_TARGET} PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
        MUZAITEN_QT_FREE TRUE
    )
    target_include_directories(${NT_TARGET} PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        ${NT_INCLUDES}
    )
    target_link_libraries(${NT_TARGET} PRIVATE muzaiten_native_test ${NT_LIBS})
    target_compile_features(${NT_TARGET} PRIVATE cxx_std_26)
    target_compile_options(${NT_TARGET} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
        ${NT_COMPILE_OPTIONS}
    )
    if(NT_COMPILE_DEFINITIONS)
        target_compile_definitions(${NT_TARGET} PRIVATE ${NT_COMPILE_DEFINITIONS})
    endif()
    if(NT_DEPENDS)
        add_dependencies(${NT_TARGET} ${NT_DEPENDS})
    endif()
    muzaiten_require_qt_free(${NT_TARGET} "")
    if(NOT NT_NO_CTEST)
        add_test(NAME ${NT_TARGET} COMMAND ${NT_TARGET})
        if(NT_TIMEOUT)
            set_tests_properties(${NT_TARGET} PROPERTIES TIMEOUT ${NT_TIMEOUT})
        endif()
        if(NT_ENVIRONMENT)
            set_tests_properties(${NT_TARGET} PROPERTIES ENVIRONMENT "${NT_ENVIRONMENT}")
        endif()
        if(NT_LABELS)
            set_tests_properties(${NT_TARGET} PROPERTIES LABELS "${NT_LABELS}")
        endif()
    endif()
endfunction()

# Non-CTest Qt-free helper, caller, fixture, and benchmark executables.
function(muzaiten_add_native_helper)
    cmake_parse_arguments(NH "LINK_TEST_RUNNER" "TARGET"
        "SOURCES;LIBS;INCLUDES;COMPILE_DEFINITIONS;COMPILE_OPTIONS;DEPENDS" ${ARGN})
    if(NOT NH_TARGET)
        message(FATAL_ERROR "muzaiten_add_native_helper requires TARGET")
    endif()
    if(NOT NH_SOURCES)
        message(FATAL_ERROR "muzaiten_add_native_helper(${NH_TARGET}) requires SOURCES")
    endif()

    add_executable(${NH_TARGET} ${NH_SOURCES})
    set_target_properties(${NH_TARGET} PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
        MUZAITEN_QT_FREE TRUE
    )
    target_include_directories(${NH_TARGET} PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        ${NH_INCLUDES}
    )
    if(NH_LINK_TEST_RUNNER)
        target_link_libraries(${NH_TARGET} PRIVATE muzaiten_native_test ${NH_LIBS})
    elseif(NH_LIBS)
        target_link_libraries(${NH_TARGET} PRIVATE ${NH_LIBS})
    endif()
    target_compile_features(${NH_TARGET} PRIVATE cxx_std_26)
    target_compile_options(${NH_TARGET} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
        ${NH_COMPILE_OPTIONS}
    )
    if(NH_COMPILE_DEFINITIONS)
        target_compile_definitions(${NH_TARGET} PRIVATE ${NH_COMPILE_DEFINITIONS})
    endif()
    if(NH_DEPENDS)
        add_dependencies(${NH_TARGET} ${NH_DEPENDS})
    endif()
    muzaiten_require_qt_free(${NH_TARGET} "")
endfunction()

muzaiten_add_native_test(
    TARGET test_native_test_runner
    SOURCES test_native_test_runner.cpp
    LIBS testlib::fs testlib::playback testlib::runtime
    TIMEOUT 30
)

# Legacy Qt test executables in this directory draw offscreen and opt into
# AUTOMOC when linking Qt6::Test. Qt-free native tests (MUZAITEN_QT_FREE TRUE)
# and pure-C/Qt-free helpers are untouched.
function(configure_muzaiten_test_targets)
    get_property(test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(test_target IN LISTS test_targets)
        get_target_property(test_target_type ${test_target} TYPE)
        get_target_property(test_qt_free ${test_target} MUZAITEN_QT_FREE)
        if(test_target_type STREQUAL "EXECUTABLE" AND NOT test_qt_free)
            get_target_property(test_links ${test_target} LINK_LIBRARIES)
            set(test_uses_qt FALSE)
            if(test_links)
                foreach(dep IN LISTS test_links)
                    if(dep MATCHES "^Qt6::" OR dep STREQUAL "muzaiten_test_qt_support")
                        set(test_uses_qt TRUE)
                        break()
                    endif()
                endforeach()
            endif()
            if(test_uses_qt)
                target_link_libraries(${test_target} PRIVATE muzaiten_test_offscreen)
                if(test_target MATCHES "^test_" AND "Qt6::Test" IN_LIST test_links)
                    set_target_properties(${test_target} PROPERTIES AUTOMOC ON)
                endif()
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

muzaiten_add_native_test(
    TARGET test_rating
    SOURCES test_rating.cpp
    LIBS testlib::core
    INCLUDES ${CMAKE_CURRENT_BINARY_DIR}/../generated
)
foreach(collection_test observed_playlists observed_draft observed_playback remote_playlist)
    set(collection_target "test_${collection_test}")
    muzaiten_add_native_helper(
        TARGET ${collection_target}
        LINK_TEST_RUNNER
        SOURCES "${collection_target}.cpp"
        LIBS testlib::runtime testlib::domain
    )
    add_test(NAME ${collection_target} COMMAND ${collection_target})
endforeach()
foreach(playback_test test_observed_draft test_observed_playback)
    target_link_libraries(${playback_test} PRIVATE testlib::player testlib::db testlib::playback)
endforeach()

muzaiten_add_native_test(
    TARGET test_queue_playlist_diff
    SOURCES test_queue_playlist_diff.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_index_cache
    SOURCES test_index_cache.cpp
    LIBS testlib::search testlib::db
)

set(_artwork_cache_libs "$<LINK_ONLY:testlib::artwork>" testlib::sql PkgConfig::TAGLIB PNG::PNG JPEG::JPEG)
set(_artwork_cache_defs)
if(WEBP_FOUND)
    list(APPEND _artwork_cache_libs PkgConfig::WEBP)
    list(APPEND _artwork_cache_defs MUZAITEN_HAVE_WEBP=1)
endif()
if(JXL_FOUND)
    list(APPEND _artwork_cache_libs PkgConfig::JXL)
    list(APPEND _artwork_cache_defs MUZAITEN_HAVE_JXL=1)
endif()
if(TIFF_FOUND)
    list(APPEND _artwork_cache_libs PkgConfig::TIFF)
    list(APPEND _artwork_cache_defs MUZAITEN_HAVE_TIFF=1)
endif()
if(GIF_FOUND)
    list(APPEND _artwork_cache_libs GIF::GIF)
    list(APPEND _artwork_cache_defs MUZAITEN_HAVE_GIF=1)
endif()
muzaiten_add_native_test(
    TARGET test_artwork_cache
    SOURCES test_artwork_cache.cpp
    LIBS ${_artwork_cache_libs}
    COMPILE_DEFINITIONS ${_artwork_cache_defs}
)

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

muzaiten_add_native_test(
    TARGET test_artwork_sizing
    SOURCES test_artwork_sizing.cpp
)

muzaiten_add_native_test(
    TARGET test_search_worker
    SOURCES test_search_worker.cpp
    LIBS testlib::catalogue_search
)

muzaiten_add_native_test(
    TARGET test_metadata_blob
    SOURCES test_metadata_blob.cpp
    LIBS testlib::core
)

muzaiten_add_native_test(
    TARGET test_sql_util
    SOURCES test_sql_util.cpp
    LIBS testlib::db
)

muzaiten_add_native_test(
    TARGET test_schema
    SOURCES test_schema.cpp
    LIBS testlib::db
)

# Standalone CLI search path (build/load/refresh the cache, query the engine).
muzaiten_add_native_test(
    TARGET test_search_cli
    SOURCES test_search_cli.cpp
    LIBS testlib::cli testlib::reco testlib::scrobble
    DEPENDS muzaiten
)

muzaiten_add_native_test(
    TARGET test_playlist_database
    SOURCES test_playlist_database.cpp
    LIBS testlib::db
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_listen_history
    SOURCES test_listen_history.cpp
    LIBS testlib::scrobble
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_listen_tracker
    SOURCES test_listen_tracker.cpp
    LIBS testlib::scrobble
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_wal_checkpointer
    SOURCES test_wal_checkpointer.cpp
    LIBS testlib::db testlib::scrobble
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_library_wal
    SOURCES test_library_wal.cpp
    LIBS testlib::runtime
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_decode_gate
    SOURCES test_decode_gate.cpp
    LIBS testlib::core
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_staging_buffer
    SOURCES test_staging_buffer.cpp
    LIBS muzaiten_native
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_query_vector_cache
    SOURCES test_query_vector_cache.cpp
    LIBS testlib::features
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_feature_store
    SOURCES test_feature_store.cpp
    LIBS testlib::features testlib::sql
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_reboot_fs_identity
    SOURCES test_reboot_fs_identity.cpp
    LIBS testlib::runtime testlib::domain testlib::features ${MUZAITEN_SQLITE_TARGET}
    DEPENDS muzaiten-umber
    TIMEOUT 60
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_UMBER_BINARY=$<TARGET_FILE:muzaiten-umber>"
)

muzaiten_add_native_test(
    TARGET test_mapped_projection
    SOURCES test_mapped_projection.cpp
    LIBS testlib::core testlib::native
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_features_projection
    SOURCES test_features_projection.cpp
    LIBS testlib::features testlib::sql
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_feature_store_lock
    SOURCES test_feature_store_lock.cpp
    LIBS testlib::features
)

muzaiten_add_native_test(
    TARGET test_curation_dialog_data
    SOURCES test_curation_dialog_data.cpp
    LIBS testlib::reco testlib::sql
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
)

muzaiten_add_native_test(
    TARGET test_song_identity
    SOURCES test_song_identity.cpp
    LIBS testlib::features
)

# The DSP oracle instruments generate fixture audio in float expressions
# (e.g. makeMix's multiply-add chains), so they need the same FMA-contraction
# pin as muzaiten_dsp itself: without it, an ambient -march=native build
# contracts the GENERATOR and shifts the fixture audio by ULPs, which reads
# as (bounded, gate-passing) golden drift that the analyzer never caused.
set(MUZAITEN_DSP_ORACLE_FLAGS
    $<$<CXX_COMPILER_ID:GNU,Clang>:-ffp-contract=off>)

muzaiten_add_native_test(
    TARGET test_dsp
    SOURCES test_dsp.cpp
    LIBS testlib::dsp
    COMPILE_OPTIONS ${MUZAITEN_DSP_ORACLE_FLAGS}
)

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

# Search latency benchmark. Built by default but not registered with CTest:
# timings need an explicit library copy and an otherwise idle machine.
muzaiten_add_native_helper(
    TARGET bench_search
    LINK_TEST_RUNNER
    SOURCES bench_search.cpp
    LIBS testlib::catalogue_search
)

# Queue-state save benchmark. Built by default but not registered with CTest:
# it times persisted-document writes, a product-decision artifact, not a gate.
muzaiten_add_native_helper(
    TARGET bench_queue_state
    LINK_TEST_RUNNER
    SOURCES bench_queue_state.cpp
    LIBS testlib::runtime
)

muzaiten_add_native_helper(
    TARGET features_cancel_fixture
    SOURCES features_cancel_fixture.cpp ../src/indexer/FeaturesPack.cpp
    LIBS testlib::version testlib::core testlib::dsp testlib::features testlib::sql testlib::audio_fingerprint
)
muzaiten_add_native_test(
    TARGET test_features_refresh
    SOURCES test_features_refresh.cpp
    LIBS testlib::sql
    DEPENDS muzaiten features_cancel_fixture
)

muzaiten_add_native_test(
    TARGET test_quality_rank
    SOURCES test_quality_rank.cpp
    LIBS testlib::features
)

muzaiten_add_native_test(
    TARGET test_play_events
    SOURCES test_play_events.cpp
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_radio
    SOURCES test_radio.cpp
    LIBS testlib::db testlib::features testlib::reco testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_radio_profile
    SOURCES test_radio_profile.cpp
    LIBS testlib::reco
)

muzaiten_add_native_test(
    TARGET test_file_publish
    SOURCES test_file_publish.cpp
    LIBS testlib::core
)

muzaiten_add_native_test(
    TARGET test_features_pack_publish
    SOURCES test_features_pack_publish.cpp ../src/indexer/FeaturesPack.cpp
    LIBS testlib::core testlib::features testlib::sql
)

muzaiten_add_native_test(
    TARGET test_scrobble_backfill
    SOURCES test_scrobble_backfill.cpp
    LIBS testlib::runtime testlib::domain
    ENVIRONMENT "MUZAITEN_BACKFILL_CONTRACT=${CMAKE_CURRENT_SOURCE_DIR}/musicdata/contract.tar.gz"
)

muzaiten_add_native_test(
    TARGET test_path_guesser
    SOURCES test_path_guesser.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_scan_pipeline
    SOURCES test_scan_pipeline.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_helper(
    TARGET file_observation_caller
    SOURCES scanner/file_observation_caller.cpp
    INCLUDES .
    LIBS testlib::scanner testlib::domain PkgConfig::GLIB PkgConfig::TAGLIB
)
add_test(NAME test_file_observations
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scanner/check_file_observations.py"
        "$<TARGET_FILE:file_observation_caller>")
set_tests_properties(test_file_observations PROPERTIES TIMEOUT 90)

muzaiten_add_native_helper(
    TARGET file_rating_mirror_caller
    SOURCES scanner/file_rating_mirror_caller.cpp
    LIBS testlib::scanner
)
add_test(NAME test_file_rating_mirrors
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scanner/check_file_rating_mirrors.py"
        "$<TARGET_FILE:file_rating_mirror_caller>" "$<TARGET_FILE:test_domain_source_index>")
set_tests_properties(test_file_rating_mirrors PROPERTIES TIMEOUT 90)

muzaiten_add_native_test(
    TARGET test_scan_ingest_service
    SOURCES test_scan_ingest_service.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_scan_delivery
    SOURCES test_scan_delivery.cpp
    LIBS testlib::runtime
)

muzaiten_add_native_test(
    TARGET test_tag_rating
    SOURCES test_tag_rating.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_path_resolver
    SOURCES test_path_resolver.cpp
    LIBS testlib::core
)

muzaiten_add_native_test(
    TARGET test_media_probe
    SOURCES test_media_probe.cpp
    LIBS testlib::core
)

muzaiten_add_native_test(
    TARGET test_settings_mirror
    SOURCES test_settings_mirror.cpp
    LIBS testlib::db
)

muzaiten_add_native_test(
    TARGET test_domain_portable_read_barrier
    SOURCES test_domain_portable_read_barrier.cpp
    LIBS testlib::domain
)

muzaiten_add_native_test(
    TARGET test_mpd_config
    SOURCES test_mpd_config.cpp
    LIBS testlib::mpd
)

muzaiten_add_native_test(
    TARGET test_mpd_client
    SOURCES test_mpd_client.cpp
    LIBS testlib::mpd
)

muzaiten_add_native_test(
    TARGET test_mpd_import_worker
    SOURCES test_mpd_import_worker.cpp
    LIBS testlib::mpd testlib::db
)

muzaiten_add_native_test(
    TARGET test_listenbrainz_url
    SOURCES test_listenbrainz_url.cpp
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_listenbrainz_multi_destination
    SOURCES test_listenbrainz_multi_destination.cpp
    INCLUDES ${CMAKE_CURRENT_BINARY_DIR}/../generated
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_scrobble_destinations
    SOURCES test_scrobble_destinations.cpp
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_scrobble_sessions
    SOURCES test_scrobble_sessions.cpp
    LIBS testlib::runtime
)

muzaiten_add_native_test(
    TARGET test_lastfm_api
    SOURCES test_lastfm_api.cpp
    LIBS testlib::scrobble
)

# Search engine tests (Qt-free)
muzaiten_add_native_test(
    TARGET test_search_query
    SOURCES test_search_query.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_fuzzy_match
    SOURCES test_fuzzy_match.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_fold
    SOURCES test_fold.cpp
    LIBS testlib::search
    COMPILE_DEFINITIONS
        FOLD_CASES_PATH="${CMAKE_SOURCE_DIR}/src/search/fold/fold_cases.tsv"
        FOLD_HAN_DATA_PATH="${CMAKE_SOURCE_DIR}/src/search/fold"
)

muzaiten_add_native_test(
    TARGET test_search_matcher_bounds
    SOURCES test_search_matcher_bounds.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_search_index
    SOURCES test_search_index.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_narrowing_cache
    SOURCES test_narrowing_cache.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_search_matcher
    SOURCES test_search_matcher.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_rank_config
    SOURCES test_rank_config.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_exclusion
    SOURCES test_exclusion.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_result_ranker
    SOURCES test_result_ranker.cpp
    LIBS testlib::search
)

muzaiten_add_native_test(
    TARGET test_playlist_import
    SOURCES test_playlist_import.cpp
    LIBS testlib::playlist
)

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
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_startup_storage.py "${MUZAITEN_RUNTIME_SYMLINK}"
)
add_test(NAME test_store_generation
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_store_generation.py
            "${MUZAITEN_RUNTIME_SYMLINK}" $<TARGET_FILE:muzaiten> $<TARGET_FILE:muzaiten>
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

add_executable(test_allocator_and_lazy_history
    test_allocator_and_lazy_history.cpp
)
target_include_directories(test_allocator_and_lazy_history PRIVATE ../src)
target_link_libraries(test_allocator_and_lazy_history PRIVATE testlib::core testlib::domain testlib::scrobble Qt6::Core Qt6::Test)
target_compile_features(test_allocator_and_lazy_history PRIVATE cxx_std_26)
add_test(NAME test_allocator_and_lazy_history COMMAND test_allocator_and_lazy_history)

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
target_link_libraries(test_playback_analysis PRIVATE testlib::playback Qt6::Core Qt6::Test PkgConfig::GSTREAMER)
target_compile_features(test_playback_analysis PRIVATE cxx_std_26)
add_test(NAME test_playback_analysis COMMAND test_playback_analysis)
set_tests_properties(test_playback_analysis PROPERTIES ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")

add_executable(test_gstreamer_playback
    test_gstreamer_playback.cpp
)
target_include_directories(test_gstreamer_playback PRIVATE ../src)
target_link_libraries(test_gstreamer_playback PRIVATE testlib::player testlib::playback Qt6::Core Qt6::Test PkgConfig::GSTREAMER)
target_compile_features(test_gstreamer_playback PRIVATE cxx_std_26)
add_test(NAME test_gstreamer_playback COMMAND test_gstreamer_playback)
set_tests_properties(test_gstreamer_playback PROPERTIES TIMEOUT 300 ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")

add_executable(test_host_stream_fetcher
    test_host_stream_fetcher.cpp
)
target_include_directories(test_host_stream_fetcher PRIVATE ../src)
target_link_libraries(test_host_stream_fetcher PRIVATE testlib::player testlib::playback Qt6::Core Qt6::Test PkgConfig::GSTREAMER)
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

add_test(NAME test_ordinary_checkpoint_successor
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/test_ordinary_checkpoint_successor.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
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
target_link_libraries(test_ipc_server PRIVATE testlib::ipc Qt6::Core Qt6::Test)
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

add_executable(semantic_status_fixture
    semantic_status_fixture.cpp
    ../src/features/ProviderClient.cpp
)
target_include_directories(semantic_status_fixture PRIVATE ../src)
target_link_libraries(semantic_status_fixture PRIVATE muzaiten_native Qt6::Core)
target_compile_features(semantic_status_fixture PRIVATE cxx_std_26)
target_compile_options(semantic_status_fixture PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_add_native_test(
    TARGET test_semantic_status_process
    SOURCES test_semantic_status_process.cpp
    LIBS testlib::native
    DEPENDS semantic_status_fixture
    TIMEOUT 30
)

add_executable(test_recovery_directory test_recovery_directory.cpp)
target_link_libraries(test_recovery_directory PRIVATE testlib::runtime testlib::domain Qt6::Test)
target_compile_features(test_recovery_directory PRIVATE cxx_std_26)
add_test(NAME test_recovery_directory COMMAND test_recovery_directory)
set_tests_properties(test_recovery_directory PROPERTIES TIMEOUT 30)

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
target_link_libraries(playlist_match_bench PRIVATE testlib::playlist Qt6::Core)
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

add_executable(test_runtime_ipc_client test_runtime_ipc_client.cpp)
add_dependencies(test_runtime_ipc_client muzaiten-runtime)
target_include_directories(test_runtime_ipc_client PRIVATE ../src)
target_link_libraries(test_runtime_ipc_client PRIVATE testlib::ipc Qt6::Core Qt6::Test)
target_compile_features(test_runtime_ipc_client PRIVATE cxx_std_26)
add_test(NAME test_runtime_ipc_client COMMAND test_runtime_ipc_client)
set_tests_properties(test_runtime_ipc_client PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

add_executable(test_runtime_ipc_v2 test_runtime_ipc_v2.cpp)
add_dependencies(test_runtime_ipc_v2 muzaiten-runtime muzaiten-artwork-signer)
target_include_directories(test_runtime_ipc_v2 PRIVATE ../src)
target_link_libraries(test_runtime_ipc_v2 PRIVATE testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core Qt6::Core Qt6::Test PkgConfig::TAGLIB)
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
target_link_libraries(test_startup_stall_regression PRIVATE testlib::runtime testlib::ipc testlib::playback testlib::domain Qt6::Core Qt6::Test)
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
target_link_libraries(test_taste_profile PRIVATE testlib::db testlib::features testlib::reco Qt6::Core Qt6::Test)
target_compile_features(test_taste_profile PRIVATE cxx_std_26)
add_dependencies(test_taste_profile muzaiten)
add_test(NAME test_taste_profile COMMAND test_taste_profile)

add_executable(test_taste_radio_appcore test_taste_radio_appcore.cpp)
target_include_directories(test_taste_radio_appcore PRIVATE ../src)
target_link_libraries(test_taste_radio_appcore PRIVATE testlib::runtime Qt6::Test)
target_compile_features(test_taste_radio_appcore PRIVATE cxx_std_26)
add_test(NAME test_taste_radio_appcore COMMAND test_taste_radio_appcore)
set_tests_properties(test_taste_radio_appcore PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45)

add_executable(test_core_exact_content_identity test_core_exact_content_identity.cpp)
target_include_directories(test_core_exact_content_identity PRIVATE ../src)
target_link_libraries(test_core_exact_content_identity PRIVATE testlib::runtime testlib::domain Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_exact_content_identity PRIVATE cxx_std_26)
add_test(NAME test_core_exact_content_identity COMMAND test_core_exact_content_identity)
set_tests_properties(test_core_exact_content_identity PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 90)

add_executable(test_core_chromaprint_evidence test_core_chromaprint_evidence.cpp)
target_include_directories(test_core_chromaprint_evidence PRIVATE ../src)
target_link_libraries(test_core_chromaprint_evidence PRIVATE testlib::runtime testlib::domain testlib::audio_fingerprint Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_chromaprint_evidence PRIVATE cxx_std_26)
add_dependencies(test_core_chromaprint_evidence muzaiten mdm-conform)
add_test(NAME test_core_chromaprint_evidence COMMAND test_core_chromaprint_evidence)
set_tests_properties(test_core_chromaprint_evidence PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
    TIMEOUT 120)

add_executable(test_core_local_audio_match test_core_local_audio_match.cpp)
target_include_directories(test_core_local_audio_match PRIVATE ../src)
target_link_libraries(test_core_local_audio_match PRIVATE testlib::runtime testlib::domain testlib::audio_fingerprint Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_local_audio_match PRIVATE cxx_std_26)
add_dependencies(test_core_local_audio_match muzaiten mdm-conform)
add_test(NAME test_core_local_audio_match COMMAND test_core_local_audio_match)
set_tests_properties(test_core_local_audio_match PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
    TIMEOUT 120)

add_executable(test_core_authority_resolver test_core_authority_resolver.cpp)
target_include_directories(test_core_authority_resolver PRIVATE ../src)
target_link_libraries(test_core_authority_resolver PRIVATE testlib::runtime testlib::domain testlib::authority testlib::audio_fingerprint Qt6::Test PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_core_authority_resolver PRIVATE cxx_std_26)
add_dependencies(test_core_authority_resolver muzaiten mdm-conform)
add_test(NAME test_core_authority_resolver COMMAND test_core_authority_resolver)
set_tests_properties(test_core_authority_resolver PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
    TIMEOUT 120)

add_executable(test_radio_jit test_radio_jit.cpp)
target_include_directories(test_radio_jit PRIVATE ../src)
target_link_libraries(test_radio_jit PRIVATE testlib::runtime Qt6::Test)
target_compile_features(test_radio_jit PRIVATE cxx_std_26)
add_test(NAME test_radio_jit COMMAND test_radio_jit)
set_tests_properties(test_radio_jit PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45)

add_executable(test_queue_autoplay test_queue_autoplay.cpp)
target_include_directories(test_queue_autoplay PRIVATE ../src)
target_link_libraries(test_queue_autoplay PRIVATE testlib::runtime Qt6::Test)
target_compile_features(test_queue_autoplay PRIVATE cxx_std_26)
add_dependencies(test_queue_autoplay muzaiten)
add_test(NAME test_queue_autoplay COMMAND test_queue_autoplay)
set_tests_properties(test_queue_autoplay PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)

add_executable(test_radio_start_preparation test_radio_start_preparation.cpp)
target_include_directories(test_radio_start_preparation PRIVATE ../src)
target_link_libraries(test_radio_start_preparation PRIVATE testlib::runtime Qt6::Test)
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
set_target_properties(test_artwork_signer PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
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
set_target_properties(test_helper_paths PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_helper_paths PRIVATE ../src)
target_link_libraries(test_helper_paths PRIVATE muzaiten_helper_paths muzaiten_artwork_engine pthread)
target_compile_features(test_helper_paths PRIVATE cxx_std_26)
target_compile_options(test_helper_paths PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wshadow>
)
muzaiten_require_qt_free(test_helper_paths "")
add_test(NAME test_helper_paths COMMAND test_helper_paths)
set_tests_properties(test_helper_paths PROPERTIES TIMEOUT 30)

muzaiten_add_native_test(
    TARGET test_mpris_service
    SOURCES test_mpris_service.cpp
    LIBS testlib::mpris PkgConfig::SYSTEMD
    TIMEOUT 30
)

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

muzaiten_add_native_test(
    TARGET test_audit_repairs
    SOURCES test_audit_repairs.cpp
    LIBS testlib::catalogue_search testlib::core muzaiten_native
    TIMEOUT 60
)

add_subdirectory(p4)

set_tests_properties(test_version test_cli_version test_fold_han_notice test_arch_provider_gate
    test_gui_launcher test_storage_cli test_runtime_timing test_umber_boot test_umber_control test_front_command
    test_lastfm_build_credentials test_lastfm_build_inputs
    PROPERTIES LABELS publication)
