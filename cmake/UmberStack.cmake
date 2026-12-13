# Vendored or system gishur, umber, and umber-shell targets for muzaiten-umber.
#
# By default (MUZAITEN_USE_SYSTEM_UMBER_STACK=OFF), muzaiten builds gishur,
# umber, and umber-shell directly from third_party/ as static C11 targets with
# no external pkg-config lookups under ~/.local. Set
# -DMUZAITEN_USE_SYSTEM_UMBER_STACK=ON to link against externally installed
# libraries via pkg-config for live engine iteration.

option(MUZAITEN_USE_SYSTEM_UMBER_STACK
    "Use externally installed gishur, umber, and umber-shell via pkg-config instead of third_party/"
    OFF
)

function(muzaiten_read_vendored_component_version component_dir out_var)
    set(_version_file "${component_dir}/VERSION")
    set(_source_file "${component_dir}/SOURCE")
    if(NOT EXISTS "${_version_file}")
        message(FATAL_ERROR "Missing vendored version file: ${_version_file}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_version_file}")
    file(READ "${_version_file}" _version_raw)
    string(STRIP "${_version_raw}" _version)

    set(_short_commit "")
    if(EXISTS "${_source_file}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_source_file}")
        file(READ "${_source_file}" _source_raw)
        if(_source_raw MATCHES "commit ([0-9a-fA-F]+)")
            string(SUBSTRING "${CMAKE_MATCH_1}" 0 12 _short_sha)
            set(_short_commit "+${_short_sha}")
        endif()
    endif()
    set(${out_var} "vendored-${_version}${_short_commit}" PARENT_SCOPE)
endfunction()

