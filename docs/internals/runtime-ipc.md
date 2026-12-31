# Runtime IPC v2

`muzaiten-umber` communicates with `muzaiten-runtime` over newline-delimited JSON messages on the profile's `AF_UNIX` socket using protocol version `2` (with 2 MiB outbound/reply buffer caps and at most 256 connected clients; a further one receives a single `too-many-clients` error and is closed). `muzaiten-runtime` links the headless native-codec `muzaiten_artwork` library (`libpng`, `libjpeg-turbo`, built-in BMP, and optional `libwebp`, `libjxl`, `libtiff-4`, `giflib`) and hosts `LibraryReader`, a resident `SearchWorker`, and `ArtworkCache` directly on the runtime side with no `Qt6::Gui` or `Qt6::Widgets` dependency.

On handshake, `hello` and `runtime-info` advertise `protocol_version: 2` and `v2_capabilities`:

`library`, `search`, `artwork`, `artwork-sync`, `playlists`, `files`, `history`,
`history-local-scrobbles`, `scrobble`, `scrobble-threshold`, `ratings`,
`extensions-catalogue`, `extensions-signin`, `extensions-vault`,
`extensions-settings`, `radio`, `timebase`, `playback-spectrum`, `audio-profile`,
`curation`, `analysis`, `semantic-search`, `recovery`, `debug-telemetry`.

The default subscription covers `queue`, `playback`, `milestones`, `prompts`
and `telemetry`. Other domains available through `subscribe` include
`library`, `search`, `artwork`, `playlists`, `scrobble`, `extensions` and `radio`.

### Protocol highlights

- **Request-ID multiplexed IPC:** requests carry an opt-in `request_id` (advertised via `multiplexed_requests` on `hello`/`runtime-info`) so replies correlate out-of-order without head-of-line blocking behind slow reader, artwork (up to 32 concurrent in-flight requests), or extension queries while preserving FIFO ordering when `request_id` is omitted.
- **Authoritative live track-advance sync:** `status` and `playback` deltas carry current track metadata from `PlayerCore::currentTrack()`, firing on track change, metadata update, and duration change with generation-guarded current artwork updates and a monotonic `timebase` snapshot (`PlayerCore` anchor position, timestamp, and playback rate) for 60 fps seek-bar interpolation without polling.
- **Uncapped list queries and viewport-sliced queue:** runtime list RPCs accept `limit: 0` for unbounded reads while `queue` and `queue-slice` support `offset`, `limit`, and `around_current`; `status` exposes `dynamic_queue_has_more`/`loading`/`generated` and `active_jobs`, and `trackToJson` includes `duration_ms`, top-level `occurrence_id`, audio format fields, ratings, flags, artwork keys, and extension metadata sparsely.
- Queue edits use `expected_queue_revision`. Removal and move requests
  identify every selected occurrence. Insert and move requests specify
  `before_start` or an `after_occurrence` anchor. For queues over 512 items,
  the desktop can fetch missing rows or anchors across up to 64 windows
  within five seconds. A change in connection, Queue revision or runtime
  incarnation invalidates the whole edit.
- Active-track status, track details and queue rows can carry `entity_links.artist` and `entity_links.album`. Pass the published object as `target` to `extension-catalogue-detail` with the track's `occurrence_id` and `field` (`artist` or `album`). The reply opens a route at the detail result. `extension-radio-start` takes `occurrence_id` and the row's `extension_radio` target, switches the queue to the seed row immediately, and replies with `pending: true` and `request_id` while `status.queue_radio_start` (and `dynamic_queue` events) tracks pending or failed state (`null` when idle). `queue-radio-cancel` (optional `id`) cancels an in-flight start and restores the previous queue when unedited. Both start commands validate the target against the current extension connection.
- **Core playlist writes** accept an ordered array of library file paths in
  `paths` for `playlist-create` and `playlist-add-items`. Every occurrence
  gets a separate ID, including repeated files. An invalid, unavailable or
  ambiguous file rejects the entire edit. Omit `paths` or supply an empty
  array to create an empty playlist. Playlist undo and redo belong to the
  actor that submitted the edit.
