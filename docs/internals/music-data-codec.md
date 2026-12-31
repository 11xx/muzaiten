# Internal music-data codec

The C++26 target `muzaiten_musicdata` uses libzstd for framing and GLib
for SHA-256. Its contract is [MDM 1 and the draft 6 carriers](../../cmake/music-data.pin).
The CTest suite verifies the [pinned synthetic inputs](../../tests/musicdata/fixtures.md)
and exercises TypeIDs, canonical records, diagnostic twins and frame streams.

## Records and TypeIDs

- `TypeId::parse` and `TypeId::format` preserve all 128 UUID bits, including
  foreign versions and variants. `TypeId::mint` assigns a UUIDv7 from the
  current Unix millisecond and Linux kernel randomness. Callers choose the
  prefix and own the lifecycle of the assigned identity. The overload taking
  a Unix millisecond and ten entropy bytes supports reproducible allocation.
- Use `TypeId::forAuthorityRecord` when fetching an authority's own record.
  It accepts canonical nonzero MusicBrainz keys for recording, work, artist,
  release group, release and release track. It derives the UUIDv8 from the
  SHA-256 of the entire key. A held file or playlist subject keeps its assigned
  identity when a tag or catalogue row supplies an MBID. Identifying and
  aliasing subjects requires separate evidence and decisions.
- `recordSize` checks one canonical CBOR item at the start of a sequence
  without building a value tree. `decodeRecord` and `encodeRecord` handle
  one complete item. Integers span −2⁶⁴ through 2⁶⁴−1. A `Negative` stores the
  CBOR argument, so argument zero represents −1. Strings require strict
  UTF-8. Map keys are compared by their canonical encoded bytes. Tags carry
  their number and child value as ordinary structure. The root is at depth
  zero and each array element, map key or value, and tag child adds one edge.
  The limit is 64 edges.
- `dumpTwinRecord` and `buildTwinRecord` convert one item to or from one
  LF-terminated JSON value in memory. The twin uses exact decimal integers
  and explicit wrappers for bytes, tags, and maps that cannot use ordinary
  JSON object keys. The reader allows up to 193 JSON edges to account for
  those wrappers. Tag 262 uses `$json` when its embedded bytes reproduce the
  profile's compact JSON within that limit. Otherwise the twin carries the
  original bytes in the general tag form. Callers choose input byte budgets
  for these materializing operations.

## Frame streams

`FrameReader` selects MZT 1, MHM 1, or Music Library Bundle 1 by the binary
label. It matches the first frame's single `header` record against the
label's `format` and unsigned `version`. It verifies each complete frame
before returning its payload. Use `recordSize` to iterate whole records
within the returned span.

Each Zstandard frame declares 1 byte through 4 MiB of content and a window
of at most 8 MiB. The reader checks both bounds before decompression and
checks each block against the 128 KiB maximum. It requires a verified content
checksum and checks the decoded length against the declaration. Dictionary
fields, reserved descriptor bits, skippable frames and bytes outside the
frame sequence are refused. The reader holds one decoded frame plus the
decoder workspace and one input block. Its optional cumulative budget counts
decoded bytes, including the header, and returns `RESOURCE-REFUSED` before
decoding a frame that would exceed the budget. It imposes no default document
size limit or compressed-byte or time budget.

The caller must drain `nextFrame` to exhaustion for a successful transport
result. Frames obtained before exhaustion are provisional. `FrameWriter`
takes whole canonical records, emits a dedicated header frame, and groups
subsequent records near 64 KiB where their sizes permit. It defaults to
compression level 3. Call `finish` to emit pending records, then flush and
check the underlying stream before publishing the result. Compression can
vary while the canonical record sequence stays byte-identical.

## Carrier structure

`checkDocumentStructure` takes an input stream at the carrier label and
returns its carrier after reaching EOF. It accepts MZT 1, MHM 1 and Music
Library Bundle 1 at draft 6. It checks the closed CDDL record shapes,
TypeID spelling and typed prefixes, extension-map namespaces, required
capabilities, kind order and bundle section order. Each bundle section starts
its own order for occurrence and history records. The trailer must give the
exact positive counts and SHA-256 of the original record bytes from the
header through the record preceding the trailer. The whole-stream digests
in fixture `records.sha256` files include the trailer.

The checker uses the core value shapes by default. Callers can select
`ValueProfile::Muzaiten` to enforce the separately pinned application
value shapes. Fields declared opaque by the selected schema accept
canonical CBOR without interpreting payload members or tag numbers.
At an annotation's optional value boundary, a direct withholding marker
must carry one of the four class names. Inside an otherwise opaque
annotation payload the same tag number remains ordinary data.
The build compiles the pinned CDDL and registry into C++ tables. Reading
requires the native library and its framing and hash libraries.

