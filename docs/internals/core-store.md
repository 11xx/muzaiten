# Core store

`muzaiten_domain` provides the C++26 catalogue interface in
[`CoreStore.h`](../../src/domain/CoreStore.h). The [domain coordinator](domain-coordinator.md)
creates a paired installation. The conformance adapter has its own database.

## Store selection

Runtime and CLI choose once per process. With ordinary XDG paths and no
explicit request, `<data>/generations/selected.cbor` selects a verified
Core and History pair. An invalid selection fails startup. An absent
selector means legacy storage, subject to the interrupted adoption check.
With a combined root, the implicit choice is legacy even with a selector.
Set `MUZAITEN_STORE_GENERATION` to `selected` or a valid generation ID to
open a pair there. An explicit `legacy` request also checks for interruption.

`core` opens the selected pair as `selected` does. A player start with this
value also upgrades an older library, or creates the pair in a profile that
holds no library. Without a selection, every other command opens the older
library that it finds, and otherwise asks for a player start first. It refuses
the older library beside a pair that nothing selects. Creation holds the
profile's state directory lock alone, so a second start waits up to ten
seconds, then opens the result or refuses. It refuses, naming what it found, beside an older
database or its journal, an entry under `generations`, a record that an
adoption, rollback or return left, an unfinished restore, or a directory it
cannot read.

The pair is built and published through the steps that restore a recovery
point into a used library, with no earlier generation. Its generation holds
`new-installation.cbor` in place of a restore receipt. A stopped creation
leaves either a private stage, which the next start removes, or a complete
library. When that receipt exists and the selector does not, startup without
an explicit request refuses instead of opening older storage. Only a
generation that the staging record names, and that still has a staging name or
a staged pointer, was never published and does not count.

A pair without an adoption keeps Core's operational settings, state and
delivery databases at the profile's ordinary `library.sqlite`, `state.sqlite`
and `scrobble-delivery.sqlite` paths. Those names alone do not identify an
older library. `HistoryPath::createdNew` reports whether the selected
library began as a new installation. `legacy-bridge` commands refuse such a
library with that reason, except `upgrade`, which reports that it already is
on the new storage. When a stopped first start leaves a rollback journal beside
one of these three files, the next player start lets SQLite finish it.

Legacy startup uses library, playlists and history databases under data,
and state and extension databases under state. A selected pair stores its
queue and playlists in Core. After adoption, runtime data and state live
under `<data>/generations/<adoption-anchor>/bridge-runtime/{data,state}`.
The anchor can differ from the active generation. Ordinary config, cache,
desktop socket and the optional feature store keep their profile paths.
See [StoreGeneration.cpp](../../src/app/StoreGeneration.cpp).

Selected desktop generations use Core, History and Features for radio inputs.
The local radio annotation command commits boolean flags and pins in one
Core transaction and advances the catalogue revision. A flag is keyed by
the file's own observed recording. A pin is keyed by the file ID. The
command supersedes heads on the original listener and subject key.

### Upgrade at the start

[`LibraryStart::open`](../../src/app/LibraryStart.cpp) is the part of a player
start with `core` that comes before any library is open. A selected pair opens
at once. The upgrade is only looked at when no pair is selected beside an older
database or an adoption, or when an upgrade or a return left something
unfinished. The player takes the instance lock before the first look and keeps
it until it ends, so creation, upgrade and opening have one owner.

`LegacyUpgrade::run` works on a thread of its own. It shares two things with
the main thread: the phase with its two numbers under a mutex, and an atomic
stop flag. The main thread runs its event loop and answers on the profile's
ordinary socket. The worker has ended and the socket is closed before the main
thread selects a pair and starts the runtime, which opens the socket again. No
`StoreGeneration` exists during the upgrade, because its lease would keep the
driver out. A profile that another program holds for a moment is tried again
for ten seconds.

`runtime-info` answers with `startup_complete: false` and `upgrade`:

| `state` | Members | Meaning |
| --- | --- | --- |
| `running` | `phase`, `done`, `total` | The upgrade works. `total` is 0 in a phase that cannot be measured. |
| `closed` | `reason`, `detail`, `older_library` | No library opens. |
| `upgraded` | | The new library is open. |
| `refused`, `failed` | `reason`, `detail` | The older library is open. |

The last two rows come from the running player, in `runtime-info` and `hello`,
until a client sends `library-notice-dismiss`. During the upgrade
`runtime-shutdown` stops it. Every other request fails with the code
`library-upgrading`, or `library-closed` while nothing opens.
`runtime start --wait` does not count the time of the upgrade. With Core asked
for it also waits for a player that was already running, compares the library of
that player with the selected one, and fails with the `detail` of `closed`.

A refusal or failure opens the older library. The exceptions are
`unproven-switch`, `damaged-selection`, `interrupted-return` and
`reviewed-adoption`: a pair may hold the listener's changes, or the older
databases may not be whole. A headless start then ends with status 2. Under a
window (`--desktop-child`) the player stays on the socket as `closed`.
`library-open-older` starts it again on the older library, once and without a
record. `older_library` says whether that is possible: an explicit `legacy`
request has to open it too, and a library without an adoption is never taken
for an older one.

The desktop reads `runtime-info` until the player is complete and shows
`running` and `closed` as a page that fills the window. It cannot be dismissed,
and closing the window stops a player that the window started. A window that
joins another player meets `library-upgrading` and follows it the same way, and
that player goes on without the window. `refused` and `failed` are a card over
the older library. `upgraded` is one line in the window. The reason of a
refusal or failure stays until it is closed.

SIGTERM, SIGINT and the end of the window stop the upgrade between two steps. A
step that lasts longer than eight seconds is cut off with the process, which
the upgrade treats like a kill. `--startup-probe`, `--no-upgrade` and
`--check-storage` never upgrade.
[`check_upgrade_at_start.py`](../../tests/bridge/check_upgrade_at_start.py)
stops and kills a start in every phase.

