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
target_compile_options(legacy_parity_fixture PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    ${MUZAITEN_TEST_CXX_OPT_FLAGS}
)
muzaiten_enable_test_pch(legacy_parity_fixture)
muzaiten_require_qt_free(legacy_parity_fixture "")
