# Synthetic legacy bridge binding

`tests/bridge/check_bridge.py` launches `legacy_bridge.py` with
`test_legacy_bridge_caller` as the native helper, then invokes the caller
to reopen the pair. The converter turns
a generated legacy profile into one private MDM draft-6 root Music Library
Bundle and opens a new isolated Core and History generation from that file;
release publication gates exercise the live CLI migration and cutover flow via
`test_legacy_source` and `test_legacy_migration_e2e`. The bridge target is part
of the test build. Its input contract covers synthetic stores and its output has
no public compatibility lifetime.

## Capture and identity

These versions describe the synthetic input. [Production preparation](#production-preparation)
accepts Library 19 or 20, Playlists 4 or 5, History 8 or 9 and State 1.

| Owner | Admitted schema | Specimen binding |
| --- | --- | --- |
| `Database` | Library 19 from `schema_migrations` | Local tracks, file links, rating snapshots, scan observations, pending mirrors, and track flags. |
| `PlaylistDatabase` | Playlists 4 or 5 from `schema_migrations` | Native playlist rows and ordered occurrences, including a missing item and repeated membership. |
| `ListenHistoryStore` | History 8 or 9 from `meta.schemaVersion` | Completed listens, playback events, rating acts, provider observations, and aggregate playcounts. Delivery rows have a separate private preview. |
| `SettingsStore` | State 1 from `meta.schemaVersion` | Current queue structure and cursor, saved queue snapshots and their source playlist. |

The private occurrence extension retains each source playlist row. A schema 5
row carries its `scan_missing` flag, which distinguishes a scanner-marked
absence from a manually missing occurrence. Schema 4 supplies no such flag.

The fixture supplies the exact four database files and the associated synthetic
media. The profile lock coordinates fixture ownership. Legacy app and offline
instance claims use `IpcSocket::lockPath`. SQLite uses separate rollback and WAL
locks. The specimen holds the synthetic profile lock and reserves SQLite's
Linux unix-VFS writer and checkpoint byte ranges across all four files while
copying them. It refuses an app instance marker, another writer or checkpoint,
a rollback journal, and a WAL without its index. It copies the main file and its
WAL and verifies source hashes and mtimes before releasing exclusion. The copies
rebuild their WAL indexes and undergo SQLite integrity, foreign-key and version
checks. Any source or version refusal precedes bundle publication. Library
schema 18 requires the preparatory release on a separately verified copy.
The capture is specific to a closed synthetic profile. A product cutover needs
verified exclusion for all legacy owners and its own crash and recovery gates.

Tag verification reads the exact relative location of a local path or decoded
file URI in the captured media directory. A missing source file stops the
conversion, including when another directory contains a namesake.

The lineage supplies a single assignment namespace. Absolute local paths and
equivalent file URIs resolve through one map to an assigned recording and file.
Conflicting duplicate keys are refused. Canonically equivalent source paths do
not create new entities, while distinct files do. Every playlist place, saved
queue place, listen and playback event retains its own source identity. A
repeated conversion of the same synthetic cut and lineage produces identical
bundle bytes. Changing the admitted content produces a different export
generation. A new reading or revision has its own identity while previously
captured immutable facts keep their original IDs. Reordering saved playlist
rows keeps their occurrence IDs and produces a different playlist revision.
Queue slots lack row IDs, so their occurrence identity includes their
position and original file coordinate. The local destination generation has
a separate identity.

## Imported history

A keyed History 9 row retains its source, account, provider coordinate and
private evidence as a byte string containing UTF-8 JSON. History 8 rows and upgraded rows with empty coordinates
retain their database row IDs in a bridge lineage. They carry the available
display and recording evidence. The number and provenance of rows discarded
before capture are unknown. An imported row or aggregate baseline creates
zero delivery rows. Baselines remain private evidence on a history lineage.

## Rating reconstruction

Traverse History rating events in their original row-ID order for each
assigned recording. A new event can supersede its immediately preceding event
when the preceding resulting explicit value equals the recorded old explicit
value, including a clear. A mismatch leaves separate heads. Legacy event
timestamps and mutable row timestamps come from different owners. Equality of
values can explain a snapshot without identifying separate event IDs as copies
of an act. Different event IDs survive, including identical successive
re-ratings. Duplicate snapshots at equivalent path coordinates are refused.

The legacy observer uses the production effective-rating read. Pending, failed
and blocked mirrors overlay the explicit user value. Outside that overlay the
legacy read prefers a scanned value. The bridge preserves that observed outcome
as evidence and independently computes portable rating heads.

| Case | Binding |
| --- | --- |
| 1 | A current row equal to the only terminal head is an explained snapshot. Reuse the terminal revision. |
| 2 | A terminal clear explains an absent current row. Retain the clear revision. |
| 3 | Absence without a clear supplies no current assertion. Retain any independently evidenced events. |
| 4 | An eventless current row creates a snapshot revision. It has no user edit ID. |
| 5 | A current row matching one of multiple terminal heads leaves the competing heads visible. |
| 6 | An unexplained current value remains an independent revision. Retain the old events, current row, raw tag and pending mirror with per-subject disagreement reasons. |
| 7 | A witnessed MusicBee-compatible raw 85 with a scan value of 90 and no explicit event, current state or pending contradiction recovers exact 85 as an observation. It creates no edit, conflict or mirror job. |
| 8 | A separately witnessed completed explicit 90 with raw 85 keeps the explicit head and raw evidence. It requires preview resolution before a corrective mirror. |
| 9 | Missing pending state alone leaves completion unknown. It grants no license to infer either completion or a new edit. |
| 10 | A stale raw tag against a clear retains the raw evidence and the clear. |
| 11 | An unknown scale retains the original key, string and scale disposition. It supplies no exact numeric revision. |

Rating context is attributed to its original event revision and contains the
old explicit and effective values, surface and radio context. Radio exclusion
and learning suppression are separate annotations on the provisional
recording for each file under the pinned Muzaiten profile. The file-specific
origin of each flag remains in the library-row evidence. This bridge leaves
effective flag behavior after grouping to the consuming port. The completion
witness is supplied by the synthetic fixture, independently of the absence of
a pending row. A product bridge still needs an admissible source for that
witness. Raw MusicBee values are read from the copied media. Other decoded tag
scales require separate mappings.

## MusicBrainz authority

| Case | Binding |
| --- | --- |
| 12 | FLAC, MP3 and Opus copies retain assigned IDs. Complete-bucket evaluation yields the same members, decision and reasons across all six arrival orders and a batch. |
| 13 | Two independently accepted components require reconciliation. A prior alias generated by this rule supplies no independent destination. |
| 14 | Missing duration, an incompatible pair or a standing negative prevents acceptance for the whole bucket. Recompute and retract only this rule's derived edges. |
| 15 | A single path/URI assignment binds library, playlist, history and state references. |
| 16 | Committed rows still in the WAL participate in the cut. A main-file-only copy lacks those rows. |

A tag can state a candidate external key for its assigned holding. The
authority-derived UUIDv8 is reserved for the authority's own record. A genuine
authority response or portable import supplies that member and its provenance.
A repeat fetch of the same canonical key reuses its ID. An installation
qualifies that member's own trusted, accepted, non-private-derived key and
separately accepts the alias before the member can become representative. An
untrusted claim stays untrusted. An eligible component permits a named
acceptance act only when the complete bucket qualifies. All proposed members and the eligible destination require known durations.
The fixture reads those durations from the reopened Core metadata view. It
rejects the incompatible duration in the imported authority record and
qualifies the group after a trusted catalogue observation corrects it.
The symmetric fixture heuristic allows each pair a difference of up to the
greater of three seconds and two percent of the shorter duration. Test
acceptance applies this threshold and requires a well-formed external key. A tag-only bucket remains a candidate. Re-evaluation preserves independent acts, stable held
references and original playback and playlist facts. The bridge opens synthetic
source audio read-only and its binding actions have zero tag writes.

The native Core preview is exercised against the converted recordings and
synthetic authority import alongside the independent Python bucket model.
Its caller supplies specific current file captures and separately attributed
decisions. The receipt includes the frontier, qualified endpoints, source
evidence, and exact alias proposals. The placement owner establishes current
bucket completeness and revision ownership before applying the proposals.
See [Recording-MBID binding preview](core-store.md#recording-mbid-binding-preview).

## Local move and restored binding previews

`org.muzaiten.local-move/1` takes a checked former local source and completed
placement walks of the relevant selected roots. The former source identifies an
exact file version, an independently accepted `file-of` endpoint and a held
recording with a compatible duration. A track endpoint also identifies its held
edition and has an accepted `plays-recording` link to that recording.

A move requires that the old locator was retired by an acknowledged, complete
walk of the original root, and is still absent. The old and current roots are
checked by device and inode. A new locator must have its own file ID. The
preview examines the positive placement deltas from the relevant walks and
requires one surviving candidate. Precise size and nanosecond mtime connect a
read to its placement version. Title, performer, edition label, date, track and
disc, duration and stated recording, release and track identifiers can reveal
disagreements. Identical descriptors or signatures leave a candidate when
exact content evidence is missing.

The content witnesses are private SHA-256 of the whole file, or SHA-256 of one
complete stereo 16-bit little-endian PCM stream in standard RIFF/WAVE at its
native rate and left/right order. The PCM witness includes its rate and frame
count. That comparison tolerates a metadata edit while preserving channel and
sample identity. The feature index's mono digest and approximate fingerprints
provide no qualification. Reads use the native pathname relative to a checked
root, reject symlinks and verify the opened file and locator again. The preview
examines up to 64 changed placement coordinates and streams up to 32 MiB for
proof. An unchanged enumeration produces no move candidates.

`org.muzaiten.restored-binding/1` can confirm an unchanged local source when its
in-process proof and original binding are still current in the selected
generation. It can display a locator candidate from a private carrier, including
the exact carried file and link IDs. A B0 bundle records portable provenance.
Its locator and second-resolution signature cannot establish the local
installation's placement, and the preview does not open the carried URL.

Both previews read a committed Core cut and check the private writer stamp as
well as the catalogue frontier. A new placement transaction can stale a plan
without advancing the catalogue frontier. A cancelled, partial or unavailable
walk supplies no completion proof. Preview results leave existing file IDs,
acceptances and listening references in place. The scanner writer must
establish the authoritative capture set, rule revision ownership and
commit-time preconditions before applying a plan. Local file reads and previews
do not write tags or queue reports.

## Restore and host state

The production codec seals the root, and the native strict reader checks the
private bytes before publication. The checked restore uses the domain
coordinator to admit the scoped Core and History records, then reopens the
generation and compares the original record bodies and active rating views.
The isolated scanner can apply the restore policy after a selected prior
local generation affirms the carrier's original file and link records.
The selected destination must independently verify its current native
locator and content before it can publish a playable source. See
[Private binding writes](domain-coordinator.md#private-binding-writes).
Portable origins grant no installation trust. The specimen selects its bridge
origin explicitly when comparing rating values. Repeating into another fresh
generation retains source generation, digest and the same scoped dispositions.
An occupied target is refused.

Playlist and queue sections retain membership, occurrence order, source
playlist, and the matching cursor or structure fallback in the verified
carrier beside the restored stores. Extraction exercises the actual carrier.
Production conversion checks the restored playlists, current queue and saved queues.
The Core writer accepts the rating revisions and recording-scoped evidence.
Evidence owned by an annotation revision, including exact event residue and
rating context, remains in the carrier with its original subject.
Playback evidence retains actual source fields where mapped. Duration,
completion and shuffle for the synthetic playback row survive as original
evidence, with completion represented by its round-trip decimal string in
residue. Separate cases cover imported listens and aggregate counts.
Radio telemetry, catalogue mirrors, unrelated settings, credentials and
analysis fall outside this specimen.

The presence of `scrobbler_session_routes` is determined from the library
schema objects independently of revision 19. The private preview keys owed
rows by permanent destination and original listen. The completed delivery
migration makes per-destination rows authoritative, so residual flags cannot
revive an obligation. A missing marker leaves the legacy flags eligible for
the original migration with existing per-destination rows taking precedence.
The preview distinguishes legacy
fallback, a protected slot, a disconnection tombstone and a memory-only route
which has no credential after restart. A legacy sent flag is a legacy mark.
The fixture exercises the same installation's original encrypted vault
namespace on a separate synthetic library and probes a different installation.
A portable restore defers every obligation and carries no private route,
slot, account or credential. The generation switch, rearming executable work
and deciding when an original installation resumes delivery belong to the
recovery and scrobbler ports. Cross-check actual transport routing and owed
rows with the host scrobbler fixtures.

The case matrix and negative controls run from
[`check_bridge.py`](../../tests/bridge/check_bridge.py). The independent
[legacy parity observer](../../tests/legacy_parity/README.md) exercises the app's
scan, playlist, history and save paths.
[Music-data codec](music-data-codec.md) documents the file readers and extract.
[Domain coordinator](domain-coordinator.md) documents the restore writer's
paired-store boundary.

## Production preparation

[`legacy-bridge prepare`](#prepare-an-isolated-legacy-conversion)
consumes a closed capture of library 19 or 20, playlists 4 or 5, History 8 or 9
and settings 1. SQLite foreign-key checks and explicit ownership checks
cover playlist parents and delivery parents. A missing media locator
retains the occurrence or history row with its available evidence.

The workspace binds assigned IDs to one source profile, independently of
the cut digest. A cut records its capture and operation identity and the
generation and writer identities of the reopened pair. A guarded live tag
read records its file witness in the private workspace. Captured raw values,
legacy display values, rating revisions and pending mirrors have separate
evidence. An absent pending row establishes no completed write. Stated
MusicBrainz keys remain candidates, and distinct files keep their IDs.
Legacy ratings and flags supply their own assertions. A listen, skip or
numeric rating supplies no explicit like or dislike.

The isolated pair retains ordered playlist and queue occurrences, queue
cursors, imported-listen provenance, separate play events, rating context
and radio flags. The selected catalogue carries the legacy scan, missing,
and error states, dates, stated identifiers, and captured genre and media
tags. [Carried files](#carried-files) serve playback before a scan. Album ratings and aggregate playcount baselines
remain private evidence. The facts reader shows their original keys and
values alongside any same-spelling candidate editions. A legacy album rating
belongs to an album artist and a title, so a listing shows it on every album
with exactly these names. It becomes no annotation of a release and is never
shared. A rating or a clear given in the adopted library replaces it for that
album. An album whose names change no longer shows it. Baselines remain separate from listen events.
MPD catalogue rows are rebuildable and omitted from the pair. The report
counts published and unpublished batches separately.
Source playlist web locators remain in the legacy profile.

History 8 and unkeyed History 9 rows keep the original local row identity
and a bridge witness. Qualified History 9 rows use the source, account,
and provider row as their assignment coordinate. Rows with the same
spelling and timestamp keep independent identities and recorded local
matches. Private evidence carries the original bounded provider JSON
as bytes, preserving fractional numbers and explicit nulls.

The private workspace retains destination references and reported route
states by original listen. Prepare admits zero executable delivery work.
Credentials and protected route slots remain with the original installation.
Confirmation seeds a private operational ledger from the closed source.
Its legacy key binds the original listen row and permanent destination.
The selected and rolled-back runtimes consult this ledger for acknowledgements.
Protected credentials continue to use the original vault or keyring
namespace. Locked routes wait for unlock, disconnected routes stay
disconnected, and session-memory credentials expire at restart. Portable
copies carry observations and cannot start delivery in another installation.

## Upgrade without a review

`legacy-bridge upgrade` runs capture, preparation, comparison and confirmation
in one call. The code is `LegacyUpgrade::run`. It has no console: it takes a
profile, a progress callback and a stop callback, returns a typed outcome, and
may run on any thread. The caller must not hold a `StoreGeneration` opened for
library use. A caller that already owns the instance lock says so with
`instanceOwned`.

The steps, receipts and generation layout are those of the reviewed commands,
with these differences:

- The workspace is `legacy-upgrade/workspace` in the profile's data directory,
  so publishing the pair is a rename. The receipt's `input` carries
  `"unattended": true`, and the operation starts with `upgrade-`.
- Older schemas are migrated on the private copy by the classes that own them.
  The classes create missing tables again, so every table that the found
  schema guarantees is required first. A missing table, an empty file, a
  journal without its database and a schema newer than the build are refused by
  name. The digest and the delivery lineage describe the originals as they were
  captured.
- Library schemas before 6 have no State database. The queue, the playback
  state, the MPD connection, and the view and file explorer settings are
  copied from the library into the private State copy, where a value that is
  already present wins.
- A database the profile never had is created empty first, complete under its
  final name or absent.
- Rating tags are read below every enabled library folder that is present. A
  file that changes after it was read does not stop the switch. A tag becomes
  an exact rating only when the file's change time precedes the recorded scan.
  Otherwise another file may have taken its place, and the tag is kept as
  evidence.
- Free space is compared with an estimate from the size and row counts of the
  databases before any of them is copied. It includes the databases to create,
  the delivery ledger and its verification copy. The file system of the State
  directory is checked too. A run removes its own leftovers before it measures,
  and `--check` counts the working files as free. Missing space is a refusal at
  every step, with the reason `space` or `disk-full`.
- Library settings whose names end a word with a kind of secret, such as
  `token`, `password` or `api-key`, stay behind. `mpd.password` is a State
  setting and is copied: it is already in the older State database of the same
  private profile, and MPD clients would be signed out without it.
- Both sides are counted while the originals are locked: files, explicit
  ratings, `never_radio` and `no_learn` flags, playlists, playlist places, queue
  places, listens, settings, library settings, radio weight profiles and
  waiting deliveries. Settings are compared by value. A difference fails the
  upgrade with the reason `counts-differ` and names the number, or the first
  setting that would be lost.

Publishing `selected.cbor` decides which library opens. A run that finds an
adoption receipt of its own operation without a selection finishes that switch
from the same cut. When the cut changed, the finish fails or the selection may
already have been published, it moves the unselected pair back into the
workspace, removes the receipt and converts again. A failed or stopped run does
the same without converting. An adoption begun with `confirm` is left to that
command. Any other interrupted run is started again.

A missing `selected.cbor` proves nothing about the pair. The pair is moved only
with all of this evidence, and stays in place with the reason
`unproven-switch` otherwise:

- the adoption receipt says `"unattended": true` and names this home and this
  workspace,
- `state.json` names the operation and the generation of the receipt. It is
  written before the switch begins and removed after the selection,
- there is no selection, rollback or settled receipt,
- the generation directory is the one that was prepared, and the pair has the
  seal of its preparation,
- the bridge runtime was never opened. `conversion.runtime` in `state.json` is
  `unpublished` until just before the selection is published, and a stamp of the
  runtime's files from then on. A value that is missing or malformed proves
  nothing, and that runtime is not written again either.

`withdrawLegacyPair` holds the locks of the workspace, the generations
directory and the generation while it checks and moves. A busy lock ends the
run and leaves the switch for the next one. A generation without an adoption
receipt or a selection is left in place in the same way.

The selection is read as the player reads it. Before the run reports that the
library is on the new storage or cleans up, it looks for what the player needs
to start: the pair, the Library and State databases of the bridge runtime, and
the delivery ledger when the adoption carries one. It then opens the pair. A
damaged selection or a missing database is refused with the reason
`damaged-selection`. A pair that is busy, or that was closed and has no WAL
index for a reader, is reported as `already-on-core` with the reason
`not-checked`, and nothing is cleaned.

The workspace must be a directory that is private to this user and no link.
That is checked on an open descriptor before anything in it is read or removed.
The lineage registry and its journal are removed only as regular files.

The upgrade removes only what carries its own marks from the workspace: the
operation and generation in `state.json`, the owner record of a staged pair and
the marker of a private copy. An unfinished stage is removed under the locks of
the workspace and the generations directory, when its owner record names the
operation and the directory's inode and no selection or receipt names its
generation. Without that proof the stage and its record stay, and the upgrade
goes on beside them. `left_alone` in the report names anything it leaves.
A state root inside the workspace is refused, apart from the two staging roots
of the running operation on its own thread.

`legacy-upgrade/state.json` remembers a choice for the old storage, a failure
with the version that failed, and the number of unfinished attempts. A failure
is tried again by another version or on request. Three unfinished attempts
count as a failure. A refusal, such as a busy profile or missing space, is
looked at again each time and is not recorded.

A profile that [went back](#go-back-with-the-changes) stays on the old storage
until an upgrade is requested. `LegacyReturn::keepsOlderLibrary` answers that
beside the choice in `state.json`. A return that stopped before its switch
refuses every upgrade with the reason `interrupted-return`. One that stopped
after its switch is marked complete before a new upgrade writes anything. When
its record cannot prove the switch, the upgrade is refused with the same reason
and the record stays as it is.

After success the workspace keeps `.legacy-lineage.sqlite` and
`prepared-OPERATION/legacy-preparation.json`.

[`check_upgrade.py`](../../tests/bridge/check_upgrade.py) covers the outcomes and
the schemas of every release.
[`check_upgrade_faults.py`](../../tests/bridge/check_upgrade_faults.py) spoils one
write, sync, rename or removal at a time, then uses the new library and removes
or damages its pointer.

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
twice their combined size plus 64 MiB. A prepared pair can be sixteen times
as large as the largest accepted source. A later inspection reclaims its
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
record stage and lineage registry, and the prepared stores. The
conversion stage may grow to 2 GiB or sixteen times the captured bytes,
whichever is larger. The lineage registry may grow to 512 MiB or the same
multiple.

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

### Carried files

Preparation places every file that the legacy library scanned without an
error and did not mark missing, under the outermost enabled root that contains
it, which is the root that a scan of all folders walks. The placement holds
the assigned legacy file and recording IDs, the recorded size and the
modification time in whole seconds, which is the legacy resolution. It opens
no media file, so an absent drive neither delays nor changes the result.

A carried capture has `observed_at` 0 in `ops_file_capture`. Its evidence is
the private library-row record, its archive is composed from the columns of
that record, and it has no row in `ops_binding_content`. Core has read no
content for it. Local move and restore previews, recording bindings, tag
writes, sound analysis, audio fingerprints and content matches require a
scanned file and ignore it. A fingerprint is also refused when the file differs
from the version that the scan read.

Browse, search, playlists, the queue and Radio list carried files from the
record and open no file. Playback compares the size and the modification time
of a file when it prepares it. The next song is prepared while the current one
plays and is not compared again at the change of songs. A changed or missing file is refused with
the reason, and serves again when it equals its record or a scan has read it.
A failed walk of a root that still holds carried files does not mark the root
unavailable.

A scan reads every carried file once and replaces its capture under the same
file and recording IDs. At a path without a placement it first looks for a
carried legacy file of that path, also under another root. It then looks for a single carried file with
the same size and modification time whose recorded path is empty while its
root is not. An installation without an adoption skips both lookups. A changed
file keeps its recording while the stated recording ID agrees or, when either
side states none, while the duration and stream parameters do. Another
song at the path gets another recording. Browse keeps the unread files of an
album beside the ones that the scan has read.

Runtime start carries the files of an adoption that has none, and of a root
enabled later, from the library-row evidence in Core. It works in the
background in batches, and a start after an interruption adds the rest. It skips a path that a
scan placed and a file whose binding is disputed. The legacy databases,
`confirm` and `recover-matches` are not needed for this.

Confirmation also creates a private playback witness database. It holds a row
for a previously scanned file whose legacy ID has no placement, which happens
in an adoption that a scan gave separate file IDs. The native file must match
the legacy size and modification time, and its change time must precede the
recorded legacy scan. Repeating `confirm` on an active adoption can recover
these rows from the same reviewed cut. A successful scan must also verify such
a file before a migrated occurrence can use it.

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

The settings that the old library database holds move to the runtime library:
playback, radio, search ranking, the recovery folder, any key the build does not
know, and the saved radio weight profiles. Keys that name a token, password or
other secret stay behind, because the retained sign-ins own them, and so do keys
that describe the old store (`startup.*`, `core.*`, a queue stored as a
setting). `carriesLibrarySetting` decides. Genre aliases and ignored genres are
converted to Core.

The adopted runtime starts with its own library and settings databases.
Isolated rehearsals keep the visible roots and wait for an explicit scan.
Confirmed adoption retains the installation's
scrobbler destinations and follows its existing private credential routes.
The shared installation ledger preserves acknowledgements across rollback
and resume. `legacy-bridge facts` shows retained album ratings and aggregate
provider play counts, with an evidence ID for paging.

### Settled adoption

Adoption begins in place. Until it is settled, every start compares the home
path, the inode and filesystem of the generation, and the four original
databases with the adoption receipt.

An adoption is settled by `generations/.legacy-settled.json`, a private file
with schema `muzaiten-legacy-settled/1`. It names the adoption operation, the
generation, the listener and the Core and History writer origins stored in the
pair, and carries the SHA-256 of `.legacy-adoption.json`. `confirm` and
`resume` write it after publishing the selection and report `settled`. For an
active adoption without one, the next start of the player writes it after
taking the profile lock. Both first require the comparison in place, the
pair's own identity, and the bridge runtime's library, settings, delivery
ledger and kept scrobbler sign-ins (`.legacy-scrobble-settings.cache`).
Commands that only read never write it. The file is synced and renamed into
place, so a kill leaves the adoption either unsettled or settled.

The kept sign-ins are read back and must carry the witness of the current
original library. Without that the adoption stays unsettled, a warning is
logged, and the next start tries again. `recover-matches` reports the state
and never settles.

A settled adoption opens wherever the profile lives and whatever became of the
original databases, including through later checkpoint successors. Selection
requires:

- an adoption receipt with the recorded digest
- the recorded writers in both stores' acknowledged write witnesses when the
  adopted pair is opened; opening a store that differs from its witness is
  refused as well
- a successor chain that leads back to it, with the head's identity matching
  its activation receipt

The settled receipt only spares a start the comparison in place. One that is
unreadable, malformed or made for another adoption counts as absent: the start
logs a warning, compares in place, and settles again when that passes. When it
does not, the refusal names the damaged receipt along with the original
database or the directory they belong in. The receipt has no effect while the
adoption is interrupted or rolled back. Opening the original databases, by
`MUZAITEN_STORE_GENERATION=legacy` or after a rollback, always repeats the
comparison in place. `rollback`, `resume`, `recover-matches` and repeated
`confirm` capture the originals when they run. They name a missing database,
and one whose contents changed when its contents are part of the check. A
moved, copied or replaced set is refused as such.

`StoreGeneration::legacyAdoption` reports the state, and
`StoreGeneration::settleLegacyAdoption` records it.

A copied profile carries its delivery ledger. Listens that were waiting when
the copy was made are sent by the original and by the copy, each keeping its
own acknowledgements, when the copy can read the sign-in. A sign-in kept as
plain text in the original library travels with the copy. One in the desktop
keyring or the passphrase vault belongs to the profile's location, so those
listens wait until you sign in again. A copied Core profile without an
adoption behaves the same way.

One runtime owns the delivery ledger through the kernel's lock on
`.legacy-delivery.lock`. The process record inside the file is informative.

### Go back with the changes

```sh
muzaiten [--json] legacy-bridge go-back [--preview]
```

`rollback` reopens the original databases as they are. `go-back` writes what
changed since the adoption into copies of them and puts the copies in their
place. It runs offline under the profile lease, takes no review arguments and
reports schema `muzaiten-legacy-go-back/1`: `carried` maps a kind to its count,
`stays` maps a kind to `count` and at most 50 `names`. The preview does all the
work on private copies and stops before the exchange.

It requires a selected pair that descends from the adoption, and original
databases whose content digest equals `input.source_digest` of the adoption
receipt. The adoption must be settled. Preview and return refuse an unsettled one
and never settle it themselves: the next start of the adopted library does.

A change is recognized as follows:

- ratings, radio choices and likes by a standing annotation from a writer other
  than the adoption's `source_origin`
- playlists and queues by comparison with the sections the adoption stored
- listens and play counts by the origin of their record
- play, queue removal and radio pick events by their position after the ones
  the adoption put first
- genre rules, settings and music folders by their present value. In a setting
  that joins several fields, a field at its default leaves the older one alone
- the match of a playlist place by its status. A cleared match empties the older
  path, and a file that cannot be resolved keeps it
- temporary and generated queue places by the occurrence ids both sides record
- a preferred copy by the audio group that owns the older pin
- an album rating by album artist and title. Releases that share both go back
  together when their ratings agree. Otherwise the older rating stays
- an excluded artist, album or path by kind and value the way the exclusion
  editor compares them, without regard to case and outer spaces
- deliveries by the ledger, including acknowledgements it had not settled

A listen is followed by its id. One the older `listens` table refuses, because
the table holds one row for a second, artist and title, is listed with its open
deliveries. Imported listens go in after the behavior a listener asked to forget
is worked out: forgetting covers every listen up to its moment.

An edit reaches a path only while the file there is the one Core last read for
the song, by size and modification time with its nanoseconds, or the one the
older library recorded, by size and whole seconds. A capture carried from the
older library has whole seconds too, until a scan reads the file. The last
capture counts even after a scan has missed the file, and an absent file takes
its edits along. The
same check guards a preferred copy before it moves to another file. A rating Core
itself wrote into the file does not count as a change. Anything that cannot go
back is counted under `stays`.

`LegacyReturn::carryChanges` writes only those rows. It runs a second time over
the result, and a change left to carry refuses the return. A new rating takes
the older form in `user_track_ratings`, with a pending tag write unless the file
already holds it, and one rating event with source `go-back`.

The exchange keeps its journal in `legacy-return.json` in the data directory
(schema `muzaiten-legacy-return/1`). It holds the directories of the return, the
device, inode and selected generation of the live `generations`, and the inode,
size and modification time of each updated copy. It holds no report, so its size
does not depend on the library:

1. The checked copies are saved and synced in `go-back-DATE/updated`, and the
   report in `go-back-DATE/report.json`.
2. The adoption is checked to be settled, so the pair opens without the originals
   in place. Then the journal is written with `complete: false`.
3. Each original moves to `go-back-DATE/originals` with its SQLite companions,
   and its copy takes its place. `state.sqlite` uses a folder of the same name
   in the state directory.
4. `generations` moves into `go-back-DATE`. This rename is the switch. The
   selected pair stays in use until then.
5. The journal is marked complete and copied into `go-back-DATE`.

A failure before the switch puts every original back. After a kill, the next
`go-back` does the same and starts over, or completes the journal when the
switch had happened. It takes the lock of the state directory before it reads the
journal.

One check decides what a pending journal means, for every reader. The profile
must have the directories the journal names, and both `go-back-DATE` folders must
be there. Then:

- The switch happened when `go-back-DATE/generations` holds a selector and the
  recorded generation.
- The switch did not happen when the live `generations` has the recorded device
  and inode, a selector and the recorded generation. Device numbers of anonymous
  filesystems can change at a mount, so two of those count as equal.
- Neither or both prove nothing. The command refuses, changes nothing, keeps the
  journal and names the folders to put back.

Originals go back only when the switch did not happen. They also stay in the
archive while one of the four databases is nowhere to be found, or when a copy in
their place is not the untouched one: a `generations` folder moved back by hand
after the switch passes the check, and the databases in place are in use.

`inspect` and the commands that take a workspace refuse before the switch. Those
that take a workspace also refuse a journal that proves nothing, and complete it
after the switch, once the profile has passed its adoption check. `facts`,
`relink-preview`, `relink-confirm` and `reconcile-identities` do not read the
journal.

`LegacyReturn::keepsOlderLibrary` tells whether a profile has a journal and no
newer selection. The selector leaves only with the switch, so such a profile uses
the older databases by choice, and only a request may upgrade it again. That
upgrade converts the updated databases anew.

### Review migrated local playback bindings

This applies to an adoption whose scan gave files separate IDs. Scan the
enabled music roots in the adopted generation first. Close the player before
confirming.

```sh
muzaiten legacy-bridge relink-preview
muzaiten legacy-bridge relink-confirm REVIEW_DIGEST
```

Preview reads the adopted library, active playlists, and current and saved
queues. It lists unresolved local bindings with a verified scan capture,
compares legacy and current file metadata, and prints a review digest. Use
`--json` for structured output with schema `muzaiten-legacy-relink/1`.
The default (`--compatible-only` on preview) includes pairs with matching
size and whole-second modification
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
