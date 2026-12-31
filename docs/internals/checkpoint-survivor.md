# Single-store survivor inspection

`domain/CheckpointSurvivor.h` provides `inspectSurvivor` in `muzaiten_domain`,
exposed on the command line through `muzaiten checkpoint survivor`, for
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
  absolute, canonical and caller-owned, with no group or other permissions and no symbolic links.
  Regular files require a single link. The paths must not overlap the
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
  exists. It retries `EINTR`, reports `Busy` for `EAGAIN` or `EACCES`, and
  reports `IoError` for other failures, including unsupported locking.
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
  to `std::filesystem::temp_directory_path()` only when cache storage is unavailable or overlaps).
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

## Private recovery checkpoints

To review an existing archive without starting a player, run
`muzaiten checkpoint discover /absolute/private-directory`. Use the
reported identifiers with `checkpoint inspect` before choosing a restore
target. Keep the original archive and any surviving databases intact.

`muzaiten checkpoint advance /absolute/private-directory` captures the selected
Core and History pair. Use an existing owner-only folder and select the
same profile as the player. The runtime and other profile owners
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
represented in one draft-6 document. Some references to retired sections need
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
Reading works on a copy whose files other users can read, but not on one
that they can change. Writing a checkpoint needs owner-only modes.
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
The stage takes each record the checkpoint reader takes, up to a 4 MiB frame.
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
generation lease, and refuses stale confirmations whose `PRIOR_GENERATION`
differs from `selected.cbor`.
For a legacy adoption, add `--bridge-successor` with the `legacy_adoption`
generation returned by the used-installation preview. The new generation
keeps the local delivery ledger and the prior generation keeps its edits.
The successor has its own recovery-folder choice. Legacy rollback and
resume require their original selector and refuse to replace a successor.
Listens that the prior generation recorded itself stay locally recorded with
their track snapshots. Listens from the checkpoint are listed as imported.
An exact retry with the same pinned arguments and `OPERATION_ID` replays the
published activation receipt. Open the activated generation in an isolated
process by setting `MUZAITEN_STATE_ROOT` to the profile and
`MUZAITEN_STORE_GENERATION=selected` (or the returned `installed.installation`).
An ordinary split-XDG installation opens its selected generation automatically
on launch without setting `MUZAITEN_STATE_ROOT` or `MUZAITEN_STORE_GENERATION`.
For an offline review, pass the recovery directory directly to `checkpoint
discover`, then use the exact lineage, generation and digest with `checkpoint
inspect`. `restore` targets a fresh isolated root. `preview` and `activate`
address an existing closed installation. [Umber's checkpoint dialog](../data-safety.md#recovery-points)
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
writer owns or mutates the surviving store, and `130` on cancellation.