function(muzaiten_configure_vendored_c_target target)
    set_target_properties(${target} PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_compile_options(${target} PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers>
    )
endfunction()

pkg_check_modules(USH_JSON_C QUIET IMPORTED_TARGET json-c)
if(MUZAITEN_USE_SYSTEM_UMBER_STACK)
    if(DEFINED ENV{HOME} AND EXISTS "$ENV{HOME}/.local/lib/pkgconfig")
        if(DEFINED ENV{PKG_CONFIG_PATH} AND NOT "$ENV{PKG_CONFIG_PATH}" STREQUAL "")
            set(ENV{PKG_CONFIG_PATH} "$ENV{HOME}/.local/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
        else()
            set(ENV{PKG_CONFIG_PATH} "$ENV{HOME}/.local/lib/pkgconfig")
        endif()
    endif()

    pkg_check_modules(GISHUR REQUIRED IMPORTED_TARGET gishur)
    pkg_check_modules(UMBER REQUIRED IMPORTED_TARGET umber)
    pkg_check_modules(UMBER_SHELL_HOST REQUIRED IMPORTED_TARGET umber-shell-host)
    pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
    pkg_check_modules(FREETYPE2 REQUIRED IMPORTED_TARGET freetype2)
    pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)
    pkg_check_modules(SYSTEMD IMPORTED_TARGET libsystemd)
    pkg_check_modules(FONTCONFIG IMPORTED_TARGET fontconfig)
    if(NOT JXL_FOUND)
        pkg_check_modules(JXL REQUIRED IMPORTED_TARGET libjxl)
    endif()
    pkg_check_modules(JXL_THREADS REQUIRED IMPORTED_TARGET libjxl_threads)

    add_library(muzaiten_gishur INTERFACE)
    target_link_libraries(muzaiten_gishur INTERFACE PkgConfig::GISHUR)
    add_library(muzaiten::gishur ALIAS muzaiten_gishur)

    add_library(muzaiten_umber INTERFACE)
    target_link_libraries(muzaiten_umber INTERFACE PkgConfig::UMBER)
    add_library(muzaiten::umber ALIAS muzaiten_umber)

    add_library(muzaiten_umber_shell_host INTERFACE)
    target_link_libraries(muzaiten_umber_shell_host INTERFACE PkgConfig::UMBER_SHELL_HOST)
    if(USH_JSON_C_FOUND)
        target_link_libraries(muzaiten_umber_shell_host INTERFACE PkgConfig::USH_JSON_C)
    endif()
    add_library(muzaiten::umber_shell_host ALIAS muzaiten_umber_shell_host)

    if(MUZAITEN_UMBER_DEV_TOOLS)
        find_library(UMBER_STUDIO_LIB NAMES umber_studio
            HINTS "${UMBER_LIBDIR}" "$ENV{HOME}/.local/lib" REQUIRED)
        find_library(UMBER_INSPECTOR_LIB NAMES umber_inspector
            HINTS "${UMBER_LIBDIR}" "$ENV{HOME}/.local/lib" REQUIRED)
        find_library(UMBER_AUTOPSY_LIB NAMES umber_autopsy
            HINTS "${UMBER_LIBDIR}" "$ENV{HOME}/.local/lib" REQUIRED)

        add_library(muzaiten_umber_dev_tools INTERFACE)
        target_link_libraries(muzaiten_umber_dev_tools INTERFACE
            ${UMBER_STUDIO_LIB}
            ${UMBER_INSPECTOR_LIB}
            ${UMBER_AUTOPSY_LIB}
        )
        add_library(muzaiten::umber_dev_tools ALIAS muzaiten_umber_dev_tools)
    endif()

    message(STATUS "Muzaiten Umber stack: system (gishur ${GISHUR_VERSION}, umber ${UMBER_VERSION}, umber-shell-host ${UMBER_SHELL_HOST_VERSION})")
else()
    # System libraries required by the vendored Umber stack (never modifies PKG_CONFIG_PATH).
    pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
    pkg_check_modules(FREETYPE2 REQUIRED IMPORTED_TARGET freetype2)
    pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)
    pkg_check_modules(SYSTEMD IMPORTED_TARGET libsystemd)
    pkg_check_modules(FONTCONFIG IMPORTED_TARGET fontconfig)
    if(NOT JXL_FOUND)
        pkg_check_modules(JXL REQUIRED IMPORTED_TARGET libjxl)
    endif()
    pkg_check_modules(JXL_THREADS REQUIRED IMPORTED_TARGET libjxl_threads)

    # Vulkan headers only: Umber loads libvulkan.so.1 dynamically via dlopen.
    pkg_check_modules(UMBER_VULKAN vulkan)
    if(UMBER_VULKAN_FOUND)
        set(MUZAITEN_VULKAN_INCLUDE_DIRS ${UMBER_VULKAN_INCLUDE_DIRS})
    else()
        find_path(MUZAITEN_VULKAN_INCLUDE_DIR vulkan/vulkan.h REQUIRED)
        set(MUZAITEN_VULKAN_INCLUDE_DIRS "${MUZAITEN_VULKAN_INCLUDE_DIR}")
    endif()

    set(_gishur_dir "${CMAKE_SOURCE_DIR}/third_party/gishur")
    set(_umber_dir "${CMAKE_SOURCE_DIR}/third_party/umber")
    set(_ush_dir "${CMAKE_SOURCE_DIR}/third_party/umber-shell")

    muzaiten_read_vendored_component_version("${_gishur_dir}" GISHUR_VERSION)
    muzaiten_read_vendored_component_version("${_umber_dir}" UMBER_VERSION)
    muzaiten_read_vendored_component_version("${_ush_dir}" UMBER_SHELL_HOST_VERSION)

    # 1. Vendored gishur static library.
    add_library(muzaiten_vendored_gishur STATIC
        "${_gishur_dir}/suhush/suhush.c"
        "${_gishur_dir}/src/gishur.c"
        "${_gishur_dir}/src/gishur_cache.c"
        "${_gishur_dir}/src/gishur_hit.c"
        "${_gishur_dir}/src/gishur_solve.c"
        "${_gishur_dir}/src/gishur_tracks.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_gishur)
    target_include_directories(muzaiten_vendored_gishur
        PUBLIC "${_gishur_dir}/include"
        PRIVATE "${_gishur_dir}"
    )
    target_compile_definitions(muzaiten_vendored_gishur PRIVATE
        GISHUR_BASE_PREFIX=gishur_base_
    )
    target_compile_options(muzaiten_vendored_gishur PRIVATE
        $<$<C_COMPILER_ID:GNU,Clang>:-ffp-contract=off>
    )
    add_library(muzaiten::gishur ALIAS muzaiten_vendored_gishur)

    # Stage Umber extension headers into build/generated/umber-include/umber/ so
    # consumers resolve <umber/*.h> without mutating third_party/umber/.
    set(_umber_staged_root "${CMAKE_BINARY_DIR}/generated/umber-include")
    set(_umber_staged_headers
        "extensions/cpu/cpu.h:cpu.h"
        "extensions/gate/gate.h:gate.h"
        "extensions/material_ref/material_ref.h:material_ref.h"
        "extensions/inspector/inspector.h:inspector.h"
        "extensions/autopsy/autopsy.h:autopsy.h"
        "extensions/studio/studio.h:studio.h"
        "extensions/studio/studio_pins.h:studio_pins.h"
        "extensions/studio/studio_isolate.h:studio_isolate.h"
        "extensions/studio/studio_thumb.h:studio_thumb.h"
        "extensions/studio/studio_questions.h:studio_questions.h"
        "extensions/studio/studio_sdl.h:studio_sdl.h"
    )
    foreach(_hdr_spec IN LISTS _umber_staged_headers)
        string(REPLACE ":" ";" _hdr_parts "${_hdr_spec}")
        list(GET _hdr_parts 0 _hdr_src)
        list(GET _hdr_parts 1 _hdr_dst)
        configure_file(
            "${_umber_dir}/${_hdr_src}"
            "${_umber_staged_root}/umber/${_hdr_dst}"
            COPYONLY
        )
    endforeach()

    # 2. Vendored umber core and extensions.
    add_library(muzaiten_vendored_umber STATIC
        "${_umber_dir}/src/umber_base.c"
        "${_umber_dir}/src/umber_uax29.c"
        "${_umber_dir}/src/core.c"
        "${_umber_dir}/src/lens_plan.c"
        "${_umber_dir}/src/text.c"
        "${_umber_dir}/src/vulkan.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_umber)
    target_include_directories(muzaiten_vendored_umber
        PUBLIC
            "${_umber_dir}/include"
            "${_umber_staged_root}"
            ${MUZAITEN_VULKAN_INCLUDE_DIRS}
        PRIVATE "${_umber_dir}/src"
    )
    target_link_libraries(muzaiten_vendored_umber PUBLIC
        PkgConfig::FREETYPE2
        PkgConfig::HARFBUZZ
        m
        pthread
        ${CMAKE_DL_LIBS}
    )
    add_library(muzaiten::umber ALIAS muzaiten_vendored_umber)

    add_library(muzaiten_vendored_umber_cpu STATIC
        "${_umber_dir}/extensions/cpu/cpu.c"
        "${_umber_dir}/extensions/cpu/cpu_text.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_umber_cpu)
    target_include_directories(muzaiten_vendored_umber_cpu PRIVATE "${_umber_dir}/extensions/cpu")
    target_link_libraries(muzaiten_vendored_umber_cpu PUBLIC muzaiten_vendored_umber)

    add_library(muzaiten_vendored_umber_material_ref STATIC
        "${_umber_dir}/extensions/material_ref/material_ref.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_umber_material_ref)
    target_include_directories(muzaiten_vendored_umber_material_ref PRIVATE "${_umber_dir}/extensions/material_ref")
    target_link_libraries(muzaiten_vendored_umber_material_ref PUBLIC muzaiten_vendored_umber)

    add_library(muzaiten_vendored_umber_gate STATIC
        "${_umber_dir}/extensions/gate/gate.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_umber_gate)
    target_include_directories(muzaiten_vendored_umber_gate PRIVATE
        "${_umber_dir}/extensions/gate"
        "${_umber_dir}/extensions/material_ref"
    )
    target_link_libraries(muzaiten_vendored_umber_gate PUBLIC
        muzaiten_vendored_umber_material_ref
        muzaiten_vendored_umber
    )

    if(MUZAITEN_UMBER_DEV_TOOLS)
        add_library(muzaiten_vendored_umber_inspector STATIC
            "${_umber_dir}/extensions/inspector/inspector.c"
        )
        muzaiten_configure_vendored_c_target(muzaiten_vendored_umber_inspector)
        target_include_directories(muzaiten_vendored_umber_inspector PRIVATE "${_umber_dir}/extensions/inspector")
        target_link_libraries(muzaiten_vendored_umber_inspector PUBLIC muzaiten_vendored_umber)

        add_library(muzaiten_vendored_umber_autopsy STATIC
            "${_umber_dir}/extensions/autopsy/autopsy.c"
        )
        muzaiten_configure_vendored_c_target(muzaiten_vendored_umber_autopsy)
        target_include_directories(muzaiten_vendored_umber_autopsy PRIVATE "${_umber_dir}/extensions/autopsy")
        target_link_libraries(muzaiten_vendored_umber_autopsy PUBLIC muzaiten_vendored_umber)

        add_library(muzaiten_vendored_umber_studio STATIC
            "${_umber_dir}/extensions/studio/studio_core.c"
            "${_umber_dir}/extensions/studio/studio_panel.c"
            "${_umber_dir}/extensions/studio/studio_input.c"
            "${_umber_dir}/extensions/studio/studio_pins.c"
            "${_umber_dir}/extensions/studio/studio_isolate.c"
            "${_umber_dir}/extensions/studio/studio_thumb.c"
            "${_umber_dir}/extensions/studio/studio_questions.c"
        )
        muzaiten_configure_vendored_c_target(muzaiten_vendored_umber_studio)
        target_include_directories(muzaiten_vendored_umber_studio PRIVATE
            "${_umber_dir}/extensions/studio"
            "${_umber_dir}/extensions/inspector"
            "${_umber_dir}/extensions/autopsy"
        )
        target_link_libraries(muzaiten_vendored_umber_studio PUBLIC
            muzaiten_vendored_umber_inspector
            muzaiten_vendored_umber_autopsy
            muzaiten_vendored_umber
        )

        add_library(muzaiten_umber_dev_tools INTERFACE)
        target_link_libraries(muzaiten_umber_dev_tools INTERFACE
            muzaiten_vendored_umber_studio
            muzaiten_vendored_umber_inspector
            muzaiten_vendored_umber_autopsy
        )
        add_library(muzaiten::umber_dev_tools ALIAS muzaiten_umber_dev_tools)
    endif()

    # 3. Vendored umber-shell static libraries (controls, plat, media, dsl, host).
    add_library(muzaiten_vendored_ush_controls STATIC
        "${_ush_dir}/src/controls/ush_text_input.c"
        "${_ush_dir}/src/controls/ush_password.c"
        "${_ush_dir}/src/controls/ush_scroll.c"
        "${_ush_dir}/src/controls/ush_selection.c"
        "${_ush_dir}/src/controls/ush_table_columns.c"
        "${_ush_dir}/src/controls/ush_forms.c"
        "${_ush_dir}/src/controls/ush_marquee.c"
        "${_ush_dir}/src/controls/ush_overlay.c"
        "${_ush_dir}/src/controls/ush_tooltip.c"
        "${_ush_dir}/src/controls/ush_toast.c"
        "${_ush_dir}/src/controls/ush_focus.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_ush_controls)
    target_include_directories(muzaiten_vendored_ush_controls
        PUBLIC "${_ush_dir}/include"
        PRIVATE "${_ush_dir}/src/controls"
    )
    target_link_libraries(muzaiten_vendored_ush_controls PUBLIC
        muzaiten_vendored_umber
        muzaiten_vendored_gishur
        m
        pthread
    )

    pkg_check_modules(USH_ATSPI QUIET atspi-2)
    add_library(muzaiten_vendored_ush_plat STATIC
        "${_ush_dir}/src/plat/ush_sha256.c"
        "${_ush_dir}/src/plat/ush_xdg.c"
        "${_ush_dir}/src/plat/ush_state_file.c"
        "${_ush_dir}/src/plat/ush_atspi.c"
        "${_ush_dir}/src/plat/ush_protocol.c"
        "${_ush_dir}/src/plat/ush_portal.c"
        "${_ush_dir}/src/plat/ush_tray.c"
        "${_ush_dir}/src/plat/ush_fonts.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_ush_plat)
    target_include_directories(muzaiten_vendored_ush_plat
        PUBLIC "${_ush_dir}/include"
        PRIVATE "${_ush_dir}/src/plat"
    )
    target_compile_definitions(muzaiten_vendored_ush_plat PRIVATE
        USH_HAVE_FONTCONFIG=$<BOOL:${FONTCONFIG_FOUND}>
        USH_HAVE_SDBUS=$<BOOL:${SYSTEMD_FOUND}>
        USH_HAVE_ATSPI=$<BOOL:${USH_ATSPI_FOUND}>
        USH_HAVE_JSON_C=$<BOOL:${USH_JSON_C_FOUND}>
    )
    target_link_libraries(muzaiten_vendored_ush_plat PUBLIC
        muzaiten_vendored_umber
        PkgConfig::FREETYPE2
        m
        pthread
        ${CMAKE_DL_LIBS}
    )
    if(USH_ATSPI_FOUND)
        target_include_directories(muzaiten_vendored_ush_plat SYSTEM PRIVATE ${USH_ATSPI_INCLUDE_DIRS})
    endif()
    if(USH_JSON_C_FOUND)
        target_link_libraries(muzaiten_vendored_ush_plat PUBLIC PkgConfig::USH_JSON_C)
    endif()
    if(FONTCONFIG_FOUND)
        target_link_libraries(muzaiten_vendored_ush_plat PUBLIC PkgConfig::FONTCONFIG)
    endif()
    if(SYSTEMD_FOUND)
        target_link_libraries(muzaiten_vendored_ush_plat PUBLIC PkgConfig::SYSTEMD)
    endif()

    add_library(muzaiten_vendored_ush_media STATIC
        "${_ush_dir}/src/media/ush_image_decode.c"
        "${_ush_dir}/src/media/ush_image_bmp_gif.c"
        "${_ush_dir}/src/media/ush_image_resample.c"
        "${_ush_dir}/src/media/ush_cover_cache.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_ush_media)
    target_include_directories(muzaiten_vendored_ush_media
        PUBLIC "${_ush_dir}/include"
        PRIVATE "${_ush_dir}/src/media"
    )
    target_compile_definitions(muzaiten_vendored_ush_media PRIVATE
        USH_HAVE_WEBP=$<BOOL:${WEBP_FOUND}>
        USH_HAVE_JXL=$<BOOL:${JXL_FOUND}>
    )
    target_link_libraries(muzaiten_vendored_ush_media PUBLIC
        muzaiten_vendored_umber
        PNG::PNG
        JPEG::JPEG
        m
        pthread
        ${CMAKE_DL_LIBS}
    )
    if(WEBP_FOUND)
        target_link_libraries(muzaiten_vendored_ush_media PUBLIC PkgConfig::WEBP)
    endif()
    if(JXL_FOUND)
        target_include_directories(muzaiten_vendored_ush_media PRIVATE ${JXL_INCLUDE_DIRS})
        target_compile_definitions(muzaiten_vendored_ush_media PRIVATE
            USH_JXL_SONAME="${MUZAITEN_JXL_SONAME}"
        )
    endif()

    add_library(muzaiten_vendored_ush_dsl STATIC
        "${_ush_dir}/src/dsl/ush_dsl_color.c"
        "${_ush_dir}/src/dsl/ush_dsl.c"
        "${_ush_dir}/src/dsl/ush_dsl_format.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_ush_dsl)
    target_include_directories(muzaiten_vendored_ush_dsl
        PUBLIC "${_ush_dir}/include"
        PRIVATE "${_ush_dir}/src/dsl"
    )
    target_link_libraries(muzaiten_vendored_ush_dsl PUBLIC m)

    add_library(muzaiten_vendored_ush_host STATIC
        "${_ush_dir}/src/host/ush_host.c"
        "${_ush_dir}/src/host/ush_desktop.c"
        "${_ush_dir}/src/host/ush_render_thread.c"
        "${_ush_dir}/src/host/ush_events.c"
        "${_ush_dir}/src/host/ush_see_through.c"
        "${_ush_dir}/src/host/ush_studio_window.c"
    )
    muzaiten_configure_vendored_c_target(muzaiten_vendored_ush_host)
    target_include_directories(muzaiten_vendored_ush_host
        PUBLIC "${_ush_dir}/include"
        PRIVATE "${_ush_dir}/src/host"
    )
    target_link_libraries(muzaiten_vendored_ush_host PUBLIC
        muzaiten_vendored_ush_controls
        muzaiten_vendored_ush_plat
        muzaiten_vendored_ush_media
        muzaiten_vendored_ush_dsl
        muzaiten_vendored_umber_cpu
        muzaiten_vendored_umber_gate
        muzaiten_vendored_umber_material_ref
        muzaiten_vendored_umber
        muzaiten_vendored_gishur
        PkgConfig::SDL3
        PNG::PNG
        m
        pthread
        ${CMAKE_DL_LIBS}
    )
    add_library(muzaiten::umber_shell_host ALIAS muzaiten_vendored_ush_host)

    message(STATUS "Muzaiten Umber stack: vendored (gishur ${GISHUR_VERSION}, umber ${UMBER_VERSION}, umber-shell ${UMBER_SHELL_HOST_VERSION})")
endif()
