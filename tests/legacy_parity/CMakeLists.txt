add_executable(legacy_parity_fixture legacy_adapter.cpp)
target_link_libraries(legacy_parity_fixture PRIVATE
    muzaiten_app muzaiten_ui_app muzaiten_test_offscreen PkgConfig::TAGLIB Qt6::Test)
target_compile_features(legacy_parity_fixture PRIVATE cxx_std_26)

add_test(NAME test_legacy_parity
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/check.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/expected.json" "$<TARGET_FILE:legacy_parity_fixture>" --negative-controls)
set_tests_properties(test_legacy_parity PROPERTIES TIMEOUT 90)
