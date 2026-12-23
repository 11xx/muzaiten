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
set(muzaiten_test_musicdata_members muzaiten_musicdata muzaiten_musicdata_adapter)
set(muzaiten_test_domain_members muzaiten_helper_paths muzaiten_native muzaiten_core_native muzaiten_fs muzaiten_core muzaiten_store_paths muzaiten_domain)
set(muzaiten_test_credentials_members muzaiten_lastfm_credentials)
set(muzaiten_test_core_members ${test_archives})
list(REMOVE_ITEM muzaiten_test_core_members
    ${muzaiten_test_musicdata_members}
    ${muzaiten_test_domain_members}
    ${muzaiten_test_credentials_members}
)

foreach(image IN ITEMS
    muzaiten_test_musicdata
    muzaiten_test_domain
    muzaiten_test_credentials
    muzaiten_test_core)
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

foreach(image IN ITEMS
    muzaiten_test_musicdata
    muzaiten_test_domain
    muzaiten_test_credentials
    muzaiten_test_core)
    muzaiten_require_qt_free(${image} "")
endforeach()

# Opt-in legacy Qt test support. Shared test images stay Qt-free so native
# C++26 tests link zero libQt6 libraries; legacy QTest / QCoreApplication
# executables receive the bridge and offscreen platform setup explicitly or via
# the legacy Qt test hook below.
add_library(muzaiten_test_qt_bridge OBJECT
    "${PROJECT_SOURCE_DIR}/tests/QtEventLoopBridge.cpp"
)
set_target_properties(muzaiten_test_qt_bridge PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
)
target_include_directories(muzaiten_test_qt_bridge PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/tests"
)
target_link_libraries(muzaiten_test_qt_bridge PUBLIC Qt6::Core)
target_compile_features(muzaiten_test_qt_bridge PRIVATE cxx_std_26)

add_library(muzaiten_test_offscreen OBJECT
    "${PROJECT_SOURCE_DIR}/tests/TestOffscreenPlatform.cpp"
)
set_target_properties(muzaiten_test_offscreen PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
)
target_link_libraries(muzaiten_test_offscreen PUBLIC Qt6::Core)
target_compile_features(muzaiten_test_offscreen PRIVATE cxx_std_26)

add_library(muzaiten_test_qt_support INTERFACE)
target_link_libraries(muzaiten_test_qt_support INTERFACE
    muzaiten_test_qt_bridge
    muzaiten_test_offscreen
    Qt6::Core
    Qt6::Test
)

function(_muzaiten_attach_qt_test_bridge_dir dir)
    get_property(dir_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(t IN LISTS dir_targets)
        get_target_property(t_type "${t}" TYPE)
        if(NOT t_type STREQUAL "EXECUTABLE")
            continue()
        endif()
        get_target_property(t_qt_free "${t}" MUZAITEN_QT_FREE)
        if(t_qt_free)
            continue()
        endif()
        get_target_property(t_links "${t}" LINK_LIBRARIES)
        if(NOT t_links)
            continue()
        endif()
        if("muzaiten_test_qt_bridge" IN_LIST t_links OR "muzaiten_test_qt_support" IN_LIST t_links)
            continue()
        endif()

        set(_uses_qt FALSE)
        set(_has_native_loop FALSE)
        foreach(dep IN LISTS t_links)
            if(dep MATCHES "^Qt6::"
               OR dep STREQUAL "muzaiten_p4_harness"
               OR dep STREQUAL "muzaiten_test_offscreen")
                set(_uses_qt TRUE)
            endif()
            if(dep STREQUAL "muzaiten_native"
               OR dep STREQUAL "muzaiten_p4_harness"
               OR (dep MATCHES "^testlib::"
                   AND NOT dep STREQUAL "testlib::musicdata"
                   AND NOT dep STREQUAL "testlib::musicdata_adapter"
                   AND NOT dep STREQUAL "testlib::lastfm_credentials"))
                set(_has_native_loop TRUE)
            endif()
        endforeach()
        if(_uses_qt AND _has_native_loop)
            target_link_libraries("${t}" PRIVATE muzaiten_test_qt_bridge)
        endif()
    endforeach()

    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(sub IN LISTS subdirs)
        _muzaiten_attach_qt_test_bridge_dir("${sub}")
    endforeach()
endfunction()
cmake_language(DEFER DIRECTORY "${PROJECT_SOURCE_DIR}" CALL _muzaiten_attach_qt_test_bridge_dir "${PROJECT_SOURCE_DIR}")