- **Album playlist writes** use the same two commands when `library-albums`
  advertises `playlist_editions`. Supply `albums` in the intended order using
  exact `selection_key` values and a parallel `album_artists` array from those
  rows. Legacy libraries group each title by album artist. Include
  `store_generation`, the album page's `revision` as `library_revision` and,
  for append, the selected playlist's IDs and the playlist list's `revision`
  as `playlists_revision`. Leave out `paths` and `tracks`. The matching reply
  confirms the playlist and the number of tracks added.
- **Resident library search:** `search-query` runs against the runtime's resident search index (supporting libraries of 98k+ tracks) and returns paged hits, UTF-8 byte highlight spans (`title`, `artist`, `album`, `path`), narrowing-cache state, and `timing_us` telemetry. A query sent while an earlier one is still being prepared may be answered first, so match replies by request id or `query_id`.
- **Artwork delivery** uses `artwork-resolve` for one request and
  `artwork-sync` for an ordered set of visible and anticipated items.
  Warm results can arrive in the reply. Later results use client-specific
  `artwork-ready` events. The runtime prioritizes the playing track and
  preserves demand order within a priority. The request key identifies the
  consumer. An optional generation distinguishes successive requests.
  The local delivery path names a content-addressed JPEG or PNG under
  `artwork-v2/`. Clients without shared storage can request
  `delivery=base64` from `artwork-resolve`. A forced check revalidates
  the source. A temporary failure permits retry.
