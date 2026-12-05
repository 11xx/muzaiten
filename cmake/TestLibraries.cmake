# Each test imports the compile interface of the production library it exercises.
# The shared image contains the actual production objects, including AUTOMOC
# output and objects built with target-specific floating-point options.
add_library(muzaiten_test_core SHARED)
add_library(muzaiten_test_credentials SHARED)
set_target_properties(muzaiten_test_core muzaiten_test_credentials PROPERTIES
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF
    LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")

get_property(project_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
set(test_archives "")
foreach(target IN LISTS project_targets)
    get_target_property(kind ${target} TYPE)
    if(kind STREQUAL "STATIC_LIBRARY")
        list(APPEND test_archives ${target})
    endif()
endforeach()

foreach(archive IN LISTS test_archives)
    set(image muzaiten_test_core)
    if(archive STREQUAL "muzaiten_lastfm_credentials")
        # The build-input test configures and rebuilds this tiny caller in isolation.
        set(image muzaiten_test_credentials)
    endif()
    target_sources(${image} PRIVATE "$<TARGET_OBJECTS:${archive}>")
    string(REGEX REPLACE "^muzaiten_" "" component "${archive}")
    add_library(muzaiten_test_link_${component} INTERFACE)
    add_library(testlib::${component} ALIAS muzaiten_test_link_${component})
    target_link_libraries(muzaiten_test_link_${component} INTERFACE
        "$<COMPILE_ONLY:${archive}>" ${image})

    # External libraries satisfy both the image and direct calls in test code.
    # Only the selected archive's compile definitions propagate to each test.
    get_target_property(dependencies ${archive} LINK_LIBRARIES)
    if(dependencies)
        foreach(dependency IN LISTS dependencies)
            if(NOT dependency IN_LIST test_archives)
                target_link_libraries(${image} PUBLIC "$<LINK_ONLY:${dependency}>")
            endif()
        endforeach()
    endif()
endforeach()
target_link_libraries(muzaiten_test_core PRIVATE muzaiten_test_credentials)
