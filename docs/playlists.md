# Playlists

Press `3` for Playlists. Use `h` and `l` to switch between the sidebar and
tracks, and `j` and `k` to move within a pane. See [importing in Umber](#imported-playlists-in-umber)
and [playlist order](umber.md#queue-selection-and-playlist-order).

In the default generation, playlists live in a database separate from the
scanned library. Each item retains a metadata snapshot and the search query
that produced it. A playlist survives rescans and keeps remembering tracks
even after they go missing (missing entries stay, marked with a red `×`).
When a scan sees the same file again, entries marked missing by that scan
mechanism regain their match in place. An entry with no recorded scan mark,
including an explicitly removed or unresolved match, needs manual relinking.
If a scan cannot save availability to the playlist database, a later
complete scan of that source reconciles the entries against the library.

The item table keeps your selection, the current item, and the scroll position on
the same items when rows refresh, reorder, sort, stream in, or come back after
an idle release. Each playlist and saved queue remembers its own table state,
while deliberate reorder, edit, and now-playing actions still take precedence.

## Playlists from extensions

Opening an editable playlist owned by your connected service account saves or
refreshes its entries locally for that service, account and playlist. Community,
service-editorial and generated playlists remain transient in the Extensions
view and are not added to Playlists unless you explicitly choose **Save local
copy** from the playlist detail overflow menu (which creates an independent
entry under **Local copies**). Previously saved playlists still refresh when
reopened. Each appearance of a song has its own place. The first page can
be a partial observation. Opening a card grid alone saves no playlists.
Use the service groups in Playlists to revisit a saved list. Cached
information can be viewed offline. Playing a service track still requires
an available source, and playing a transient playlist works directly without
saving it first. Signing in again with the same provider account keeps
its history together. Playback checks the current account before using
the saved entries.

A short refresh can leave part of a list unread. Unseen tracks stay in
the previous complete revision. Earlier revisions also provide a way to
recover a playlist after an upstream change. Recovery creates an independent
local copy. A local edit keeps its own revision when the service changes.
To resume automatic updates, finish loading the service playlist, save or
discard pending edits, and detach Queue if it is linked. In the playlist
editor, choose **Follow service again…** and confirm the title and track
count. The earlier local version remains in history.

Queue changes stay separate from the saved playlist. Review the additions,
moves and removals to choose which ones to keep. Temporary detours and
generated recommendations are excluded by default. Saving locally does
not write to a service. Playing the saved list uses the draft order.
Clearing Queue preserves pending edits. Playing the service order while
a conflicting draft exists starts an independent queue.

A verified service removal or rename also saves exactly those selected
changes locally if the draft is unchanged. Other edits remain available
for review. If confirmation is uncertain, check the service before
sending another request. The recovery copy preserves the previous order
and any membership dates the service supplied.

For a service update, review the destination account and the intended
effect on its ordering. Newest-first playlists place new additions at the
top. Switching to Manual can reveal a different order. Read the playlist
again and review that order before applying moves. Rebuilding the head
by removing and re-adding entries can change their service addition dates
and entry metadata. Check the affected entries before confirming. Previous
observations preserve only the dates the service actually supplied.

## Playlists in an isolated Core generation

Core playlists support adding the same recording more than once. Every
occurrence keeps its own position, match, comment and selection. Remove or
reorder items, then press `u` to restore their previous order and IDs.
Playlist rows display the active Core listener's recording rating. If a file
disappears, the item retains its title and notes. It becomes playable when
a scan captures an eligible file for that recording.

Play, Add to queue and Play next use current local file selections.
By default, the queue stages edits separately from the playlist. Applying
a removal deletes the selected occurrence even when another row plays
the same file.
Resetting the queue from the playlist keeps playback on the same occurrence
if the row and its source survive, including when the row changes position.
If a restored queue lacks the links needed to identify individual copies,
play the playlist again to establish a fresh linked queue.

Choose **Edit match** or press **e** on a playlist item to choose its file.
When an item has original candidates, the editor shows them in
their saved order above any text search results, even with an empty search box.
Unavailable candidates are labeled and cannot be selected as the match.
Type to search the current catalogue for other files. Click a row or use the
arrow keys to highlight it, then press **Enter** to confirm. Double-clicking
also confirms. A successful match keeps the item in place.

An adopted legacy playlist or queue can play its original local file when
the installation retained evidence for the original binding and a current
scan verifies that file. The occurrence and its recording rating keep their
original identities. When file continuity is unproven, an explicit
[reviewed relink](cli.md#review-migrated-local-playback-bindings) can authorize
the verified current scan capture for the original binding. Review preserves
the playlist and queue occurrence IDs, recording, ratings, and listen history.
Playback requires the file to continue matching the accepted scan capture.

### Portable files in an isolated generation

Choose **Import portable data…** in the playlist selector or empty item
table's context menu, or press **i** with the selector focused. You can also
drop one local file at a time on the Playlists view. The accepted formats
are MZT playlists, MHM history exports and MLB library bundles. For an
incremental bundle, add the preceding segments from the root to the
immediate predecessor. Validation and import work offline. A refused
document leaves the library and queue intact.

Convert foreign playlists to MZT in Mahaf. For a local tracklist or M3U,
CSV or JSONL file, resolve its tracks and export the MZT in Mahaf before
opening it in Muzaiten. [Mahaf](https://github.com/11xx/mahaf)

Imported queue documents are available as saved queues. A compatible disclosure of the same revision and occurrence order
can fill in playlist and occurrence details while preserving saved history.
A full source history can enrich an orders-only history that it contains.
A manual reorder of a playlist with full source history adds a local revision
and preserves earlier orders, source observations, and occurrence identities.
Pressing `u` restores the previous order and records which revision was restored.
A competing history remains available for inspection alongside the saved order.
**Inspect imported orders…** shows a proposed sequence alongside the current
playlist. Imported listens appear in Listening History with
their original listen IDs and an **Imported** delivery status.

Use **Export…** on the selected playlist for its MZT file. **Export listener
history…** and **Export library bundle…** are available in the selector's
context menu. The private copy preserves the contents of portable extension
records within the selection. A sharing copy applies the document’s privacy
rules. Sign-in sessions and delivery state live in separate application
storage and stay on this installation.
Exports create new files at the selected destination.

On a recording row, **Inspect recording matches…** shows a qualified
identifier, exact public listing coordinate, or account-qualified source with
the two assigned recording IDs. Both endpoints can open the same match.
Account sources show their service, account and item key. Choose the accept or
withdraw action in that dialog. Occurrences and listens keep their original
recording and bound listing IDs. The match changes how the library presents
the recordings together.

When an imported MZT carries a trusted, exact public delivering listing
`(service, key)` that uniquely matches an already-held public listing and
recording pair, import automatically records accepted `same-as` links for both
the listings and the recordings under rule
`org.muzaiten.public-listing-identity/1` while preserving both writers'
original IDs. Importing first and later admitting the same proven public video
through catalogue or playback reuses the held listing and recording pair
directly. Withdrawing a converged match retracts both the recording and
listing links together and prevents automatic revival on later imports.
Account-scoped listings, untrusted origins, ambiguous pairs, and near-matches
across services never converge automatically and remain subject to explicit
review and account isolation.

## Importing in the legacy generation

For the installed desktop, use [Import playlist...](#imported-playlists-in-umber).
The installed `muzaiten-import` tool offers `convert` and `youtube` subcommands.

<details>
<summary>Historical Qt Widgets import and queue controls</summary>

Choose **Import playlist…** in the selector to create a playlist.
Choose **Import into this playlist…** or press **i** with the playlist
selected to add to it. The legacy import dialog accepts

- a pasted tracklist (one `Artist - Title` per line),
- an `m3u` / `m3u8`, `csv`, or `jsonl` / `ndjson` file — drag-drop a batch
  of files to get one playlist per file (JSONL format details:
  [playlist-import-jsonl.md](playlist-import-jsonl.md)), or
- a YouTube / YT Music playlist URL, fetched with `yt-dlp` (no account or
  paid middleman; the row is greyed out with an explanation when `yt-dlp`
  is missing).

In the import dialog, **Load file…** reads the file in the background and shows
its text for editing. The loaded count is the number of entries in that text,
read in the format the file's extension selects (`.m3u`/`.m3u8`, `.csv`,
`.jsonl`/`.ndjson`; other extensions are detected from their content), including
files prepared by the legacy conversion helper. The editor shows Unicode line
and paragraph separators (U+2028, U+2029) as line breaks, so a file line
containing one loads as two entries. Parsing also runs in
the background; **Match against library** reuses the parsed entries while the
text is unchanged. After an edit, Match parses the current editor text with
automatic format detection. Starting another load, fetch or Match, editing the
text, or closing the dialog discards outdated work. Closing never waits for that
work; it stops on its own shortly after, and quitting muzaiten waits for it to
stop. Edits clear the preview until you match again. Matching reads the library
through a read-only connection, and nothing is added until you press **Add**.

Each dialog import accepts files up to 4 MiB, text up to 4,194,304 UTF-16 code units,
25,000 text lines (including comments and blank lines), and 10,000 entries.
Split larger imports into smaller files. An oversized file leaves the existing
editor text intact; oversized edited text remains available to trim before
matching again.

Each line is resolved against the library by the same sound/shape matcher
used by search ([search.md](search.md)), so `Artist - Title` lines match
regardless of script or accents. A line is tried in tiers, most precise
first: its file path when it carries one; the artist and title together
as exact phrases, then fuzzily; the title alone, keeping only tracks whose
credited artist shares its names with the line's artist (join words such
as "&", "and", "feat." and "the" are ignored, so `Usher feat. Lil Jon &
Ludacris - Yeah!` still finds a track tagged `Usher`, and `Simon and
Garfunkel` finds `Simon & Garfunkel`); and finally every word as loose
free text. A title-only hit is never admitted on the title alone: the
credited artist has to agree. The preview reserves a row for each entry, then
fills the rows as their matches resolve. An **Exact only** toggle keeps just
the path and exact-phrase tiers, so nothing is guessed. Rows that resolve to several
candidates (or to a
low-confidence best guess) are flagged for a quick triage pick — leave
as-is, choose one of the close candidates, or clear the match — before
committing. Double-click the **Resolved to** cell, or select it and press **F2**,
to open its candidate picker. The original import text is preserved verbatim, so a row can
be re-matched later without losing where it came from.

## Playing through a playlist

Playing a playlist mirrors it into the queue and keeps them linked: edits
flow both ways, and the track context menus offer "…(don't save to
playlist)" variants for queueing something transient without touching the
playlist. Right-click the queue and choose `Detach queue from playlist` to
break the link; saved queues are managed from the same view as playlists.

</details>

## Imported playlists in Umber

Open **Playlists > Import playlist...** and choose **File path**, **Paste
tracklist**, or **URL**. The URL mode uses `yt-dlp` for YouTube and YouTube
Music playlists. Dropping an M3U, M3U8, PLS, XSPF, CSV, TXT, or JSONL file
opens the import preview. Use **Match** to review candidates and confidence,
then cycle a row's candidates or choose **No match**. **Add** saves the
playlist in input order, including unresolved rows.

Use **Add song...** to search and append library tracks. On a playlist row,
press `e` to replace or clear the match. The picker shows the original import
text and any saved candidates. Press `c` to edit a track comment. Use
`Ctrl+U` to remove duplicates and `Ctrl+Z` or `Ctrl+Shift+Z` to undo or redo a
playlist edit. A row marked ⊘ needs a playback route before it can play.

**Export playlist...** writes M3U8 or CSV. In a Core library, the Playlists
menu also exports portable playlists (.mzt), listener history (.mhm), and
library bundles (.mlb). Sharing copies omit private data by default.
Choose **Import portable data...** or drop a portable file. For an incremental
library bundle, enter the paths to its preceding segments in order, oldest
first. To review qualified identity links in a Core playlist, right-click a
track and choose **Inspect recording matches...**.

## Saved queues

Saved queues sit at the bottom of the playlist list in three foldable
groups — **Saved queues** (your explicit saves), **Auto-saved** (automatic
backlog snapshots), and **Radio sessions** — each folded by default; click
a group header or press `z` on a row to fold or unfold it. The unfolded
state persists.

Restoring, adding, or merging a saved queue keeps its private service tracks.
Those tracks wait in place for their owning account. Signing in restores
playback access at each track's existing queue position.

### Generated queue provenance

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
