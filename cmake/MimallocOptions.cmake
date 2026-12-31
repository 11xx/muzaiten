include(CheckCSourceCompiles)

# mimalloc 3 releases name the minimum purge size either
# mi_option_arena_purge_min_size or mi_option_minimal_purge_size. The sources use
# the first name, so an installed header with the second maps one to the other.
function(muzaiten_mimalloc_definitions out_var version include_dirs)
    set(CMAKE_REQUIRED_INCLUDES ${include_dirs})
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    set(definitions "")
    # The version is part of the cached result, because an upgrade can change it.
    string(MAKE_C_IDENTIFIER "MUZAITEN_MIMALLOC_${version}_HAS" prefix)
    foreach(name IN ITEMS arena_purge_min_size minimal_purge_size)
        check_c_source_compiles(
            "#include <mimalloc.h>\nint option(void);\nint option(void) { return mi_option_${name}; }\n"
            ${prefix}_${name})
    endforeach()
    if(NOT ${prefix}_arena_purge_min_size AND ${prefix}_minimal_purge_size)
        list(APPEND definitions mi_option_arena_purge_min_size=mi_option_minimal_purge_size)
    endif()
    set(${out_var} "${definitions}" PARENT_SCOPE)
endfunction()
