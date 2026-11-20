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

The transport check ends at the first header's carrier discriminator and
the framing and record structure rules. Draft acceptance, record schemas,
trailer counts and SHA-256, references, and other document semantics belong
to document validation. The codec exposes an internal library and test
surface.