One signal guard lasts from before the upgrade to the end of the player, so a
signal between the two reaches the runtime. The parent is read when the process
starts. Before the player starts again on the older library, signals get their
default action back and the loop runs once more, so a stop wins over
`library-open-older`.

`library-notice-dismiss` for `refused` and `failed` writes the reason and the
application version as `dismissed` into `legacy-upgrade/state.json`. A start
that ends with the same reason in the same version then reports it only on
stderr. A library that stays `closed` is never remembered.

A `core` request outside the player takes the profile lease before it looks for
a selection. A command that waits while the player upgrades therefore opens
the upgraded library.

### Removal of the older databases

[`OlderDatabases`](../../src/app/OlderDatabases.h) removes the four originals
and their SQLite companions on request of `older-library-remove`, while the
upgraded library is open. It is the only code that deletes them.

- The library has to be a bridge with a `Settled` adoption, which opens without
  the originals. A new library and one without an adoption use some of the same
  names and are refused, as is a name that belongs to an open store.
- A file identifies itself by its contents. The adoption receipt holds the
  digests of each converted database and WAL. A difference, a link, a second
  name, a foreign owner, a hot journal or a lock refuses all of it before
  anything is removed.
- `PRAGMA quick_check` reads every store of the upgraded library first. The kept
  copy of the scrobbler sign-ins has to equal those in the old library.
- An adoption without `delivery_continuity` kept no sign-ins and is refused.
- The data and state directories have to be both the usual ones in the account's
  home, or `data` and `state` of one combined root. Otherwise a second library
  may use one of them with the same bytes. `legacy-bridge go-back` starts no new
  return there either, but finishes an interrupted one.
- The library database goes first, each main file before its companions, and
  the directory is synced after each file. With the first one gone, `legacy`,
  `rollback` and `go-back` refuse, so no request opens a part of the older
  library. The remaining files still identify themselves, so a run that was cut
  off is repeated without a record of its own.

`older-library-status` reports size, state and the `reason` against a removal
from names and the receipts alone and only when an adoption exists.
[`check_older_databases.py`](../../tests/bridge/check_older_databases.py) kills
the player before each file and puts something else in the place of each.

## Path and installation

`CorePath::checked` takes a selected installation profile and a locally minted
or validated `localgen` UUIDv7 TypeID. It resolves
`<selected data>/generations/<localgen>/core.sqlite` within the private
profile. The generation ID is one component. An explicit file, if supplied,
must name that exact file. An explicitly isolated profile must be separate from ordinary storage. The factory rejects
category escape and aliases, and checks the database and SQLite sidecars
before open. A writer that initializes missing directories checks the path
again before seeding the file.

Use `CoreStore::open` to pin a read-only Core snapshot. The generation
coordinator opens the write owner. The file marker is `MZCO` and the
current schema version is 35. Opening checks the physical SQLite header
before normal SQLite journal handling. The effective
version, table definitions and installation identity are verified in one
SQLite snapshot. A checkpointed header can still show schema 1 while a
committed upgrade is visible in the WAL. SQLite's planner statistics are
compatible with the schema check.

The owner upgrades older schemas in one transaction. It installs the
applicable assertion tables, identifier indexes, command receipts, pair
tables, observation mappings, accepted-source projection and private file
placements and playlist documents. Upgrades can normalize headers, rewrite
artwork evidence and retire incompatible similar-cover links. A read
snapshot keeps its schema until close.
Schema 1 supports catalogue holdings and installation reads. Schema 2 also
supports original-key heads and canonical groups. Queries that require a
newer schema return `MigrationRequired`.
Initialization installs the schema, catalogue frontier and local identity
in one SQLite transaction. WAL permits a writer to commit while a reader
keeps its original snapshot. Each handle owns one thread-confined SQLite
connection. The Core owner holds the pair’s generation lease.
A handle keeps up to 128 compiled statements for reuse and drops them when
it closes or is asked to release memory.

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
against the pinned MDM 1 / MZT 1 draft 6 shapes and semantic rules. The
Muzaiten value profile is the default. The caller selects the catalogue
passage and its source provenance.

Accepted catalogue kinds are artist, work, release group, release with inline tracks,
recording, listing, connection, file, artwork, collection and collection
member, plus evidence and extensions with held catalogue subjects.
Collections, their members, and collection readings require bundle
provenance. All subjects of an extension must be held catalogue records or
tracks. Typed internal references constrain the kind of a later holding.
An unresolved reference has no body and does not establish a primary
owner. The reference walk follows schema positions and leaves opaque
values untouched. The API refuses History-owned data, unanchored
extensions and ordering records.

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

## Core assertions

A batch can carry forwarded links and annotations alongside their
catalogue owners. An ordinary link starts from a held catalogue entity or
track. Registered non-alias relation targets also resolve to held catalogue
entities or tracks. The target of `identified-by` or an unknown relation is
an exact literal. Annotation subjects are held catalogue entities or tracks.
An external same-as endpoint may be unheld. A same-as passage from MZT
requires a held endpoint. Same-listener compares listener identities as
portable IDs. Parent and citation references may arrive before their
record. History owns assertions on histories or listens and all
same-listen links.

### Public listing pair convergence

Public listings with an empty `instance` and a registered service token are
indexed by exact delivering coordinate `(service, key)` in
`ops_portable_listing_key`. Automatic convergence operates strictly on an
exact, unique, installation-trusted public listing pair (one canonical held
public listing linked by unconflicted, non-private-derived accepted
`listing-of` to one canonical held recording). Account-scoped listings,
untrusted origins, candidate-only links, duplicate listings, conflicting
`listing-of` targets, cross-service near-matches, and unregistered services
never establish equivalence.

- After import, when a proven public catalogue or playback observation
  misses `ops_observation_identity`, Core checks the public listing index
  under the writer transaction. A unique proven pair is adopted in place,
  reusing both the actual held listing and recording IDs unless the subject
  coordinate already points to a different canonical recording.
