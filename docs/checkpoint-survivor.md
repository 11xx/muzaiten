# Single-store survivor inspection

`domain/CheckpointSurvivor.h` provides `inspectSurvivor` in `muzaiten_domain`
for disaster recovery when one half of an isolated paired generation survives
(`core.sqlite` alone or `history.sqlite` alone) and its companion database is
lost.

## Read-only preservation and active-writer refusal

A surviving database is never spliced into a restored pair (`splicePermitted`
is always `false`). Recovery restores both Core and History from a verified
checkpoint cut into a fresh pair while keeping the surviving store untouched.

Before creating any temporary working copy, `inspectSurvivor` verifies:

- The survivor path, checkpoint folder, and optional scratch directory are
  absolute, canonical, private (`0700`/`0600` or read-only `0500`/`0400`,
  owned by the caller, single link, no symbolic links) and do not overlap the
  ordinary profile or each other.
- No active writer owns the generation lease (`<generations>/<localgen>.lock`
  or an explicit `leaseFile`) or `<store>.lock`, checked via `O_RDONLY` and
  non-blocking `flock(LOCK_EX | LOCK_NB)` without creating or modifying lock
  files.
- No external SQLite process holds a write, checkpoint, or recovery lock on
  the database file or `-shm` sidecar (`F_GETLK`).
- The physical 100-byte SQLite header identifies a supported Core (`MZCO`) or
  History (`MZHI`) schema before opening SQLite.
- The requested checkpoint cut verifies independently via `inspectCheckpoint`.
  A prefix or damaged-suffix cut requires `acceptPrefix = true`.

Only after these checks pass does `inspectSurvivor` build a private `0700`
closed working copy of the database, any retained `-wal`, and any retained
`-journal` (omitting `-shm` so SQLite reconstructs WAL state cleanly inside
the private copy), bounded by `CheckpointLimits::scratchBytes`. Before
releasing the lease check, it verifies that the source directory, database,
WAL, SHM, journal, and `.accepted` witness fingerprints remained identical
throughout the copy; any concurrent change returns `Busy`. On every success
or refusal exit, the original files and directory remain byte-identical and
the temporary working copy is removed.

## Identity, witnesses, WAL and cut classification

Inside the closed working copy, SQLite recovers committed `-wal` frames and
rolls back any hot `-journal` without upgrading or migrating the schema.
`inspectSurvivor` verifies `PRAGMA quick_check`, `PRAGMA foreign_key_check`,
the exact schema object set for `PRAGMA user_version`, and installation
metadata (`local_generation`, `listener_id`, writer origins, and companion
origin).

It inspects:

- **WAL and journal state**: retained `-wal` size, valid committed frame and
  transaction counts, uncommitted trailing WAL frames, and rolled-back hot
  journals.
- **Accepted-write witness (`.accepted`)**: matches `ops_stamp` serial and
  token, distinguishing `Matched`, `BaselineAbsent`, `UnacknowledgedCommits`
  (committed SQLite writes beyond `.accepted`), `Missing`,
  `WitnessAheadOfStore` (store rewound or missing WAL relative to `.accepted`),
  `TokenMismatch`, `OriginMismatch`, and `Malformed`, together with any
  companion witness pin.
- **Pair progress and in-flight work**: Core `ops_pair_event` /
  `ops_pair_progress` (including unsettled `MixedObservation` events and their
  pending History record counts and listen IDs, plus quarantined counts and
  unsettled `ops_rating_publication` manifests) or History `ops_pair_receipt`
  (applied sequence, maximum observed Core frontier, sequence integrity,
  dirty `history_count_cut`, and pending `native-listen-association` entries).

`SurvivorCutRelation` reports the survivor's exact relationship to the
verified cut:

- `ConflictingLineage`: installation, Core writer origin, History writer
  origin, verified cut listener, or witness peer pin disagrees with the cut.
  No cross-lineage record diff is synthesized.
- `AtCut`: lineage, store frontier, pair sequence, write witness, and all
  owned portable records match the verified cut.
- `AheadOfCut`: lineage matches, no protected cut records are missing, the
  write witness is consistent (or trails newer local commits), and the store
  advanced in frontier, pair sequence, in-flight work, or portable holdings.
- `BehindCut`: lineage and write witness are consistent, the store frontier
  or pair sequence trails the cut, and the survivor holds no newer or
  modified records absent from the cut.
- `Divergent`: lineage matches, but the survivor contradicts monotonic
  history or its write witness (missing cut holdings at an equal or higher
  frontier, changed holdings without a frontier advance, newer holdings at an
  earlier frontier, broken pair ledger sequences, or a witness ahead of or
  conflicting with `ops_stamp`).

## Newer and changed existing-ID data vs uncertainty

When lineage matches, `inspectSurvivor` replays the verified cut through
`readCheckpointSelection`, routes shared assertion and evidence records by
store ownership, and compares canonical CBOR bodies for every category owned
by the surviving store:

- **Core**: shared holdings (`recording`, `release`, `artist`, `file`,
  `evidence`, `link`, `annotation`, `ext`, excluding uncheckpointed
  `org.muzaiten.delivery-obligation/1`), playlists and queues (`section`,
  queue cursors/metadata, active and former occurrences, retired archives,
  and same-ID occurrence edits), `principal_trust` grants and revocations,
  scoped portable passages, and unapplied order proposals.
- **History**: `history` lineages, `listen` records (reconciling
  `org.muzaiten.recovery-listen-occurrence/1` fallbacks so compacted or
  standalone checkpoints of retired playlists do not produce false diffs),
  `evidence`, `link`, `annotation`, `history_recovery_occurrence` witnesses,
  and sanitized checkpointed runtime observations (`play-event/1`,
  `org.muzaiten.queue-removal/1`, `org.muzaiten.radio-pick/1`,
  `org.muzaiten.forget-behavior/1`).

Modifications at an existing ID are distinguished between pure `Disclosed`
enrichments (withheld or omitted fields replaced by concrete values in the
survivor), `OlderInSurvivor` (the verified cut holds newer disclosures than an
earlier survivor), and general `Changed` updates.

The change-detail limit controls how many examples are returned. The cut relation and change counts use the entire comparison. A nonempty rollback journal left by a clean close is distinguished from one recovered by SQLite on the private working copy.

Uncertainties and in-flight work are always reported separately from
established diffs: missing companion writes, unverifiable peer witness pins,
unsettled cross-store operations, unacknowledged local commits, uncommitted
WAL tails or rolled-back journals, selected prefix cuts with unrecovered
suffixes, older checkpoints without a header listener, pending delivery
associations, and private operational tables outside checkpoints.
