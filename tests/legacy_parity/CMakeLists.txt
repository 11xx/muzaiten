add_executable(legacy_parity_fixture legacy_adapter.cpp)
set_target_properties(legacy_parity_fixture PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
target_include_directories(legacy_parity_fixture PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_link_libraries(legacy_parity_fixture PRIVATE
    testlib::runtime
    muzaiten_native_test
    PkgConfig::TAGLIB
)
target_compile_features(legacy_parity_fixture PRIVATE cxx_std_26)
muzaiten_require_qt_free(legacy_parity_fixture "")

add_test(NAME test_legacy_parity
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/check.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/expected.json" "$<TARGET_FILE:legacy_parity_fixture>")
set_tests_properties(test_legacy_parity PROPERTIES TIMEOUT 90)