- When a portable MZT import introduces a public listing
  whose exact `(service, key)` matches a unique previously held public pair,
  Core preserves both writers' original IDs and commits accepted `same-as`
  links for both the listings and the recordings in the same import
  transaction under rule `org.muzaiten.public-listing-identity/1`, citing
  the accepted `listing-of` proof links from both sides. Any standing
  rejected, disputed, conflicted, or retracted `same-as` head on either half
  blocks the entire pair.
- `recordingSources` collapses
  accepted `same-as` aliases among held public listings to one canonical
  public listing while keeping account-scoped listings separate and private.
  Bound public occurrences keep their original `bound_to` listing ID and may
  route through an eligible public alias member without widening account
  scope. Unbound playlist and queue occurrences resolve through the
  canonical public listing. Withdrawing an `org.muzaiten.public-listing-identity/1`
  or `org.muzaiten.portable-match/1` pair retracts both the recording and
  listing `same-as` links together. Re-importing the document does not
  revive withdrawn links, while explicit match confirmation can re-accept
  both edges unless a negative (`rejected`) or `disputed` head stands.

Core schema 34 retains a private listing's observed owner when conversion
retires its lookup coordinate. This proof can authorize an existing binding
only when the listing body and active account agree. It cannot supply a new
observation lookup. Missing or contradictory ownership keeps the row
unavailable.

The store indexes each revision by its original key. An unheld parent is
pending. A late parent updates all keys that referred to it. Cross-key and
same-key cycle edges stay held as void claims, with ordered
`CLAIM-CROSS-KEY` and `CLAIM-CYCLE` diagnostics. Effective retirement
requires a directly trusted child. Original timestamps stay in canonical
CBOR, including integers outside SQLite's signed range.

`linkHeads` and `annotationHeads` read original keys and return revision
IDs in binary TypeID order. The installation policy uses persisted heads.
Callers can also request all origins or choose an explicit set, including
an empty set. Each stored origin can have overlapping private trust bases.
`setUserTrust` adds or removes the user basis after the caller establishes
local authority. The installation's own-origin basis persists across
policy changes. Restore authority controls predecessor bases. Forwarded
records preserve claimed origins without granting a private basis.

`canonical` reads same-as and same-listener independently. Accepted keys
form components. An internal negative edge dissolves its accepted
component, and retracting the negative can restore it. A candidate has
no grouping effect. Inert keys are returned with their reasons for the
component as it stood before dissolution. In same-as, eligible verified
authority IDs rank first, followed by the lowest eligible public ID.
Accepted private-derived exclusions can leave no representative. For
same-listener the lowest listener ID represents an active component.
Original keys and subjects remain intact across grouping changes.

Mutation results identify the reprojected original keys and affected alias
members at the committed Core frontier. A change to effective installation
trust also reports the origin and its new trust status, even if that origin
has no revisions in Core. Adding or removing an overlapping basis reports
a durable basis change without signalling a change to effective trust.
Reprojection uses the union of old
and new components. Assertion admission, policy rows and derived indexes
participate in the same transaction. Resource and cancellation failures
roll it back. Each graph operation budgets up to 262,144 units of graph
work and 32 MiB of retained and returned key data. On exhaustion it returns
`ResourceRefused`. Explicit policy queries and wide components can reach
that bound sooner than installed-policy lookups.

On a synthetic profile with 200 versus 6,000 unrelated links and the
same number of unrelated annotations, reopening, reading one exact link
key, and looking up a three-member component each added one 4 KiB database
read. The narrow write and retraction each added at most seven page reads.
An installed-policy lookup of a 2,048-member component read about 0.3 MB.
Explicit all-origin lookup of that component read about 0.7 MB. A grant
affecting 6,000 keys of each assertion kind read about 2.5 MB. These are
SQLite file and WAL reads from fresh caller processes. The number of affected
keys and members, and the filesystem's commit latency, determine write cost.

## Recording-MBID binding preview

The internal preview evaluates one recording-MBID bucket at a single Core
frontier under installation trust. The caller identifies each current file
read by its file, recording and evidence IDs. Core checks the exact held
observation and its completed property-map capture. A changed or absent
MBID in that capture removes the file from this bucket. Historical
observations remain available through the ordinary identifier views.
Unverified current observations leave the preview without actions.

A qualified authority endpoint holds its own accepted, trusted,
non-private-derived identifier link and cites trusted authority-resolution
evidence for that exact key and subject. Explicit human selections name
an accepted revision and its intended endpoint. The preview verifies the
original key and active revision at the same cut. It evaluates independent
components with this rule's revisions excluded before supersession.
Standing negatives, competing independent components and conflicting or
missing duration evidence leave a candidate. Destination durations use
concrete held recordings and item-qualified catalogue observations on
those recordings. All matching copies and qualified destinations enter
the symmetric three-second or two-percent duration check. The shortest
and longest durations suffice for this check.

The result carries original endpoints, evidence IDs, and proposed actions
for `org.muzaiten.recording-mbid-bucket/1`. A retraction names the exact
owned active revision. Human and other rule support can coexist on the
same key and retain their own revisions. A complete, enabled and approved
evaluation can retract owned decisions when evidence disqualifies the
bucket. An incomplete evaluation or one beyond the caller's change limit
has no applicable actions. The preview accepts at most 128 entries
in each of the copy, owned and human inputs, with Core's shared row and
decode budgets for the entire read.

A withdrawal can retire all the rule's accepted heads for a key when no
other active acceptance survives. If another acceptance shares the key,
the preview defers the withdrawal and names both the owned revisions and
the surviving support. A portable retraction at that point would conflict
with the independent acceptance and split an effective match. A later
preview reevaluates the key at its current cut. Deferred withdrawals do
not count against the write limit.

The placement owner supplies complete membership and current read pointers,
and identifies which revisions the rule owns and which selections are
human. A writer must establish those facts at the commit frontier before
applying any proposal. The preview itself is read-only and grants no tag
writing authority.

## Scanner binding policies

The isolated scanner evaluates binding policy after committed directory
enumeration and successful fill. A candidate that needs more evidence
stays pending. The available policies are:

