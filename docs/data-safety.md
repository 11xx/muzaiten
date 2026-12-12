# Data Safety

Shutdown requests cancellation and flushes through asynchronous worker barriers
before destroying their owners or stores. A deadline reports an unclean exit
when work remains; the GUI does not wait indefinitely or destroy a live thread.
Settings edits are accepted into a shared cache before their coalesced write
commits, and persistence failures are surfaced separately.
Scan batches commit as units. A failed batch rolls back. MPD import stages
metadata in bounded transactions, leaving the writer available to scans and
other library edits between batches. Browse and search see the previous
complete catalog until the server finishes listing and the import commits its
publication. Cancellation, rejected batches and interrupted imports leave
that catalog readable after restart. An explicitly selected isolated profile
publishes MPD metadata in its Core generation, with the source directory used
at import. The import reads the MPD server and writes metadata only to
muzaiten's database. Offline readers can use a schema-19 library before its
first writable open. They read its MPD tracks through a connection-local view.

muzaiten must assume the user's music library is irreplaceable.

Extension playback reports are committed to `extensions.sqlite` before they
are sent. Delivery can repeat an event, identified by its session and event
sequence. A helper acknowledges durable receipt and owns subsequent delivery
to its service. Unacknowledged events are retained across disabling, removal
and restart, and the backlog remains visible. This does not assert that the
service accepted an event or counted a play. [Extensions](extensions.md)
describes the accounting boundary.

## Library contract

muzaiten never moves, renames, or deletes files in the music library, and it
never writes artwork into album folders. Scans do not traverse symlinks, and no
automatic metadata lookup ever changes files on disk.

The single, deliberate exception is **rating tag writes**:

- In a legacy profile, setting a local track rating queues a background tag
  write. **File → Rating tags** offers explicit sync and retry actions.
  Clearing the application override removes its pending write and preserves
  any existing file tag.
- They are narrow: only the rating field is touched. No other tag, no file
  structure, no artwork.
- They are verified: every write is confirmed by re-reading the file, and a
  failed or unwritable write is kept pending for retry rather than silently
  dropped.

A legacy rating edit lands in the application database first. A pending,
failed or blocked tag write keeps the edited value visible. When no such write
is held, the latest scanned tag is the effective rating if present. The stored
application value is the fallback. An external tag change can therefore change
the displayed rating after a scan. A completed write cannot replace a newer
edit or clear its pending write.

In an isolated Core profile, the recording’s accepted personal rating
revisions determine its active score, clear or withheld state. A scanned file
rating can supply the display before any personal revision is observed.
Imported revisions and file observations preserve their own origins. A
deliberate local recording edit can prepare guarded per-file mirror intents.
Each file keeps its captured value until a write is authorized and verified.
A release rating belongs to the release. Like, dislike and clear preference
revisions belong to a separate annotation and prepare no file writes.

Missing files are marked missing rather than deleted from the database until you
explicitly choose `Library > Remove missing tracks`. Missing-file detection
requires a complete enumeration with at least one audio file. A source that
previously held tracks and appears empty is reported as unavailable. An
unreadable subtree or unavailable source leaves unobserved tracks alone.
When a scan request includes a source and one of its subdirectories, the
scanner covers both in one pass of the outer source. Selecting only the
subdirectory scans that root on its own.
An incomplete scan leaves pending background metadata reads for a complete
scan. When a scan sees a missing file with unchanged size and modification time, it
restores the track and its queue entries without rereading its stored tags.
A complete scan also reconciles playlist availability for that source.
The library and playlist updates commit independently. If a playlist update
fails, the scan reports the error and keeps the committed library changes.
A later complete scan uses the library's availability and each playlist
entry's recorded scan mark to repair the difference.
A batch the database rejects rolls back and stops its scan or background fill.
Batches committed before it remain; later batches are not written, missing-file
detection is skipped, and the scan is not reported complete.
Scans and background fills write the library through a writer of their own, a
background thread with its own connection, never through the window's. It
commits new files' placeholders in chunks of 512, tag results in the scanner's
batches, positive sightings of missing files in chunks of 256, and a complete
scan's missing-file marks and last-scan status in separate transactions. A rating, flag or playlist edit made in the window during a scan waits
at most for the chunk or batch being committed, and the scan waits for the edit
in turn: the edit is kept and the scan goes on. A canceled or failed scan keeps
the placeholder chunks committed before it stopped; the next scan or fill reads
their tags. A scan is reported finished only after its last-scan status is
committed. While the write-ahead log holds more than 64 MiB that an open reader
keeps from being copied back into the database, the writer holds the scan
after each commit until the copy catches up, so the log cannot grow without
bound.
The window's own library writes (ratings, flags, settings) leave copying the
write-ahead log back into the database to a background thread: it copies once
the log holds 500 pages and writes pause, or within a second of reaching 900
pages while they continue, so the log is synced to disk about as often as
SQLite's own threshold of 1,000 pages would sync it. The scan's writer copies the log back after its own
commits, as SQLite does by default.
A scan first reads all of the library's records for tracks under its directory,
on the scan's own read-only connection so the window stays responsive.
A database error, including one after some records have been read, stops the
scan before enumerating files, adding placeholders, reading tags or marking
anything missing. The status bar and the source directory's last-scan status
show the error, and the rest of that scan run is not started; the next scan
starts normally.

