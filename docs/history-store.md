# History store

`domain/HistoryStore.h` is the History entry point in the non-GUI
`muzaiten_domain` library. The app and CLI select the legacy generation.

## Installation and snapshots

`HistoryPath::checked` takes the same explicit private profile and local
generation ID as the [Core store](core-store.md). It checks both database
paths and their SQLite sidecars. The generation contains `core.sqlite`
and `history.sqlite`, with application markers `MZCO` and `MZHI`.
History schema 1 binds the local generation, listener and companion Core
writer identity. History has its own writer origin. Each identity is
retained across opens.

`InitializePair` reserves a fresh generation directory and creates both
stores. An existing directory, an interrupted initialization or one
remaining store requires an explicit disposition. `WriteExisting` and
`ReadSnapshot` check the selected pair. Writers manage SQLite WAL recovery,
retain the sidecars, and clear checkpointed WAL frames on clean close.
Snapshots use a read-only database connection
and can inspect the WAL without creating sidecars or checkpointing data.
A missing or unusable journal required for a snapshot can require a
writer reopen.

Open and use each handle on its owning thread. A read snapshot pins the
committed History frontier with its view of the facts. A writer can
commit while an independent read snapshot still sees that earlier view.
Open the writer before snapshots in a process that uses both. SQLite
shares the first in-process WAL index mapping between connections. A
reader-first mapping is read-only until its last local reader closes.
Pair validation establishes installation identity. Coordinating Core and
History reads at one cut belongs to the two-store read barrier.

## Scoped records and indexed reads

`accept` takes History-owned record bodies from an admitted MHM or MLB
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

The client mints a `listen` ID for each observed play. Pass that ID,
a held Core recording, canonical event time, and an optional canonical
file or listing witness. A supplied file, listing, or connection must
be held in Core. History records the local listener's native lineage
on its first successful play.

History commits the lineage if needed, listen, indexes, frontier and
command outcome in one transaction. An exact retry returns the original
listen ID, lineage ID and accepted frontier. An ID reused with different
command data refuses. Two genuine plays have distinct IDs even if their
remaining data agrees. A failed or cancelled commit retains no act or
command receipt.

The History SQLite `ops_command` table is installation state. Portable
record reads expose the History facts. The writer API serves the isolated
domain layer. Command dispatch, writer leasing and recovery of operations
that involve both stores are responsibilities of the generation coordinator.
