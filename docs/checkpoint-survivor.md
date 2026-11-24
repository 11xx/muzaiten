# Single-store survivor inspection

`domain/CheckpointSurvivor.h` provides `inspectSurvivor` in `muzaiten_domain`,
exposed on the command line through `muzaitenctl checkpoint survivor`, for
disaster recovery when one half of an isolated paired generation survives
(`core.sqlite` alone or `history.sqlite` alone) and its companion database is
lost. Both the CLI and test callers serialize reports through the shared
formatter in `domain/CheckpointSurvivorJson.h`.

## Read-only preservation and active-writer refusal

A surviving database is never spliced into a restored pair (`splicePermitted`
is always `false`). Recovery restores both Core and History from a verified
checkpoint cut into a fresh pair while keeping the surviving store untouched.

Before creating any temporary working copy, `inspectSurvivor` verifies:

- The survivor path, checkpoint directory, and optional scratch directory are
  absolute, canonical, private (`0700`/`0600` or read-only `0500`/`0400`,
  owned by the caller, single link, no symbolic links) and do not overlap the
  ordinary profile or each other.
- Explicit output caps (`maxReportedChanges <= 65536`,
  `maxPendingPairEvents <= 4096`, `maxPendingListensPerEvent <= 1024`) and
  `CheckpointLimits` are within budget.
- No active Muzaiten writer owns the generation lease
  (`<generations>/<localgen>.lock` or an explicit `leaseFile`) or
  `<store>.lock`, checked via `O_RDONLY` and non-blocking
  `flock(LOCK_EX | LOCK_NB)` without creating or modifying lock files.
- The requested checkpoint cut verifies independently via `inspectCheckpoint`
  while no writer lease is held. A prefix or damaged-suffix cut requires
  `acceptPrefix = true`.

To build the closed working copy without holding leases across verified-chain
reads or disturbing in-process SQLite POSIX locks, `inspectSurvivor` holds the
existing `.lock` leases only across a short capture executed in a dedicated
async-signal-safe child process:

- The child opens the database file (`O_RDONLY | O_NOFOLLOW`) and acquires a
  non-blocking `F_OFD_SETLK` (`F_RDLCK`) guard on SQLite's rollback lock region
  (`0x40000000`, length 512), plus on `-shm` bytes `120..122`
  (`WAL_WRITE_LOCK`, `WAL_CKPT_LOCK`, `WAL_RECOVER_LOCK`) whenever `-shm`
  exists, falling back to `F_GETLK` only when the filesystem reports `EINVAL`.
  Because descriptor open, lock, copy, and `close()` happen inside the child,
  same-process raw SQLite writers are refused with `Busy` and same-process raw
  SQLite readers keep their POSIX locks intact.
- Before creating the working directory, the child verifies the 100-byte SQLite
  header identifies a supported Core (`MZCO`) or History (`MZHI`) schema and
  that the database, `-wal`, and `-journal` sizes fit within
  `CheckpointLimits::scratchBytes`.
- Only after these checks pass does it allocate a private `0700` directory
  inside `--scratch` (or a private `muzaiten-survivor-scratch` folder under
  `XDG_CACHE_HOME` / `~/.cache` for disk-backed scratch storage, falling back
  to `QDir::tempPath()` only when cache storage is unavailable or overlaps).
  It copies the database, any retained `-wal`, any retained `-journal`, and any
  `.accepted` witness (omitting `-shm` so SQLite reconstructs WAL state cleanly
  inside the private copy), verifying matching device/inode numbers and that
  the source directory and sidecar fingerprints stayed identical across the
  copy. Any active writer or concurrent change returns `Busy`.

Advisory locks exclude cooperating Muzaiten writers and SQLite clients on local
POSIX filesystems. A raw non-SQLite process modifying files on a filesystem
without working advisory locks cannot be excluded up front; size and pre/post
footprint checks detect ordinary concurrent writes, and `PRAGMA quick_check` /
`PRAGMA foreign_key_check` reject torn copies. On every success or refusal
exit, the original files and directory remain byte-identical and the temporary
working copy (including its disk-backed comparison database) is removed.

