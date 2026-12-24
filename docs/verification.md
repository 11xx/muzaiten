# Verifying a change

Production builds use `BUILD_TESTING=OFF` by default, which omits the test
targets and the Umber UI smoke harness (`src/umber/ui_smoke.c`). Local `make
build` uses a dev-first `RelWithDebInfo` preset (`MUZAITEN_FAST_DEV=ON`):
general C++ compiles at `-O1 -g1` with compressed debug sections (`-gz=zstd`
and `--compress-debug-sections=zstd`), while hot DSP (`muzaiten_dsp`), search
(`muzaiten_search`), and C11 Umber renderer targets stay optimized. Use `make
build-release` for shipping `Release` builds (`BUILD_DIR=build-release`,
`CMAKE_BUILD_TYPE=Release`, `MUZAITEN_FAST_DEV=OFF`, `BUILD_TESTING=OFF`).
Tests use the repository's Qt-free C++26 test runner with no Qt dependency,
compile at `-O1 -g1` (honoring `MUZAITEN_FULL_DEBUG_INFO=ON`), and reuse a
shared C++26 test precompiled header (`muzaiten_test_pch`) when
`MUZAITEN_PCH=ON`. Product desktop checks exercise Umber through the launcher.

Run `make test` from the source checkout. It builds the application, both CLIs
and the native fixtures used by the landing witnesses, then runs the witnesses
serially. The build embeds its Git version in one compiled object shared by the version-reporting binaries. Compilation is a preparation step. A failed build stops verification.
Arc uses the checkout's incremental CMake build under a path-specific lease.
The commands and budgets are in [the gate declaration](../.arc/gates.toml).

[The witness list](../tests/landing.cmake) supplies both the build dependencies
and the exact arguments. Each check uses generated media or a fixture. The
suite runs on a private bus with loopback networking, private home, state,
cache and runtime directories, and a synthetic device tree. It requires
Bubblewrap, user namespaces, D-Bus, GStreamer, FFmpeg and a writable build
directory. The desktop control and profile selection CTests use
`xvfb-run` for an isolated X11 window and `readelf` checks the installed
binaries. A failed or skipped witness fails verification. Per-check wall
times are recorded in the build directory in `landing-timings.tsv`.

| Boundary | What would fail |
| --- | --- |
| Profile selection and compatibility | The app or a CLI opens an escaped store before refusing it, or startup overwrites a future schema. |
| Scan and library | A returning file restores a manually missing occurrence, a queue loses a repeated entry, or history collapses two plays. |
| Runtime startup | A 12,000-row queue loses rows, rescans earlier occurrence IDs, opens a disabled helper, or exceeds startup readiness bounds. |
| Playback | GStreamer presents, finishes or orders three tracks differently from the queue, or publishes the outgoing position for the successor. |
| Extension account | Sign-in accepts a callback for the wrong interaction, or an unsuccessful acknowledgement clears retained reports. |
| Extension activation | A managed upgrade skips its isolated pre-activation self-check, executes an unapproved fresh install, ignores tampered managed sibling files, or fails to roll back a broken manual upgrade. |
| Core and History | A crash between commits leaves a partial operation or a retry duplicates it. |
| Portable sharing | The native exporter includes private evidence in a shared document. |
| File writes | Restart rewrites a published rating, alters decoded audio, or an export clobbers another writer's file. |

Run the specialist checks for the behavior a change affects. After `make
build BUILD_TESTING=ON`, `tools/test-session build ctest --test-dir build -N` lists them,
and `tools/test-session build ctest --test-dir build -R '^test_domain_counts$'
--output-on-failure` exercises a named case. `make test-all` runs the entire
retained CTest inventory. `make test-release` runs the publication-labelled
checks, including installed CLI behavior, package notices, Last.fm build-input
isolation (`test_lastfm_build_inputs`), the draft corpus, the two focused
legacy-migration witnesses (`test_legacy_source` and
`test_legacy_migration_e2e`), and the multi-format file-publication matrix.

The `test_local_catalogue_browse_scale` specialist check reads artists and
albums from synthetic Core placements without audio-file scan setup.

Checks that run in one `tools/test-session` share its private bus, runtime
directory and default profile, and CTest may run them concurrently. A check
that launches a desktop gives it a private profile root, and one that reads
MPRIS addresses the bus name of the process it launched.

### Sanitizer verification (ASan and UBSan)

AddressSanitizer and UndefinedBehaviorSanitizer checks are opt-in and stay out
of ordinary `make test`. `make test-asan` configures and builds a separate
`build-asan/` tree (controlled by `ASAN_BUILD_DIR`) so the shared `build/` tree
is left untouched.