| Policy and version | Qualification |
| --- | --- |
| `org.muzaiten.file-tag-identifiers/1` | A checked file observation supports a canonical identifier on its assigned subject. Missing or contradictory current readings cannot certify the claim. |
| `org.muzaiten.recording-mbid-bucket/1` | The complete current bucket qualifies one independently supported recording component with compatible stored durations and no standing objection. |
| `org.muzaiten.local-move/1` | The selected old root was completely enumerated, the prior locator is gone, and one current candidate has a checked content match with compatible descriptions. |
| `org.muzaiten.restored-binding/1` | A private bundle carries the exact source assertions from a selected local generation. The selected destination root contains one verified byte-identical file at the affirmed locator. |
| `org.muzaiten.local-content-match/1` | The [binding writer](../../src/domain/binding/BindingWriter.cpp) groups recordings by whole-file or decoded audio evidence and checks compatibility before asserting same-as. |

The runtime reads `core.binding.<policy>/1` in library settings.
Use the short policy name from the table, without the `org.muzaiten.`
prefix. Each defaults to `true`. Use `false` to suspend new decisions
from one policy. Set `core.binding.changeLimit` to bound the number of
revisions per policy and scan run. It defaults to 64 and accepts a ceiling
of 128. Each automatic file-tag or recording pass checks its pending
policy group in pages of 128 jobs. Jobs with zero effects settle during
the check. A page records proposed changes for reconsideration at the
final cut, and the whole group must fit the revision limit before any
of its revisions apply. The isolated owner can explicitly select exact
identifier claims or whole recording keys under the same policy and
limit. Over-budget groups stay pending until the input, selection or
limit changes. Scan the selected source directories to apply updated
controls and reacquire missing proof.

Identical copies settle by content key. For this policy the revision limit
bounds one commit, and keys that do not fit follow in further commits of the
same scan. A single key over the limit is withheld until a selected root is
scanned again or the limit changes.

Recording membership is indexed from the particular successful capture,
including an affirmative retag that removes or replaces a key. The
writer checks the committed walk and filesystem identity of each root
with a relevant member or a recorded departure, including roots covered
by separate scans. It checks current capture signatures, unsettled or
failed reads, independent trust and active assertions. A root unrelated
to the key can be offline while the bucket settles. A relevant root
with incomplete coverage holds the bucket pending. Appropriately verified
local restorations can contribute their individually affirmed observations.
An unverified converted holding keeps its related bucket pending.
Ordinary identifier-history queries can still return historical readings.

Moves use SHA-256 of a complete encoded file or the complete checked
interleaved signed 16-bit little-endian WAV stereo stream at its original
sample rate. The stereo witness includes the rate, frame count and full
ordered channel data. Retagged PCM matches also require matching title,
performer, album, date and track position, with no conflicting known
description or identifier. Acquisition reads at most 32 MiB per scanner
session across changed captures and never decodes unchanged files in an
ordinary scan. Missing proof, walk overflow, multiple copies and
unsupported evidence leave the proposed source pending.

Moves settle in the order of their file identities. For this policy the
revision limit bounds one commit, and moves that do not fit follow in further
commits of the same scan. A single move over the limit stays unsettled. Before
a move settles, the writer looks for other departed files whose content
matches the destination. Two verified claims to one destination leave both
unsettled.

A lost file without a checksum still matches a new file as a rename. The
device, file number, size, modification time in nanoseconds, complete tags,
length and stream format must agree, the title must not be empty, and the new
file must have appeared after the loss. A second new file or a second lost file
with the same size, time and description leaves the move unsettled, and two
different checksums rule it out. Such a move is recorded with `inode:` and the
file number in place of a digest. It holds for one capture only, and the next
one that reads a checksum records that instead.

The private writer identifies ownership by the locally emitted revision
and its recorded policy and command. A verified move can retire an
ordinary recording or slot membership through the scanner's own ledger.
An accepted independent head can defer withdrawal on the same key.
An affirmative return can reactivate the scanner's own withdrawn
membership. A reactivation supersedes only the previous local head,
and replay returns the same revision IDs and counts.
File assignments and prior observations stay resolvable. An accepted
replacement source carries the specific recording or edition binding
and is published with its current capture and content proof.

The destination of a move can be captured before the walk that finds the
former file gone, for example when the new directory is scanned first. Such a
copy qualifies only while content matching is enabled and has made no decision
about the two copies. Copies that a scan compared side by side keep that
decision when one of them is deleted.
A FLAC file that the session did not read completely is matched by the
audio checksum in its header. The accepted source stores that checksum, and
readers compare it with the one of the current capture. Writing a rating
into the file replaces it with the SHA-256 of the new complete file.

## Personal and catalogue views

`groupedAnnotations` reads both independent alias axes and keeps each head's
original listener, subject, kind, origin and full wire timestamp. Logical
heads use coherent edits and effective parents within the group. Evidence
for edit coherence includes trusted siblings on every original key. Foreign
heads carry both their original and canonical listener. `preferenceView`
returns only the categorical preference and its supporting group. `personalViews`
takes a listener and an ordered page of subjects, returning the
`rating-active/1` choice and reason alongside the separate like/dislike
view. Cleared, erased, withheld and unobserved remain distinct.

`citationBasis` distinguishes no declared basis from missing carried
citations. It expands citations to siblings of a coherent edit one level
and reports link state and any applicable inert alias reason separately
from availability.

`recordingSources` returns accepted original file and listing bindings,
including paths through held release tracks with accepted plays-recording
decisions. Source record IDs, private classification and link revision IDs
travel with the binding. `similarCovers` reads direct accepted artwork pairs.
Sources have no playback, entitlement or availability rank.

`subjectIdentifiers` separates accepted links, candidates and codes stated
in observations. `identifierLookup` groups accepted witnesses by current
component and reports ambiguity, state and ordered supporting IDs.
`preferredIdentifier` accepts a namespace order and optional preferred
keys. Its external handle requires a unique match to the subject component.
Authority verification describes the canonical member's own qualifying
link. Resolution observations carry attribution and do not establish
identity.