## Isolated Core scans

The paired isolated runtime takes its enabled source list from the selected
profile. It records scan epochs, completion status, placement signatures and
tag captures in Core. Directory scans read metadata for changed files.
Background fill reads new files and resumes pending captures when the owner
opens. A directory priority request limits the first selection to that
directory. An explicit force scan reads files even when their size and
modification time match the stored signature.

A capture must identify the native file opened for reading and the current
placement version. Unrepresentable paths and unsuccessful reads keep earlier
captures usable and wait for another explicit scan. The full TagLib property
map and the current evidence reference describe the last successful read.
They preserve a field removal independently of historical metadata evidence
and user ratings.

Each file's assignments, private observations, accepted local bindings and
receipt commit together. A replacement at a known path gets fresh recording
and edition assignments when the capture establishes a change of recording.
A return to a path with a move-retracted binding needs matching file content
or matching decoded audio with corroborating metadata to recover the old
assignment. Matched copies awaiting recording binding reassessment or marked
**Keep file** need explicit approval before a later rating is written to them.

Unverified release fragments have their own edition and track identities.
A pre-established accepted file and track binding can name an exact slot in an
existing layout. Source selection uses the committed
binding and placement presence. The ordinary profile uses the library scanner
described above.

## Listening history and scrobbling

Local listening history is permanent and independent of every scrobbling
service. Nothing a scrobbler does removes a listen from it.

Network outages, server-side failures and rate limits delay delivery without
disabling collection. Permanent credential or configuration rejections can disable
a destination. Compatible-server rate-limit delays are capped at one day.

Delivery is tracked separately, one record per listen and destination. A record
exists only for destinations that were enabled when the listen happened, so
adding or enabling a destination never enqueues history it did not witness; you
can still queue specific rows yourself from Listening History.

Moving an existing scrobbler credential keeps the original settings row. The
verified private copy is authoritative after the move, including when storage
is locked, unavailable or empty. **Disconnect** removes the active credential
and the retained settings copy for that destination while keeping its backlog.
Retained settings rows can also remain in SQLite pages and older backups.
A failed copy can leave an inactive staged value. Repeating the move with the
same value can verify and use it. If the values conflict, choose another
persistent backend or deliberately disconnect before entering a new token.
A superseded private slot that could not be removed stays inactive.

The destructive-looking actions are deliberately narrow:

- **Clear backlog** drops the undelivered records of every destination
  currently picked. If the clear fails for any destination, the entire
  selection keeps its backlog. The listens stay, and deliveries already
  completed stay recorded as completed.
- **Removing a destination** deletes that destination's delivery records and its
  active credential and its legacy settings copy. Other destinations' backlogs are untouched,
  and the listening history is kept in full. It takes effect on confirmation
  and cannot be undone, so the prompt states how many pending deliveries are
  being discarded before you confirm.
- **Editing a destination's URL** keeps its identity and its backlog: pending
  listens follow it to the new address rather than being dropped.

When the destinations document is a valid object with a `destinations` array,
only loaded destination IDs own custom token rows. Rows for absent IDs are
removed; a missing or malformed document leaves those rows untouched so their
owners remain recoverable by hand.

Identifiers minted for custom destinations are never reused, so a removed
destination's records can never be inherited by a later one.

## Application state

### Radio tuning-profile files

`Radio > Customization…` Export…/Import… and
`muzaiten radio-weights export|import` exchange local files only. A
`muzaiten-radio-profile` version 1 JSON file contains exactly:

- `format`: `muzaiten-radio-profile`; `version`: 1.
- `name`: the user-chosen profile name, included verbatim.
- `origin`: `manual` or `learned`.
- `weights`: `genreWeight`, `genreIdfSaturation`, `genreCrowdingSoftLimit`,
  `eraWeight`, `eraSpanYears`, `tempoWeight`, `energyWeight`, `audioWeight`,
  `ratingWeight`, `userRatingBoost`, `historyWeight`, `historySaturation`,
  `noveltyWeight`, `noveltyZeroAt`, `recencyPenalty`, `recencyHalfLifeDays`,
  `skipPenalty`, `sameArtistPenalty`.
