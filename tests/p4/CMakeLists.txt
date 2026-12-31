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
set_target_properties(muzaiten_p4_harness PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    MUZAITEN_QT_FREE TRUE
)
target_include_directories(muzaiten_p4_harness PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_compile_features(muzaiten_p4_harness PUBLIC cxx_std_26)
target_compile_options(muzaiten_p4_harness PRIVATE ${MUZAITEN_TEST_CXX_OPT_FLAGS})
target_link_libraries(muzaiten_p4_harness PUBLIC
    testlib::core
    testlib::player
    testlib::playback
    testlib::runtime
    testlib::domain
    ${MUZAITEN_SQLITE_TARGET}
)
muzaiten_require_qt_free(muzaiten_p4_harness "")

# Pure in-process core, identity, undo, preconditions & prepared-advance stability
muzaiten_add_native_test(
    TARGET test_p4_core_undo
    SOURCES test_p4_core_undo.cpp
    LIBS muzaiten_p4_harness
    LABELS p4-contract
    TIMEOUT 30
)

# COW projections, keyed deltas, hash-slot monotonic seq, manifests, readPair cuts & surface-base stub
muzaiten_add_native_test(
    TARGET test_p4_projections_and_cuts
    SOURCES test_p4_projections_and_cuts.cpp
    LIBS muzaiten_p4_harness testlib::catalogue_search testlib::musicdata
    LABELS p4-contract
    TIMEOUT 30
)

# Stage 2: Playback admission, play_instance lifecycle, gapless, milestones & prompts
muzaiten_add_native_test(
    TARGET test_p4_playback_instance
    SOURCES test_p4_playback_instance.cpp
    LIBS muzaiten_p4_harness
    LABELS p4-contract
    TIMEOUT 30
)

muzaiten_add_native_test(
    TARGET test_output_release_timer
    SOURCES test_output_release_timer.cpp
    LIBS muzaiten_p4_harness
)

muzaiten_add_native_test(
    TARGET test_playback_output_errors
    SOURCES test_playback_output_errors.cpp
    LIBS muzaiten_p4_harness PkgConfig::GSTREAMER
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

muzaiten_add_native_test(
    TARGET test_output_settings
    SOURCES test_output_settings.cpp
    LIBS muzaiten_p4_harness PkgConfig::GSTREAMER
    ENVIRONMENT "MUZAITEN_DEMO_SILENT_AUDIO=1"
)

# I17 honest scale witness: FULLSCAN_STEP==0, O(1) summary probe, lazy QueueSession startup, PSS/USS/unlinked bytes
muzaiten_add_native_test(
    TARGET test_p4_scale_witness
    SOURCES test_p4_scale_witness.cpp
    LIBS muzaiten_p4_harness testlib::catalogue_search testlib::musicdata
    LABELS p4-contract
    TIMEOUT 30
)

# Stage 4: Multi-client IPC boundary, access tiers, secret redaction & bounded offering
muzaiten_add_native_test(
    TARGET test_p4_ipc_boundary
    SOURCES test_p4_ipc_boundary.cpp
    LIBS muzaiten_p4_harness testlib::ipc
    LABELS p4-contract
    TIMEOUT 30
)

add_test(NAME test_p4_ipc_multiclient
    COMMAND "${Python3_EXECUTABLE}" -IB
        "${CMAKE_CURRENT_SOURCE_DIR}/check_ipc_multiclient.py"
        "${PROJECT_BINARY_DIR}"
)
set_tests_properties(
    test_p4_ipc_multiclient
    PROPERTIES
        LABELS p4-contract
        TIMEOUT 60
)

# Strict wall-clock latency budgets (<=150 ms startup, <5 ms/call redactor) and
# flood RSS growth caps (<32 MiB) cannot hold under ASan slowdown and quarantine.
set_property(TEST test_p4_scale_witness test_p4_ipc_boundary test_p4_ipc_multiclient
    APPEND PROPERTY LABELS no-sanitizer)
