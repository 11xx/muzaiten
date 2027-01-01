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

A compiler warning in the desktop stops an optimized test build. Other builds
print it and go on, so that a newer compiler or different flags cannot keep
anyone from building. `MUZAITEN_WARNINGS_AS_ERRORS=ON` or `OFF` decides for
any CMake build.

A machine without the build dependencies can use [the pinned toolchain](../../tools/cloud/README.md).

Run `make test` from the source checkout. It builds the multicall launcher
(CLI, runtime and features), the Umber desktop and native fixtures, then runs the witnesses
serially. The build embeds its Git version in one compiled object shared by the version-reporting binaries. Compilation is a preparation step. A failed build stops verification.
Arc uses the checkout's incremental CMake build under a path-specific lease.
The commands and budgets are in [the gate declaration](../../.arc/gates.toml).
A passing run over the budget still lands, and Arc records the overrun. A
failure or a run that reaches the timeout does not land.

[The witness list](../../tests/landing.cmake) supplies both the build dependencies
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
and `tools/test-session build ctest --test-dir build --no-tests=error -R '^test_domain_counts$'
--output-on-failure` exercises a named case. `make test-all` runs the entire
retained CTest inventory. `make test-release` runs the publication-labelled
checks, including installed CLI behavior, package notices, Last.fm build-input
isolation (`test_lastfm_build_inputs`), the draft corpus, the two focused
legacy-migration witnesses (`test_legacy_source` and
`test_legacy_migration_e2e`), the legacy upgrade with its fault runs
(`test_legacy_upgrade` and the tests that start with that name), and the
multi-format file-publication matrix.

`make try-out` runs the checks marked `listener`: what a person would try by
hand before a release, with songs generated for the run. A real window gets
real key presses in Search, and songs with different sample rates, channels and
codecs play one after another. A queue is saved over its playlist, Radio starts
from a song with one star, renamed folders are scanned, and random sessions
compare each step with a model. `test_shared_output_routing` records what a
private PipeWire graph plays and measures its pitch. It needs the PipeWire
plugin of GStreamer. `GST_PLUGIN_PATH` can name a folder that holds a copy when
the system has none. Signing in to a service and the sound of real speakers
stay manual.

The `test_local_catalogue_browse_scale` specialist check reads artists and
albums from synthetic Core placements without audio-file scan setup.

`tests/check_random_sessions.py` lets a made-up listener queue, edit, save,
rate, undo and restart in a random order, on the older storage or with `--core`
on Core. After each step it compares the queue, the saved queues, the playlists
and the ratings with a plain model. The test runs a short session on each
storage. To look for new faults, run it with other values of `--seed`, a longer
`--seconds` and `--keep-going`, which counts every kind of problem. A seed
repeats its session.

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
`no-sanitizer` CTest label (15 tests):

| Reason | Excluded tests |
| --- | --- |
| `LD_PRELOAD` interposition conflicts with ASan requiring `libasan` first in the initial library list | `test_startup_long_queue`, `test_extension_switch_exclusive`, `test_extension_switch_quit-during-retirement`, `test_extension_switch_stall`, `test_extension_service_gapless_core`, `test_extension_service_gapless_leases`, and `test_rating_without_inode_flags` |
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

### Playback analysis and desktop controls

Build the desktop and the audio fixtures with `make build BUILD_TESTING=ON`.
The following checks use synthetic data and silent playback.

```sh
tools/test-session build ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^(test_playback_analysis|test_gstreamer_playback|test_runtime_ipc_v2|test_umber_fixtures)$'
```

The extension service seek test also verifies that spectrum frames advance
for a leased stream after a seek with both fetchers. These checks omit
physical audio output, live service accounts and compositor-specific
presentation timing.

### Desktop startup

Use a test-enabled build for the launcher, storage, desktop control and startup checks.

```sh
make build BUILD_TESTING=ON
tools/test-session build ctest --test-dir build --no-tests=error -R '^test_(gui_launcher|storage_cli|umber_(control|boot|activation|desktop|text_optics))$' --output-on-failure
```

The [startup probe](diagnostics.md#time-a-desktop-launch) reports runtime readiness
and frame timings. The [agent protocol](diagnostics.md#accessibility-and-local-automation)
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
the [agent protocol](diagnostics.md#accessibility-and-local-automation) and confirm
that a row accepts focus. Record new and attached runtimes separately.

### Library scan timing

`tools/scan-benchmark/library.py` writes a synthetic library and
`tools/scan-benchmark/run.py` scans it with one or more builds. The seed and
the number of files decide every path, byte and modification time. All names
are invented. The library has a few artists with thousands of songs and many
with a few, names in ten scripts, long titles, sort names, several artists
and genres per song, multi-disc albums, copied albums, embedded pictures and
about 0.5% broken files. Songs are FLAC, MP3, Opus and WAV files of one to two
seconds. `manifest.jsonl` lists each file, its tags and whether it is broken.

100,000 files need 2 GB, and each measured build up to 2 GB more for its
profile. Keep both directories out of the checkout, on the disk you want to
measure, and use them for nothing else.

```sh
make build BUILD_TESTING=ON
python3 tools/scan-benchmark/library.py create /path/to/library --files 100000 --seed 1
python3 tools/scan-benchmark/run.py --library /path/to/library --work /path/to/results \
  --helper build/tests/bench_scan \
  --build before=/path/to/base/build/muzaiten-runtime \
  --build after=/path/to/change/build/muzaiten-runtime
```

Configure both builds alike. Pass `CMAKE_BUILD_TYPE=Release
MUZAITEN_FAST_DEV=OFF` to `make build` for the speed of a shipped build. Run
the benchmark from one checkout for both builds, so a change can branch from
`master` without it.

Every build gets a new private profile, session bus and state root. The run
times a first scan, a scan with nothing changed, an added album, ten edited
songs and a moved folder, then puts the library back. It reports the time to
the first visible song, the time until all metadata is read, and how long the
player takes to answer while it scans. After a restart it times startup, the
first page and searches. `result.json` holds all numbers. `--storage legacy`
measures the older storage. `--cold` drops cached file contents before the
first scan.

`floor` in the results is the time to stat every file, and to read all tags,
without a database. A scan cannot be faster than that. After each step the run
reads the library back and compares it with the manifest. It fails when two
builds hold different songs, so skipped work cannot pass as speed. Broken
files are listed under names taken from their paths and count as `extra`.

`test_scan_library` checks the generated contents.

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
tools/test-session build ctest --test-dir build --no-tests=error -R '^test_startup_(long_queue|idle_helper)$' --output-on-failure
```

The standalone benchmark reports the 400 ms target with five samples.

```sh
tools/test-session build python3 -IB tests/startup/check.py build \
  build/tests/libstartup_comparisons.so \
  queue --benchmark --samples 5 --result build/startup-benchmark.json
```

### Optional Mahaf exchange

The [roundtrip specimen](../../tests/musicdata/fixtures/mahaf-roundtrip-v1/README.md)
records portable playlist identity, source history and sharing examples.
The optional script starts a headless runtime. Its xdotool steps require
a desktop client on the test display. Xvfb alone supplies only the display.

A proposed landing witness should name a bad user-visible outcome and show
that the check fails on that defect. Keep the setup small enough to run in the
existing serial budget. Use the focused suites for rendering variants,
provider matrices, performance sweeps and device-specific behavior.
