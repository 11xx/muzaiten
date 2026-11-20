# Extension v1 service proposal

This document specifies messages for the offline service fixture. The running player's supported messages are documented in [Extensions protocol v1](../extension-protocol.md).

## Negotiation and requests

A manifest lists the capabilities essential for startup in `capabilities` and additional capabilities in `optional_capabilities`. Both arrays contain distinct tokens and their intersection must be empty. A missing essential capability prevents startup. The host includes supported, approved capabilities from either array in `hello.granted`. The helper echoes that set once and uses only the granted methods for the lifetime of that process. An optional capability may first appear on a subsequent launch. The helper's release string identifies the executable in the handshake. The manifest format, JSONL envelope and negotiated protocol each retain version 1.

A request has an originator, identified by its direction on the pipe. Each originator allocates its own strictly increasing positive JSON-safe integer IDs, starting at 1. A reply or cancellation refers to the request in the corresponding direction. A helper can send request 1 while answering host request 1. Each side may have sixteen unresolved outgoing requests, counting sent requests awaiting cancellation. The existing deadline, bounded late-reply history, 1 MiB line and single terminal reply rules apply in each direction. Process exit retires both spaces.

An action that requires time at a keyboard returns a ticket promptly. Waiting for user input holds the ticket until answered, cancelled, invalidated or expired. A ticket occupies no ordinary request slot. The host bounds and displays outstanding interactions. It sends the terminal outcome as a fresh request. Closing a prompt, connection replacement, timeout and process exit must each release the ticket.

## Connections and sign-in

A connection identifies an extension-account binding; the initial pending sign-in has a connection as well. The host owns a local, opaque connection ID and a monotonically increasing generation for its current lifecycle. It sends `{connection,generation}` on account-scoped requests. The helper echoes the same pair on replies carrying account data. Replacing an account allocates a fresh ID. Signing out retires the old context and clears its pending interactions and leases. An old ID cannot implicitly rebind outstanding work.

| Method | Caller | Parameters | Success |
| --- | --- | --- | --- |
| `auth.begin` | Host | Connection, generation | Accepted interaction ticket |
| `auth.interaction` | Helper | Connection, generation, prompt kind and kind-specific parameters | Host-issued ticket and expiry |
| `auth.answer` | Host | Connection, generation, ticket, outcome and any kind-specific answer | Accepted |

These methods require the `auth.interaction` grant. The offline example uses `confirm`, with outcomes `confirmed` and `cancelled`. The host owns the prompt. A real extension also needs typed URL, callback, device-code, masked-input and choice forms with the same lifecycle. The exchange is the helper's responsibility. Credentials and callback parameters stay off catalogue pages and out of diagnostics. Tickets are scoped to one process and connection generation. A stale answer returns `stale_interaction`; it cannot sign another connection in.

## Catalogue pages and credits

`catalogue.page` requires the `catalogue` grant. Its parameters contain a connection, generation, destination, and optionally a cursor returned by the same destination. A result contains the connection, generation, an `items` array, and a `next` cursor or null. A page carries at most 200 items within the wire line limit. Search and detail use the same item representation. The host associates every reply with the requesting destination and navigation generation. Cancelling a search and opening a new one prevents the previous reply from replacing the new page. A cursor belongs to its connection and generation; after sign-out or a stale cursor the client starts a fresh enumeration.

A provider item has a catalogue reference `{service,item,key}`, a public or account scope, and descriptive `fields`. A playable item also carries the listing form and available renditions. Public keys must be known to identify the catalogue item across accounts and instances. Unknown scope is treated as account-local. A helper must keep credentials, transient stream URLs and account-only response data out of public fields.

Each ordered credit supplies the source's displayed name, optional join text, and an artist reference. On the wire the artist reference is a scoped service object, for example `{"service":"example","item":"artist","key":"b"}`. The host resolves it to the held artist ID before emitting the portable credit. A name alone never authorizes that resolution. Two distinct artists called “North” remain distinct; a repeated artist key identifies the same source artist on subsequent pages. If a qualified mapping is ambiguous, retain the stated source credit and present the unresolved match. Never attach the first artist returned by a name lookup. For an account-scoped key the connection participates in lookup. Import the page's admissible facts atomically before publishing a persistent catalogue result.

The following fixture demonstrates two simultaneous request spaces, completion of a host-owned prompt, paged catalogue identity and cancellation. Run it via `python3 tests/extension_service_exchange.py`. The fixture uses JSONL pipes and synthetic records. Host and helper conformance will additionally require the implemented caller to refuse stale or malformed results at its own boundary.

## Readiness, accounts and local state

An extension publishes capability-specific `status` notifications with a state of `ready`, `needs-sign-in`, `degraded` or `unavailable`. Include the connection and its generation when the condition is account-specific. A host-owned reason code distinguishes a storage refusal from an upstream outage. Both leave the queue and existing durable obligations intact.

