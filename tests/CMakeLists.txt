# Qt-free native C++26 test runner library, shared test PCH anchor, and target helpers.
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
muzaiten_require_qt_free(muzaiten_native_test "")

set(MUZAITEN_TEST_PCH_HEADERS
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
    <sstream>
    <string>
    <string_view>
    <thread>
    <tuple>
    <unordered_map>
    <unordered_set>
    <utility>
    <variant>
    <vector>
    <NativeTest.h>
    <NativeTestSupport.h>
    <native/Utf8.h>
    <native/Json.h>
    <native/EventLoop.h>
    <native/SqliteDb.h>
    <native/Signal.h>
    <native/Fs.h>
    <core/Track.h>
)
if(MUZAITEN_PCH)
    set(MUZAITEN_TEST_PCH_ANCHOR "${PROJECT_BINARY_DIR}/generated/MuzaitenTestPchAnchor.cpp")
    if(NOT EXISTS "${MUZAITEN_TEST_PCH_ANCHOR}")
        file(WRITE "${MUZAITEN_TEST_PCH_ANCHOR}" "// Anchor TU for shared C++26 test precompiled header.\n")
    endif()
    # Executables compile with -fPIE, so the shared test PCH anchor uses -fPIE
    # instead of the default -fPIC applied to library targets.
    add_library(muzaiten_test_pch OBJECT "${MUZAITEN_TEST_PCH_ANCHOR}")
    set_target_properties(muzaiten_test_pch PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
        POSITION_INDEPENDENT_CODE OFF
        MUZAITEN_QT_FREE TRUE
    )
    target_include_directories(muzaiten_test_pch PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/native_test"
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${PROJECT_SOURCE_DIR}/src"
    )
    target_compile_features(muzaiten_test_pch PUBLIC cxx_std_26)
    target_compile_options(muzaiten_test_pch PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-fPIE -pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
        ${MUZAITEN_TEST_CXX_OPT_FLAGS}
    )
    target_precompile_headers(muzaiten_test_pch PRIVATE ${MUZAITEN_TEST_PCH_HEADERS})
endif()

function(muzaiten_enable_test_pch target)
    if(MUZAITEN_PCH AND TARGET muzaiten_test_pch)
        target_precompile_headers(${target} REUSE_FROM muzaiten_test_pch)
    endif()
endfunction()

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
        $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
        ${MUZAITEN_TEST_CXX_OPT_FLAGS}
        ${NT_COMPILE_OPTIONS}
    )
    if(NT_COMPILE_DEFINITIONS)
        target_compile_definitions(${NT_TARGET} PRIVATE ${NT_COMPILE_DEFINITIONS})
    endif()
    if(NOT NT_COMPILE_OPTIONS AND NOT NT_COMPILE_DEFINITIONS)
        muzaiten_enable_test_pch(${NT_TARGET})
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
        $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
        ${MUZAITEN_TEST_CXX_OPT_FLAGS}
        ${NH_COMPILE_OPTIONS}
    )
    if(NH_COMPILE_DEFINITIONS)
        target_compile_definitions(${NH_TARGET} PRIVATE ${NH_COMPILE_DEFINITIONS})
    endif()
    if(NH_LINK_TEST_RUNNER AND NOT NH_COMPILE_OPTIONS AND NOT NH_COMPILE_DEFINITIONS)
        muzaiten_enable_test_pch(${NH_TARGET})
    endif()
    if(NH_DEPENDS)
        add_dependencies(${NH_TARGET} ${NH_DEPENDS})
    endif()
    muzaiten_require_qt_free(${NH_TARGET} "")
endfunction()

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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_runtime_values)
muzaiten_require_qt_free(test_runtime_values "")
add_test(NAME test_runtime_values COMMAND test_runtime_values)

