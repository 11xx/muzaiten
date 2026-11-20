# Internal music-data codec

The C++26 target `muzaiten_musicdata` uses libzstd for framing and GLib
for SHA-256. Its contract is [MDM 1 and the draft 4 carriers](../cmake/music-data.pin).
The CTest suite verifies the [pinned synthetic inputs](../tests/musicdata/fixtures.md)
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
Library Bundle 1 at draft 4. It checks the closed CDDL record shapes,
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

`readDocument` validates the pinned MDM 1 draft 4 semantics while traversing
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

The receiver's trust policy, stateful absorption, views, projection and
export are separate operations. Inventory and causal closure describe the
carried facts. Claimed provider and store coverage, the classification of
opaque data, and authenticity require information outside the document.
