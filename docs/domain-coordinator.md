# Domain command coordinator

The non-GUI `muzaiten_domain` library provides `DomainCoordinator` for an
explicit, private [Core](core-store.md) and [History](history-store.md) pair.
The public app and CLI select the legacy generation.

## Ownership and reads

Runtime and offline clients use the same coordinator and generation lease.
The lock file is `<selected data>/generations/<localgen>.lock`. Its inode
stays in place across clean shutdown and process death. A second writer
for that generation receives `Busy` before it can open a writable
connection. Other generation IDs have independent leases. A state
directory override does not change the lease identity.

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
  [Preparing a selected observation](extension-protocol.md#preparing-a-selected-observation).
  Trust changes compare the origin and decision.
- A rating or preference uses the installation writer origin and trusted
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
