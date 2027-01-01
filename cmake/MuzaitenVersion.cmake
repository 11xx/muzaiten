find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../tools/version.py" --json
    RESULT_VARIABLE version_result
    OUTPUT_VARIABLE version_json
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT version_result EQUAL 0)
    message(FATAL_ERROR "Could not determine the application version")
endif()
# A package built from an archive has no Git history to read a version from.
set(MUZAITEN_PACKAGE_VERSION "" CACHE STRING "Version to report when the source tree has no Git metadata")
string(JSON MUZAITEN_PROJECT_VERSION GET "${version_json}" project_version)
string(JSON MUZAITEN_VERSION GET "${version_json}" version)
if(MUZAITEN_VERSION STREQUAL "0.0.0+unknown" AND MUZAITEN_PACKAGE_VERSION)
    if(NOT MUZAITEN_PACKAGE_VERSION MATCHES "^[0-9]+(\\.[0-9]+)*")
        message(FATAL_ERROR "MUZAITEN_PACKAGE_VERSION='${MUZAITEN_PACKAGE_VERSION}' does not start with a release number")
    endif()
    set(MUZAITEN_PROJECT_VERSION "${CMAKE_MATCH_0}")
    set(MUZAITEN_VERSION "${MUZAITEN_PACKAGE_VERSION}")
endif()
