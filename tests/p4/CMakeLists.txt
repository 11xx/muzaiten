# In-process contract test harness and core/projection suites.
# Private test-only targets: not installed, zero absolute source paths in -D flags.

add_library(muzaiten_p4_harness STATIC
    harness/ManualClock.h
    harness/SurfaceRepairTracker.h
    harness/ContractFakeBackend.h
    harness/ContractFakeBackend.cpp
    harness/ContractFakeMediaResolver.h
    harness/ContractFakeMediaResolver.cpp
    harness/FaultInjectingTransport.h
    harness/FaultInjectingTransport.cpp
    harness/SqliteScaleProbe.h
    harness/SqliteScaleProbe.cpp
    harness/ProcessResourceProbe.h
    harness/ProcessResourceProbe.cpp
)
set_target_properties(muzaiten_p4_harness PROPERTIES AUTOMOC ON)
target_include_directories(muzaiten_p4_harness PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_compile_features(muzaiten_p4_harness PUBLIC cxx_std_26)
target_link_libraries(muzaiten_p4_harness PUBLIC
    testlib::core
    testlib::player
    testlib::playback
    testlib::runtime
    testlib::domain
    Qt6::Core
    Qt6::Test
    ${MUZAITEN_SQLITE_TARGET}
)
muzaiten_use_qt_pch(muzaiten_p4_harness)

# Pure in-process core, identity, undo, preconditions & prepared-advance stability
add_executable(test_p4_core_undo test_p4_core_undo.cpp)
target_link_libraries(test_p4_core_undo PRIVATE
    muzaiten_p4_harness
    muzaiten_test_offscreen
    Qt6::Test
)
target_compile_features(test_p4_core_undo PRIVATE cxx_std_26)
add_test(NAME test_p4_core_undo COMMAND test_p4_core_undo)

# COW projections, keyed deltas, hash-slot monotonic seq, manifests, readPair cuts & surface-base stub
add_executable(test_p4_projections_and_cuts test_p4_projections_and_cuts.cpp)
target_link_libraries(test_p4_projections_and_cuts PRIVATE
    muzaiten_p4_harness
    testlib::catalogue_search
    testlib::musicdata
    muzaiten_test_offscreen
    Qt6::Test
)
target_compile_features(test_p4_projections_and_cuts PRIVATE cxx_std_26)
add_test(NAME test_p4_projections_and_cuts COMMAND test_p4_projections_and_cuts)

# Stage 2: Playback admission, play_instance lifecycle, gapless, milestones & prompts
add_executable(test_p4_playback_instance test_p4_playback_instance.cpp)
target_link_libraries(test_p4_playback_instance PRIVATE
    muzaiten_p4_harness
    muzaiten_test_offscreen
    Qt6::Test
)
target_compile_features(test_p4_playback_instance PRIVATE cxx_std_26)
add_test(NAME test_p4_playback_instance COMMAND test_p4_playback_instance)

# I17 honest scale witness: FULLSCAN_STEP==0, O(1) summary probe, lazy QueueSession startup, PSS/USS/unlinked bytes
add_executable(test_p4_scale_witness test_p4_scale_witness.cpp)
target_link_libraries(test_p4_scale_witness PRIVATE
    muzaiten_p4_harness
    testlib::catalogue_search
    testlib::musicdata
    muzaiten_test_offscreen
    Qt6::Test
)
target_compile_features(test_p4_scale_witness PRIVATE cxx_std_26)
add_test(NAME test_p4_scale_witness COMMAND test_p4_scale_witness)

# Stage 4: Multi-client IPC boundary, access tiers, secret redaction & bounded offering
add_executable(test_p4_ipc_boundary test_p4_ipc_boundary.cpp)
target_link_libraries(test_p4_ipc_boundary PRIVATE
    muzaiten_p4_harness
    testlib::ipc
    testlib::app
    muzaiten_test_offscreen
    Qt6::Network
    Qt6::Test
)
target_compile_features(test_p4_ipc_boundary PRIVATE cxx_std_26)
add_test(NAME test_p4_ipc_boundary COMMAND test_p4_ipc_boundary)

add_test(NAME test_p4_ipc_multiclient
    COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_ipc_multiclient.py"
        "${PROJECT_BINARY_DIR}"
)

set_target_properties(
    test_p4_core_undo
    test_p4_projections_and_cuts
    test_p4_playback_instance
    test_p4_scale_witness
    test_p4_ipc_boundary
    PROPERTIES AUTOMOC ON
)

set_tests_properties(
    test_p4_core_undo
    test_p4_projections_and_cuts
    test_p4_playback_instance
    test_p4_scale_witness
    test_p4_ipc_boundary
    PROPERTIES
        LABELS p4-contract
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QPA_PLATFORMTHEME="
        TIMEOUT 30
)
set_tests_properties(
    test_p4_ipc_multiclient
    PROPERTIES
        LABELS p4-contract
        TIMEOUT 60
)
