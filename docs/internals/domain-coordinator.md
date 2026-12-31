# Domain command coordinator

The non-GUI `muzaiten_domain` library provides `DomainCoordinator` for an
explicit, private [Core](core-store.md) and [History](history-store.md) pair.
Runtime and CLI follow the [profile selection](core-store.md#store-selection).

## Ownership and reads

Runtime and offline clients use the same coordinator and generation lease.
The lock file is `<selected data>/generations/<localgen>.lock`. Its inode
stays in place across clean shutdown and process death. A second writer
for that generation receives `Busy` before it can open a writable
connection. Other generation IDs have independent leases. A state
directory override does not change the lease identity.

Call `close` and wait for its completion on the frontend event loop before
stopping the loop in a standalone process. Error exits have the same lifetime
requirement as successful commands.

Construct the coordinator on the frontend thread and wait for its
asynchronous ready result. One worker opens and primes Core, then the
other opens and primes History. A failed startup closes both lanes and
releases the lease before delivering the failure. A fresh pair requires an
unused generation directory. An interrupted bootstrap requires explicit
recovery.

Read-only clients can open snapshots while a different process holds the
lease. Run synchronous snapshot opens and queries on a read worker.
Within the owner process, wait for readiness before opening a snapshot. SQLite can share the first local WAL mapping across connections,
so a pinned local snapshot from before writer startup causes `Busy`.
Snapshots pin their own transaction and remain readable after the
coordinator closes. Close those snapshots before reopening the owner in
the same process. Core and History snapshots have independent frontiers.

The History writer closes its connection after 30 seconds without work and
opens it again for the next command. History snapshots in the owner process
map the WAL index for writing until the lease ends, so the writer can return
while one is open. The returning writer checks the schema and its write
witness on that connection.

## Commands and completion

Submit an owned `CoreCommand` or `ListenCommand` from the frontend.
Catalogue and trust changes take a stable client ID. An annotation
command uses a portable edit ID, and a play uses a portable listen ID.
Each new command may require the owner's current frontier. Accepted
retries are resolved before the frontier check. A stale or rejected act
leaves the prior frontier and creates no receipt.

- Catalogue admission compares the kind, source coordinates and ordered
  canonical record bytes using a length-framed SHA-256 fingerprint.
  The extension host can prepare such a batch for an explicitly selected
  live result using caller-supplied assignments. See
  [Admitting a selected observation](extension-protocol.md#admitting-a-selected-observation).
  Trust changes compare the origin and decision.
- A generic rating or preference uses the installation writer origin and trusted
  heads. Each original key in the acting groups that has a trusted head
  gets one revision. Its causal parents are that key's trusted heads.
  Revisions share an edit ID. The first carries the effective grouping
  citations and siblings cite the first. A retry requires an equal act and
  a currently reachable original key. It returns the previously accepted
  revisions and frontier. If an import adds revisions under that edit ID,
  each must describe the same act at a distinct original key. A conflicting
  value or a repeated key causes `WRITE-EDIT-REUSED`. The local receipt
  continues to identify the revisions this store minted. An edit received
  entirely by import can be replayed without a local acceptance frontier.
- An exact native listen retry returns the original listen and lineage
  IDs and the accepted History frontier. Equal times never identify a
  play. The recording and any source witnesses must be held in Core for a
  new listen.

A portable personal annotation can admit its extension recording and listing
in the same Core transaction. The checked observation supplies the recording
and the installation supplies the listener. The live queue revision captured
with the occurrence is checked at transaction entry and serialized with
commit. A revision advance before commit rolls back the observation,
annotation, receipt and source projection. An advance after commit leaves
the committed edit intact.

The frontier, new facts and local command receipt commit in one store
transaction. A caller that loses acknowledgement can resubmit. Destroying
a requester drops its callback and leaves accepted work queued. Explicit
cancellation observed before commit rolls back the command.

The two queues are bounded. Core reserves capacity for interactive work by
limiting pending catalogue batches and their total size. Commands preserve
submission order within a lane. `flush` waits for work admitted before
each lane's fence and individual callbacks carry their command outcomes.
`close` stops admission, drains both lanes and releases the lease before
the close callback. A single-store result describes only that store's
commit.

Play events, queue removals and Radio picks can arrive as one event per song
in a single call. They are bounded by total size instead of by count and never
take the capacity that listens use. The events that are waiting when the
History lane reaches them share one transaction. Each callback carries the
outcome of its own event.

## Mixed observations and restart

Submit a `CrossStoreCommand` with a stable client ID and two explicitly
scoped passages from one admitted MHM or MLB observation. The command
requires a Core recording and a History listen of that recording. Each
listen's lineage must be held or supplied in the History passage. Other
references retain their wire semantics, including withholding and soft
pointers outside the passage. The owner-specific admission rules apply to
both passages. Extension records awaiting document ownership routing
return `Unrouted`. The combined limit is 8,192 records and 32 MiB of
canonical record bodies, with at most 1 MiB per record.

The History lane checks admission in a transaction it rolls back.
The Core lane then commits the catalogue facts, original Core outcome
and replayable intent together. The History lane commits its facts,
affected listen IDs and phase receipt together. Core completes the
operation in a third transaction. Once the first transaction commits,
the coordinator continues the operation after cancellation or loss of
request interest. Reusing the client ID compares the exact scoped body,
including record order and source coordinates. A retry returns the
original outcomes, including a quarantine diagnostic when applicable.

The owner checks the companion identities and acknowledged-write
witnesses under the lease. It drains pending intents and invalidations
before reporting readiness. If replay encounters a permanently invalid
required dependency, it records a terminal quarantine with the original
request and a bounded diagnostic. Already committed Core facts survive.
A transient storage error leaves the operation pending and causes a
paired read or startup to return an error if the drain still fails.
Another relevant change, a paired request or an owner reopen can retry.
Missing, mismatched or rewound companions require explicit recovery.

A portable import with History facts commits both stores through one SQLite
super-journal, which requires rollback journal mode. A reader that opens
before the switch back to WAL blocks it. The committed import still succeeds,
and the next recovery repeats the switch and settles the pair.

## Selected catalogue observations

A native extension host hands an explicit observation act to the Core
lane after checking the selected result's live route, helper approval,
readiness, process and account binding. The coordinator must own the
initialized isolated pair. Core timestamps the first acceptance and
resolves the subject, its account listing, and every referenced artist in
the writer transaction. It mints typed IDs for new coordinates and a
fresh evidence ID for the act. The same transaction writes the bare
holdings and private evidence, records any invalidation, and commits the
original result with its acknowledgement stamp. The operation needs no
History write to hold the observation.

The client ID binds the exact scoped coordinates and projected listing,
attribution and metadata values, including ordered credits and value
states. Navigation, helper process generations, playability, artwork and
the writer's timestamp do not enter the act identity. A retry returns the
original subject, listing, evidence and artist IDs and acceptance frontier.
Reusing the client ID for a different act is refused. A new UUID records
new evidence for the same subject when its metadata or credits change.

## Playback source snapshots

Each ready isolated generation publishes a Core `SourceIndex`. After
paired recovery the writer loads its committed projection in one streaming
read before reporting readiness. The projection groups accepted
`file-of` and `listing-of` bindings by canonical
recording, including bindings through accepted `plays-recording` links and
track aliases. Entries retain concrete endpoints and link witnesses. A held
track's owning release supplies the proof for an edition pin. A direct
recording binding alone supplies no edition proof.

Core updates affected recording groups inside the catalogue or trust
transaction, including internal owner writes without an attached reader.
A mixed operation writes them in its Core intent transaction. Paired
recovery settles History receipts and the Core ledger from that intent.
The writer publishes the corresponding immutable snapshot after SQLite
commits. A failed commit keeps the prior rows and snapshot. A receipt
replay or an identical projection keeps the same rows, snapshot and
process-local revision. Unaffected groups and index shards are shared
between snapshots. The writer reclaims retired snapshots at subsequent
commits after their readers release them.

`AppCore::playbackSources` resolves a current occurrence and up to two
upcoming occurrences against one snapshot. The host supplies the
available files, active listing routes, explicit account grants and service
ranking from memory. The source snapshot carries the owners read by the
coordinator. Listing availability is evaluated against the current routing
table each time the host prepares a decision. A listing with a stored connection requires that exact
route. When an occurrence names its original listing without a connection,
the host's eligible route for that listing can play it as the original.
An eligible original wins by default. With prefer-local, an eligible file
can take precedence. Otherwise accepted alternatives are chosen local
first, then by service rank. Account-scoped grants are for the exact listing
and connection and must match any held private instance, including an empty
instance string. The decision keeps
the original occurrence coordinates, chosen source and connection, binding
witness and selection reason. Source decisions perform neither SQL nor
provider calls. Choosing a rendition is a separate operation.

## Private operation records

Core schema 5 adds `ops_pair_event`, keyed by a unique token with an
increasing generation sequence and an optional unique mixed command ID.
The event stores the exact request, original Core phase frontier and
outcome, original invalidation keys and terminal state. An effective
origin trust change creates an event even if Core has no associated
assertion keys. `ops_pair_progress` binds the History writer origin and
tracks the contiguous settled sequence, number of quarantines and first
diagnostic. Fact frontiers can stay equal across different operations.

Core schema 6 introduces `ops_observation_identity`. Schema 30 keys it by
scope, extension, account, service, item, opaque key and record kind.
Schema 34 tracks retired listing owners. Each coordinate resolves to a
held TypeID. The mapping stays private to the
generation. Documents use the registered account listing and
`private-metadata/1` evidence records. The mapping and acceptance receipt
are outside the document model. A schema 5 upgrade keeps the pair ledger,
receipts and acknowledgement stamps.

Core schema 7 stores one `ops_source_group` row for each canonical
recording with accepted sources. Each row carries the group's member
IDs, ordered source addresses and concrete binding witnesses. The
exclusive owner backfills it from the installed-trust views in the
schema transaction. The upgrade preserves canonical records,
observation mappings, receipts and acknowledgement stamps. Core and
History upgrade in separate store transactions. If the source backfill
fails after History commits its upgrade, Core keeps its prior schema.
Reopening retries the Core backfill with the upgraded History partner
before the coordinator signals readiness. Startup
checks the installed schema, the encoding and unique group membership.
The projection's correspondence to graph facts is maintained by Core's
write transactions under the generation lease. Recovery of externally
modified rows requires a consistent store from an acknowledged cut.
This operational data stays private to Core. Account grants and preferences
come from the host at decision time. Scanner-owned file availability comes
from the same published snapshot as the accepted bindings.

A renamed file is a new file to a scan, which gives it a recording and a
track. The checked move also binds it to the recording and track of the song it
was before. While the move holds, the source groups leave out the file's own
recording and track, so each file has one row. This applies only when nothing
but the scan stands behind them: a rating, an identifier, a playlist place or a
listen in the paired History keeps them listed. A track that a scan gave the
file under an earlier track number of the same disc counts as part of the scan.
When the file is replaced, the
proof of the move no longer matches and the same commit lists the file's own
recording. A track that only scans know takes its title, credits, dates and
position from the tags of the present file. The upgrade to Core schema 35 adds
the indexes that answer these questions and rebuilds the groups of moved files
once.

Core holds private scan roots and file placements. A normalized
absolute root gets a durable local coordinate. Each scan reserves an epoch
for that root. Placement writes carry the selected generation and epoch
and use the expected version at each relative path. A superseded scan
cannot mark files absent. Incomplete directory walks can commit positive
sightings. A previously populated root with no audio files is treated as
unavailable.

A placement reserves a file TypeID at its root and relative path. Its
signature records byte size and modification time in epoch seconds with
a nullable nanosecond fraction. A zero fraction is known when present.
New and changed files are pending. Changes in signature or presence
advance the placement version, which identifies the observation a tag
fill must verify. Removing a file preserves its placement. Two selected
roots have separate placements, even when their coverage overlaps.

The root and placement keys provide exact path reads and bounded,
ordered pages. The pending index covers present pending files. The
scanner loads one selected root from a pinned snapshot and submits
bounded changes through acknowledged delivery. An unchanged scan
reserves an epoch without rewriting its file placements. Private
placement changes leave catalogue frontiers and portable holdings alone.
The local binding preview also pins the private write stamp so placement
commands can invalidate a plan at the same catalogue frontier.
The writer records the transaction's assigned file IDs and versions with
its command receipt. An exact replay returns those original values
even after the scan or placements have advanced.

Core retains a current successful tag capture per assigned file.
The capture stores its placement version, signature, assigned subjects,
full property archive and current private evidence reference. Historical
observations keep their original scope. The current archive records the
fields present at the last successful read, including absence exposed by a
retag. A file that was read and refused, for example because it holds no
audio, is not read again until it changes or a full rescan asks for it. A
file that could not be opened stays pending. The metadata fill passes over
it until the next directory scan, which reads it again. A
managed file is eligible for new playback selections after its current
signature has a successful capture. Pending and failed reads retain the last
successful metadata while other eligible sources can supply the recording.

Core schema 10 records unavailable roots separately from file presence.
A missing directory or a previously populated root that enumerates no
audio marks that root unavailable. A complete scan makes it eligible
again. A partial or canceled scan leaves the last root observation
intact. Playback checks both the root and file in the same immutable
source snapshot. A root transition changes one private root row and
leaves source groups and file placements intact. An occurrence can fall
back to an independently eligible source.

Per-file credit witnesses keep performer and album-artist assignments
separate. A unique matching name or a consistent scoped identifier can
carry an assignment into a subsequent capture. Ambiguous changes get
provisional assignments and contradictory codes keep separate subjects.
Historical evidence remains attached to its original subject.

The writer records the revision it owns for each scanner-asserted
file/track binding. A different affirmative position can retract a
scanner-owned acceptance in the capture transaction. Independent accepted
heads defer the withdrawal. Each verified read with an affirmative
position rechecks deferred bindings, including when it reuses the existing
tag evidence. A subsequent affirmative return can supersede the scanner's own retraction. Uncertain layout leaves earlier
assertions intact. Native source views and private carriers resolve
these same heads.

A completion checks its root epoch, native relative path, generation,
file identity, presence and placement version. The producer compares the
opened file descriptor with the selected path and checks that the file
did not change during the read. The writer rechecks the witness before
commit. Assignment, materialization, current capture, pending state,
source projection and receipt commit together. Exact retries return the
original receipt, including the original evidence ID and version.

On open, the exclusive owner verifies the paired stores and adds the
scan tables and indexes in one Core schema transaction. The migration
preserves placements, accepted assertion history and acknowledgement
state. A schema-9 result with an unsuccessful scan requires a complete
scan to restore root eligibility. The owner refreshes affected persisted
source groups from held bindings. Schema-9 bindings carry no private
scanner ownership and retain their recorded authority.

History schema 2 adds `ops_pair_receipt`, keyed by the same token with the
sequence and Core frontier, the original History outcome and optional
diagnostic. History accepts the next contiguous events. Consecutive events
without a request settle in batches of at most 256 events or about 4 MiB,
with one receipt transaction and one Core transaction per batch, because
every commit and its witness flush the disk several times. Each event keeps
its own stamp in both stores, and a restore settles one event at a time:
the check that discards an interrupted restore relies on both. The receipt
watermark can be one batch ahead of Core settlement after an interrupted
completion. Each History receipt owns the corresponding
`ops_dirty_listen` keys `(sequence, listen_id)`. Reverse indexes select
currently held listens by recording, file, listing, connection, lineage
listener and History provenance. Original alias members provide the
affected subjects on merges and splits, including changes in negative
links. Origin trust changes use the History provenance index, including
attachments to History assertions. Affected IDs are recomputation seeds.

Each store owns `ops_stamp` rows keyed by a local serial. The owner
publishes the latest committed serial and token in the private
`core.sqlite.accepted` or `history.sqlite.accepted` file before
acknowledging that store's write. A stamp and its facts or receipt share
one transaction, including the prepared journal, settlement and retirement
of a rating tag write. A native listen checks the witnessed Core stamp
before it uses a Core recording or source and records that stamp in the
History witness. A paired drain brings both witnesses up to date and
records the latest companion stamp in each. Three-line witnesses without a
companion stamp remain valid and stay byte-identical on a read-only drain
of a legacy pair with no new writes.

Startup checks each witness and any companion stamp against the paired
installations. SQLite can be ahead of its witness after process death.
A restored store missing a stamp acknowledged by either witness needs
explicit recovery. Keep both databases and both witnesses together when
restoring a paired cut.

Store IDs in records crossing the database boundary are portable TypeIDs.
Operational tables and witness files stay private to the generation.

## Paired reads

`readPair` reserves a position on both writer queues. It settles earlier
obligations, publishes both witnesses, and holds new durable writes
through the first table reads of both read-only SQLite transactions. If
either witness cannot be published or verified, the read fails. The cut
includes both fact frontiers and the admitted, settled, applied and
quarantined operation positions. Check `PairedCut::complete()` before treating the cut as
complete. Quarantined cuts remain available for diagnostics.

Import files are parsed on a separate lane. Parsing on the reader lane would
keep both writer queues reserved until the whole file had been read.

An optional scan callback borrows `PairedRead` on the reader lane. Use
its stores, `operation(sequence)` and `affectedListens(sequence, after, limit)`
during that callback only. The operation exposes original Core
invalidation coordinates as well as both phase positions. Writers resume
while the scan holds the snapshots. The
scan can observe its cancellation callback and return early. A slow
scan retains WAL frames, and one scan at a time is admitted. Cancellation,
requester destruction, pin failure and close release the admission fence.
Close waits for the reader to leave before releasing the generation.
Offline callers that need a paired guarantee must acquire the coordinator
lease. Independent store snapshots provide diagnostic reads.

## Listen binding and counts

Inside a paired scan, use `PairedRead::binding`, `count`, and
`recordingCounts`. The result belongs to the scan's `PairedCut`. These
operations require a complete cut and a History count index at its exact
History frontier and applied operation sequence. A quarantined cut remains
available to the caller through the diagnostic scan API. A count or binding
request at that cut returns a recovery error.

`binding` distinguishes an entry's direct recording witness from the
canonical target of a trusted link. It returns the effective same-listen
component and the union of its canonical targets. A conflicting key can
make even one target ambiguous. Repeated plays remain distinct by listen
ID, including plays with the same timestamp.

`CountSelection` names a listener, a set of histories or all histories, and
a qualification policy. The universe includes histories belonging to the
listener's canonical group. The history subset controls how many members
contribute. The entire component still supplies recording claims, exclusions
and qualification observations. An explicit history outside the universe
appears in `ignoredHistories`. The `none` policy applies no qualification
test. A named policy uses trusted `qualified/1` evidence for that name.

An omitted trust selection uses the installation's Core trust facts.
`Selected` evaluates exactly the listed origins, including an empty set.
`All` evaluates all origins. Neither explicit view changes installation
trust. Importing or naming an export origin grants no installation trust.
The filtered result includes the whole universe, partitioned buckets,
merge-rule totals, candidate edges and inert keys. The bulk result emits
only nonzero rows, with the same five recording buckets as a filtered
request for each canonical recording. An ambiguous component can contribute
to several rows.

History maintains raw witness counts by recording and lineage in the
fact transaction. Held lineages determine visibility. At installation
trust and policy `none`, schema 4 stores the difference between each
singleton's raw witness and its effective contribution. Recording rows
track counted and ambiguous plays. Lineage totals track unbound plays,
exclusions and exclusion conflicts. The index retains raw and effective
keys so a witness, an explicit binding and a later retraction each
contribute at the correct cut.

History ingress queues affected IDs in the owning transaction. The
coordinator consumes the paired stream and closes work over both prior
and current accepted neighbourhoods, including a neighbourhood dissolved
by a negative key. It retracts the prior singleton contributions before
replacing memberships. Aggregate changes, queue consumption and the
derived cut advance commit together. The owner can replay the transaction
after an interruption. History 2 and 3 upgrades reconstruct the projection
at the paired fence, preserving facts, receipts and acknowledgement
witnesses.

A filtered lookup reads the requested recording's aliases and aggregate
rows for the selected lineages. Independent overrides at other recording
keys add no per-play work. The reader still visits the listener's
multi-play components to apply history selection and merge rules, and
examines same-listen keys for candidate and inert-link diagnostics. Bulk
counts fold the selected lineages' raw-witness and singleton aggregate
rows once, with component adjustments and Core canonical identities at
the same cut. Explicit trust and named-policy views visit assertion or
qualification seeds across History, then evaluate the components in
scope on the pinned snapshots. Selected playback records listens in
paired History. Legacy playback uses its own history path.

The on-demand `tests/domain/measure_counts.py` exercise takes the paired,
coordinator and Core test callers and a private evidence directory on disk.
It uses GNU time and strace to report process memory, SQLite preads and
database sizes. The driver admits synthetic listens in bounded batches,
checks a seeded aggregate, measures fresh and repeated paired queries and
exercises alias changes and native replay. It removes the populated
fixture directories after each measurement. Its default sizes are
100,000 and 1,000,000 listens. `tests/domain/measure_count_overrides.py`
uses the same callers to measure trusted bindings, marks and mixed
recording keys, then adds connected and ambiguous components and checks
an independent aggregate at each cut.

## Private binding writes

Core schema 11 stores binding indexes, local content witnesses, rule
ownership and pending decisions. It indexes current captured observations
when upgrading. The supported schema-10 predecessor has the scanner root
and slot ownership tables. A local content witness requires the selected
scanner to observe the actual media version.

After the scanner settles a complete root walk or fill, the coordinator
compares the selected generation, the Core frontier and the committed
private write stamp. The writer evaluates current root and capture
coordinates, active trust and revision heads within its transaction.
External moves or replacements that invalidate a matched locator before
commit leave the binding pending. The portable revisions, local source
projection, operation receipt and History invalidation commit together.
Replaying the command returns the originally accepted revisions and
effect counts.

A local restore additionally identifies the previously selected Core
generation in the same private profile. Native restore compares the
carrier's original file, observation and binding records with the held
source cut. The current destination scanner must independently verify the
root, locator and bytes before the restored binding becomes usable. The
private proof is tied to the source database instance. The carrier alone
does not transfer that authority or grant trust to its emitter.

### Isolated recording ratings

The isolated runtime resolves the selected path to an accepted Core
recording, file identity, capture version and native file witness. A direct
set or clear uses the installation listener and its original annotation
keys. The annotation revisions, per-file target decisions and command
receipt commit together. A repeated command returns those original
decisions and revisions. The runtime acknowledgement carries the edit,
file, recording and exact selected value. Stars use presentation steps.

A local act records its held eligible files and classifies candidate,
conflicting, unavailable, unverified and unsupported copies. Target
qualification uses accepted file bindings. Playback source order governs
playback. Capture and binding changes provide observations with their own
provenance. A divergent file can require explicit Apply.

Core schema 12 adds private rating operations to the Core 11 binding
schema. The file capture uses the binding scanner's versioned native
witness for device, inode and change time alongside size and modification
time. An equal-tag reread records the fresh witness under the held
evidence identity. A capture needs a native witness for file preparation.
When the capture holds a whole-file proof, the selected bytes must match
that proof. Each alias used to authorize the edit must retain an originally cited
acceptance. The original annotation revisions remain addressable when
their subjects split.

The file lane prepares a same-filesystem candidate with the source's
owner, group, permission bits, access ACL, supported user extended
attributes and the filesystem no-compression flag. Publication requires an owned, writable regular file with
one link and a parent reached without symbolic links. Unsupported inode flags,
extended attributes and layouts produce a scoped refusal. The worker
syncs the staged file and directories, then commits a private manifest
with the native identities and whole-file digests. A committed manifest
whose witness cannot be published retains its staged file for recovery.

The serialized Core writer revalidates the claim before the short
filesystem operation. It checks the original edit, binding, capture and
attempt against the current cut, so an unrelated catalogue change leaves
a valid claim usable. The operation holds exclusive Linux file leases
and moves the original to an unused private name before moving the
prepared inode into the vacated path. Both moves require an empty
destination. A conflicting file at either destination is preserved.
The original remains available in the private work directory. The
file lane verifies the actual path, original and published bytes and
attributes, and syncs the directories before Core commits completion.
A published file also gets a targeted native capture when its placement
still has the expected version.

Restart on the same installation reconciles a committed manifest
against the named inodes and bytes. A vacant source path with the
original and unused output still held can be restored to the original
inode. A verified publication completes against its existing bytes.
An unexplained source, replacement or missing artifact stays in
conflict. Catalogue exports carry no executable operation or authority.
The runtime schedules work from edits, explicit resolution and startup.
The paired owner serializes edits, claims, cancellations and the
filesystem operation. Verifying audio bytes runs on the file lane.

## Paired recovery checkpoints

The isolated checkpoint caller reserves the paired writer queues through both
snapshot pins. The bounded scan runs after admission resumes. It copies the
pinned portable holdings into a local temporary SQLite database, then closes both
snapshots before encoding or verifying the MLB. A checkpoint samples both WAL
file sizes while the writers are still fenced, so the growth budget includes
writes acknowledged during scratch setup. A cut with unsettled or
quarantined paired work refuses publication. Its frontier describes the
holdings present at the cut. Subsequent writer acknowledgements can advance
the live stores beyond that point.

The private draft-6 MLB carries Core and History records, including source
observations and their causal claims, active sections and explicit retirement
markers. A section preserves occurrence IDs, duplicate recordings, display
and cue fields, current order, former places and revision controls. The
private section member `org.muzaiten.recovery-queue.v1` stores the queue role,
key, display name, original source, cursor, save time and ring coordinates.
Retired sections carry their identity and revision without a body. Private
`org.muzaiten.recovery-retired-section-row/1` records retain their former
section bodies as archival data. The standard listen occurrence identifies a
place defined in the current segment or a verified ancestor. The personal
`org.muzaiten.recovery-listen-occurrence/1` extension preserves the identity
when the place has no such definition. An existing sidecar-only listen keeps
its original body when a lineage advances or compacts. A withheld occurrence
can be disclosed in the standard field once the chain defines the place.
When a place has no wire definition, a private fallback can carry its ID
while the standard field retains its withholding marker.

The private MLB header member `extensions.org.muzaiten.recovery-listener.v1`
identifies the installation's own listener, even when every listen or rating
in the bundle belongs to another listener. Ordinary import grants no authority
from this member. Verification reports `local_listener` as null for a chain
that omits the member. Publication from the matching live pair can supply it.

The private configuration `org.muzaiten.recovery-trust/1` records installation
trust bases as data. A later configuration replaces it by chain position.
Personal `org.muzaiten.recovery-event-…/1` configurations carry selected
play, queue-removal, radio-pick and forget-behavior observations in History
sequence order. Their JSON data preserves known observation fields and
keeps local path references. Playback URLs, credentials, private command
receipts, raw native playback snapshots, delivery obligations, live source routing, caches and approval
state are outside the inventory. Verifying a checkpoint grants no trust or
delivery authority.

Each installation and pair of writer origins has its own folder. The
manifest names the exact segment chain and stores both source frontiers and
the settled pair sequence. A segment becomes immutable after verification,
file sync and no-replace publication. The directory is synced before the
manifest is atomically replaced and synced. An interrupted publisher leaves at
most one attempt in the lineage's owned staging directory. The next publisher
holds the lineage lock while it checks the verified manifest and reclaims the
attempt. A durable staging link identifies an unselected candidate at the
original base. A failed directory sync at the manifest boundary is reported as
uncertain and the visible manifest is reread. The previous manifest and its
immutable segments remain available.

Delta selection compares canonical bodies against the last verified chain,
including changes at existing identities. Compaction verifies and publishes
a standalone representation of the previously published cut where the current
draft can represent the effective configuration, retirements and references in
one document. Its capture time stays with the source cut. A standalone
closure refusal, resource refusal, cancellation or pre-manifest I/O error
preserves the prior published point. New dirty cuts can advance that point
through sixteen segments. At that depth a dirty cut requires lossless
compaction before advance can publish it.

`discoverCheckpoints` and `inspectCheckpoint` read the recovery folder without
opening a store or resolving an active generation. A current or retained
manifest is the publication witness. Each accepted segment must pass the native
MLB reader and match its manifest digest, generation, and three-part lineage.
The verified prefix uses the cut, capture time and listener from the headers
through its own tip. A completion time belongs to a complete manifest.
Discovery prefers the verified current manifest. On damage it checks retained
manifests and verified prefixes, comparing ancestry and all three frontiers.
Exact inspection requires the installation, both origins, generation and
digest within one published chain. A segment or staging file alone carries
no publication authority.

Discovery reads a healthy current chain once per lineage and reuses already
verified prefix evidence when checking matching retained manifests. After a
chain failure, a strict read ending at the intact prefix certifies that cut.
A request admits up to 256 lineages, 32,768 directory entries and 4,096
manifest reads. The serialized and decoded budgets are shared across MLB
chain attempts, and the metrics count the admitted bytes and checked segments
across those attempts. Each strict reader uses the checkpoint retention bound.
Cancellation is checked while enumerating and reading, and a directory change
during inspection asks the caller to retry. The reader leaves publication
locks and files untouched.

### Fresh isolated restore

The restore worker verifies the selected manifest chain while sending its
records into the same bounded staging tables as portable import. It loads a
fresh paired generation in a private sibling directory. The Core and History
stores have fresh writer origins and share the selected listener ID. Source
Core trust continues with a predecessor basis, and explicit user grants from
the selected checkpoint retain their user basis. The last trust payload in
the verified chain supplies the effective grants.

Core schema 19 records proposal carriers alongside orders so the restored
proposals retain their source independently of import receipts. History
schema 8 retains validated legacy occurrence witnesses alongside immutable
listen bodies. The native listen lookup resolves a concrete standard field
first, then uses its validated sidecar. A withheld field and its private
recovery witness can coexist. Draft-6 checkpoints preserve both forms.

Core schema 20 holds genre aliases and ignored radio genres for the selected
generation. A fresh restore adopts the last complete genre settings payload
in the verified chain. A payload with empty lists represents explicit
removal. A chain with no payload has no genre settings to apply. The legacy
library owns its own separate genre settings. Ordinary import and sharing
carry no operational genre configuration.

The fresh pair adopts the checkpoint's queue documents and cursors. Scoped
passages retain their source digests and original bodies. Each proposed order
is stored under its original playlist and digest. Runtime observations are
restored through the checkpoint field allowlist. Source locators are portable
evidence. Local media availability still requires a local placement witness.
Provider credentials, operational receipts, report associations and grants
are outside the restored runtime state.

Publication takes place after cold store reads, a settled paired cut check,
and syncing the receipt, databases and staging directories. Before allocating
the staged pair, the worker records exact staging ownership (directory leaf,
device, inode and minted generation) under the parent lock and reclaims only
an interrupted owned stage on the next attempt without scanning by prefix or
touching unrelated siblings or published destinations. The destination parent
is synced after a single no-replace rename and the ownership record is cleared.
The pre-existing profile retains its own generation selection.

### Used-installation activation and listener reconciliation

Activating a verified checkpoint onto an existing isolated profile preserves
both the source checkpoint and the prior generation untouched. Preview runs
strictly read-only against the prior pair and staged checkpoint in anonymous
temporary databases, using `CoreView` and canonical alias resolution to report
verified local and source listeners, unknown source identity, personal ratings
and preferences (equal scores, competing heads and causal resolution), foreign
annotations and listen totals.

Activation requires exclusive ownership of the profile runtime lock
(`state/muzaiten.lock`), the generations directory lock and the prior
generation lease before creating a fresh `localgen_…` generation. It records
provable staging ownership (`data/generations/.muzaiten-restore.owner`) before
bulk allocation and reclaims only an interrupted unactivated stage on retry
without deleting `selected.cbor`, the prior generation, active leased
generations or unrelated siblings. The new generation merges facts, playlists,
queues (preserving conflicting orders as inspectable proposals and demoting
colliding active queues to saved queues), recovery witnesses and runtime
observations from both the checkpoint and the prior generation, while
preserving descendant trust withdrawals so revoked user grants are not
re-introduced across multi-hop restores.

Two distinct listeners are reconciled only on explicit `--link-listeners`
confirmation, which mints an accepted `same-listener` link (`from < to`,
superseding any prior heads on that key) authored by the new generation's Core
origin. Refusing reconciliation (`--keep-separate`) keeps both listeners
separate, and foreign listeners never enter the local listener's alias group.
After cold verified reopen (`PRAGMA quick_check`, `PRAGMA foreign_key_check`,
settled paired cut, identity and reconciliation verification), writing
`activation-receipt.cbor` and syncing the generation tree, activation atomically
replaces `data/generations/selected.cbor` and syncs `data/generations`. Pinning
the source digest, prior generation and operation ID in `selected.cbor` and
`activation-receipt.cbor` rejects stale confirmations and replays exact retries.
Because delivery obligations, operational receipts and native listen
associations stay out of the new generation, restarting `muzaiten` with
`MUZAITEN_STORE_GENERATION=selected` produces no unsolicited external delivery.
