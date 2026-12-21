# Tests import the compile interface of the production library they exercise.
# Each shared image contains the actual production objects, including AUTOMOC
# output and objects built with target-specific floating-point options.
get_property(project_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
set(test_archives "")
foreach(target IN LISTS project_targets)
    get_target_property(kind ${target} TYPE)
    if(kind STREQUAL "STATIC_LIBRARY")
        # Pure-C Umber frontend archives are linked only by muzaiten-umber.
        if(target STREQUAL "muzaiten_p6"
           OR target STREQUAL "muzaiten_ushpar"
           OR target MATCHES "^muzaiten_vendored_")
            continue()
        endif()
        list(APPEND test_archives ${target})
    endif()
endforeach()

# Short-lived codec and storage callers only load their own dependencies.
# The build-input test also rebuilds its credential caller in isolation.
# Historical Qt Widgets UI archives sit in their own shared image so headless
# tests linking muzaiten_test_core never load Qt Widgets, Gui, or Multimedia.
set(muzaiten_test_musicdata_members muzaiten_musicdata muzaiten_musicdata_adapter)
set(muzaiten_test_domain_members muzaiten_helper_paths muzaiten_core muzaiten_store_paths muzaiten_domain)
set(muzaiten_test_credentials_members muzaiten_lastfm_credentials)
set(muzaiten_test_ui_members
    muzaiten_ui_support
    muzaiten_ui_search
    muzaiten_ui_tables
    muzaiten_ui_library
    muzaiten_ui_scrobble
    muzaiten_ui_dialogs
    muzaiten_ui_app
    muzaiten_app
)
set(muzaiten_test_core_members ${test_archives})
list(REMOVE_ITEM muzaiten_test_core_members
    ${muzaiten_test_musicdata_members}
    ${muzaiten_test_domain_members}
    ${muzaiten_test_credentials_members}
    ${muzaiten_test_ui_members}
)

foreach(image IN ITEMS
    muzaiten_test_musicdata
    muzaiten_test_domain
    muzaiten_test_credentials
    muzaiten_test_core
    muzaiten_test_ui)
    add_library(${image} SHARED)
    set_target_properties(${image} PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF
        LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")
    foreach(archive IN LISTS ${image}_members)
        set(test_image_${archive} ${image})
        target_sources(${image} PRIVATE "$<TARGET_OBJECTS:${archive}>")
        string(REGEX REPLACE "^muzaiten_" "" component "${archive}")
        add_library(muzaiten_test_link_${component} INTERFACE)
        add_library(testlib::${component} ALIAS muzaiten_test_link_${component})
        target_link_libraries(muzaiten_test_link_${component} INTERFACE
            "$<COMPILE_ONLY:${archive}>" ${image})
    endforeach()
endforeach()

# Link edges between images and external dependencies follow the same archives.
# LINK_ONLY keeps each test's compile flags scoped to its selected components.
foreach(archive IN LISTS test_archives)
    set(image ${test_image_${archive}})
    get_target_property(dependencies ${archive} LINK_LIBRARIES)
    if(dependencies)
        foreach(dependency IN LISTS dependencies)
            if(dependency IN_LIST test_archives)
                set(dependency ${test_image_${dependency}})
            endif()
            if(NOT dependency STREQUAL image)
                target_link_libraries(${image} PUBLIC "$<LINK_ONLY:${dependency}>")
            endif()
        endforeach()
    endif()
endforeach()

muzaiten_require_headless(muzaiten_test_core "")
