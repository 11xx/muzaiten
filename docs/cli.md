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
no separate desktop control endpoint. With `--wait`, `instance` and
`startup` wait for the desktop to accept connections. The same timeout
covers connecting and receiving the reply.

```sh
muzaiten instance --wait --timeout 15000 --json
muzaiten startup --wait first_meaningful_frame --timeout 15000 --json
muzaiten ui state --json
```

- `instance` reports the desktop PID, profile hash, version, startup status,
  tray presence, runtime socket and ownership. `owns_runtime` identifies an
  automatic child. An attached desktop reports `remote_runtime` and a null
  `null_sink` because it cannot infer the daemon's output from its environment.
  `runtime_state` reports [the link to the runtime](umber.md#when-the-runtime-goes-away).
  Without a runtime, `muzaiten runtime status --json` exits with status 1 and
  reports `running` as false with the selected profile and store generation.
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

### Stop a profile that will not quit

Run `muzaiten quit --force` with the same profile options as the window.
It also stops a standalone player and its helpers. Use it when an ordinary
quit fails or leaves a player running. A forced kill can lose recent changes.

The command asks the window and player to shut down, resuming suspended
processes if needed. It waits up to 5 seconds, sends SIGTERM to remaining
processes and allows 8.5 seconds for the player to finish closing its stores.
It then sends SIGKILL to survivors and waits up to 1 second for exit.
The default wait budget is 14.5 seconds. `--timeout MS` changes only the
initial wait (0 to 3600000 ms). The command always waits for exit.

On Linux, the command checks profile locks, local socket peers and process
identities. It refuses to stop a maintenance operation or an owner it cannot
verify. Exit status 0 means the profile stopped or was already idle.
With `--json`, each entry in `stopped` reports the role, PID and last
shutdown step (`asked`, `terminated` or `killed`). An idle profile returns
an empty list and a message.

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
`--attach-runtime --start-runtime` survives detachment. **Help > Quit** and the tray's
**Quit** both stop playback and the runtime.
See [Umber lifecycle](umber.md#system-tray-and-shutdown-lifecycle).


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

Use this offline command when older extension listings and recordings still
have separate identities. A normal writable start prepares Core schema 34.
Changing observation coordinates is a separate, explicit operation. Earlier
builds that support only schema 33 cannot open a schema 34 store.

Close the desktop and runtime. Keep a verified private copy of the complete
generation, including both Core and History, before applying a conversion.
The preview requires a readable matching pair. It reads the installed
extension manifests by default. Use `--extensions-path <directory>` for a
specific set of manifests and use the same directory when applying.

```sh
muzaiten --json identity convert-extension-observations --dry-run
```

The default mode is a read-only preview. Check `manifests_loaded`, `counts`,
`resolved_collisions`, `unproved_rows`, `skipped` and `anomalies`. Store the
report privately. It can contain local paths and account identifiers.
Review the proposed assignments for old coordinates, retired artist lookups
and quarantined release keys. A syntactically valid key alone cannot prove a
public identity. Unproved account observations remain private. A disputed
pair or conflicting public listing can prevent an entire group from merging.

Use the exact `plan_digest` from the reviewed preview as `$digest`.

```sh
muzaiten --json identity convert-extension-observations --apply --confirm-digest "$digest"
```

The writer checks the plan again under the exclusive generation lock. A
changed plan requires a fresh preview. Exit status 2 indicates a busy store,
a stale plan or a required migration. Status 1 indicates a usage or storage
error. Check the reported reason before retrying.

The transaction preserves the original records, saved account bindings,
playlist occurrences and listens. It adds links and updates the active
lookup tables. Retired mappings remain available for provenance. The applied
plan and audit receipt are stored separately. Repeating the same confirmed
operation returns the original receipt with `replayed` true. A large receipt
can have `report_truncated` true. Its counts and digest remain exact.

Run another preview to check the remaining work. New evidence from imports
or catalogue browsing can qualify additional matches. If the result needs
recovery, keep both stores together and follow the
[recovery guide](data-safety.md).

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
