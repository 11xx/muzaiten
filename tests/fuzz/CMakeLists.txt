# Each target is one LLVMFuzzerTestOneInput function. With MUZAITEN_FUZZING it
# links libFuzzer and generates input. Otherwise it links ReplayMain.cpp and
# CTest runs it over the stored inputs, with any compiler.
function(muzaiten_add_fuzz_target name source)
    set(target "fuzz_${name}")
    add_executable(${target} "${source}")
    target_compile_features(${target} PRIVATE cxx_std_26)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-pthread -Wall -Wextra -Wpedantic -Wconversion -Wshadow>
    )
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(${target} PRIVATE ${ARGN})
    set_target_properties(${target} PROPERTIES LINKER_LANGUAGE CXX)
    if(MUZAITEN_FUZZING)
        target_link_options(${target} PRIVATE -fsanitize=fuzzer)
    else()
        target_sources(${target} PRIVATE ReplayMain.cpp)
        add_test(NAME test_${target} COMMAND ${target} "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${name}")
        set_tests_properties(test_${target} PROPERTIES TIMEOUT 60 LABELS fuzz)
    endif()
endfunction()

muzaiten_add_fuzz_target(json fuzz_json.cpp muzaiten_native)
muzaiten_add_fuzz_target(cbor fuzz_cbor.cpp muzaiten_musicdata)
muzaiten_add_fuzz_target(document fuzz_document.cpp muzaiten_musicdata)
muzaiten_add_fuzz_target(playlist fuzz_playlist.cpp muzaiten_playlist)
muzaiten_add_fuzz_target(queue fuzz_queue.cpp muzaiten_player)
muzaiten_add_fuzz_target(search fuzz_search.cpp muzaiten_search)
muzaiten_add_fuzz_target(rating_container fuzz_rating_container.cpp muzaiten_scanner)
muzaiten_add_fuzz_target(exchange fuzz_exchange.cpp
    muzaiten_reco muzaiten_playback muzaiten_scrobble muzaiten_mpd_client)

muzaiten_add_fuzz_target(desktop fuzz_desktop.c
    muzaiten::umber_shell_host muzaiten::umber muzaiten::gishur muzaiten_p6 m)
target_sources(fuzz_desktop PRIVATE
    "${PROJECT_SOURCE_DIR}/src/umber/json.c"
    "${PROJECT_SOURCE_DIR}/src/umber/layout_config.c"
    "${PROJECT_SOURCE_DIR}/src/umber/mzt_columns.c"
    "${PROJECT_SOURCE_DIR}/src/umber/mzt_layout_dsl.c"
    "${PROJECT_SOURCE_DIR}/src/umber/mzt_paths.c"
    "${PROJECT_SOURCE_DIR}/src/umber/mzt_skin.c"
    "${PROJECT_SOURCE_DIR}/src/umber/ui_theme.c"
    "${PROJECT_SOURCE_DIR}/src/umber/sha1.c"
    "${PROJECT_SOURCE_DIR}/src/umber/sha256.c"
)
target_include_directories(fuzz_desktop PRIVATE "${PROJECT_SOURCE_DIR}/src/umber")
target_compile_definitions(fuzz_desktop PRIVATE _XOPEN_SOURCE=700)