The optional `decodedBudget` counts cumulative decoded frame bytes.
`recordValueBudget` defaults to 16 MiB and admits each record before any
value tree is allocated. It accounts for value slots, array elements,
map pairs, tag children and copied string payloads. The decoded frame,
decoder workspace and allocator metadata use separate memory. The reader
discards each record after validation. `RESOURCE-REFUSED` reports local
budget exhaustion without a document validity judgment. No serialized
document size limit is applied at this layer.

This check establishes structural integrity.

## Strict reader

`readDocument` validates the pinned MDM 1 draft 6 semantics while traversing
the same original records. It resolves typed references and checks portable
identity uniqueness, kind order and semantic sorts, occurrences and selected
playlist history, evidence and assertion semantics, and sharing admission.
Its result contains retained cross-key, cycle, and incoherent-edit diagnostics
in ascending `(rule, id, parent)` order. A well-formed foreign assertion
carries its own attribution and state.

MZT closes the carried graph around its playlist and occurrence places.
MHM checks the declared inventory and selected, context, and support tiers.
In playback evidence, `previous` is a generic TypeID. A recording or listen
named there must resolve to a carried record of its own kind.
MLB permits disconnected library holdings and resolves each section's
outbound references through the segment and its verified ancestors. Supply
ancestors in root-to-parent order. Each segment binds its immediate
predecessor's generation and trailer digest. `BundleChainError` reports the
last verified generation and digest when a chain fails. The file reader
opens the next segment after its predecessor verifies, so a missing file
reports that same recovery point. Optional
`currentRevision` checks an MZT's concrete base revision. Its
`ValueProfile::Muzaiten` mode adds the application shape and classification
rules to core sharing admission.

The `mdm-conform FILE` build target exposes this reader to file-based
conformance tests. It returns a JSON result and exits 0 after verification.
An invalid document exits 1, invocation or input I/O failure exits 2, and
local resource refusal exits 3. `--base FILE` is repeatable. Use
`--profile muzaiten` for the application profile or
`--current-revision REVISION` for the optional MZT precondition.

The record-value limit, cumulative decoded-byte limit, and aggregate
semantic memory limit are independent. The CLI exposes them as
`--value-bytes`, `--budget-bytes`, and `--retained-bytes`. The default
128 MiB aggregate budget counts allocated graph, causal and history
indexes and verification work buffers. The semantic reader keeps one
preceding extension's encoded sort key and one binding tuple for the
active playlist. Edit values and immutable member signatures are retained
as digests. Expanded history membership indexes count against the
aggregate limit. Frame workspace, the admitted current record, temporary
single-record encoding, allocator metadata, and fixed-size digest
contexts use separate memory. The decoded limit is optional and applies
across the supplied chain. Product routes own serialized input limits.

The receiver's trust policy, stateful absorption, and views live outside the strict reader. Inventory and causal closure describe the
carried facts. Claimed provider and store coverage, the classification of
opaque data, and authenticity require information outside the document.

## Private conformance store

~~~text
mdm-conform init STATE_DIR
mdm-conform import STATE_DIR FILE [--mzt-bytes N]
mdm-conform export STATE_DIR PLAYLIST_ID private OUT
mdm-conform export STATE_DIR PLAYLIST_ID sharing OUT [POLICY.json]
mdm-conform export-history STATE_DIR SELECTION.json private OUT
mdm-conform export-history STATE_DIR SELECTION.json sharing OUT [POLICY.json]
mdm-conform view STATE_DIR QUERY.json
mdm-conform write STATE_DIR WRITE.json
~~~

The development adapter stores portable records in a private SQLite
database in `STATE_DIR`. Initializing an existing adapter store preserves
its contents. Use a directory owned by the current user. The database is
separate from the player and requires SQLite 3.31 or later. Schema 3 indexes
active holdings by their stored record kinds for history closure and privacy
lookups. An identified extension keeps its original TypeID and remains an
extension regardless of its ID prefix. A schema 1 store builds the index in
one transaction. A schema 2 store backfills identified extensions with other
prefixes. Unapplied proposals stay outside the index.

`import` accepts standalone MZT and MHM. It validates and stages one input
stream, then commits its source records and holdings in one transaction.
Imports retain foreign IDs and original records, including the source header
and trailer. Repeating an accepted source returns its committed outcome.
Entity values keep the first concrete statement and retain attributed
claims. Compatible copies of immutable records join disclosures. A
conflicting immutable copy refuses the entire input. Playlist control
identities compare resolved orders and references within their playlist.