Run the full sanitizer suite before every release, and run a targeted subset
whenever a change touches `src/native`, object ownership, callbacks, or
teardown:

```sh
make test-asan
make test-asan CTEST_REGEX='^test_(native_foundation|audit_repairs)$'
```

`MUZAITEN_SANITIZERS=ON` compiles and links C and C++ targets with
`-fsanitize=address,undefined -fno-omit-frame-pointer`, forces the system
allocator (`MUZAITEN_ALLOCATOR=SYSTEM`, since custom allocators such as
mimalloc and jemalloc conflict with ASan interception), scales explicit CTest
timeouts (`MUZAITEN_SANITIZER_TIMEOUT_SCALE`, default `4`), and runs CTest
inside `tools/test-session` with:

- `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:detect_stack_use_after_return=1`
- `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
- `-LE '^no-sanitizer$'` and `-j$(ASAN_JOBS)` (default `2`; singleton MPRIS and
  real-time audio playback tests carry `RUN_SERIAL` so parallel jobs do not
  contend)

Only tests whose mechanics conflict with sanitizer instrumentation carry the
`no-sanitizer` CTest label (14 tests):

| Reason | Excluded tests |
| --- | --- |
| `LD_PRELOAD` interposition conflicts with ASan requiring `libasan` first in the initial library list | `test_startup_long_queue`, `test_extension_switch_exclusive`, `test_extension_switch_quit-during-retirement`, `test_extension_switch_stall`, `test_extension_service_gapless_core`, and `test_extension_service_gapless_leases` |
| `RLIMIT_AS` address-space cap prevents ASan virtual shadow memory reservation | `test_musicdata_structure`, `test_musicdata_reader` |
| `/proc/self/io` `wchar == 0` accounting trips on libsanitizer `IsAccessibleMemoryRange` `pipe2`/`write` probes | `test_file_rating_mirrors` |
| Strict wall-clock latency or RSS/quarantine budgets incompatible with ASan overhead | `test_features_projection`, `test_p4_scale_witness`, `test_p4_ipc_boundary`, `test_p4_ipc_multiclient`, `test_domain_checkpoint` |

### Seeding worktree builds

In a source checkout, `make seed-build` builds a portable compiler cache
alongside the native outputs. In another worktree on the same reflink-capable
filesystem, pass the source build directory to the same target.

```sh
make seed-build FROM=/path/to/source-checkout/build
```

The destination configures its own CMake and Ninja files. It clones the
portable cache with copy-on-write and ccache checks each compilation against
the destination's sources, headers, compiler and options. Unchanged objects
share disk extents. Generated headers and build credentials come from the
destination. Subsequent `make build` invocations use its local cache.

A normal `make build` directory also works as a source. With this input the
destination builds through its usual compiler cache. After linking, the
filesystem shares matching ranges of objects, archives and executables. Allow
space for the linker outputs while the build is running. On
filesystems without reflinks, the target completes a normal build. `du` counts
shared extents for each file. On btrfs, `btrfs filesystem du` also reports
exclusive space.

### Streaming playback timing

The `test_playback_timing` CTest captures a mock extension through the
production protocol transport and GStreamer. It checks disabled output,
private stderr filtering, request and lease joins, sink render, a refused
redirect, and headers followed by a held response body.

### Fullscreen playback and artwork

Build the desktop and the audio fixtures with `make build BUILD_TESTING=ON`.
The following checks use synthetic data and silent playback. The desktop
test opens the launcher in Xvfb. It requires xauth, xdotool and FFmpeg.
Add `--backend vulkan` when a Vulkan driver is available in the test session.

```sh
tools/test-session build ctest --test-dir build --output-on-failure \
  -R '^(test_playback_analysis|test_gstreamer_playback|test_runtime_ipc_v2)$'