- `sessionDecay`: integer `decayStartTrack` (1–1000), `decayCurve` (0–1;
  below 0.5 selects linear, otherwise exponential), `noveltyDecayFloor`
  (0–1) and `ratingDecayFloor` (0–1).

Every weight is required and uses the scorer's validated numeric range. The
file excludes paths, track/artist/album identifiers, library contents,
listening history, timestamps, undo snapshots and telemetry rows. Review the
custom name before sharing, since it can contain information you typed.
Imported names reject invisible format characters and unpaired surrogates.
Learned tuning itself can reveal listening taste even without the underlying
records. Each export of a learned or unknown-origin profile requires explicit
consent: `--allow-learned` on the CLI, or confirmation in the dialog. An
unknown-origin profile is exported as learned. Origin follows copies and
renames; it is not inferred to be manual from a name.

Import previews the complete validated payload in the dialog; CLI
`--dry-run` reports it without writing stores. Replacement of a matching
profile requires a separate checkbox or `--replace`. CLI import refuses while
a running app owns the state lock, since its later in-memory save could replace
the imported profile. Unknown keys and
versions, duplicate or missing keys, malformed or truncated JSON, invalid
UTF-8, non-finite or out-of-range values, and inputs over 64 KiB are rejected
without changing the store. Replacement starts a fresh undo history for the
named profile. Profile and export writes are atomic; a failed
import write also keeps the in-memory profile list intact. Exchange provides
no accounts, uploads or network transport.

Without `--replace`, an export publishes its file only if nothing occupies the
name at that moment. The complete file is hard-linked into place, so a file or
symlink that appears during the export is refused with the same error as an
existing file, and its bytes are left unchanged. The dialog asks before
replacing an existing file, and the CLI requires `--replace`; replacement is
atomic and keeps the existing file's permissions. Filesystems without hard
links, such as FAT and exFAT drives and many network mounts, create the file
exclusively instead. The file is visible while it is being written. If a write
or sync fails, the export reports failure. The file it created can remain,
possibly incomplete or unsynced. The export never removes whatever occupies the
name at that point, so a file another process placed there survives. A later
export without `--replace` refuses that file.

### Local analysis retention and loss

Keeping `features.sqlite` and its SQLite sidecars with the profile preserves
source-qualified local analysis across Core and History selection. The file
may contain local paths, content keys, audio fingerprints and embeddings.
MLB, MZT and MHM do not carry that database. If it is lost, the file inventory,
content groups, fingerprints, embeddings and neighbor graph must be rebuilt.
A v1 scalar pack can restore compatible scalar measurements for matching
representative decode hashes after the destination has indexed its files.

### Local scalar feature-pack files

`muzaiten features pack export|import FILE` exchanges local
`muzaiten-features-pack` v1 NDJSON files. There is no network transport,
account, upload or automatic pack generation. Export uses existing current
scalar analysis and never invokes a semantic provider. Taste, history and
ratings are absent, but decoded-audio content hashes identify recordings
and can reveal which recordings a library contains to anyone with the same
audio. Plain export prints that disclosure before writing, and JSON reports
include it in `contents`. Review it before sharing a pack.
Fingerprints and MusicBrainz identifiers are not
private; neither is included in v1.

The header contains format, version and a record count. Each group record
contains its representative's exact decoded-audio hash with that file's own
extractor/version and nine scalar features, so the values always describe the
audio the hash names. No paths, filenames, file sizes, mtimes,
analysis times, internal group IDs, history, state, ratings, timestamps or
embeddings are included. Import only adopts an exact local representative
hash with the running binary's compatible extractor/version. Matching tags,
MusicBrainz IDs, fingerprints or other members of a group cannot substitute
for that key.

The complete pack is validated before store access. Unknown versions or
keys, duplicates, malformed/truncated JSON, invalid UTF-8 and values,
incorrect counts, files over 64 MiB, more than 213,044 records and lines over
16 KiB excluding the newline are rejected without changing the feature store.
The record guard permits every valid pack within the byte cap. `--dry-run` previews
the same adoption decisions without writing rows or export files. Import
holds the native writer lock and commits all adopted rows in one transaction;
operational write failures roll back that transaction. Current feature rows
are preserved unless `--replace` is explicit. Stale rows from another DSP
version never enter scoring and the next refresh recomputes them, so import
replaces them without it. Imported rows obey normal DSP-version freshness and never activate
embeddings or modify listening state.

