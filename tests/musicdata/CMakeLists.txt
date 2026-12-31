# Build alongside the native test suite with independent link and test dependencies.
add_executable(test_musicdata_codec test_codec.cpp)
set_target_properties(test_musicdata_codec PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_musicdata_codec PRIVATE testlib::musicdata PkgConfig::ZSTD PkgConfig::GLIB)
target_compile_options(test_musicdata_codec PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
add_test(NAME test_musicdata_codec COMMAND test_musicdata_codec)
add_test(NAME test_musicdata_contract_pin
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/check_contract.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/contract.tar.gz" "${PROJECT_SOURCE_DIR}/cmake/music-data.pin"
            "${PROJECT_SOURCE_DIR}/cmake/music-data-profile.json"
            "${PROJECT_SOURCE_DIR}/tools/musicdata_schema.py"
            "${MUZAITEN_MUSICDATA_SCHEMA}" "${MUZAITEN_MUSICDATA_SEMANTICS}")
add_test(NAME test_musicdata_contract_pin_drift
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/check_contract_drift.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/check_contract.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/contract.tar.gz" "${PROJECT_SOURCE_DIR}/cmake/music-data.pin"
            "${PROJECT_SOURCE_DIR}/cmake/music-data-profile.json"
            "${PROJECT_SOURCE_DIR}/tools/musicdata_schema.py"
            "${MUZAITEN_MUSICDATA_SCHEMA}" "${MUZAITEN_MUSICDATA_SEMANTICS}")
add_test(NAME test_musicdata_vectors
    COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/check_vectors.py"
            "$<TARGET_FILE:test_musicdata_codec>" "${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_musicdata_structure
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/check_structure.py"
            "$<TARGET_FILE:test_musicdata_codec>" "${MUZAITEN_MUSICDATA_CONTRACT}"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/vectors")
add_test(NAME test_musicdata_reader
    COMMAND "${Python3_EXECUTABLE}" -BE "${CMAKE_CURRENT_SOURCE_DIR}/check_reader.py"
            "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>"
            "${MUZAITEN_MUSICDATA_CONTRACT}")

add_executable(test_musicdata_large_history test_large_history.cpp)
set_target_properties(test_musicdata_large_history PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_musicdata_large_history PRIVATE testlib::musicdata PkgConfig::GLIB)
target_compile_options(test_musicdata_large_history PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
add_test(NAME test_musicdata_large_history COMMAND test_musicdata_large_history)

add_executable(test_musicdata_transform_control test_transform_control.cpp)
set_target_properties(test_musicdata_transform_control PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_musicdata_transform_control PRIVATE testlib::musicdata PkgConfig::GLIB)
target_compile_options(test_musicdata_transform_control PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
add_test(NAME test_musicdata_transforms
    COMMAND "${Python3_EXECUTABLE}" -BE "${CMAKE_CURRENT_SOURCE_DIR}/check_transforms.py"
            "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>"
            "${MUZAITEN_MUSICDATA_CONTRACT}" "$<TARGET_FILE:test_musicdata_transform_control>")

add_executable(test_musicdata_transform_publish test_transform_publish.cpp)
set_target_properties(test_musicdata_transform_publish PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_musicdata_transform_publish PRIVATE testlib::musicdata PkgConfig::GLIB)
target_compile_options(test_musicdata_transform_publish PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
add_test(NAME test_musicdata_transform_publish COMMAND test_musicdata_transform_publish)

add_executable(test_musicdata_adapter_control test_adapter_control.cpp)
set_target_properties(test_musicdata_adapter_control PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_musicdata_adapter_control PRIVATE testlib::musicdata_adapter)
target_compile_options(test_musicdata_adapter_control PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
add_test(NAME test_musicdata_adapter
    COMMAND "${Python3_EXECUTABLE}" -BE "${CMAKE_CURRENT_SOURCE_DIR}/check_adapter.py"
            "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>"
            "$<TARGET_FILE:test_musicdata_adapter_control>" "${MUZAITEN_MUSICDATA_CONTRACT}")

add_test(NAME test_musicdata_adapter_views
    COMMAND "${Python3_EXECUTABLE}" -BE "${CMAKE_CURRENT_SOURCE_DIR}/check_adapter_views.py"
            "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>" "${MUZAITEN_MUSICDATA_CONTRACT}")

add_test(NAME test_musicdata_adapter_library_views
    COMMAND "${Python3_EXECUTABLE}" -BE "${CMAKE_CURRENT_SOURCE_DIR}/check_adapter_library_views.py"
            "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>" "${MUZAITEN_MUSICDATA_CONTRACT}"
            "$<TARGET_FILE:test_musicdata_adapter_control>")

add_test(NAME test_musicdata_adapter_write
    COMMAND "${Python3_EXECUTABLE}" -BE "${CMAKE_CURRENT_SOURCE_DIR}/check_adapter_write.py"
            "$<TARGET_FILE:mdm-conform>" "$<TARGET_FILE:test_musicdata_codec>"
            "$<TARGET_FILE:test_musicdata_adapter_control>")

add_executable(test_musicdata_link_fallback test_link_fallback.cpp)
set_target_properties(test_musicdata_link_fallback PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(test_musicdata_link_fallback PRIVATE testlib::musicdata PkgConfig::GLIB)
target_compile_options(test_musicdata_link_fallback PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
add_test(NAME test_musicdata_link_fallback COMMAND test_musicdata_link_fallback)

set_tests_properties(test_musicdata_reader test_musicdata_contract_pin PROPERTIES LABELS publication)

# RLIMIT_AS caps conflict with ASan virtual shadow memory reservation.
set_property(TEST test_musicdata_structure test_musicdata_reader APPEND PROPERTY LABELS no-sanitizer)