bash tests/check_umber_access.sh
tools/test-session build python3 -IBu tests/check_now_playing.py build
tools/test-session build python3 -IBu tests/check_now_playing.py build --core
tools/test-session build python3 -IBu tests/check_now_playing.py build --studio
```

The desktop exercise opens Now Playing from the View menu and with F11.
It checks empty and stopped queues, both layouts, an audio frame matched
to the active occurrence and play instance, scrubbing, volume, canceled
and committed moves, keyboard reordering, duplicate titles and restoration
of Classic. The Core variant reads back the saved Like after navigation.
The Studio variant requires Umber developer tools. It checks visual pin
persistence, scene captures, rejected stale commands, material selection,
frozen pixel comparison, history and style separation while playback
stays paused. The extension service seek test also verifies that spectrum
frames advance for a leased stream after a seek with both fetchers.
For held-drag evidence, create a writable output directory and pass it to
both `tools/test-session` in place of its first `build` argument and
`--capture` after the script arguments. Capture requires ImageMagick.
These checks omit physical audio output, live service accounts and
compositor-specific presentation timing.

### Desktop startup

Use a test-enabled build for the launcher, storage, desktop control and startup checks.

```sh
make build BUILD_TESTING=ON
tools/test-session build ctest --test-dir build -R '^test_(gui_launcher|storage_cli|umber_control|umber_boot)$' --output-on-failure
```

The [startup probe](cli.md#time-a-desktop-launch) reports runtime readiness
and frame timings. The [agent protocol](umber.md#accessibility-and-local-automation)
can check which controls are usable after the first meaningful frame.

The Library restart check scans generated WAV files through the runtime.
It exercises distinct file evidence, shared albums, separate performer and
album credits, long titles and MusicBrainz identifiers. Generated comments
mix unique and repeated data to produce roughly 3 KiB of raw metadata per
track with realistic compression. The check reads the index after browsing, adds one
track, then compares the changed page with a fresh process. No search request
is needed. The default sample adds 56 files to the four reference tracks.
The separate `test_library_compact_restart` case adds 2,100 files to exercise
title sorting and pagination before and after index publication.
Set `MUZAITEN_LIBRARY_SCALE` to an integer from 1 through 100000 for a larger
sample. A larger disk-backed fixture can use a writable directory in the
build tree as `TMPDIR` inside the test session. Storage latency affects scanner
setup as well as the measured reads.

```sh
cmake --build build --target test_runtime_ipc_v2
tools/test-session build env MUZAITEN_LIBRARY_SCALE=1000 \
  MUZAITEN_RUNTIME_BINARY="$PWD/build/muzaiten-runtime" \
  build/tests/test_runtime_ipc_v2 libraryProjectionAcrossRestarts
```

Post-scan page timings start after the scan. Restart timings include runtime
startup. Neither measures desktop input latency. To measure that separately,
start the clock at launcher invocation, wait for visible Library rows through
the [agent protocol](umber.md#accessibility-and-local-automation) and confirm
that a row accepts focus. Record new and attached runtimes separately.

For a large catalogue without audio-file scan setup, the optional Core
benchmark seeds 98,831 captures plus additional placements, scanner slots,
edition metadata and recording evidence. Choose an empty working directory
inside the writable build tree. Repeat with the same directory to reuse the
generated database. Compare digests only for identical inputs and grouping.
This test measures browse construction, excluding runtime and desktop startup.

```sh
cmake --build build --target test_local_catalogue_browse_scale
tools/test-session build env MUZAITEN_BROWSE_BENCH_DIR="$PWD/build/browse-scale" \
  build/tests/test_local_catalogue_browse_scale fullScaleBenchmarkIfRequested
```

#### Runtime startup tests

Both startup checks launch `muzaiten-runtime --startup-probe` against 1,500
synthetic recordings. The landing witness restores 12,000 queued rows. A
diagnostic launch counts comparisons between occurrence IDs throughout the
runtime process and allows up to ten per restored row. Linux file-open watches
require discovery to read the manifest and leave the disabled 256 MiB
executable unopened.

Three fresh processes measure startup after the private registry and stores
are warm. The landing ceiling is 1,500 ms for median runtime readiness. Each
sample also records queue restoration time. The helper check verifies approval
hashing starts after queue restoration. The JSON results include every sample,
both medians, and whether they met the 400 ms interactive target.

```sh
tools/test-session build ctest --test-dir build -R '^test_startup_(long_queue|idle_helper)$' --output-on-failure
```

The standalone benchmark reports the 400 ms target with five samples.

```sh
tools/test-session build python3 -IB tests/startup/check.py build \
  build/tests/libstartup_comparisons.so \
  queue --benchmark --samples 5 --result build/startup-benchmark.json
```

### Optional Mahaf exchange

The [roundtrip specimen](../tests/musicdata/fixtures/mahaf-roundtrip-v1/README.md)
uses the Mahaf CLI, Muzaiten desktop and CLI, and pinned Music Data reference
tools. It checks the portable playlist IDs and their source history across real
store commits, a local reorder, and the default sharing projection.

To exercise the generated Mahaf document through the native Playlists drop
target, set `MUZAITEN_TEST_PEER_MZT` to the absolute path to the specimen's
`outbound.mzt` after verifying its checksum. Run the native caller under
`tools/test-session` with that environment variable set on the inner
command. The `portableImportDesktop:mahaf-drop` case checks the accepted
order, distinct occurrence IDs, existing playlist and player queue.

A proposed landing witness should name a bad user-visible outcome and show
that the check fails on that defect. Keep the setup small enough to run in the
existing serial budget. Use the focused suites for rendering variants,
provider matrices, performance sweeps and device-specific behavior.