add_executable(test_history_writer test_history_writer.cpp)
set_target_properties(test_history_writer PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_history_writer PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_history_writer PRIVATE muzaiten_native_test testlib::scrobble)
target_compile_features(test_history_writer PRIVATE cxx_std_26)
target_compile_options(test_history_writer PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_history_writer)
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
        $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
        ${MUZAITEN_TEST_CXX_OPT_FLAGS})
    muzaiten_enable_test_pch(${extension_target})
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_fault_modes)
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_activation_check)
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_playback_source_breaker)
muzaiten_require_qt_free(test_playback_source_breaker "")
add_test(NAME test_playback_source_breaker COMMAND test_playback_source_breaker)
set_tests_properties(test_playback_source_breaker PROPERTIES TIMEOUT 60)
add_test(NAME test_s1_manifest_service_validation COMMAND test_extension_host manifestServicesAndServiceItemsValidation)
add_test(NAME test_extension_settings_host COMMAND test_extension_host manifestSettingsValidation extensionSettingsPersistenceUpgradeAndRestart)
add_test(NAME test_stream_gateway_fixture COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/extension_conformance/stream_gateway_cases.py")
add_test(NAME test_extension_conformance_runner COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/extension_conformance/test_runner.py")
set_tests_properties(test_extension_conformance_runner PROPERTIES TIMEOUT 60)
add_test(NAME test_extension_protocol_registry COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/extension_conformance/test_registry_and_codegen.py")
set_tests_properties(test_extension_protocol_registry PROPERTIES
    TIMEOUT 120 ENVIRONMENT "CXX=${CMAKE_CXX_COMPILER}")
add_test(NAME test_extension_protocol_runner COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/extension_conformance/test_runner.py")
set_tests_properties(test_extension_protocol_runner PROPERTIES TIMEOUT 120)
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_s1_identity_conversion)
muzaiten_require_qt_free(test_s1_identity_conversion "")
add_dependencies(test_s1_identity_conversion muzaiten)
add_test(NAME test_s1_identity_conversion COMMAND test_s1_identity_conversion)
set_tests_properties(test_s1_identity_conversion PROPERTIES
    TIMEOUT 120 ENVIRONMENT "MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>")

add_executable(test_extension_leases_reporting
    test_extension_leases_reporting.cpp
    test_extension_leases_reporting_part2.cpp
    test_extension_leases_reporting_part3.cpp
)
set_target_properties(test_extension_leases_reporting PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_leases_reporting PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_leases_reporting PRIVATE muzaiten_native_test testlib::domain testlib::runtime ${MUZAITEN_SQLITE_TARGET})
target_compile_features(test_extension_leases_reporting PRIVATE cxx_std_26)
target_compile_options(test_extension_leases_reporting PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_leases_reporting)
muzaiten_require_qt_free(test_extension_leases_reporting "")
add_test(NAME test_extension_leases_reporting COMMAND test_extension_leases_reporting)
add_test(NAME test_extension_release_tool COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_release_tool.py")
set_tests_properties(test_extension_release_tool PROPERTIES TIMEOUT 30)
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
    add_test(NAME test_extension_release_slow_download COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_releases.py" "${CMAKE_BINARY_DIR}" --slow-download)
    set_tests_properties(test_extension_release_slow_download PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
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
foreach(mode IN ITEMS boot-only boot-mid boot-paused-zero boot-retry quit-during-retirement exclusive)
    add_test(NAME test_extension_switch_${mode} COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_switch_stall.py" "${CMAKE_BINARY_DIR}" "--${mode}")
endforeach()
add_test(NAME test_extension_service_gapless_core COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_service_gapless.py" "${CMAKE_BINARY_DIR}"
    boundary local stop skip seek)
set_tests_properties(test_extension_service_gapless_core PROPERTIES TIMEOUT 120)
add_test(NAME test_extension_service_gapless_leases COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_service_gapless.py" "${CMAKE_BINARY_DIR}"
    queue commit lease chain claimed)
set_tests_properties(test_extension_service_gapless_leases PROPERTIES TIMEOUT 150)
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

add_executable(test_extension_catalogue_actions test_extension_catalogue_actions.cpp)
set_target_properties(test_extension_catalogue_actions PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_catalogue_actions PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_catalogue_actions PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_catalogue_actions PRIVATE cxx_std_26)
target_compile_options(test_extension_catalogue_actions PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_catalogue_actions)
muzaiten_require_qt_free(test_extension_catalogue_actions "")
add_test(NAME test_extension_catalogue_actions COMMAND test_extension_catalogue_actions)
set_tests_properties(test_extension_catalogue_actions PROPERTIES TIMEOUT 60)

add_executable(test_extension_playlists_radio test_extension_playlists_radio.cpp)
set_target_properties(test_extension_playlists_radio PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_playlists_radio PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_playlists_radio PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_playlists_radio PRIVATE cxx_std_26)
target_compile_options(test_extension_playlists_radio PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_playlists_radio)
muzaiten_require_qt_free(test_extension_playlists_radio "")
add_test(NAME test_extension_playlists_radio COMMAND test_extension_playlists_radio)
set_tests_properties(test_extension_playlists_radio PROPERTIES
    TIMEOUT 60 ENVIRONMENT "MUZAITEN_PLAYLISTS_RADIO_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_playlists_radio_fixture.py")

add_executable(test_extension_catalogue_routes test_extension_catalogue_routes.cpp)
set_target_properties(test_extension_catalogue_routes PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_catalogue_routes PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_catalogue_routes PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_catalogue_routes PRIVATE cxx_std_26)
target_compile_options(test_extension_catalogue_routes PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_catalogue_routes)
muzaiten_require_qt_free(test_extension_catalogue_routes "")
add_test(NAME test_extension_catalogue_routes COMMAND test_extension_catalogue_routes)
set_tests_properties(test_extension_catalogue_routes PROPERTIES TIMEOUT 60)

add_executable(test_extension_sign_in test_extension_sign_in.cpp)
set_target_properties(test_extension_sign_in PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_extension_sign_in PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(test_extension_sign_in PRIVATE muzaiten_native_test testlib::runtime)
target_compile_features(test_extension_sign_in PRIVATE cxx_std_26)
target_compile_options(test_extension_sign_in PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS})
muzaiten_enable_test_pch(test_extension_sign_in)
muzaiten_require_qt_free(test_extension_sign_in "")
add_test(NAME test_extension_sign_in COMMAND test_extension_sign_in)
set_tests_properties(test_extension_sign_in PROPERTIES
    ENVIRONMENT "MUZAITEN_AUTH_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_auth_fixture.py")

muzaiten_add_native_test(
    TARGET test_native_test_runner
    SOURCES test_native_test_runner.cpp
    LIBS testlib::fs testlib::playback testlib::runtime
    TIMEOUT 30
)

# Verify every compiled target across the project and test tree keeps Qt
# codegen disabled and links zero Qt libraries.
function(verify_muzaiten_qt_free_targets dir)
    get_property(dir_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(t IN LISTS dir_targets)
        get_target_property(t_type "${t}" TYPE)
        if(t_type STREQUAL "EXECUTABLE"
           OR t_type STREQUAL "STATIC_LIBRARY"
           OR t_type STREQUAL "SHARED_LIBRARY"
           OR t_type STREQUAL "MODULE_LIBRARY")
            set_target_properties("${t}" PROPERTIES
                AUTOMOC OFF
                AUTOUIC OFF
                AUTORCC OFF
            )
            muzaiten_require_qt_free("${t}" "")
        endif()
    endforeach()
    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(sub IN LISTS subdirs)
        verify_muzaiten_qt_free_targets("${sub}")
    endforeach()
endfunction()
cmake_language(DEFER DIRECTORY "${PROJECT_SOURCE_DIR}" CALL verify_muzaiten_qt_free_targets "${PROJECT_SOURCE_DIR}")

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
    TARGET test_saved_queue_named
    SOURCES test_saved_queue_named.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_playlist_duplicates
    SOURCES test_playlist_duplicates.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_public_listing_route
    SOURCES test_public_listing_route.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_queue_playlist_diff
    SOURCES test_queue_playlist_diff.cpp
    LIBS testlib::runtime ${MUZAITEN_SQLITE_TARGET}
)
muzaiten_add_native_test(
    TARGET test_saved_queue_limit
    SOURCES test_saved_queue_limit.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_extension_message_actions
    SOURCES test_extension_message_actions.cpp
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
muzaiten_require_qt_free(test_artwork_store "")
add_test(NAME test_artwork_store COMMAND test_artwork_store)

muzaiten_add_native_test(
    TARGET test_artwork_sizing
    SOURCES test_artwork_sizing.cpp
)

muzaiten_add_native_test(
    TARGET test_superseded_search_cache
    SOURCES test_superseded_search_cache.cpp
    LIBS testlib::catalogue_search testlib::runtime testlib::domain
)

muzaiten_add_native_test(
    TARGET test_search_worker
    SOURCES test_search_worker.cpp
    LIBS testlib::catalogue_search
)

muzaiten_add_native_test(
    TARGET test_stored_ratings
    SOURCES test_stored_ratings.cpp
    LIBS testlib::cli testlib::catalogue_search testlib::runtime testlib::domain
)

muzaiten_add_native_test(
    TARGET test_radio_stored_ratings
    SOURCES test_radio_stored_ratings.cpp
    LIBS testlib::catalogue_search testlib::runtime testlib::domain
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
    TARGET test_saved_queue_metadata
    SOURCES test_saved_queue_metadata.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_playlist_rename_missing
    SOURCES test_playlist_rename_missing.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_playlist_database
    SOURCES test_playlist_database.cpp
    LIBS testlib::db
)

muzaiten_add_native_test(
    TARGET test_invalidation_settlement
    SOURCES test_invalidation_settlement.cpp
    LIBS testlib::core testlib::domain testlib::musicdata PkgConfig::GLIB ${MUZAITEN_SQLITE_TARGET}
)

muzaiten_add_native_test(
    TARGET test_listen_history
    SOURCES test_listen_history.cpp
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_resume_counted_listen
    SOURCES test_resume_counted_listen.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_restored_play
    SOURCES test_restored_play.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_listen_tracker
    SOURCES test_listen_tracker.cpp
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_wal_checkpointer
    SOURCES test_wal_checkpointer.cpp
    LIBS testlib::db testlib::scrobble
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
)

muzaiten_add_native_test(
    TARGET test_staging_buffer
    SOURCES test_staging_buffer.cpp
    LIBS muzaiten_native
)

muzaiten_add_native_test(
    TARGET test_semantic_query_results
    SOURCES test_semantic_query_results.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::features testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_query_vector_cache
    SOURCES test_query_vector_cache.cpp
    LIBS testlib::features
)

muzaiten_add_native_test(
    TARGET test_feature_store
    SOURCES test_feature_store.cpp
    LIBS testlib::features testlib::sql
)

muzaiten_add_native_test(
    TARGET test_reboot_fs_identity
    SOURCES test_reboot_fs_identity.cpp
    LIBS testlib::runtime testlib::domain testlib::features ${MUZAITEN_SQLITE_TARGET}
    DEPENDS muzaiten-umber
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_UMBER_BINARY=$<TARGET_FILE:muzaiten-umber>"
)

muzaiten_add_native_test(
    TARGET test_mapped_projection
    SOURCES test_mapped_projection.cpp
    LIBS testlib::core testlib::native
)

muzaiten_add_native_test(
    TARGET test_features_projection
    SOURCES test_features_projection.cpp
    LIBS testlib::features testlib::sql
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

muzaiten_add_native_test(
    TARGET test_stop_after_target
    SOURCES test_stop_after_target.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

# Queue-state save benchmark. Built by default but not registered with CTest:
# it times persisted-document writes, a product-decision artifact, not a gate.
muzaiten_add_native_helper(
    TARGET bench_queue_state
    LINK_TEST_RUNNER
    SOURCES bench_queue_state.cpp
    LIBS testlib::runtime
)

# Native half of tools/scan-benchmark. Built by default but not registered with
# CTest: its timings need a generated library and an otherwise idle machine.
muzaiten_add_native_helper(
    TARGET bench_scan
    LINK_TEST_RUNNER
    SOURCES bench_scan.cpp
    LIBS testlib::runtime testlib::domain testlib::scanner testlib::db testlib::core
)

muzaiten_add_native_test(
    TARGET test_playlist_save_outdated
    SOURCES test_playlist_save_outdated.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_playlist_read_failure
    SOURCES test_playlist_read_failure.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_long_queue_saves
    SOURCES test_long_queue_saves.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_helper(
    TARGET features_cancel_fixture
    SOURCES features_cancel_fixture.cpp ../src/indexer/FeaturesPack.cpp
    LIBS testlib::version testlib::core testlib::dsp testlib::features testlib::sql testlib::audio_fingerprint
        testlib::runtime testlib::domain
)
muzaiten_add_native_test(
    TARGET test_features_refresh
    SOURCES test_features_refresh.cpp
    LIBS testlib::features testlib::sql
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
    TARGET test_force_reanalysis
    SOURCES test_force_reanalysis.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 180
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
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

add_library(no_inode_flags MODULE scanner/no_inode_flags.c)
target_link_libraries(no_inode_flags PRIVATE ${CMAKE_DL_LIBS})
add_test(NAME test_rating_without_inode_flags
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scanner/check_rating_without_inode_flags.py"
        "$<TARGET_FILE:test_domain_source_index>" "$<TARGET_FILE:no_inode_flags>")
set_tests_properties(test_rating_without_inode_flags PROPERTIES TIMEOUT 90)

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
    TARGET test_tag_reader_totals
    SOURCES test_tag_reader_totals.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_core_scan_busy_writer
    SOURCES test_core_scan_busy_writer.cpp
    LIBS testlib::runtime testlib::domain testlib::db ${MUZAITEN_SQLITE_TARGET}
)

muzaiten_add_native_test(
    TARGET test_core_scan_unread
    SOURCES test_core_scan_unread.cpp
    LIBS testlib::runtime testlib::domain testlib::db
)

muzaiten_add_native_test(
    TARGET test_tag_rating
    SOURCES test_tag_rating.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_directory_walker
    SOURCES test_directory_walker.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_directory_exclusion
    SOURCES test_directory_exclusion.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_apple_double_files
    SOURCES test_apple_double_files.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_tag_rating_writer
    SOURCES test_tag_rating_writer.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_tag_rating_attributes
    SOURCES test_tag_rating_attributes.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_tag_rating_refusal
    SOURCES test_tag_rating_refusal.cpp
    LIBS testlib::scanner
)

muzaiten_add_native_test(
    TARGET test_store_path_checks
    SOURCES test_store_path_checks.cpp
    LIBS muzaiten_store_paths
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
    TARGET test_domain_statement_reuse
    SOURCES test_domain_statement_reuse.cpp
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET}
)

muzaiten_add_native_test(
    TARGET test_domain_portable_read_barrier
    SOURCES test_domain_portable_read_barrier.cpp
    LIBS testlib::domain
)

muzaiten_add_native_test(
    TARGET test_playlist_long_edits
    SOURCES test_playlist_long_edits.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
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
    TARGET test_paired_read_during_import
    SOURCES test_paired_read_during_import.cpp
    LIBS testlib::core testlib::domain testlib::musicdata PkgConfig::GLIB
)

muzaiten_add_native_test(
    TARGET test_playlist_undo_memory
    SOURCES test_playlist_undo_memory.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_mpd_import_worker
    SOURCES test_mpd_import_worker.cpp
    LIBS testlib::mpd testlib::db
)

muzaiten_add_native_test(
    TARGET test_playlist_queue_save_batch
    SOURCES test_playlist_queue_save_batch.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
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
    TARGET test_scrobble_retry_timer
    SOURCES test_scrobble_retry_timer.cpp
    LIBS testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_now_playing_clock
    SOURCES test_now_playing_clock.cpp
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
        FOLD_CASES_PATH="${CMAKE_CURRENT_SOURCE_DIR}/fold_cases.tsv"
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
    TARGET test_remote_playlist_unverified
    SOURCES test_remote_playlist_unverified.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_import_journal_mode
    SOURCES test_import_journal_mode.cpp
    LIBS testlib::core testlib::domain testlib::musicdata PkgConfig::GLIB ${MUZAITEN_SQLITE_TARGET}
)

muzaiten_add_native_test(
    TARGET test_playlist_import
    SOURCES test_playlist_import.cpp
    LIBS testlib::playlist
)

muzaiten_add_native_test(
    TARGET test_playlist_export
    SOURCES test_playlist_export.cpp
    LIBS testlib::playlist
)

muzaiten_add_native_test(
    TARGET test_playlist_export_names
    SOURCES test_playlist_export_names.cpp
    LIBS testlib::playlist
)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME test_session_umask
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_session_umask.py
)
add_test(NAME test_extension_service_exchange
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/extension_service_exchange.py
)
add_test(NAME test_features_pack
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_features_pack.py $<TARGET_FILE:muzaiten>
            --scratch ${CMAKE_CURRENT_BINARY_DIR}/test_features_pack)
set_tests_properties(test_features_pack PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
add_test(NAME test_scan_library
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/check_scan_library.py
)
set_tests_properties(test_scan_library PROPERTIES TIMEOUT 120)
add_test(NAME test_version
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_version.py
)
add_test(NAME test_make_run
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_make_run.py
)
add_test(NAME test_cloud_setup
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_cloud_setup.py
)
add_test(NAME test_features_status
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_features_status.py $<TARGET_FILE:muzaiten>
)
add_test(NAME test_features_core
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_features_core.py $<TARGET_FILE:muzaiten>
            $<TARGET_FILE:test_domain_source_index> "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}")
set_tests_properties(test_features_core PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
add_test(NAME test_features_indexes
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_features_indexes.py $<TARGET_FILE:muzaiten>
)
add_test(NAME test_umber_scrobblers COMMAND muzaiten-umber --backend cpu --smoke-scrobblers)
set_tests_properties(test_umber_scrobblers PROPERTIES ENVIRONMENT
    "SDL_VIDEO_DRIVER=offscreen;SDL_AUDIO_DRIVER=dummy;MUZAITEN_DEMO_SILENT_AUDIO=1")
# The fixtures link the desktop's own objects, without the sanitizer runtime.
if(NOT MUZAITEN_SANITIZERS)
    add_test(NAME test_umber_fixtures COMMAND bash
        "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_access.sh" "${CMAKE_BINARY_DIR}")
    set_tests_properties(test_umber_fixtures PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 240 ENVIRONMENT "CC=${CMAKE_C_COMPILER}")
endif()
add_test(NAME test_make_smoke COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/test_make_smoke.py")
add_test(NAME test_scrobbler_storage COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_scrobbler_storage.py" "$<TARGET_FILE_DIR:muzaiten>/muzaiten-runtime")
add_test(NAME test_scrobbler_addresses COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_scrobbler_addresses.py" "$<TARGET_FILE_DIR:muzaiten>/muzaiten-runtime")
set_tests_properties(test_scrobbler_storage test_scrobbler_addresses PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
add_test(NAME test_gui_launcher COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_gui_launcher.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_storage_cli COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_storage_cli.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_runtime_timing COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_runtime_timing.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_umber_window_state COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_window_state.py" "$<TARGET_FILE:muzaiten-umber>")
add_test(NAME test_umber_control COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_control.py" "$<TARGET_FILE:muzaiten>")
add_test(NAME test_umber_link COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_link.py" "$<TARGET_FILE:muzaiten>")
set_tests_properties(test_umber_link PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
add_test(NAME test_umber_slow_tray COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_slow_tray.py" "$<TARGET_FILE:muzaiten>")
set_tests_properties(test_umber_slow_tray PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 240)
add_test(NAME test_umber_idle COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_idle.py" "$<TARGET_FILE:muzaiten-umber>")
set_tests_properties(test_umber_idle PROPERTIES RUN_SERIAL TRUE)
add_test(NAME test_umber_startup_wait COMMAND ${umber_display} "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_startup_wait.py" "$<TARGET_FILE:muzaiten-umber>")
# These start their own display and session bus.
add_test(NAME test_umber_activation COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_activation.py"
    "$<TARGET_FILE:muzaiten-umber>" "${MUZAITEN_RUNTIME_SYMLINK}")
add_test(NAME test_umber_desktop COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_desktop.py" "$<TARGET_FILE:muzaiten-umber>")
set_tests_properties(test_umber_activation test_umber_desktop PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
add_test(NAME test_umber_text_optics COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_text_optics.py" "$<TARGET_FILE:muzaiten-umber>")
set_tests_properties(test_umber_text_optics PROPERTIES TIMEOUT 120)
add_test(NAME test_force_quit COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_force_quit.py" "$<TARGET_FILE:muzaiten>")
set_tests_properties(test_force_quit PROPERTIES TIMEOUT 60)
add_test(NAME test_umber_boot COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_boot.py" "$<TARGET_FILE:muzaiten>")
# A desktop built without the at-spi headers has nothing to check.
if(USH_ATSPI_FOUND)
    add_test(NAME test_umber_accessibility COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_umber_access_host.py" "$<TARGET_FILE:muzaiten-umber>")
    set_tests_properties(test_umber_accessibility PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()
add_test(NAME test_test_session
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_test_session.py
)
add_test(NAME test_cli_version
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_version.py
            ${CMAKE_COMMAND} ${CMAKE_BINARY_DIR} "${MUZAITEN_VERSION}"
)
add_test(NAME test_install_runtime_link
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_install_runtime_link.py ${CMAKE_COMMAND}
)
add_test(NAME test_vendored_stack_integrity
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_vendored_stack_integrity.py
            "${CMAKE_SOURCE_DIR}"
)
add_test(NAME test_sqlite_minimum
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_sqlite_minimum.py ${CMAKE_COMMAND})
add_test(NAME test_front_command
    COMMAND ${umber_display} ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_front_command.py $<TARGET_FILE:muzaiten>
)
add_test(NAME test_make_goals
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_make_goals.py
)
add_test(NAME test_startup_storage
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_startup_storage.py "${MUZAITEN_RUNTIME_SYMLINK}"
)
add_test(NAME test_store_generation
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_store_generation.py
            "${MUZAITEN_RUNTIME_SYMLINK}" $<TARGET_FILE:muzaiten> $<TARGET_FILE:muzaiten>
)
add_test(NAME test_toolchain_fingerprint
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_toolchain_fingerprint.py ${CMAKE_COMMAND})
set_tests_properties(test_toolchain_fingerprint PROPERTIES TIMEOUT 120)
add_test(NAME test_playlist_converter
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_playlist_converter.py
            ${CMAKE_SOURCE_DIR}/tools/playlist-import/muzaiten-import)
add_test(NAME test_arch_provider_gate
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_arch_provider_gate.py
            ${CMAKE_SOURCE_DIR}/packaging/features-clap/check-arch-gate.py)

muzaiten_add_native_test(
    TARGET test_allocator_and_lazy_history
    SOURCES test_allocator_and_lazy_history.cpp
    LIBS testlib::core testlib::domain testlib::scrobble
)

muzaiten_add_native_test(
    TARGET test_history_reopen_beside_reader
    SOURCES test_history_reopen_beside_reader.cpp
    LIBS testlib::core testlib::domain testlib::musicdata PkgConfig::GLIB
)

muzaiten_add_native_test(
    TARGET test_undo_clear_playlist_link
    SOURCES test_undo_clear_playlist_link.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_guessed_metadata_setting
    SOURCES test_guessed_metadata_setting.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_files_import_reply
    SOURCES test_files_import_reply.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_mpd_core_import
    SOURCES test_mpd_core_import.cpp
    LIBS testlib::runtime testlib::mpd testlib::domain testlib::db testlib::core
)

add_test(NAME test_mimalloc_options
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_mimalloc_options.py
            ${CMAKE_COMMAND} ${CMAKE_C_COMPILER} ${CMAKE_CXX_COMPILER})

muzaiten_add_native_test(
    TARGET test_history_filter_index
    SOURCES test_history_filter_index.cpp
    LIBS testlib::runtime testlib::domain testlib::musicdata testlib::scrobble testlib::db testlib::core
)

muzaiten_add_native_test(
    TARGET test_library_writer_stores
    SOURCES test_library_writer_stores.cpp
    LIBS testlib::runtime testlib::scrobble testlib::db testlib::core
)

muzaiten_add_native_test(
    TARGET test_scan_unavailable_folder
    SOURCES test_scan_unavailable_folder.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_player_core
    SOURCES test_player_core.cpp
    LIBS testlib::player testlib::playback
)
add_test(NAME test_s0_fresh_like_state COMMAND test_player_core freshServiceLikeStateReplacesExisting)
set_tests_properties(test_s0_fresh_like_state PROPERTIES TIMEOUT 30)

muzaiten_add_native_test(
    TARGET test_playback_analysis
    SOURCES test_playback_analysis.cpp
    LIBS testlib::playback PkgConfig::GSTREAMER
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_gstreamer_playback
    SOURCES test_gstreamer_playback.cpp
    LIBS testlib::player testlib::playback PkgConfig::GSTREAMER
    TIMEOUT 300
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_host_stream_fetcher
    SOURCES test_host_stream_fetcher.cpp
    LIBS testlib::player testlib::playback PkgConfig::GSTREAMER
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_audio_device_control
    SOURCES test_audio_device_control.cpp
    LIBS testlib::playback
)

add_test(NAME test_ordinary_checkpoint_successor
    COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/test_ordinary_checkpoint_successor.py"
        "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "${MUZAITEN_MUSICDATA_CONTRACT}"
        "$<TARGET_FILE:test_domain_checkpoint_caller>")
set_tests_properties(test_ordinary_checkpoint_successor PROPERTIES TIMEOUT 120 LABELS publication)

add_library(test_hold_listing MODULE hold_listing.c)
target_link_libraries(test_hold_listing PRIVATE ${CMAKE_DL_LIBS})
foreach(part NewLibrary NewOrdinaryLibrary Refusals OrdinaryRefusals Interrupted)
    add_test(NAME test_new_installation_${part}
        COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/test_new_installation.py"
            "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "$<TARGET_FILE:test_domain_checkpoint_caller>"
            "$<TARGET_FILE:test_legacy_upgrade_faults>" "$<TARGET_FILE:test_hold_listing>" ${part})
    set_tests_properties(test_new_installation_${part} PROPERTIES TIMEOUT 180 LABELS publication
        ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")
endforeach()
add_library(test_no_watches MODULE no_watches.c)
foreach(part a_search_that_finds_damage_withdraws_the_claim
        a_folder_in_an_earlier_state_ends_the_claim
        a_folder_that_cannot_be_searched_ends_the_claim
        consent_holds_for_the_parts_that_were_shown
        a_warning_that_no_window_had_room_for_comes_later
        an_earlier_point_is_restored_without_a_damaged_later_part
        a_point_without_a_listener_names_the_command_that_restores_it)
    add_test(NAME test_recovery_page_${part}
        COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/test_recovery_page.py"
            "$<TARGET_FILE:muzaiten>" "${MUZAITEN_RUNTIME_SYMLINK}" "$<TARGET_FILE:test_domain_checkpoint_caller>"
            "$<TARGET_FILE:test_no_watches>" RecoveryPage.test_${part})
    set_tests_properties(test_recovery_page_${part} PROPERTIES TIMEOUT 120 LABELS publication
        ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1")
endforeach()
set_property(TEST test_recovery_page_a_search_that_finds_damage_withdraws_the_claim
    test_recovery_page_a_folder_in_an_earlier_state_ends_the_claim
    test_recovery_page_a_folder_that_cannot_be_searched_ends_the_claim APPEND PROPERTY LABELS no-sanitizer)
# It preloads a library that spoils calls.
set_property(TEST test_new_installation_Interrupted APPEND PROPERTY LABELS no-sanitizer)

muzaiten_add_native_test(
    TARGET test_shared_output_routing
    TIMEOUT 300
    SOURCES
        test_shared_output_routing.cpp
        native_test/NativePrivateAudioGraph.h
    LIBS testlib::playback PkgConfig::GSTREAMER
)

muzaiten_add_native_test(
    TARGET test_ipc_server
    SOURCES test_ipc_server.cpp
    LIBS testlib::ipc
)

muzaiten_add_native_test(
    TARGET test_shutdown_signal_guard
    SOURCES test_shutdown_signal_guard.cpp
    LIBS testlib::core
)

muzaiten_add_native_helper(
    TARGET semantic_status_fixture
    SOURCES
        semantic_status_fixture.cpp
        ../src/features/ProviderClient.cpp
    LIBS muzaiten_native
)
muzaiten_add_native_test(
    TARGET test_semantic_status_process
    SOURCES test_semantic_status_process.cpp
    LIBS testlib::native
    DEPENDS semantic_status_fixture
    TIMEOUT 30
)

muzaiten_add_native_test(
    TARGET test_recovery_retry
    SOURCES test_recovery_retry.cpp
    LIBS testlib::runtime testlib::domain
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_recovery_directory
    SOURCES test_recovery_directory.cpp
    LIBS testlib::runtime testlib::domain
    TIMEOUT 30
)

muzaiten_add_native_test(
    TARGET test_recovery_queue_hints
    SOURCES test_recovery_queue_hints.cpp
    LIBS testlib::runtime testlib::domain
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_restore_large_records
    SOURCES test_restore_large_records.cpp
    LIBS testlib::domain ${MUZAITEN_SQLITE_TARGET} PkgConfig::GLIB
)

# Offline matcher benchmark tool (dev only; not a registered test). Needs a real
# library.sqlite copy: ./playlist_match_bench <library.sqlite> <playlist.jsonl ...>
# Off by default so a normal build pays nothing; enable with
#   cmake -DMUZAITEN_BUILD_MATCH_BENCH=ON
option(MUZAITEN_BUILD_MATCH_BENCH "Build the offline playlist-matcher benchmark tool" OFF)
if(MUZAITEN_BUILD_MATCH_BENCH)
muzaiten_add_native_helper(
    TARGET playlist_match_bench
    SOURCES ../tools/playlist-import/match_bench.cpp
    LIBS testlib::playlist
)
endif()

add_test(NAME test_random_sessions COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_random_sessions.py" "$<TARGET_FILE:muzaiten>" --steps 150)
add_test(NAME test_random_sessions_core COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_random_sessions.py" "$<TARGET_FILE:muzaiten>" --steps 150 --core)
set_tests_properties(test_random_sessions test_random_sessions_core PROPERTIES TIMEOUT 180)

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
add_test(NAME test_extension_kit COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_extension_kit.py" "${MUZAITEN_RUNTIME_SYMLINK}" "$<TARGET_FILE:muzaiten>")
set_tests_properties(test_extension_kit PROPERTIES TIMEOUT 60)

add_test(NAME test_moved_songs COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_moved_songs.py" "${MUZAITEN_RUNTIME_SYMLINK}")
add_test(NAME test_moved_songs_large COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_moved_songs.py" "${MUZAITEN_RUNTIME_SYMLINK}" --large)
set_tests_properties(test_moved_songs test_moved_songs_large PROPERTIES TIMEOUT 120)
add_test(NAME test_evening COMMAND "${Python3_EXECUTABLE}" -IB
    "${CMAKE_CURRENT_SOURCE_DIR}/check_evening.py" "${MUZAITEN_RUNTIME_SYMLINK}" "$<TARGET_FILE:muzaiten>")
set_tests_properties(test_evening PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)

muzaiten_add_native_test(
    TARGET test_runtime_ipc_client
    SOURCES test_runtime_ipc_client.cpp
    LIBS testlib::ipc
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_rating_review_answer
    SOURCES test_rating_review_answer.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_playlist_queue_save
    SOURCES test_playlist_queue_save.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_playlist_save_keeps_songs
    SOURCES test_playlist_save_keeps_songs.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_runtime_ipc_v2
    SOURCES
        test_runtime_ipc_v2.cpp
        test_runtime_ipc_v2_part2.cpp
        test_runtime_ipc_v2_part3.cpp
        test_runtime_ipc_v2_part4.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime muzaiten-artwork-signer
    TIMEOUT 150
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_PREFERENCES_SAMPLE_MANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_preferences_sample.extension.json;MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_runtime_refused_covers
    SOURCES test_runtime_refused_covers.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-artwork-signer
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_DEMO_SILENT_AUDIO=1"
)
add_test(NAME test_extension_settings_ipc COMMAND test_runtime_ipc_v2 extensionSettingsIpcContract)
set_tests_properties(test_extension_settings_ipc PROPERTIES
    TIMEOUT 45
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_PREFERENCES_SAMPLE_MANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extension_preferences_sample.extension.json;MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_storage_genres
    SOURCES test_storage_genres.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)
add_test(NAME test_scrobble_threshold_ipc COMMAND test_runtime_ipc_v2 scrobbleThresholdIpcAndPersistence)
set_tests_properties(test_scrobble_threshold_ipc PROPERTIES
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_scrobbler_refused_token
    SOURCES test_scrobbler_refused_token.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_runtime_removed_cover
    SOURCES test_runtime_removed_cover.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

# Cross the compact-page threshold so that the first scan cannot rely on
# materializing every track to obtain its title and sort key.
add_test(NAME test_library_compact_restart COMMAND test_runtime_ipc_v2 libraryProjectionAcrossRestarts)
set_tests_properties(test_library_compact_restart PROPERTIES TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1;MUZAITEN_LIBRARY_SCALE=2100")

muzaiten_add_native_test(
    TARGET test_adoption_rating_count
    SOURCES test_adoption_rating_count.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_analysis_status_count
    SOURCES test_analysis_status_count.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_source_scan_time
    SOURCES test_source_scan_time.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_link_root_counts
    SOURCES test_link_root_counts.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_link_root_flags
    SOURCES test_link_root_flags.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_library_page_revision
    SOURCES test_library_page_revision.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_search_preparation
    SOURCES test_search_preparation.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_playlist_queue_load
    SOURCES test_playlist_queue_load.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_saved_queue_position
    SOURCES test_saved_queue_position.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_history_paths
    SOURCES test_history_paths.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_startup_stall_regression
    SOURCES test_startup_stall_regression.cpp
    LIBS testlib::runtime testlib::ipc testlib::playback testlib::domain
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_saved_queue_failure
    SOURCES test_saved_queue_failure.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_remove_missing_reply
    SOURCES test_remove_missing_reply.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_taste_profile
    SOURCES test_taste_profile.cpp
    LIBS testlib::db testlib::features testlib::reco
    DEPENDS muzaiten
)

muzaiten_add_native_test(
    TARGET test_track_details_plays
    SOURCES test_track_details_plays.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 90
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_taste_radio_appcore
    SOURCES test_taste_radio_appcore.cpp
    LIBS testlib::runtime
    TIMEOUT 45
)

muzaiten_add_native_test(
    TARGET test_core_cross_folder_move
    SOURCES test_core_cross_folder_move.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_core_exact_content_identity
    SOURCES test_core_exact_content_identity.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 90
)

muzaiten_add_native_test(
    TARGET test_core_move_batches
    SOURCES test_core_move_batches.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_album_rating
    SOURCES test_album_rating.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_core_chromaprint_evidence
    SOURCES test_core_chromaprint_evidence.cpp
    LIBS testlib::runtime testlib::domain testlib::audio_fingerprint PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    DEPENDS muzaiten mdm-conform
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
)

muzaiten_add_native_test(
    TARGET test_core_content_match_limit
    SOURCES test_core_content_match_limit.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_core_local_audio_match
    SOURCES test_core_local_audio_match.cpp
    LIBS testlib::runtime testlib::domain testlib::audio_fingerprint PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    DEPENDS muzaiten mdm-conform
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
)

muzaiten_add_native_test(
    TARGET test_core_file_retitle
    SOURCES test_core_file_retitle.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_core_authority_resolver
    SOURCES test_core_authority_resolver.cpp
    LIBS testlib::runtime testlib::domain testlib::authority testlib::audio_fingerprint PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    DEPENDS muzaiten mdm-conform
    TIMEOUT 120
    ENVIRONMENT "MUZAITEN_BINARY=$<TARGET_FILE:muzaiten>;MDM_CONFORM_BINARY=$<TARGET_FILE:mdm-conform>"
)

muzaiten_add_native_test(
    TARGET test_core_rename_without_checksum
    SOURCES test_core_rename_without_checksum.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_core_large_flac_move
    SOURCES test_core_large_flac_move.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_core_retag_after_move
    SOURCES test_core_retag_after_move.cpp
    LIBS testlib::catalogue_search testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_radio_jit
    SOURCES test_radio_jit.cpp
    LIBS testlib::runtime
    TIMEOUT 45
)

muzaiten_add_native_test(
    TARGET test_changed_playlist_queue
    SOURCES test_changed_playlist_queue.cpp
    LIBS testlib::runtime
)
muzaiten_add_native_test(
    TARGET test_playlist_create_failure
    SOURCES test_playlist_create_failure.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_core_large_walk
    SOURCES test_core_large_walk.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB ${MUZAITEN_SQLITE_TARGET}
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_queue_autoplay
    SOURCES test_queue_autoplay.cpp
    LIBS testlib::runtime
    DEPENDS muzaiten
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_artist_radio_core_storage
    SOURCES test_artist_radio_core_storage.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB
    TIMEOUT 90
)

muzaiten_add_native_test(
    TARGET test_waiting_core_listen
    SOURCES test_waiting_core_listen.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_waiting_listen_scrobblers
    SOURCES test_waiting_listen_scrobblers.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_status_unknown_length
    SOURCES test_status_unknown_length.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_radio_exclusions
    SOURCES test_radio_exclusions.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_media_key_capabilities
    SOURCES test_media_key_capabilities.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_metadata_cache_save
    SOURCES test_metadata_cache_save.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_missing_queue_run
    SOURCES test_missing_queue_run.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_modes_without_queue
    SOURCES test_modes_without_queue.cpp
    LIBS testlib::runtime testlib::domain
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_portable_track_disk
    SOURCES test_portable_track_disk.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_preferred_copy
    SOURCES test_preferred_copy.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB
    TIMEOUT 90
)

muzaiten_add_native_test(
    TARGET test_radio_flag_edits
    SOURCES test_radio_flag_edits.cpp
    LIBS testlib::runtime testlib::domain PkgConfig::TAGLIB
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_rate_transaction
    SOURCES test_rate_transaction.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_radio_album_limit
    SOURCES test_radio_album_limit.cpp
    LIBS testlib::runtime
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_core_radio_exclusions
    SOURCES test_core_radio_exclusions.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 60
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)
muzaiten_add_native_test(
    TARGET test_radio_start_preparation
    SOURCES test_radio_start_preparation.cpp
    LIBS testlib::runtime
    DEPENDS muzaiten
    TIMEOUT 60
)

add_executable(test_lastfm_build_credentials test_lastfm_build_credentials.cpp)
set_target_properties(test_lastfm_build_credentials PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_lastfm_build_credentials PRIVATE testlib::lastfm_credentials)
target_compile_features(test_lastfm_build_credentials PRIVATE cxx_std_26)
target_compile_options(test_lastfm_build_credentials PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
add_test(NAME test_lastfm_build_credentials COMMAND test_lastfm_build_credentials)

add_test(NAME test_lastfm_build_inputs
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_lastfm_build_inputs.py)
set_tests_properties(test_lastfm_build_inputs PROPERTIES TIMEOUT 120)

add_test(NAME test_arch_packages
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_arch_packages.py
            $<TARGET_FILE:muzaiten> $<TARGET_FILE:muzaiten-umber> $<TARGET_FILE:muzaiten-artwork-signer>
            $<TARGET_FILE:muzaiten-audio-verify>)

add_test(NAME test_han_notices
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_han_notices.py)
add_test(NAME test_make_rebuild
    COMMAND ${Python3_EXECUTABLE} -IB ${CMAKE_CURRENT_SOURCE_DIR}/test_make_rebuild.py)

muzaiten_add_native_test(
    TARGET test_library_rating_order
    SOURCES test_library_rating_order.cpp
    LIBS testlib::catalogue_search testlib::runtime testlib::domain
)

muzaiten_add_native_test(
    TARGET test_catalogue_projection
    SOURCES test_catalogue_projection.cpp
    LIBS testlib::catalogue_search
)

muzaiten_add_native_test(
    TARGET test_history_event_burst
    SOURCES test_history_event_burst.cpp
    LIBS testlib::core testlib::domain testlib::musicdata PkgConfig::GLIB
)

muzaiten_add_native_test(
    TARGET test_catalogue_refresh
    SOURCES test_catalogue_refresh.cpp
    LIBS testlib::catalogue_search testlib::runtime testlib::domain testlib::musicdata
    TIMEOUT 120
)

muzaiten_add_native_test(
    TARGET test_history_affinity_projection
    SOURCES test_history_affinity_projection.cpp
    LIBS testlib::reco testlib::search testlib::domain testlib::musicdata
)

muzaiten_add_native_test(
    TARGET test_large_track_list_order
    SOURCES test_large_track_list_order.cpp
    LIBS testlib::runtime testlib::domain testlib::ipc testlib::db testlib::scrobble testlib::artwork testlib::core PkgConfig::TAGLIB
    DEPENDS muzaiten-runtime
    TIMEOUT 180
    ENVIRONMENT "MUZAITEN_RUNTIME_BINARY=${MUZAITEN_RUNTIME_SYMLINK};MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_local_catalogue_browse_scale
    SOURCES test_local_catalogue_browse_scale.cpp
    LIBS testlib::runtime testlib::domain testlib::musicdata testlib::core ${MUZAITEN_SQLITE_TARGET}
    NO_CTEST
)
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
muzaiten_require_qt_free(test_artwork_signer "")
file(ARCHIVE_EXTRACT INPUT "${MUZAITEN_MUSICDATA_CONTRACT}"
    DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/musicdata-contract" PATTERNS "vectors/artwork/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MUZAITEN_MUSICDATA_CONTRACT}")
add_test(NAME test_artwork_signer COMMAND test_artwork_signer)
set_tests_properties(test_artwork_signer PROPERTIES
    TIMEOUT 30
    ENVIRONMENT "MUZAITEN_ARTWORK_SIGNER_BIN=$<TARGET_FILE:muzaiten-artwork-signer>;MUZAITEN_ARTWORK_VECTORS=${CMAKE_CURRENT_BINARY_DIR}/musicdata-contract/vectors/artwork"
)

add_executable(test_helper_paths test_helper_paths.cpp)
set_target_properties(test_helper_paths PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF MUZAITEN_QT_FREE TRUE)
target_include_directories(test_helper_paths PRIVATE ../src)
target_link_libraries(test_helper_paths PRIVATE muzaiten_helper_paths muzaiten_artwork_engine pthread)
target_compile_features(test_helper_paths PRIVATE cxx_std_26)
target_compile_options(test_helper_paths PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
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
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
muzaiten_enable_test_pch(test_native_foundation)
muzaiten_require_qt_free(test_native_foundation "")
add_test(NAME test_native_foundation COMMAND test_native_foundation)
set_tests_properties(test_native_foundation PROPERTIES TIMEOUT 60)

muzaiten_add_native_test(
    TARGET test_audit_repairs
    SOURCES test_audit_repairs.cpp
    LIBS testlib::catalogue_search testlib::core muzaiten_native
    TIMEOUT 60
)

muzaiten_add_native_test(
    TARGET test_immediate_radio_and_playlist_cache
    SOURCES test_immediate_radio_and_playlist_cache.cpp
    LIBS testlib::runtime
    DEPENDS muzaiten
    TIMEOUT 60
)

add_subdirectory(p4)

set_tests_properties(test_version test_cli_version test_han_notices test_arch_provider_gate test_arch_packages
    test_gui_launcher test_storage_cli test_runtime_timing test_umber_boot test_umber_control test_front_command
    test_lastfm_build_credentials test_lastfm_build_inputs
    PROPERTIES LABELS publication)

# What a listener would try by hand before a release (make try-out).
set_property(TEST test_evening test_moved_songs test_moved_songs_large test_random_sessions
    test_random_sessions_core test_extension_service_gapless_core test_extension_service_gapless_leases
    test_shared_output_routing test_playlist_queue_save test_radio_stored_ratings
    APPEND PROPERTY LABELS listener)

# Tests that claim the singleton MPRIS bus name in a shared test-session or
# assert real-time GStreamer/PipeWire playback timing windows must not contend
# with sibling CTest jobs.
set_tests_properties(
    test_extension_service_gapless_core
    test_extension_service_gapless_leases
    test_mpris_service
    test_gstreamer_playback
    test_shared_output_routing
    test_extension_leases_reporting
    test_extension_switch_boot-only
    test_extension_switch_boot-mid
    test_extension_switch_boot-paused-zero
    test_queue_autoplay
    test_umber_link
    PROPERTIES RUN_SERIAL TRUE
)

# Sanitizer exclusions (label: no-sanitizer). Only tests incompatible with
# ASan/UBSan runtime mechanics belong here; preserve any existing labels via
# set_property(... APPEND ...).
#
# 1. LD_PRELOAD interposition probes: ASan requires libasan to appear first in
#    the loader's initial library list, so injecting a test interposer via
#    LD_PRELOAD aborts instrumented binaries at startup.
set(_muzaiten_ld_preload_tests
    test_startup_long_queue
    test_extension_switch_exclusive
    test_extension_switch_quit-during-retirement
    test_extension_switch_stall
    test_extension_service_gapless_core
    test_extension_service_gapless_leases
    test_rating_without_inode_flags
)
set_property(TEST ${_muzaiten_ld_preload_tests} APPEND PROPERTY LABELS no-sanitizer)

# 2. /proc/self/io wchar==0 accounting: libsanitizer's IsAccessibleMemoryRange
#    issues internal pipe2+write memory probes counted in /proc/self/io wchar,
#    which trips the zero-write scan assertion in check_file_rating_mirrors.py.
set_property(TEST test_file_rating_mirrors APPEND PROPERTY LABELS no-sanitizer)

# 3. Strict wall-clock latency budget: rankSemantic asserts <100 ms over
#    20,000 x 512d float16 vectors, which exceeds budget under 2-5x ASan
#    instrumentation slowdown.
set_property(TEST test_features_projection APPEND PROPERTY LABELS no-sanitizer)

# Scale explicit CTest timeouts under ASan+UBSan so multi-process integration
# suites keep running instead of timing out under instrumentation overhead.
if(MUZAITEN_SANITIZERS)
    set(MUZAITEN_SANITIZER_TIMEOUT_SCALE 4 CACHE STRING
        "CTest timeout multiplier when MUZAITEN_SANITIZERS=ON")
    function(muzaiten_scale_sanitizer_test_timeouts dir)
        get_property(dir_tests DIRECTORY "${dir}" PROPERTY TESTS)
        foreach(t IN LISTS dir_tests)
            get_property(t_timeout TEST "${t}" DIRECTORY "${dir}" PROPERTY TIMEOUT)
            if(t_timeout)
                math(EXPR scaled_timeout "${t_timeout} * ${MUZAITEN_SANITIZER_TIMEOUT_SCALE}")
                set_property(TEST "${t}" DIRECTORY "${dir}" PROPERTY TIMEOUT "${scaled_timeout}")
            endif()
        endforeach()
        get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
        foreach(sub IN LISTS subdirs)
            muzaiten_scale_sanitizer_test_timeouts("${sub}")
        endforeach()
    endfunction()
    cmake_language(DEFER DIRECTORY "${PROJECT_SOURCE_DIR}"
        CALL muzaiten_scale_sanitizer_test_timeouts "${PROJECT_SOURCE_DIR}")
endif()
