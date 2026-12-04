# Verifying a change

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
directory. A failed or skipped witness fails verification. Per-check wall
times are recorded in the build directory in `landing-timings.tsv`.

| Boundary | What would fail |
| --- | --- |
| Profile selection and compatibility | The app or a CLI opens an escaped store before refusing it, or startup overwrites a future schema. |
| Scan and library | A returning file restores a manually missing occurrence, a queue loses a repeated entry, or history collapses two plays. |
| Desktop startup | A 12,000-row queue misses the first-frame or navigation deadline, or opens with missing rows. |
| Playback | GStreamer presents, finishes or orders three tracks differently from the queue, or publishes the outgoing position for the successor. |
| Extension account | Sign-in accepts a callback for the wrong interaction, or an unsuccessful acknowledgement clears retained reports. |
| Core and History | A crash between commits leaves a partial operation or a retry duplicates it. |
| Portable sharing | The native exporter includes private evidence in a shared document. |
| File writes | Restart rewrites a published rating, alters decoded audio, or an export clobbers another writer's file. |

Run the specialist checks for the behavior a change affects. After `make
build`, `tools/test-session build ctest --test-dir build -N` lists them,
and `tools/test-session build ctest --test-dir build -R '^test_domain_counts$'
--output-on-failure` exercises a named case. `make test-all` runs the entire
retained CTest inventory. `make test-release` runs the publication-labelled
checks, including installed CLI behavior, package notices, the draft corpus,
synthetic bridge conversion, and the multi-format file-publication matrix.

The `test_large_catalogue_projection` specialist check reads artists and
albums from over 100,000 synthetic Core placements, checks the full track
count across the album summaries, and hydrates a two-track release through
the same reader. It reports cold artist latency and peak process RSS. Its
SQLite trace checks zero hydrated media rows for summaries and exactly two
for the warm release read.

### Desktop startup

The `test_startup_long_queue` and `test_startup_idle_helper` checks start
fresh desktop processes against 1,500 synthetic recordings. A Qt test driver
observes the main window paint, presses and releases the visible Queue
button, then verifies the active page and restored row count. Each timed
launch has a 600 ms deadline for both frame and navigation, allowing for
host load above the 400 ms interactive target.

The first launch warms the private GStreamer registry and checks the
operator timing trace. Three more launches measure ordinary startup. The
helper check also uses a separate `strace` run to require zero executable
opens for an unapproved 256 MiB helper. The JSON files in the build directory
contain each sample and both medians. Run the checks with

```sh
tools/test-session build ctest --test-dir build -R '^test_startup_(long_queue|idle_helper)$' --output-on-failure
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
