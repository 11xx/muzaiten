# Command-line client (`muzaiten`)

`muzaiten` opens the GUI when run without a command in a graphical session.
Without a display variable, it prints help. `muzaiten gui [--ui umber]`
opens the GUI explicitly, while `muzaiten help`, `muzaiten --help`, and
`muzaiten --version` select the CLI even in a graphical session. `muzaiten gui
--help` prints launcher help without starting the GUI. Transport and queue
commands talk to a running instance over its IPC socket (resolved from the same
`MUZAITEN_*` environment as the app, so they target the matching instance).
The desktop and CLI expand a leading `~/` against the home directory and
resolve relative profile directories from the working directory. The profile
flags include `--state-root`, `--dev-state`, and the individual `--data-dir`,
`--state-dir`, `--cache-dir` and `--config-dir` overrides.
Pass `--json` for JSON transport replies and client-side reports. `radio-taste`
keeps its fixed outputs described below, and `search --clear-cache` reports
only on stderr.
`muzaiten --version` prints the installed build's version (the same string
as the GUI build) and exits without contacting an instance or creating
state; `muzaiten features --version` does the same for the analyzer.

## Select the desktop frontend

`muzaiten gui` and bare graphical `muzaiten` start [Umber](umber.md), the
only V2 desktop. The launcher looks for `muzaiten-umber` beside `muzaiten`
and then on `PATH`. If it is missing, the launcher exits with status 1.

The launcher checks these selectors in order and uses the first one present.

1. `--ui umber` or `--ui=umber` on a graphical launch
2. `MUZAITEN_UI=umber`
3. `ui=umber` in the resolved profile's `muzaiten.conf`, at the top level
   or under `[general]` or `[ui]`

An explicit `--ui qt`, `--ui=qt` or effective `MUZAITEN_UI=qt` produces a
diagnostic and exits with status 2. A saved `ui=qt` produces a warning and
selects Umber in memory. The launcher leaves the file unchanged. Other
invalid selector values exit with status 2. With no selector, Umber starts
by default. The launcher consumes `--ui` and forwards profile options.