`metadataView` selects each field independently. Sources compare as exact
descriptors, including the item qualifier or its absence and private source
type. Current observations at the best available rank can conflict.
Concrete values and observed nulls participate, while withheld fields
remain inspectable in the observations. Fallback uses concrete creation
fields from the held canonical entity or the lowest held member, including
admitted nested tracks. Observations include IDs, suppliers, origins and
source descriptors. Selection does not change a holding.

`catalogueViews` returns identifiers, metadata and applicable recording
sources for an ordered page of subjects. Both page APIs accept at most 128
subjects and preserve duplicate positions. Each call uses one SQLite
snapshot and a shared work and byte budget across the results. Queries
scope work by original keys, edit IDs, component members, relation endpoints
and observation indexes. Cancellation or exhaustion refuses the entire call.
Explicit selected-origin policies can consider more keys than installation
queries and remain subject to the same bounds.

## Core tables

The following table covers selected families. [CoreSchema.h](../../src/domain/CoreSchema.h)
defines the complete schema, including playlists, queues, portable records,
artwork, summaries, bindings, locators, retirements and rating intents.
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
| `link_key` | Unique original source, relation and exact target term. Typed targets also have an identity row. Stores installed state, negative flag and verified authority. Traversable endpoints and verified authority are indexed. |
| `annotation_key` | Unique listener, subject and kind. Reverse index on subject, kind and listener. |
| `link`, `annotation` | Revision, original key, origin and state. Indexed by key and by origin. Links index their private-derived fields. Annotations index their edit and revision. |
| `link_parent`, `annotation_parent` | Unique child and parent pairs with pending, effective, cross-key or cycle disposition. Reverse parent, keyed edge and keyed diagnostic indexes. |
| `cites` | Revision and cited identity, indexed both ways. |
| `link_head`, `annotation_head` | Installed policy's head revision IDs, indexed by original key. |
| `identifier_link`, `identifier_observation` | Reverse lookup by normalized link key or exact stated/resolution value. The original key and immutable evidence remain in their owner tables. |
| `alias`, `alias_inert` | Membership by relation and member. Indexes identify the final canonical group and pre-dissolution component. Inert keys are indexed by pre-dissolution component. |
| `ops_command` | Primary key `client_id`, command kind, act identity, accepted result and frontier. |
| `ops_observation_identity` | Binary key on scope, extension, account, service, item, opaque_key and record_kind. Scope controls whether extension and account are empty. Different coordinates can share a public_id. |
| `ops_file_root` | Local root ID, unique binary-collated absolute path and scan epoch. |
| `ops_file_placement` | Primary key `(root, relative_path)`, reserved file identity, version, size, modification time, presence and pending state. Present pending rows have a partial path index. |