## Identity, witnesses, WAL and cut classification

Inside the closed working copy, SQLite recovers committed `-wal` frames and
rolls back any hot `-journal` without upgrading or migrating the schema.
`inspectSurvivor` verifies `PRAGMA quick_check`, `PRAGMA foreign_key_check`,
the exact schema object set for `PRAGMA user_version` (sharing
`verifyCoreSchemaObjects` with `CoreStore`), and installation metadata
(`local_generation`, `listener_id`, writer origins, and companion origin).

It inspects:

- **WAL and journal state**: retained `-wal` size, valid committed frame and
  transaction counts, uncommitted trailing WAL frames, and rolled-back hot
  journals. A nonempty rollback journal left by a clean `PERSIST` close is
  distinguished from one recovered by SQLite on the private working copy.
- **Accepted-write witness (`.accepted`)**: matches `ops_stamp` serial and
  token, distinguishing `Matched`, `BaselineAbsent`, `UnacknowledgedCommits`
  (committed SQLite writes beyond `.accepted`), `Missing`,
  `WitnessAheadOfStore` (store rewound or missing WAL relative to `.accepted`),
  `TokenMismatch`, `OriginMismatch`, and `Malformed`, together with any
  companion witness pin. Serialized CLI and JSON reports omit private
  acknowledgement tokens (`acknowledgedToken` and `peerPin.token`).
- **Pair progress and in-flight work**: Core `ops_pair_event` /
  `ops_pair_progress` (exact `pendingPairEventCount`, bounded
  `pendingPairEvents` sample up to `maxPendingPairEvents`, bounded per-event
  `pendingListenIds` sample up to `maxPendingListensPerEvent` with exact
  `pendingListenCount` and truncation flags, plus quarantined counts and
  unsettled `ops_rating_publication` manifests) or History `ops_pair_receipt`
  (applied sequence, maximum observed Core frontier, sequence integrity,
  dirty `history_count_cut`, and pending `native-listen-association` entries).
  Serialized CLI and JSON reports omit raw command IDs and request payloads.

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
  modified forward-only records absent from the cut.
- `Divergent`: lineage matches, but the survivor contradicts monotonic
  history or its write witness (missing cut holdings at an equal or higher
  frontier, changed holdings without a frontier advance, newer forward-only
  holdings at an earlier frontier, broken pair ledger sequences, or a witness
  ahead of or conflicting with `ops_stamp`).

## Newer and changed existing-ID data vs uncertainty

When lineage matches, `inspectSurvivor` replays the verified cut through
`readCheckpointSelection`, routes shared assertion and evidence records by
store ownership, and compares canonical bodies in a disk-backed temporary
comparison database inside the private working directory for every category
owned by the surviving store:

- **Core**: shared holdings (`recording`, `release`, `artist`, `file`,
  `evidence`, `link`, `annotation`, `ext`, excluding uncheckpointed
  `org.muzaiten.delivery-obligation/1` and inert foreign recovery extensions),
  playlists and queues (`section`, queue cursors/metadata, active and former
  occurrences, retired archives, and same-ID occurrence edits),
  `principal_trust` grants and revocations, protected genre settings
  (`ops_genre_settings` in Core schema >= 20 compared against the latest
  segment's validated `org.muzaiten.recovery-genre-settings/1`, distinguishing
  absent settings, explicit empty clears, alias additions, same-key canonical
  reassignments, alias removals, and ignored radio genres), scoped portable
  passages, and unapplied order proposals.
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

Sample caps (`maxReportedChanges`, `maxPendingPairEvents`,
`maxPendingListensPerEvent`) bound only the returned example arrays. The cut
relation, exact change counts, exact pending pair-event count, and uncertainty
records are always computed from the full comparison.

Uncertainties and in-flight work are always reported separately from
established diffs: missing companion writes, unverifiable peer witness pins,
unsettled cross-store operations, unacknowledged local commits, uncommitted
WAL tails or rolled-back journals, selected prefix cuts with unrecovered
suffixes, older checkpoints without a header listener, pending delivery
associations, dirty derived counts, and uncheckpointed private operational
state.