A concrete base must match the selected revision when the playlist is
already held. Changed orders with valid history or a known revision can be
retained as proposals. The adapter reports `{"outcome":"proposal"}` and
keeps the selected order and settings. A conflicting order with an unseen
history-free revision requires an explicit application operation. Playlist
sources, control indexes and occurrence order travel together. Refused
imports, cancelled operations before commit and interrupted transactions
preserve the previous committed state.

MZT imports admit up to 1 GiB serialized input. `--mzt-bytes` can lower
that ceiling. MHM uses the adapter's separate 2 GiB serialized default.
Both carriers share the 512 MiB decoded-data budget, the strict reader's
128 MiB retained-state budget and its 16 MiB per-record value budget.
Limits on the native API can be lowered for a caller's workload.

`export` selects one playlist and preserves its current occurrence IDs
and order. Private MZT includes the selected history controls and carries
known private-derived provenance for current and former occurrences. A
private export refuses if MZT cannot represent a necessary witness. A
disclosure with a history-only dependency stays available in the store,
while the playlist can carry its original observation. Sharing MZT
projects the current order and omits former places and order history.

`export-history` writes an MHM generation with a fresh UUIDv7. A selection
file has two members, `listeners` and `histories`. Each takes an array of
distinct TypeIDs of the named kind. `histories` also accepts `"all"`, which
resolves to histories held for the exact listeners in the request. Listener
aliases do not expand that scope. Private MHM includes the selected
listens and listener annotations, their catalogue context, and the bare
support required to interpret them. Support includes held revisions of
each carried link's exact key. Inventory describes the carried records.
Current-state coverage describes the store's selection and context.
Missing causal parents or citations make causal coverage partial.
If a required dependency cannot be carried, the dependent is omitted
and current-state coverage is partial with an `other` omission.

Sharing admits public members by default. A policy is an object with an
optional `included` array of distinct classes. Add `"personal"` and
`"unclassified"` independently. `"public"` is always admitted. Account
locators and private records stay private under either admission. Sharing
checks private-derived provenance across the committed store and refuses
when a carried current occurrence or selected listen would expose a known
private-derived recording. Default history sharing can produce an empty
document with partial current-state coverage.

Append `--profile muzaiten` to an import or export to select the pinned
Muzaiten value profile. Core is the default. An app-profile share is
checked under both profiles before publication. Selection and policy
files each have a 1 MiB input limit.

An export resolves selection, holdings and provenance in one committed
SQLite read transaction. It releases the snapshot before verification
and atomic create-if-absent publication. History selection uses indexed
roots and edges. Nested track resolution can consult accepted source
observations of its owning release within the decoded-data budget. The
native APIs use retained-state, decoded-value and output budgets to
refuse oversized exports. Source documents and joined holdings can be
read in one committed snapshot through `visitAdapterState` in
`musicdata/AdapterStore.h`.

These commands operate on the development adapter's private store.

## File transformations

The `mdm-conform` build target also exposes the native transformation API
in `musicdata/DocumentTransform.h`.

~~~text
mdm-conform dump FILE [OUT|-] [--base FILE ...]
mdm-conform build TWIN OUT [--base FILE ...]
mdm-conform extract BUNDLE PLAYLIST OUT [--base FILE ...]
mdm-conform project FILE OUT [--include personal] [--include unclassified]
mdm-conform mzt-route FILE
~~~

`dump` defaults to stdout. It stages the complete twin before writing there.
`build` checks the supplied trailer and writes the original canonical record
sequence, including opaque tags and maps and the complete integer range.
Zstandard frame packing can differ. For a bundle segment, provide
`--base` from root to immediate parent. The twin represents the final segment.

`extract` selects one active playlist or queue by TypeID. The last section
in verified chain order supplies the entire order and its history.
An explicit retirement makes that section unavailable. The result carries
outbound context and the accepted sources of reached recordings and tracks.
Subjectless bundle configuration stays in the bundle. A required dependency
without a form in MZT prevents extraction. A chain error reports the last
verified generation and trailer digest, including when a named segment is
missing.

`project` exports public data by default, with repeatable `--include` for
the additional personal and unclassified classes. Use `--profile muzaiten`
to apply the application profile and check the share against both profiles.
Explicitly admitted opaque data can contain information only its author can
classify. A selected place with a known private-derived recording refuses
projection. Bundle playlists can be projected after extraction.