Private joins use integer keys. Narrow lookups use the identity and subject
indexes. Opening checks the fixed-size schema and installation metadata
without rebuilding the holdings or decoding unrelated bodies. See
[Domain command coordinator](domain-coordinator.md#private-operation-records)
for pair operations and acknowledgement records.

The ownership boundary is a private local profile under the caller's
control. Path checks cover filesystem aliases and hard links present at
open. Concurrent directory replacement by another process with the same
UID is outside this boundary. The catalogue API is for selected records
and leaves whole-document closure, cross-store
coordination, activation, History, export, restoration,
provider access and legacy conversion to their own entry points.

## Library directory reads

The desktop opens the selected Core generation after the paired
runtime is ready. Source configuration supplies the scope. The reader uses
one Core snapshot per directory request, and the window discards results
superseded by another request or by closing the view. Directory and capture
reads run off the GUI thread.

A folder seeks literal byte ranges in the placement index and skips each
child subtree once it has found that child. Current captures are joined to
immediate files by file identity, placement version and signature. Only
captures for those files are decoded. At the virtual root, configured
sources with visible placements define the entries. Without configured
sources the virtual root enumerates the distinct containing directories from
placements. A result that exceeds the explorer's memory limit reports an
error instead of displaying a partial listing.

The row carries the original file ID and placement version alongside its
display path. Browsing checks the size and modification time against the
placement and, when the capture supplies them, the device, inode and change
time. Opening properties, revealing the file and activating the row require
the same native observation the row displayed. An older capture can attest
only the fields it retained. An ordinary scan compares the observed device,
inode and change time during enumeration and rereads the affected placement.
An upgraded capture that lacks this observation receives one qualified reread.
A file that disappears and returns with the same native observation keeps
its captured tags across the change in placement version. Browse metadata
comes from that file's capture. File tags and coincident display names carry no binding or
rating authority.

If a scan encounters a directory I/O error, it reports the affected path
and continues reading metadata for files it observed. Previously indexed
files outside the readable part retain their presence and history. A later
complete scan can determine which files are missing.

A recovery point holds file records and their links, but no placements. A
scan can therefore find an unplaced file record from a predecessor origin
that names the path of a scanned file. The capture compares the two. They are
the same song if their durations differ by at most 50 ms and they name the
same MusicBrainz recording. Without one on both sides, the titles have to be
equal. Two files without a title need the same size and stream. A first
capture then uses the recording, edition and artists of the restored record.
A file that already has its own capture keeps its recording, and an accepted
same-as link with the rule `org.muzaiten.restored-file/1` joins the two. In
both cases the capture retracts the `file-of` links of the unplaced record. A
file that was captured before its restored record was known receives one more
reading in the next ordinary scan. A record that describes another song stays
unplaced, and each later capture at its path compares it again.

Playing a pending file prioritizes metadata for that exact path. The player
can use the first completed capture of the selected placement if its file ID
and native observation still match. The window reports a refusal if the file
changed or the reader could not obtain playable metadata.

## Isolated catalogue panels

The artist sidebar, album grid, track table and Music Explorer use the
selected Core generation for local browsing. The sidebar follows accepted
artist aliases for album credits. Edition rows retain the original held
release and slot IDs. A single-file scanner observation can share a display
album with compatible observations from the same directory. The display
album does not supply a shared release or a same-as assertion. Independent memberships and held editions keep their own rows. The source projection supplies the accepted
file-to-slot and slot-to-recording evidence. A file with no unambiguous
slot stays selectable through its own observation and can appear in a display
album based on the captured album credit. The displayed title,
performer credit and stated external identifiers carry no binding authority.

The track table lists available copies separately so a listener can pick
one. A grouped queue action chooses one available copy per slot in medium
and track order. The read worker checks the source scope and current native
file observation before dispatch. Offline placements cannot satisfy an
action. Selection, narrowing, marks and expansion use Core identities,
including when the visible labels match.

The read worker keeps an in-memory projection of artists, editions and file
coordinates for one selected installation, catalogue revision and enabled
source scope and placeholder setting. Artist and album summaries share their
keys across placements. The projection stores file coordinates and accepted
witness IDs compactly and expands them into track identities when a caller
reads tracks. Enumeration reads the persisted accepted-source projection and
current observation fields without opening audio files or decompressing tag
archives. Album summaries and track reads reuse the projection while its
revision and scope match. A warm release lookup hydrates only its source rows.
A committed catalogue or placement change schedules a refresh and supersedes
older UI requests. Each rebuild uses a single current Core snapshot. Once the
shared memory-mapped `catalogue-<generation>.idx` projection is published for
the default album-artist view without placeholders, the read worker drops its
superseded heap browse projection and shrinks its SQLite reader caches so
default browsing stays zero-copy without retaining duplicate heap memory.

A full build visits the present files once, in the order of their rows, and
looks up evidence, captures and links in batches, so more files add pages but
no statements. The columns after a tag archive lie behind its overflow pages.
A query that can decide without them leaves them unread. Track rows come from
`ops_file_summary`, and only files without a stored summary are read from
their capture.

`CatalogueBuildTurn` lets one full build of a store run at a time. The library
list holds the turn from the start of its build until the projection is
published. Search and Radio workers wait for the turn and then map what was
published, Search with the stored ratings on top. They build a projection only
when none is current. A forced search rebuild always reads the library. Every
wait can be cancelled, and the end of the player does so. The list hands its
turn on through the runtime loop, so nothing on that loop may wait for it: a
lookup there maps a current projection or builds one.

The search worker opens the stored projection 1.5 seconds after the last
library read, provided that no scan runs and a projection is published. This
step builds, writes and reports nothing. It only warms the index. The first
search runs the same check as on a start without it and is answered after that
check. A warmed index that is not current is dropped then.

A projection of an earlier revision is brought up to date without reading the
library again. The Core writer lists the local files that each commit can
change in `CatalogueChangeLog`: files with a changed placement or capture, and
the files that a changed link, alias, annotation or release leads to. A reader
that finds an older projection reads those files, together with every file of
the albums they were or are in, and replaces the rows of those albums, tracks
and artists in memory. Search and radio use the same patched projection. The
read worker writes it to the file once changes pause. The log lives in memory.
A commit that can change any file, such as a trust decision or a root that goes
offline, and a revision that this process did not write both lead to a full
build. So does an album with a file from an older library that no scan has
read yet, because such a file joins an album by the complete list. Local rows are ordered by path, and the first file by path names an
artist, so a patched projection and a full build hold the same rows.

Core schema 13 stores a single catalogue revision row. Catalogue and file
changes advance it in the transaction that owns the change. Scan bookkeeping,
unchanged scans, command replays and rating publication receipts leave the
revision alone. The write stamp and accepted witnesses track recovery
separately. The schema-12 upgrade adds the revision row and preserves
existing records, placements, bindings, rating state and accepted witnesses.

A selected Core file keeps its store ownership in both the Library Explorer
and the catalogue panels. Rating and playlist actions require the service
for that store. Adding a Core file to the queue suppresses legacy playlist
mirroring.

The catalogue dispatches exact files to the active player. Durable queue and
playlist identity, release rating edits, preference writes and radio depend
on their Core services. Track stars can display the rating observed in the
selected file and the active listener rating on its recording. An album
rating writes the same act to the release of every song that the display
album holds, in one command. It claims no shared release. The newest act
among those releases is the rating of the album, so it stays with the songs
when their tags or the grouping change. MPD, the legacy library and the separate Library Explorer keep their own read routes.
when their tags or the grouping change. A moved file has a release of its
own, and takes the act of its former release along. MPD, the legacy library and the separate Library Explorer keep their own read routes.

## Completed file tag observations

`prepareFileObservation` consumes a successful tag batch row from the
scanner. Foreground tag reads and deferred fills use the same `TagReader`
and attach its TagLib property map as `Track::fullMetadataBlob`. Enumeration
placeholders, failed reads and rows without audio properties are ineligible.
When the archive is unavailable, the mapper can carry the file and a positive
measured duration. Tag fields come exclusively from the captured map.

The prepared result exposes the optional release, nested release track,
release group and work coordinates. The host supplies held UUIDv7 TypeIDs
for these coordinates, the file and the provisional recording, along with
the writer origin, the observation time in Unix milliseconds and a distinct
evidence ID for each observation. A host that retries materialization reuses
its assignments. Materialization is stateless. Admitting a batch, assigning
a durable identity, and deciding a file, track or identifier relationship
belong to the writer.

The performer and album artist lists expose separate ordered credit slots.
Bind each slot positionally to an independently known artist, using a null
entry for an unresolved slot. An empty assignment leaves the entire list
unbound. A credit list is emitted when every slot is bound. If the same
artist is independently known in more than one slot, the host can reuse its
artist ID. Join text is the exact separator between unambiguously aligned
names in the captured display-credit tag. A sole valid artist code can be
observed on its independently bound slot when the name tags agree. Supply
an artist evidence ID in that case. Multiple, invalid or unpaired artist
codes stay in the portable residual tags. Contributor names and roles carry no artist
identity by inference. Work-specific roles such as composer attach to an
observed work coordinate. A single valid ISWC can identify the observed
work even when the file supplies no work title or MusicBrainz work ID.
Several distinct ISWCs alone remain unassigned.

Recording and release-track identifiers use different namespaces. Recording
metadata takes the title, positive duration, track ReplayGain and applicable
track tags. Release metadata takes the album title, dates, labels, release
codes and album ReplayGain. A release coordinate needs a stated album title
or an unambiguous release ID. A release fragment carries a single nested
track when the tags establish both a positive disc and track position, any
stated totals agree, and there is at most one distinct valid release ID.
The positions describe the observed track within the release. The fragment
provides no claim about the other discs or tracks. Assembling several file
observations into one durable release layout is the writer's responsibility.
The residual tags preserve counts of discs or tracks, including the full
position string when it also carries a total.

Every metadata record is private `private-metadata/1` evidence with the
assigned file as its source. The recording evidence carries
`value.extensions["org.muzaiten.file-tags"]` with version 1:

- `capture` names the `taglib-property-map` or records that it was
  `unavailable`.
- `tags` contains the residual of the captured TagLib text property map.
  A frame is one property name and its ordered values. A frame is omitted
  when this batch fully represents it as typed metadata or release structure,
  including credit names and joins or artist codes whose bindings produced
  evidence. A partially represented frame keeps its property name and every
  value in source order, including repeats and blanks. Unknown, empty,
  malformed and unresolved frames remain. Both rating properties
  (`RATING` and `FMPS_RATING`) retain their own exact strings when witnessed.
  A captured map can have an empty residual. An unavailable capture has no
  `tags` member.
- `credit_binding` reports `performers` and `album_artists` independently.
  The values are `no-credit-slots`, `unusable-names`, `unbound`,
  `bound-names-only`, or `bound-with-stated-code`.
- `artist_identifiers` records `absent`, `raw-only`, `scoped-unbound`,
  or `observed` for each role.
- `track_structure` records `observed-position` or `unresolved`.

Valid lexical normalization counts as representation. Examples include
registered identifier spellings, a ReplayGain sign or unit, and leading
zeroes in a plain track position. If an identifier set loses source order
or multiplicity, the frame remains. Competing identifier synonyms retain
their frames. Precedence rules such as `LABEL` over `PUBLISHER` and
`ORIGINALDATE` over `ORIGINALYEAR` leave the unused frames in the residual.

The scanner's local `Track::fullMetadataBlob` retains the TagLib text
property map for local provenance. Qualified native rating fields carry
their original strings and a coverage flag in the local archive. The portable mapper refuses an
invalid archive or one whose decoded JSON exceeds 256 KiB. Credit lists
with more than 128 names stay raw. The private file record carries the path,
scanner modification time in Unix seconds, and observed audio properties. The
scanner opens media read-only. Ordinary sharing drops the file record and
file evidence, preserving the portable IDs and eligible structure.

### Local file ratings

A current Core file capture exposes the raw presence and ordered text values
of `RATING` and `FMPS_RATING`. The native header read preserves blanks and
repeats. Historical property-map archives and unqualified headers retain
whatever TagLib reported with unsupported coverage. A fresh qualified read
can establish the fields. Opus and Vorbis captures identify the inspected
stream by its Ogg serial. A walk of at most 8,192 audio page headers checks continuity and
requires the stream to end at the physical end of the file. It reads up to
282 bytes per page, skipping packet payloads without hashing, decoding or
checking their CRC. A chain, multiplexed stream, incomplete walk or older
boolean-only Opus capture yields scoped evidence with no whole-file value,
even when the first stream has no rating or all its values agree. The
explicit target verifier checks every page and checksum before staging.

`RATING` uses unsigned ASCII integer text from 0 through 100.
`FMPS_RATING` uses unsigned ASCII decimal text from 0 through 1 with
an integer part and optional fractional digits. Surrounding whitespace and
leading zeroes are accepted. Trailing fractional zeroes are accepted when
the value is exactly representable in hundredths. A finer fraction is
unsupported. Out-of-range values, signs, exponents and nonnumeric text are
invalid. Every present value must be valid, representable and numerically
equal for an exact result. Contradictory exact values are ambiguous, even
when another value is invalid. Both keys absent in a qualified capture
means missing. Zero is a value. Reading this evidence creates no user
annotation. The legacy scanner and star presentation use the legacy rating
rules.

The file-worker staging primitive takes a native path, its read witness
and a complete capture. It independently checks the source archive and
records a whole-file SHA-256 before preparing an edit. Set writes one
decimal integer under `RATING` and, when the source has `FMPS_RATING`,
one fraction with two decimal places under that key. Clear removes both
keys and their values. When each required key already holds a single value
equal to the requested rating, the receipt preserves its spelling and
returns the source evidence without creating a stage. Clearing a file
whose fields are already absent also returns the source evidence.

A prepared edit creates an unused file in a caller-owned staging directory.
Its verification reopens the selected stage and compares the raw rating
fields, the ordered non-rating metadata and the complete stream payload.
FLAC preserves every other metadata block and the audio bytes. MP3 preserves
every other ID3 frame and the entire remainder of the file, allowing ID3
padding and the tag length to vary for offset-independent frames. A tag with
chapters, seek positions or unclassified frames uses the existing space.
The verifier checks its audio start offset as well as frame contents. Opus preserves the identification and
audio pages, comment vendor, unrelated comments and comment packet suffix.
Comment page checksums and the final comment page's lacing can vary. Vorbis
preserves the identification page, the setup packet, the audio pages, the
number of header pages, comment vendor, unrelated comments and comment packet
suffix. Its comment and setup packets share pages, so the division of the two
over those pages can vary. The source and stage receipts record native identity, stat signature, rating
fields and digests for the whole file, non-rating header and the tail.

Staging qualifies FLAC with one native comment block, MP3 with a plain
ID3v2.3 or ID3v2.4 header and directly interpretable rating text frames, and
single-stream Opus with isolated comment pages and single-stream Vorbis whose
audio starts on a new page. Opus edits that require
changing the comment page count or redistributing data across page boundaries
can be refused, and so can Vorbis edits that no longer fit the same number of
header pages. Other containers, alternate rating layouts and headers
beyond the resource limits can yield a refused staging result. Native reads
remain bounded to tag headers and the Ogg page-header walk. Explicit
staging and verification stream the
tail without decoding it. Creating a stage leaves source publication and
any durable intent to the caller.


### Local rating review and recovery

A recording copy review is a read of the current authoritative annotation
heads, accepted recording and edition bindings, and each local capture.
Its per-file decision binds these facts to the placement and native
file observation. Apply commits a file intent without creating an
annotation revision. Keep file records a decision for the same facts.
A portable restore supplies eligible annotation facts through the
normal listener and origin trust rules. A qualified local restore can
bind the newly scanned bytes to their prior recording despite the
scanner's provisional self-associations. Independent conflicting
links still prevent Apply. Only the selected installation can hold
an executable intent.

A recording split retracts an installed-origin positive match. The
caller can then review an earlier published mirror if the split
removed its original support, the original and target recordings
are now separate, and the target has the same verified publication
witness. A later local rating, changed file or remaining independent
match can withhold correction. The separate correction intent uses
the verified prior raw rating fields. The worker builds the
correction from the current file and verifies its other metadata
and audio against that file before publication.

The installation-local journal identifies the prepared and displaced
inodes, their byte digests, file attributes, and the raw fields
before and after the edit. Publication settlement commits the
verified receipt before the worker retires the displaced original.
The worker checks the original against the receipt and uses its
private directory to recover a partially completed retirement.
Unknown objects and unverified originals remain available for recovery.
The journal retains the before and after evidence after the file is
retired. A settled receipt with no qualified proof remains visible
for local recovery.

## Playlist documents

The selected Core generation stores playlist headers, occurrence bodies and
order revisions as canonical music-data draft-6 CBOR in `playlist`,
`occurrence` and `playlist_history`. Each occurrence has its own portable
TypeID. Current occurrences have consecutive ordinals starting at zero.
Removed occurrences retain their IDs and bodies as former occurrences with
no current ordinal.

Create, header edit, retire, append, occurrence edit, remove, reorder and
restore run through `DomainCoordinator`. Each request has a client command ID
and can fence on the Core frontier. A replay returns the original IDs and
frontier. Successful mutations notify playlist readers and leave the local
catalogue revision intact. Order history opens with a snapshot. For a
playlist imported without history, the first edit saves the imported order
as that snapshot. Revision
orders refer to the current and former occurrences. Undo restores an earlier
order using those same IDs.

A playlist imported with its full history keeps its versions, traces and
baseline. An edit adds one revision. A song that leaves closes the open
episode in its trace, and a song that joins or returns opens a new one.

A resolved occurrence names a recording and can prefer a bound file. Readers
use the installation's accepted recording group, current captures, enabled
source scope and live file witnesses to choose a playable file. Active
listener ratings come from the same Core snapshot. The saved display and
recording survive loss of the file. An unresolved or explicitly missing
occurrence stores a null recording and retains its display and notes.


## Queue documents

An explicitly selected Core generation stores the current queue, named saves,
and the automatic and radio rings as draft-6 documents with `kind=queue`.
They use the same occurrence and order-history tables as playlists. Queue
documents have separate IDs and are absent from playlist results. Each
saved copy has its own occurrence IDs. Editing the current queue preserves
the IDs of surviving rows, including repeated recordings. Removed rows become
former occurrences.

`ops_queue_doc` holds the queue's role, lookup key, cursor, play-next boundary,
source playlist and name, and ring order. At most one current document is
active. Ring eviction retires saved documents in its own ring. Cursor-only
commands update this table without writing occurrences or history. Core
advances the command frontier, and queue writes leave the catalogue revision
intact. Schema 15 adds the queue metadata and indexes while retaining
existing Core and History rows and their accepted witnesses.

Occurrences carry display snapshots and optional original file or listing
bindings. Stream URLs and credentials cannot be stored in occurrence bodies.
Local playback selects a source through the accepted recording's alias group
in the SourceIndex and excludes disabled source directories. It honours the
original file when eligible, checks the
live file witness, and can use an eligible local alternative within a pinned
release. An unavailable occurrence keeps its display and binding. Playback
skips it until a source is available.

With Core selected, the desktop reads and writes queue documents. Playlist
edits are staged by default. Live Mirror can also write the linked playlist.
Detaching keeps the current rows and clears the link. Legacy selection uses
queue settings and the playlist database.

## MPD catalogue

Schema 16 holds MPD imports as local metadata. The active batch pointer is
independent for each source. The writer stages bounded batches and commits
the pointer and source configuration together after the server finishes
listing. Browse and search read only published batches and resolve relative
URIs against the directory captured for that source. Later imports reclaim
unpublished and superseded batches in bounded transactions. MPD metadata
carries no scanner placement, portable recording binding or file authority.

## Generated queue provenance

Each generated Queue occurrence retains its own generation source (`via`, such
as `autoplay`, `radio`, or an owned reverse-DNS token) and canonical `run_*`
identifier across restarts, scoped strictly to live generated occurrences.
Persisted provenance is validated on load against Music Data Draft 6 `entry/1`
rules: malformed or dead entries are discarded without affecting valid sibling
occurrences, manual rows and non-generated detours are never labeled as
generated, and older single-run settings payloads remain readable on upgrade.

Persisting the current queue or saving a named queue in a Core generation
records `entry/1` evidence with `act: "generated"` (and any validated `via` and
`run`) for generated queue occurrences while leaving manual rows unlabeled.
Saving queue rows into a Core playlist mints fresh playlist occurrence IDs and
records `entry/1` evidence with `act: "listener"`, carrying each generated
row's individual `via` and `run` and omitting both for manual rows. Generated
recommendations stay excluded from queue-to-playlist diffs unless explicitly
included.