- **Cache cleanup** reports local completion through `cleared`.
  `extension_requests_sent`, `extension_requests_deferred` and
  `extension_requests_unavailable` count extension cleanup requests.
  Sending a request does not establish that the extension has finished.
  See [artwork storage](../data-safety.md#artwork-cache).

- **Saved playlist artwork** uses the observed revision. The
  `observed-playlists` export action accepts the default `private` profile or
  `sharing`. Every share excludes private image evidence. Public assertions
  requiring personal origin information are omitted unless the sharing
  request includes `include_personal=true`. The `coverage` counts distinguish
  matched, unbound, ambiguous, pending and excluded occurrences. Large
  exports require a new file path and the exact revision. Export reads
  held evidence without asking a provider to fetch images.

An Umber instance keeps its IPC identity through socket reconnects and allocates
increasing command IDs when issuing transport and queue actions. Cover artwork
stays visible during background revalidation and while a replacement decodes.
An explicit cache clear removes the materialized files and requests fresh covers
for the visible items.

- **Command IDs** let a client send a command again when it missed the answer.
  A write that carries a `command_id` runs once for its `actor_id` and store
  generation. A repeat with the same arguments receives the first answer with
  `deduplicated: true`, also on another connection. A repeat that arrives while
  the command is still running waits for it. Other arguments under the same ID
  are refused with `idempotency-conflict`. The runtime remembers the last 256
  answers of an actor for 60 seconds and refuses older IDs with `expired`.
  Reads and commands that carry secrets are never remembered. A command that
  failed because its client left is not remembered either, so the repeat runs.
  An answer that is lost inside the runtime ends its waiting repeats with
  `command-unanswered`.
- **Restarts** forget all command IDs. Send the `incarnation` from `hello` with
  each write. It differs in every run, so a repeat after a restart is refused
  with `resync-required`. Read the current state before sending it as a new
  command. Without `incarnation` it runs again.
- **Bounded playlist paging** keeps `playlists-list` and `playlist-tracks`
  replies inside the runtime's IPC outbound and ready-reply byte limits
  (4 MiB by default) even when playlists and items carry full 64 KiB comments
  or heavily JSON-escaped text. Both commands accept optional `offset`
  (default `0`) and `limit` (`playlists-list` defaults to `0`, meaning
  unbounded by item count. `playlist-tracks` defaults to `500`, with `0`
  requesting all remaining items). The runtime measures the actual compact
  UTF-8 JSON response bytes (including JSON escapes, framing, `request_id`,
  and playlist metadata) and ends a page before exceeding its per-reply byte
  budget (half of the active IPC cap minus framing margin), while always
  admitting at least one entry when entries remain at `offset`. Both replies
  return `revision`, `total_count`, `offset`, `limit`, and `has_more`.
  `playlist-tracks` also includes `playlist` and the full-playlist
  `playlist_basis` on every page. When `has_more` is true, continue from
  `offset` plus the returned array length while checking that `revision`,
  `total_count`, and (for `playlist-tracks`) `playlist_basis` stay constant,
  restarting from `offset: 0` if a concurrent edit changes them. Umber
  automatically follows `has_more` across pages for `playlists-list` and
  unbounded (`limit: 0`) `playlist-tracks` reads, staging entries until the
  final page completes without exposing partial playlists or losing comment
  bytes.
- **Playlist moves and insertions** use a complete `playlist-tracks` read
  (single-page or assembled across all pages with a matching `revision` and
  `playlist_basis`). Send its `playlist_basis` and its `revision` as
  `expected_playlist_revision`, with `store_generation` from the connection.
  `playlist-move-items` accepts the complete new order as `occurrence_ids` for
  Core or `item_ids` for a legacy library. `playlist-insert-items` takes
  ordered `paths` and one `after_occurrence_id` or `after_item_id`. An
  explicit null anchor is valid only for an empty playlist. Repeated files
  acquire distinct IDs. Older clients can use `playlist-reorder-items` and
  `playlist-add-items` without these preconditions. The runtime checks any
  supplied expected revision.

### IPC v2 command families

| Domain | Commands |
|--------|----------|
| Library | `library-artists`, `library-albums`, `library-tracks`, `library-track-details`, `library-roots-list`, `library-scan-start`, `library-scan-status`, `library-scan-cancel` |
| Search | `search-query`, `search`, `search-status`, `search-rebuild` |
| Artwork | `artwork-resolve`, `artwork-sync`, `artwork-cache-status`, `artwork-cache-set-budget`, `artwork-cache-clear` |
| Queue & transport extras | `queue-play-next`, `queue-deduplicate`, `queue-collapse-play-next`, `queue-set-autoplay`, `queue-set-autoplay-source`, `queue-set-live-mirror`, `queue-load-more`, `queue-playlist-diff`, `queue-playlist-sync`, `stop-after-set`, `shuffle-percent` (alongside v1 transport, `queue`, `queue-slice`, `repeat`, `shuffle`, `undo`/`redo`) |
| Playlists & queue snapshots | `playlists-list`, `playlist-tracks`, `playlist-create`, `playlist-rename`, `playlist-delete`, `playlist-edit-comment`, `playlist-add-items`, `playlist-remove-items`, `playlist-reorder-items`, `playlist-move-items`, `playlist-insert-items`, `playlist-play`, `playlist-enqueue`, `queue-snapshots-list`, `queue-snapshot-tracks`, `queue-snapshot-restore`, `queue-snapshot-save-as`, `queue-snapshots-remove` |
| Files | `files-roots`, `files-list`, `files-import-directory` |
| History & scrobblers | `history-list`, `history-stats`, `history-scrobble-selected`, `history-forget-behavior`, `scrobblers-status`, `scrobblers-set-offline`, `scrobblers-set-threshold`, `scrobbler-add`, `scrobbler-credentials-set`, `scrobbler-credential-action`, `scrobbler-remove`, `scrobbler-retry-pending`, `scrobbler-clear-backlog` |
| Legacy settings export | `ui-legacy-settings-export` (read-only snapshot of Qt `state.sqlite` keybind and view settings for one-time client migration) |
| Ratings & track flags | `rate-album`, `track-flags-get`, `track-flags-set` (alongside `rate` and track preferences) |
| Extensions catalogue, sign-in, vault & preferences | `extension-catalogue-open`, `extension-catalogue-browse`, `extension-catalogue-search`, `extension-catalogue-detail`, `extension-catalogue-close`, `extension-catalogue-action`, `extension-catalogue-direct-action`, `extension-accounts-list`, `extension-account-switch`, `extension-signin-begin`, `extension-signin-view`, `extension-signin-answer`, `extension-signin-launch`, `extension-signin-cancel`, `extension-vault-status`, `extension-vault-select-backend`, `extension-vault-open`, `extension-vault-lock`, `extension-settings-get`, `extension-settings-set` |
| Radio | `extension-radio-start`, `queue-radio-cancel`, `radio-status`, `radio-toggle`, `radio-refresh`, `radio-config-set` |

`files-list` lists one directory, from the catalogue (`mode: "library"`) or
from disk (`mode: "system"`). With `page_entries: true`, directories, other
files and tracks share one cursor of at most 500 rows, and the reply carries
a `listing_key` that covers every row and its order, apart from the radio
marks `is_radio_pick` and `is_generated`.

- Send `basis` with the `listing_key` of an earlier page to read further pages
  from the same snapshot. When the runtime lacks it, the reply comes
  from a fresh read with the current `listing_key`. Restart if the key differs.
- Offset 0 without `basis` always reads the directory. Add `if_key` with a
  known `listing_key` to receive only `mode`, `directory`, `listing_key` and
  `unchanged: true` when nothing changed.
- Each track has `in_library`, omitted when the catalogue cannot be read, and
  `file_size` in bytes when it is known.
- A file whose size or modification time differs from its last scan keeps
  `in_library` but shows no recorded tags until the next scan.
- `offline: true` means the directory could not be read from disk and the rows
  come from the catalogue. Without catalogue rows the request fails with code
  `not-found` or `unreadable`. A disk that gives no answer in 10 seconds counts
  as unreadable.
- Entry pages add `track_count` and `representative_path` to a directory when
  the catalogue can count the tracks beneath it.
- The entry page at offset 0 has a `summary` of the audio files directly in the
  directory: `track_count`, `dir_count`, `other_count`, `duration_ms`,
  `size_bytes`, `in_library_count`, `representative_path` and `average_rating`
  (0 to 100). It includes `title` (the album), `artist`, `year`, `codec`,
  `sample_rate_hz` and `bit_depth` only when every file agrees.

`history-list` returns each play's `locally_recorded` flag, time, track
and deliveries. With `delivery_scope_only: true`, destination IDs limit the
delivery details on each row. The page includes unowed listens. By default,
destination IDs filter the listens themselves to those owed to any named
destination.

Use the `history-local-scrobbles` capability for **Scrobble selected**.
Send `history-scrobble-selected` with the current `store_generation`,
`destination_ids` or one `destination_id`, and exactly one list of listens.
Use positive numeric `ids` for legacy History and public `listen_ids` for a
selected generation. Keep the generation from the read. A stale generation,
unknown or imported listen, disabled or missing destination, or storage
failure rejects the whole request. The runtime resolves original times and
track snapshots from History. Caller-supplied metadata is ignored. A request
can contain up to 5,000 listens and 50,000 listen-destination pairs. Split
larger selections into separate requests. The reply echoes the distinct
`destinations` and reports newly queued pairs in `marked`. A zero count
means no new deliveries. Upload completion is separate.

`scrobbler-clear-backlog` takes a nonempty `destination_ids` array or a
single `id`. Repeated IDs count once. Umber sets `require_configured` to true
so a missing or retiring destination invalidates the entire operation. Omitting
this flag allows maintenance clients to clear orphaned deliveries. Success
returns the distinct `destinations` in request order and a nonnegative `cleared`
count. Read `scrobblers-status` for current per-server counts.

`scrobbler-retry-pending` accepts the same explicit array or singleton. An
empty scope, an unknown or retiring destination, Offline mode, or a selection
with no enabled server fails before dispatch. The response echoes the distinct
`destinations` and lists `enabled_destinations` separately. `retried: true`
acknowledges a retry request. Each worker checks its credentials and any
upload in progress. A `scrobble` event with the `backlog` key signals a change
in delivery state. Read `scrobblers-status` for updated counts.

`scrobbler-add` and `scrobbler-credentials-set` accept `backend` (`keyring`,
`passphrase` or `memory`) with a `token`. The named storage receives the token
or the request fails. It never changes the shared default that
`extension-vault-select-backend` sets. Without `backend`, an existing sign-in
stays in its storage, and a first sign-in uses the shared default with a
fallback to an unlocked vault or session memory. Success returns `token_set`
and the `storage_backend` in use. When `scrobbler-add` creates the destination
but cannot save its token, the error carries the new `id`.
`scrobbler-lastfm-auth-begin` accepts the same `backend`.

A `scrobbler-credentials-set` with a `token` applies all of it or nothing. The
`endpoint`, `name` and `username` take effect in the transaction that switches
to the new sign-in, and an error leaves them as they were. With `clear_token`
they change once the old sign-in is gone. For `lastfm` the command refuses a
`token`, and `clear_token` together with other fields.

Both commands refuse a new or changed `http` address with
`unencrypted-confirmation-required` before anything is stored. The error names
the reason and `endpoint` holds the normalized address. Repeat the request with
`allow_unencrypted: true` once the user has agreed. `https`, `localhost`,
`127.0.0.0/8` in four decimal parts and `::1` need no confirmation. A stored
address keeps working. `scrobblers-status` sets `unencrypted` on every
destination whose address would need one. Scrobbler requests follow a redirect
only to the same scheme, host and port.

`scrobbler-credential-action` with `action: "move"` and a `backend` of
`keyring` or `passphrase` moves the saved sign-in. The player writes the new
copy, reads it back, switches to it and then deletes the old one. A failure
before the switch leaves the old sign-in active. Repeating the request finishes
an interrupted move. A plain copy that `adopt` left in the player settings is
deleted with the move, except in a profile that retains its original settings.

If the change took effect but an old copy could not be deleted, these commands
fail with `credential-cleanup-incomplete` and still return `storage_backend`
along with `storage_leftover`. `scrobblers-status` reports the same
`storage_leftover` for each destination (empty when there is none, `legacy` for
player settings). The player retries the deletion at startup, when the vault is
unlocked and on the next move, save or disconnect.

`scrobblers-set-threshold` is an administrative command (advertised via the
`scrobble-threshold` capability in `v2_capabilities`) that updates the listen
threshold policy used by `ListenTracker`. Send integral `scrobble_percent`
(`1` to `100`) and `scrobble_min_secs` (`1` to `3600`). A track counts as
listened once playback reaches `min(duration * scrobble_percent / 100, scrobble_min_secs)`
in seconds. The defaults are 50% and 240 seconds. Tracks of unknown duration use
`scrobble_min_secs`. Invalid values or storage persistence failures reject the
request without mutating the active policy. Each play freezes the policy active
when it starts across duration updates and resumes, so edits apply starting on
the next track without duplicating resumed listens or reinterpreting historical
listens and delivery backlogs. Successful writes publish a `scrobble` domain
event with the `threshold` key carrying the updated `scrobble_percent` and
`scrobble_min_secs`, which are also echoed in the reply and in
`scrobblers-status`.

See [CLI reference](../cli.md) for managing `muzaiten-runtime` from the command line (`muzaiten runtime start|status|stop`) and [Runtime state and paths](../data-safety.md) for the complete directory layout.

## Queue replacement and playback modes

Runtime IPC clients can use `queue-replace` with `derived: true` and the
current `expected_queue_revision`. Supply one array. Use `tracks` from
`sync` to retain or reorder occurrences. Each occurrence must still be
present, appear once and match its source. A retained playing occurrence
takes precedence over the index hint. Use `paths` for fresh local rows.
An explicit empty array clears the queue. If any row fails validation,
the queue and its undo history stay intact.

The runtime IPC `repeat` (`{"mode": "off"|"one"|"all"}`) and `shuffle`
(`{"mode": "off"|"queue"|"library"|"radio"}`) commands are semantic writes that
reject unknown modes with `invalid-mode` and publish playback deltas to
subscribed clients.
