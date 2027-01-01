# Extensions protocol v1

To begin with a working example, [write a first extension](first-extension.md).

An extension is an independently distributed executable described by a
`*.extension.json` manifest. The host starts at most one active session per enabled extension
and communicates through UTF-8 JSONL on standard input and output. Extensions
run as the user with the user's permissions. There is no security sandbox.
Each extension owns its credentials, network requests, provider rules and
provider-facing reporting. The host implements no provider client.

## Discovery and approval

A managed extension may declare `"release_repository": "owner/repository"`
in its manifest. The host obtains per-architecture assets from that GitHub
repository's latest release when online checks are enabled. A package's
executable and manifest must both be inside its verified archive. Its
minimum host version is a field of signed release metadata. See [Publishing](#publishing) for the archive format and [Extensions](../extensions.md) for approval.

The host discovers the active version of each managed release and looks for local manifests in the application's data directory
under `extensions/`, then `$XDG_DATA_DIRS/muzaiten/extensions`, then directories
listed in `MUZAITEN_EXTENSIONS_PATH` (colon-separated on Unix). Duplicate
identifiers are refused. An isolated `MUZAITEN_STATE_ROOT` or `--state-root`
restricts automatic discovery to `<root>/data/extensions`; the explicit
`MUZAITEN_EXTENSIONS_PATH` directories remain available. Development roots use
the same restriction. Host-installed extensions are not discovered in these
isolated instances.

All extensions default to disabled. Enabling explicitly authorizes execution
and pins a SHA-256 fingerprint of the manifest bytes, canonical executable path,
executable bytes, and the path and bytes of each script or program file named
in `args`. A changed fingerprint requires approval before another process
starts. Approval does not establish trust in the publisher. Enablement is
accepted through the application's settings write-behind mechanism; storage
failures are reported through the application's storage warning surface.

An argument names a file when the whole argument is its path, wherever it
stands in the list, or when the text after the first `=` of an argument
starting with `-` is, as in `--script=helper.py`. A relative path is looked up
beside the manifest and in the helper's data directory, its working directory
at launch. Different files found in both places are both covered. A link from
one place to the other names one file, which is covered once.

A file counts as a script or program when it has a known script suffix such as
`.py`, `.js` or `.sh`, or starts with `#!`. Executable permission is enough for
a file named by an argument that is not an option value and found by absolute
path or beside the manifest. A value of a long option, a value after `=` and a
file in the data directory need the suffix, `#!` or an ELF header instead. The
argument after a long option without `=` is treated as its value.

Other files named in `args`, such as logs, caches and settings, can change
without a new approval. Files that the executable or a covered script loads are
outside the fingerprint, as are paths embedded in an argument in any other form.

```json
{
  "manifest_version": 1,
  "id": "example.fixture",
  "name": "Example",
  "version": "1.0",
  "publisher": "Unverified publisher text",
  "executable": "extension",
  "args": [],
  "protocol_versions": [1],
  "requires_features": ["stream-transport"],
  "optional_features": ["prefetch"],
  "capabilities": ["actions", "media.resolve", "playback.report"],
  "optional_capabilities": ["connections", "work.status", "auth.interaction", "secrets", "catalogue", "resource.fetch"],
  "secret_slots": ["credential"],
  "actions": [
    {"id": "favorites", "label": "Favorites", "placement": "extensions-menu", "input": "none"}
  ]
}
```

Identifiers match `[a-z0-9][a-z0-9.-]{0,63}`. Executable paths resolve relative
to the manifest and must name an executable regular file that is not
world-writable. Manifests are limited to 1 MiB, arguments to 64 strings of at
most 4096 characters, and actions to 100 entries. Action identifiers must be
unique. Labels are plain text limited to 80 characters. Action input is
`none` or `text`.

### Host compatibility

`protocol_versions` lists 1 to 16 distinct integer versions from 1 to 65535.
The host and helper need at least one version in common. The optional arrays
`requires_features` and `optional_features` list up to 64 distinct names each,
using the identifier grammar above. Each name may appear only once across the
two arrays. Omission means an empty list.

| Host feature | Behavior |
| --- | --- |
| `stream-transport` | Sequential and validated ranged stream handles |
| `streaming-capacity` | Per-account lease and read limits from `streaming_capacity` |
| `prefetch` | Speculative `media.resolve` with purpose `prefetch` |
| `services` | Routing by `services` and `service_items` |
| `activation-check` | Isolated pre-activation `activation_check` command gate for managed upgrades |

The host compares requirements at discovery, approval and launch. A helper
requiring an unavailable feature or protocol stays stopped. Status reports
`needs-update` and a `compatibility` object with a host reason and a list of
missing names. `unsupported_protocol` takes precedence over
`missing_host_feature` when both apply. Protocol names use `protocol-N` with
the validated integer. A recognized unavailable feature such as `presentation`
retains its name. Other names collapse to `unknown-feature`.

The host hello includes its supported protocols and `host_features`.
Its `features` array contains the intersection of the supported features and
the manifest's required and optional lists. For manifests that omit both
lists, an explicit `streaming_capacity.max_prefetch_depth` also declares
`prefetch`. A helper can use the negotiated array to choose a fallback.
The host sends the `prefetch` purpose only to helpers that declare support. Version 1 helpers can continue to return stream handles and
declare services and capacity through their existing fields. Capability grants
still control access to protocol operations. Changing either feature list
changes the approval fingerprint.

The two capability lists contain distinct, disjoint tokens. An unsupported
required capability prevents launch. Unsupported optional capabilities are
accepted as declarations and omitted from the grant. Required capabilities
are approved with enablement. A supported optional capability requires explicit
approval for the installed fingerprint. An older fingerprint-only approval
carries required capabilities. The host stores the concrete approved set and
uses it at the next handshake. For an unchanged fingerprint, explicit enablement
keeps previously approved optional capabilities and can add more. Capability
grants govern the pipe. The process has the user's operating-system permissions.

The host supports `actions`, `media.resolve`, `playback.report`, `connections`,
`work.status`, `auth.interaction`, `secrets`, `catalogue`, `resource.fetch`,
`lease`, `library.read`, `library.command`, `playlists.write`, `radio` and
`library.files`. Both `secrets` and `library.files` are optional-only.
`operations` and `ui.surface` are reserved.

| Manifest | Supported and approved by host | Expected observable result |
| --- | --- | --- |
| Required `catalogue`, optional `resource.fetch` | Both | Hello grants both |
| Required `catalogue`, optional `resource.fetch` | Catalogue only | Catalogue-only hello, native placeholder for missing artwork |
| Required `catalogue`, optional `resource.fetch` | Resource fetch only | Helper process never starts |
| Required `catalogue`, optional `library.files` | Catalogue plus unsupported or unapproved file access | No file grant in hello, host declines file access |
| Required `catalogue` | Catalogue | A helper echoing an extra grant fails the handshake |

Service references and metadata in protocol v1 use draft-4 conventions.
The [portable document codec](music-data-codec.md) validates draft 6.

### Service declarations and routing

A v1 manifest may optionally declare `services` and `service_items`. Both fields
are validated at discovery and covered by the approved manifest fingerprint.
Manifests that omit them remain valid.

```json
"services": ["example.music", "example.media"],
"service_items": {
  "recording": {"service": "example.media", "item": "video"},
  "release":   {"service": "example.music", "item": "album"},
  "artist":    {"service": "example.media", "item": "channel"},
  "playlist":  {"service": "example.music", "item": "playlist"},
  "genre":     {"service": "example.music", "item": "genre"}
},
"streaming_capacity": {
  "peak_live_leases": 2,
  "concurrent_reads": 2,
  "min_speculative_resolve_interval_ms": 1000,
  "max_prefetch_depth": 1
}
```

- `services` is an optional array of 1 to 16 distinct MDM service tokens
  matching `[a-z0-9]+([.-][a-z0-9]+)*` (at most 64 UTF-8 bytes each). The first
  entry is the extension's primary delivering service; subsequent entries declare
  secondary services or shared key spaces that the extension also serves.
- `service_items` is an optional object mapping canonical catalogue subject kind
  names (`track`, `recording`, `release`, `release_group`, `artist`, `work`,
  `playlist`, `genre`, `link`) to `{"service"?: "<service-token>",
  "item": "<item-token>", "playable"?: true|false}`. Declaring `service_items`
  requires a non-empty `services` array. `service` defaults to `services[0]` and
  must appear in `services`. `item` matches the draft-4 item-token grammar
  `[a-z][a-z0-9-]*` (at most 64 UTF-8 bytes); well-known item tokens must match
  their subject kind (`album` maps to `release` and `release-group` maps to
  `release_group`), while service-specific item tokens are accepted for any
  subject kind. `playable` is allowed only on `recording` and `track`; when both
  `recording` and `track` are declared, exactly one must set `"playable": true`.

`streaming_capacity` is an optional per-account declaration for a helper with
`media.resolve`. It is covered by the manifest fingerprint. The required
integers are `peak_live_leases` from 1 to 32, `concurrent_reads` from 1 to 16,
and `min_speculative_resolve_interval_ms` from 0 to 60000. The optional
`max_prefetch_depth` is from 1 to 3. Unknown fields and non-integral values
refuse the manifest. An omitted declaration uses 2 peak leases, 1 read,
0 ms interval, and depth 1. Extension status and its JSON expose the
effective limits.

`recommendation_label` is an optional top-level string declaring a short
provider-native label for recommendation continuations (for example `"Similar
tracks"` or `"Radio"`). It is covered by the manifest fingerprint and validated
at discovery: trimmed non-empty single-line plain UTF-8 text, at most 48
characters and 80 UTF-8 bytes, with no control characters, line/paragraph
separators, or bidirectional formatting overrides. When declared, the host
exposes it in extension status (`recommendation_label`) and Queue Autoplay
status (`queue_autoplay_label`, `queue_autoplay_sources[].recommendation_label`)
so clients can combine the label with the source in the Queue divider and
use `Add <recommendation_label>` for the continuation button. Defaults are
`Autoplay` with the source and `Add recommended tracks`.

The host publishes an immutable service routing table built from valid, enabled
extensions granted `media.resolve`. Extensions without `media.resolve` never
claim playback routes. Account-scoped listings route through their owning
extension and account. A missing or unreadable owner, or a conflict with the
listing's instance, makes the listing unavailable. The host resolves the
owning account to its current connection at use. An older connection hint can
identify the account across connection rotations. Legacy profile-wide media
rows without a pin use the ordinary extension route.

Public listings route by service and key while account storage is loading and
across account changes. The provider is the sole eligible extension, the
operator preference (`extensions.serviceRoute.<service>`), or the unique
primary declarer (`services[0] == listing.service`). A public listing carries
no account pin. Playback still requires the existing durable `started` commit
for a reporting provider and a live connection for a connection-bound lease.
If account storage is loading when playback needs one of those prerequisites,
the selected occurrence waits and retries when loading finishes. An unresolved
provider choice, disabled provider, or missing provider makes a listing
unavailable.

Per-extension directories are exported as `MUZAITEN_EXTENSION_DATA_DIR`,
`MUZAITEN_EXTENSION_STATE_DIR` and `MUZAITEN_EXTENSION_CACHE_DIR`, under the
application's `data/extensions-data/<id>`, `state/extensions/<id>` and
`cache/extensions/<id>`. The process working directory is its data directory.
The helper inherits only `HOME`, `PATH`, `LANG`, `LC_*` and `XDG_*`. The host
sets the three extension directories and can add `MUZAITEN_PLAYBACK_TIMING`.
This environment filtering is not a sandbox.

## Framing and lifecycle

Every message is one JSON object followed by LF. Its `v` field is `1`, and its
`type` field selects the message. The line limit including LF is 1 MiB.
The host accepts inbound bulk replies up to 16 MiB for
`actions.invoke` and `playlists.read` requests that are pending or canceled
and not yet answered. Several replies may arrive together. Invalid UTF-8, malformed
JSON, unknown message types, truly unsolicited
reply identifiers and invalid acknowledgements terminate the process. Standard
error and extension `log` payloads are drained without recording their content.
Host diagnostics contain only host-owned codes, in a bounded 64 KiB
`cache/extensions/<id>/host.log`. Arbitrary extension output may contain secrets
or resolved URLs, so it is not copied into status, notices or host logs.

The host starts an approved extension lazily for an action, resolution,
retained report, explicit connection request or due work wake. Startup alone and read-only list/status commands do not start
a disabled or idle extension. An idle process with no requests or retained
reports stops after ten minutes. Crashes back off for 1 s, then 5 s. Three
failures within 120 s block restarts for the session until explicit re-enabling.

A missed `hello` deadline counts toward that limit. The host records
`extension_hello_timeout` and automatically retries startup at most twice,
using the same backoff. Each retry waits for process exit and checks the
current approval again. Pending requests fail once. Playback waiting for
the helper can request a fresh resolution when the helper is ready.
A failed handshake during managed update probation triggers rollback.
So does an exit during probation, but a normal quit does not mark the new
version as failed, so an automatic update can install it later.

A host shutdown kills extension processes asynchronously and closes the report
worker within the supplied shutdown budget. Durable unacknowledged reports
remain available on restart.

Host handshake:

```json
{"v":1,"type":"hello","protocol_versions":[1],"host_features":["stream-transport","streaming-capacity","prefetch","services","activation-check"],"features":["stream-transport","prefetch"],"host":{"name":"muzaiten","version":"..."},"granted":["actions","media.resolve","playback.report"]}
```

The extension must answer within five seconds with its manifest identity, a
protocol version offered by both parties, and the same granted capabilities.
The host version string is for display.

```json
{"v":1,"type":"hello","protocol_version":1,"extension":{"id":"example.fixture","version":"1.0"},"capabilities":["actions","media.resolve","playback.report"]}
```

The extension may publish readiness with a `notify` named `status`. A
capability-specific update includes a granted `data.capability` and one
`data.state` of `ready`, `needs-sign-in`, `degraded` or `unavailable`.
Use `connection` and `generation` together for account-specific updates.
The host accepts the reason codes `storage_unavailable` and
`upstream_unavailable`. It discards unrecognized reason strings. The legacy
extension-wide form uses only the state `ready`, `needs-attention` or
`unavailable`. A legacy status, capability readiness and the granted set
are independent.

## Requests

The empty handle illustrates framing only. Playback requires a valid media handle.

```jsonl
{"v":1,"type":"request","id":17,"method":"media.resolve","params":{"item":"track-17","purpose":"play"},"deadline_ms":8000}
{"v":1,"type":"reply","id":17,"result":{"handle":{}}}
{"v":1,"type":"reply","id":18,"error":{"code":"unavailable","message":"Unavailable"}}
{"v":1,"type":"cancel","id":19}
```

A reply has exactly one of `result` (an object) or `error`. Each direction
has its own strictly increasing positive integer IDs up to 9007199254740991,
starting at 1. Both peers can have request 1 outstanding at once. Each
direction holds up to sixteen unresolved requests, including sent requests
awaiting cancellation replies. Host deadlines include handshake time. The host
caps a helper-originated request deadline at eight seconds. Each caller
receives one terminal result. Cancellation travels in the original request's
direction. A helper has two seconds to reply to a host cancellation and release
its in-flight slot. A bounded recent history absorbs late or duplicate terminal
messages. Unsolicited IDs, reused request IDs and excessive in-flight requests
are protocol errors. The host supplies failure wording and accepts only
implemented methods authorized for the originating side.

### Catalogue

With the `catalogue` grant, the host can ask a live helper with a current
`connections` binding and `catalogue` readiness of `ready` for three methods.
A readiness notification for the current connection takes precedence over
helper-wide readiness. Requests and successful replies carry the exact host
`connection` and `generation`.

An extension declaring `catalogue` may add `"destinations":[{"id":"new-releases",
"label":"New releases"}]` to its v1 manifest. Supply one to sixteen unique
IDs using the manifest ID grammar and labels of at most 80 Unicode code points of
single-line plain text. Without declarations, the desktop offers
`library` with the label **Catalogue**. Declarations are part of the
approved fingerprint. The desktop starts a stopped helper when the user
opens a destination with a retained account. At catalogue-triggered
startup, `connections.open` may resume that account only. A user can
start sign-in through [Manage extensions](../extensions.md#sign-in-and-choose-an-account).
Desktop queries wait for `ready` scoped to the bound connection.

| Method | Additional request members | Additional result members |
| --- | --- | --- |
| `catalogue.page` | `destination`, optional `cursor` | `items` array, `next` string or null, optional `total_count` |
| `catalogue.search` | `query`, optional `cursor` | `items` array, `next` string or null, optional `total_count` |
| `catalogue.detail` | `ref`, optional `cursor`, `limit` and `refresh` | `item` matching the exact reference and expected subject kind, optional `items`, `next`, `total_count`, `collection_kind` and `ordering` |

A collection can declare `finite`, `generated` or `unknown` in
`collection_kind`. Finite pages continue existing membership. A generated
continuation asks for new recommendations. Omit the total when it is
unknown. A missing total alone says nothing about whether a collection
generates music. Use `refresh: true` on a fresh detail request without a
cursor to request new coverage.

Keep continuation tokens scoped to the query and account. A retryable
failure must leave the previous page usable. Each successful reply contains
the next slice. The host retains the combined order for row actions.
An optional row-level `occurrence_key` identifies a particular appearance
in the playlist. Identical recordings may have different occurrence keys.
Supply `added_at_ms` only for an established membership date, in Unix
milliseconds. `ordering` describes the service's policy for new members.

A null `next` ends pagination. An empty `items` array is a successful result.
`total_count` is optional (or null) on page and search replies and carries the
known total item count as a non-negative integer from `0` through `1000000`;
omitted, null, non-integral, negative, or out-of-range values are ignored
without failing the reply.
An unknown detail returns `unknown_item`. The host distinguishes
`needs_sign_in`, `auth_expired`, `degraded`, `upstream_unavailable`,
`storage_unavailable`, `unavailable`, request cancellation, stale context,
malformed results and helper loss. An error can echo the connection and
generation together. A wrong echo is stale. Only defined error codes can reach
the native caller. The host supplies its own diagnostic wording.

An item has a `ref` of exactly `{service,item,key}`, a `subject_kind` and
a `fields` object. `ref` names the described subject and is echoed verbatim
for `catalogue.detail`. The service and item use the draft-4 catalogue token
grammars. A helper can use service-specific item tokens. Standard item names
must match their subject, and `album` maps to `release`. Portable subjects
are `track`, `recording`, `release`, `release_group`, `artist` and `work`.
Browse-only `playlist`, `genre` and `link` items may carry `name` and `title`.

Portable fields follow the subject-specific MDM 1 draft-4 metadata shapes
and value states. Text, explicit null, a one-member `{"$withheld":"private"}`
marker and omission each have their own representation. Any of the four
draft-4 privacy classes can appear in a marker. Lists preserve their source
order, including credits and contributors. Identifiers are distinct and
sorted by UTF-8 bytes. Well-formed standard codes use canonical spelling,
and malformed stated values retain their spelling. Codes describe the
source observation.

Credits carry `{name,artist?,join?}` with a non-empty `name` and an optional
service artist reference in `artist`. A service can use its own artist item
token, such as `performer`. The host preserves that token across pages,
credits and contributors. A standard non-artist type such as `album` is
invalid in an artist credit. An artist reference can add `scope`; omission
inherits the item's reported scope. A contributor may carry the same kind of
optional artist reference. When `artist` is omitted, or when an account-scoped
artist appears inside public evidence, admission keeps the stated credit name
and assigns a stable local artist holding per subject, slot and exact name.
The helper's `scope` claim of `public` or `account` is descriptive: promotion
to public scope requires a service declared in the manifest and a
`(service,item,key)` matching the pinned service registry for a compatible
subject kind. Otherwise the observation stays account-scoped.

Deliverable `track` and `recording` items carry an optional `listing` object
of `{service,item,key,scope?,playable?,form?,quality?,identifiers?}`;
non-deliverable subjects (`release`, `release_group`, `artist`, `work`,
`playlist`, `genre`, `link`) omit `listing`. `listing.service`, `listing.item`
and `listing.key` name the delivering listing using the same token grammars,
rejecting standard non-track item names. `listing.scope` inherits the item's
reported scope when omitted. `listing.playable` is a boolean or null: omission
or null gives unknown playability (usable for playback actions), while `false`
marks an unplayable row. `listing.form` carries a draft-4 listing form fact,
`listing.quality` carries a draft-4 rendition array fact, and
`listing.identifiers` carries sorted unique listing-compatible identifiers
(such as an owning-service shared-key-space identifier). Promotion of a
listing to public scope requires a public subject, `listing.scope` of
`public`, a declared registered delivering service, and either a directly
registered tuple matching the subject or an explicitly stated shared-key-space
listing identifier matching the subject.

Items may also include `supplier`, `release` (`{title,ref?}`), `track_number`
(`1..9999`), `disc_number` (`1..999`), `like_status` (`like`, `dislike`,
`indifferent`), `editable` (optional boolean on `playlist` items), and
`artwork` (`ref`, optional lowercase 64-digit `sha256`, and optional positive
`w` and `h`). On `playlist` items, `editable: true` indicates a playlist
owned or editable by the connected account (auto-observed locally when opened
as a finite detail), matching `editable` in `playlists.list` and
`playlists.read`. `editable: false` or omission indicates a community,
service-editorial, or generated playlist, which remains transient and read-only
unless explicitly saved by the user. Only the defined metadata and source
fields enter the typed result. The helper must keep credentials, stream URLs
and account-only personal details out of those fields. The host omits raw
provider evidence, extension payloads and unknown optional members.
Invalid required structure, unsupported subject kinds and malformed known
fields fail the whole result. Text containing a URL delimiter is rejected.
Native catalogue results stay on the typed application interface. Consumers
display supplied names, titles and join strings as plain text, use delivering
listing keys for playable rows, and use subject refs for navigation, actions
and detail echoes. "Go to artist" navigation is gated on `credit.artist` and
its scope.

The host issues its own opaque, single-use continuation for each live
native navigation. It remembers the helper cursor against the process, grant,
exact connection generation, owner and destination or query. Starting a
fresh request for that owner supersedes the previous navigation. Cancel,
owner destruction, connection or approval changes, readiness loss and
helper stop release its state. The host rechecks ownership and binding before
delivering a queued result. Unused continuations inherit the helper's normal
idle lifetime.

| Limit | Value |
| --- | --- |
| JSONL including LF | 1 MiB |
| Result container nesting, including result object | 12 levels |
| Items per page | 200 |
| Credits, contributors or other metadata list entries per field | 64 |
| Roles per contributor, renditions per item | 16 roles, 32 renditions |
| General metadata text or query | 4096 UTF-8 bytes per string |
| Destination, key, identifier, resource ref, helper cursor | 512 UTF-8 bytes per string |
| Service, item, scope, form, codec, role, locale or decimal token | 64 UTF-8 bytes per string |
| Date, country/language/script | 10 or 4 UTF-8 bytes per string, respectively |
| Integer values and artwork dimensions | JSON-safe unsigned integers, dimensions at most 32768 pixels |
| Projected result including cursor | 2 MiB accounted as typed object/array storage plus twice the UTF-8 string byte count and allocation allowances |
| Catalogue work per host | 8 pending results, 32 navigations including live cursors and artwork descriptors, 8-second wire deadlines |

#### Admitting a selected observation

Native host callers can pass an `ObservationSelection` to
`ExtensionHost::prepareCatalogueObservation` on the runtime thread.
The selection names the route, serial, issued reply request ID, and exact
subject reference and kind. A row index selects a page item. An absent
index selects the exact detail. The host keeps the current page and detail
for each live route and shares the page's checked data with its consumers.
Preparation rechecks the helper's approval, process, account binding,
capability readiness and navigation. Browsing, including helper restart,
leaves Core untouched.

A prepared observation owns the checked item and exposes its required
identity lookups and local credit slots. Public coordinates use
`(public, service, item, key, record_kind)`; account coordinates use
`(account, extension, owner_account, service, item, key, record_kind)`.
Keys stay stable across display-name changes, reconnections and process
restarts under the same owner. A caller supplies the TypeID assignments,
local credit artist assignments, evidence ID, writer origin and observation
time. Missing, invalid or conflicting assignments refuse the whole batch.

Materialization produces bare subject and linked artist records, local
artist holdings for unlinked credit slots, an optional listing record when
the item carries a `listing`, and metadata evidence on the subject. Public
subjects emit `catalogue-metadata/1` (attaching `attribution.ref` only when
the listing is also public) and candidate `identified-by` links only for
identifiers compatible with each entity's kind (plus public linked artists).
Account-scoped subjects emit `private-metadata/1` sourced to the listing when
present or to a scoped source key when no listing exists. Form and rendition
states remain on the listing; non-deliverable items create no synthetic
listing. Deliverable `recording` and standalone `track` observations share
`Recording` kind (stripping track-only `medium_format` while keeping stated
identifiers in metadata) and emit an accepted `listing-of` link from the
listing to the recording. Sharing excludes account listings and private
evidence.

Playlists, genres, links and `batch:` detail wrappers return `BrowseOnly`.
Artwork descriptors remain with the live checked item. Their temporary
handles and claimed digests do not establish the durable source and byte
evidence required for a portable artwork observation. Playability also
remains with the checked item.

An explicit native act calls `CoreClient::admitCatalogue` with the current
selection and a caller-generated UUID. `ExtensionHost` checks the live route
when it hands the act to the ready Core owner. A destroyed requester loses
its reply. Work accepted by the owner can commit even if navigation or the
helper closes afterwards. Retry the same act with the same UUID and a
currently authorized selection. A later observation uses a fresh UUID.

The runtime binds admission only when composed with an explicitly selected,
initialized generation whose stores are contained by its isolated profile.
The legacy product runtime has no Core
admission owner. See [Domain command coordinator](domain-coordinator.md) for
the transaction and retry contract.

#### Presentation model

Successful catalogue replies may include a `presentation` object with
`pm_version: 1` and a `components` array. The presentation version is
independent of manifest, protocol and helper versions. Replies that omit
the object use the standard layout. Each component has a `type`.

| Type | Members and meaning |
| --- | --- |
| `group` | `components` in display order |
| `heading`, `text` | `text` as plain text |
| `header` | Plain `title`, optional plain `subtitle`, and optional `subject: {"row": n}` referencing a checked item in this reply. Row `0` is the sole item in a detail reply. Optional boolean `cover` with a subject selects that item's artwork descriptor when true. |
| `list`, `grid` | `rows` with zero-based positions into this reply's checked `items` array, in display order. Positions may appear once per layout. An empty array displays no collection widget. Other components remain visible. Details present the one checked subject in the native detail fields. |
| `action` | Plain `label` and a typed `action`: `open-destination`, `search`, `enqueue`, `play-next`, `play-now`, `rate`, `prefer`, or `invoke`. See [Native action declarations](#native-action-declarations) for subject, value and outcome fields. Unsupported verbs or destinations appear unavailable. |

Unknown components are required unless they carry `required: false`.
An unknown optional component can supply a plain `fallback` string, or
omit it to disappear. An unsupported version, an unknown required
component, an invalid known component or an over-limit layout uses the
standard layout with an explanatory host message. Item and echo checks
apply before presentation. Text is displayed literally. There are no
hyperlinks, scripts, URLs to fetch, input forms, or catalogue mutation
verbs in this model.

The layout permits four component levels, 64 total components, 16 action
components and 16 KiB of text charged at twice the UTF-8 byte count per result. Text and action
queries are at most 1024 UTF-8 bytes per string, and action labels are at
most 160 UTF-8 bytes. The complete result remains subject to the wire,
item, nesting and retained-byte limits above.

### Artwork resources

`resource.fetch` grants temporary artwork delivery for descriptors issued by
the native catalogue port, accepted in a checked `media.resolve` response
for the active queue occurrence, or issued for the live connection's accounts
via `status`, `accounts.list`, or `accounts.switch`. It requires a live,
approved helper, the current connection and `resource.fetch` readiness of `ready`.

Catalogue requests are scoped to the exact descriptor and session for the
current navigation. Opening or advancing a navigation releases its previous
descriptors and outstanding requests. Playback requests are scoped to the
selected occurrence, its checked source and the owning connection. They
remain eligible with the catalogue closed. Changing the source or occurrence
retires the playback request. Account avatar requests are scoped to the live
connection and the set of avatar descriptors most recently published for that
connection by `status` (`account_avatar`), `accounts.list` (per-account
`avatar` and top-level `active_avatar`), or `accounts.switch` (`account_avatar`).
Each optional avatar descriptor uses the standard artwork descriptor shape
(`{"ref": "<opaque-ref>", "sha256"?: "<64-hex>", "width"?: n, "height"?: n, "provisional"?: bool}`).
Connection retirement, sign-out (`needs-sign-in`), switching to an avatarless
account, or refreshing `accounts.list` retires any avatar descriptors absent from
the result and cancels outstanding fetches for them. Closing an owner, retiring its
connection, disabling the grant, losing readiness or stopping the helper retires
outstanding tickets.

Both operations are host requests. All parameters and success objects include
`connection` and `generation` for the current binding.

| Method | Additional parameters | Additional success fields |
| --- | --- | --- |
| `resource.fetch` | `ref` from the descriptor, fresh opaque host `ticket` | Same `ticket`, relative `path`, `mime` (`image/png` or `image/jpeg`), integer `size` in bytes, lowercase 64-digit `sha256` |
| `resource.consumed` | Same `ticket` | Same `ticket`, `released: true` |

Write a complete regular file under `MUZAITEN_EXTENSION_CACHE_DIR` before
replying to the fetch. Use a unique staged path and keep its contents stable
until consumption or expiry. A path has at most 512 UTF-8 bytes and 16
nonempty slash-separated components. Dot components, backslashes, control
characters, links and mount crossings inside the root are refused. The
transport requires Linux with `openat2` support and a cache root reached
through real directories. The helper removes its staged file on consumption
before replying and owns cleanup of expired or interrupted staging. A
ticket expires at the fetch request's deadline and belongs to exactly that
resource and connection. The host sends consumption once after successful
verification and delivers a result after the matching release reply.
The transport verifies the encoded bytes, SHA-256, format, dimensions and
row-major RGBA8 pixels. The desktop receives small, owned renditions scaled
on the worker. Staging paths stay inside the transport.

The host allows two admitted jobs across extensions, including verification
and results awaiting release. One worker runs at a time with at most one
queued job. Canceled worker jobs keep their slots until they release their
working storage. Each job has one eight-second deadline shared by root
pinning, the exchange, decode and delivery. Limits are 1 MiB per JSONL
control line, 8 MiB per encoded file, 32768 pixels per axis and 64 MiB of
RGBA pixels per file. The host retains at most 144 MiB of encoded and decoded
payloads across both jobs, with one bounded PNG scratch copy and decoder
row workspace. The native caller owns results once delivered.

The decoder accepts still PNG and 8-bit, single-scan Huffman grayscale or
three-component JPEG. It checks the actual format and extent before the
pixel allocation, enforces any descriptor digest or dimensions, and rejects
incomplete files. PNG animation and progressive or multi-scan JPEG are
unsupported. PNG transparency is preserved and color profile metadata is
ignored. The desktop catalogue loads artwork for the visible area with a
small prefetch margin and displays a placeholder after a refusal. Rows,
headers and details retain square renditions of 32, 96 and 192 pixels. A live
navigation can share pixels for repeated descriptors. The player bar and
right sidebar use a 192-pixel rendition. Reusing a persistent cache entry
requires a descriptor SHA-256 and current authorization for the exact
descriptor. The disposable application cache scopes each rendition to the
helper fingerprint, local account, descriptor and rendered size.

### Connections and work status

With the `connections` grant, the helper can send:

```json
{"v":1,"type":"request","id":1,"method":"connections.open","params":{"account":"fixture-account","name":"Example"},"deadline_ms":2000}
{"v":1,"type":"reply","id":1,"result":{"connection":"00112233445566778899aabbccddeeff","generation":1}}
```

`account` is a non-secret opaque helper reference of up to 512 UTF-8 bytes.
`name` is a bounded display hint of up to 80 characters. The host persists
a digest of the reference and keeps the raw reference and name out of
introspection. There is one current binding per approved extension on this
installation. Opening the same account for the same fingerprint keeps its
host-issued connection ID and increments its generation. An approved update
rebinds that ID and its credential slots to the new fingerprint. Opening a
different account from the current live binding creates a fresh ID and retires
the earlier association. The optional context on `connections.open`
must match the calling process's live binding. A different extension's context
cannot be used. A committed binding can survive losing the process before
it receives the reply.

When a live binding is superseded or removed, the host sends
`notify` named `connection.retired` with the old `connection` and
`generation` in `data`. The old account context ceases to be usable for
requests, replies and notifications. Once bound, the host includes this pair
in account-scoped action and resolver requests. Successful scoped results
echo the pair at the top level. Native catalogue invocation adds an
[action binding](#native-action-declarations). Unscoped actions and resolution retain their
legacy result shapes. Explicit removal retires the ID and needs a user
`connect` command before a new binding can open. Process exit leaves the
current association disconnected and eligible to reopen.

When a stopped helper has a saved connection and receives a connection-scoped
request (including `media.resolve`, `actions.invoke`, `playlists.*`,
`track.feedback`, `radio.*` and `accounts.*`), the host starts the helper with
reopen restriction to that saved connection and queues those requests until its
`connections.open` reply commits the live binding. Each queued request keeps
its original deadline measured from when it was queued: an expired request
fails with `timeout` without dispatch, a failed `connections.open` fails every
queued request immediately with that error code, and process exit fails the
queue with `extension_unavailable`. On its `connections.open` reply, the host
flushes queued connection-scoped requests immediately with their remaining
deadlines and does not wait for a `status` notification.

The extension owns its per-connection readiness after `connections.open`. An
extension that loads credentials for a connection holds incoming
connection-scoped requests for that connection until its post-open
`secrets.get` finishes, honours each held request's `deadline_ms` and any
`cancel` message, and fails all held requests immediately with the concrete
error (such as `needs_sign_in`, `auth_expired` or `storage_unavailable`) if the
secret load fails. Extensions without the `secrets` grant handle flushed
requests directly.

With the `work.status` grant and a live binding, the helper can send:

```json
{"v":1,"type":"notify","name":"work.status","data":{"connection":"00112233445566778899aabbccddeeff","generation":1,"active":1,"pending":5,"unknown":2,"next_wake_ms":2000000000000}}
```

Counts are nonnegative 32-bit integers. `unknown` is optional and cannot
exceed `pending`. `next_wake_ms` is optional or null and uses Unix
milliseconds. Each snapshot supersedes the prior snapshot for that connection.
An `active` count can extend the idle lifetime for up to five minutes from
the first positive report in an idle period. Pending or unknown work
alone does not hold a process open. `pending`, `unknown` and the scheduled
wake are durable. Unknown counts are exposed as null when the helper has
supplied no value.

An enabled current connection with a due wake can start its approved helper.
A ready process bound to that same account satisfies the wake. The host
rechecks the fingerprint, connection, generation and wake value before
clearing it.
Disablement suppresses wakes and retains their schedule. Retirement clears
the wake and retains owed work on the retired connection. A positive unknown
count supplies no authority for provider retries. Local playback acknowledgements
are independent of these work snapshots.

### Connection credentials

Declare `secrets` in `optional_capabilities` and register 1 to 16 distinct
`secret_slots` in the manifest. Slot identifiers match
`[a-z0-9][a-z0-9.-]{0,63}` across the whole string. Use fixed identifiers
such as `credential` and `refresh-token`. Slot registration and grants are
pinned by the manifest fingerprint. The helper also needs the `connections`
grant and a current local binding. The `auth.interaction` grant separately
authorizes native sign-in prompts.

| Helper request | Exact params | Successful result |
| --- | --- | --- |
| `secrets.get` | `connection`, `generation`, `slot` | `connection`, `generation`, `value` |
| `secrets.put` | `connection`, `generation`, `slot`, `value` | `connection`, `generation` |
| `secrets.delete` | `connection`, `generation`, `slot` | `connection`, `generation` |

`value` is a JSON string containing 1 to 16,384 UTF-8 bytes. Its Unicode
text, whitespace and embedded null characters are preserved. Send credential
values only through dedicated secret requests and replies or the designated
native sign-in input. The helper treats slot names as public manifest metadata.
The host selects the namespace, collection and item. Extra request members
are rejected.

| Error code | Meaning |
| --- | --- |
| `capability_denied` | The process lacks the secrets grant |
| `stale_connection` | The request lacks the current approved local connection and generation |
| `invalid_secret_request` | Unregistered slot, out-of-bounds or malformed value, or an unexpected member |
| `secret_missing` | The slot is absent from accessible storage. Delete returns this for an already absent slot |
| `secret_locked` | Access requires unlocking the selected keyring or passphrase vault |
| `secret_denied` | Access was refused or requires an interactive OS prompt |
| `storage_unavailable` | The storage service, collection or usable encrypted session could not be reached |
| `storage_busy` | Storage is in use or a bounded queue, slot store or mutation tracker is full |
| `storage_read_only` | The vault could be read but cannot commit changes |
| `storage_damaged`, `storage_unsupported` | The vault did not validate or its format or KDF is unsupported |
| `canceled`, `timeout`, `extension_unavailable` | The v1 request ended, expired or lost its session |

The host authorizes slot access against the approved fingerprint, manifest
slot declarations and live connection generation. Storage keys use the local
profile, extension ID, connection's originating credential fingerprint,
host-issued connection ID and slot name. Updating rebinds this namespace
atomically with the connection and works with locked and inactive backends. Profile paths
resolve existing directory symlinks even before helper directories exist. The generation
authorizes the live exchange. Reopening the same approved account keeps its
stored credentials across helper and app restarts when a persistent backend
is selected and accessible. Replacing an account creates a distinct binding.
The host records slot and backend identities before admitting writes or
transfers. After retirement commits, it deletes the recorded slots. Startup
indexes existing connections using the installed manifest and retries pending
deletions. A locked or unavailable backend leaves cleanup pending.
Restored portable facts require local approval and a newly established
association.

The host serializes storage operations in admission order, with at most 32
queued or running across extensions and 256 slots in session memory. The
normal per-helper limit and eight-second deadline include time spent queued.
Because the host rejects `secrets.get` while `connections.open` is in flight
and flushes queued connection-scoped requests on its own `connections.open`
reply, an extension that loads credentials via `secrets.get` after
`connections.open` must hold incoming connection-scoped requests for that
connection until `secrets.get` completes. While holding requests, the extension
honours each request's `deadline_ms` and `cancel`; if `secrets.get` fails, it
fails all held requests immediately with the concrete error code (for example
`needs_sign_in` or `storage_unavailable`).
Cancellation, deadline, backend changes, disablement and binding changes
prevent pending work from starting and suppress replies using stale
credentials. A mutation already sent to Secret Service can finish in its
original namespace. If its acknowledgement is lost, the host blocks further
operations on that scoped slot until the keyring service owner changes or
Muzaiten restarts. Other slots remain usable. If 256 distinct slots have
unacknowledged mutations, new mutations return `storage_busy` and unaffected
slots remain readable. The client should read the slot after recovery
before deciding whether to retry.

The default backend uses Secret Service with a libsecret encrypted session.
Helper requests use a running Secret Service and leave unlock prompts to the
desktop. The Extensions dialog offers a passphrase vault and session memory.
Vault creation, unlocking, locking, backend choice and transfer are native
actions. A helper can only access registered slots of its approved live
connection on the selected backend. See [Extensions](../extensions.md).

The vault format fixes Argon2id 1.3 at two passes and 64 MiB for version 1.
A fresh salt is generated on creation, and XChaCha20-Poly1305 authenticates
the header, profile association and encrypted slot data with a fresh random
nonce on each save. The worker validates the file size, header and resource
parameters before buffering the encrypted payload or deriving a key. A profile copy has a different association.
Failed authentication leaves the original file intact. A failed key check
can also indicate damage to the salt or key-check field.

Vault saves reopen and authenticate the current file while holding an
exclusive directory lock. A durable save syncs the replacement file,
publishes it atomically, and syncs the containing directories. A process
interrupted before publication can leave an encrypted temporary file.
Other operations ignore these files. A mutation interrupted after publication
may have committed despite a missing acknowledgement. Read before retrying.

The runtime clears its owned UTF-8 passphrase buffers and decrypted storage
buffers when their last operation finishes. The guarded key is held while the
vault is unlocked. Lock and shutdown invalidate pending vault operations and
drop the runtime's key reference. An extension backend change invalidates
pending extension requests and clears extension memory slots. Host scrobblers
use the shared vault with a separate, native-only namespace and per-destination
backend choices. A worker that already
holds the key releases it on completion. Input, rendering and transport
libraries may hold their own transient copies.

### Native sign-in

The `auth.interaction` grant authorizes the three sign-in methods on protocol
1. The desktop can start sign-in for an approved, ready helper with a current
`connections.open` binding. A scoped `auth.interaction` readiness of
`unavailable` takes precedence over global readiness. The user starts the
flow from **Sign in...** in the Extensions manager. The helper can report
`needs-sign-in` without opening a prompt. The `secrets` capability has a
separate contract.

| Method | Origin | Params beyond `connection` and `generation` | Result |
| --- | --- | --- | --- |
| `auth.begin` | Host | Fresh host `flow` | Echo the connection and generation with the first host-issued `ticket` |
| `auth.interaction` | Helper | Echo `flow`, supply `kind`, `purpose` and the fields below | `ticket`, `expires_in_ms`, and for `loopback-wait`, `redirect_uri` and `state` |
| `auth.answer` | Host | `flow`, `ticket`, `outcome`, and `answer` where specified below | Echo the connection, generation and ticket with `accepted: true`. Optionally include `continue: true` to ask for another prompt |

On `auth.begin`, the helper requests its first interaction in its own request
ID space, receives the ticket, then answers `auth.begin` with that ticket.
This exchange is subject to the normal request deadlines. The user responds
after the first ticket has been acknowledged by the helper. A prompt holds
no outstanding request slot while it waits. The terminal `auth.answer` uses
a fresh request ID. A helper asking for another prompt waits until it has
acknowledged the last outstanding answer with `continue: true`.

`purpose` is required plain text and takes up to 512 UTF-8 bytes. A request can
set a positive `expires_in_ms` of at most 120,000. The host issues the shorter
of that lifetime and the remaining flow lifetime. Each flow lasts up to five
minutes and issues up to sixteen tickets. Up to eight extensions can have
an active flow, one per extension. A flow holds one ticket at a time, plus
an optional browser ticket paired with its loopback ticket.

| Kind | Additional request fields | Successful outcome and answer |
| --- | --- | --- |
| `confirm` | None | `confirmed` |
| `choose` | One to eight `choices` with distinct opaque `id` strings (64 bytes) and plain `label` strings (160 bytes) | `chosen`, `{"id":"offered-id"}` |
| `open-url` | `url`, optionally `callback_ticket` for the pending loopback in this flow | `opened` |
| `loopback-wait` | `path` (128 bytes, slash-separated nonempty segments of ASCII letters, digits, underscore and hyphen) | `callback`, `{"code":"callback-code"}`, or `denied` without details |
| `device-code` | `url`, plain `code` (64 bytes), and required `expires_in_ms` | `opened` |
| `masked-input` | `credential` of `password`, `token` or `one-time-code` | `submitted`, `{"value":"user-input"}` with the exact entered text (1–1,024 UTF-8 bytes) |

URLs are HTTPS, contain a host, exclude user information, and take up to
4,096 bytes. The sheet shows the destination authority. Launch requires
the user to click **Open browser**. `opened` acknowledges handoff to the
desktop launcher. The helper owns the service exchange and device polling. A completed interaction is separate from account
readiness.

A loopback interaction reserves an ephemeral port on literal `127.0.0.1`.
The helper uses the returned `redirect_uri` and host-generated `state` in
the authorization request. It may request `open-url` with that loopback
ticket while the listener is pending. The listener accepts a callback once
the user chooses **Wait for callback** or authorizes the paired browser
launch. It accepts a bounded HTTP GET on the exact path and a single
matching `state` query value. A single nonempty `code` (up to 2,048 bytes)
yields `callback`. A single nonempty `error` without a code yields `denied`.
Other query values stay private to the listener. An invalid callback leaves
the listener available for the intended callback. A valid callback closes
the listener. Receipts contain an empty HTTP response.

A live flow can end with `cancelled`, `timed_out` or
`interaction_unavailable` without an answer payload. Process exit, disable,
reapproval, shutdown, and connection reopen, replacement or removal retire
its tickets and listeners. If the old process is still reachable, the host
can deliver an unavailable outcome scoped to the old connection. The
helper must expire its own tickets even if its process exits or the pipe
closes. An unavailable or unsolicited request receives
`interaction_unavailable`; a request outside the grant receives
`capability_denied`. A mismatched, retired or foreign correlation returns
`stale_interaction`. Malformed parameters return `invalid_interaction` and
extra outstanding requests return `interaction_busy`. The host accepts at
most one terminal outcome per ticket. The public status includes
`sign_in_available` and capability readiness. It carries no tickets,
credentials, device codes or URLs. Keep sign-in payloads off generic
diagnostics, out of portable state and off other protocol surfaces.

### Actions

`actions.invoke` takes `{ "action": "favorites", "input": {} }`. Input JSON
is limited to 16 KiB. The action must be declared in the manifest. It returns:

```json
{"kind":"enqueue","items":[{"item":"track-17","title":"Example","artist":"Example Artist","duration_ms":180000}]}
```

Queue result kinds are `enqueue`, `play-next` and `play-now`, with at most 5000
items. A message result is `{ "kind": "message", "text": "Completed" }`.
Each item requires an opaque `item` of at most 512 UTF-8 bytes and a nonempty
`title`. Optional fields are `artist`, `album_artist`, `album`, `duration_ms`,
`track_number`, `disc_number`, `date`, `codec`, `sample_rate_hz`, `bit_depth`
and `channels`. Queue actions never mirror items into a playlist.

The stable queue identity is `muzaiten-ext:<id>/<percent-encoded item>`. This
identity, rather than a stream URL, is persisted in tracks and queue snapshots.

### Resolution and playback leases

`media.resolve` takes `{ "item": "track-17", "purpose": "play" }`,
`prepare-next`, `revalidate`, or `prefetch`, plus optional `listing` (Core listing ID),
`occurrence` (portable queue occurrence ID), `connection`/`generation` when
scoped, and `policy` (`{"mode":"best"}` or `{"mode":"strict","rendition":{...}}`).
`prepare-next` reserves the immediate successor. `prefetch` requests an
opening that may never play. Its `prefetch_depth` is 0 for the restored current
track at boot and 2 or 3 for deeper queue lookahead. The host serializes
speculative resolves, observes declared intervals and limits, and releases
speculative leases before a new `play` needs capacity. An in-flight resolve reserves its prospective lease until the reply.
A speculative lease reserves transport capacity for its release. Playback
has a reserved transport slot during speculation and cancellation, and
one reader is available for foreground playback. A promoted prepared lease
belongs to playback until its owner releases it.
Under `best`, the helper returns the highest actually available rendition for
that specific track when it can bind the delivery source to a rendition.
Album-advertised quality never substitutes for a track's own entitlement.
A helper may grant a playable source with `rendition.verified: false`.
Under `strict`, the helper returns `rendition_unavailable` if it cannot
establish the requested rendition. The host also refuses an explicitly
unverified grant or one whose actual properties fail the strict requirement.
It releases any allocated lease it can bind to the request.

`rendition.verified` is an optional boolean. A true value asserts that the
reported actual rendition is bound to the delivery source. A false value
marks the rendition as unverified. Absence makes no verification assertion.
Helpers omit unknown properties from `rendition.actual` and `handle.format`,
including codec and bitrate. Either object may be empty. A present
`bitrate_kbps` must be a positive integer. The helper may echo the requested
rendition in `rendition.requested`. Only the actual rendition and format
describe the delivered audio.

```json
{"connection":"00112233445566778899aabbccddeeff","generation":1,"occurrence":"occurrence_...","lease":"lease-1","handle":{"url":"https://example.invalid/ephemeral-stream","expires_at_ms":2000000000000,"delivery_kind":"direct","report_context":{"stream_id":"opaque-correlation"},"format":{"codec":"flac","sample_rate_hz":44100,"bit_depth":16,"channels":2}},"rendition":{"requested":{},"actual":{"codec":"flac","sample_rate_hz":44100,"bit_depth":16,"channels":2}},"artwork":{"ref":"cover-1","sha256":"...","width":600,"height":600},"source_attribution":"Example Label"}
```

Handles are ephemeral. Allowed URLs are HTTPS, HTTP to literal loopback
addresses or `localhost`, and file URLs of regular files inside the
extension's own data, state or cache directory. The `loopback-gateway` delivery kind
uses HTTP to a literal loopback endpoint. The host maps `localhost` to
`127.0.0.1`. The playback source opens that endpoint even if a proxy is
configured. Gateways must accept HTTP/1.1 absolute-form request targets.
Network media handles are progressive streams. The playback source refuses
redirects and adaptive manifests. Expiry is required and
must be a future Unix time in milliseconds; the host refuses a handle that
expires within 30 seconds of resolution. URL text is limited to 16 KiB.
`report_context` is a required non-secret object of at most 4 KiB, which can be
empty; URLs and credential fields are rejected. The host rejects a handle if a report-context field name
or string value contains its wire lease token, regardless of token length.
`handle.stream_mode` is `ranged` or `sequential`; omission means `sequential`.
Sequential handles carry no ranged identity fields and make no byte offset
resumption promise. The original reader stays open, or a fresh resolve and
time seek starts another reader. Ranged handles require `content_length`, an
exact positive integer no greater than 9007199254740991, and exactly one of
`etag` or `representation_id`. `etag` is a strong quoted HTTP entity tag of at
most 256 UTF-8 bytes. `representation_id` is an opaque 1 to 128 character
token of ASCII letters, digits, `.`, `_`, `~` or `-`; the endpoint echoes it in
`X-Muzaiten-Representation-Id`. The endpoint accepts byte `Range` and echoes the handle's validator on the
initial response as well as returning `206`, a matching `Content-Range` start
and exact total, and the same validator on continuation. The host checks the
initial validator and all continuation fields before joining bytes to an
opening. A mismatch refuses the join; playback obtains a fresh source
and seeks by time. Invalid mode or ranged identity refuses the handle with
`invalid_media_handle`.
The host fetches network media handles on a dedicated worker thread into a
bounded in-memory buffer governed by time-based low and high watermarks
derived from handle hints, container bitrate, and decoder progress. Playback
begins as soon as preroll can proceed without waiting to fill the high
watermark, and reading never requests a different rendition or quality. On
`ranged` handles, the host serves seeks within the retained buffer from memory
and opens validated `Range` continuations beyond it; on `sequential` handles,
it never sends `Range`, serves seeks within the retained buffer from memory,
and re-resolves with a time seek when seeking beyond the buffer.
The fetcher records `fetcher-continuation-stalled` when an outstanding
network read stops making progress, including after multiple body reads.
Decoded playback can continue from bytes already in memory.
Native DSD output is local-file-only; extension media use
normal output even when their container is DSD.

For `media.resolve`, `capacity_exhausted` may include an integer
`retry_after_ms` from 1 to 60000 in the error object. `prefetch_declined`
declines speculative work without a hint. Either stops further speculative
requests for that account immediately. Work resumes after a capacity hint
expires or on the next user `play`; without a hint, only `play` clears the
stop. Neither code changes admitted playback. `rendition_unavailable` refuses
quality, `source_unavailable` refuses a source and `lease_unavailable` refuses
lease validation. `media.resolve` also admits `po_token_unavailable`,
`sabr_error`, and `sabr_protection_blocked`. Non-capacity `media.resolve`
errors may include a positive integer `retry_after_ms` hint, which the host
bounds to at most 300000 ms for per-source playback backoff. The host passes
through a closed, secret-free `error.reason` vocabulary for `media.resolve`
errors and `helper_stderr` diagnostics: `below_floor`, `player_declined`,
`upstream_request_failed`, `player_js_missing`, `player_js_unsupported`,
`challenge_solver_unavailable`, `sig_solve_failed`, `n_solve_failed`,
`bad_signature_cipher`, `unexpected_response`, and `local_storage`. Unrecognized
reason strings are discarded. Capability readiness updates for `media.resolve`
immediately trip playback resolution for the affected source when non-ready
(`needs-sign-in`, `degraded`, or `unavailable`) and clear a latched breaker when
readiness returns to `ready`.

With the `lease` grant, `media.resolve` returns a process-scoped opaque `lease`
token. Leases are live-only and never persisted to Core, History, settings,
queue snapshots, or the outbox. Active leases prevent idle helper stop.

- **`lease.check` (host -> helper)** takes `{connection?, generation?, lease, occurrence}`
  and revalidates a prepared lease before advance or an active lease after a long
  pause. A valid reply returns `{connection?, generation?, expires_at_ms}`.
  If a prepared lease lacks a current successful check when the outgoing track
  ends, the host resolves the successor with `purpose: "revalidate"` before
  opening it. A failed check returns `lease_unavailable`.
- **`lease.release` (host -> helper):** `{connection?, generation?, lease, occurrence}` releases a lease on track end, stop, skip, replacement, disable, or shutdown.
- **`lease.invalidated` (helper -> host notification):** `{connection?, generation?, lease?, reason}` invalidates one lease or all active/prepared leases for the connection so stale URLs are never played. Host-originated invalidations also fire on sign-out, connection removal or replacement, quality policy change, and disable.

An occurrence's recorded account must match the active or retained account
before resolution. An account reopen can update the generation for that same
account. Radio seeds, album and artist navigation, and remote playlist writes
using keys from a pinned track require that track's owning account. After a
canceled media request, the helper releases any allocated
lease, or the host sends `lease.release` if it receives a matching success
within the cancellation window. A matching success first read after its deadline
also releases the lease. That release takes the retired request's slot before
the timeout callback runs.

If revocation or a quality change affects a stream waiting for output or
starting playback, the host withdraws the pending transport. The next explicit
play resolves against current lease and quality policy.

The host never persists the handle URL or lease secret, or exposes them in IPC,
MPRIS, notices, track metadata, host logs, or technical information. Raw
GStreamer debug output is outside the host's redaction boundary.

### Playback reports

```json
{"v":1,"type":"event","seq":1042,"name":"playback.session","data":{"session":"uuid","event_seq":3,"kind":"paused","item":"track-17","connection":"00112233445566778899aabbccddeeff","generation":1,"occurrence":"occurrence_...","occurrence_id":"occurrence_...","lease":"f07260d1-c5c8-41fd-a432-4e573d252b89","rendition":{"requested":{},"actual":{"codec":"flac","sample_rate_hz":44100,"bit_depth":16,"channels":2}},"report_context":{"stream_id":"opaque-correlation"},"at_ms":2000000000000,"position_ms":45000,"audible_ms":30000,"accounting_method":"estimated-rendered-progress","recovered":false}}
{"v":1,"type":"ack","seq":1042}
```

A terminal revalidation error ends the playback session. Playing that
occurrence again requires a fresh start and its durable admission.

Opening a service stream requires a current handle for the occurrence, account
and selected rendition. The host checks this before initial open and after an
endpoint wait, released pause or stream recovery. This applies to handles
issued without a `lease` token. An already-open stream can continue while its
replacement resolves. If it must reopen, the host waits for fresh authority
and restores the active session's position during preroll. A seek during
revalidation sets the position for the replacement stream.

The report's `lease` is a host-generated correlation stable for the session.
Lease control uses the helper's separate live token. For reportable playback
the host commits `started` before starting the transport. A service track
restored on launch can open and preroll paused at its saved position. Its
first Play requires durable admission before the transport resumes. The
start event carries zero rendered progress. The host reports only an extension's own media.
Kinds are `started`, `paused`,
`resumed`, `seeked`, `stall_started`, `stall_ended`, `progress` and `ended`
(including `reason: "resolve_failed"` for terminal resolution failures and
`reason: "disabled"` when playback ends due to extension disablement).
A failed resolve retains the queued occurrence's recorded connection. Its
report includes a generation only when that generation is known.

When the host arms a gapless handoff to a service successor before the current
track finishes, it commits and delivers the successor's `started` event at arm
time with `gapless_from` naming the predecessor session ID and
`"prospective": true`. Non-prospective `started` events and all non-`started`
events omit `prospective`. A prospective start carries commit time in `at_ms`,
not audible start time, and zero rendered progress (`audible_ms: 0`,
`position_ms: 0`). It becomes a real playback session when the predecessor
session ends with `reason: "natural"` matching the successor's `gapless_from`
link. If the armed handoff is disarmed before transition, the host cancels the
prospective session by delivering an `ended` event with `reason: "replaced"`
and zero audible time (`audible_ms: 0`, `position_ms: 0`).

The accounting method labels position advances clipped by elapsed time while
Playing. `audible_ms` is a compatibility field for estimated rendered progress;
it excludes seek jumps and spurious gapless transition position resets, and is
not physical audible-output proof. Output-device switches preserve the logical
session and accumulated rendered progress. Completed listens correlate with the
active outbox session in `session_listens` so plays are not double-counted.
Selected History commits each native listen independently of extension
storage. A listen from a durably admitted reporting session carries a private
association for the admitted account. History keeps that association until
the outbox commits it. Recovery uses the selected generation's native
receipt and the original listen ID.

Events are committed to the separate `state/extensions.sqlite` (schema 5) before
delivery. Local storage durability is distinct from extension acceptance and
upstream delivery uncertainty:

- A failed local outbox append or unhealthy outbox blocks admission of new
  reportable service playback with `storage_unavailable` until storage recovers.
  The host retries a queued append, or checks the outbox with a write that
  changes no report, at intervals that grow to 15 seconds.
- Upstream outages or helper crashes never stop active playback; unacknowledged
  rows remain safely in the local outbox for at-least-once idempotent retry.
- Disabling an extension rejects new provider work, cancels queued consumers,
  ends affected provider playback, records final session facts locally, closes
  active leases, stops the helper within a bounded window, and retains pending
  reports without contacting the disabled helper, while unrelated local playback
  continues.
- Normal shutdown runs a bounded permitted drain for already-running ready
  helpers, releases active leases, retains unacknowledged rows, and stops every
  helper. The outbox barrier follows accepted History writes and their session
  correlations, within the shutdown budget.

`ack.seq` is cumulative for that extension's actually delivered sequences.
The host commits only the sequences delivered in the current binding, through
the acknowledged sequence. A binding change retires the delivery window.
Recent acknowledgements from a retired window are ignored.
A sequence delivered only to another extension, an undelivered future sequence
or an unsolicited acknowledgement is rejected. Duplicate acknowledgements for already
committed delivery are harmless while their sequence remains in the bounded
recent-acknowledgement history. Older unsolicited sequences are rejected.
A restart redelivers eligible unacknowledged events to the matching connection
with their original sequence and idempotency key. Open session checkpoints
produce a synthetic `ended` event with `reason: interrupted`, `recovered: true`
and the last persisted progress estimate. Acknowledged or explicitly discarded rows are
eligible for pruning after seven days. Hiding preserves delivery eligibility
and never authorizes pruning. Pending rows without a safe destination
stay held without keeping a helper active. Schema 5 stores the hide and
discard decisions separately from acknowledgement.
Upgrades of `state/extensions.sqlite` through schema 5 run
atomically, verify that every unacknowledged row and payload byte is preserved,
and roll back on any error. Opening a newer unsupported schema leaves the
database and its journal mode untouched.

### Typed library read and command

Helpers with approved optional grants can call host-owned typed library
interfaces over the bidirectional pipe (SQL is never exposed):

- **`library.read` (helper -> host, requires `library.read` grant):** accepts
  `query` (`"sources"`, `"personal"`, or `"queue-occurrences"`), bounded `limit`
  (`1..64`, default `50`), opaque single-use host `cursor`, and connection scope
  when `connections` is granted. Replies carry `{connection?, generation?, revision, items, next}`.
  The cursor belongs to that account, request scope and Core revision. A page
  may have fewer items or be empty with a non-null `next`. The host bounds the
  scanned window, graph expansion and encoded page bytes. Oversized projections
  return `resource_limit`. A broad personal subject lookup can require an
  explicit listing scope. Cancellation and binding retirement remove queued
  reads and interrupt running reads within their work bounds.
  - `sources`: returns accepted sources for listings owned by the calling
    extension and connection (unowned listings fail with `scope_denied`; foreign
    private listings are omitted). Local file `locator` paths are returned only
    when `include_file_locators: true` AND optional-only `library.files` is
    explicitly granted; otherwise `include_file_locators: true` fails with
    `capability_denied`.
  - `personal`: returns current rating and preference for owned listings or
    canonical subjects those listings resolve to (unowned subjects fail with
    `scope_denied`).
  - `queue-occurrences`: returns current queue occurrences owned by the calling
    extension and connection. Account-bound rows without stored account
    metadata require an independently owned listing. Local, foreign and
    ambiguous rows are omitted. An ownership lookup failure fails the page
    before returning items or a continuation.
- **`library.command` (helper -> host, requires `library.command` grant):**
  accepts `{connection?, generation?, operation_id, command, expected_revision, args}`
  and routes through `DomainCoordinator` with `expected_revision` matching Core
  frontier (`stale_revision` on mismatch) and `operation_id` idempotency
  (`replayed: true` on exact replay, `command_conflict` on changed payload).
  - `enqueue`: appends or plays-next up to 200 items/listings, propagating
    non-secret `artwork` references and `source_attribution` onto Core and live
    queue occurrences while rejecting stream URLs and credentials. Committed
    occurrences enter the native queue even when the helper cancels before
    receiving its receipt or paired-store publication fails. A publication
    failure is reported as `storage_unavailable`. An exact replay returns the
    original occurrence IDs and reconciles only rows still in the current
    queue. Replacing the native queue during an enqueue keeps the replacement's
    own rows and order, including when the first acknowledgement arrives late.
  - `propose-link`: attaches private non-secret `evidence` and creates a
    `listing-of` link from an owned listing to a held recording strictly in
    `candidate` state (never auto-accepted).

Disabling with a backlog requires explicit acknowledgement and preserves all
pending reports. Removing an extension's executable or manifest does not remove
its outbox. Status includes backlog count, oldest event timestamp and last
host error. The UI and CLI derive backlog age from that timestamp. Reports
pending for more than 24 hours produce a notice.

### Remote playlists and track feedback

With the optional `playlists.write` grant, the host can list, read, diff-update,
and send like/dislike feedback to service-backed playlists over the pipe. When
`connections` is also granted, requests carry the current `connection` and
`generation`.

- **`playlists.list` (host -> helper):** takes `{connection?, generation?, cursor?}`
  and returns `{playlists: [{id, title, item_count?, editable, revision?}], next}`.
- **`playlists.read` (host -> helper):** takes `{connection?, generation?, playlist_id, cursor?}`
  and returns `{playlist_id, title, revision, editable, items: [{item, occurrence_key, title, artist?, album?, duration_ms?}], next}`.
  Each `occurrence_key` uniquely identifies one playlist entry instance (for example,
  a service's per-entry `setVideoId`) so duplicate tracks can be reordered or deleted
  unambiguously. An optional `added_at_ms` records the membership date.
  A helper can state `complete`, `collection_kind`, `ordering` and
  `available_orderings`. The ordering values are `manual`, `newest-first`,
  `oldest-first` and `top-voted`. Missing ordering is unknown. A playlist
  summary may omit its revision. Read the selected destination to establish
  the revision, membership, editability and ordering before preparing a write.
- **`playlists.apply_diff` (host -> helper):** takes
  `{connection?, generation?, playlist_id?, expected_revision?, confirm_readd?, ops: [...]}` where
  each op is one of:
  - `{"op": "create", "title": "...", "description"?: "...", "items"?: ["..."]}`
  - `{"op": "rename", "title": "..."}`
  - `{"op": "add", "item": "...", "after_occurrence_key"?: "..."}`
  - `{"op": "move_before", "occurrence_key": "...", "before_occurrence_key"?: "..."}`
  - `{"op": "remove", "occurrence_key": "...", "item"?: "..."}`
  - `{"op": "set_ordering", "ordering": "manual"}`

  A request that reconstructs a newest-first prefix by removing and
  re-adding existing occurrences requires a separate date-loss confirmation.
  The host sends `confirm_readd: true` only for that reviewed operation.
  Ordering conversion is a separate request. Read the new sequence and
  prepare a fresh review before moving any entries. For an uncertain write,
  reconcile the observed result before proposing another operation.
  When `expected_revision` is supplied and differs from the remote playlist,
  the helper must refuse the write with error code `revision_conflict` without
  mutating the remote playlist. On success it returns
  `{playlist_id, revision, occurrence_keys: [{item, occurrence_key}]}`.
- **`track.feedback` (host -> helper):** takes
  `{connection?, generation?, item, feedback: "like" | "dislike" | "clear"}` and
  returns `{item, feedback}`.

### Extension radio and live tuner chips

With the optional `radio` grant, the host can seed service-backed radio queues
from service items, playlists, artists, mixes, or local track metadata, paginate
continuations, and live-retune upcoming tracks through provider-supplied tuner chips.
For a connected extension, a radio session belongs to the account that started
it. The host closes the session in the queue interface when the active account changes.

- **`radio.start` (host -> helper):** takes
  `{connection?, generation?, seed: {kind, id?, track?}, chip?}` where `kind` is
  `item`, `playlist`, `artist`, `mix`, or `track` (with `{title, artist?, album?, duration_ms?, isrc?}`).
  Returns `{session_id, title, tracks: [...], chips: [{id, label, active}], next_cursor}`.
- **`radio.next` (host -> helper):** takes `{connection?, generation?, session_id, cursor}`
  and returns `{session_id, tracks: [...], next_cursor}`.
- **`radio.tune` (host -> helper):** takes `{connection?, generation?, session_id, chip}`
  and returns `{session_id, title?, tracks: [...], chips: [{id, label, active}], next_cursor}`.

### Declared settings

An extension may declare static, extension-global preferences in an optional
`settings` array in its `*.extension.json` manifest. Declarations are validated
at discovery and covered by the manifest approval fingerprint. Manifests that
omit `settings` remain unchanged and receive no `settings` field in the host
`hello` frame.

Each entry in `settings` is an object with `key`, `type`, `label`, optional
`description` and mandatory `default`. Additional fields depend on the type.

- A `bool` requires a boolean `default`.
- A `choice` requires an `options` array of 1 to 24 objects `{id, label}` with unique option
  identifiers matching `[A-Za-z0-9][A-Za-z0-9._-]{0,63}` (at most 64 bytes) and
  non-empty single-line labels (at most 80 UTF-8 bytes). The `default` must match a
  declared option `id`.
- An `int` declares signed 32-bit integer `min` and `max` (`min <= max`), optional positive
  integer `step` (default `1`), and integer `default` within `[min, max]` aligned
  to `(default - min) % step == 0`.
- A `text` field takes an optional integer `max_length` from 1 to 256 (default `256`) and
  a single-line plain-text `default` of at most `max_length` UTF-8 bytes without
  NUL or control characters.

| Limit | Value |
| --- | --- |
| Declared settings per extension | At most 24 |
| Setting `key` | 1 to 48 ASCII characters (`[A-Za-z0-9_-]`), unique per extension |
| `label` / choice option `label` | Non-empty single-line plain text, at most 80 UTF-8 bytes |
| `description` | Optional single-line plain text, at most 240 UTF-8 bytes |
| `choice` options | 1 to 24 entries with option `id` at most 64 bytes |
| `text` value | Single-line plain text, at most `max_length` (ceiling 256) UTF-8 bytes |

Unknown fields, cross-type fields, duplicate keys or option IDs, out-of-bounds
values, unsupported types, and credential- or secret-named keys are rejected at
manifest validation. Credentials belong strictly in `secret_slots` under the
`secrets` capability. Extension settings are isolated from host-owned settings
(queue, library, scan, artwork, audio, and scrobbler policy) and never control
host behavior.

The host persists each extension's overrides atomically in its own host-owned
state file (`extension-settings/<id>.json` under the profile's state directory).
Settings can be inspected, modified, and reset offline, including while the
extension is disabled, without starting the helper. On read and after extension
upgrades, missing, removed, corrupt, or out-of-bounds stored values fall back
safely to the current manifest's defaults.

When launching a helper whose manifest declares settings, the host includes the
validated effective values in the startup `hello` message as `"settings": { ... }`.
Changes made while a helper is running are persisted for the next session
without killing the helper or invalidating active queues. Callers observe
`restart_required: true` until the helper restarts or effective values match
the running session's delivered values again.

## IPC and command line

The runtime handles these commands, with arguments in an `args` object:

| Command | Arguments | Result |
| --- | --- | --- |
| `extensions-list` | none | `extensions`, `storage_ready`, `storage_error`, `secret_storage` |
| `extensions-status` | optional `id` | same, filtered by id, with release trust, source, available version and hold |
| `extensions-online-checks` | boolean `enabled` | saves the online-check preference |
| `extensions-check-updates` | optional `id` | checks eligible managed releases and returns status |
| `extensions-install` | absolute `archive`, optional `signature`, `confirm_key`, `confirm_unsigned`, `adopt_local`, `allow_offline_activation` | verifies and installs a local archive |
| `extensions-install-update` | `id`, optional `confirm_key`, `allow_offline_activation` | downloads and installs a managed release |
| `extensions-auto-update` | `id`, boolean `enabled` | sets automatic signed updates for this extension |
| `extensions-log` | `id` | `id` and redacted diagnostic `lines` |
| `extensions-enable` | `id`, optional `grants` array | `accepted: true` after approval is accepted |
| `extensions-update` | `id`, optional `grants` array | `accepted: true` after the update preserves the account |
| `extensions-reports` | `id`, `target` from `report_groups`, `action` (`hide`, `retry` or `discard`), `confirmed: true` for discard | rechecks the selected report group and connection |
| `extensions-disable` | `id`, optional `acknowledge_backlog: true` | retains the backlog |
| `extensions-connect` | `id` | starts the approved helper to open a connection |
| `extensions-remove-connection` | `id`, `connection`, `generation` | accepts retirement of the current association |
| `extensions-invoke` | `id`, `action`, `input` object | `accepted: true`, `request` |
| `extension-settings-get` | `extension_id` (IPC v2, administrative tier) | `extension_id`, `settings` schema array, effective `values` object, `restart_required` boolean |
| `extension-settings-set` | `extension_id` plus either `values` object or `reset: true` (IPC v2, administrative tier) | `extension_id`, `settings` schema array, effective `values` object, `restart_required` boolean. Publishes an `extensions` domain event with `changed_keys: ["settings"]` |

`trust` is `first-party` or `third-party` when the installer verified the
release signature, and `Unverified` otherwise. `extensions-status` also
compares managed files with the installed release and returns `Unverified`
when they differ. `source` is `managed` or `local`, and
`publisher_fingerprint` is the verified primary key fingerprint of a managed
release. The manifest cannot set these fields. `publisher`, `name` and
`version` are declared by the extension and carry no verification. Clients
derive signed state from `trust` alone and treat a missing or unrecognized
value as unverified.

Status returns `capabilities` (required declarations), `optional_capabilities`,
`available_optional` and `granted` separately. The `readiness` array
contains capability snapshots. An account error from the active helper
changes the extension state to `needs-sign-in` and exposes the error code in
`last_error`. A pending update exposes `update_available`, `approved_version`,
`version` and `capabilities_changed` (null for an unknown comparison).
`credential_cleanup_pending` counts remaining slot/backend identities and
`credential_cleanup_unindexed` counts retired connections whose historical
manifest slot list is unknown. Available slot names are checked once. Newly
discovered names can resolve more opaque historical keys.
`credential_cleanup_error` gives the latest cleanup failure. The `connections` array contains opaque IDs,
generations, connected and retired flags, optional `account_label`,
`account_handle`, and `account_avatar` descriptor (when the live connection has
an account avatar), and work snapshots. Status omits
helper account references. Connection and action commands acknowledge
submission. Status reports the resulting connection state. The runtime applies
successful action results to the queue and surfaces failures as notices.

`secret_storage` describes the profile-wide backend and last observed health.
`backend` is `keyring`, `session-memory` or `passphrase`. `persistent`
describes the backend type. `state` is `unchecked`, `ready`, `locked`,
`denied`, `unavailable`, `read-only`, `damaged`, `unsupported`,
`authentication-failed` or `wrong-profile`.
These fields carry no credential, slot name or account value.

```sh
muzaiten extensions list
muzaiten --json extensions status example.fixture
muzaiten extensions enable example.fixture --grant connections --grant work.status
muzaiten extensions connect example.fixture
muzaiten extensions invoke example.fixture favorites '{"text":"example"}'
muzaiten extensions disable example.fixture --acknowledge-backlog
```

Enabling is authorization to run the fingerprinted local program without a
sandbox. A GUI must present that fact when requesting enablement. A GUI disable
confirmation must show the backlog and pass `acknowledge_backlog` only after
an explicit user acknowledgement.

## Offline fixture

`tests/fixtures/extension_fixture.py` is an executable offline extension. A test
manifest points its executable to that file and declares the sample capabilities
and an action. Its `--id` and `--version` arguments must match the manifest.
Its `--fault` argument supports `hello-timeout`, `bad-version`, `bad-json`,
`bad-utf8`, `oversize-line`, `unknown-reply-id`, `duplicate-reply`, `never-reply`,
`late-cancel`, `slow-cancel`, `crash-on-resolve`, `secret-url`, `no-ack`,
`ack-ahead`, `foreign-ack-on-action`, `crash-before-ack`, `inbox-read-only`,
`unknown-upstream` and `hang-on-shutdown`, plus `hold-first-page` and
`expire-before-handoff` when service capabilities are granted. Fault selection is a manifest argument;
arbitrary fixture environment variables are not passed through the host.
The fixture durably accepts reports in its own SQLite store before sending ack.

`tests/fixtures/extension_session_fixture.py` drives the native host's directional
requests, connection lifecycle, readiness and work scheduling with synthetic
references and a local subprocess.

`tests/fixtures/extension_preferences_fixture.py` and
`tests/fixtures/extension_preferences_sample.extension.json` provide a synthetic
offline helper and sample manifest declaring all four setting types (`bool`,
`choice`, `int`, `text`) for verifying startup `hello.settings` delivery,
offline inspection/reset, and `restart_required` behavior.

## Publishing

Package one manifest named `<id>.extension.json` and the regular files it
uses in a source directory. Its executable must name a file within that
directory by its plain relative path, such as `extension` or `bin/helper`, without
`./`. Build one uncompressed POSIX USTAR archive per architecture. Use
the machine name reported by `uname -m`. Build a signed publisher release with the packaging tool.

```sh
tools/extension-release package/ dist/ --minimum-muzaiten 2026.12.1 \
    --trust third-party --fingerprint FINGERPRINT --public-key publisher.gpg
```

The tool writes the archive and metadata, then prints the detached signing
command. Publish the archive, metadata and signature together as GitHub Release
assets named `<id>-<architecture>.tar`, `.tar.json` and `.tar.json.sig`.
Use `--trust unsigned` for a local unverified package. Version fields contain
one to four dot-separated nonnegative integers. Each component has at most
nine digits and only zero itself has a leading zero.

The metadata is a UTF-8 JSON object. Sign its exact bytes. It declares
`format: "muzaiten-release/1"`, `id`, `version`, `architecture`,
`minimum_muzaiten`, `published` (ISO 8601 with a timezone), `sha256` (the
archive digest), `files` (relative path to lowercase SHA-256), and `trust`
(`first-party`, `third-party` or `unsigned`). Signed releases include the
full uppercase primary `fingerprint`. Third-party releases carry `public_key`,
a base64-encoded binary OpenPGP certificate. The verifier invokes `gpgv`
in a private temporary home with only the selected certificate.

The archive limit is 64 MiB, each file is at most 32 MiB, and up to 256
regular files are accepted. Metadata is limited to 256 KiB and a detached
signature or binary certificate to 32 KiB. Paths are relative ASCII names
up to 220 characters long. Components start with an alphanumeric character
or underscore and contain only letters, digits, underscore, period, plus,
or hyphen. Directories are implicit. Link, device, compressed and extended
header entries are refused. Every file digest is checked before extraction.
Installed files are private to the profile owner. The declared helper receives
execute permission.

A download may take ten minutes in total and fails when the server sends
nothing for 12 seconds. Update checks and local installs have one minute.

The first-party public key slot is `FIRST_PARTY_KEY` (base64 binary
certificate) and `FIRST_PARTY_FINGERPRINT` in
`src/extensions/release_worker.py`, embedded in the runtime. Both must
be set for first-party installs. `FIRST_PARTY_KEY` is reserved for clean
open-protocol or explicitly authorized extensions. Independent third-party
extensions use pinned publisher keys (`--confirm-key`) or local installs with
full feature parity. To rotate a publisher key, the current key
signs the exact binary export of its successor. Pass that detached signature
to the packager with `--rotation-signature FILE` along with the new certificate
and fingerprint. The new key signs the metadata. A manual install requires
explicit confirmation of the successor fingerprint. A new compiled first-party
key can also ship with a Muzaiten release.

## Native action declarations

Use an `action` component with `action`, `label`, and an optional
`subject: {"row": N}` referring to a checked item on the same page.
A detail uses row zero. `enqueue`, `play-next`, `play-now`, `rate`, and
`prefer` require a subject. `rate` takes a `value` from 0 to 100 or JSON
null to clear. `prefer` takes `like`, `dislike`, or `clear` as its value.
`open-destination` takes a destination `id`. `search` takes a `query`.

`invoke` takes the `id` of a manifest action with a `catalogue`
declaration. The declaration fixes the `outcome` to `message`, `enqueue`,
`play-next`, or `play-now`. An optional `fields` array declares up to eight
plain-text inputs with `id`, `label` and `kind: "text"`. Each input is
single-line and limited to 1024 UTF-8 bytes. Secret fields are refused.
A queue outcome requires a subject.

A native `actions.invoke` request carries `action`, `connection`,
`generation`, `route_serial`, optional `subject`, `input`, and `outcome`.
Echo the `connection` and `generation` at the top level. Return a `kind`
equal to the declared outcome and a `binding` object echoing the action,
route serial and subject from the request. A message outcome also returns `text`. A queue outcome
uses the already checked subject, or 1 to 5,000 `items` in its place. With `items`, an optional
`next` holds a continuation token of up to 512 bytes, or null when nothing follows. Invocation through the Extensions menu
or `muzaiten extensions invoke` uses the v1 action contract.

## Accounts and service lifecycle

Both calls use the `connections` grant. Send `accounts.list` with an empty
object. The result contains `accounts` entries with `id`, `label`, `handle`,
`active`, `is_brand` and optional `avatar`. Each usable entry has an ID or
label. The top-level `active_avatar` takes precedence over the active row.
Send `accounts.switch` with `account_id` and optional `label` and `handle`.
The result can supply `account_label`, `account_handle` and `account_avatar`.
The host checks an echoed connection against the live binding before
updating its display. The extension owner token is reserved.

An extension publishes capability-specific `status` notifications with a state of `ready`, `needs-sign-in`, `degraded` or `unavailable`. Include the connection and its generation when the condition is account-specific. A host-owned reason code distinguishes a storage refusal from an upstream outage. Both leave the queue and existing durable obligations intact.

| Grant | Message | Lifetime and effect |
| --- | --- | --- |
| `connections` | Helper requests `connections.open` with an opaque helper account reference and display name | The host resolves the private association within this installation and the approved extension, returning its connection and generation. Explicit removal retires the association. Reconnecting invalidates generation-scoped approvals. Replacing an account produces a fresh connection. |
| `work.status` | Helper notifies `work.status` with connection, generation, active count, pending count and optional next-wake time | Active work keeps the process alive within its operation deadline. Queued work with a future wake may let it exit. The host durably schedules that wake when enabled. Disabling retains the backlog and suppresses wakes. |
| `secrets` | Helper requests `secrets.get`, `secrets.put` or `secrets.delete` with connection, generation and a slot name | The approved extension fingerprint and exact connection identify the namespace. The host distinguishes missing, locked, denied and unavailable. Secret values may travel only in the dedicated interaction or secret message and are excluded from logs, captures, status and exports. |

The OS keyring is the default. The Extensions dialog also offers a
profile-bound passphrase vault and in-session memory. Credential storage
selection and transfer are separate native actions. A transfer reads back each
destination slot before it can remove an unchanged source copy. Secret Service
offers no conditional removal, so keyring sources are retained. Sign-in and
approval belong to the local installation. Portable connection facts can
preserve their identity through restore. Reassociating them with an account
requires a new user grant.

The host sends a `connection.retired` notification naming the retired connection and generation. Its cursors, tickets, leases and pending requests become stale immediately. Binding a replacement account requires a fresh `connections.open`. Durable owed work keeps the original account context. On restart, `work.status` may report a positive `pending` count even after every local event was acknowledged. Its `unknown` count is the subset awaiting evidence of an upstream result. Neither count authorizes an attempt against a different account.

### Catalogue identity and replay

Each ordered credit supplies the source's displayed name, optional join text, and an artist reference. On the wire the artist reference is a scoped service object, for example `{"service":"example","item":"artist","key":"b"}`. The host resolves it to the held artist ID before emitting the portable credit. A name alone never authorizes that resolution. Two distinct artists called “North” remain distinct; a repeated artist key identifies the same source artist on subsequent pages. If a qualified mapping is ambiguous, retain the stated source credit and present the unresolved match. Never attach the first artist returned by a name lookup. For an account-scoped key the connection participates in lookup. Import the page's admissible facts atomically before publishing a persistent catalogue result.

The read worker removes canceled queued work and holds its running slot until
work exits. An ownership lookup error fails the page before a continuation can
advance. An enqueue may affect the native queue even when publication of its
receipt fails. A replay reconciles current occurrences and preserves native
removals and ordering.

Run `python3 tests/extension_service_exchange.py` for the offline request,
prompt, paging and cancellation exchange. The native `test_extension_host`
case `catalogueRoutePreventsIdleStop` exercises route lifetime.