`muzaiten gui --check-storage` runs [storage inspection](state-and-paths.md#diagnostics)
in the CLI. Use it with profile options alone. For an offline conversion,
start with [`legacy-bridge inspect`](#inspect-a-legacy-library). To find
recovery points in a private directory, use
[`checkpoint discover`](#private-recovery-checkpoints).

For interactive launches, `--tray` enables tray integration where available
and `--no-tray` disables it. See [attachment and activation](umber.md#launching-and-runtime-attachment)
for runtime options and [startup measurement](#time-a-desktop-launch) for
probe options.

## Playback status

`status` adds an `output:` line when the chosen output is missing (waiting,
or playing through the system output) or cannot be used by the transport.
`status --json` always carries an `output` object with `route` (`system`,
`preferred`, `waiting`, `fallback`, `direct` or `unsupported`), `transport`,
an optional `transport_note`, the `preferred` output's stable name, label and
availability when one is chosen, and `current`, where the stream is linked,
when the transport reports it.

For extension playback, `status` shows **Quality unverified** when the helper
marks the rendition unverified. In that case `status --json` includes
`audio.verified: false` and omits audio properties the helper did not report.

## Drive a desktop instance

The runtime owns playback and the profile lock. Use `muzaiten runtime status
--json` to check the runtime and `muzaiten status --json` for playback.
`muzaiten play-extension EXTENSION ITEM` requests playback through the
extension's resolver. `muzaiten extensions-log EXTENSION_ID --json` shows
recent helper diagnostics.

An ordinary second launch asks the existing desktop to raise its window.
`MUZAITEN_REFUSE_SECOND_INSTANCE=1` makes that launch fail instead.
See [desktop activation](umber.md#desktop-activation) for exceptions.

### Navigate and inspect the desktop

These commands use the profile's desktop control socket. Use the same
profile and store generation as the ordinary interactive window. The
desktop and runtime have separate process IDs. Commands are handled
after the runtime handshake. A client opened with an explicit socket has
no separate desktop control endpoint.

```sh
muzaiten instance --wait --timeout 15000 --json
muzaiten startup --wait first_meaningful_frame --timeout 15000 --json
muzaiten ui state --json
```

- `instance` reports the desktop PID, profile hash, version, startup status,
  tray presence, runtime socket and ownership. `owns_runtime` identifies an
  automatic child. An attached desktop reports `remote_runtime` and a null
  `null_sink` because it cannot infer the daemon's output from its environment.
- `startup` reports measured phases, including `main`, `sdl_ready` and
  `renderer_ready`. `--wait runtime_ready` waits for the
  handshake. `first_frame` and `first_meaningful_frame` distinguish drawing
  the window from drawing its content.
- `raise` asks the desktop to show and focus its window.
- `ui state` reports the active section, visibility, overlay status and
  current view readiness.
- `muzaiten navigate library --wait --json` selects Library and waits for a
  meaningful frame. Supported targets are `queue`, `library`, `playlists`, `search`, `files`,
  `history` and `extensions`.
  Navigation requires a visible window and available tab. An overlay, busy
  input or focused editor can block it.
- `muzaiten quit --wait --json` waits for the desktop to exit. Like `Ctrl+Q`,
  it stops an automatically spawned child and leaves a standalone runtime
  running. See [shutdown behavior](umber.md#system-tray-and-shutdown-lifecycle).

The wait deadline defaults to 5000 ms. Use `--timeout MS` with a positive
value up to 3600000 ms.
Check the desktop PID before driving a process you started.

Use `--view` for the initial view on a new window. For individual controls,
enable the optional [agent protocol](umber.md#accessibility-and-local-automation)
with `--protocol PATH` on a new interactive instance. Use a private absolute
socket path, distinct from the runtime and desktop control sockets. Start
with `hello`, read `inspect.tree`, act on a visible control with `act.activate`
and wait with `observe.rest`. The linked demo uses an offline fixture.

For playback diagnostics the CLI connects directly to the runtime.
The desktop window can be closed when using a standalone runtime.

## Time a desktop launch

`muzaiten gui --startup-probe [--samples N] [--input] [--json]` measures
Umber startup and exits. Use an isolated profile with no desktop owner.
The probe needs an interactive presentation host and a live runtime. It
refuses demo data and capture modes. It takes the desktop lock even with
a dummy video driver.

```sh
muzaiten --state-root /path/to/isolated-profile gui --startup-probe --samples 3 --input --json
```

The launcher runs 1 to 20 sequential samples, defaulting to one. Each
records `runtime_ready`, `first_frame`, `frame_event_loop_ready` and
`first_meaningful_frame`.
The first frame can appear while the runtime is still loading content.
`--input` adds a synthetic pointer movement and records `first_input_handled`.
JSON includes individual `samples`,
the median `runtime_ready` time in `median_ms` and per-phase medians in
`median_phases_ms` for phases successful across all samples.
For detailed rendering timings see [Umber timing](umber.md#interaction-and-desktop-controls).

## Time playback from request to first sound

Use `muzaiten playback-timing --last --json` for the latest playback
attempt. Omit `--last` to list retained attempts. To follow a particular
play, use the correlation returned by the playback command.

```sh
muzaiten playback-timing --correlation attempt-1 --wait first-audio-rendered --timeout 15000 --json
```

Replace `attempt-1` with the actual identifier. A wait follows one attempt
even if another track starts. A failed stage, unknown attempt or expired
deadline returns a nonzero status.

Capture the headless runtime's standard error directly. Use an isolated
test profile with an enabled service and no running owner. In Bash, start
the runtime in the foreground.

```bash
MUZAITEN_STATE_ROOT=/path/to/isolated-profile MUZAITEN_PLAYBACK_TIMING=1 \
  muzaiten-runtime 2> >(grep '^playback ' > playback.log)
```

In a second terminal, use the same profile with `muzaiten gui --attach-runtime`.
Play a service track, then activate the same queue row again for a repeat
with the helper still running. After detaching, `muzaiten runtime stop`
with the same isolated profile ends the capture.

Each line contains `playback`, milliseconds on Linux's shared
`CLOCK_MONOTONIC` clock, the process (`host` or `ext:<extension id>`), a
correlation token, a stage name, and a success flag (`1` or `0`).
The host passes the switch to each helper and forwards complete timing
records from its stderr.
Sort by timestamp when reading across processes, since a pipe can delay
delivery. This command also prints the gap in milliseconds from the
preceding record. Restrict the comparison to the tokens for one attempt
when several requests overlap.

```sh
LC_ALL=C sort -s -k2,2n playback.log |
  LC_ALL=C awk '{printf "%9.3f ms  %s\n", NR == 1 ? 0 : $2 - last, $0; last = $2}'
```

| Host stage | What the timestamp measures |
| --- | --- |
| `play-request` | The player receives a track start or a Next or Previous command. Queue activation, MPRIS and IPC reach the same player. Each attempt has its own `attempt-N`. |
| `resolve-link` | `attempt-N/ext:<extension id>/<wire id>` associates the attempt with a specific helper and its decimal `media.resolve` request ID. IDs are local to the helper process. |
| `resolve-dispatch`, `resolve-reply` | The host queues the request on the protocol pipe, then processes its reply or terminal failure. Both stages carry the wire ID. |
| `lease-link`, `handle-accepted` | An accepted gateway lease links `attempt-N/lease-<digest>` to the helper's gateway stages. The digest is the first 16 lowercase hex digits of SHA-256 over the UTF-8 protocol lease ID. The player accepts the resolved source for this occurrence. |
| `durable-start-submitted`, `durable-start-committed` | The player submits the playback start for durable reporting and receives the storage result. These stages apply when the extension requires admission. |
| `backend-open` | GStreamer begins opening the selected source. |
| `fetcher-open` | The host stream fetcher validates the network handle policy and starts the HTTP request on its worker thread. |
| `source-headers`, `source-first-buffer` | The HTTP source reports its response headers and pushes its first encoded buffer into the playback pipeline. A successful HTTP status is 2xx. |
| `fetcher-first-byte`, `fetcher-low-watermark` | The host stream fetcher receives the first body byte into its memory buffer, then reaches its time-based low watermark (or end of stream). Playback prerolls immediately without waiting for the high watermark. |
| `prepared-hit`, `opening-cache-hit` | Playback starts from an already open prepared reader or a validated encoded opening held in RAM. |
| `fetcher-continuation-stalled` | The host stream fetcher detects a stalled or prematurely terminated network continuation while buffered audio may still be playing (recorded with `0`). |
| `preroll` | The pipeline reaches PAUSED from READY with the first decoded data prepared. |
| `resume-request` | Play resumes the selected source, including a restored track that has already prerolled. |
| `first-audio-rendered` | After playback is requested, the first buffer push returns from the playing audio sink with an increased render count. This measures software rendering. The sound server and hardware can add latency before the listener hears the sample. |
| `playback-error` | A playback failure occurred after initial audio had already rendered, carrying the fixed error code in `reason`. |
| `previous-source-retired` | A previous pipeline finishes closing after a track switch. This stage is recorded for retirements taking at least 100 ms and remains attached to the previous attempt. |

Network extension streams use the host stream fetcher by default, feeding
GStreamer from a bounded per-stream memory buffer (16 MiB default) driven by
time-based watermarks. Set `MUZAITEN_STREAM_FETCHER=gstreamer` or
`MUZAITEN_STREAM_FETCHER=host` (or the `streamFetcher` playback profile field)
to choose the HTTP fetcher explicitly, and `MUZAITEN_STREAM_BUFFER_MB` (or
`streamBufferMb`, clamped to 1 to 256 MiB) to override the per-stream buffer
budget. Both fetchers honour seeks and positioned restores on ranged,
sequential, and unindexed streams: when the demuxer cannot execute a native
flushing seek (such as push-mode WebM without `Cues` or a sequential stream
whose container index sits beyond the retained buffer), the audio sink drops
pre-target decoded buffers and adjusts its segment to start at the target
timestamp without issuing `Range` requests on sequential handles. Tracks that
used the audio-skip fallback advance to a prepared next track on end-of-stream
rather than arming an in-pipeline gapless handoff; natively sought tracks
retain gapless handoff.
The playback profile `openingCacheMb` sets a separate process-local encoded
opening budget (32 MiB by default, clamped to 1 to 256 MiB). Playback status
reports `opening_cache.used_bytes` and `opening_cache.budget_bytes` without
item identities. A matching ranged representation continues after its cached
opening only when the response validator agrees. A sequential opening remains
usable only while its original reader is open.

Subtract `resolve-dispatch` from `resolve-reply` for resolution time.
Subtract `handle-accepted` from `backend-open` for host admission and
opening work. Compare the helper's upstream first byte with
`source-first-buffer` to see gateway delivery time. From there to
`first-audio-rendered` includes demux, decoding, preroll and sink
synchronization. For cold versus repeat, compare `play-request` to
`first-audio-rendered` for each attempt and then compare individual gaps.

Local files skip HTTP and extension stages. Paused starts can reach
`preroll` and wait there until resumed. An open that ends before rendering
records its first outstanding stage with a zero. A capture ending while a
request is still open ends at the last observed stage.

## Inspect a legacy library

**Settings > Legacy library adoption...** shows detection and adoption
status. **Reconcile** can schedule identity reconciliation on an active
bridge. Initial adoption is offline. Start with a closed, verified copy and
keep the original stores and their sidecars intact. The runtime and other
database users must release the profile before inspection. Closing a window
can leave the runtime running.

```sh
MUZAITEN_STATE_ROOT=/path/to/isolated-copy MUZAITEN_STORE_GENERATION=legacy \
  muzaiten --json legacy-bridge inspect
```

The report lists the four schema versions, row counts, and a digest of the
captured database and WAL bytes. Playlist schema 5 reports scan-marked
missing occurrences separately from missing occurrences without a scan mark.
Library schema 20 reports published MPD rows separately from unpublished
batches. MPD catalogues are rebuildable.

The supported library/playlist combinations are 19/4, 19/5, 20/4 and 20/5.
Each requires History 8 or 9 and settings 1. An offline library command can
upgrade the library to 20 while the playlists are still at 4.
For library 18 from Muzaiten 2026.08.19, open and close a
verified copy with Muzaiten 2026.10.11 before inspecting that copy. The
command reports missing databases, unsupported schemas, malformed shapes,
and busy sources as refusals.

The inspection uses private copies of the four databases and any WALs. It
reads no audio tags and performs no activation or delivery. Use
`--scratch DIRECTORY` for an alternate local filesystem outside the source
data and state directories. The default is the profile cache. The command
accepts up to 16 GiB of database and WAL files, and requires free space for
twice their combined size plus 64 MiB. A later inspection reclaims its
private cut after a forced process death by checking the cut's ownership
marker. An unrecognized nonempty cut is left intact and reported.

## Prepare an isolated legacy conversion

A matched or approximate playlist entry keeps its binding when its original
file is present in the converted catalogue. An unavailable source stays
unresolved, with the original match status in the private occurrence data.

Inspect the same closed, isolated copy, then pass its `source_digest` to
`prepare`. Use an empty or previously used private workspace on a local
filesystem, separate from the profile and media, and choose an operation ID
for this cut.

```sh
mkdir -m 700 /path/to/workspace
export MUZAITEN_STATE_ROOT=/path/to/isolated-copy MUZAITEN_STORE_GENERATION=legacy
muzaiten --json legacy-bridge inspect
muzaiten --json legacy-bridge prepare /path/to/workspace rehearsal SOURCE_DIGEST
```

Preparation captures the source again and refuses if the cut has changed. It
reopens a writable Core and History pair in `prepared-rehearsal` and reports
its generation, row counts, rating discrepancies, omissions, and deferred
delivery routes. The original profile and current selection stay in place.
The result is an isolated profile. To inspect it with a command that
supports Core, pass its output path as `MUZAITEN_STATE_ROOT` and the returned
generation ID as `MUZAITEN_STORE_GENERATION`.

Repeat the same workspace, operation, digest and media root to reopen the
same result after an interruption or lost reply. Inspect again and use a
different operation ID when the cut changes. Keep the workspace to reuse
assigned IDs across cuts of the same source. An occupied destination or
lineage belonging to another source is refused.

Use `--media-root DIRECTORY` for guarded tag reads from an admitted local
library root. The root must be an absolute direct path. Preparation reads
tags only when a rating needs evidence and the file matches the recorded
scan signature. It leaves ambiguous ratings visible and reports missing
evidence. Plan space for the captured database and WAL files, the private
record stage and lineage registry, and the prepared stores. The conversion stage uses the checkpoint scratch limit of 2 GiB. The
lineage registry has its own 512 MiB limit.

### Confirm or roll back a prepared cut

Close Muzaiten and offline tools. Use the same profile, workspace,
operation, source digest and optional media root as in preparation. Pass the
reported `preparation_digest` after reviewing the preview. Confirmation
requires a preparation with `reviewable: true`, a legacy profile without
a selected-generation pointer, and a workspace on the same filesystem.

```sh
export MUZAITEN_STATE_ROOT=/path/to/isolated-copy MUZAITEN_STORE_GENERATION=legacy
muzaiten --json legacy-bridge confirm /path/to/workspace rehearsal SOURCE_DIGEST PREPARATION_DIGEST --prior legacy
MUZAITEN_STORE_GENERATION=selected muzaiten --json legacy-bridge facts
```

Confirmation checks the source databases, recorded media observations, and
both prepared stores again. Changed evidence or a different existing
selector requires a fresh review. Use a new operation for preparations that
were created without a `preparation_digest`. A successful confirmation
moves the pair into the source profile and publishes its selection. Keep
the workspace receipt for retry and rollback. Repeat the command after a
lost reply to discover the selection.

The bridge keeps the original playlist text, query, candidate paths in
their supplied order, external ID and timestamps as private evidence for
each imported occurrence. On an active adoption, use
`legacy-bridge recover-matches` with the
same review arguments to recover this evidence from the original legacy
databases and lineage registry. The JSON field `playlist_match_evidence_added`
counts evidence records added by that run. Recovery adds only missing records
and preserves playlist edits, order, removal history and playback witnesses.

Confirmation retains playback evidence privately for previously scanned
files in enabled legacy library roots. The native file must match the
legacy size and modification time, and its change time must precede the
recorded legacy scan. Repeating `confirm` on an active adoption can recover
this evidence from the same reviewed cut. A current successful scan must
also verify the file before a migrated occurrence can use it.

Use the same arguments with `rollback` to restore the legacy selection.
Edits made after adoption remain in the retained Core and History
generation. Open it by setting `MUZAITEN_STORE_GENERATION` to its exact ID.
Use `resume` with the same arguments to select it again when the reviewed
legacy cut and media observations still match. When the legacy library has
changed, inspect it and pass the new digest as `--current-source SHA256`
alongside the original review arguments. Any changes made in the legacy
library since rollback stay there. A repeated `confirm` after rollback
reports the rollback. One bridge adoption is supported per installation.

On an ordinary installation, a confirmed pair lives under the normal data
directory. Startup uses the selected generation automatically. Rollback
returns ordinary startup to legacy. The installation retains its configured
scan policy, view settings and extension credential namespace.

The adopted runtime starts with its own library and settings databases.
Isolated rehearsals keep the visible roots and wait for an explicit scan
before qualifying media placement. Confirmed adoption retains the installation's
scrobbler destinations and follows its existing private credential routes.
The shared installation ledger preserves acknowledgements across rollback
and resume. `legacy-bridge facts` shows retained album ratings and aggregate
provider play counts, with an evidence ID for paging.

### Review migrated local playback bindings

Scan the enabled music roots in the adopted generation first. Close the
player before confirming.

```sh
muzaiten legacy-bridge relink-preview
muzaiten legacy-bridge relink-confirm REVIEW_DIGEST
```

Preview reads the adopted library, active playlists, and current and saved
queues. It lists unresolved local bindings with a verified scan capture,
compares legacy and current file metadata, and prints a review digest. Use
`--json` for structured output with schema `muzaiten-legacy-relink/1`.
The default includes pairs with matching size and whole-second modification
time and durations within 50 ms when both are known. Use
`--include-differing` on both commands to review and accept pairs with
differences. Tags help identify the files during review.

Confirm accepts the matching digest under the profile lock. If the digest
is stale, run preview again and review the current candidates. A confirmed
binding applies to every eligible occurrence of that file and recording
pair. The scan capture and on-disk file must still agree when playback opens
the file. A replacement requires a fresh scan and review.

### Reconcile migrated recording identities

```sh
muzaiten [--json] legacy-bridge reconcile-identities
```

Verifies unmodified adoption witnesses in the active adopted generation against
current Core file captures and on-disk files, and admits `same-as` links
(`org.muzaiten.legacy-adoption-identity/1`) between matching scanner and
adopted recording identities without mutating audio tags, merging reviewed
playback relinks, or overriding standing candidate, negative, or retracted
links. With `--json`, returns counts under schema
`muzaiten-legacy-identity-reconcile/1` (`checked`, `matched`, `already_linked`,
`linked`, `skipped`). Close the running player first so the offline command can
acquire the Core generation lease.

## Transport and queue

```sh
muzaiten status            # current track + player state
muzaiten play | pause | play-pause | next | prev | stop
muzaiten seek +30          # relative seconds, or absolute mm:ss
muzaiten volume 70         # absolute 0-100, or +/-N
muzaiten repeat off|one|all
                           # set playback repeat mode
muzaiten shuffle off|queue|library|radio
                           # set playback shuffle mode
muzaiten rate 4            # 0-5 stars (rate raw <0-100>, rate clear)
muzaiten queue [--offset N] [--limit N] [--around-current]
                           # list the queue or a viewport slice; `queue <n>` jumps to a row
muzaiten runtime start     # start a detached standalone headless runtime (waits for readiness)
muzaiten runtime status    # inspect the running runtime instance over the runtime socket
muzaiten runtime stop      # cleanly drain and stop the running runtime instance
muzaiten enqueue [--play|--next] <path...>
muzaiten play-file <path>  # append a file and play it
muzaiten gui               # raise the profile window or open it
```

`queue --json` returns `total_count`, `offset`, `sliced`, `has_more` (and `limit`
when sliced), the queue's `revision` / `queue_revision`, `effect_watermark`,
`incarnation`, and a `portable` object on rows with an occurrence or other portable
identity. Pass `--offset N`, `--limit N` (clamped to `0..1000`), or
`--around-current` to fetch a bounded viewport window instead of the full queue.
The same track keys appear in `status --json` for the current track and in
`radio-reasons --json` for matching queue rows. A jump accepts a row index or an
occurrence ID. Pass the revision from the queue reply to refuse a jump if the queue
changed.

Runtime IPC clients can use `queue-replace` with `derived: true` and the
current `expected_queue_revision`. Supply one array. Use `tracks` from
`sync` to retain or reorder occurrences. Each occurrence must still be
present, appear once and match its source. A retained playing occurrence
takes precedence over the index hint. Use `paths` for fresh local rows.
An explicit empty array clears the queue. If any row fails validation,
the queue and its undo history stay intact.

The standalone headless runtime executable `muzaiten-runtime` serves the same
profile runtime IPC socket without linking `Qt6Widgets` or `Qt6Gui`, honors the
shared profile flags (`--state-root`, `--data-dir`, `--state-dir`, `--cache-dir`,
`--config-dir`, `--dev-state`, `--verbose`, `--version`, `--help`, and
`--startup-probe`), and refuses to start if another process already owns the
profile lock. `muzaiten runtime start` spawns `muzaiten-runtime` detached for the
resolved profile (waiting for `runtime-info` readiness by default; pass
`--no-wait` to return immediately or `--timeout MS` to adjust the wait deadline,
and exits cleanly if a matching runtime is already running). `muzaiten runtime
status` queries `runtime-info` and `muzaiten runtime stop` sends an
administrative `runtime-shutdown` (waiting for clean drain and process exit by
default; pass `--no-wait` to return immediately or `--timeout MS` to adjust the
wait deadline).

Umber attaches to an existing profile runtime and starts one if needed.
`--attach-runtime` requires an existing runtime unless paired with
`--start-runtime`. `--no-start-runtime` disables automatic startup.
`--runtime-socket PATH` or `--socket PATH` always selects an existing
socket. `Ctrl+Q` detaches from an existing runtime and stops one started
automatically by Umber. A standalone runtime started with
`--attach-runtime --start-runtime` survives detachment. The tray's **Quit**
explicitly stops playback and the runtime.
See [Umber lifecycle](umber.md#system-tray-and-shutdown-lifecycle).

The runtime IPC `repeat` (`{"mode": "off"|"one"|"all"}`) and `shuffle`
(`{"mode": "off"|"queue"|"library"|"radio"}`) commands are semantic writes that
reject unknown modes with `invalid-mode` and publish playback deltas to
subscribed clients.

```sh
muzaiten jump <index-or-occurrence-id> [--revision <revision>]
muzaiten queue <index-or-occurrence-id> [--revision <revision>]
```

### Isolated Core and History

For an explicitly isolated profile with an existing Core and History pair,
set `MUZAITEN_STATE_ROOT` and `MUZAITEN_STORE_GENERATION=localgen_…` to the
same values for the app and CLI. The generation must belong to that state
root. The ordinary profile uses its confirmed selection or legacy storage
before adoption and after rollback. `status --json` reports the
selected `generation`.

```sh
muzaiten enqueue --recording <recording-id>
muzaiten play-file --file <file-id>
muzaiten start-radio --recording <recording-id>
muzaiten rate raw 80 --recording <recording-id>
muzaiten rate clear --occurrence <occurrence-id> --revision <revision>
muzaiten prefer dislike --occurrence <occurrence-id>
muzaiten prefer clear --recording <recording-id>
```

`enqueue` and `play-file` also take `--playlist` or `--occurrence`.
`start-radio` accepts a file ID as well as a recording ID. `rate` and `prefer`
use the current track when no subject is supplied. `prefer` accepts `like`,
`dislike`, and `clear`. Preferences are stored independently of radio scoring.
Successful annotation replies include a `ratingEdit` or `preferenceEdit`
receipt with an edit ID, the subject, and its value. Clearing returns a
null value.

Offline search, genre reports, taste exports and radio learning use the
selected catalogue and History. Selected search JSON includes portable
recording, file, release and slot IDs when available. Duplicate groups and
semantic search use source-qualified audio analysis with files from the
selected catalogue. `pin-copy` and `unpin-copy` edit the selected Core store and require
exclusive write access to that pair.

### Portable library data

```sh
muzaiten --json import playlist.mzt
muzaiten import history.mhm
muzaiten import tip.mlb --base root.mlb --base previous.mlb
muzaiten export playlist <playlist-id> playlist.mzt [--sharing]
muzaiten export history <listener-id> history.mhm [--history <history-id>] [--sharing]
muzaiten export library library.mlb [--sharing]
muzaiten proposals <playlist-id> [<proposal-digest> [<first-place>]]
muzaiten matches <recording-id>
muzaiten match accept <recording-id> <other-recording-id> <basis>
muzaiten match withdraw <recording-id> <other-recording-id> <accepted-link-id>
```

Imports and exports use the selected isolated Core and History generation.
Import accepts MZT playlists, MHM history exports and MLB library bundles.
Use Mahaf to convert a foreign playlist to MZT before importing it.
[Mahaf](https://github.com/11xx/mahaf)

Import and export work offline when the pair is unowned. When the desktop is running,
it owns the operation. The CLI stages input in a private transfer and sends
the transfer reference over the local socket. Give bundle bases in order
from the root to the tip's immediate predecessor.

An import receipt reports the number of current playlist sections, order
proposals and distinct listens in the admitted document. An exact retry
returns the original receipt with `replayed` set. An order proposal leaves
the selected playlist sequence intact. A compatible disclosure of the same
revision and ordered occurrence IDs can fill in missing metadata.
`proposals` lists proposals for a
playlist and reads up to 128 occurrences at a time starting at a zero-based
position. A refusal has a machine-readable `code` when requested with
`--json`.

Pass the exact `basis` from `matches --json` when accepting a match.
An account basis identifies the full service coordinate and its accepted
assertion revisions. The display label gives the service, account and key.

History export selects all lineages for the listener unless you give one
or more `--history` options. Whole-library exports are root bundles.
The sharing option applies the draft 4 public projection. Exports create a new file after native validation. Choose a
new destination when a path already exists.

`matches` shows the original recording IDs and the evidence basis for each
offered action. Accepting or withdrawing a match is explicit and records a
revision against those original IDs.

## Extensions

```sh
muzaiten extensions list
muzaiten extensions status [id]
muzaiten extensions install <archive> --signature <file> [--confirm-key <fingerprint>] [--adopt-local] [--allow-offline-activation]
muzaiten extensions install <archive> --confirm-unsigned [--adopt-local] [--allow-offline-activation]
muzaiten extensions online-checks on|off
muzaiten extensions check-updates [id] [--json]
muzaiten extensions install-update <id> [--confirm-key <fingerprint>] [--allow-offline-activation]
muzaiten extensions enable <id> [--grant <capability> ...]
muzaiten extensions update <id> [--grant <capability> ...] [--json]
muzaiten extensions connect <id>
muzaiten extensions remove-connection <id> <connection> <generation>
muzaiten extensions disable <id> [--acknowledge-backlog]
muzaiten extensions invoke <id> <action> [json-object]
```

Use `muzaiten extensions auto-update <id> on|off` to choose automatic installation
for a signed managed extension. The preference defaults to off and takes effect
while online checks are enabled. `extensions status <id>` shows the preference,
any update hold, and the version and reason for a rollback.

Online release checks default to off. `check-updates` reports newer signed
releases and any minimum-version hold. `install-update` downloads and approves
an update with pre-activation self-check and launch probation rollback.
`install` reads metadata from `<archive>.json`; pass `--adopt-local` after
removing a local manifest to migrate an existing local approval and saved
session, or `--allow-offline-activation` to allow a manual activation when a
declared self-check defers due to being offline. Status shows the
installed source and signing trust. See [managed releases](extensions.md#managed-releases)
for packaging, fingerprint confirmation and key rotation.

These commands target the running instance. `list` and `status` inspect helpers
without starting them. `enable` approves the current manifest and executable;
the helper runs as the current user without a sandbox. Repeat `--grant`
to approve supported optional protocol capabilities. When approved files change,
`enable` points to `update`. The update keeps the connection ID, saved sign-in
and previously granted capabilities that the helper still requests. Status
shows the approved and installed versions and whether the requested capabilities
changed. Older approvals can have an unknown version or capability comparison.
A helper reply of `needs_sign_in` or `auth_expired` appears as `needs-sign-in`.
Status includes the number of retired credential slots awaiting deletion. `connect` starts an
approved helper to open its connection. `remove-connection` retires the
association named by the ID and generation in `status`. Status also shows
capability readiness, local report backlog, per-connection work and credential
storage health. JSON output includes `secret_storage`. Choose the backend
in the Extensions dialog.
`disable` retains
reports and needs `--acknowledge-backlog` when any remain pending. `invoke`
submits an action and returns its request identity; an accepted request does
not mean that playback or a provider-side operation completed. See
[Extensions](extensions.md) and [the protocol](extension-protocol.md).

### Convert stored extension observations

```sh
muzaiten [--json] identity convert-extension-observations [--dry-run | --apply --confirm-digest <sha256>] [--extensions-path <dir>]
```

Converts legacy extension observation coordinates, resolves v29 collision groups,
retires fabricated artist lookup rows, quarantines invalid release keys
(`OLAK5uy_...`), flags legacy RGBA or unregistered `private-image/1` records, and
converges account-scoped extension observations onto public entities where the
store already holds public proof.

**Invariants and safety boundaries:**
- Existing MDM records (`entity`, `record`, `evidence`, `link`, `annotation`,
  `playlist`, `occurrence`, `history_listen`, and `ops_queue_doc`) are never
  edited or deleted, and retained `ops_observation_identity_v29` rows remain
  immutable. Retired v29 coordinates are indexed in
  `ops_observation_identity_v29_retired`, and resolved or retired v29 and
  active `scope=1` coordinate mappings are recorded in full (including
  `subject_kind` and `public_id`) inside `plan_digest`, the report
  (`resolved_collisions[].source_assignments`, `retired_v29_mappings`,
  `retired_coord_mappings`), and the durable `ops_command` audit receipt.
- Applied conversion state is stored in `ops_observation_identity_conversion`;
  dry-run planning reads only dedicated operational state and never consults
  `ops_command` receipts. Command receipts are audit-only, use chunked storage
  for large plans, and bound the stored JSON report payload (signaling
  truncation of verbose detail arrays via `report_truncated: true` while keeping
  summary counts and `plan_digest` exact).
- Promotion never runs on key grammar alone: an account-scoped row converges
  only when the store already holds public proof for the same coordinate (a
  `scope=0` coordinate, a held public listing from a checked catalogue
  observation or Mahaf import, or public catalogue evidence for non-listing
  entities). Unproved rows remain account-scoped and are reported under
  `counts.unproved_account_rows` and `unproved_rows`.
- Private metadata (`private-metadata/1`), likes, account labels, and
  credentials are never copied into `catalogue-metadata/1`.
- `--dry-run` is the default, opens strictly read-only, creates no lock file,
  and computes a deterministic SHA-256 `plan_digest`.
- `--apply` requires `--confirm-digest <sha256>`, runs atomically in one write
  transaction under the exclusive generation lease, records the applied digest
  in `ops_observation_identity_conversion` and an audit receipt in `ops_command`,
  and replays the stored receipt (`replayed: true`, `changed: false`) on
  repeated runs with the same digest.
- Anomalous groups (such as standing `rejected`, `retracted`, or `disputed`
  `same-as` heads, duplicate held public listings, or account coordinates
  pointing to a distinct held public listing) are skipped and reported under
  `anomalies` without blocking other groups; `plan_digest` commits to the exact
  reported anomalies.
- Exit codes: `0` on success, `1` on usage or storage error, `2` on `Busy` (a
  live instance holds the store), `StaleRevision` (digest mismatch or store
  changed), or `MigrationRequired` (store schema is older than v34).

**Operator flow (offline):**
1. **Close Muzaiten:** stop the desktop app and confirm no background
   `muzaiten` process holds the generation lease.
2. **Back up the store:** copy the active generation directory (including
   `core.sqlite*` and `history.sqlite*`) to a timestamped `0700` backup
   directory, and export a full private library bundle:
   ```sh
   cp -a "$GEN_DIR" "$BACKUP_DIR" && chmod 700 "$BACKUP_DIR"
   muzaiten export library "$BACKUP_DIR/pre-conversion-backup.mlb"
   ```
3. **Dry run and inspect:**
   ```sh
   muzaiten --json identity convert-extension-observations --dry-run > dry-run.json
   ```
   Review `plan_digest`, `manifests_loaded`, `counts` (including
   `unproved_account_rows`, `observation_pair_conflict`,
   `collision_groups_resolved`, `releases_quarantined_olak`,
   `artists_retired_fabricated`, and `skipped_unmapped`), `pair_conflicts`,
   `resolved_collisions`, `quarantined_releases`, `retired_artist_lookups`,
   `unproved_rows`, `skipped`, and `anomalies`. Confirm active extensions appear
   in `manifests_loaded` rather than `skipped_unmapped`.
4. **Apply with the reviewed digest:**
   ```sh
   muzaiten --json identity convert-extension-observations --apply --confirm-digest <plan_digest>
   ```
   Confirm exit code `0` and `"changed": true`.
5. **Verify the result:**
   - Re-run `--dry-run` and confirm `"planned_actions": 0`,
     `"already_converted": true`, and `"applied_sentinels"` contains the applied
     digest.
   - Export a sharing bundle (`muzaiten export library verify-share.mlb --sharing`)
     and validate it with `mdcheck check --profile <music-data>/profiles/org.muzaiten`
     and `mdcheck lint` (0 errors and 0 warnings on sharing exports; advisory
     lint warnings in private exports apply only to retained immutable legacy
     private records).
   - Start Muzaiten and verify rated tracks, radio flags, playlists, queues, and
     listening history. If unproved rows later gain public proof through
     catalogue browsing or import, re-running `--dry-run` and `--apply`
     converges them idempotently.
6. **Rollback (if needed):** close Muzaiten and restore the timestamped
   generation directory backup from step 2.

## Radio

```sh
muzaiten start-radio <path> | stop-radio
muzaiten start-artist-radio <artist>
muzaiten start-mix rediscovery | deepcuts
muzaiten radio-reasons                        # live pick explanations
muzaiten radio-weights get | set '<json>'      # active profile weights
muzaiten radio-weights save <name> | apply <name> | list | remove <name>
muzaiten radio-weights export <file> [--profile <name>] [--allow-learned] [--replace]
muzaiten radio-weights import <file> [--dry-run] [--replace]
muzaiten radio-learn [--dry-run] [--min-samples N]
muzaiten radio-genre ignore <genre> | unignore <genre> | list
muzaiten genre-alias set <alias> <canonical> | remove <alias> | list
muzaiten genre-report      # folded genre vocabulary stats
```

Starting and stopping radio, starting a mix, and `radio-reasons` require a
running app. `start-artist-radio`, `start-mix` and `start-taste-radio` answer
once the session's background preparation finishes: `radio: started` /
`mix: started` when it replaced the queue, `radio: unknown-artist`,
`mix: empty-pool` or `radio: unavailable-taste-seed` when it could not start,
and `canceled` when a later start or `stop-radio` replaced it first.
`start-radio` answers at once, since its seed starts playing immediately.
Tuning, learning, and genre curation also work offline. With a selected Core
generation, genre edits use the active owner when the desktop is running.
`radio-weights` edits the named profiles in
`radio-profiles.json`: `set` changes the active
profile, `save` snapshots it under a name, `apply` selects a profile, and
`list` and `remove` manage saved profiles. Changes take effect when muzaiten
next starts. `radio-learn` is suggestion-only: it saves a
`learned-YYYYMMDD` profile and never changes the active profile. See
[radio.md](radio.md) for the full engine guide.

`export` writes a canonical `muzaiten-radio-profile` version 1 JSON file with
the name, origin, weights and session decay, using the active profile unless
`--profile` names another. Learned or unknown-origin profiles require
`--allow-learned` because their tuning can reveal listening taste; unknown
origins are exported as learned. Existing export files require `--replace`; a
file or symlink that appears during the export is refused with the same error
and left unchanged.

`import --dry-run` prints the validated profile and whether a same-name local
profile exists, without writing or migrating stores. `import` saves it without
selecting it; a same-name profile requires `--replace`. These subverbs print
the contents they exchange. With `--json`, they return `ok`, `action`,
`dry_run`, `requires_replace`, `contents` and a `profile` object containing the
full exchange payload. `requires_replace` reports a name collision on import;
it is false on export. Existing radio-weight verbs retain their output shapes.
Files exceeding 64 KiB or failing strict format validation are refused without
changing the recipient store. No network connection is needed. Close a running
app before CLI import; import refuses while the app is open. Export and dry-run
can read saved profiles while it runs.

### Aggregate taste export and named radio seeds

```sh
muzaiten radio-taste export <file> --opt-in [--dry-run] [--decades] [--replace]
muzaiten radio-taste import <file> --name <seed> [--dry-run] [--replace]
muzaiten radio-taste list
muzaiten radio-taste remove <seed>
muzaiten start-taste-radio <seed>
muzaiten stop-radio
```

Export and its dry run require explicit `--opt-in` every time. `--decades`
adds supported decade shares. Export/import stdout is the canonical aggregate
JSON preview (also with global `--json`); disclosure and status use stderr.
Export writes those exact bytes unless `--dry-run`. Import previews before
saving, without selecting a seed or changing library/features/state databases.
A local seed name is required and kept out of the exchange file. Use dry run
to inspect the profile before importing; a same-name seed or existing export
file requires `--replace`. Imports are strict and bounded to 64 KiB, both as
received and once normalized to the export layout. The seed store holds at most
32 seeds and 4 MiB; an import that would exceed either limit is refused and
leaves the store unchanged.

`list` prints one local seed name per line, including with `--json`.
`remove` deletes a saved seed and prints nothing on success;
running/restorable sessions retain their snapshot until stopped. `start-taste-radio`
selects a saved seed through the running application's local IPC, and
`stop-radio` deactivates it. It prints `radio: started`,
`radio: unavailable-taste-seed` for an unknown seed or empty candidate pool,
`radio: canceled` when another start or `stop-radio` replaced it while it was
preparing, or
`radio: taste-seed-too-large` when the seed exceeds 64 KiB once the library's
genre aliases are applied. Pick reasons name the seed. Export/import/list/remove
work offline, without contacting an application or external service.

See [radio.md](radio.md#aggregate-taste-seeds) for contents, support floors and
scoring, and [data-safety.md](data-safety.md#aggregate-taste-profile-files) for
privacy and storage.

## Search and audio analysis

```sh
muzaiten search [opts] [text]        # client-side folded search / fzf picker
muzaiten semantic-search "<text>"    # CLAP text-to-library search
                                        #   [--limit N] [--no-cache]
muzaiten features-status             # features.sqlite coverage report
muzaiten duplicate-groups [--min-size N]
muzaiten pin-copy <group-id> <path> | unpin-copy <group-id>
```

Search details and query syntax: [search.md](search.md). The analysis
pipeline that produces `features.sqlite` (the in-app runner,
`muzaiten features`, and the optional CLAP embedder): [radio.md](radio.md).

Repeated `semantic-search` texts answer from a persistent query-vector
cache (`semantic-query.sqlite` under the cache directory) keyed by the
active model identity, skipping the provider process entirely; pass
`--no-cache` to force a fresh provider embedding. The cache is disposable:
deleting the file only costs the next query a warm-up.

## Scrobble backfill

```sh
muzaiten scrobble-backfill <listenbrainz|lastfm>   # import history / sync play counts
muzaiten scrobble-backfill status | cancel
muzaiten scrobble-backfill reset <listenbrainz|lastfm>
```

The same controls live under `History > Scrobblers` in the app. A completed
ListenBrainz import stops early once it pages into the already-imported
range, so listens later added *behind* that range are never revisited. Run
`scrobble-backfill reset listenbrainz` to clear the completed marker and
force the next import to re-walk full history (imported-listen dedup keeps
re-walks safe); `reset` is refused while a backfill is running.

ListenBrainz uses the session configured in **Scrobblers**. A start can return
`checking-credentials` while opening the selected storage. Use
`scrobble-backfill status` for the result. If the storage is locked or
unavailable, the resume cursor and explicit cancellation marker stay intact.
Last.fm count sync uses the saved username and application API key.

## Feature orchestration

`muzaiten features` is the native analyzer and optional-provider orchestrator
used by the app. Paths default through the same XDG/AppPaths rules as the GUI:

```sh
muzaiten features refresh --json
muzaiten features refresh --semantic --progress=jsonl
muzaiten features refresh --no-semantic --power background
muzaiten features status --json
muzaiten features status --semantic-only --json
muzaiten features doctor
muzaiten features indexes
muzaiten features model download --progress=jsonl
muzaiten features model download --components audio   # 285 MB, radio/analysis only
muzaiten features query "warm piano with brushed drums" --json
muzaiten features neighbors --force
```

Semantic analysis reads `analysis.semantic.enabled` from `state.sqlite` and is
disabled by default. `--semantic` and `--no-semantic` override one refresh
without changing the saved setting. Native-only refreshes do not discover or
start Python. `--provider PATH` overrides provider discovery.

`refresh --stage identity|features|all` selects native analysis phases.
`identity` computes per-file identity and scalars and groups duplicate copies;
`features` fills group scalar rows from an existing identity inventory;
`all` (the default) performs both. `--no-semantic` also skips the optional
provider phases.

`--power background|balanced|turbo` controls native worker count and process
priority; `--jobs N` overrides only the worker count. `--verbose` writes
per-file diagnostics to stderr. `--progress=jsonl` writes versioned phase,
progress, and one terminal result event to stdout; stderr remains diagnostic.
`--semantic-decode-workers N` sets the optional CLAP provider's concurrent
audio decodes for that refresh; omit it to use the provider default.
`--staging-bytes N` (suffixes `K`, `M`, `G`; `0`, the default, disables it)
lets a small reader pool stage upcoming files' compressed bytes in memory,
up to `N` bytes ahead of the decoders, which then feed ffmpeg from that buffer
instead of reading the medium themselves. It helps when the library sits on a
network mount, where reading the file is most of what a decode slot waits
for; on local storage it changes little. When the flag is absent the
`analysis.stagingBytes` setting in `state.sqlite` supplies the value. A
format that needs a seekable input (an m4a whose index trails the audio)
fails on the pipe, is decoded from its path once, and that extension is read
from the path for the rest of the run; the scan JSON lists such extensions
under `staging.fallback_extensions`, and its `timings.stage_wait` aggregate
shows how long decode slots waited for staged bytes.

Native analysis decodes each track whole and admits that decoded memory
under a budget. Before a track decodes it reserves its canonical PCM (from
the library's duration, or step by step as the output arrives when the
duration is unknown or understated) plus the analysis buffers that scale
with it; the reservation is returned when the track finishes, fails or is
canceled. `--decode-budget N` (suffixes `K`, `M`, `G`; default 1G; `0`
admits every track at once) bounds what the workers reserve together, so a
folder of hour-long mixes queues instead of decoding side by side. A
four-minute track reserves about 36 MB, so the default never holds back
ordinary music below about 28 workers, while two hour-long tracks (about
470 MB each) run at a time and a three-hour one runs alone. A track
whose reservation alone exceeds the budget is not refused: it waits until
nothing else is reserved and runs alone, so decoded memory stays within the
larger of the budget and one track. `--decode-ceiling N` (default 2G, about
6.8 hours of audio) is a hard limit on one track's decoded PCM: a stream that
passes it is stopped and recorded with status `oversized`, without a
duration, identity, fingerprint or features, and it is analyzed again only
once the file changes. When a flag is absent the `analysis.decodeBudgetBytes`
and `analysis.decodeCeilingBytes` settings in `state.sqlite` supply the
value. The budget covers decoded audio only; compressed staging
(`--staging-bytes`), the semantic provider and each worker's retained
analysis buffers (at most 16 MiB) are outside it. The scan JSON reports the
admission under `decode_budget`.
After the scalar-feature phase, counters describe stale representative groups,
not files. Provider embedding and neighbor events use the same JSONL stream.
When a representative has a fresh persisted per-file scalar row, the indexer
copies it into the group row without decoding audio. Missing or stale per-file
rows use the same resolved `--power` / `--jobs` worker count as file analysis,
then backfill the per-file cache. Feature-row writes remain serialized on the
indexer thread for SQLite safety. A feature-only run also avoids rebuilding
already-complete content groups. On normal changed-file scans, `phase grouping`
rechecks only the new or changed tracks and the previous groups they can split;
unaffected groups retain their connectivity and ids without pairwise
Chromaprint work. Initial scans and recovery from pre-existing ungrouped rows
still perform an exact full regroup. `phase grouping` remains in the progress
protocol and is normally instantaneous on an unchanged store.

`status` and `doctor` only read, and only a store that already has this build's
schema. They use a read-only connection and write nothing, including the
`dsp_version` that `muzaiten features-status` compares; they report the last
committed state without waiting for a running refresh, and work on read-only
media. They never create, initialize, migrate or rewrite a store. Any other
store exits 4 with one stderr line naming its state, path and cause; stdout
stays empty (no status JSON) and the semantic provider is not consulted:

| stderr | Store |
| --- | --- |
| `feature store absent: PATH does not exist` | Nothing exists at the path yet. Neither the store, its directory nor the default data/state/config directories are created; `refresh` creates the store. |
| `feature store unsupported: PATH has schema version N, older than this build's 5` (or `newer`) | Another schema version, a missing version, or this version with a missing table, an incompatible `features` table or a pre-v5 semantic table. The store is left as it is; `refresh` upgrades an older one. |
| `feature store unreadable: PATH: CAUSE` | SQLite could not open or read it: a damaged or non-database file, a directory, or missing permissions. `CAUSE` is SQLite's error. |

`indexes` adds the indexes this build defines to an existing store that lacks
them, such as a store last written before an index shipped, and nothing else:
it changes no rows, metadata or other schema. It prints the names it created
(`--json`: `{"created":[...]}`), or `indexes up to date` and writes nothing
when the store already has every index. It takes the writer lock as `refresh`
does and exits 5 while another writer holds it. Like `status`, it never
creates, initializes or migrates a store: an absent path stays absent, and any
store `status` refuses exits 4 with the same stderr line. `refresh` creates the
same indexes each time it opens a store, and the app runs `indexes` once,
in the background, when it starts with a store that lacks one; see
[radio.md](radio.md#audio-analysis-content-aware-tier).

`status --semantic-only` reports only the semantic provider: it resolves and
opens no feature store, prints only the `semantic` object, and asks the
provider for its status without a store path (capabilities, model, runtime and
device). It reads the saved provider path from `state.sqlite` read-only and
creates nothing; it exits 0 whether or not a store exists. It cannot be
combined with `--features`, and `doctor` does not accept it (exit 2). The
GUI's provider setup, model download and Analysis status provider checks use
it, so they work before a first analysis creates the store.

Both `muzaiten features status --json` and refresh JSON retain `featured_groups` as
the total number of existing feature rows and add `featured_fresh` /
`featured_stale` counts for the running build. `muzaiten features-status`
shows the same split and reports when the store's recorded DSP version differs
from the version expected by the installed binary. Missing or empty store
version metadata is displayed as `unknown`; row versions remain the authority.
`status` and `doctor` also list under `missing_indexes` the indexes the store
lacks (`[]` when it has them all); `indexes` adds them.

Rates and ETAs are phase-local. Exit codes are 0 success/no-op, 2 invalid input,
3 missing optional provider/model component, 4 operational failure, 5 lock
busy, and 130 canceled.
If a stop is observed immediately after native analysis completes, exit 130
still carries `"canceled": true` in JSON and JSONL output. Native counters can
describe a fully completed phase; its committed rows remain durable.

Refresh JSON may include feature-fill counters when that phase ran:
`feature_groups_processed`, `features_written` (includes NULL-scalar rows
written as current version), and `feature_groups_failed` (decode/analyze
exceptions that stay stale for a rerun). The inventory field
`featured_groups` remains the features-table row count, while
`featured_fresh` / `featured_stale` split that inventory by the version this
build expects. A stop that lands
during the features phase returns
`"canceled": true` and does not write the last-scan summary meta; completed
feature rows stay durable.

`--json` emits one terminal object and cannot be combined with
`--progress=jsonl`.

## Local scalar feature packs

```sh
muzaiten features pack export scalars.ndjson [--features PATH] [--dry-run] [--replace] [--json]
muzaiten features pack import scalars.ndjson [--features PATH] [--dry-run] [--replace] [--json]
```

`--features` selects the feature store; otherwise the application's resolved
data directory supplies `features.sqlite`. Both operations require an
existing schema-5 store and use the native feature-writer lock. Run
`muzaiten features refresh --stage identity --no-semantic` before importing
to establish current local audio hashes. Export reads each group
representative's own current per-file analysis, which identity refresh
writes, without analyzing audio, invoking a provider or using the network.
Groups without that analysis are skipped, and local rows whose hash or values
fail pack validation are skipped and counted as `invalid`.

`--dry-run` previews the fully validated operation without writing feature
rows or a pack file. `--replace` permits overwriting an existing export
file, or replacing current recipient group rows on import. Without it, export
refuses an existing destination and import counts current rows as skipped.
Import replaces stale rows, written by another DSP version, either way,
because they never enter scoring. Import requires exact representative decoded-audio
hashes and the running binary's scalar extractor/version. Other incoming
records are counted as mismatched, and local unmatched files/groups are
reported separately. Fingerprints and MusicBrainz IDs cannot authorize
adoption. Adopted current rows are skipped by the next analysis; a DSP
upgrade invalidates them normally.

Plain export prints and flushes the recording-identification disclosure before
writing; JSON reports include it in `contents`. Anyone with the same audio can
identify recordings in the exporting library. The strict v1 payload contains
no taste, history, paths, filenames, timestamps, ratings or embeddings.
Files are limited to 64 MiB and 16 KiB per line excluding the newline, with
a 213,044-record guard that permits every valid pack within the byte cap.
Export rejects a pack past these limits without creating or replacing a file.
Export refuses a file that appears during export without `--replace`.
Publication is atomic where the filesystem supports hard links; otherwise
exclusive creation makes the file visible while it is written, and a failed
write can leave that incomplete or unsynced file behind. A later export without
`--replace` refuses that file. Import
validates the entire file before store access and writes matching
rows in one transaction. Exit codes are 0 success/no-op, 2 invalid input,
4 operational failure and 5 writer lock busy. See
[features-schema.md](features-schema.md#local-feature-pack-format) for
the exact keys, NULL handling, report fields and rejection rules.

## Feature commands and related tools

- `muzaiten features` — native audio analysis plus optional semantic-provider
  orchestration. See [semantic-analysis.md](semantic-analysis.md), [radio.md](radio.md), and
  [features-schema.md](features-schema.md).
- `muzaiten-import` prepares playlist JSONL for the legacy generation.
  Its subcommands are `convert` and `youtube`.
  [Legacy playlist JSONL](playlist-import-jsonl.md)
- `muzaiten-features-clap` — optional protocol provider installed separately.
  It is not a human-facing CLI; invoke it through `muzaiten features`.

## Private recovery checkpoints

To review an existing archive without starting a player, run
`muzaiten checkpoint discover /absolute/private-directory`. Use the
reported identifiers with `checkpoint inspect` before choosing a restore
target. Keep the original archive and any surviving databases intact.

`muzaiten checkpoint advance /absolute/private-directory` captures the selected
isolated Core and History generation. Use an existing owner-only folder and the
same isolated environment used for offline library commands. The runtime and other profile owners
must be closed to let the offline command acquire the generation lease.
The command prints the published frontiers, generation digests and capture metrics
as JSON. An unchanged cut reuses its existing manifest. Genre alias edits and
radio exclusion edits in the selected generation can advance the Core frontier
on their own.

`advance` keeps its capture inventory in local, temporary SQLite storage. Each
lineage has one owned publication slot. The next writer reclaims interrupted
staging under the lineage lock. A candidate becomes the current recovery point
when the manifest selects it. Prior published segments and manifest archives
stay available.

Completed native listens keep the held occurrence ID even when its queue place
has since been removed. A checkpoint carries that ID in the standard listen
field if the segment or a verified ancestor defines the place. If the capture
has no portable definition, it retains the identity in a recovery extension
in the private carrier. Previously published sidecar-only listens retain their
original encoding when the chain advances or compacts. Private checkpoints
also hold scoped portable extension passages and unapplied playlist proposals.
The [recovery carrier contract](music-data-codec.md#private-muzaiten-recovery-extensions)
describes how to decode their original identities and source coordinates.

`muzaiten checkpoint compact /absolute/private-directory` consolidates the
published chain into a standalone root when the effective holdings can be
represented in one draft-4 document. Some references to retired sections need
the ancestor that defined their target. If standalone verification fails for
that reason, the command reports the refusal and retains the verified chain.
Further changes can be published until the chain reaches 16 segments. At that
limit an unchanged cut can reuse the manifest and a dirty cut requires a
lossless standalone root before publication can advance.

`muzaiten checkpoint verify /absolute/private-directory INSTALLATION CORE_ORIGIN HISTORY_ORIGIN`
uses the lineage in the publication reply to verify the exact chain from a
fresh process. Neither source database is required.

`muzaiten checkpoint discover /absolute/private-directory` finds published
lineages with no profile or source databases. Its JSON lists each installation
and pair of origins, the state of its current manifest, and the best verified
points. A point includes its exact tip generation and MLB trailer SHA-256,
Core, History and pair frontiers, and capture time. `local_listener: null`
means the verified headers did not identify the listener.

A `current` point verifies through the current manifest. A `retained` point
verifies through a complete previous manifest. A `prefix` point verifies an
earlier cut in a manifest's chain and has no separate completion time. When
the current chain is damaged, `unverified_current_suffix` identifies the
segments from the first failure onward. A point's `unrecovered_suffix` lists
the segments beyond that selected tip through `suffix_through`. A `null`
suffix means the available manifests cannot establish the difference. Several
points can appear when their verified cuts cannot be ordered.

To identify a point explicitly, pass its lineage and `tip` values to
`muzaiten checkpoint inspect /absolute/private-directory INSTALLATION CORE_ORIGIN HISTORY_ORIGIN GENERATION SHA256`.
Inspection verifies the requested generation and lowercase digest again.
Discovery and inspection only read the recovery folder. They exit with
status 3 on a resource limit, 4 if publication changed the folder during
the read, and 130 on cancellation. Inspection exits with status 1 if the
requested point cannot be verified.

Use the exact inspected choice to restore your own library into an isolated
profile. The destination must be absent and its parent must be an existing
owner-only directory. Use a path outside the source folder and the running
profile.

```sh
muzaiten checkpoint restore /private/recovery INSTALLATION CORE_ORIGIN HISTORY_ORIGIN \
  GENERATION SHA256 /private/rehearsal/restored OPERATION_ID --own-library
```

Use `--accept-prefix` when the choice omits a known or reported suffix. Supply
`--listener LISTENER_ID` for a checkpoint whose verified headers do not identify
the local listener. Choose a stable operation ID for this destination using
letters, digits, hyphens or underscores. If the reply is lost, repeat the same command to recover its original receipt and installed IDs.
The installed generation and listener appear in the JSON reply. Select the new
pair in an isolated process using `MUZAITEN_STATE_ROOT` set to the destination and
`MUZAITEN_STORE_GENERATION` set to the returned `installed.installation`.

Restore verifies the selected chain against the checkpoint budgets, including
512 MiB of serialized input, 2 GiB of decoded input and a 1,280 MiB verifier
memory budget. It stages the entire chain in a temporary SQLite database
with a shared 2 GiB limit for records, identity witnesses and indexes.
Writable admission uses records of up to 1 MiB and requires additional
space for the staged Core and History pair. A verified point can still
exceed a restore stage or writable admission limit.

The command publishes the complete profile via a no-replace directory rename
and writes `data/generations/selected.cbor` pointing to the installed
generation. Cancellation before the rename leaves the destination absent.
Before allocating the staged pair, the restore records its exact staging
directory, destination name, device, inode and minted generation under the
destination parent lock, using a per-destination ownership record when another
destination already holds an ownership slot in the same parent. A subsequent
retry reclaims only that destination's verified interrupted stage while
preserving already published destinations, sibling destinations' stages and
unrelated neighboring directories, then builds a fresh pair or returns the
published outcome.

To preview restoring a verified checkpoint into an existing isolated profile or
the ordinary XDG installation without modifying either the source or
destination:

```sh
muzaiten checkpoint preview /private/recovery INSTALLATION CORE_ORIGIN HISTORY_ORIGIN \
  GENERATION SHA256 </private/rehearsal/profile | --ordinary> [--prior-generation LOCALGEN] [--accept-prefix] [--listener LISTENER_ID]
```

Pass `--ordinary` instead of a combined root path to target the configured
split-XDG installation (`XDG_DATA_HOME`, `XDG_STATE_HOME`, `XDG_CACHE_HOME` and
`XDG_CONFIG_HOME`, plus `[paths]` overrides in `muzaiten.conf`). `--ordinary`
refuses to run when isolated or per-directory CLI/environment overrides diverge
from the ordinary installation.

Preview is strictly read-only. When `--prior-generation` is omitted, it reads
`data/generations/selected.cbor`. The JSON output reports the current local
listener, whether the verified source header identifies its local listener
(`source_listener_known` and `source_listener`, which is `null` when unknown),
all observed local and source listeners with roles (`local`, `source_local`,
`foreign` or `unknown`), personal ratings and preferences (distinguishing
equal scores, competing heads and causal resolution), foreign annotations that
stay outside local ownership, and listen counts. The `genre_curation` field
shows which radio genre aliases and exclusions the activated library will use.
A checkpoint that captured those settings supplies its complete set, including
an explicit clear. `replace_prior` means this set differs from the existing
library’s set. A checkpoint that omitted the setting preserves the existing
set (`keep_prior`), or reports `uncaptured` if neither library has one.

To activate a verified checkpoint into an existing isolated profile or the
ordinary XDG installation as a fresh generation while preserving the prior
generation untouched:

```sh
muzaiten checkpoint activate /private/recovery INSTALLATION CORE_ORIGIN HISTORY_ORIGIN \
  GENERATION SHA256 </private/rehearsal/profile | --ordinary> PRIOR_GENERATION OPERATION_ID --own-library \
  [--link-listeners | --keep-separate] [--accept-prefix] [--listener LISTENER_ID] \
  [--bridge-successor ADOPTION_GENERATION]
```

Activation pins the exact source digest, prior generation and operation ID.
When the source and local listeners differ or the source listener is unknown,
the caller must explicitly confirm `--link-listeners` (adding `--listener ID`
when the source header omits its local listener) or `--keep-separate`. Only an
explicit `--link-listeners` confirmation mints an accepted `same-listener`
link, and foreign listeners remain strictly separate. Activation refuses with
exit status 4 while a running `muzaiten` instance holds `state/muzaiten.lock`,
a process holds the state directory lease or a coordinator holds the prior
generation lease, and refuses stale confirmations whose `PRIOR_GENERATION` no
longer matches `selected.cbor`.
For a legacy adoption, add `--bridge-successor` with the `legacy_adoption`
generation returned by the used-installation preview. The new generation
keeps the local delivery ledger and the prior generation keeps its edits.
The successor has its own recovery-folder choice. Legacy rollback and
resume require their original selector and refuse to replace a successor.
An exact retry with the same pinned arguments and `OPERATION_ID` replays the
published activation receipt. Open the activated generation in an isolated
process by setting `MUZAITEN_STATE_ROOT` to the profile and
`MUZAITEN_STORE_GENERATION=selected` (or the returned `installed.installation`).
An ordinary split-XDG installation opens its selected generation automatically
on launch without setting `MUZAITEN_STATE_ROOT` or `MUZAITEN_STORE_GENERATION`.
For an offline review, pass the recovery directory directly to `checkpoint
discover`, then use the exact lineage, generation and digest with `checkpoint
inspect`. `restore` targets a fresh isolated root. `preview` and `activate`
address an existing closed installation. [Umber's checkpoint dialog](data-safety.md#recovery-points-for-an-isolated-installation)
supports verification and restoration to a separate destination.

To inspect a single surviving `core.sqlite` or `history.sqlite` file against a
verified checkpoint cut without activating a profile or modifying the surviving
store, run:

```sh
muzaiten checkpoint survivor /private/recovery INSTALLATION CORE_ORIGIN HISTORY_ORIGIN \
  GENERATION SHA256 /private/survivor/core.sqlite [--expect core|history] [--accept-prefix] \
  [--max-changes N] [--max-pending N] [--scratch /private/scratch] [--lease /private/gen.lock]
```

The command requires no active profile and no selected writable pair. It refuses
active writers before creating any temporary copy, builds a private closed
working copy in disk-backed scratch storage (`--scratch`, or a private
`muzaiten-survivor-scratch` folder under `XDG_CACHE_HOME` / `~/.cache`), and
never writes, adopts or splices the surviving store (`splice_permitted` is
always `false`). The JSON report matches `checkpoint inspect` for the selected
cut, reports `relation` (`at_cut`, `ahead_of_cut`, `behind_cut`,
`conflicting_lineage` or `divergent`), summarizes exact change and in-flight
totals independent of sample caps, and omits private write-acknowledgement
tokens and raw commands. Pass `--accept-prefix` when the selected cut omits a
later suffix. Exit status is `0` on completion, `1` on verification, path or
argument refusal, `3` on a resource or output-cap limit, `4` when an active
writer owns or mutates the surviving store, and `130` on cancellation. See
[checkpoint-survivor.md](checkpoint-survivor.md) for the full comparison rules.
