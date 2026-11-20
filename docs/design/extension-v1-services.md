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