MZT shares preserve the occurrence order and IDs. They report
`history-omitted` when selected history is discarded. The same loss appears
in a carried losses list when unclassified values are admitted and the
list can carry entries. `playlist-fields-withheld` reports field changes on
the playlist header or its occurrences. MHM shares use the input selection
and recompute the carried tiers, inventory, and coverage after redaction.

File outputs stage on the destination filesystem with mode 0600. The tool
checks the written bytes before publishing by atomic create-if-absent.
Both a pre-existing destination and a concurrent winner keep their contents.
Without hard links the bytes are copied into an exclusively created
destination. A failed copy removes it if the name still holds that file.
An invalid document or chain exits 1, standalone I/O or destination conflict exits 2,
resource exhaustion exits 3, and cancellation before publication exits 4.

| Transform option | Default | Measured quantity |
| --- | --- | --- |
| `--serialized-bytes` | 2 GiB | Bytes read across original input and named ancestors |
| `--staging-bytes` | 512 MiB | Serialized bytes written to the private stage |
| `--output-bytes` | 512 MiB | Bytes admitted for publication |
| `--transform-bytes` | 128 MiB | Peak allocated canonical records, transform indexes, and twin text and JSON workspace |
| `--twin-line-bytes` | 32 MiB | Serialized bytes in one twin line, including LF |

`--metrics` prints counters for these byte quantities except maximum twin-line
length, plus the share's loss indicators and omitted record count. The
strict reader's independent budgets also apply. The transform peak excludes
the strict reader's separately bounded indexes, frame buffers, transient
single-record CBOR values and encoding, and allocator overhead.

`readMztForImport` applies a 1 GiB serialized limit to an application MZT
file route. Its cancellation callback is checked as input advances and
before returning success. A caller can select a smaller limit.
`mzt-route FILE` exercises that policy through the file API. Each product
ingress must call the policy on its own entry path.

### Trusted views

`view` reads a JSON request file or stdin with `-`. It supports
`diagnostics`, `heads`, `canonical`, `annotation`, `preference`,
`citation`, `sources`, `similar-covers`, `binding`, `count`,
`recording-counts`, `identifiers`, `identifier-lookup`,
`preferred-identifier` and `metadata`. These operations resolve
the active holdings in one SQLite snapshot across accepted imports.
The request may admit every origin with `"trust":{"all":true}`, or
supply `"trust":{"origins":[...]}` with the exact origin TypeIDs.
Omitting trust uses the model view. An explicit empty origin set
admits no assertions. Diagnostics always describe the joined model.

Exact key heads reflect effective supersession in the selected trust
view. Annotation results include original heads, logical edit groups,
a current value and any foreign-listener values. A rating can request
`"selection":{"policy":"rating-active/1"}` with optional ordered
`origins`, integer `min_at` and `max_at`, and nonnegative
`tolerance_ms`. Categorical preferences preserve dislike, clear, erasure,
withholding and an unobserved state. Values use the diagnostic twin's
exact representation.

Accepted aliases determine canonical groups. An authority key qualifies
a member for canonical preference when the trusted key verifies the
member's exact derived ID. Listen aliases also depend on the histories'
listener groups. Citation queries qualify the held basis and expand an
edit sibling one level. Sources list accepted listings and files for the
recording and its playing tracks. Similar covers return direct neighbours.

A `binding` request takes a `listen` ID and reports its own witness
or direct link decision alongside the joined listen component's
decision. An unheld listen refuses. Both count views take a `listener`
ID, `histories` as an ID list or `"all"`, and `policy` as a
qualification policy name or `"none"`. `count` partitions the listener's
universe and accepts an optional `recording` filter. `recording-counts`
returns the nonzero recording rows from the same component decisions.
An ambiguous component can contribute to several recording rows.

`identifiers` takes a `subject` and groups accepted heads, raw candidate
heads, and source-stated observations separately. `identifier-lookup`
takes an `identifier` key and reports normalized matches with their
carried subjects, candidate claims, and observation IDs.
`preferred-identifier` takes a `subject`, ordered `namespaces`, and
optional ordered `prefer` keys. A preferred handle requires a unique
match under the same trust policy. The assigned canonical TypeID and
stored references remain usable regardless of the preferred handle.

`metadata` takes a `subject` and optional ordered `sources`. A source
descriptor names a catalogue item with `service`, optional `item`, and
`key`, or a private source with one of `file`, `listing`, or `key`.
The view selects available fields by source rank and observation time,
with per-field basis and conflicts. Null and observed empty values are
available values. Withheld and missing fields allow another observation
or a concrete creation field to supply the value. Trusted observation
IDs remain inspectable, including observations that supply no selected
field.

