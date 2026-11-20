# Core catalogue store

`muzaiten_domain` is the non-GUI C++26 library for the isolated Core store.
Its entry point is `domain/CoreStore.h`. The app and command-line tools
continue to use the legacy generation. A Core catalogue is independent of
the development conformance adapter's database.

## Path and installation

`CorePath::checked` takes a selected isolated profile and a locally minted
or validated `localgen` UUIDv7 TypeID. It resolves
`<selected data>/generations/<localgen>/core.sqlite` within the private
profile. The generation ID is one component. An explicit file, if supplied,
must name that exact file. The factory rejects ordinary profile overlap,
category escape and aliases, and checks the database and SQLite sidecars
before open. A writer that initializes missing directories checks the path
again before seeding the file.

Use `Initialize` to create the catalogue and its local principal state.
`WriteExisting` and `ReadSnapshot` require a complete schema. The file
marker is `MZCO` and the schema version is 1. Opening checks the physical
SQLite header before using SQLite's normal journal handling, then checks the
effective SQLite version and installed schema before any persistent setup.
SQLite can maintain planner statistics for Core indexes. A store remains
readable and writable after `ANALYZE`.
Initialization installs the schema, catalogue frontier and local identity
in one SQLite transaction. WAL permits a writer to commit while a reader
keeps its original snapshot. Each handle owns one thread-confined SQLite
connection, and competing writers arbitrate through SQLite.

The generation directory ID identifies this local store installation.
The writer origin and active listener are separately minted portable
TypeIDs kept across opens. A source bundle's export generation describes
the input passage. It is neither a path coordinate nor a trust grant.
The local origin basis is private and keyed by origin and basis.
Evidence's declared origin and claim source coordinates record attribution.
They carry no verification of which principal produced a record.

## Catalogue admission

Pass a typed batch of canonical CBOR record bodies with their actual kind
and source coordinates. The limit is 8,192 top-level records, 32 MiB of
input and 1 MiB per record, including a joined body. Each record is checked
against the pinned MDM 1 / MZT 1 draft 4 shapes and semantic rules. The
Muzaiten value profile is the default. The caller selects the catalogue
passage and its source provenance.

Accepted kinds are artist, work, release group, release with inline tracks,
recording, listing, connection, file, artwork, collection and collection
member, plus evidence and extensions with held catalogue subjects.
Collections, their members, and collection readings require bundle
provenance. All subjects of an extension must be held catalogue records or
tracks. Typed internal references constrain the kind of a later holding.
An unresolved reference has no body and does not establish a primary
owner. The reference walk follows schema positions and leaves opaque
values untouched. The API refuses History-owned data, unanchored
extensions, ordering records, links and annotations.

Catalogue records keep first-held concrete fields. An absent field can be
filled, and concrete values fill held nulls and withholding markers.
A different concrete value creates `claim/1` evidence using its source
origin, or its source playlist when present. The format and lineage allow
exact replay while preserving independently attributed disagreements.
An export generation can label a claim whose lineage was unspecified.
Tracks in the held release body are independently readable by ID, with
their original release. An alternative media member can assert a track
without turning it into a held track or freeing it for use in another
release. A collection member's concrete subject must be admitted by its
retained collection, including when a later observation fills the subject.
An incompatible fill refuses the batch and preserves the prior member.

Identified evidence and extensions join compatible disclosures at markable
positions. A conflicting immutable copy refuses the batch. Byte-identical
anonymous extensions replay by digest with exact-byte comparison.
Different anonymous bodies occupy distinct internal rows. TypeID text,
wide integers, tags and unknown payloads remain in canonical bytes.

Record bodies, indexes and any frontier increment commit together.
Cancellation is checked during admission and before commit. A rejected or
cancelled batch leaves the prior frontier and holdings in place. Exact
re-admission reports a committed result at the existing frontier.
`ReadSnapshot` pins the state from open. Exact identity lookup returns the
real held kind. Subject lookups require a row limit up to 1,000 and cap
returned body bytes at 32 MiB.

## Schema 1

| Table | Columns and indexes |
| --- | --- |
| `core_meta` | Singleton key, `local_generation`, `listener_id`, `writer_origin`, nonnegative `frontier`. |
| `identity` | Integer `rid`, unique binary-collated `public_id` (null for internal anonymous rows), `required_kind` for typed references. |
| `principal_trust` | `origin_rid` and `basis` form the primary key. Initialization establishes `own-origin`. |
| `record` | `rid`, actual `kind`, canonical CBOR `body`. |
| `entity` | `rid`, actual `kind`, indexed by `(kind, rid)`. |
| `track_owner` | `track_rid`, `release_rid` of the first release that asserted the track. |
| `track` | Held `track_rid`, `release_rid`, canonical track `body`, indexed by `(release_rid, track_rid)`. |
| `evidence` | `rid`, `subject_rid`, `kind`, nullable declared `origin_rid`. Indexes on `(subject_rid, kind, rid)` and `(origin_rid, rid)`. |
| `ext` | `rid`, `kind`, nullable unique `anonymous_digest`, and an index on `(kind, rid)`. |
| `ext_about` | Primary key `(ext_rid, target_rid)`, with a reverse index. |
| `claim` | Digest `signature`, unique generated `evidence_rid`, `subject_rid`, `field`, exact CBOR `value`, source origin, generation, playlist, lineage and carrier. |

Private joins use integer keys. Narrow lookups use the identity and subject
indexes. Opening checks the fixed-size schema and installation metadata
without rebuilding the holdings or decoding unrelated bodies.

The ownership boundary is a private local profile under the caller's
control. Path checks cover filesystem aliases and hard links present at
open. Concurrent directory replacement by another process with the same
UID is outside this boundary. The catalogue API is for selected records
and leaves whole-document closure, graph and trust-policy views,
cross-store coordination, activation, History, export, restoration,
provider access and legacy conversion to their own entry points.