Export publishes a new file with the same no-overwrite guarantee as radio
profile exports: a destination that appears during export is refused with
exit 2 and left unchanged. Without `--replace`, an existing file is refused;
with it, the file is replaced atomically. Symlink destinations and the feature
database and its sidecars are refused. Filesystems without hard links use
exclusive creation, as described above. Failed export writes retain an
existing destination. Local rows that fail the
same validation are skipped and counted as invalid, never written to a pack. See
[features-schema.md](features-schema.md#local-feature-pack-format) for
exact payload keys and report counts.

### Aggregate taste-profile files

`Radio > Taste profiles…` and `muzaiten radio-taste` exchange local
`muzaiten-taste-profile` version 1 JSON files. The contents are exactly:

- `format`: `muzaiten-taste-profile`; `version`: 1.
- `genres`: canonical genre labels and normalized shares.
- `features`: optional tempo-BPM and energy q25/q50/q75 quartiles.
- Optional `decades`: normalized decade shares.

Export summarizes the playable tracks inside source directories with
**Library** enabled; a directory hidden from the library stays out of the
file. Tracks marked **Don't learn from this** are left out, as that flag
keeps a track out of every taste signal. Tracks marked **Never play on radio**
are included: they remain part of the library's composition, which is what
the file describes.

Export excludes buckets backed by fewer than five distinct songs and feature
distributions backed by fewer than five distinct samples. Duplicated song
identities and content groups count once. Raw counts and discarded bucket
labels are absent. Shares and energy quartiles are rounded to hundredths (each
share set sums to exactly 1.00) and tempo quartiles to whole BPM. Quantization
limits precision and inference; it cannot guarantee anonymity or prevent
distinctive aggregates from revealing recordings or narrowing possible counts.
Rounded quartiles can still coincide with individual tracks' values.
The file/preview contain no artist, album, track, MusicBrainz ID, path, timestamp, skip, rating,
listening-history row, content hash or per-record identifier. The user-chosen
seed name stays local and is not an exchange field.

These aggregates reveal library taste. Suppression does not guarantee
anonymity, and an imported aggregate cannot prove its source support floor.
Genre labels are library tags: curate them before exporting. No file is
automatically generated or exported. Every CLI export/preview requires
`--opt-in`, with no saved consent. GUI export starts with a deliberate preview
action and writes only after **Export these contents…**; that exact preview is
the written file. A new export file is published atomically by hard-linking a
completed sibling file. On filesystems without hard links, such as FAT and
exFAT drives and many network mounts, it is created exclusively instead. If
writing fails, the export reports failure and may leave its incomplete or
unsynced file behind. It never removes whatever occupies the name at that point.
A later export without `--replace` refuses that file. Neither path overwrites a
file that appears after the preview. Nothing is uploaded or transmitted by the
exchange UI.

Import validates and previews before writes. Unknown keys or versions,
duplicate keys, invalid UTF-8, incomplete JSON, nonfinite/out-of-range values,
invalid shares and files exceeding 64 KiB, as received or once normalized, are
rejected. A same-name seed requires explicit replacement; export file replacement
also needs consent. Imported seeds live in `config/radio-taste-seeds.json` under
a combined root (or the configured configuration directory), with at most 32
named seeds and 4 MiB in total. Reads and writes apply the same limits, so every
stored seed set can be listed and removed.
Import/removal use a local write lock and an atomic file replacement. Rejected
imports leave that store and library/features/state databases untouched.

Selection is a separate user action. A seed adds 0 to 3 score points without
relaxing radio eligibility or throttles. **Stop radio** deactivates it;
GUI removal also stops the matching active seed. Offline removal prevents
future selection while existing sessions retain their snapshot until stopped.
The snapshot and local seed name are part of local radio session state, so
replacement/removal cannot corrupt a saved session. The local seed name also
appears in radio-pick history and remains there after seed removal. Picks from
seeded sessions can inform ordinary local learning through their other score
components. Ordinary saved sessions
need no taste fields. No network transport, accounts, URLs or external sharing
are provided. See [radio.md](radio.md#aggregate-taste-seeds) and
[features-schema.md](features-schema.md#aggregate-taste-profile-format).

### Feature-store diagnostics

`muzaiten features status` and `doctor` never create, initialize, migrate or
rewrite `features.sqlite`. The GUI's semantic provider checks run
`status --semantic-only`, which resolves and opens no feature store. They read only a store with the running build's
schema. An absent, unsupported or unreadable store is reported with exit 4
and left exactly as it was, without consulting the semantic provider, and
resolving the default paths creates no data, state or config directory. Only
`muzaiten features refresh` creates or upgrades the store. See
[cli.md](cli.md#feature-orchestration).

### Storage locations

Application-owned state belongs under XDG locations:

- config: `$XDG_CONFIG_HOME/muzaiten`
- data: `$XDG_DATA_HOME/muzaiten`
- state: `$XDG_STATE_HOME/muzaiten`
- cache: `$XDG_CACHE_HOME/muzaiten`

## Adding new write paths

Any future feature that writes to the library must stay explicit, previewed,
narrowly scoped, verified after write, and tested against disposable fixture
files before it is enabled for a real library.

## Recovery points for an isolated installation

**Settings > Recovery & checkpoints...** shows the recovery directory and
available points. In a selected Core and History installation, **Save folder**
takes an existing parent directory and creates a private **Muzaiten Recovery**
directory inside it. The resolved directory must be owned by you and outside
the application's data, cache, state and configuration. Losing a shared
volume affects both the music and the recovery points. For read-only
discovery of an existing archive, use
[`checkpoint discover`](cli.md#private-recovery-checkpoints) with the archive
directory itself.

Muzaiten pins a settled Core and History cut, then writes and verifies the
archive while the writers continue. Changes are grouped after two seconds
of quiet. During continuous changes the next attempt becomes due after
60 seconds, with one operation in progress at a time. The completion time
belongs to the last verified publication. **Current work protected** means that cut matches
the live Core, History and paired frontiers. An old point can still be current.
A failed or cancelled operation leaves its previously verified point in
place. When the selected volume returns, the app checks it before resuming.

When a checkpoint chain reaches its segment limit, the writer tries a
standalone root and then a consolidated child with a verified ancestor prefix. A
candidate must verify against its exact ancestors before it can become
current. If rollover is refused, the previous chain remains recoverable.

Automatic publication uses consent tied to the installation’s state
directory. A copy at another location needs its own choice. The runtime
watches the verified manifest and its segments. If any change, protection
depends on successful verification of the chain again.

In the dialog, leave **Destination directory** empty and choose **Verify
selected** to check a recovery point. With a destination, **Verify only**
checks the point and **Restore selected** creates a separate installation.
Use an absent destination under a private parent outside the active
profile and source archive. A prefix requires
explicit acceptance of the later material it omits.

For a closed installation, [offline recovery](cli.md#private-recovery-checkpoints)
identifies a point by installation, both origins, generation and SHA-256.
`checkpoint restore` creates a new isolated installation. `checkpoint preview`
reports the history, genre curation and listener decisions for an existing
installation. `checkpoint activate` requires the reviewed prior generation
and preserves it. An adopted generation also requires an explicit bridge
successor. Restored data grants no delivery authority.

`checkpoint survivor` compares a closed copy of a single store with the
chosen point and reports the cut relation and uncertainties. Keep the
original store and its sidecars. Archive verification and reopening a
writable pair are separate checks subject to disk, staging and record limits.

## Legacy library preparation

**Settings > Legacy library adoption...** shows status. The
[offline bridge](cli.md#inspect-a-legacy-library) handles initial adoption
through `inspect`, `prepare` and a separate `confirm` after review. Its
`rollback` and `resume` operations use the same workspace and reviewed digests.

The offline preparation command holds the application and SQLite source
locks across the four-store capture. It writes to a private workspace and
publishes the isolated pair after reopening and validating both stores. Keep
the workspace private. It contains local paths, listening and rating history,
and the assigned identities used across preparations of the same profile.

Confirmation holds the original profile and SQLite owners through selection
publication. It checks the exact reviewed preparation, source, and media
observations. The original four databases stay available for rollback.
Selected runtime writes go to the adopted pair and its separate settings
and runtime library. Rollback retains the adopted generation so later
edits stay addressable by its ID.

The preview identifies pending tag mirrors and deferred delivery routes. The
original installation retains credentials, protected slots, and its active
route state. Preparation queues zero tag writes and zero deliveries.
Confirmed adoption gives the selected sender access to that installation's
private delivery ledger and credential namespace. Acknowledged deliveries
stay acknowledged across restart and rollback. The adopted runtime requires
a verified scanner placement to open a local file for playback. If a source
file, database or destination cannot be verified, the report describes the
refusal or the evidence gap before activation.

See [the preparation command](cli.md#prepare-an-isolated-legacy-conversion)
and [the binding and evidence rules](legacy-bridge-binding.md#production-preparation).