Requests are limited to 1 MiB. Responses are limited to 16 MiB and use
the twin's JSON nesting limit. The adapter stages the entire JSON line
before publishing it. A refusal or cancellation before publication
leaves stdout empty. Reads leave committed holdings and schemas intact.

## Annotation writes

`mdm-conform write STATE_DIR WRITE.json` accepts a file or `-` for stdin.
An act names `listener`, `subject`, `kind`, `state`, `origin`, an integer
`at` in Unix milliseconds, and an explicit `trust` policy. A set carries
`value` in diagnostic twin form. Clear and erasure omit it. Rating zero
is a value, and `preference/1` sets either `like` or `dislike`.
`--profile muzaiten` selects the application value shapes and classes.

The adapter mints one annotation per concrete key with trusted heads in
the acting listener and subject groups. Each annotation supersedes only
its own trusted heads. With no trusted heads, the act uses the acting
listener and its concrete subject when held, or the canonical subject.
For each held subject, the TypeID prefix must match its record kind.
This applies to the requested subject and each concrete edit key, including
retries. An extension with a recording-prefixed ID cannot receive a rating
as a recording. A mismatch returns `ID-KIND` and leaves the store intact.
The first revision carries the effective grouping basis, and each
sibling cites the first revision. The JSON response names the `edit`
and the revisions in `minted`, ordered by concrete listener and subject.

Supply a client-minted `edit` to retry after a lost reply. A retry
returns the held revisions when the body matches exactly and the
current trust view reaches at least one of their original keys. A
merge can make an earlier edit reachable, and a split can restrict
which surface can retry it. With `edit` omitted, each call allocates a
fresh UUIDv7 edit. The response repeats supplied IDs without changing
their bits.

Requests are limited to 1 MiB and the full reply to 16 MiB. The adapter
stages the reply before committing all revisions in one transaction.
`WRITE-RESPONSE-LOST` reports a delivery failure after the transaction
finished. Retry with the same supplied edit to recover the response.
Writes join the active holdings and participate in history exports
under the same selection and closure rules as imported annotations.
Source documents and the selected MZT source context retain their
original streams and membership.

## Synthetic legacy specimen

The [legacy bridge binding](legacy-bridge-binding.md) describes the four
legacy store inputs, the fixture's private root bundle, and the scope admitted
to a fresh Core and History generation.


## Private Muzaiten recovery extensions

A selected-library checkpoint can carry these private draft-6 MLB extension
kinds alongside the standard records. An ordinary import treats them as
inert. A recovery consumer reads them from a verified chain in segment order.

- `org.muzaiten.recovery-portable-passage/1` has the checkpoint Core origin
  in `about`. The value carries the source segment's lowercase hexadecimal
  `digest`, the wire `carrier`, a one-based `sequence` in the verified input
  chain, and `scope` with any stated playlist, history selection, generation
  and origin. The sequence counts the input records with trailers omitted.
  `body` is the original extension map. Group by source digest
  and sequence. A distinct observation may disclose an identified extension
  under the same ID. The standard extension record can also appear when its
  subjects resolve in the checkpoint.
- `org.muzaiten.recovery-portable-order-proposal/1` has the held playlist ID
  in `about`. Group by that playlist and the lowercase hexadecimal import
  `digest`. Sequence `-1` holds the MZT-shaped header in `body`, with
  the input `carrier` and the proposed `retired` flag beside it. The optional
  `segment` gives the lowercase hexadecimal digest of the segment that held
  the proposal when that coordinate was recorded. Zero-based
  row sequences carry the original `record` kind and `body`. Occurrence
  rows in sequence order form the unapplied proposal. Their identities
  and source table indexes refer to this proposal's header.
- `org.muzaiten.recovery-genre-settings/1` is a subjectless private extension
  with no record ID. Its `value` contains `aliases`, an array of
  `[alias, canonical]` pairs, and `ignored`, an array of radio exclusions.
  Entries use the same whitespace and case folding as genre curation.
  Each array is sorted by its key in lexicographic UTF-8 byte order. Keys are unique,
  each array holds at most 1,024 entries, and each term uses at most 256 UTF-8
  bytes. Each segment carries at most one complete payload. The last payload
  supplies the effective settings. Empty arrays explicitly clear the settings.
  An absent payload means genre settings were uncaptured.

The proposal carries its own source and order and remains available beside
the active playlist section. Recovery payloads carry data for their documented
purpose. Account access and external operations require separate local authority.
