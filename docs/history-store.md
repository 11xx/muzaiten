# History store

`domain/HistoryStore.h` is the History entry point in the non-GUI
`muzaiten_domain` library. Ordinary desktop and CLI startup selects the
legacy generation. An explicit isolated desktop generation uses its paired
Core and History stores.

## Installation and snapshots

`HistoryPath::checked` takes the same explicit private profile and local
generation ID as the [Core store](core-store.md). It checks both database
paths and their SQLite sidecars. The generation contains `core.sqlite`
and `history.sqlite`, with application markers `MZCO` and `MZHI`.
History binds the local generation, listener and companion Core writer
identity. History has its own writer origin. Each identity is retained
across opens. History indexes raw witness counts, effective singleton
adjustments, listen components and the derived paired cut. Schema 5 stores
installation-local event records and the display snapshots used by the desktop.
The owner upgrades supported older schemas transactionally and preserves
existing facts, provenance, frontiers, command outcomes and accepted-write
witnesses. Binding and count operations
use the [coordinator's paired read](domain-coordinator.md#listen-binding-and-counts).

`DomainOpen::InitializePair` reserves a fresh generation directory and
creates both stores. An existing directory, an interrupted initialization
or one remaining store requires an explicit disposition. The
[domain coordinator](domain-coordinator.md) primes both owners.
`HistoryStore::open` checks the pair and pins a read-only snapshot.
Writers manage WAL recovery, retain the sidecars and clear checkpointed
frames on clean close. Snapshots can inspect the WAL using existing
sidecars. A missing or unusable journal can require an owner reopen.

Open and use each handle on its owning thread. A read snapshot pins the
committed History frontier. A writer can commit while a pinned reader
still sees that earlier view. Pair validation establishes installation
identity. Coordinating Core and History reads at one cut requires a
two-store read barrier.

## Scoped records and indexed reads

Scoped admission takes History-owned record bodies from an admitted MHM or MLB
passage. The ingress caller checks the whole document's closure and
disclosure policy. History checks each record's canonical CBOR, pinned
draft 4 shape and record semantics. The transaction limit is 8,192
records, 32 MiB of input and 1 MiB per record. Batch failure or cancellation
preserves the prior frontier and holdings.

History holds lineages, listens, evidence with History owners, and
assertions whose primary subject or source is a history or listen.
This includes `same-listen`, `listen-of` and `excluded/1`. Evidence about
an assertion must reach a routed History holding. Unresolved ownership
and extension material awaiting document-level routing return
`Unrouted`. Catalogue facts, listener bindings, ratings and their soft
`rating-context/1.value.listen` pointers belong in Core.

The stored canonical bodies keep distinct IDs, exact time precision,
original time text, and the distinction between withholding, omission
and concrete values including false. Compatible disclosures join under
the draft 4 immutable-record rules. References into Core retain public
IDs, and a scoped passage can carry a witness whose record is outside
the passage. Locally held lineages must agree with their listens'
witness kinds. Causal parents and citations can remain external.
A held parent of a different key and a cycle remain inspectable as
diagnostics. Only effective same-key edges retire revisions.

A point lookup uses the public-ID index. Lineage pages order by full
wire UTC ascending, then by public listen ID, with entries without UTC
following in public-ID order. Use the returned keyset cursor on the
same snapshot for a stable traversal. Evidence lookup selects an exact
subject and evidence kind. Link and annotation head lookups return
original-key model heads. They do not evaluate Core's trust and aliases.
Citation lookup returns original target IDs in record order.

## Native listens

The client mints a `listen` ID for each observed play. Submit a `ListenCommand` with that ID,
canonical event time, and the track's display snapshot. An unassociated track
can omit the recording. Each supplied recording, file, listing, connection or
occurrence must be held in Core. A former place or a place in a retired section
remains a valid witness to completed playback. Live playback selection checks
current membership separately. History records the local listener's native
lineage on its first successful play.

History commits the lineage if needed, listen, indexes, frontier and
command outcome in one transaction. An exact retry returns the original
listen ID, lineage ID and accepted frontier. An ID reused with different
command data refuses. Two genuine plays have distinct IDs even if their
remaining data agrees. A failed or cancelled commit retains no act or
command receipt.

Own-library recovery keeps completed listens under their original IDs.
`HistoryStore::listenOccurrence` returns a standard occurrence field or a
verified private witness retained by schema 8. The lookup keeps the canonical
listen body intact. A later disclosure must agree with the saved witness.

The History SQLite `ops_command` table is installation state. Portable
record reads expose the History facts. The replay compares the exact
canonical listen body before applying an optional frontier precondition.

For a durably admitted extension playback session, the owner commits a
private association in the same transaction as the listen and receipt. It
uses the original session and account and stays outside portable records and
exports. The History owner retires the pending association after the outbox
commits it. On restart, the owner reconciles the selected generation's write
witness before recovering acknowledged listens and their pending associations.
Associations staged in scrobble metadata are recovered against the original
native receipt in the same generation. An orphaned stage has no delivery
effect. A failure before the History transaction commits leaves nothing to
deliver. An interrupted acknowledgement can be replayed with the exact ID
and command data.

## Desktop playback and imports

Completed listens and finalized play events are independent streams.
Play events include skips, stops, rendered time, source, shuffle mode and
session context. Queue removals and radio picks are record-only event rows.
Rating context is private Core evidence on the accepted rating annotation.
It can carry a soft pointer to the accepted listen that is currently playing.

ListenBrainz backfill writes imported lineages, listens and provider-row
evidence. A provider row keeps its own identity even when another row has the
same timestamp, artist and title. Unmatched rows have no recording pointer.
Last.fm count sync writes aggregate-count evidence on its imported lineage.
Selected backfill cursors and completion markers live in private state.

The Listening History panel shows completed native listens and delivery counts.
The panel can queue a selected listen for a destination, retry pending
deliveries or clear pending rows. Forget listening behavior records a cutoff for
recommendation history, with optional inclusion of imports. Completed listens
and delivery receipts remain visible.
