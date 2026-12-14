# Each row supplies both the executable dependencies for preparation and the
# exact argv for verification. A missing executable or renamed case fails.
add_custom_target(landing-inputs)
function(landing_witness name)
    set(args "")
    foreach(arg IN LISTS ARGN)
        if(TARGET "${arg}")
            add_dependencies(landing-inputs "${arg}")
            get_target_property(_landing_custom_path "${arg}" MUZAITEN_OUTPUT_PATH)
            if(_landing_custom_path)
                set(arg "${_landing_custom_path}")
            else()
                set(arg "$<TARGET_FILE:${arg}>")
            endif()
        endif()
        string(APPEND args "\t${arg}")
    endforeach()
    set_property(GLOBAL APPEND_STRING PROPERTY MUZAITEN_WITNESSES "${name}${args}\n")
endfunction()

set(s "${PROJECT_SOURCE_DIR}/tests")
set(py "${Python3_EXECUTABLE}" -IB)
landing_witness(profile-containment ${py} "${s}/test_store_generation.py"
    muzaiten-qt-fixture muzaiten muzaiten StoreGenerationTest.test_mixed_profiles_refuse_before_opening_or_bootstrap)
landing_witness(future-store ${py} "${s}/test_startup_storage.py" muzaiten-qt-fixture
    StartupStorageTest.test_newer_formats_are_rejected_and_not_rewritten)
landing_witness(closed-legacy-source ${py} "${s}/bridge/check_source.py"
    muzaiten muzaiten-qt-fixture "${MUZAITEN_MUSICDATA_CONTRACT}" ClosedSourceTest.test_historical_profile_with_committed_wal_row)
landing_witness(bridge-ctest-registration ${py} "${s}/bridge/check_registration.py"
    "${CMAKE_CTEST_COMMAND}" "${CMAKE_BINARY_DIR}" muzaiten muzaiten-qt-fixture)
landing_witness(writable-legacy-preparation ${py} "${s}/bridge/check_prepare.py"
    muzaiten muzaiten-qt-fixture "${MUZAITEN_MUSICDATA_CONTRACT}" PrepareLegacy.test_reopened_pair_and_stable_retry)
landing_witness(scan-return test_scan_delivery returnRestoresOnlyScanMarkedOccurrences)
landing_witness(legacy-library ${py} "${s}/legacy_parity/check.py" "${s}/legacy_parity/expected.json" legacy_parity_fixture)
landing_witness(audible-queue test_gstreamer_playback playerCorePresentsEveryTrackOnceInAudibleOrder)
landing_witness(scoped-sign-in "${CMAKE_COMMAND}" -E env "MUZAITEN_AUTH_FIXTURE=${s}/fixtures/extension_auth_fixture.py"
    test_extension_sign_in typedForms:loopback)
landing_witness(report-retention test_extension_outbox failedAckDoesNotClaimDurabilityOrClearBacklog)
landing_witness(extension-activation-check test_extension_activation_check)
landing_witness(paired-recovery "${CMAKE_COMMAND}" -E env MZT_PAIR_TEST_CASES=crashes
    ${py} "${s}/domain/check_paired.py" test_domain_paired_caller test_domain_coordinator_caller test_domain_core_caller)
landing_witness(checkpoint-recovery ${py} "${s}/domain/check_checkpoint.py"
    test_domain_checkpoint_caller test_domain_core_caller muzaiten mdm-conform --landing)
landing_witness(private-sharing "${Python3_EXECUTABLE}" -BE "${s}/musicdata/check_transforms.py"
    mdm-conform test_musicdata_codec "${MUZAITEN_MUSICDATA_CONTRACT}" - share)
landing_witness(rating-publication ${py} "${s}/scanner/check_rating_publication.py" test_domain_source_index --landing)
landing_witness(export-collision test_file_publish refusesDestinationAppearingBeforePublication fallbackFailureKeepsForeignReplacement)

landing_witness(startup-navigation ${py} "${s}/startup/check.py" "${CMAKE_BINARY_DIR}"
    startup_navigation startup_comparisons queue --result "${CMAKE_BINARY_DIR}/landing-startup.json")

if(TARGET muzaiten-umber)
    landing_witness(umber-classic ${py} "${s}/check_umber_ipc.py" muzaiten-umber muzaiten-runtime)
endif()

get_property(rows GLOBAL PROPERTY MUZAITEN_WITNESSES)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/landing-witnesses.tsv" CONTENT "${rows}")