| Grant | Message | Lifetime and effect |
| --- | --- | --- |
| `connections` | Helper requests `connections.open` with an opaque helper account reference and display name | The host resolves the private association within this installation and the approved extension, returning its connection and generation. Explicit removal retires the association. Reconnecting invalidates generation-scoped approvals. Replacing an account produces a fresh connection. |
| `work.status` | Helper notifies `work.status` with connection, generation, active count, pending count and optional next-wake time | Active work keeps the process alive within its operation deadline. Queued work with a future wake may let it exit. The host durably schedules that wake when enabled. Disabling retains the backlog and suppresses wakes. |
| `secrets` | Helper requests `secrets.get`, `secrets.put` or `secrets.delete` with connection, generation and a slot name | The approved extension fingerprint and exact connection identify the namespace. The host distinguishes missing, locked, denied and unavailable. Secret values may travel only in the dedicated interaction or secret message and are excluded from logs, captures, status and exports. |

A user explicitly selects a backend when the keyring is unavailable. An optional passphrase store uses maintained authenticated encryption and a password KDF. Changing backends verifies a new copy before deleting the old one. Memory-only sign-in lasts for the session. Sign-in and approvals belong to the local installation. Portable connection facts can preserve their identity through restore. Reassociating them with an account requires a new user grant.

The connection service migrates the host's `extensions.sqlite` from schema 1 to 2 by adding its account associations in one transaction. It preserves every existing event row, sequence, acknowledgement, session checkpoint and payload byte. Lease/report persistence then advances schema 2 to 3. An installation going directly from 1 to 3 applies both migrations in order. Pending legacy events with no recorded connection remain attributed to their original extension and session. An ambiguous legacy association requires reconciliation before provider delivery. An earlier binary that encounters a newer schema refuses without modifying it. The operational schema integer has no effect on the JSONL version.

## Artwork resources

A catalogue page can name artwork by a helper-owned `ref` (up to 512 UTF-8 bytes) and optional digest and dimensions. `resource.fetch` takes the connection, generation, ref and a fresh host ticket. The helper writes beneath its own cache directory and replies with the same ticket, relative path, byte size, lowercase SHA-256 and MIME type. The host opens a regular file beneath the approved root and reads, checks and decodes the same bounded snapshot. The host validates size before allocation, bounds the actual read, checks the digest against those bytes, and passes the verified bytes to the decoder. Reject expired tickets, stale generations, out-of-root files, inconsistent metadata or excess decode cost. Use a placeholder on failure and retire the ticket on every terminal outcome. The helper owns cleanup of its temporary file after the host acknowledges consumption or the ticket expires.

Initial acceptance budgets are 8 MiB encoded, 32768 per dimension and 64 MiB for decoded pixels. After consuming a resource the host sends `resource.consumed` with the same connection, generation and ticket. A cold or unusable cache must leave the destination usable. Durable artwork observations and their portable IDs remain independent of a cached rendition.

## Playback leases and reporting

With the `media.resolve` and `lease` grants, `media.resolve` additionally takes connection, generation, occurrence, purpose and rendition policy. A success carries the requested occurrence, a process-scoped lease token and an ephemeral handle with URL, expiry, actual per-track rendition and bounded non-secret report context. Keep the source binding on its occurrence. Record the actual playable source on the listen. The host ranks eligible sources first, then chooses the best permitted rendition of that source. A strict unavailable rendition returns `rendition_unavailable`. Album-level advertised quality supplies no per-track entitlement.

Before a prepared handoff or resuming after a long pause, the host rechecks time and context and calls `lease.check` with the lease, connection, generation and occurrence. A valid response supplies its current expiry. An expired, released, replaced or wrong-context lease returns `lease_unavailable`. The host resolves afresh while the occurrence still qualifies. Dropping an unrelated queue item preserves the active occurrence and lease. An active lease prevents idle stop. The host sends `lease.release` on terminal use. A helper may invalidate a lease early with a scoped notification. The host rejects late replies from an old process or play session.

The durable `playback.session` event keeps its existing stream sequence and immutable session/event identity. New events additionally identify the actual connection and generation, occurrence, session-local lease correlation and rendition. Keep the delivery URL transient. Preparing a next track generates no rendered-progress fact. The host commits an event to the outbox before delivery. A local append failure blocks admission of new reportable service playback until storage recovers. The helper acknowledges cumulatively only after it durably accepts the corresponding events. A crash between commit and acknowledgement replays the identical event. Reusing its identity with changed content is a conflict. A helper's upstream outcome may remain unknown after sending. Host acknowledgement and redelivery convey no provider-side retry policy.

## Commands, destinations and reserved capabilities

`library.read` takes a typed query scoped to approved listings or owned queue occurrences, a bounded page size and cursor. File locators require a separately approved `library.files` grant. `library.command` takes a stable operation ID, command, expected revision and typed arguments. Enqueue and candidate-link proposals use the same coordinator as native UI. A replay returns the previous result for the same act. A changed payload under a used ID or a stale expected revision is refused. Granting catalogue browse alone cannot create a library mutation. The host-owned native destination renders versioned pages with text, headers, lists/grids and declared actions. It owns focus, accessibility and authorization.

Playlist publication, custom surfaces and metadata tag writing are reserved for separate contracts and acceptance. Only a delivered method may appear in the granted set. A universal UI renderer and a shared artwork store are independent of the first native destination.
