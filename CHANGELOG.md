# Changelog

## [Unreleased]

### Added

- After an upgrade of the library, **Settings > Recovery & checkpoints...**
  shows the older databases with their size. **Remove...** deletes them once
  the current library passed a check and each database, with its `-wal` file,
  still holds what was upgraded. Going back is not possible afterwards. **Copy
  command** copies the command that goes back to them with your changes.
- `muzaiten legacy-bridge go-back` returns an upgraded library to the older
  databases with the changes made since: ratings, playlists, queues, listens,
  settings and songs they refer to. `--preview` lists by kind what goes back and
  what stays, such as likes and dislikes, without writing anything. The older
  databases as they were at the upgrade and the newer library are both kept.
  `muzaiten legacy-bridge upgrade` moves the older library to the new storage
  again when you ask for it.
- `muzaiten legacy-bridge upgrade` moves an old library to the new storage in
  one step and reads the databases of every earlier release. `--check` reports
  what would happen, the free space needed and the reason for a refusal
  without changing the profile. The old databases stay as they are, and an
  interrupted upgrade continues or starts again with the next one. A damaged
  database or library selection is refused by name, and a newer library that may
  hold your changes always stays in place. After an upgrade with `--state-root`
  it prints the command that opens the new library.
- Moving to the new storage keeps the playback, radio, search ranking and
  recovery folder settings and the saved radio weight profiles.
- Search finds Japanese names written in kanji by how they are read, without a
  sort name in the tags: `sakamoto` finds 坂本龍一, and `yonezu` finds 米津玄師.
  Arabic and Cyrillic names are found under more of their usual Latin
  spellings, such as `umm kulthum`. The search index is rebuilt once after the
  update.
- `muzaiten quit --force` can stop a hidden or unresponsive window, the
  player and its helpers, even when the player is running on its own.
- **Help > Quit** stops the window and player from the full or compact menu.
- The first Close that hides Muzaiten explains how to return or quit.
- Browse folders in **Files** with three layouts. **Places** pairs the details
  table with library, pinned and recent folders and a preview. **Columns**
  shows every folder on the path. **Covers** pairs a folder tree with cover
  tiles. Choose one on the Layout page of Settings or in the Files toolbar.
- Click a folder in the Files path to open it, press `Ctrl+L` to type a path,
  or press `/` to filter the open folder. Pin folders and play or queue a whole
  folder from its context menu.
- Find Classic settings with `Ctrl+,`, preview appearance changes, and
  adjust playback, queue and audio options alongside the existing menus.
- Edit the scrobbling percentage and seconds in place by dragging, turning
  the wheel or typing. Custom servers have separate name and address
  controls in Scrobblers.
- Use F9 to annotate Settings and ordinary dialogs in development builds.
  Credential screens block capture.
- Choose Automatic, Local Radio or a specific extension under **Playback >
  Autoplay source**. Each source uses a track from its own catalogue. The
  Queue explains when the selected source has no eligible starting track.
- Edit an extension's declared preferences in Extensions Manager. Save or
  reset values while the helper is disabled and see when a restart is needed.
- Preview and explicitly confirm conversion of older extension observations
  with `muzaiten identity convert-extension-observations`. Review unresolved
  identities and account bindings before applying changes.

- Export eligible compact cover measurements with saved service playlists.
  The private MZT confirmation shows how many tracks have artwork information.
- Retry missing artwork for the current view and player from the View menu.
  Extension playlists show refresh progress and distinguish saved rows from
  rows confirmed by the service.

- Show service playlist refresh progress and mark saved rows until the
  service confirms them. Activate a saved track to check through that
  position without starting playback.
- Continue finite playlists while browsing and playing. Request new
  recommendations separately from the last Queue row or through Autoplay.
- Reopen observed service playlists, recover earlier versions and review
  local edits independently of service updates. Review ordering and
  membership-date changes before writing to a provider.
- Inspect undelivered extension reports, hide a notice, retry eligible
  deliveries or confirm discarding a held group.

- Expose Umber desktop navigation, focus, selection and actions through Linux
  accessibility services. An optional private socket lets local agents inspect
  and operate the same visible controls. Credential storage options expose
  the selected backend. Extension toggles show when storage is starting.

- Navigate the menu bar with F10 and open the focused item's context menu
  with Shift+F10. Use Tab and Shift+Tab to reach transport and seek controls.
- Add individual shortcuts or chords and confirm reassignments. Menu hints
  follow the focused pane. S sorts playlist items by date without changing playback.
- Page by the visible rows at the current zoom. Escape steps back in the
  extension catalogue after closing the focused editor or popup.
- Choose Stop After from Playback or the timeline. Enter 1 to 1440 minutes
  or 1 to 999 songs and follow the countdown in the player bar.
- Browse a track in Muzaiten Files and select it in the system file manager
  from its context menu. Both shortcuts are optional. Plain F starts unassigned.
- Files pages through directories beyond 500 entries. Retry interrupted reads
  and choose whether to list non-audio files in File System Explorer.
- Open library directory opens a folder picker and requests a scan of the
  chosen folder. Cancel leaves the library unchanged.
- In Umber, move selected Queue or playlist tracks together with the keyboard
  or by dragging. Paste after the focused occurrence and undo each edit in one step.
- Choose a playlist comment, timestamp or hidden second line in the View menu.
  Saved queues support the same date formats. Classic captions remain the default.

- In Umber, O opens the playing track at its source in the Library or extension
  catalogue. Ctrl+O opens the highlighted track there. In Queue, L also follows
  the highlight and 1 returns to the playing row.

- Umber adds rating-tag review, personal annotation conflict resolution,
  duplicate-copy pinning, and radio profile editing and JSON exchange.
- Queue owners can choose or merge a saved queue, set backlog limits, enqueue
  temporary plays during Live Mirror, apply or revert selected playlist changes,
  and fork the queue into a playlist. Clearing a queue or deleting playlists
  requires confirmation.
- Umber adds MPD metadata import, scan power, guessed metadata controls, semantic
  provider setup, audio-format fields in Track Info, matched imported-listen
  removal, scrobbler credential migration, and extension management actions.
- Umber shows queue availability, Play-Next priority, radio-pick reasons,
  stalled playback, and linked-playlist differences. Output warnings open the
  playback profile and DSD takeover prompts offer a countdown and two responses.
- Umber adds scoped read retries, native path pickers, and hover details.
  Checkpoint Restore reports freshness and lineage and accepts a separate
  restore destination. Extensions Manager shows capability and delivery status.
- Umber imports playlists from files, pasted tracklists, and YouTube URLs
  and keeps unresolved entries for review. Playlists support match and
  comment edits, duplicate and missing-track removal, undo, and export.
  With a Core library, Umber transfers portable playlists, listener history,
  and library bundles, and reviews recording matches.

- Umber's Extensions menu follows available extensions. Search ranking edits
  ordered criteria and exclusion globs, and the Search summary shows index
  status and hidden matches. Radio customization exposes profile history and
  shuffle percentages.
- Umber shows imported taste seeds, filterable genre vocabulary, and audio
  analysis details and power. Last.fm credentials include API key and secret
  fields, and vault actions use a separate passphrase field.

- Umber Extensions and Files support Back and Forward with mouse buttons or
  Alt+Left and Alt+Right. Each extension keeps its catalogue visits. Files
  restores the directory, selection, and scroll position for each visit.

- The Umber Library sidebar queue supports independent multi-selection,
  drag-to-reorder with edge scrolling, keyboard navigation and removal,
  and track Properties.

### Changed

- Saving many songs, listens or ratings at once takes much less processor time
  in a library that uses the new storage. Moving a library of about 100,000
  songs to it needs less than half of what it did.
- **Move to vault** in **Scrobbler Credentials** moves that scrobbler's saved
  sign-in to the passphrase vault, checks the copy and removes the old one.
  The sign-in keeps working where it was if the vault is locked or the move
  fails.
- Muzaiten asks once before it uses a scrobbler address that is not encrypted,
  such as `http://192.168.1.10:4110`. Choose **Use anyway** for a server you
  trust on your own network. The Scrobblers tab marks these addresses **Not
  encrypted**, including the ones you already use, which keep working. Servers
  on this computer and `https` addresses need no confirmation.
- The storage chosen in **Scrobbler Credentials** applies to that scrobbler
  only. The dialog stays open after saving and names the storage in use, or
  says why nothing was saved. Last.fm sign-in uses the chosen storage too.
- Search readings come from the bundled libfold 0.3.0. Some wrong readings are
  gone: 天空 is no longer read `sora`, and Thai words are divided correctly
  more often. A few spellings that used to match do not any more, such as
  `abou bakr` for أبو بكر; `abu bakr` still does.
- Umber warms playlist lists, saved queues, and the remembered playlist on
  connect, adds a 24 MB byte-capped playlist tracks LRU cache (rendering current
  hits immediately, rendering stale hits while blocking edits until refreshed,
  and holding previous rows inert for 100 ms before showing track skeletons on
  uncached switches), adds loading skeletons for the Playlists sidebar, Library,
  Files, History, Queue out-of-slice rows (preserving real row numbers),
  Extension browse shelves, Extension search rows, and Extension detail routes
  (rendering the clicked item's title, artist, and artwork immediately), and
  adds debounced hover and mouse-down prefetching for Playlists, sidebar
  playlists, History (200 rows, 30 s retention), Files (500 rows, 30 s
  retention), and Extensions (status and saved disk view only, never opening
  live routes on hover).
- Umber replaces pinned extension detail footers and docked radio/queue-paging
  status bar banners with unified inline track-list tails (inline skeleton rows
  while loading or auto-paging, centered manual actions, inline Retry on
  failure, and inline Refresh on expired cursors) and renders immediate
  Extension Radio starts directly in Queue and the right sidebar queue with the
  seed track, radio divider, 5 s loading notice, Cancel radio menu action, and
  inline Retry on post-edit failure.
- Starting Extension Radio now switches the queue to the seed track
  immediately while radio tracks load, restores the previous queue on
  failure, timeout, empty results, or cancel when unedited, and reverts in
  one Undo step. Core playlist lists and paged playlist track snapshots are
  served from a warm in-memory cache invalidated automatically on writes.
- Classic Settings saves preferences as you edit them. Appearance groups
  Display and Layout, Queue owns playback placement and Autoplay, and
  volume, repeat and shuffle stay in the player. Keyboard shortcuts,
  audio, radio, resume, search, artwork and extension preferences use
  the same controls from Settings and their menu shortcuts.
- Group Classic dialog controls by task with clearer confirmations,
  playlist and match previews, file rating comparisons and explicit
  bit-perfect device actions.
- Enqueue places new songs after the complete finite playlist, including
  tracks still loading. Play Next keeps priority after the current song.
- Library keyboard navigation follows visible Panel Order by default. An
  explicit keyboard order takes precedence until you choose **Follow Panel
  Order** in Keybindings.
- Artist Radio can use the sound of up to eight distinct recordings by the
  artist. Genre and era guide the selection when no usable audio data exists.
- Match trusted, unique public service listings across playlist import and
  catalogue playback in either order. The match preserves the original
  identifiers and can be withdrawn.

- Open the interactive Umber window while the runtime checks the stores.
  Reuse verified source groups after unrelated writes. Preserve the local
  Library index when playback updates only standalone extension evidence.

- Ship Umber as the sole desktop. Use `muzaiten gui` or `muzaiten gui --ui umber`.
  A saved `ui=qt` preference produces a warning and leaves the file intact.
  An explicit Qt request on the command line or in the environment exits
  with a diagnostic.
- Inspect storage without opening a window. Measure startup through the
  Umber desktop and playback through the runtime. Use the desktop CLI to
  identify the window, switch visible tabs, raise it or quit.
- Choose a parent directory to propose an editable restore destination.
  Legacy adoption settings distinguish offline conversion from identity
  reconciliation on an active bridge.
- Reuse the Library index across launches after browsing a default local
  catalogue. When a saved index is missing or stale, Library checks the
  current files and prepares a replacement in the background.
- Build the audio feature index without copying the entire matrix for each
  track. Preserve Library album grouping when jumping from playback.

- Umber uses quarter-pixel text placement on CPU and Vulkan with consistent
  edge contrast across light and dark themes. In dark mode, album and artist
  text on the playing row stays neutral until selected.

- Umber Track Info automatically scrolls long fields and file paths after
  a three-second rest, including while paused. Hover reveals the full value.
  Saved overflow choices and system reduced motion are respected. Other
  clipped labels scroll on hover, keyboard focus or a tap.

- Umber uses a smooth 144 px wheel step across scrollable views, dialogs,
  pickers, menus, and horizontal Extensions shelves. Precision trackpad
  scrolling and system reduced-motion behavior apply across these surfaces.

### Reliability

- Search is ready to type in as soon as it opens, from the keyboard, the tab or a
  command. Before, the first letters acted as shortcuts until the box was
  clicked. **Esc** clears the text and pressed again leaves the box.
- A large library gets its second and every later recovery copy. The check of a
  copy that builds on an earlier one needed more memory than it may use, so only
  the first copy could finish.
- A library that was set back to a backup and then changed is not taken for the
  library of the last recovery copy. The copy is kept, and **Settings >
  Recovery & checkpoints...** asks for another folder for new copies.
- When recovery copies keep failing, the window says so, and **Settings >
  Recovery & checkpoints...** names the reason in plain words with the date of the
  last good copy. The attempts get rarer, down to one a day, also across
  restarts of the player. The first window that opens says it when none was
  open, and an open **Recovery & checkpoints...** follows a copy by itself.
- **Save folder** in **Recovery & checkpoints...** keeps the recovery folder when
  you save the folder that is shown, or the one around it. It created a second
  **Muzaiten Recovery** inside the first, and the earlier points were gone from
  the page. A folder that lies in another one because of this stays in use.
- **Recovery & checkpoints...** says that a file of the last copy is damaged,
  missing or changed when it finds that while it lists the points. It went on to
  say **Current work protected** where the system reports no changes of files.
- An open **Recovery & checkpoints...** lists a copy as soon as it is finished and
  keeps the point that you selected.
- **Recovery & checkpoints...** names the folder that its status is about. When
  another window chose a folder, the page showed the status of the new one beside
  the name of the old one.
- **Recovery & checkpoints...** restores a good earlier point although a later part
  of the copies is damaged. It says how many parts are left out and asks you to
  agree. The restore was refused without a way to agree to it.
- **Recovery & checkpoints...** says when an older point does not name whose
  library it is, and which command restores it. The restore failed with an
  internal error.
- The warning about failed recovery copies waits until a window received it. A
  window that was too busy for it counted as told, and the next warning came a
  week later.
- **Recovery & checkpoints...** also names the first failed attempt of a copy with
  its date.
- After you set the library back to an earlier backup, **Recovery &
  checkpoints...** says so and suggests another folder. It blamed a damaged file.
- The list of recovery points offers up to 64 points. It stopped at 32.
- **Current work protected** goes away when the recovery folder was put back to an
  earlier state or cannot be opened, also where the system reports no changes.
  The page names the reason, and a new copy or another look at the folder follows.
- **Save folder** does not take over another drive that has a **Muzaiten Recovery**
  at the same place while the page says that the folder was replaced. Enter the
  folder around it to use that one.
- The consent to restore without later parts of the copies holds for the parts
  that were shown. A copy that ends in the meantime asks for it again.
- Recovery copies go on after a recovery folder did not answer for a moment, and
  no sleep or change of the clock makes the wait for the next copy longer.
- A finished listen that cannot be saved at once, because the disk is full or
  another program holds the history, is kept and tried again while the player
  runs and once more when it closes. It was missing from the history and never
  scrobbled. **Clear backlog** and removing a scrobbler also
  apply to a listen that still waits.
- A song left, paused or stopped right after enough of it was heard counts as a
  listen. The check ran once a second, and a song that ended between two checks
  was missing from the history and not scrobbled.
- Jumping to another place right after the player started and went on with the
  last song leaves the song able to count as a listen.
- A song that waits for a missing output is not counted as a listen until it
  sounds. Its listen then carries the time at which it began to sound.
- A song that goes on after a restart needs as much more listening as it still
  lacked. Its place in the song was taken for the time heard, so a jump ahead
  before the restart counted too early, and a jump back lost what was heard.
- A song paused before the output was changed counts as a listen again when you
  press Play right after the change.
- A song from an extension that waited for its account when the player started
  counts as a listen again once enough of it was heard.
- A jump in a song from an extension that still waits for its account or is being
  fetched after the start is followed, and the song can count as a listen.
- A pause right after the player started and went on with the last song is
  remembered when you quit at once. The song played again at the next start.
- With **Repeat all**, a song added in the last seconds of the last song plays
  next. The first song played again while the player showed the added one and
  counted its listen.
- Radio goes on in a library with few artists or albums. It stopped after a
  handful of songs although others had not been played. When no song is left
  under its rules, it first takes more than two songs from an album and then
  plays an artist again sooner.
- The button for columns and the filter of the song list in the Library stands
  in the header of the list. It covered the rating stars of the first songs, and
  a click there opened a menu instead of rating.
- **Rebuild search index** in Search, also with `F5`, rebuilds the index. It
  started a library scan and left the index alone.
- New songs get their tags while another music folder is missing, such as a
  drive that is not connected, on the new storage too. The songs of the missing
  folder keep their ratings and wait until it is back.
- **Library > Source directories...** shows when each folder was last scanned,
  and the error of a failed scan, on the new storage too. It said "Not scanned
  yet" for every folder.
- **Apply to file** and **Keep file** under **Library > Rating tags > Review
  pending ratings...** work. Each answer was refused because the rating had
  supposedly changed, so it stayed in the list.
- **Apply selected changes** and **Update Playlist from Queue** save all changes
  or none. A refused save could take songs out of the playlist without putting
  the new ones in. The window says why a save was refused. It is also refused when
  another window changed the playlist meanwhile, so a song added there stays. On
  the older storage, a playlist that cannot be read at that moment is left as it
  is. Its songs could end up in it twice.
- Saving the queue over a playlist keeps the songs that are missing, with their
  notes, after the song they followed. They never were in the queue, and
  **Review Diff...** listed them as removed and deleted them. To take one out,
  remove it in the playlist.
- On the older storage too, a review that is out of date is refused. It could
  remove a song after another window had given it a note.
- **Ctrl+Z** in a playlist takes back a saved queue in one step, with the former
  songs and their notes, and **Ctrl+Shift+Z** repeats it, until the player
  quits. It said "Nothing to undo".
- On the new storage too, **Ctrl+Z** in a playlist is refused when it would
  remove a song that another window has given a note since.
- **Update Playlist from Queue** is disabled when there is nothing to apply, for
  example with only a temporary song in the queue. It closed the review and
  reported an error.
- A stop after the album or at the end of the queue, asked for by a script or an
  extension, stays correct after a skip or a change of the queue. With shuffle
  it waits until every song was heard, and Repeat One waits until it is over.
  Library and Radio shuffle add no songs of their own meanwhile, and a last song
  that cannot be played ends it too.
- A library adopted with `muzaiten legacy-bridge` opens from a restored
  backup, a new disk or a moved home directory, and after the original
  databases are gone. An adoption confirmed by an earlier version gains this
  at its next start in place. Going back with `rollback` still checks the
  original databases, and the refusal names the one that is missing or
  changed.
- The player starts in a new container after an earlier one was killed. The
  lock files left in the profile don't block it when process numbers repeat.
- Approval of an extension covers every script or program named in its start
  arguments, including one given as an option's value. Some extensions that
  start this way ask for approval once more after the update. Changes to
  their logs and settings normally do not ask, unless those files are marked
  as executable.
- A managed extension whose release files are intact can be approved again
  with **Approve local changes** when a program it uses outside the release
  has changed.
- A new token replaces the saved one even when it goes to a different storage.
  If an old copy cannot be removed yet, **Scrobbler Credentials** says where it
  is, and removal is tried again when the player starts or the vault is
  unlocked.
- Saving a new token together with another address or username changes all of
  them or none.
- **Scrobbler Credentials** says when an address or username is too long to
  save.
- `Ctrl+V` pastes into the token and password fields of dialogs. A line break at
  the end of the copied text is left out.
- **Scrobbler Credentials** keeps what you typed when the connection to the
  player ends while it saves, and says that the change may or may not be saved.
- Saving a Last.fm username in **Scrobbler Credentials** keeps the stored API
  key.
- Detect a broken connection to an extension while the play buffer is
  full, even on systems where libcurl hides a paused stream's socket.

- Keep the output device released when pausing just before a gapless
  track change. Play resumes the current track and continues into the
  next one without stalling.
- Resolve selections and destinations across large Queue pages before
  removing, moving or pasting. Reject an edit if the Queue changed.
- Keep each recommendation's original run and source after restart. Load
  playlists with large comments in complete, revision-checked pages.
- Find the correct file in a sorted playlist, mark same-title albums by
  different artists independently and locate a song when a different track
  on its album is missing. Check for conflicting navigation keys when
  assigning shortcuts, resetting them or changing profiles.

- Keep service covers with their account, prefer confirmed covers over
  temporary thumbnails and refresh changed local artwork. Prioritize the
  playing track and visible rows when fetching covers.
- Keep artwork measurements consistent when a recording is linked after
  its cover loads or an image changes during processing. Explain when
  extension cache cleanup is deferred until the helper next starts.

- Umber adds complete album editions to new and existing playlists from
  the Albums pane and context menu. Marks keep grid order, even when the
  track table shows only part of an album or a different edition.

- Core playlist creation and append preserve repeated files in the requested
  order. If any file cannot be identified, the whole request fails. Each
  IPC actor has its own undo and redo history for each playlist.
- Umber’s **Details** and **Rating and preference** show the recording and
  personal revisions reported by the runtime, including zero ratings and
  cleared values. **Properties** shows a dash for missing channel counts and disc numbers.
- In Umber Search, Alt+Enter appends the full selection and plays the first
  new entry. Enter and Alt+Enter ignore results from a pending query.

- **Scrobble selected** in both Umber History views preserves each local
  play's original time and track details after library adoption. Choosing
  a destination keeps unsubmitted plays visible. The runtime skips pending
  and sent deliveries, excludes imports and confirms the new count only
  after the whole selection succeeds.

- **Retry pending** in Umber History asks only the selected, enabled servers
  to retry. Offline mode keeps deliveries queued. History shows when the
  runtime accepts the request and refreshes counts as uploads finish.

- In both Umber History views, **Clear backlog** uses the displayed destination
  filter and reports the cleared count only after the runtime confirms it.

- Umber waits for confirmation before showing a server as disabled or
  Offline mode as active. Rejected changes leave the confirmed settings
  visible, including after rapid clicks.
- Umber keeps scrobbler names and pending counts visible while fetching
  fresh status after an action. Late replies cannot replace a newer list.
- Umber keeps inline name and URL edits attached to the chosen scrobbler
  across refreshes and preserves changes to other fields.
- Umber asks before removing a custom scrobbler in either History view.
  The prompt shows the server and pending listen count, defaults to Cancel,
  and refuses removal if the destination changes before confirmation.

- Umber uses the packaged desktop identity and allows display sleep during
  playback. Closing hides the window only after successful tray registration.
  Clicking the tray icon restores the window, and losing the tray brings a
  hidden window back.
- Umber checks the entire drop in Playlists before opening an import dialog.
  Dropping multiple files gives a warning and leaves open dialogs intact.
- Clearing pending scrobbles for several destinations succeeds or fails as
  one operation. A failure keeps the entire selection pending. Sent records
  and local listening history stay intact.

- Launching Umber again shows the existing desktop for the same profile,
  including a minimized or tray-hidden window. Set
  `MUZAITEN_REFUSE_SECOND_INSTANCE=1` to fail the second launch instead.
- Umber honors removed and reassigned shortcuts, including Queue search
  controls. Search gives result commands priority while editing a query.
  Playlist actions follow the focused pane, and Library queue moves require
  queue focus. Files imports only the selected directory with `i`. Cut
  refuses incomplete track selections and preserves the track clipboard.
- Umber restores window geometry, table columns, selections, scroll positions,
  folded sections, and separate Library and System folders in Files. Session
  changes are saved after a short idle period. Responsive Column Options now
  edits all six tables and exposes separate preferred and minimum widths.
- Umber plays the selected playlist track when earlier entries are missing and
  plays or queues complete albums and artists. Playlist shortcuts keep Queue
  undo scoped to the Queue. Files can import a directory without saving it as a
  scan root. PlayerBar links follow extension artist and album destinations.

- Umber confines mouse and keyboard input to the active overlay and restores
  the initiating focus when it closes. History keeps independent destination
  filters, selections, and scroll positions in its workspace and modal.
- The Music Explorer album drawer plays and highlights tracks by their
  recording identity, including tracks with the same title.
- Umber loads listening history when its workspace or popover opens. Destination
  filters apply across all pages, and history actions use selected listens.
  Extensions Manager refreshes secret storage status when extensions change.
- Umber keeps visible artwork while checking for updates and swaps covers
  after their replacements finish decoding. Each window has its own playback
  command history, so a second window cannot expire the first window's controls.
- Extension playback resumes with a fresh stream after expiry and wakes an idle
  helper when playback advances. Expired sign-in directs the listener to Accounts
  and activity.

- Umber resumes drawing after workspace switches on Hyprland. Losing focus
  releases active drags, and Studio pop-outs redraw when shown again.
- Umber keeps the F9 pin editor visible through Vulkan frame retries after
  taking the pin's screenshot. Pin smoke checks use private cache storage by
  default.

- Umber populates the Library track table on startup, including single-frame
  captures with a restored selection. Right Sidebar Track Info follows live
  playback when no separate track is selected.
- Queue inspection withholds private media locators from path and directory
  fields. Closing after startup preserves the saved playback record when its
  occurrence, position and state match. Restoring a saved queue reuses the
  verified Core snapshot metadata.
- Appending to the queue publishes a service successor already claimed by the
  pipeline while retaining any armed successor that has yet to be claimed.

- Managed extension upgrades for already-enabled extensions now run an isolated
  pre-activation self-check (when declared by `activation_check`) and Stage 2
  handshake probation with automatic rollback for both automatic and manual
  (`install-update` and local `install`) updates, while keeping fresh unapproved
  installs unexecuted. Offline self-check deferrals leave the active release
  untouched without setting `failed_version` and retry once online (or proceed
  explicitly on manual updates with `--allow-offline-activation`). Local
  extensions can migrate to managed releases with `extensions install
  --adopt-local` after removing the local manifest, and managed launches verify
  the SHA-256 digests of all packaged sibling files against `.release/metadata.json`.
- Signed managed extensions support per-extension automatic updates. Playback
  defers installation, new capabilities need approval, and a failed helper
  launch restores the previous version with its sign-in.
- Service track seeks and positioned restores succeed across ranged, sequential,
  and unindexed streams (including sequential WebM/Opus with trailing or missing
  `Cues`) under both the host and GStreamer fetchers without sending `Range`
  requests on sequential handles. Playback failures record fixed reason codes in
  `playback-timing`, `status`, and visible window banners.

- Incompatible extension helpers stay stopped. The Extensions manager, CLI and
  desktop state identify the missing protocol or host feature. Helpers can opt
  in to speculative prefetch independently of ordinary playback.

- Runtime commands identify a starting desktop. Startup waits use one precise
  timeout across owner discovery and the requested phase.
- Prepared extension tracks can play continuously on shared output while
  preserving durable playback reporting for each queue occurrence.

- Desktop navigation can reopen a tray window and reports failed loads. Portable
  history imports can run while the library is open. UI state and helper
  diagnostics expose fixed codes while the window retains the full notice.
- The CLI and desktop select the same installation for literal home-relative
  and working-directory-relative profile options.
- Track changes keep the desktop responsive while the previous stream closes.
  Exclusive output waits for device release, and quitting drains retired streams.
  A restored service track prerolls paused at its saved position. Play starts
  provider reporting and first-audio timing.
- Foreground extension playback retains capacity during speculative cancellation
  and keeps ownership of prepared leases when advancing.

- Extensions can be installed as managed, versioned releases. Status shows
  their signing trust and optional GitHub update checks. Signed updates keep
  the account, and releases requiring a newer Muzaiten show the required version.

- Approving an extension update in the desktop or with `muzaiten extensions
  update` keeps its account and saved sign-in. Status shows pending updates,
  helper sign-in errors and outstanding credential cleanup. Retiring a
  connection schedules its credentials for deletion.

- Quitting during startup, a scan, or extension playback waits for runtime and
  storage work to finish before releasing the desktop. Saved playback, queue
  entries, and pending extension reports remain recoverable.
- Quitting while GStreamer builds its plugin cache on a first start exits
  promptly and successfully instead of failing after the shutdown deadline.
- Stopping the runtime finishes once its settings writers have stopped, instead
  of occasionally hanging at quit while waiting on an unrelated thread.

### CLI

- Added desktop frontend selection to `muzaiten gui` and bare graphical
  `muzaiten` via `--ui qt|umber` (`--ui=qt`, `--ui=umber`), `MUZAITEN_UI`, and
  `ui = qt|umber` in `<config_dir>/muzaiten.conf` (top-level or under
  `[general]` / `[ui]`, honoring the resolved profile config directory),
  defaulting to `qt` (`muzaiten-desktop`) for backward compatibility. Strips
  `--ui` before launching the sibling or `PATH` binary (`muzaiten-desktop` or
  `muzaiten-umber`), forwards profile and remaining GUI flags intact, exits
  with code `2` on invalid frontend values or non-GUI `--ui` usage without
  falling back, and refuses `--startup-probe` with `--ui umber`.
  [Start the desktop](docs/cli.md#start-and-stop-the-player).

- Added `muzaiten-desktop` remote-attach mode against standalone headless
  `muzaiten-runtime` (auto-attach when a matching headless runtime owns the
  profile, plus explicit `--attach-runtime`, `--runtime-socket PATH`, and
  `--start-runtime`), backed strictly by `RuntimeIpcClient` with separate
  `desktop.lock` ownership, `remote_runtime`/`runtime_socket` reporting in
  `instance`, honest headless `raise` refusal (`headless-runtime`), and
  detach-without-stop shutdown semantics. Added symmetric `muzaiten runtime
  start [--wait | --no-wait] [--timeout MS]` and semantic-write `repeat` /
  `shuffle` runtime IPC and CLI commands.

- Added the standalone headless `muzaiten-runtime` executable with zero `Qt6Gui`
  or `Qt6Widgets` linkage, profile-lock exclusivity, clean signal and IPC drain,
  and `--startup-probe` JSON reporting. Extended the runtime IPC `queue` and
  `sync` verbs (plus `queue-slice`) with optional viewport slicing (`offset`,
  `limit`, `around_current`) while preserving unsliced compatibility, added
  `runtime-info` and admin-only `runtime-shutdown`, and exposed `muzaiten queue
  [--offset N] [--limit N] [--around-current]` and `muzaiten runtime status|stop`.

- Desktop navigation and UI state are available over the single command,
  including extension tabs and visible notices. Startup probes run sequential
  launches with optional synthetic input, and helper diagnostics are available
  as a bounded, redacted in-memory log. Offscreen runs omit the tray icon;
  `--tray` opts into it, and closing a trayless window exits cleanly.
  Typed media refusals show a readable reason and its fixed code.

- `muzaiten` now opens the desktop on a graphical session and exposes every
  command through one front executable. `muzaiten gui` opens the separate
  desktop host explicitly, and `muzaiten features` runs audio analysis.
  The old `muzaitenctl` and `muzaiten-features` executables are retired.

- Agents can identify the profile owner, wait for startup, play an extension item
  by ID, read its timing through first rendered audio and wait for clean shutdown.
  The desktop can run offscreen with a clocked null output. [Desktop control](docs/cli.md#control-an-open-window).

### Performance

- On the new storage, the library opens sooner on the first start after an
  update and whenever its list is built again. The list is read in one pass over
  the files, and tags that an earlier scan stored are not unpacked again.
- On the new storage, the library, search and Radio share one list when all of
  them need a new one at the same time. Each used to build its own.
- On the new storage, the first search after a start answers sooner. The player
  opens the stored index shortly after the library was shown, unless a scan is
  running.
- The log beside `features.sqlite` is folded back and shrunk at the next start
  when an analysis was stopped or the player was reading during its last step.
  It could stay at several hundred megabytes.
- On the new storage, a changed, added or removed song updates the library list,
  search and Radio without reading the whole library again. Only its album and
  artists are read, and the saved list is written once the changes pause.
- The automatic copy to the recovery folder reads and writes far less. It
  writes nothing when nothing changed, a third of the temporary data after a
  small change, and it leaves the processor and the disk to the player and all
  other programs. Saved queues and ratings no longer wait for it. If nothing
  changed since the last copy, a new start of the player makes none.
- Browse large or slow folders in Files without interrupting playback. Later
  pages reuse the listing already read. When a drive or network share cannot
  be read, Files shows the tracks the library has recorded there.
- Open large Core playlists faster the first time, and keep recently opened
  playlists ready while you move between them. Playlists stay cached up to a
  shared memory limit, and any library or playlist change refreshes them.

- Scrolling through a long library list sorted by title, artist or another
  column sorts the library once and reuses that order for later pages.
- Release temporary browse data after publishing the shared catalogue.
  Trim idle database, search and artwork caches while keeping the catalogue
  available for the next browse.
- Keep playback controls and other views responsive while search results load.
  Large result pages arrive sooner, and typing another letter no longer waits
  for the previous query's results to be prepared.

- `muzaiten-umber` now presents interactive desktop windows directly on a Vulkan
  WSI swapchain (`frames_in_flight = 2`, tear-free `FIFO` by default with
  `MUZAITEN_VK_VSYNC=0` override and automatic CPU/offscreen fallback) without
  per-frame GPU stalls or pixel readbacks, paces active animations to the
  display's native refresh rate (up to `360 Hz`, overrideable via
  `MUZAITEN_TARGET_HZ`) while coalescing pointer/wheel/resize bursts and
  sleeping cleanly when idle, scrolls all virtualized viewports at true
  sub-pixel precision, decodes cover PNG artwork on a background worker thread
  with bounded per-frame GPU uploads, caches shell presolve metrics and text
  measurements, and exposes `--bench-frames <N>` for repeatable frame-time
  benchmarking.

- Indexed chromaprint lookups filter by identity in SQL and avoid reading
  fingerprint payloads when checking whether a service listing is already
  indexed, keeping the first Play after boot responsive on populated profiles.
  Shared PipeWire handoff sink probes run only when returning from exclusive
  output.

- Extension playback keeps encoded stream openings in a bounded RAM cache
  (32 MiB default). The next queued extension track is prepared after first
  rendered audio; a restored extension track can be prefetched while idle.
  Matching ranged openings resume with validator-checked byte ranges, while
  sequential openings retain their original reader until playback.

- Extension network streams use a host-owned stream fetcher with a bounded
  per-stream memory buffer (16 MiB default) and adaptive time-based watermarks
  on a dedicated worker thread. Playback starts as soon as preroll can run,
  in-buffer seeks stay in memory, ranged continuations enforce strict validator
  checks, sequential out-of-buffer seeks re-resolve without `Range` headers,
  and stalled continuations surface independently of buffered audio drain.
  Select `host` or `gstreamer` with `MUZAITEN_STREAM_FETCHER` or the playback
  profile `streamFetcher` setting.

- Track switches keep desktop controls responsive while the previous stream
  closes. A slow previous-source retirement is visible in playback timing.

- An opt-in playback trace times a track from its play request through
  resolution, durable admission, HTTP delivery, preroll and the first buffer
  rendered by the audio sink. [Capture a cold and repeat play](docs/internals/diagnostics.md#time-playback-from-request-to-first-sound).

- The desktop opens navigation and menus before storage recovery and queue
  restoration. The source index can reopen its validated on-disk projection,
  and extension queue rows reuse prepared identity lookups.

- Extension discovery defers executable hashing. Stored approvals verify in
  the background, and every helper launch checks the approved fingerprint.
  Track ownership waits for approval verification and saved accounts to load.
- Restoring a long queue tracks occurrence IDs in a set, preserving the order
  and identity of repeated tracks as the queue grows.
- Added opt-in desktop startup timings from process start through the first
  painted frame and handled input. Set `MUZAITEN_STARTUP_TIMING=1` to see
  elapsed milliseconds for storage, recovery, queue, audio and window setup.

- Coalesced Core catalogue, playlist, and search refresh notifications in
  `MainWindow` during active scans without superseding in-flight interactive
  browse reads, and deferred automatic `RecoveryFolder` checkpoints while
  library scans or legacy identity reconciliation are active.
- Batched queue hydration in `QueueSession` over `resolvePlaylistRecordings`
  (`ops_file_summary`) and `activeRatings`, cached unchanged hydrated saved
  queue snapshots across queue saves, batched `LibraryReader` track-page rating
  loads, reused prepared SQL statements across legacy reconciliation proofs,
  and checked `NeverRadio` annotations directly on resolved radio tracks
  without re-reading file captures.
- Replaced `SourceIndex`'s eager full-catalogue CBOR materialization and 256
  `std::map` shards with a compact contiguous raw-CBOR byte arena validated via
  streaming CBOR parsing, striped `weak_ptr`/hot-ring lazy decoding preserving
  alias pointer identity, and copy-on-write mutation overlays, cutting startup
  time and steady-state RSS dramatically on large Core libraries.
- Preloaded active provisional scanner slots in a single set-based query and
  cached bare release checks in `CoreStore::visitLocalCatalogue`, decoded
  `ops_source_group` records directly without intermediate `musicdata::Value`
  trees, and removed per-track `QFileInfo` and repeated label-folding work from
  `LocalCatalogue::makeBrowseIndex`.
- Replaced per-occurrence correlated subqueries in `visitPlaylistEditorRows`,
  per-row `ops_source_group` / zstd archive decodes, and per-row `personalViews`
  calls in `LibraryReader::corePlaylists` with set-based metadata/comment
  queries, batched `resolvePlaylistRecordings` using `ops_file_summary`,
  reusable legacy witness statements, single-batch `activeRatings` resolution,
  and removed redundant `reloadItems()` calls before `reloadPlaylists()`.
- Added a persistent `ops_file_summary` projection table (Core schema 28) with
  incremental idle background backfill, single-pass `visitLocalFileSummaries` /
  `visitLocalFileRatings` streaming queries, and rating-only bulk Core APIs
  (`activeRatings`, `allActiveRatings`) to eliminate per-file SQL, `lstat`,
  and zstd metadata decode overhead during Core Search index rebuilds and
  Library Explorer album rating loads, plus reused thread-local zstd contexts
  and direct tag projection in `MetadataBlob`.
- Right-sized SQLite page cache and mmap budgets by connection role across Core,
  History, Library, and Feature stores, cached verified schema checks across
  repeated read-only opens keyed by file identity and schema version, and wired
  background store/browse idle memory trimming across `DomainCoordinator`,
  `LibraryReader`, `LibraryWriter`, `AppCore`, `DesktopShell`, and `MainWindow`.
- Eliminated Search typing blank flicker by keeping visible results and
  highlight queries intact until replacement results swap in, removed
  per-keystroke CoreStore opens from `SearchWorker::runQuery`, enabled
  stale-while-revalidate loading of compatible on-disk Core search caches with
  off-thread background rebuilds, reused zstd contexts, and interned Core
  catalogue strings in `IndexCache`.
- Replaced random-key `WITHOUT ROWID` scratch tables in `CheckpointInventory`
  with sequential `ROWID` payload storage, scaled SQLite scratch page cache,
  reusable prepared statements, canonical `Evidence` / `Annotation` / `Link`
  fast paths, and immediate scratch release with glibc arena trimming after
  checkpoint capture and publication.
- Added bounded exponential backoff and automatic retry pausing for persistent
  or structural `RecoveryFolder` checkpoint failures so failing automatic
  checkpoints do not loop on every commit or track listen.

### Added

- Added `muzaiten-umber` Library chrome refinement, declarative `keybindings.dsl`,
  dual History/Scrobblers presentation, and Qt desktop view parity:
  - Library panes omit permanent top filter/header strips in favor of compact
    floating top-right icon buttons and collision-aware popovers (Artists 8
    group modes, Albums 6 sort keys / `Reverse groups too` / alignment, Tracks
    columns & responsive priority) paired with an on-demand bottom `/` or
    `Ctrl+S` `PanelSearchBar` across Library, Queue, Playlists, and Files,
    clickable TrackTable sort headers, AlbumGrid marking (`m`/`M`/`u`/`U`,
    `Shift`/`Ctrl`) and inline star ratings, and an uncapped culled Music
    Explorer drawer grid.
  - Declarative `keybindings.dsl` (`libush_dsl`) under
    `$XDG_CONFIG_HOME/muzaiten/keybindings.dsl` (or
    `<state_dir>/umber/keybindings.dsl` under isolated `--state-dir` profiles)
    with one-time read-only migration from `state.sqlite` via the new
    `ui-legacy-settings-export` runtime IPC v2 command, collision-free per-scope
    key dispatch across `navigation`, `queue`, `library` (honoring
    `focus-order`), and `explorer` (`vim` with `gg`/`G`, `dired`, `dired_hjkl`),
    and a 7-tab `Settings > Keybindings...` dialog.
  - Shared tabbed `Listening History` and `Scrobblers` UI accessible both as the
    in-window `History` view and as an in-window Umber modal from the Menu bar,
    with sticky multi-select `Destination` filtering, footer actions (`Scrobble
    selected`, `Forget track's listening behavior...`, `Retry pending`, `Clear
    backlog`, `Refresh`) backed by new IPC v2 commands, and inline-editable
    Scrobbler Name/URL fields.
  - Queue Extension Radio Tuner bar, `"Get more tracks"` dynamic-feed controls,
    bottom `Autoplay` bar, track clipboard (`Cut`, `Copy`, `Paste`), and full
    context menu; RightSidebar clickable Artist/Album/File links with `Copy`,
    `Configure track information...`, and sidebar Queue `Load more`/`Get more`;
    PlayerBar personal-provider gating for Heart/Dislike/Details, clickable
    `StopAfterIndicator`, Radio right-click menu, and NavigationBar extension
    attention badge; Playlists sidebar multi-select without extra toolbar; Files
    `[Mode title] [Up] [Path]` toolbar, bottom keybind hint bar, per-directory
    selection memory, and expanded context menu; Search `Ctrl+F` fuzzy toggle
    with status/hidden-matches labels, `Ctrl+S` semantic toggle, and
    `Tab`/`Ctrl+Space` marks.

- Expanded `muzaiten-umber` and `muzaiten-runtime` IPC v2 with request-ID
  multiplexing (`request_id` / `multiplexed_requests`, up to 32 concurrent
  artwork requests without head-of-line blocking), uncapped `limit: 0` list
  queries and dynamically grown client collections across Library, Playlists,
  Search, History, and Extensions, 384 GPU cover texture slots, `selection_key`
  duplicate-album matching, authoritative live track-advance metadata sync, and
  `ready`/`definitive_missing`/`transient_missing` artwork states with
  `force_check` re-probing, `artwork-cache-clear`, and `artwork_updated`
  invalidation pushes.
- Added `muzaiten-umber` core workspace parity: two-tier status UI (floating
  bottom-left toast bubble plus a transient docked status bar shown only while
  a real scan, backfill, or analysis job is active), scrollable uncapped
  Playlists sidebar with a bottom-pinned 3-group foldable drawer (`Saved
  queues`, `Auto-saved`, `Radio sessions`), Queue and Playlist drag-to-reorder,
  uncapped scrollable Add-to-Playlist picker, `queue-load-more` /
  `queue-playlist-diff` / `queue-playlist-sync` with a Review Diff modal,
  seek-bar scrubbing with floating hover timestamp preview, dynamic
  multi-select and keyboard row navigation, overlay hover suppression, all 6
  Artist Group By modes across Core and Legacy stores, Album sort controls,
  Files mode and root controls, and unbounded History pagination.
- Added the `p6_text_input` C11 desktop text widget in `muzaiten-umber` powered
  by Umber shaped-run geometry and UAX #29 boundaries (grapheme/word editing,
  drag/double/triple-click selection, horizontal scrolling, coalescing
  undo/redo, SDL clipboard, IME preedit/area, blinking caret, and I-beam
  cursor) across Search (with Fuzzy toggle, UTF-8 highlight spans, and scroll
  pagination), Extensions Search, Library inline filters, and text-prompt
  modals (`New Playlist`, `Rename Playlist`, `Save Queue As`), plus
  Fontconfig-backed multi-script typography across Vulkan and CPU backends
  (CJK, Thai, Arabic, Devanagari, Hebrew, Symbols/Symbols2, and Color Emoji)
  with per-script UMBF capture face filtering.
- Added full Extensions and YouTube Music parity, real Scrobblers controls, and
  the desktop dialog suite in `muzaiten-umber`: lazy-started extension
  activation with startup request queuing, full vertical scrolling across all
  advertised destinations, uncapped sections/cards/rows/actions, cursor
  pagination, unlimited detail breadcrumbs, account switching, item context
  menus, administrative `extension-signin-*` and `extension-vault-*` IPC RPCs,
  an interactive Extensions Manager sheet (enable/disable/update/install/
  auto-update, guided browser and credential sign-in, OS keyring / passphrase
  vault / session-memory backend controls, and connection management with
  secret wiping), live Scrobblers configuration and backfill controls, and
  modal dialogs for Preferences/Settings, Track Details/Properties, Listening
  History Statistics, Review Diff, Customize Tabs, Add to Playlist, text
  prompts, and About.

- Added the coexisting, Qt-free C11 `muzaiten-umber` desktop client target
  (`MUZAITEN_BUILD_UMBER=ON` by default, enforced Qt-free at configure time),
  combining Umber GPU rendering (fast CPU startup with async Vulkan handoff and
  CJK fallback typography), Gishur layout, SDL3, an optional `sd-bus`
  StatusNotifierItem/DBusMenu system tray (close-to-tray when a tray host is
  active, `--no-tray` opt-out, and clean shutdown of auto-spawned runtimes on
  quit), and build-gated `libumber_studio` dev tools (`MUZAITEN_UMBER_DEV_TOOLS`,
  enabling `F12` live Studio and Inspector panel, `Ctrl+B` OKLCH layout boxes,
  and `F9` node-anchored spatial pins). Supports strictly declarative
  2-space-indented `.layout` files under `$XDG_CONFIG_HOME/muzaiten/layouts/`,
  Mahaf-style `[section]` `.skin` themes under
  `$XDG_CONFIG_HOME/muzaiten/skins/`, hash-aware Config-vs-State separation
  (`$XDG_STATE_HOME/muzaiten/umber/{session.state,workspace.state}` so
  hand-edited `.layout` files take precedence immediately while keeping
  `$XDG_CONFIG_HOME/muzaiten/` untouched by ordinary GUI edits), extension-driven
  lossless JPEG XL (`libjxl`, distance `0`) and PNG capture (defaulting `F9`
  pin captures to lossless `.jxl`), automatic detached sibling `muzaiten-runtime`
  spawn, and Qt desktop interaction parity (two-column neighbor resizing,
  responsive column hiding, drag-to-reorder columns and tabs, separate vs.
  inline Art-in-Title with four fit modes, draggable splitters, smooth
  scrolling, floating overlay scrollbars, `Ctrl+Scroll` density zoom,
  right-click context menus, and wired 10-menu top bar). [Umber desktop client](docs/umber.md).

- Formalized the `muzaiten-runtime` IPC v2 surface (`protocol_version: 2`, 2 MiB
  default outbound/reply buffer caps, 11 advertised `v2_capabilities`, and 11
  push-event `subscribe` domains) hosting headless `LibraryReader` (zero-copy
  sliced Core-generation browsing), resident `SearchWorker`, and headless
  `ArtworkCache` inside `AppCore`. Adds v2 RPC families for Library browsing and
  scans, resident 98k+ Search (`search-query` with UTF-8 byte highlight spans
  and `timing_us` telemetry), content-addressed local
  (`$XDG_CACHE_HOME/muzaiten/artwork-files/`) and inline `base64` Artwork
  resolution, Queue and transport extras (`queue-play-next`, `queue-deduplicate`,
  `queue-collapse-play-next`, `queue-set-autoplay`, `queue-set-live-mirror`,
  `stop-after-set`, `shuffle-percent`), Playlists and auto-saved Queue Snapshots
  (including `queue-snapshot-tracks`), Files (`files-roots`, `files-list`,
  `files-import-directory`), History and Scrobblers, Path/Album Ratings and
  Track Flags, Extensions Catalogue navigation and actions, Radio
  status/control, and 60 fps `status.timebase` playback interpolation.

- Added `RecoveryFolder` companion `ui-config/` snapshots and verified restore:
  each verified recovery checkpoint publishes a `manifest.json`
  (`muzaiten-ui-config-snapshot/1` with sizes and SHA-256 digests) and private
  (`0700`/`0600`) atomic copies of `config/muzaiten.conf`,
  `config/layouts/*.layout` and `*.json`, `config/skins/*.skin`, and
  `state/umber/workspace.state` (bounded to 128 files / 1 MiB per file,
  refusing symlinks, hardlinks, and traversal paths), while
  `restoreUiConfigSnapshot` verifies every entry and pre-validates destinations
  before atomically publishing restored files. Isolated `StoreGeneration`
  containment checks cover `<config>/{layouts,skins}`,
  `<state>/umber{,/workspace.state}`, and `<cache>/{artwork-files,umber}`.

- The track information panel, playing track's Properties and `muzaiten status`
  show **Quality unverified** when an extension cannot verify its stream.
  Strict playback refuses the grant and explains why.

- A confirmed migration selects the existing installation’s Core and History for
  ordinary desktop and CLI launches. Rollback returns both to legacy storage.

- `muzaiten legacy-bridge inspect` checks a closed legacy profile and
  reports its schema versions and row counts, including committed WAL rows,
  before any migration or activation.

- `muzaiten legacy-bridge prepare` converts an explicitly inspected legacy
  cut into a private, writable Core and History pair and reports rating
  evidence, omissions, and deferred deliveries without selecting the pair.
- `muzaiten legacy-bridge confirm` selects an exactly reviewed legacy cut
  for an isolated profile. Rollback retains post-adoption edits, and the
  selected facts report preserves legacy album ratings and aggregate
  playcounts as private evidence.
- `muzaiten legacy-bridge relink-preview` and `relink-confirm` let users
  review scanned local files for unresolved migrated playlist and queue
  bindings while preserving occurrence, recording, rating, and listen IDs.
- History 9 bridge conversion preserves coincident provider observations and
  their private evidence, including when accounts share a provider row ID.
- The isolated desktop can review a legacy library, confirm adoption, roll
  back, and reopen the retained generation. A reviewed checkpoint successor
  can be selected in the adopted installation.
- Confirmed legacy adoption retains pending scrobbles and local
  acknowledgements through rollback and restart.
- A selected Core library can reuse source-qualified local audio analysis
  after migration, including after verified moves and supported WAVE retags.
  Radio and semantic search omit incompatible embeddings and neighbors.

- Moving a track in an imported playlist and undoing the move preserve its
  full source history and original occurrence IDs.

- The player bar and right sidebar show the active service queue item's
  verified cover, including when the service catalogue is closed.

- The selected isolated desktop can keep recovery points in a directory chosen
  from **Settings → Recovery directory…**. The picker accepts an existing
  parent directory with a trailing slash or symbolic link and saves the real
  destination for the private **Muzaiten Recovery** directory. The dialog reports
  the last verified cut, unavailable storage, and newer work awaiting protection.
  It rechecks a changed checkpoint before reporting it as current. A copy opened
  at a different installation path can choose its own destination. The dialog
  also exports standalone recovery files and opens verified points for inspection
  or restore into an isolated installation.
- Isolated Core and History generations support private, verified recovery
  checkpoints. The offline CLI can advance and verify a chain and compact it
  when the holdings fit a standalone root. Interrupted attempts are reclaimed
  on retry, and a compaction refusal preserves the verified recovery point.
- The offline checkpoint CLI installs a verified own-library selection into a
  fresh isolated pair. It preserves the local listener, predecessor trust,
  queue cursors, listen occurrence witnesses, and unapplied order proposals.
- The offline checkpoint CLI previews and activates a verified checkpoint onto
  an existing isolated profile as a new generation (`checkpoint preview` and
  `checkpoint activate`). Preview reports local, source, foreign and unknown
  listeners, ratings, preferences and conflicts without mutating either store.
  Activation requires explicit listener reconciliation confirmation, preserves
  the prior generation and descendant trust withdrawals, excludes active
  runtimes via profile and generation locks, reclaims interrupted owned stages
  on retry, and atomically switches `data/generations/selected.cbor` for
  explicit opt-in `MUZAITEN_STORE_GENERATION=selected` startup.
- Isolated Core and History profiles import draft 4 playlist, history and
  library files through the desktop or `muzaiten import`. Imports preserve
  portable IDs, repeated occurrences and listens, and listener-specific
  annotations. Imported listens appear in Listening History as imported. The desktop and CLI export playlist, listener history and
  whole-library files. Existing playlist orders can retain incoming proposals.
  Recording matches require explicit acceptance and can be withdrawn.
- Private selected exports keep portable extension records with their
  subjects. Private recovery checkpoints preserve the source scope of
  imported extensions and retain unapplied orders with their occurrences.
- Compatible disclosures can enrich the same playlist revision without
  creating an order proposal. Account-qualified matches can be inspected from
  either recording, with separate choices for distinct service keys.
- Selected playlist and history exports follow their indexed holdings before
  loading record bodies, so unrelated catalogue data does not exhaust their
  export budget.

- Selected generations keep their own genre aliases and radio exclusions.
  Private checkpoints preserve those settings, including removals, for
  own-library restore.

- `muzaiten checkpoint discover` and `checkpoint inspect` identify verified
  recovery points even when both original stores are missing. Discovery shows
  the available lineages, retained points or intact prefixes after damage,
  and which later segments could not be verified.
- `muzaiten checkpoint survivor` inspects a single surviving Core or History
  database read-only against a verified checkpoint cut without activating a
  profile or splicing the survivor. It preserves source bytes via an isolated
  closed working copy, compares protected holdings, playlists, trust, portable
  passages, proposals and genre settings, and reports exact counts, bounded
  samples and recovery uncertainties without exposing private write tokens or
  raw commands.

- In isolated Core profiles, the player bar and track menu offer like,
  dislike and clear. Rating tooltips and details show exact scores, and
  conflict details show origins and let you choose how to resolve each
  conflict. Release ratings stay with the selected release.

- Isolated Core profiles import and browse MPD metadata within the selected
  generation. MPD imports keep the previous catalog available until the
  replacement is complete and allow other library edits during import.

- The app and CLI accept an existing Core and History pair under an explicit
  isolated state root. Portable recording, file and occurrence IDs are
  available in status, queue and search replies. Queue jumps can require the
  revision seen by the caller. MPRIS distinguishes repeated queue occurrences
  and exposes opaque service references in place of stream URLs.
- In isolated Core profiles, `muzaiten` can target portable keys for
  playback and annotations. Offline search, genre, taste, learning and
  duplicate-copy commands use the selected stores.
- Native catalogue layouts support explicit queue, playback, rating,
  preference and declared invocation buttons. Input prompts accept bounded
  plain text. Actions require the active page, account and approved subject.

- Extension playback leases, durable schema-3 reporting, and typed library
  access (`lease`, `library.read`, `library.command`, and optional-only
  `library.files`):
  - `media.resolve` carries portable occurrence IDs, connection scope, resolve
    purpose (`play`, `prepare-next`, `revalidate`), and per-track rendition
    policies (`best` vs `strict`), returning ephemeral live-only leases,
    loopback-restricted gateway or HTTPS handles, actual renditions, artwork
    references, source attribution, and non-secret report context without
    persisting or leaking stream URLs or secrets.
  - Full lease lifecycle with host release (`lease.release`), extension and
    host invalidation (`lease.invalidated`, sign-out, connection change,
    quality change, disable), explicit service advance and long-pause
    revalidation, and active-lease liveness. Resolutions keep the occurrence's
    account and quality policy. Endpoint return and stream recovery verify
    service handles at reopen, including handles issued without a lease.
    The player preserves seeks made while paused or waiting for a replacement.
    Revocation and quality changes withdraw service streams waiting for
    output or starting playback. Canceled or
    timed-out resolutions release matching late leases.
  - Commit reportable starts before opening playback and acknowledge only
    rows delivered in the current account binding. Durable events carry a
    session-local correlation. Selected History records completed listens
    during extension metadata outages. Listens from durably admitted sessions
    carry a private correlation for recovery after an interrupted write.
  - Bound library read windows and replies, retire canceled queued reads, and
    report ownership lookup failures. Preserve committed enqueues across
    interrupted acknowledgements, helper cancellation, replay and autosave.
  - Upgraded `state/extensions.sqlite` cleanly to schema 3 (atomic 1->2->3 and
    2->3 migrations with unacknowledged-row preservation verification),
    recording connection, occurrence, lease, rendition, failed-resolve facts,
    output-switch session continuity, gapless spurious-seek suppression, and
    listen-to-outbox-session correlation. Local outbox failure blocks new
    reportable extension playback admission, while upstream/helper failure
    never stops active playback. Disabling ends affected provider playback,
    records final facts locally, closes leases, stops the helper, and preserves
    the outbox without contacting the disabled helper while unrelated local
    playback continues.
  - Typed, paged `library.read` (`sources`, `personal`, `queue-occurrences`,
    with `library.files` required for file locators) and coordinator-backed
    `library.command` (`enqueue`, `propose-link` landing strictly as
    `candidate` with private evidence, revision preconditions, and
    `operation_id` idempotency). `operations` and `ui.surface` remain reserved
    and unadvertised.

- Explicitly selected isolated Core generations store completed listens, play
  events and record-only playback telemetry in their paired History store.
  Completed listens preserve the held queue occurrence, including a place
  removed during playback.
  The Listening History panel uses portable listen IDs for per-destination
  scrobble delivery. ListenBrainz backfill preserves distinct provider rows
  and Last.fm counts remain aggregates.

- Isolated Core generations persist the current queue, named saves, and
  automatic and radio snapshots with separate occurrence identities.
  Playlist-sourced queues can mirror additions to their Core playlist.
  Playback can use an eligible alternative local copy when the original is
  unavailable.
- An in-flight stream start follows its queue occurrence through edits.
  Service successors advance through the player's authority checks.

- An explicitly selected isolated Core generation stores playlists with
  stable occurrence IDs, saved order history, live recording ratings and
  local file resolution. Playlist edits preserve repeated recordings and
  unavailable items through rescans and restarts.

- Completed local-file tag reads can produce checked private music-data
  observations with host-assigned identities. Performer and album credits,
  release positions, and stated identifiers keep their own subjects. The
  private export carries unresolved TagLib properties and exact rating
  strings alongside the typed fields. The local capture retains all properties.
- The isolated Core scanner stores private placements, current tag captures
  and source bindings. File and recording identities persist through retags
  and restarts. A playable local source follows committed presence and its
  accepted recording or edition binding. A scan scheduled with both a parent
  and a nested source visits the parent once regardless of selection order.

- Library Explorer in an explicitly selected isolated desktop shows local
  Core placements and their captured tags. Copies and colliding edition
  names keep distinct file identities through selection and activation.

- The artist sidebar, album grid, track table and Music Explorer can
  browse an explicitly selected isolated Core library. Same-name artists
  and editions keep distinct selection identities. A release counts its
  slots once and lists the available local copies for individual selection.
  Fresh file-tag observations from the same album and directory can appear
  together without acquiring a shared release identity. Unchanged scans
  reuse the catalogue projection and folded search index.
- Global search and the playlist picker can read an explicitly selected
  Core catalogue alongside enabled MPD sources. Core search results keep
  their exact file and edition coordinates for playback, queueing and
  ratings. Each selected generation has its own disposable search cache.

- The isolated scanner applies named, reversible identifier, recording,
  move and local restoration decisions. Verified moves and restorations
  can supply a playable source for the original recording and edition
  while preserving occurrence and listen identities. Recording decisions
  use the roots relevant to each identifier. Large reevaluation queues
  advance in pages, and grouped writes remain subject to the revision limit.
- The isolated Core scanner preserves exact file ratings and their raw tag
  values across restart, including zero, blanks and conflicting values.
  A private staging primitive verifies exact set or clear operations on
  qualified FLAC, MP3 and Opus files against their original metadata and
  audio bytes. Opus captures keep first-stream fields separate from
  qualified whole-file ratings.
- Direct recording ratings in the isolated runtime commit exact Core
  revisions and guarded per-file mirror intents together. The file worker
  verifies set and clear operations, preserves supported source metadata,
  and reconciles interrupted publication in the same installation. The
  pending rating writes dialog shows file outcomes and offers explicit
  Apply and Keep file for individual rows. Rating edits check the selected
  file identity and ask for a fresh selection when a view has only a path.
  The recording copies review covers newly bound and restored files.
  A recording split leaves file bytes intact and offers a separate,
  attributable correction. Verified writes retain the raw rating fields
  for correction and retire their proven temporary originals. Core
  schema 12 preserves the binding and scanner state from Core schema 11.

- The isolated runtime can resolve an occurrence and its upcoming sources
  from a Core-published snapshot of accepted bindings. Source decisions
  honor the original listing, any stored connection, edition pins, local
  files and service preferences. Core schema 7 keeps the accepted-source
  projection with each write so a normal startup can load it directly.

- The isolated catalogue runtime admits explicitly selected results as private
  Core observations. Account-scoped subject, listing and artist IDs persist
  across restarts, and a retry returns the original observation receipt.
- The isolated Core/History reader resolves listen binding and exposes
  filtered and whole-library recording counts at a verified paired cut.
  History indexes keep repetitions, reversible aliases, trust and
  qualification distinct. Filtered counts use lineage and recording
  aggregates for independent trusted bindings and exclusion marks.

- The isolated domain coordinator recovers mixed Core and History
  observations by stable operation ID, propagates Core invalidations to
  affected listens, and opens a paired SQLite read cut. Pending operations
  recover on startup, and quarantined operations and stale companions
  produce explicit incomplete or recovery outcomes.

- The isolated domain coordinator gives online and offline callers one
  exclusive generation lease. Catalogue admission, separate rating and
  preference edits, origin trust changes and native plays commit with
  durable single-store retry outcomes.

- The isolated History store retains listens, their original timestamps,
  evidence and assertion revisions. Native plays commit with durable retry
  outcomes, and readers can page a lineage at a pinned frontier.
- Browse, search and inspect an approved extension catalogue from the
  Extensions menu. Destinations resume retained accounts on demand and
  provide keyboard navigation and access to account and operation status.
- Extension catalogue rows, item details and presentation headers show
  verified artwork for the active account. Covers load around the visible
  area and share the existing private artwork cache budget.
- Native callers can prepare private Core observations for explicitly
  selected live catalogue results with supplied identity assignments.
  Browsing stays read-only, and release tracks require verified ownership.

- The isolated Core store provides grouped ratings and preferences, citation
  status, recording sources, identifier lookup and metadata views. It retains
  the original assertions and observation provenance across trust changes
  and alias splits.

- Approved extensions can provide typed catalogue pages, search and item
  details to native callers. Continuations stay with the live navigation
  and account. Results preserve source credits and per-item metadata and
  carry artwork descriptors for native consumers.
- Approved extensions can supply PNG and JPEG artwork for a live catalogue
  result. The host checks image bytes and decode limits before delivering a
  temporary image to the native caller.

- Scrobblers can move existing Last.fm sessions and ListenBrainz-compatible
  tokens to verified private storage while keeping the legacy settings copy.
  New credentials use the system keyring, shared passphrase vault or explicit
  session memory. Credentials, tests, disconnect and backfill follow each
  destination’s storage and delivery state.
  Confirmed custom destination removal continues after the manager closes and
  reports incomplete cleanup when reopened. Disconnect keeps pending listens.

- The development music-data adapter imports whole MZT and MHM documents into
  private transactional state and exports a selected playlist as private or
  sharing MZT. Selected MHM exports preserve listens, annotations and their
  supporting records. Sharing applies independent personal and unclassified
  admissions and checks recording provenance across the store. Imports
  preserve portable identities and history, join compatible disclosures, and
  retain conflicting entity observations as claims.

- The native music-data adapter queries committed holdings for trusted claim
  heads, canonical alias groups, ratings, preferences, citation basis,
  sources and direct similar covers. Views retain concurrent heads and
  foreign attribution.
- Native music-data views report listen bindings, scoped play counts, and
  whole-library recording counts. Identifier lookup keeps shared codes
  ambiguous across independent subjects. Metadata selection reports source
  lineage, per-field provenance, and conflicts. These development queries
  read committed adapter state without changing portable records.
- The native `mdm-conform write` command commits trusted annotation edits
  across concrete alias keys in one transaction. Client edit IDs replay
  the same revisions across restarts and alias changes. Selected history
  exports carry the original keys, causal parents, and citations.
- The native `mdm-conform` tool builds and dumps lossless diagnostic twins,
  extracts one active playlist or queue from a verified Music Library Bundle
  chain, and projects MZT and MHM files for sharing. File outputs are verified
  before publication and protect existing destinations.
- Approved extensions can guide sign-in from the Extensions dialog with
  scoped native prompts, masked input, device codes and user-approved browser
  actions. Each prompt belongs to the active local connection.

- Approved extensions can store credentials for the current local connection
  in the OS keyring, a local encrypted passphrase vault or session memory.
  The Extensions dialog manages vault creation, unlock and lock, and reports
  verified transfers and conflicts slot by slot.

- Extensions can request separately approved optional capabilities and open
  private account connections. The Extensions dialog and `muzaiten` show
  grants, capability readiness, connection state and pending or unknown work.
  Scheduled wakes survive restart and wait while the helper is disabled.

- Internal Qt-free music-data encoding primitives handle TypeIDs, canonical
  CBOR records, diagnostic JSON twins, and bounded Zstandard frames for MZT,
  MHM and Music Library Bundle.

- Optional Extensions run as separately shipped helper processes with a
  versioned JSONL protocol, explicit enablement, fingerprint approval, queue
  actions, media resolution and a status dialog and CLI. Provider clients own
  their credentials and network behavior.
- Playback sessions carry stable event identities through an acknowledged,
  persistent extension outbox. Pending reports survive disabling and crashes;
  timing identifies its rendered-progress estimate and excludes seek jumps.

- Search takes fzf's whole-word and OR operators, in plain and fuzzy mode,
  in the library search, panel search and `muzaiten search`. A term
  quoted at both ends matches whole words only: `'night'` finds 8,678 tracks
  of a 100,000-track library where `night` also finds `Midnight` (15,312).
  `!`, `^`, `$` and field prefixes combine with it (`^'the'`,
  `'artist:can'`). A lone `|` ORs the terms beside it, binding tighter than
  the AND between terms, so `^core go$ | rb$ | py$` reads as in fzf and
  `love | night` finds 21,340 tracks. Both used to be read as literal text
  and found nothing. Queries without them return the same results as
  before, and the index answers both exactly as the per-track matcher does.

### Changed

- Replaced `Qt6::Gui` (`QImage`, `QImageReader`, `QPainter`) in
  `muzaiten_artwork` with headless native PNG (`libpng`), JPEG
  (`libjpeg-turbo`), built-in BMP, and optional WebP (`libwebp`), JPEG XL
  (`libjxl`), TIFF (`libtiff-4`), and GIF (`giflib`) decoders enforcing
  header-first dimension and pixel-byte bounds (`16384` px / `128 MiB`), smooth
  square scaling, opaque RGB-only PNG encoding, and headless PNG-blob cache
  lookups, allowing `muzaiten-runtime` to link artwork resolution directly
  while remaining strictly headless.

- Isolated Core playlists use **Import portable data…**, the selector's **i**
  shortcut and single-file drops to import MZT, MHM and MLB. Foreign playlists
  can be converted in Mahaf. The default legacy generation still accepts
  pasted tracklists, legacy playlist files and YouTube playlist URLs.

- The desktop, CLI and feature tools bind their store profile before opening
  databases. Requests for an unavailable store generation fail before
  startup or offline commands can touch a store.

- The desktop uses queued commands and snapshots from a headless runtime.
  PlayerCore and its playback backend share a runtime thread to preserve
  gapless ordering. Library and history work uses owned worker connections,
  and settings use a shared cache with coalesced writes and explicit failure
  reporting. Window release does not own runtime service shutdown.
- The core excludes Qt Gui, Widgets and Multimedia from its link dependencies;
  artwork belongs to the front end and Qt playback to a separate test target.

- Search folds each batch of tracks on up to 12 threads, so building the
  index takes about half the time: a cold start on a 100,000-track
  mixed-script library is fully searchable in 1.6 s instead of 3.4 s, its first
  results arrive in 0.05 s instead of 0.1 s, and the background refresh after
  one edited track finishes in 1.3 s instead of 3.3 s (16-core machine under
  load). The built index is byte-for-byte the same.
- Radio sessions are prepared on a background worker with their own read-only
  connections, so Start Radio, artist radio, mixes, taste seeds, Radio shuffle
  and resuming a saved session no longer freeze the window while the
  library-wide song identity pass and candidate pool are built (over a second
  on a 100,000-track library). Artist radio, mixes and taste seeds keep the
  current queue and session, with the `Loading radio` indicator showing, until
  the new session is ready; a start that cannot produce one reports it in the
  status bar and changes nothing. A later start or Stop discards a preparation
  still running, so a discarded preparation never plays or records picks. A
  library change during a preparation prepares it once more; a library that
  keeps changing (a first import) still starts, with the seed, the artist's
  opening track and the opening picks checked against the current library. Picks and their
  explanations are the same as before for the same seed and library.
- `muzaiten start-artist-radio`, `start-mix` and `start-taste-radio` reply
  once the background preparation finishes, with the same words as before, or
  `canceled` when another start or `stop-radio` replaced the request first.
- The listening history settles its write-ahead log when it opens at startup,
  so the first radio start of a session no longer pauses the window while that
  log is created and synced to disk. Recording the opening picks on a busy
  disk took a median 21 ms and up to 62 ms; it takes about 1 ms (100,000-track
  library). The first play event, listen or rating of a session gains the
  same.
- The playlists store settles its write-ahead log at startup too, so the first
  playlist edit of a session no longer waits for that log to be created and
  synced: it took a median 7.2 ms, and 61 ms (up to 126 ms) on a busy disk; it
  takes under 0.4 ms.
- The settings and listening history stores copy their write-ahead logs into
  the database on a background thread. About once every 1,000 settings writes
  (volume drags, queue and playback-position saves), 470 radio picks or 250
  play events, the write that crossed the log's size limit used to pause the
  window while the log was copied and synced: radio batches and volume drags
  at that point took up to 26 ms, and up to 1 s and 3.6 s on a busy disk. They
  take about 1 ms, at most 7 ms on a busy disk (100,000-track library). The
  log is synced to disk at least as often as before.
- The library's write-ahead log gets the same treatment: it is settled at
  startup and copied into the database on the background thread, while a
  scan's own writer keeps copying after its commits. Rating at ten ratings a
  second on a 100,000-track library, about every 270 ratings the rating that
  crossed the log's size limit, or the one after it, took a median 9 ms (up to
  1.2 s), and 104 ms (up to 0.6 s) on a busy disk; it takes 0.2 ms, at most
  0.8 ms. The session's first rating no longer syncs a new log: a median
  16 ms becomes 8.5 ms, the rest being reads of cold library pages, and on a
  busy disk 60 ms (up to 2 s) becomes 8 ms (up to 18 ms). Startup takes over
  that sync instead (a median 8 ms longer, 46 ms on a busy disk). A rating
  made while the background copy syncs the log to disk still waits for that
  sync. A 100,000-file scan takes the same time and leaves the same library,
  and with ratings made during it the log peaks no higher than before
  (median 69 MB, at most 129 MB, against 71 MB and 331 MB).

- Playlist import reads files and parses editor text in the background, reuses
  unchanged parsed entries for matching, and discards outdated results after
  edits, another request or dialog closure. A loaded file is counted in the
  format its extension selects, the same entries a command-line import of that
  file produces, and Match imports exactly those entries until the text is
  edited.
- Import-dialog matching opens the library read-only. A missing library
  database is reported as an import error instead of being created empty.
- Closing the import dialog never waits for its background work. Reading,
  parsing, building the match index and matching stop on their own shortly
  after, and quitting the app waits for any of them still stopping before it
  shuts down.
- Dialog imports accept up to 4 MiB per file, 25,000 text lines and 10,000
  entries, with a clear split-file message for larger input. Edited text has a
  4,194,304-code-unit limit (UTF-16); a failed load preserves the current editor text.
- The playlist import preview lists every line when matching starts and fills
  rows in place, and it sizes its status column once per match. Matching no
  longer re-lays out the whole preview for each resolved line, which stalled
  the window on large playlists.
- Candidate pickers open when the **Resolved to** cell is edited, so large
  ambiguous imports render without creating a widget for every row. Selected
  paths, clearing a match and leaving it as-is retain their import semantics.

### Fixed

- One or two stars count against a song in Radio. They used to make it more
  likely than a song without a rating, with the reason "you rate it highly".
  Radio now names **a low rating** instead. Three stars and more count as before.
- After a restart, a song from your library starts at its saved place. Its
  first moments were heard before the jump.
- A scan that finds many new or changed files looks at the folders once more
  and then finishes its work on moved songs and identical copies. That used to
  wait for the next scan.
- `--help` or `-h` after any `muzaiten` command shows help and does nothing
  else. `muzaiten queue-clear --help` cleared the queue. A command that takes no
  values refuses extra words with an error instead of ignoring them.
- Songs whose file or folder was renamed are listed once after a scan, under
  their album with title, artists and dates. They were listed twice, the second
  time under **Unknown release**, and a new rating was refused with "The selected
  recording binding changed". Libraries that show this are repaired at the next
  start, without a scan.
- A song keeps its rating when its folder gets an earlier name back and is then
  renamed once more.
- **Files** shows the rating of a renamed song. It showed the rating in the file,
  or none.
- Correcting the track number of a renamed song keeps it listed once.
- Songs in files above 32 MiB also keep their rating, listens and playlist places
  when you rename or move them on the same drive and scan again.
- The player starts right away after it was killed in the first moment of an
  earlier start. An empty lock file refused every start for about 30 seconds.
- After an older library is upgraded, its songs can be browsed, searched,
  played, rated, liked, disliked and used for Radio and playlists before the
  first scan. A song whose file is found changed or missing when its turn is
  prepared is skipped with a message that says what to do. Songs on a drive
  that was offline during the upgrade play as soon as it is back, or after
  another scan if one ran without the drive. A scan keeps their ratings,
  playlists and history.
- Extensions Manager shows whether a release is signed from the player's own
  signature check. The header reads **Signed, managed**, **Unverified, managed**
  or **Unverified, local**. New **Publisher** and **Signing key** rows show who
  a release says it is from and which key signed it. A name the player has not
  verified is marked **Unverified**, and so is a managed extension whose files
  changed after installation. Screen readers and `muzaiten extensions status`
  report the same check.
- Building from source works with the headers of glibc 2.44.
- Radio's hover card says **Radio pick** once, and Search counts one match as
  "1 match".
- The preferred folder in search ranking works for a folder whose name has more
  than one spelling, such as Björk or 坂本龍一. The rule had no effect there.
- Search highlights cover the tone marks, vowel points and silent letters of
  the matched text, as in Thai and pointed Hebrew.
- Honor Play/Pause during a seek just after an extension track starts.
  The command could leave the track playing.
- Release streaming capacity when a prepared track replaces another
  stream or an extension is disabled. A stale read reservation could
  prevent the next track from preloading.
- Report one error for a failed extension stream. Late errors from a
  discarded source are ignored during a retry.
- Files remembers your scroll position and selection in Places, Columns
  and Covers when you go back, forward, up, use the path bar or reopen a
  folder, including folders that load in several pages.
- The highlight in Files and Search stays in place while you scroll. Files
  shows none until you choose a row, and Enter waits for that choice.
  Search highlights the first result, which Enter queues while it is in
  view. Keyboard navigation starts at the first visible item.

- Playback timing reports the first rendered audio even when the sink
  finishes its first buffer while switching to Playing.
- Short extension streams can finish playing when the decoder consumes the
  final bytes before the HTTP response closes. Playback could stall while
  starting the track or waiting for the next one.
- Keep the requested position and play state when reloading a track just
  as playback starts. On native PipeWire, a quick pause and resume could
  leave the track paused or report a seek error.
- Let `instance --wait` and `startup --wait` connect when the desktop
  creates its control socket just before it starts listening.
- Keep the player responsive while audio starts up. You can pause, stop,
  seek or choose another track before the first song starts.
- The window and its player no longer lose each other. If the player stops,
  the window says so and offers to start it, a crashed player restarts by
  itself, and a window reconnects when a separately started player returns.
  Launching Muzaiten again always brings up a working window, including when
  the running one was hidden in the tray and its player was gone. A window
  hidden in the tray exits when its own player is stopped.
- If you reopen Muzaiten while the previous player is still closing,
  the new window waits for the profile and starts a player automatically.
  A window that times out while quitting lets its player finish shutting down.
- Retry slow extension helpers automatically when they miss the five-second
  startup deadline. A restored track can load at its saved position without
  restarting Muzaiten. Paused tracks stay paused and keep their saved
  position if the helper still fails to start.
- Keep the player responsive when Umber connects, saves a queue or
  replaces the current queue. Listing saved queues reads names and counts.
  Opening a queue loads only its tracks.
- Filter **Listening history** quickly in long histories. The first filter
  builds a text index. Refining the filter or paging through matches reuses
  the index until the history changes.
- Keep cached queue titles visible in the Umber sidebar while **Play Next**
  and other edits refresh the queue. Cached rows ignore input during the refresh.
- Align scrobbler statuses and queued counts across rows. **Resume scrobbling**
  appears only for enabled destinations with a credential and an error.
  Turning a destination back on clears the previous error indicator.
- Show “Could not open the audio output. Another application is using it.”
  for a busy output on local tracks and streams. Keep the message and the
  **Take over** offer if a stream error follows the output failure.
- Load existing Classic Umber F9 spatial pins across restarts without showing
  the overlay until F9 is pressed, save `pins.json` atomically, preserve
  unsaved notes to a sibling recovery file on external conflicts, refuse to
  overwrite corrupt or unreadable pin files, and use unique timestamped
  `.jxl`/`.umbf` capture filenames so earlier captures are never clobbered.

- Keep the playing copy of a repeated track and its unchanged successor when
  resetting a linked queue. Applying a removal preserves the other copies
  and their playlist notes.

- Refuse stale moves, incomplete Queue and playlist pastes, partial Search
  batches and attempts to replace the Queue with an unavailable playlist.
- Keep the playing copy of a repeated track when a runtime client edits
  the queue using its occurrence IDs. Reject incomplete derived replacements
  before changing the queue.
- Preserve the selected skin when reopening and saving a workspace.
- `muzaiten gui --help` distinguishes shared options from Qt-only and
  Umber-only options and explains when each desktop starts a runtime.

- Quitting during startup preserves saved playback, queue and pending
  extension reports. Source index reuse checks the committed catalogue
  revision, including changes to local file availability.

- When an extension stream times out before or during playback, the queue pauses on the affected row and shows the reason. Seeking gives the stream a fresh delivery deadline. Repeated Play or Pause commands preserve the current stream. Another row can be played immediately.

- A selected catalogue starts with a header-only History WAL and a stale
  shared-memory index, or with a committed History WAL whose index is
  missing after a restore. Startup reports identify the database and
  SQLite result when a database inspection fails.

- Playlist match editing confirms the highlighted result with Enter and displays original candidates in their saved order. Private playlist exports retain legacy match evidence. Adopted libraries can recover it from their reviewed migration source.

- The local artist sidebar can display large scanned libraries. Album and
  track navigation preserve the selected release and file identities.
- Loading queue flags uses the library reader so Play, Pause and local
  commands remain available while the window opens.

- A directory read error reports the affected path and allows readable files
  to finish indexing. Playing a pending Library Explorer file reads its
  metadata and starts the selected file after verification.
- Migrated local playlist and queue entries can use their verified original
  files while retaining their ratings, listens, and occurrence IDs.

- Legacy library preparation can stage up to 2 GiB of converted records on disk
  and preserves entries written as approximate matches by the playlist database.

- ListenBrainz backfill preserves same-second provider observations across
  both store generations, including rows that share a timestamp, artist and
  title with a local listen. Legacy History 9 retains prior rows with their
  original local IDs. Backfill replays overlapping pages without duplicating
  identified observations or scheduling outgoing scrobbles.

- The isolated scanner marks a missing or unexpectedly empty source
  unavailable without removing its placements. Playback can use an
  eligible alternative, and a healthy unchanged return needs no tag reread.
- Reordering or editing unambiguous file credits preserves each person's
  local identity. An affirmative track-position correction withdraws
  an obsolete scanner-owned binding when the scanner is its sole
  supporter. Native and exported source views retain independent support.

- A multi-source scan visits nested directories once regardless of the
  order in which their roots were selected.
- A previously populated source that appears empty leaves its tracks and
  playlist entries intact and reports the source as unavailable. A missing
  file that returns with unchanged size and modification time is restored
  without rereading its tags. Active queue entries and playlist matches
  marked missing by scanning regain availability in place.
- Ordinary scans repair playlist availability after an interrupted or refused
  playlist write, preserving duplicate entries and manual edits.
- Rejecting an invalid history event does not report an unclean persistence
  flush at shutdown. Earlier storage failures remain visible until a write
  succeeds.
- Adding tracks to a playlist one at a time let its write-ahead log grow until
  the app closed, because each addition kept a read open across its write and
  SQLite skipped every checkpoint: 2,000 additions grew it to about 25 MB. It
  stays near SQLite's limit of about 4 MB.
- An MPD import that began while a scan or a window edit was saving to the
  library failed with `database is locked`; it waits for that save instead.
- Library shuffle pulls a library track on the configured share of steps when
  a track ends, as it does on Next. With gapless playback a natural end pulled
  on only the square of that share (9% of steps at 30%), because the step
  rolled its chance twice. Each step now rolls once and draws its library
  track once, while the previous track plays, and that track is the one that
  plays: a pulling step on a 100,000-track library runs one random-track query
  on the window's thread instead of two (a median of 35 to 42 ms instead of 55
  to 82 ms, 16-core machine under load). Radio shuffle likewise asks the radio engine once per step and
  plays the pick it prepared. A prepared pull is set aside, and the step
  decides afresh, when the queue, the shuffle mode or its chance changes
  first, or the track goes missing. Next under shuffle still picks a fresh
  queue row.
- Fuzzy search returns what fzf's matcher matches under fzf's operator
  rules. `!term` excludes tracks containing the text exactly, as in fzf
  (`!ik` keeps 91,672 of 100,000 tracks instead of 79,205), `!'term`
  excludes fuzzy matches, and `^` and `$` anchor exactly instead of being
  ignored (`^gold` finds 3,919 tracks instead of 16,339). Panel search in
  fuzzy mode matches a path inside one folder or file name, like the
  library search, instead of across folders. The per-track matcher the
  index is checked against disagreed with the index on 1,030 of 6,000
  sampled fuzzy queries on a 100,000-track mixed-script library, through
  the folder rule; the two agree on every query. Plain mode results are
  unchanged.
- A feature store written before radio's content-group index existed gains the
  index when the app starts, without an audio analysis run. The app runs
  `muzaiten features indexes` in the background, a command that adds a
  store's missing indexes under the writer lock and changes no rows; until
  then each radio pick on a large library scanned the store's file table, so
  a refill of fifteen held the window for about a third of a second.
  `muzaiten features status` lists missing indexes under `missing_indexes`.

### Developer tooling

- Optional build-time Last.fm application credentials (`MUZAITEN_LASTFM_API_KEY`
  and `MUZAITEN_LASTFM_SHARED_SECRET`) are now read only from the configure
  environment (never `-D` cache arguments or `CMakeCache.txt`), written to an
  owner-only `private/LastFmBuildCredentials.h` header consumed exclusively by
  `muzaiten_lastfm_credentials` without `ccache`, and cleared from build and
  packaging environments after configure. Reconfiguring an older build directory
  scrubs legacy cached credential entries and any legacy public generated header
  while preserving unrelated cache variables, and exposes only a boolean status
  (`MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED`) to cache diagnostics.
- `bench_search --synthesize FILE --tracks N` writes a deterministic
  mixed-script library, and `--cold-build` and `--refresh` profile a cold
  index build and a background refresh against such a copy.
- `make build` uses ccache when it is installed, with the checkout as its base
  directory, so the main checkout and every git worktree share compiled
  objects; a new worktree compiles little beyond what its branch changed.
  CMake no longer scans sources for C++ modules (the project has none), which
  removed a preprocessor pass per file and the flags that made objects
  uncacheable. Debug info and `__FILE__` record paths relative to the
  checkout, tests no longer compile in Qt Test's absolute directories, and the
  embedded Last.fm credentials reach the code through a generated header, so
  only the two files that use them depend on their values.
- `make test` runs the suite on a private D-Bus session when `dbus-run-session`
  is installed, so test instances never appear as media players in the
  desktop's media controls. `TEST_BUS=` runs it on the current session.
- Test binaries draw offscreen even when run directly from a desktop shell,
  so a failing test cannot open windows or modal dialogs on the desktop.
  `MUZAITEN_TEST_DISPLAY=1` keeps the platform the shell provides.

### Artwork

- Bound persistent artwork by a payload budget with LRU eviction. The budget
  is a local setting (`artwork.cacheBudgetBytes` in `state.sqlite`); while it
  is unset, the cache uses a budget recommended for this library: every
  album's grid cover at the grid's current size, plus recent now-playing art
  and headroom, at most a quarter of the free space on the cache volume. The
  main file may grow to 1.5 times the budget. A lowered budget is enforced in
  batches without a restart. Reclaim unused SQLite pages in batches on the
  artwork worker. A cache file from before retention is replaced by an empty
  one on first start rather than rebuilt, so neither that start nor a quit
  during it waits on a rewrite of gigabytes; requests still queued at quit
  are dropped. Evicted covers regenerate on demand; oversized covers and
  cache write failures still return source artwork. Cache writes and
  reclamation pause while a reader holds the WAL at 64 MiB or more.
- `View > Artwork cache…` shows the covers cached and their size on disk,
  the album count and the recommended budget with a one-line reason, and sets
  the budget in MiB or back to the recommendation. A budget below the
  recommendation is flagged, since covers that do not fit regenerate while
  scrolling.
- Render covers at the size each view draws them. The album grid and Music
  Explorer request their tile's art size in device pixels, rounded up to a
  ladder of square sizes (128, 192, 256, 384, 512 px and up), so covers are
  sharp on HiDPI screens and a grid cover takes about 30 to 100 KiB instead
  of about 1.2 MiB. `View > Album art resolution…` sets only the now-playing
  art in the right sidebar and player bar.
- Another process writing the artwork cache delays cache writes instead of
  turning the cache off for the run. Hit recency is written once per worker
  turn and the WAL is checkpointed when the worker goes idle, which cuts the
  disk writes of scrolling a grid.

### Radio

- Selected catalogue generations supply local radio and shuffle candidates,
  per-copy taste flags and pins, ratings, and listening affinity from their
  Core and History stores. Taste export and weight learning can use the same
  selected generation. Radio uses ratings and forgets listening behavior
  for accepted recordings, including recordings bound through edition slots.

- With a radio batch size of 1, each pick is chosen once, while the previous
  track plays, and that pick is the one that plays when the track ends or Next
  is pressed. Radio previously chose a second pick at that moment and played
  it instead, so radio history recorded picks that never played, those picks
  still counted against the artist, album and repeat limits, and a session
  could stop early with candidates left. A pick that does not play, because
  the queue or the session's settings changed first or the track was marked
  Never play on radio, leaves no trace.
### Analysis

- `muzaiten features refresh` keeps one copy of each decoded track: it hashes
  ffmpeg's output and stores the samples as they arrive, instead of buffering
  the whole stream and copying it. One 60-minute track at one job peaks at
  about 0.5 GB of analyzer memory instead of 1.2 GB; decode hashes and
  features are byte-identical.
- Native analysis admits decoded audio under a memory budget
  (`--decode-budget`, or the `analysis.decodeBudgetBytes` setting). Each track
  reserves its decoded PCM and analysis buffers before it decodes, so long
  tracks queue instead of decoding side by side; a track larger than the whole
  budget runs alone rather than being skipped. A hard per-track ceiling
  (`--decode-ceiling`, or `analysis.decodeCeilingBytes`) stops a runaway stream
  and records the file as `oversized` with no identity or features. A stop
  request interrupts in-flight decodes, which the next refresh analyzes again,
  and the analyzer frees an hour-long track's mel buffers when the track ends.
  The scan JSON gains a `decode_budget` object. The budget defaults to 1 GiB
  and the ceiling to 2 GiB of PCM (about 6.8 hours): at eight jobs a folder
  with a three-hour and two hour-long tracks peaks at 1.4 GB instead of
  3.4 GB, and ordinary tracks analyze as fast as before.
### Scanning

- Scans and the background metadata fill save to the library on a background
  writer with its own connection, so the window no longer freezes while a scan
  adds its new files: on a fresh 100,000-file scan the longest window stall
  drops from a median 5.5 s (worst 6.9 s) to 6 ms (worst 13 ms), and a 10,000-file
  scan from 0.6 s to 3 ms. Median scan time is shorter (0.86x on
  100,000 files, 0.81x on 10,000, 0.83x for a rescan of a known 100,000-track
  library; loaded 16-core machine) and the resulting library is the same. New
  files are saved in chunks of 512, so a rating or playlist edit made during a
  scan waits at most for one chunk, and the write-ahead log of a fresh
  100,000-file scan peaks at about 6 MB instead of 150 MB.
- Scans and the background metadata fill wait for each tag batch to be saved
  before passing on the next, so a stalled window holds at most two batches
  instead of every result of the scan.
- A placeholder or tag batch the library database rejects stops the scan or
  fill with one status-bar error instead of a warning dialog per batch. The
  scan is not reported complete, skips missing-file detection and records the
  error on its source directory; a stopped fill waits for the next scan.
- A scan reads the library's known tracks on its own thread over a read-only
  connection, so starting a scan of a large library no longer stalls the
  window. A failed read still ends the scan before enumeration with one error.

### Fixed: playback and queue

- A song that starts on PipeWire can no longer freeze the player when PipeWire
  connects it very quickly.
- On PipeWire a song no longer plays too fast or too slow when it follows one
  with another sample rate. Songs with different sample rates, channels or bit
  depths start one after the other, and the others still join without a gap.
- A damaged file counts as one failed song and gives one error message.
- Early jumps in a song take effect, also in a streamed song that has just
  started, and changing the output keeps the listening position.
- Pausing just before the next song, or while a service loads one, keeps the
  song ready to resume. Play/Pause also acts on a song that is being fetched.
- A damaged song is passed over instead of stopping the queue. The player stops
  after five in a row. A broken next song no longer cuts off the current one.
- A stream recovers when its connection and the first retry go silent, and a
  short streamed song that has fully arrived joins the next without a gap.
- The player starts when PipeWire is not running and no longer freezes when a
  paused song leaves it. A stuck audio shutdown does not block later playback.
- When the selected output cannot be used, a retry never sends the sound to
  another one. A busy exclusive output reports an error.
- Pausing native DSD frees the audio device, and the song keeps its place while
  the device reconnects. After you approve a takeover the song resumes there.
- ReplayGain uses the chosen mode and preamp, with track gain as the default.
- Changing read-ahead during a song does not interrupt it.
- The player keeps volume, repeat and shuffle when the saved queue cannot be
  read.
- **Play next** keeps the order you asked for with shuffle on. **Next** starts a
  new queue with shuffle or Repeat all on, and **Previous** skips missing files.
- Undoing **Clear queue** brings back the songs, the playlist link and pending
  edits. A queue you saved by name stays in the list after you restore it, and
  a restored queue starts at its saved song with current ratings and tags.
- When Radio or another collection replaces an edited playlist queue, the edits
  can be restored from the saved queues.
- If the player refuses songs from the queue, the playlist keeps its own songs.
- Media keys and desktop controls follow seeks, repeats and buffering, show
  file names in older encodings, and offer Next where the queue goes on.

### Fixed: library, scanning and tags

- A song that is moved, renamed or retagged keeps its rating and listening
  history in more cases: large folders, moves between source folders, FLAC files
  rewritten by a tag editor, and files whose audio alone still matches.
- A scan continues while playlists are edited, tries songs again that it could
  not open, and keeps a song waiting when its drive goes away before it is
  saved. One offline folder does not hold back the others.
- Scans read large embedded pictures and track and disc totals, and skip the
  companion files of macOS and temporary copies.
- Ratings are written to more MP3, Ogg and FLAC files and drives. Other tags,
  permissions and attributes stay, and a file that refuses the rating is left as
  it was.
  A song that another program changes or replaces meanwhile keeps that change,
  and its rating waits. The access rules of the folder are not added to the song.
- Albums can be rated on the new storage, and album ratings from an older
  library are shown.
- Each genre in a tag is listed separately on the new storage.
- Large song lists sort by artist, length, rating and date added. The selection
  stays on its songs when the list changes.
- A large selection that changes while it is queued is reported instead of
  queueing the wrong songs.
- Searches use ratings you gave while Search was closed, accept rates such as
  `khz:=44.1`, and leave the library visible when an exclusion is only stars.
- **Remove duplicates** keeps songs that share only a title or a file name.
- Removing or changing many folders, links and preferred copies keeps the
  settings you had, and quick changes to excluded folders do not undo each
  other.
  An excluded folder pattern of the full 256 bytes is saved whole, and a
  longer one is refused with a message.
- MPD imports keep every artist name, read very large libraries folder by
  folder, and place songs without an album artist under their artist.
- On older libraries, excluded folders stay out of shuffle, Radio and genre
  counts, folders that differ only in letter case stay separate, and a rating
  that cannot be saved completely reports an error.

### Fixed: playlists and history

- Exporting a playlist never replaces a file that already exists.
- Playlists imported with full history can be renamed, edited, undone and
  deleted, and their older history keeps pointing at the right songs.
- Creating or replacing a playlist leaves nothing half written when saving
  fails.
- Listens are saved while history is being read, after large removals and
  during exports.
- Portable exports work on phones and network drives without hard links or
  separate permissions, and larger histories can be exported and imported.

### Fixed: scrobbling

- Listens over the daily limit of Last.fm stay queued. One listen that a service
  refuses does not hold back the others.
  An answer from Last.fm that does not say which listens it took marks none of
  them as sent. They are sent again in smaller groups until the answer is clear.
  A listen that Last.fm leaves out without a reason stays pending and is tried
  again later, and the listens after it are still sent.
- ListenBrainz submissions wait out the rate limit and then continue. Joined
  MusicBrainz IDs are sent separately.
- An invalid token changes nothing. A connection test shows why it failed.
- **Disconnect** removes the saved sign-in and reports whether that worked.
  It works for Last.fm too, and says when the connection to the player ended
  before the answer.
- An import from ListenBrainz that stops while it reads many listens of one
  second keeps the ones it already received.
- A song counts once after a restart, a change of output or a seek. Time asleep
  is not counted as listening.

### Fixed: Radio and sound analysis

- **Never pick in radio** and changed exclusions apply to a running session.
  Artists and albums excluded in a taste profile are skipped everywhere.
  That includes the next song that is already prepared and the first song of
  Artist Radio.
  When you start the radio of an excluded artist, only that artist is let in as
  the first song.
- Rediscovery and Deep cuts choose from the whole library. Artist Radio works
  for artists who appear only on compilations.
- Radio uses current ratings, release years and genre aliases, counts a play and
  its listen once, and ignores songs you stopped after a moment.
- Low Novelty and Rating weights are respected, and a restart keeps their
  influence at the same point of the session.
- A tuning profile that cannot be read is copied before it is replaced.
- Analysis works after a library upgrade, keeps the results of songs on a
  disconnected drive, continues past damaged songs and says when `ffmpeg` is
  missing.
- **Force Re-analyze** measures known songs again, also with `--force`.
- A long sound comparison keeps running while it makes progress, and the next
  run finishes one that was interrupted.

### Fixed: window

- The window refreshes its pages after it reconnects to the player, says when it
  is disconnected, and refuses changes that it cannot save.
- Menus act on the song or playlist you opened them for, also when the list or
  the playing song changes meanwhile.
- Finding a queue song in the Library continues while the window loads another
  part of a long queue.
- **Go to album** opens the album of the right artist when the Library was
  filtered to another one.
- Panel sizes, columns and tab order survive an update and are kept for each
  layout. A layout, skin or preference that cannot be saved leaves the previous
  file in place.
  A layout or skin that is a link to another file stays a link, also while that
  file is not available, and keeps its permissions.
- Skin numbers keep their exact value when the skin is saved.
- Deleting a saved queue and resetting **Genre Curation** ask first.
- `Space` and `Alt+Space` in the first Library panel queue the whole group.
  A second group added while the first is loading asks you to try again and
  keeps the first.
- Long names, long tracks and many playlists are shown in full or can be
  scrolled to.
- The window opens again after a reset of the graphics driver while music keeps
  playing, finds fonts in more places, and hides to a tray that answers slowly.
- Screen readers read notices and playback warnings.
- `F13` to `F24` can be used in shortcuts.
- In development builds, Studio saves your edits from every tab and undoes one
  drag at a time.

### Fixed: covers

- Covers return after a damaged index, a full disk or a temporary read problem.
- The front cover is preferred over other embedded pictures, a damaged image
  gives way to the next one, and photos follow their saved orientation.
- A damaged embedded front cover gives way to another picture in the song. An
  image that replaces a damaged folder cover does not hide the pictures inside
  other songs, and `CoverBack.jpg` comes after `CoverFront.jpg`.
- The cover of the previous song goes away when the new song has none, and stays
  while a cover cannot be read for the moment.
- A cover that is still loading shows a plain tile, never another album.

### Fixed: extensions

- Installing and updating works over slow connections and with a linked data
  folder. Declining an optional permission does not hold up later updates.
- Songs and covers follow the service that plays them after a change of
  provider.
- An action that only shows a message needs no permission to play music.

### Fixed: recovery and storage

- Automatic recovery copies finish for libraries with very long queues, and
  resume when a full disk has space again or the drive returns.
- A recovery point with large records can be restored, holds the latest song
  paths, and still plays and scrobbles songs known only from History.
- Two starts at the same time open the library once.
- An export is not completed when its owner or permissions change while it is
  written.

### Fixed: command line

- Commands report an error when their output cannot be written, and `--json`
  covers argument and connection errors.
- Commands for the older library refuse to change a player that uses the new
  one.
- A repeated command runs once. Scripts can stop sending and still read the
  results they asked for.
- `muzaiten quit --force` works while a helper is starting.
- `muzaiten authority resolve` refuses an empty or repeated `--cache-dir` and one
  that is followed by another option.
- MusicBrainz and AcoustID lookups are not repeated before the time that the
  service asks for.
- `muzaiten runtime start` reports at once that the player cannot start while
  other work holds the library.
- A server with several addresses is reached when its first address is slow and
  the next one refuses.

### Faster

- First scans read several songs at once on slow drives and network folders.
- Large queue edits, playlist removals and their undo steps finish sooner, and
  long runs of missing songs are skipped quickly.
- Choosing preferred copies, saving service details and marking many songs do
  not hold up the player.
- An idle window and a paused player use less processor time.
- Search keeps one copy of its index where it can.

## [2026.10.11]

### Distribution

- Source and binary packages include scoped Han attributions and exact Unicode
  and OpenCC license copies. Unihan attribution retains its exact 18.0.0 archive
  copyright notice. Package labels include Unicode-3.0, OGDL-Taiwan-1.0 and
  Apache-2.0 for the generated and partial rare tables actually included.

### Developer tooling

- A pinned hosted Linux toolchain and portable correctness packet cover local
  CLI versions, scan read failures, read-only feature diagnostics, and taste
  seed bounds. Hosted tests run without root and retain their CTest output.
- A single exact-pin source-term registry generates Han NOTICE statements and
  table scopes. Unknown pins, incomplete CNS agency/year/title/version
  attribution, missing legal texts and inaccurate OpenCC modified-file notices
  block source-term checks; reviewed data disagreements cannot waive them.
  Focused fixtures cover source mismatches and CMake staging-install omissions.
- Rare Han relation graphs retain unassigned Extension J reference vertices and
  the exact excluded 線–缐 relation evidence. Explicit member lists produce bounded
  partial tables; complete output requires every member of the tier.

- Han NOTICE table scopes accept underscores in table names, so the shipped
  Unihan scopes `unihan/han_pinyin.tsv` and `unihan/han_simplified.tsv` parse
  and match the source inventory. Traversal, duplicate and exact-pin checks are
  unchanged; focused fixtures parse the shipped NOTICE and mixed inventories.

- Rare Han proposals assemble from checksum-pinned references with per-value
  provenance. Marked tables audit evidence ordering, reviewed ties, family
  mappings and NOTICE attribution; unmarked essential tables retain their
  authored-data rules. The fourth family target rule applies only when BMP and
  General Standard preferences are empty; unresolved families accept consistent
  listed targets with provenance and exact reviewed rows. `tgh` defaults use a sole
  `kTGHZ2013` reading, or its zh-Hans `kMandarin` reading among several;
  conflicting evidence requires an exact reviewed choice. Offline fixtures cover compatibility
  endpoints, malformed reference readings and all cached rare tiers.
- Rare Han assembly retains held source witnesses and staged rows in its
  artifacts. Reviewed family partitions require pinned evidence of distinct
  written use; source order alone cannot justify a split. Reading ranks follow
  source evidence, including attested exceptional CNS syllables, and outer
  OpenCC findings are classified before blocking counts are reported.
- Han generation and checks use pinned Unihan 18.0.0 independently of Python's
  Unicode version, retaining runtime category filtering for keys and mapping
  targets. Unsupported default targets are withheld without choosing another
  variant; source relations remain in the provenance graph. Generated headers
  record the reference hash and Python Unicode database used for coverage.
- Han word tables accept any spelling and merge readings under simplified keys;
  data checks flag redundant rows and readings at joined keys.
- A fold regression sweep compares search fold readings against a base
  revision across CC-CEDICT, phrase examples, and optional text or library
  corpora.
- Han data checks flag word readings that lose an edge particle reading and
  simplified forms that disagree with pinned OpenCC mappings for review.

### Added

- `muzaiten --version` and `muzaiten features --version` print the same build
  version as `muzaiten --version` and exit 0. They answer locally, before any
  socket connection or state, configuration or database access, so they work
  with no running app and create no files.
- Search reads the attested Mandarin readings and simplified forms of 1,233
  rare General Standard Han characters, including their alternate readings.
  The partial rare tables cover 1,266 ideographs with per-value source
  provenance; 䓨, 缊 and 飏 retain generated Unihan coverage pending family
  decisions. Reviewed forms join 䜣→欣, 俫→徕, 刬→铲, 劄→札 and 鸮→枭;
  𡻎 reads `xī` and folds to 嶲. Reviewed native pairs 𧭈/𫍾 and 𨰥/𫔕 retain their aliases.
  匙 uses `chí shi` while 钥匙 retains `shi`; Japanese-only 蟐 and 笹 have no
  Mandarin reading. 線→线 keeps 缐 separate, and 麪 retains 面. These files
  provide partial coverage of six rare sets.

- Opt-in local aggregate taste-profile export/import in `Radio > Taste profiles…`
  and `muzaiten radio-taste`, with exact previews, five-track support floors,
  strict versioned JSON and explicit replacement. File publication is atomic
  where hard links are supported; other drives use exclusive creation.
  Exports cover playable tracks in library-enabled source directories and leave
  out tracks marked "Don't learn from this". Imported profiles become named
  radio seeds with a bounded genre/feature score bias and named pick reasons;
  stopping radio deactivates a
  seed. Exchange files round shares and quartiles to hundredths or whole BPM and
  omit identifiers, raw counts and listening-history data. No automatic export
  or external sharing is provided. Quantization limits inference without
  guaranteeing anonymity. Genre labels support combining marks and common
  punctuation; invalid alias targets drop individually. Local radio-pick history
  retains seed names after seed removal. Import errors refer to the GUI's
  replacement checkbox.

- Local scalar feature-pack export/import through `muzaiten features pack`,
  with strict versioned NDJSON and dry-run counts. Imports use one transaction;
  file publication is atomic where hard links are supported and uses exclusive
  creation elsewhere. Each record carries a group representative's own analysis
  under that file's decoded-audio hash; export skips and counts local rows that fail
  validation. Adoption requires exact representative decoded-audio hashes and
  compatible extractor versions. Import fills missing and stale rows, which
  saves decoding after a DSP-version upgrade, and replaces current rows only
  with `--replace`; rejected packs leave the feature store unchanged. Packs
  omit taste/history, paths, ratings and timestamps, but identify recordings
  by content hash, with a plain-text disclosure before export writes. Files
  are bounded by 64 MiB and 16 KiB per line; the record guard permits every
  valid pack within the byte cap. Embeddings are excluded.
- Local radio tuning-profile export/import in `Radio > Customization…` and
  `muzaiten radio-weights`, preserving scoring weights and session decay
  in versioned JSON. Imports offer a preview and explicit replacement;
  learned and uncertain-origin exports require consent. Profile writes are
  atomic with hard-link support or `--replace`, and use exclusive creation
  otherwise. Rejected exchange files leave the recipient store unchanged.
  CLI import refuses a running app so its later profile save cannot discard
  an imported profile.
- GUI search shows how many matches are hidden by exclusion patterns, including
  when every matching track is excluded. Terminal search continues to ignore
  GUI exclusions.
- Shared output can go to a chosen playback output, virtual ones included,
  kept by its stable name: `Playback > Output profile…` separates the
  transport from the output. While it is missing, playback waits at its
  position and resumes when it returns, or optionally plays through the
  system output until then; the choice is never replaced by a fallback. A
  mixer move off a chosen output holds from the very next stream and becomes
  the new choice, with the PulseAudio and the native PipeWire transport
  alike (the latter needs a build with `libpipewire-0.3`). The dialog,
  the status bar and `muzaiten status` report the transport actually in
  use, where playback is going, and any wait or fallback.
- Search combines readings of Chinese polyphones across a title, up to 64
  pinyin variants: `yueqing` finds 乐清, and `changfa` or `zhangfa` finds 长发.
  A title can match different readings in different words without losing its
  established Japanese readings; word rows settle their own spans.
- Search reads about 3,500 Chinese words in context, including traditional
  spellings. 快乐 matches `kuaile` without also matching `kuaiyue`, and 长城
  matches `changcheng` without also matching `zhangcheng`. Words with two
  pronunciations match either reading.
- Common words that start or end with 着, 了, 的, 地, 得, 都, 和, 没 or 还
  also read that character as the particle, so ordinary text keeps its
  reading where the word would otherwise claim it: 看着急 matches
  `kanzheji`, 全国都在 `quanguodouzai`, 曲目的名字 `qumudemingzi` and
  睡着睡着 `shuizheshuizhe`, beside the word readings `zhaoji`, `guodu`,
  `mudi` and `shuizhao`.
- The variants 捱, 寀, 碕 and 钁 match their common forms: 挨 finds 捱过,
  采 finds 寀, 埼 finds 碕, and 镢 finds 钁.
- Search matches Korean by romanization: `ak dan chil` finds `악단광칠`,
  syllable by syllable, as pronounced (`hangugeo` for `한국어`) or in
  McCune-Reischauer (`pochonbo` for `보천보`).
- Korean names also match conventional surname and given-name spellings:
  `lee jieun`, `kim taehyung`, `jeon jungkook` and `namgoongmin` find their
  Hangul spellings, and `kye young` finds `계영`. These readings preserve
  established combinations in mixed-script names and titles.
- Search keeps every common romanization of a title or name, and a query
  matches any of them: Hepburn romaji with long vowels collapsed (`tokyo`
  beside `toukyou`), toneless Chinese pinyin with word readings for common
  polyphones, modern and phonetic Greek (`efcharisto`, `yiorgos`), common and
  Slavic Cyrillic spellings with Ukrainian, Belarusian and Serbian letters read
  their own way, Western Armenian, German-style `ae`/`oe`/`ue`, and ü as `i`
  (`miller` finds `Müller`). Results highlight whichever reading matched.
- Search matches Thai and Lao by romanization, read syllable by syllable
  with their leading and unwritten vowels: RTGS (`sawatdi`, `khopkhun`,
  `krungthepmahanakhon`) and the common spelling (`sawasdee`, `khobkhun`,
  `jai`); Lao in its standard and French-style spellings (`viangchan`,
  `wiangjan`).
- Search matches Devanagari, Bengali, Gurmukhi, Gujarati, Oriya, Tamil,
  Telugu, Kannada, Malayalam, Sinhala, Myanmar and Khmer by romanization:
  the common spelling with the inherent vowel dropped where Hindi drops it
  (`kamla`, `zindagi`, `kabhi khushi kabhi gham`), every inherent vowel kept
  (`kamala`), and the ee/oo spelling of film titles (`deewana`, `dilwale`).
- Search matches Arabic (with Persian, Urdu, Kurdish and Pashto letters),
  Hebrew and Yiddish, Syriac and Thaana by romanization. Vowel marks give the
  vowels where written; unvocalized words read their vowel letters in
  context, with a guessed first-syllable a (`habibi`, `salam`, `shalom`) and
  el-/ou/ee spellings (`nour`, `eljadeed`). Typed Arabic and Hebrew match
  regardless of vowel marks, tatweel, alef and yeh variants and final forms.
- Search matches Tibetan in Wylie transliteration (`smonlam`, `lhasa`,
  `bka'`, also without the apostrophe), and the shad and danda separate
  words like spaces.
- Armenian, Georgian, Kazakh and other Cyrillic letters, Ethiopic, Cherokee,
  Canadian syllabics, Yi, Bopomofo and Mongolian romanize for search.
  Look-alike punctuation that tag editors and file-name sanitizers substitute
  (`∶`, `⁄`, `’`, `×`, CJK brackets) folds onto ASCII, styled Unicode letters
  (`𝓗𝓮𝓵𝓵𝓸`, `🅲🅻🅴🅰🅽`) read as plain letters, and digits of every script
  read as `0`-`9`.
- `Settings > Keybinds…` changes keys. On the Queue, Library and File
  explorer screens, give an action other keys, add keys to actions that have
  none by default, remove keys, and reset an action or a whole screen to its
  preset. A key another action uses asks before it moves, window keys are
  refused with the reason, and **Find a key…** shows what a pressed key does.
  A key given to an action wins over the screen's own use of it, and a removed
  key does nothing. Changed keys are saved with the app's settings, and the
  file explorer's key hints follow them.
- `Shift+N` / `Shift+P` move the selected queue rows one place down or up, in
  the queue view and the library's queue sidebar. A contiguous selection moves
  as a block and stays selected; otherwise the cursor row moves.

### Changed

- The terminal fzf picker reads a fresh saved index with less memory, releasing
  each row's metadata after streaming it to fzf. Query-based terminal searches
  still load the full index.
- Fuzzy GUI searches count matches hidden by exclusions without scoring every
  hidden candidate. The hidden-count label keeps its space while a new query
  runs and follows the current palette.
- GUI search keeps answering queries while a completed index is saved to the
  cache. Superseded or canceled writes are discarded, and source changes during
  persistence trigger a refresh before a complete current cache is published.
- Cold GUI search indexes large libraries faster by avoiding repeated copies of
  the existing records as new batches arrive.
- DSD playback planning survives closing and reopening the window. A newly
  started track requiring device-takeover approval is skipped while the window
  is closed to the tray; reopening it makes approval available again.
- Typing a General Standard simplified form such as 𬣙 or 𫐄 finds text
  written with its traditional form (訏, 軏), and the reverse.
- Fuzzy free-text search matches a file path within one folder name or the
  file name, so letters scattered across folders no longer add up to a
  match and fuzzy queries report far fewer stray results. A term containing
  `/`, and any `path:` term, still matches across the whole path.
- Typing in search is faster, fuzzy mode above all: fields that cannot hold
  the query are skipped before any scoring, using small character masks the
  index builds when it loads; broad queries score only matches that can still
  reach the shown results; each keystroke rechecks only what the previous one
  matched, and a superseded query stops scanning; folder names shared by many
  tracks are checked once per query. Plain-mode counts and ranking are
  unchanged.
- Highlighting search results is about a quarter faster over file paths and
  a fifth faster over titles.
- CJK ideographs keep their written form in the primary search fold, with
  traditional and simplified characters folded together, so typing one kanji
  or hanzi finds every word containing it; readings are alternates.
- Traditional-script titles receive the same Chinese word readings as their
  simplified forms, so 音樂 reads like 音乐; bidirectional word segmentation
  also resolves overlapping polyphones.
- Search folding is a per-character table lookup compiled at build time, about
  15 times faster over library titles and 24 times faster over file paths. The
  search cache rebuilds once.
- Chinese character data for search comes from Unicode's Unihan database
  instead of ICU, generated by `tools/fold-han-data.py` without needing
  `uconv`; hand-authored readings in `src/search/fold/tables/han/` take
  precedence over it.
- Pinyin for the 10,563 ideographs of the Chinese, Taiwanese, Japanese and
  Korean national standard sets (GB2312, Big5 level 1, JIS X 0208, KS X
  1001) comes from a hand-authored, public-domain table with every reading
  in current use, most common first: modern readings replace dated dictionary
  defaults (`fo` finds `佛`, `shei` finds `誰`), and Japanese shinjitai fold
  like their Chinese counterparts (`楽` matches `乐` and `樂`).
- Playing a track keeps the queue where it is: the cursor moves to the playing
  row and the queue scrolls only when that row is off screen. `1` and `o` in
  the queue view still center the playing row, also with the `#` column hidden.

### Fixed

- An output choice stays active for the process if saving it fails, with the
  storage error shown in the status bar. The next launch uses the last saved
  profile.
- Starting taste radio from a seed that exceeds 64 KiB only once genre aliases
  are applied now reports that (`radio: taste-seed-too-large`, and a matching
  status-bar message) instead of calling the seed or candidate pool
  unavailable. Radio still does not start and no state changes.
- `muzaiten features status` and `doctor` now only read, and only a
  current-schema feature store. They no longer rewrite its schema metadata or
  `dsp_version`, fail on read-only media, or wait out the busy timeout and
  exit 4 while a refresh holds a write transaction. They also no longer
  create a missing store or its directories, drop a pre-v3 store's feature
  rows, or rewrite a newer store's schema version to this build's. An absent,
  unsupported or unreadable store now exits 4 (a missing store previously
  exited 0) with one stderr line naming that state, the path and the cause,
  prints no status JSON and does not consult the provider; `refresh` creates
  or upgrades the store. The new `status --semantic-only` reports only the
  semantic provider without resolving or opening a store. The GUI's provider
  setup, model download and Analysis status provider checks use it, so setup
  and download consent work before a first analysis creates the store, and
  an older store the app still reads is no longer shown as a missing
  provider.
- A scan whose read of the library's known tracks fails now stops before
  enumerating, adding placeholders, reading tags or marking files missing,
  and reports the database error in the status bar and the source
  directory's scan status. The failed read was previously treated as an
  empty directory, so every known file looked new and missing-file
  detection was silently skipped.
- A database error while fetching later rows of known tracks aborts the scan
  before enumeration and reports the underlying error. A partial set of
  fingerprints was previously treated as complete, omitting unread tracks from
  incremental comparison and missing-file detection.
- Seed stores holding 31 or 32 near-limit taste profiles stay listable,
  removable and writable. Earlier versions accepted those imports but then could
  not read the store, which grew past its 2 MiB read limit. Reads and writes now
  share one bound of 32 seeds and 4 MiB, and a write that would exceed it is
  refused before the store changes. Exchange profiles are also checked against
  the 64 KiB limit in normalized form, so a compact file too large to import is
  refused when it is read.

- A held playback position that cannot be restored now stops playback with an
  error instead of starting the track from the beginning unannounced. This
  covers a restore still waiting for its seek when the 15-second transition
  deadline passes, a seek the source refuses, and a pipeline error during the
  restore. An interrupted restore no longer leaves the output muted, and a
  refused seek no longer republishes Playing after its error. An output that
  returns after such a failure does not restart the stopped track.

- After a pipeline error while playback resumes from the beginning, late preroll
  completion or state reports do not start playback or overwrite that
  zero-preroll error. Play starts the track again.

- Feature-store writers (`refresh`, `neighbors`, `pack export` and `pack import`)
  share one writer lock per store, keyed by the store's canonical path. A
  symlink to the store file used to take its own lock, so an export or import
  through that symlink could write while a refresh held the store. Refresh and
  neighbors also create a missing store directory before taking the lock, so a
  store in an absent directory is created instead of failing as busy. Hard
  links still do not share a lock.

- Radio profile and feature-pack exports without `--replace` refuse a file that
  appears between the existence check and publication, instead of overwriting
  it. The export fails with its existing "already exists" error (pack exit 2,
  radio profile exit 1) and leaves the file byte-identical. Exports publish a
  completed file by hard link; filesystems without hard links create it
  exclusively, which keeps the refusal but makes a partially written file
  briefly visible.

- Exports to filesystems without hard links (radio profile, feature-pack and
  taste exports) no longer delete the destination when a write or sync fails
  after the file was created. The export still reports failure, and the file it
  created can remain, incomplete or unsynced. A later export without `--replace`
  refuses that file. A file another process placed at that name during the
  export is kept.

- Canceling semantic provider setup or model-download preflight, reaching its
  timeout, or closing the window terminates the helper's provider process group
  on Unix systems. Cleanup remains asynchronous and preserves status output.

- Semantic provider setup and model download check provider status in the
  background with a cancellable waiting dialog and a 45-second timeout.
  Superseded requests, changed paths, and closed windows discard pending
  status and download consent.

- Native PipeWire playback restores its held position after reconnecting without
  a flushing seek during PAUSED preroll, which can hang the sink. Reconnecting
  stays silent until the position is restored, shows new seek targets immediately,
  and respects pause and seek requests, including while waiting for a
  preferred output. The release-on-pause
  preference and direct ALSA/DSD device release are preserved.
- Thai `็อ` before a final consonant folds to short `o` in Latin search
  readings, including `ป็อป` (`pop`) and `ล็อก` (`lok`). Native Thai marks
  remain distinct.
- Chinese titles with more than 64 reading combinations keep every reading of
  a repeated polyphone: 轧轧轧轧 matches `gagagaga` as well as `yayayaya` and
  `zhazhazhazha`, where a third or later reading used to appear at only some
  of the repetitions. The search cache rebuilds once.
- A saved DSD track requiring device takeover retains its queue position,
  paused state and saved playback position until the first window offers the
  takeover prompt. It does not skip to and play the next track at startup.
- Startup IPC commands retain their acknowledged queue changes, including
  enqueue-and-play requests received while the window opens. Queue state is
  restored before IPC and desktop media controls accept commands. Closing to
  the tray keeps queue saves active, and reopening preserves the live queue,
  its source, cursor, shuffle and radio state. Raises during window creation
  share the same window.
- Feature refresh reports `"canceled": true` with exit 130 when a stop arrives
  at the boundary between completed native analysis and semantic analysis.
  Completed feature rows remain durable.
- After an output change (or a restart) puts the track back where it was,
  skipping to another track, seeking, stopping or changing the output again
  in the first moment is no longer overridden by that restore jumping to the
  old position.
- Playback started before the window opens (from the tray, MPRIS or
  `muzaiten`) uses the saved output profile instead of the default shared
  output.
- Bit-perfect and native DSD output no longer open, take over or release
  another sound card that has taken a missing card's number (`hw:N`). The
  chosen card is looked up by its identity before each use; while it is
  missing, playback waits at its position and resumes when it returns, under
  any number. The output dialog keeps an absent card selected instead of
  replacing it with whichever card is listed. A device typed by hand is still
  opened as written.
- Shared output keeps a mixer move (pavucontrol, Wiremix) for the tracks that
  follow, and returns to an output that disappears and comes back, instead of
  staying on whichever output the sound server fell back to. Every new stream
  asked for the output its previous stream had ended up on, fallbacks
  included, which overrode the session manager's memory of the move.
- Very large libraries keep their search cache across restarts instead of
  rebuilding the index on every start. The cache rebuilds once after this
  update.
- Exclusion patterns match accented and non-Latin text the way search does:
  `*café*` excludes `Café`, and `*東京*` excludes `東京`.
- Katakana loanword spellings romanize as one sound (`ティ` ti, `ファ` fa,
  `シェ` she) instead of letter by letter (`tei`, `fua`), and text written
  decomposed, as in file names from macOS (separate accents, kana voicing
  marks, Hangul jamo), folds like composed text.
- Anchored search terms (`^wall`, `the wall$`), fuzzy matching and exclusion
  globs now check a field's display text and its sort name separately, so a
  sort name no longer stops an anchored term from matching. Invisible
  direction marks and word joiners in tags no longer split a match. The search
  cache rebuilds once.
- The file explorer's `!` (play next) and `~` (home folder) keys work. A
  symbol typed with Shift never matched its binding.
- The file explorer's vim-style `G` goes to the bottom of the list.
- Clicking the player bar's buttons or seek bar, or the status-bar buttons, no
  longer takes keyboard focus from the current view, so its keys keep working
  without pressing Tab.
- `Radio > Taste profiles… > Preview library export…` no longer freezes the
  window on a large library. The preview opens at once and reads the library
  in the background, Cancel closes it without waiting, and the decade-shares
  toggle switches between results from that one reading instead of reading
  the library again.
- The window stays responsive while an output switch or device takeover waits
  for the sound card to change hands. Each check reads PipeWire's graph
  without blocking the window, and the DSD takeover countdown looks its device
  up once instead of every second.

## [2026.9.11]

### Added

- Automatic search-cache freshness based on transactional content revisions.
  Metadata, rating, MPD and visibility changes invalidate caches without manual
  refresh, while unrelated settings retain warm cache hits. CLI search and the
  picker rebuild stale caches; `search --cache-info` reports the decision as JSON.
  Library schema 19 and cache format 2 track database identity and revision, with
  consistent read snapshots and canceled/failed-build protection.

- Startup storage health checks for library, playlists, state and listening
  history, with Retry/Close in the GUI and structured failures for headless runs.
  `muzaiten --check-storage` reports path and format readiness as JSON. Required
  store failures stop dependent services; optional cache failures degrade with
  warnings. Store initialization validates supported versions and rolls back
  failed schema changes.

- `muzaiten features refresh --staging-bytes N` (or the `analysis.stagingBytes`
  state setting) stages upcoming files' compressed bytes in memory ahead of
  the decoders, bounded by that byte budget, and feeds ffmpeg over stdin so a
  slow read on a network library stalls a reader instead of a decode slot.
  Formats that need a seekable input fall back to a path decode once per
  extension. The scan JSON gains a `staging` object and a `stage_wait` timing
  aggregate, and `--verbose` file lines carry `stage_wait=` and `input=`.

### Changed

- Native builds, release tags and packages use normalized PEP 440 versions.
  Tagged releases share a date version such as `2026.9.11`; development builds
  use `a0.devN` and a `+g<sha>` local identifier, with `.dirty` for worktree edits.
- README showcases five application views in both light and dark themes, using
  GitHub-compatible theme-aware images. Project and provider package links point
  to GitHub as the canonical home.
- Radio candidate ranking selects only the top five entries needed for each
  pick instead of sorting the entire pool, with deterministic path tie-breaking.

- Demo generation snapshots committed SQLite WAL state on every run and replaces
  generated images after capture and optimization succeed. PNG optimization
  skips do not fail the target. View-specific controls select library albums,
  playlists and tracks, and both library and system file explorers; missing
  selections fall back gracefully. Demo now-playing tracks join the disposable
  queue when absent, and scrobbling stays offline during capture.

- Playlist import matches a line whose artist credit is written differently
  from the library's. When the artist and title phrases miss together, the
  title alone anchors the search and a track is kept only if its credited
  artist shares its names with the line's artist, ignoring join words such
  as "&", "and", "feat." and "the": `Usher feat. Lil Jon & Ludacris - Yeah!`
  finds a track tagged `Usher`, and `Simon and Garfunkel` finds `Simon &
  Garfunkel`, both as confident picks instead of loose free-text guesses.
  Copies that agree equally are still offered as a choice, a title hit whose
  artist disagrees is not admitted, and **Exact only** leaves the tolerance
  off.
- `radio-learn` learns from radio picks removed from the queue before they
  played. Such a removal labels the pick as a rejection at half the weight of
  an early skip; a pick that both was removed and played within the join
  window is labeled by the play alone. The fit is a weighted logistic
  regression, and the command reports how many picks were labeled from plays
  and how many from unheard removals (`play_samples`, `removal_samples`, and
  `removal_weight` in JSON output).
- The saved queue is persisted as two settings. `queue.state` holds the tracks
  and the queue's identity and is rewritten only when one of them changes;
  `queue.cursor` holds the current index and the play-next boundary and is
  written on every save. Stepping through a long queue costs a small cursor
  write per track change instead of a rewrite of the whole document. A restart
  takes the cursor from `queue.cursor` when it belongs to the loaded queue,
  falls back to the cursor fields inside `queue.state` otherwise, and clamps the
  index to the loaded track count.
- Test targets link shared application static libraries instead of compiling
  application sources once per target. The target layout requires one
  `make rebuild` after pulling this build-system change.
- The player bar shows the current track's album art on every view, not only
  the queue. The library views still leave it out, since the right sidebar
  already shows the artwork there.
- Search folding handles half-width kana, full-width forms, and Japanese
  iteration marks; the search cache rebuilds once when this fold version changes.
- Menu entries use a soft wash of the palette highlight while hovered. The
  application menu, context menu, and scrobbling destination popup share this
  treatment while retaining the platform style's metrics, checkmarks, submenu
  arrows, and disabled rendering.

### Fixed

- Native release archives normalize directory permissions and ownership so
  restrictive build-directory ACLs do not prevent other users from launching
  the installed application.
- Concurrent listening-history connections serialize schema initialization,
  preventing SQLite lock failures from leaving a scrobbling destination unable
  to deliver its backlog.
- Search-index rebuilds read the current database even when its coarse cache
  signature is unchanged. Superseded queries are coalesced and clearing a query
  invalidates its pending results. Closing semantic search cancels a pending
  query subprocess before joining its worker.
- Rating-write completions preserve newer pending edits. Unreadable directories
  do not turn their known tracks into missing files.
- Scrobblers remain enabled through transient server errors and rate limiting.
  The IPC request-size limit applies to complete newline-terminated requests too.
- YouTube playlist detection rejects lookalike hosts and non-HTTP URLs.
- The CLAP provider preserves the previous model artifact directory if installing
  its replacement fails, for both downloaded bundles and local conversions.
- Provider source builds accept uv_build 0.12 as well as 0.11, including the
  build backend supplied by Arch Linux.
- Release builds honor toolchain-change rebuild markers and stage archives on
  disk. The safety guide describes background rating-tag writes accurately.

- Shutdown closes the owned window before its stores and joins scanner, rating
  and import workers before destroying their owners. Failed scan batches roll
  back, and interrupted MPD imports preserve the previous catalog.

- Demo track selectors use panel-search matching across artist/title fields.
  Library and queue track highlights can be chosen independently; library tracks
  are scoped to the selected album. Inactive playlist selections retain readable
  text in light-theme captures. File explorer search follows displayed metadata,
  with full filenames for untagged tracks and muted empty artist/album cells.

- The player bar's album art box and the right sidebar's artwork pane show
  the fallback artwork while nothing is playing, instead of an empty gap. The
  gap appeared on every view once the bar carried art everywhere.
- `make build` detects upgrades to the packaged dependency headers used by
  TagLib, GStreamer, GLib, GObject, zstd, and chromaprint. Their full package
  versions join the compiler and Qt fingerprint, so a header upgrade triggers
  the same clean-first rebuild instead of leaving stale objects to link.
- Custom token rows whose IDs are absent from a valid destinations document are
  swept, including tokens for entries discarded because their addresses cannot
  be normalized. Missing or malformed documents leave token rows untouched so
  their owners remain recoverable by hand.
- `make build` recompiles the build directory from scratch after a compiler
  or Qt upgrade. Package managers install headers carrying their upstream
  build time, so new headers can be older than the objects built from the
  previous ones; nothing recompiled, the stale objects linked against the new
  libraries, and the binary crashed on startup inside code that had not
  changed.
- A radio batch's picks are recorded in the session state that the same batch
  saves, instead of the set as it stood one batch earlier. A restart that
  landed in that window resumed with the newest picks unrecognized as radio's
  own, treating them as tracks you had queued by hand.
- Enabling a scrobbling destination in the middle of a track announces that
  track as playing now, instead of staying silent on the service until the next
  track starts. This covers a destination that was just enabled, one that was
  added while playback was running, and leaving offline mode. Each destination
  announces a given track once, so saving settings repeatedly costs no
  requests, and rapid toggling is still coalesced.
- A listen owed to a custom ListenBrainz-compatible destination is delivered as
  soon as it is recorded, like the official one, rather than waiting for that
  destination's next retry sweep when official ListenBrainz is switched off.
- A destination that cannot be reached is no longer reported as one that
  rejected your token. `Test` now distinguishes three outcomes: the token was
  accepted, the server refused it, or no answer arrived at all, in which case
  the status says so and the underlying error is on hover. A connection
  failure used to read "Token rejected", pointing at a credential that was
  never in question.
- A run of unreachable submissions no longer turns a destination off. Only
  failures the service actually answered count toward that, for Last.fm as
  well: a destination that is off is not owed the listens that follow it, so a
  few minutes of network trouble used to cost history rather than merely delay
  it.

## [2026.08.19]

### Added

- Scrobbling destinations are now configurable. Alongside Last.fm and official
  ListenBrainz, you can add any number of ListenBrainz-compatible servers (such
  as Koito), each with its own URL, token, and delivery backlog. They are all
  managed from `History > Scrobblers > Manage scrobblers…`, which shows each
  destination's enabled state, credential or test status, and pending count,
  and supports add, edit, enable/disable, test, and removal.
- The destination popup marks the entry under the cursor with a wash of the
  palette's highlight instead of the flat grey card the theme paints there, so
  picking a destination looks like every other selection in the app. An entry
  held down is marked the same way, rather than going pale the moment it is
  clicked.
- The scrobbling window's tabs are a thin, square label strip rather than the
  theme's rounded cards, which spent height on decoration and read as a
  container the panels are not inside. The colours are still the palette's, and
  the window no longer opens with the strip focused, which drew a ring around
  the tab and a second rule under its label.
- Scrobbling is one window with two tabs, `Scrobblers` and `Listening history`,
  reached from either menu entry. They are two views of the same subject and
  are read against each other constantly, since a backlog in one is explained
  by a token or an address in the other.
- `Manage scrobblers…` is now a list of per-destination rows. Enabling a
  destination is a single click, its name, address and token are edited where
  they are shown, and testing and removal are per-row buttons. Editing is
  saved and applied as you go, with no OK or Cancel; a field commits when you
  leave it, so retyping an address does not reconnect on every keystroke.
  Removal confirms first and cannot be undone. Offline mode and
  `Last.fm API settings…` are available in the same window as well as in the
  Scrobblers menu.
- `Listening history…` can scope to several destinations at once. The
  destination popup stays open while destinations are toggled, and the counts,
  the summary, and the queue, retry and clear actions all apply to exactly the
  destinations picked. The choice lasts as long as the window.

### Changed

- Radio selects its top five candidates without sorting the entire pool;
  equal scores are ordered by path for deterministic tie handling.

- The project's canonical home is GitHub (`https://github.com/11xx/muzaiten`).
  Release tags, release pages, and the binary assets the AUR packages fetch are
  published there; the package metadata, AppStream URLs, and the provider's
  project links point there as well. Codeberg is no longer a publishing
  target.

- The Scrobblers menu no longer carries a per-service scrobbling toggle,
  ListenBrainz token prompt, or clear-backlog action. Enabling and credentials
  moved to `Manage scrobblers…`, and clearing a backlog moved to `Listening
  history…`, where it applies to the destination you have selected.
- Existing listening history is migrated to the new per-destination delivery
  records on first launch, once, preserving what each of Last.fm and
  ListenBrainz was owed and had already received. A previously configured
  ListenBrainz token and the two services' enabled states carry over unchanged.
- During an explicit Radio session, ordinary **Add to queue** actions now
  use play-next ordering and return to appending at the tail when radio stops.
- `Radio > Customization…` now marks the three genre scoring weights as
  "(fallback only)" and explains in their tooltips that tracks carrying DSP and
  CLAP features ignore them. Genre has been a metadata fallback rather than a
  co-signal since radio scoring was reordered around audio analysis, so for an
  analyzed library those controls had no effect while still presenting an
  adjustable value.

### Fixed

- A radio batch that chose tracks but resolved none of them no longer leaves an
  in-flight background batch scoring against constraint state the session has
  already moved past, and the speculative change now reaches disk instead of
  waiting for some later save.
- Radio queue refills no longer stall the window while picks are resolved.
  Working out which files share a pick's content group was a full scan of the
  analysis store's file table, once per pick, so a refill of fifteen could hold
  the interface for around two seconds on a large library. The lookup is now
  indexed. The index is created by the next audio analysis run.
- A file with a supported extension that cannot be read as audio no longer
  turns up as a radio pick, a library-shuffle pick, or costs the analysis pass
  a decode attempt. It is still listed, with the reason shown in
  `Track properties`, since it does exist on disk; it is simply never chosen
  automatically.
- `codec:` now reports the actual codec rather than repeating the file
  extension, so an `.oga` is identified as Vorbis, Opus, or FLAC and an `.m4a`
  as AAC or ALAC. `ext:` continues to match the name on disk, and the two are
  now separate filters. ALAC files are ranked as lossless in search results,
  which they previously were not, and `.dsdiff` files are recognized as DSD.
- A scrobbling destination removed from the manager now deletes its stored
  token instead of blanking it, so a credential does not outlive the
  destination it belonged to in a settings row keyed by a dead identifier.
- A destination document written by hand or by an older build can no longer
  load an address that the Add flow would refuse. Addresses are normalized on
  load and an entry whose address cannot be normalized is discarded, so a
  token is never delivered somewhere the app would not have let you type.

- Official ListenBrainz tokens can be set or replaced in `Manage scrobblers…`
  without making its built-in identity or URL editable.
- Delivery is tracked per destination, so a rate-limited, unreachable, or
  token-rejecting server no longer holds up or disables the others. A failure
  disables only the destination it came from, and every scrobbling message now
  names the destination it refers to.
- `Listening history…` gained a destination selector. Choosing one scopes the
  delivery column, the pending count, `Scrobble selected`, `Clear backlog`, and
  the retry action to it; `All destinations` is a read-only overview showing
  how many deliveries have completed. The column is named `Scrobbled`.
- A selected row in `Listening history…` stays visibly selected while the
  destination popup is open. The selection was previously drawn from the
  inactive palette, which on some themes made it vanish on alternating rows.
- A ListenBrainz-compatible destination with no server address can no longer be
  enabled: it has nowhere to deliver, so it is held in the window until it has
  one rather than being saved as a destination that silently does nothing. A
  destination that is already configured cannot have its address cleared at
  all, since dropping it from the configuration would strand its delivery
  records; remove it instead, which says what it discards.
- A token typed for a destination that has no address yet is held until it has
  one, rather than being stored against an id no configuration mentions.
- `Test` no longer reports on the previous address after the field has refused
  a new one. Each test carries an identifier through to its answer, so a reply
  to a test the row has abandoned or already superseded cannot claim it: two
  tests of the same credentials can still differ if one meets a transient
  failure, and it is the one you asked last that is reported.
- Edits in `Manage scrobblers…` take effect as they are made rather than when
  the window closes. While the saved configuration and the running scrobblers
  disagreed, anything delivered in between went out under an address or token
  the destination had stopped using and was recorded as sent there: a listen
  finishing while the window sat open, or a backlog retried from the other tab,
  would both have gone to the old server or the old account. Applying is per
  completed edit, not per keystroke, because a field commits when it is left.
- The pending count the `Scrobblers` tab shows follows every change to a
  backlog while the window is open, whether it came from the
  `Listening history` tab or from an upload finishing in the background.
- While the window is open, a test result is reported on the row it belongs to
  and no longer also in the status bar, where a superseded reply could
  contradict what the row correctly shows.
- Removing a destination in the `Scrobblers` tab now updates the
  `Listening history` tab, which could otherwise still offer it and queue
  listens for a destination that no longer exists.
- Last.fm enabling or disabling itself while the window is open is adopted by
  the `Scrobblers` tab, so the next edit there does not write that state back.
- Clearing a backlog no longer triggers an upload attempt for the destination
  whose backlog was just cleared.
- `Radio > Anchor for new sessions` can keep new seeded and artist sessions
  near the starting song or let them drift with what plays.
- Track selections can use `Start Radio` (`Start Radio (N)` for a
  multi-selection): the first library track plays and the other library tracks
  become equal starting points.
- Playback can now stop after a chosen time or a number of finished songs, from
  `Playback > Stop after` or the player timeline context menu. Arming a new
  condition replaces the previous one, and a clickable indicator in the player
  bar cancels it.
- The library scanner and free-roam file explorer now recognize Ogg media
  (`.oga` and `.ogx`) plus common AAC, AIFF, MP2, M4A/M4B audiobook/audio,
  Matroska Audio, Musepack, True Audio, and Windows Media Audio extensions.
  Bare `.mp4` stays out, since nothing downstream tells an audio stream from
  a video one.

- Reopening a tray-hidden window now restores the active radio indicator and
  its queue controls while the existing session continues refilling.
- Failed artist-radio and mix starts no longer invalidate an active radio
  refill or create a restore snapshot when no session was started.
- Toggling repeat or shuffle while an exhausted radio queue is refilling no
  longer lets speculative gapless preparation duplicate the next recommendation.
- Track-list refreshes now keep the surviving selection, the keyboard cursor
  row, and the visible scroll position instead of jumping to another row.
- Playlist item-table state now follows stable item identities through database
  reorders, display sorts, streaming imports, playlist switches, and idle
  resource release; saved queues use their canonical ordinals.
- Row navigation in an auto-height track list (the Music Explorer's expanded
  album) no longer snaps the columns back to the left edge when the list is
  scrolled sideways.
- The free-roam file explorer now repairs a missing or unreadable restored directory to a readable home directory or filesystem root, and rejects invalid navigation requests without losing the current location.
- The file explorer's up action is now an accessible icon button that does not take keyboard focus.

### Documentation

- `docs/internals/features-schema.md` now documents that tempo is quantized to the
  integer autocorrelation-lag grid (a ±2.8 BPM floor near 120 BPM, wider at
  higher tempos), so small BPM differences carry no meaning. It also records
  that the long-caveated tempo salience gate will not be implemented: corpus
  measurement shows the cohort resting on the 120 BPM prior is more rhythmic
  than the library average, not less, so such a gate would mislabel about as
  much material as it corrected.

## [2026.07.19]

### Added

- Radio customization now has persistent named profiles in `Radio > Customization…`.
  Every scorer weight and session-decay control previews the next radio picks
  live, saves after a short pause, and keeps an independent 50-step undo/redo
  history for each profile. Profiles can be created, duplicated, renamed,
  reset, or deleted, and the active profile is restored on the next launch.

- `muzaiten radio-weights` and `radio-learn` now manage those same persisted
  radio profiles, so scripted tuning and learned suggestions apply after the
  next application launch.

- Radio sessions now ease from discovery toward a coherent rolling sound:
  after five queued radio picks, novelty and rating rewards taper by 10% per
  pick to small floors while the sonic and metadata matching signals stay
  active.

- The semantic model can now be installed audio-only: the download consent
  dialog offers "Audio only" (about 285 MB) alongside the full bundle
  (about 790 MB), and `muzaiten features model download` gained
  `--components full|audio`. Radio, neighbors, and the analysis scan work
  fully on the audio component; free-text semantic search asks for the full
  bundle by name when the text graph is absent, and upgrading later fetches
  only the missing text files.

- Semantic search arrived in the app: press `Ctrl+S` in the Search view to
  describe the music in free text ("warm piano with brushed drums") and get
  the analyzed library ranked by CLAP audio similarity. Result rows carry
  rank, match score, title, artist, album, year, length, format quality, and
  star rating, with play now / play next / add to queue actions. Queries and
  ranking run off the UI thread; the loaded embeddings matrix and the
  query-vector cache (shared with `muzaiten semantic-search`) make repeat
  queries immediate.
- `muzaiten semantic-search` now memoizes text query vectors in a
  persistent cache (`semantic-query.sqlite` under the cache directory) keyed
  by the active semantic generation's model identity, so repeating a query
  skips the CLAP provider process and its cold ONNX text-session load
  entirely. A new `--no-cache` flag forces a fresh provider embedding.

### Changed

- MainWindow scan, rating-sync, view-state, and queue-snapshot clusters now live in dedicated controllers.

- Flagging or forgetting a song now resolves only its matching copies instead
  of scanning the whole library first.

- Radio now treats a complete tempo-and-energy pair or matching CLAP embeddings
  as its primary sonic signal. Genre matching is used only when either track
  lacks a matching audio signal, so incorrect or sparse genre tags cannot
  outweigh analyzed sound.

- Start Radio now switches an already-playing seed into a radio queue without
  restarting it or losing its position, while a different seed begins playing
  before its recommendations are ready. Initial and refill batches score off
  the UI thread, show a compact loading indicator, and discard stale work when
  playback context changes. The new Radio refill padding setting controls how
  many queued tracks remain when the next batch begins loading.

- Semantic audio embeddings now pool three deterministic 10-second windows
  per track (hash-placed in the early, middle, and late thirds) instead of
  one, so a single unrepresentative section no longer defines a track's
  radio neighborhood. This bumps the feature revision to
  `clap-htsat-base-audio-window-v2`: the next semantic refresh re-embeds the
  library (roughly 3x the per-track inference, overlapped with decoding).
  Installed model bundles stay valid because the manifest's feature revision
  is now informational (it names provider preprocessing, not graph bytes),
  and legacy pre-v5 stores keep migrating under the revision they were
  actually computed with.
- Audio analysis gained a decode-concurrency brake against pathological
  media collapse. Measurement drove the design twice over: on a reference
  NFS library, sixteen concurrent full-track decodes average 4.2 s each
  (vs about 0.3 s solo) yet still deliver 2.2x the aggregate throughput of
  two workers, so the pool starts at full width everywhere and narrows only
  when the windowed decode median exceeds ten seconds (dying spindles,
  saturated links, seek storms), recovering once the collapse passes. The
  refresh JSON reports the storage class and gate movement under
  `decode_adaptation`, and the library scanner now starts network mounts as
  conservatively as spinning disks when sizing its walker and tag threads
  (its own latency controller then adapts upward).
- The CLAP semantic scan overlaps audio decoding with model inference (one
  batch of decode lookahead) instead of strictly alternating them, and both
  the provider scan and the scalar-refresh decode fallback now walk
  representatives in path order for on-disk locality. A new
  `--semantic-decode-workers N` refresh option (and provider
  `decode_workers` scan parameter) sizes the provider's decode pool.
- `muzaiten features` terminal JSON now reports decode and DSP stage timings
  for the scalar-refresh fallback (`feature_fill_timings`) and the CLAP
  provider reports per-decode and per-batch inference timings in its scan
  result, so decode-bound and compute-bound scans can be told apart without
  external profiling. `--verbose` prints one timing line per re-decoded
  representative.
- Semantic text queries no longer run a separate provider capability
  handshake before the query itself: the query trusts the first resolvable
  provider candidate and falls back to full discovery only on failure,
  removing one Python provider process (and its startup latency) from every
  uncached search.

### Fixed

- Search results always show the same rating as the library views.

- Library startup no longer repeatedly decodes metadata blobs after the v7
  technical-column backfill has completed.

- Albums no longer show year 0 when a track lacks a year tag.

- Library rescans no longer accumulate duplicate artist and album rows. Existing
  duplicates are cleaned up automatically on the next launch.

- MPD library import no longer truncates when a tag value ends in "OK".
- Radio now treats half- and double-tempo estimates as equivalent, so tracks
  whose detected BPM differs by an octave still receive the tempo-match score.
- Radio no longer destroys its upcoming queue after three early skips. Queue
  replacement is now explicit through **Refresh picks below** on a radio queue
  row and preserves manual entries. Previous and direct row selections are
  recorded as navigation rather than rejection, preventing manually browsing
  the radio queue from contaminating skip-learning data.
- Radio Shuffle now initializes its hidden recommendation session from the
  current library track's full genre, DSP, sonic-neighbor, and CLAP context.
  Its first library pull no longer loses tempo, energy, and audio-similarity
  scoring when the current track was absent from the random candidate slice.

- The analysis status in the menu no longer reports "~0s left" for whole
  provider phases (fractional ETA values were truncated to zero on parse)
  and now shows real wall-clock elapsed time instead of a frozen 00:00 (the
  progress protocol never carried elapsed; the app now keeps its own run
  clock). Phase transitions also reset counters, rate, and ETA instead of
  showing the new phase with the previous phase's numbers, and the semantic
  embedding, neighbor, and model-download phases name themselves instead of
  all reading "Writing features".
- The analysis status dialog now shows the provider's own version and
  feature revision next to the store's, including installed model
  components, and states plainly when the next analysis will re-embed the
  library because the provider's windowing revision changed. An outdated
  provider (or a pending window-v2 re-embed) is now visible at a glance
  instead of requiring detective work after a suspiciously fast scan.
- Semantic search ranking now caps how many candidate groups it probes for
  library membership. A stale `features.sqlite` paired with a pruned library
  could previously send one search into minutes of full-store probing; a
  healthy store fills the requested limit within the first few candidates and
  is unaffected.

- Gapless playback now commits each queue advance from the new stream's
  serialized event at the audio sink instead of waiting for a successful
  position query. A slow or temporarily unqueryable source can no longer leave
  the UI on the outgoing row, skip a queue row at the following boundary, or
  make the successor appear to start many seconds into its timeline. Very
  short or fully cached tracks also preserve the first pending handoff when
  playbin asks for another URI before that successor becomes audible, and a
  sink-confirmed start is committed before any immediately following EOS or
  recovery event. Output-pipeline rebuilds and native-DSD switches now
  invalidate old handoff callbacks, seek watchdogs, source identities, and
  read-ahead state before tearing the retired pipeline down. Pause, seek,
  error, and EOS handling first commit any successor already confirmed at the
  sink; pausing during the earlier armed-only window restores the outgoing
  source and preserves the prepared successor instead of resuming the wrong
  URI at an inherited position.
- An unresolvable queue row now advances through the existing bounded skip
  path instead of leaving the prior file audible under the new row's
  selection. Consecutive missing rows are skipped without recursion, an
  all-unresolvable repeat queue stops, and pressing Next on the final row no
  longer restarts that same track.
- Removing a different queue row or clearing the queue while keeping the
  current track no longer re-presents unchanged playback and resets the
  progress bar and MPRIS position to zero. Row removal also ignores invalid
  indices without blocking valid ones, and deleting the playing row reports
  its successor as an automatic transition before playback starts.
- Play and Play/Pause now restart the current row through a fresh pipeline
  after an unrecoverable backend error instead of trying to resume the failed
  GStreamer graph indefinitely.
- Non-gapless natural advances, repeat-one restarts, and unplayable-row skips
  now report themselves as automatic instead of user-initiated. Queue views no
  longer reveal those rows as if clicked, and playback telemetry no longer
  mislabels them as manual starts.
- Queue reordering, removal, Play Next insertion, clearing, and repeat/shuffle
  policy changes now stabilize an in-progress gapless boundary first. An
  already-audible successor is committed before indices move; an armed-only
  successor is canceled back to the outgoing source, so GStreamer can never
  start a file that PlayerCore now assigns to a different row.

## [2026.07.12]

- The optional CLAP provider now serves the same stable embeddings through
  fp32 ONNX Runtime audio and text graphs instead of loading PyTorch,
  torchvision, librosa, numba, and LAION-CLAP at runtime. A one-time isolated
  conversion keeps the pinned checkpoint identity, saves the exact tokenizer,
  verifies a hashed artifact manifest, and preserves existing semantic stores
  without a rescan; model preparation now has its own live progress phase.
  Status checks and text queries validate the artifact manifest structurally
  instead of re-hashing hundreds of megabytes per invocation. Model download
  now fetches the hosted, hash-verified bundle from
  `muzaiten/clap-htsat-base-onnx` on Hugging Face (about 790 MB of converted
  artifacts), so end users need neither the 2.35 GB checkpoint nor the
  conversion stack; converting locally from the pinned checkpoint remains
  supported through the `[convert]` extra.
- The semantic provider is a real Arch package: with provider 2026.7.12 on
  PyPI (ONNX runtime) and the hosted bundle live, the rewritten distro gate
  reports candidate, `muzaiten-features-clap` is published on the AUR from
  the PyPI sdist (clean-chroot built, namcap-reviewed, model never
  packaged), and `muzaiten-bin`/`muzaiten-git` advertise it again as an
  optional dependency. The gate now measures the ONNX reality (runtime
  dependencies resolvable from official repositories, provides variants, or
  the AUR; an ONNX `[model]` extra on the published provider; a configured
  hosted bundle) instead of the retired NumPy/Numba/LAION-CLAP chain.

## [2026.07.11]

- UI copy sweep: em-dashes are gone from status messages, tooltips, dialog
  text, headers, and CLI errors in favor of plain punctuation; the "—"
  empty-value placeholder in tables and the import-format separators are
  unchanged. The playlist view's empty-state key cheat line now matches the
  real bindings (Ctrl+D/Delete to delete, Shift+j/k to reorder items, the new
  z fold toggle) instead of advertising keys that never worked.
- New radio glyphs, vectorized from reference artwork into palette-aware
  drawing code: the radio-session indicator in the player bar shows
  headphones over a spinning vinyl instead of the generic wifi arcs, and the
  Radio shuffle mode (the cycle stop after Library shuffle) combines that mark
  with crossing arrows instead of reusing Library shuffle's icon.
- Playlist view polish: the playlist list supports multi-selection
  (Shift/Ctrl+Click, `Shift+j`/`Shift+k`) with a bulk context menu — play,
  enqueue, play next, or delete several playlists and saved queues at once
  behind a single combined confirmation (`Ctrl+D`/`Delete` works on the whole
  selection too). Saved queues are now grouped into three foldable sections —
  manual saves, auto-saved snapshots, and radio sessions, in that order —
  folded by default; click a header or press `z` to toggle, and unfolded
  groups persist. The sidebar uses the same overlay scrollbar as the
  tracklist, and the redundant heading above the panes now appears only when
  the selected name is too long to read un-elided in the sidebar.
- The Back button no longer counts as a radio "early skip": pressing Next and
  then Back could cross the three-early-skips threshold and reroll — i.e.
  destroy and regenerate — the not-yet-played radio picks, even though going
  back to re-hear a track is navigation, not rejection. Only genuine forward
  skips feed the reroll streak now.
- Stepping back with the Back button no longer marks the song just departed
  with a spurious "play next" badge; like an explicit jump, Back clears any
  pending play-next batch instead of mis-spanning it over rows it stepped over.
- Native and AUR packages now declare the required Chromaprint runtime used by
  `muzaiten features`, so audio analysis does not depend on an undeclared host
  library.
- Prebuilt release executables are fully RELRO-hardened and stripped of
  build-only symbol tables before archive creation.
- The audio-analysis executable is now `muzaiten features`, and the optional
  CLAP provider is packaged independently as `muzaiten-features-clap` from
  `tools/features-clap`. The retired executable, distribution, and import names
  are not installed or retained as compatibility aliases.
- The CLAP provider now speaks a versioned one-request JSON/JSONL protocol and
  exposes a stable feature revision. Model inspection and download are separate:
  scans and text queries never download weights implicitly, while explicit
  downloads stream byte progress, verify SHA-256, and install atomically.
- `muzaiten features refresh` now owns path resolution, persisted opt-in policy,
  provider discovery/handshake, serial native and semantic phases, cancellation,
  and `features.sqlite.lock`. The GUI consumes structured JSONL, exposes the
  semantic opt-in, provider setup, and explicit model-download consent, and
  reports missing-provider/model, cancellation, and operational failures.
- `features.sqlite` schema v5 scopes embeddings and neighbors to one active
  provenance generation. Readers hide stale generations and reject stale
  neighbors; matching legacy CLAP corpora migrate in place while mixed or
  unknown semantic rows remain inactive. Semantic search now obtains query
  vectors through `muzaiten features` and verifies the generation fingerprint.
- Interrupted schema-v5 migrations now resume transactionally without duplicate
  generations or abandoned legacy tables. Provider status allows enough time
  for checkpoint verification and device probing, and third-party model-loading
  messages are kept off the provider's JSONL stdout channel.
- Python provider releases use a manual, environment-scoped Trusted Publishing
  workflow: unprivileged jobs build and audit the distributions, while only the
  selected TestPyPI or PyPI publication job receives a short-lived OIDC token.
  The installation guide also explains how to replace a checkout-backed uv tool
  with the published package without removing model or feature data. The
  distribution runbook records a deterministic, build-once promotion contract
  for future automation while keeping production approval human-gated.
- The Trusted Publishing workflow now pins current Node.js 24 releases of the
  GitHub checkout and artifact actions, removing the runner's Node.js 20
  deprecation warnings without changing the package or publication boundary.
- When a Python provider release accompanies a native release, it shares the
  native release's UTC date using the PEP 440-normalized spelling without
  leading zeroes (`2026.7.11` for native tag `2026.07.11`). Native-only releases
  keep using the latest compatible provider instead of republishing it.

## [2026.07.10]

### Added

- The CLAP provider now makes its inference device explicit: scan/query accept
  `auto`, `cuda`, or `cpu`, report the selected device, and fail fast when CUDA
  is explicitly requested but unavailable.
- Feature-fill progress is now first-class: after `phase features`,
  `muzaiten features` reports stale group n/m progress (with phase-local rate/
  ETA), JSON counters `feature_groups_processed` / `features_written` /
  `feature_groups_failed`, and the app menu + Analysis status dialog show a
  feature-domain progress line and Phase row instead of a frozen
  “Writing features…” label on finished file counters.
- Stopping analysis during the features phase now cooperates with the indexer
  cancel path (with a longer GUI kill backstop while writing features) so
  completed group feature rows stay durable and the next run resumes a smaller
  stale set.
- Audio analysis now persists versioned per-file scalar results in schema v4.
  Group feature rows can be rebuilt from those compact rows without reopening
  the audio, while a missing or stale fallback decodes once and backfills the
  cache for subsequent retries.

- `muzaiten features refresh` now reports elapsed time, per-stage timing aggregates,
  rich progress/ETA lines, phase markers, and optional per-file `--verbose`
  timing lines while keeping JSON output on stdout.
- `muzaiten features refresh` now streams completed analysis rows to `features.sqlite`
  during long runs and exits cleanly with `"canceled": true` after SIGTERM or
  SIGINT, so canceling a scan preserves completed work for the next run.
- `muzaiten features refresh` is substantially faster on large libraries: mel
  analysis now skips zero filterbank weights, reuses per-thread filterbanks,
  groups tracks with a duration sliding window, and computes chromaprints
  in-process after a conformance check against fpcalc-era fingerprints.
- Audio analysis now has explicit power levels. `muzaiten features refresh --power`
  accepts `background`, `balanced`, and `turbo`, reports the effective power
  and job count in JSON, and the app persists `Library > Audio analysis >
  Analysis power` with a background default.
- Audio analysis progress in the app now shows count, rate, ETA, elapsed time,
  and final elapsed/per-track summaries; the status dialog also shows live scan
  state and the last successful analysis run.

### Changed

- `CLAP provider scan operation` now submits bounded audio batches to CLAP (eight files
  by default, configurable with `--batch-size`) instead of starving CUDA with
  one-file model calls. Each completed batch is committed as a durable resume
  point, so a later decode/model failure does not discard earlier work. Since
  non-fusion CLAP consumes one 10-second window, scans now seek directly to a
  stable uniformly distributed window instead of decoding and discarding the
  rest of every track, with up to four bounded decodes running concurrently;
  an empty beyond-EOF seek caused by inaccurate duration metadata falls back
  to the first bounded window, as does a seek that stalls for 30 seconds on a
  poorly indexed container.
- Scalar analysis is now `muzaiten-dsp-v2`: a first-party, allocation-free
  fixed-2048 real FFT replaces the complex-double STFT while keeping
  double-precision power and reductions. A four-minute analysis fixture drops
  from about 893 ms to 141 ms on the reference development machine. Existing
  v1 scalar rows refresh through the normal progress/cancel/resume feature
  phase; decoded identity, Chromaprint groups, tempo, energy, loudness, onset
  rate, and zero-crossing semantics are unchanged, with only tightly bounded
  spectral floating-point deltas. Post-integration streaming (gated loudness
  through a block ring, virtual reflected padding) brings the fixture to
  about 131 ms with bit-identical output.
- Analysis workers hold far less memory: whole-track double arrays and the
  duplicate raw PCM byte copy are gone, so each in-flight track costs one
  float PCM copy instead of roughly five duration-scaled buffers. On a
  deliberately hostile corpus (DSD, 96/192 kHz, 79-93 minute tracks) an
  8-worker feature refresh peaks at ~2.7 GiB instead of ~4.8 GiB — and
  instead of the ~20 GiB observed in the field on the v1 spectrogram path.
- Scalar features are now consumed only when their per-row DSP version matches
  the running build, so radio never treats an untouched old store or a
  cancel/resume mixed-version store as current. The analysis status dialog,
  `muzaiten features-status`, and `muzaiten features` JSON now expose the stale
  portion without redefining the existing total featured count.
- Feature fill now uses the configured analysis worker count to decode and
  analyze stale group representatives concurrently while keeping
  `features.sqlite` writes serialized and resumable.
- Feature-only refreshes copy fresh representative scalars and skip redundant
  Chromaprint regrouping when all successful files already have group ids. On
  the measured 77,590-group store, a warm refresh completes in about 2.7
  seconds with zero decodes instead of repeating hours of audio work.
- Changed-file scans now regroup only new or changed tracks and the old groups
  they can split or merge, while preserving unaffected connected components
  and stable ids. An exact copied 99,159-file / five-change run spent about
  1.8 seconds grouping and 2.85 seconds end to end, replacing a full-library
  regroup observed running for more than 17 minutes. Initial scans and
  interrupted-state recovery retain the exact full regroup fallback. Loading
  Chromaprint only for affected duration neighborhoods reduced peak RSS from
  about 894 MiB to 380 MiB in a paired replay while slightly improving time.
- Changing `Analysis power` while a scan is running now applies immediately:
  the scan stops (keeping all completed work) and restarts at the new power.
- The analysis progress rate (and its ETA) now reports recent throughput
  over roughly the last minute instead of the lifetime average, which after
  hours of scanning barely moved and hid the effect of power changes.
- The audio-analysis menu action is now `Stop analysis`, and stopping says
  explicitly that completed work is saved and the next run resumes.

### Fixed

- Gapless track changes no longer leak the handoff into the progress bar:
  between playbin's `about-to-finish` and the audible switch, the outgoing
  track's duration is held so the bar runs to 100% and snaps straight to
  0:00/new-length instead of jumping through bogus intermediate ratios
  (100% → ~20% → 0%). The new track's duration is published in the same tick
  the queue advance commits.
- Seeking is now robust around track boundaries: flushing seeks are never
  stacked (a slider scrub coalesces onto the in-flight seek and re-issues the
  latest target on completion), a seek during the armed gapless handoff
  window — where playbin's behavior is undefined and could wedge the pipeline
  at 0:00 — cancels the handoff and deterministically reloads the audible
  track at the target position (re-arming the prepared next track), and a
  4-second watchdog reloads the source if a flushing seek never completes, so
  a wedged pipeline self-heals instead of requiring a manual track switch.
- Seeking while paused with a released output device (bit-perfect /
  release-on-pause soft pause) now retargets the resume position instead of
  being silently dropped by the READY pipeline, and the position shown while
  scrubbing updates immediately instead of snapping back until the seek
  completes. A backward seek in the last seconds of a track also no longer
  falsely triggers the gapless queue advance.
- Pausing in a release-on-pause profile no longer loses the resume position to
  0:00 when the position query fails transiently (e.g. mid-flush).
- Seeks are now sample-accurate (`ACCURATE` instead of `KEY_UNIT`), which also
  fixes an "Internal data stream error" that key-unit seeks near the end of
  FLACs without a seektable (e.g. ffmpeg-muxed rips) triggered in flacparse.
- A pipeline error no longer freezes the transport: the backend first retries
  the current source in place (one bounded attempt per position — decode
  errors after a seek and transient stalls recover silently), and starting any
  track from the error state rebuilds the pipeline, so a genuinely unplayable
  file reports its error once and the next play works instead of requiring a
  track switch to revive playback.
- `CLAP provider neighbor operation` now scales to real libraries: the cosine
  neighbor rebuild works in fixed-size blocks instead of materializing the
  full group-by-group similarity matrix (24 GB at 77k groups) and ranking it
  in pure Python. Ranking semantics are unchanged (highest cosine first,
  ties by ascending group id) and pinned by a conformance test.
- The Analysis status dialog `Files` row no longer clips large counts such as
  `99,159 (98,561 ok, 598 failed)` at the default size; form fields grow with
  the dialog width.
- Incremental audio analysis scans (and cancel + resume) no longer wipe the
  whole `features` table and serially re-analyze every unchanged group
  representative; existing feature rows are preserved and only stale or new
  groups are recomputed. A scan that analyzed nothing also no longer
  overwrites the last-run summary.

## [2026.07.07]

### Added

- Documentation restructure: the README is now a concise front page and the
  deep guides moved to docs/ (search, radio/recommendation engine,
  playlists, controls, muzaiten reference, runtime paths).
- Track context menus now share one canonical action builder across the library
  table, queue, search results, playlist items, file explorers, and Music
  Explorer inline tracks. The shared menus add `Copy path`, make Search expose
  Start Radio and taste flags, add taste flags to playlist items, and use
  consistent ordering, count suffixes, checked flag state, and ellipsis glyphs.
  Album and artist menus also gained the missing playlist/radio/play-all
  actions, and the player-bar artwork can now reveal the current track in the
  library or file manager.
- Empty-area context menus now expose view-level actions in the queue, library
  track table, search results, Music Explorer, and playlist item table, so a
  right-click on whitespace no longer dead-ends common queue, search, layout,
  and playlist commands.
- The menu bar was reorganized around what muzaiten actually is. "File" is
  now "Library" (everything in it manages the library) and hosts the MPD
  source config that previously hid under Settings. Radio gets its own
  top-level menu: start radio / artist radio from the current track, stop
  radio, the Rediscovery and Deep-cuts mixes (replacing the two-item Mixes
  menu), and — reachable at last WITHOUT an active session — Adventurous,
  Exploration, Radio batch size, and Radio shuffle percent (the radio
  indicator button's right-click menu still mirrors the session controls).
  A Help menu with About muzaiten shows the exact running version for
  reports.
- Radio and Library now expose Stage-4 curation in-app: `Radio > Genre
  curation...` edits aliases and ignored radio genres while showing the folded
  vocabulary, and `Library > Audio analysis` opens read-only status and
  duplicate-copy dialogs with pin/unpin controls.
- `Library > Audio analysis > Analyze library audio` now starts the bundled
  `muzaiten features` from inside the app, with live menu progress, cancel, and a
  completion summary. The indexer gained a `--progress` stderr stream so JSON
  stdout stays machine-readable.
- `Radio > Scoring weights...` now edits the active scoring weights, manages
  named tuning profiles, and can save suggestion-only learned profiles from the
  same local radio telemetry used by `muzaiten radio-learn`.
- Clean-room scalar extraction is now live end to end: `muzaiten features` is a
  C++ binary built with the app, writes schema-v3 `features.sqlite` rows with
  DSP tempo/loudness/energy/spectral scalars, and replaces the GPL-blocked
  bliss sidecar plan. The Rust indexer crate and top-level `sidecar/` layout
  were retired; the optional CLAP embedder now lives under `tools/features-clap`.
- Start Radio: seed a radio session from any library track
  (`muzaiten start-radio <path>` / `stop-radio`, plus a UI entry). Picks are
  scored by genre, era, rating and listening affinity, with a novelty bonus for
  the unheard and artist/album throttling so a session never stalls on one
  artist or album — and every pick records why it was chosen. Song no-repeat
  now follows MusicBrainz recording IDs when available, falling back to folded
  artist+title, and the album cap follows MusicBrainz release groups so
  remasters/deluxe editions count as the same album. Listening affinity is
  pooled across every library path with the same song key, so a FLAC album copy
  and a compilation/portable copy strengthen the same recommendation signal
  instead of diluting each other. The shuffle button now includes Radio shuffle,
  an ambient taste-aware shuffle mode that uses the radio engine for library
  pulls without starting a visible Start Radio session; its pull chance defaults
  to 80% and is configurable from the Radio menu. Hovering a radio
  pick in the queue now explains the choice with a human-readable summary and
  the numeric scorer breakdown. Powered by the play history, imported scrobbles,
  and genre data added in the previous
  slices. A "Start Radio" context-menu action, seeded from the clicked track,
  is now available in the library track table, the queue (sidebar and
  full-screen), the playlist view (per-item and per-playlist/saved-queue,
  seeded from its first resolvable track), the library/free-roam file
  explorers (only for files that resolve to a scanned library track), and the
  music explorer's expanded-album track list. Starting radio snapshots the
  current queue to the backlog first, the same way Clear queue does, so
  "Restore previous queue" can undo it; those radio-origin entries are tagged
  and labeled "Radio session <timestamp>", and kept in their own 15-entry
  bucket so repeated radio starts no longer evict regular automatic restore
  points. Regular automatic queue snapshots also keep 15 entries by default;
  either bucket can be switched to unlimited from Saved queue limits. The player
  bar shows a radio indicator button next to shuffle/repeat while a session is
  active; clicking it stops the radio and keeps the queue. Genre matching now
  canonicalizes engine-side aliases before matching and weights shared genres
  by rarity (IDF) instead of a plain overlap ratio, so multilingual variants
  like "clássica"/"classique" can count as "classical" while the raw scanned
  genre tags remain untouched; the starter alias set is intentionally small and
  will grow through user curation. A broad or junk genre like "Other" can no
  longer dominate a session by itself; tagger placeholder genres ("Other",
  "Unknown", "Various", ...) are ignored entirely — they
  never seed a candidate pool or count as a genre match — and every session's
  candidate pool always blends in a random library slice so radio can escape
  a single genre cohort even when the seed's only genre is uninformative.
  Crowded tag-soup genre lists now dampen the genre score instead of saturating
  similarity by offering many broad overlaps, and the scorer can load runtime
  JSON weights from `radio.scoringWeights` for no-rebuild tuning.
  Skips are only held against a track when they happen before the scrobble
  threshold (half the duration, capped at 4 minutes) — skipping near the end
  is a listen, not a dislike — and a lone skip on a barely-played track is a
  light penalty rather than a maximal one. Radio now fills the queue in
  batches (default 15, configurable) instead of generating one pick at a time,
  so upcoming picks are visible in the queue and can be pruned like any other
  row; a run of three early skips in a row regenerates the not-yet-played
  picks from the drifted mood. The player bar's radio indicator button gained
  a right-click menu exposing exploration (a persistent 0–100 setting plus a
  per-session "Adventurous" boost to 85) and the batch size. Play events
  originating from radio picks are now attributed source "radio" instead of
  riding along as "library_shuffle"/"queue_auto". Manually adding tracks while
  radio is active is now a defined part of the session contract: queued rows
  play normally, then join the rolling radio mood once they are heard. Removing
  queue rows now records local, record-only telemetry for future inspection,
  including whether the row was an unheard radio pick, without feeding that
  signal back into scoring. Active radio and mix
  sessions now survive app restarts: the visible queue resumes from the saved
  queue state, while the radio brain restores its sequencing constraints and
  rolling mood but rebuilds candidates and listening affinity from fresh data.
- Rediscovery and Deep cuts mixes: the Mixes menu and
  `muzaiten start-mix <rediscovery|deepcuts>` can now start seedless,
  radio-backed sessions over long-unheard favorites or rarely played tracks by
  artists with strong listening history. Mixes reuse the normal radio queue,
  reasons, indicator, stop control, exploration, and batch-size behavior.
- Start Artist Radio: right-click an artist in the library sidebar or run
  `muzaiten start-artist-radio <artist>` to seed radio from that artist's
  aggregate genres and era. The session opens with a representative track by
  the artist, then uses the normal radio batching, explanations, reroll,
  restore, and stop controls.
- Taste controls: tracks can be marked "Never play on radio" or "Don't learn
  from this", applying to every library copy of the same song; Listening
  History can also forget a song's local recommendation behavior without
  deleting the user's scrobble history, with imported listens removed only when
  explicitly requested.
- Scrobbler history backfill: muzaiten can now import your historical listening
  data — full timestamped listens from ListenBrainz and per-track play counts
  from Last.fm (`user.getTopTracks`) — into `history.sqlite`, matched to library
  tracks by recording MBID or folded artist+title. Imported rows live in their
  own tables and never re-scrobble; re-running is cheap and incremental. The
  data feeds the upcoming recommendation engine. An interrupted ListenBrainz
  import (persisted resume cursor) now resumes automatically ~20s after
  launch, unless it was explicitly canceled — cancel is the only thing that
  stops eager auto-resume. The Scrobblers menu shows live import/sync
  progress (processed/stored counts, the point reached, and a total when
  known) with start and cancel actions, and `muzaiten scrobble-backfill`
  gained `status` and `cancel` alongside `<listenbrainz|lastfm>`. Transient
  ListenBrainz failures (its deep-history pages are flaky) self-heal: rate
  limiting waits out the advertised window, a run that gives up retries on
  its own ten minutes later, and the status shows the cumulative stored
  total so a resumed run's counters don't read as data loss.
- Queryable genres: the GENRE tags already captured in each track's metadata
  are now mirrored into a `track_genres` table (split on common separators,
  deduplicated case-insensitively), populated on scan and backfilled once from
  the existing library without a rescan. Groundwork for genre-based
  recommendations; the accompanying schema bump triggers a one-time search
  index rebuild on first launch.
- Queryable genre splitting now also treats `|` as a separator, so tags like
  `Alternative | Other` no longer survive as one folded genre. A one-time
  library migration rebuilds `track_genres` from the already-stored metadata
  blobs without rescanning files.
- `muzaiten genre-report` now dumps the folded genre vocabulary offline with
  document frequency, radio-style IDF, alias/stoplist status, sample artists,
  and curation flags for near-duplicates, separators, classifier-looking tags,
  and non-ASCII genre names.
- `muzaiten radio-reasons` now prints the active radio session's stored pick
  explanations, including scorer components, so tuning can inspect the live
  queue without hovering UI tooltips.
- Radio can now ignore curated real genres without hiding them elsewhere:
  schema v14 adds `radio_ignored_genres`, radio session genre joins/scoring skip
  ignored canonical genres, `genre-report` marks them, and `muzaiten`
  provides `radio-genre`/`genre-alias` curation verbs.
- `muzaiten radio-weights` now exposes validated get/set/save/apply/list/remove
  commands for radio scoring weights, with named profiles stored in the library
  database and active changes taking effect on the next radio session.
- `muzaiten radio-learn` now suggests a local learned radio-weight profile
  from accumulated radio-pick telemetry and play outcomes; dry-runs print the
  multiplier table and JSON diff, while saves create a named profile for later
  explicit `radio-weights apply`.
- A standalone `sidecar/indexer` Rust crate now builds `features.sqlite`
  groundwork from generated or library audio paths: canonical decode hashes,
  fpcalc Chromaprint fingerprints, content groups, incremental scan state, and
  status JSON. Bliss scalar extraction is deliberately not linked because the
  available Rust bliss crates are GPL-only.
- The app now opens `features.sqlite` read-only when present and exposes a
  `FeatureStore` seam for later radio consumers, while
  `muzaiten features-status` reports local coverage without a running app.
- Radio now uses `features.sqlite` content groups when present: duplicate copies
  share one recommendation identity, candidate explanations follow the resolved
  queued copy, and playback prefers the highest-quality copy unless the user
  pins a different path. `muzaiten duplicate-groups`, `pin-copy`, and
  `unpin-copy` expose the local duplicate sets and per-group override.
- When `features.sqlite` includes scalar feature rows, radio scoring now adds
  explainable tempo and energy proximity components to the existing genre, era,
  rating, and history signals. Libraries without scalar rows keep the previous
  scores and explanations exactly.
- A standalone `sidecar/embedder` Python CLI can now add CLAP content-group
  embeddings and precomputed cosine neighbors to `features.sqlite` schema v2.
  The app accepts both schema v1 and v2 databases read-only; model weights stay
  outside the repository cache and are verified before use.
- When CLAP embeddings are present, radio now scores an explainable "sounds
  similar" audio component against the session's rolling sonic centroid and
  augments seeded/anchorless candidate pools with precomputed sonic neighbors,
  helping tag-poor tracks participate without changing behavior for libraries
  that have no embeddings.
- `muzaiten semantic-search "<text>"` now performs CLI-only free-text
  semantic library search by embedding the query through the optional
  semantic provider, cosine-ranking stored CLAP content-group
  embeddings, and returning each group as its preferred library copy with a
  score.
- Local play-event telemetry: every playback now records how it ended
  (completion, skip, stop, or session end), how much was actually heard, where
  the track came from, and which listening session it belonged to, stored
  locally in `history.sqlite`. No network use; groundwork for the upcoming
  recommendation engine.
- Local rating-change telemetry: every explicit track-rating edit now records
  an append-only event in `history.sqlite` with old/new rating values and the
  playback/UI context, without changing recommendation scoring behavior.
- Local radio-pick telemetry: generated radio picks now persist their scorer
  component breakdown, active weights, session kind, exploration value, and
  total score in `history.sqlite`, without feeding that data back into current
  recommendation scoring.
- `muzaiten scrobble-backfill reset <listenbrainz|lastfm>` clears a service's
  completed/synced marker so the next import re-walks full history. This recovers
  listens added *behind* an already-imported range, which the completed-import
  early-stop would otherwise never revisit; imported-listen dedup keeps the
  re-walk safe, and `reset` is refused while a backfill is running. README's
  `muzaiten` reference now documents the full backfill verb set.

## [2026.07.01.2]

### Packaging

- Release tarballs now contain the installed prefix tree directly instead of a
  staging-directory `./` entry, avoiding accidental target-directory permission
  changes when extracting the prebuilt archive.

## [2026.07.01.1]

### Packaging

- Release tarballs now normalize archived file ownership to root, so prebuilt
  AUR packages do not inherit the maintainer's local user/group ownership.

## [2026.07.01]

### Added

- The "/" incremental search now works the same way everywhere. The queue, both
  file explorers, and the playlist tracklist gain the main view's ncmpcpp-style
  behavior: "/" opens the search, Return confirms the constraint (so M-n/M-p keep
  cycling matches with the list focused), and Escape clears it. The queue's
  search previously had no confirm step, so cycling only worked while typing.
- Playlist tracklists now retain their scroll position and selection when
  returning to the view. While playing a playlist, `o` jumps directly to its
  current row; playlist edits, imports, and resolved matches update the live
  playlist-backed queue without interrupting the current track.
- Drag-dropping playlist files now queues onto an import already in progress
  instead of being rejected — drop more files at any time and they fill in turn.
- A running drop-import can be stopped per playlist via a transient "Stop import"
  right-click action; deleting an importing playlist also interrupts its import.
- The playlist view shows a dashed "Drop to import" overlay while an importable
  file is dragged over it, so the page's accept-drop behavior is discoverable.

### Changed

- Secondary screens are now built only on first use. Startup opens with just the
  library home in memory; the file explorers, search page, queue screen, and
  playlist view are constructed the first time you navigate to them, with saved
  view settings restored at that point.
- Background screens now release their memory when left idle. After about a
  minute on another screen, the file explorers, playlist view, search index, and
  the library's decoded cover thumbnails free their retained data and return to
  baseline memory, rebuilding it on return. Quick back-and-forth navigation
  within the idle window keeps everything resident, so it stays instant.
- Memory reclaim timings are configurable from Settings > Memory reclaim. Set
  the hidden-screen or deeper artwork-cache release interval to `0` to disable
  that tier; the deeper tier also asks the artwork cache to release retained
  decoded-image memory after a longer stay away from the library home.
- Scrobbler backlog-clearing actions in the menu now appear only while that
  service has pending scrobbles, with the pending count shown in the action.
- Listening history now labels manual resubmission actions as "Scrobble to
  Last.fm" and "Scrobble to ListenBrainz"; row state remains visible in the
  service columns.

### Fixed

- Releasing an exclusively-held card from bit-perfect output no longer leaves a
  "ghost" bit-perfect state behind. The Release device action flipped only the
  profile's mode to shared while keeping bit-perfect's pinned ALSA sink and hw
  device, so the persisted "shared" profile still opened the card directly —
  playback errored on a busy device without offering takeover, or silently ran
  bit-perfect on a free one, until the output dialog was reopened and re-saved.
  Releasing now materializes the full shared profile from the remembered
  shared-mode selections.
- Music Explorer's expanded album panel now scrolls with inline track keyboard
  navigation, uses the same view-wide `j`/`k`/`h`/`l` routing as the main
  library panels, and paints the expanded tracklist rows as a seamless custom
  table. Pressing `h` from the expanded tracklist now collapses back to the
  album grid as one step before a second `h` moves to the previous panel, and
  switching directly between expanded albums no longer flashes the intermediate
  collapsed layout. Albums without artwork now keep a neutral panel background
  instead of falling back to the app highlight color.
- The selected album in Music Explorer's grid now uses the same full-strength
  highlight as the library album grid when the panel is active, instead of a
  permanently dimmed tint, and dims only when another panel takes focus.
- Music Explorer's expanded tracklist selection now fills with the full app
  highlight to match its high-contrast text (it previously read as dimmed under
  the bright foreground), and its header reuses the even-row zebra shade so it
  tracks the album art tint instead of standing out as a flat opaque bar.
- Music Explorer no longer flashes the album grid or drops keyboard focus when
  the window is (de)activated by the window manager — selection colors are read
  from the active palette group so idle activation repaints to identical pixels,
  and keyboard focus is restored to the last-focused panel on reactivation so
  `hjkl` keep working without a click.
- Expanding, collapsing, and switching the expanded album in Music Explorer now
  reuse the existing grid cards and inline tracklist instead of rebuilding the
  whole middle panel. Previously each of these recreated every card, which
  blanked all album art until the async artwork cache reloaded it (a visible
  flash); the grid now only rebuilds when the album set or column count actually
  changes.
- Music Explorer no longer flashes its album art on redundant refreshes
  (re-selecting the same artist, returning to the view, unrelated rating
  changes): identical album sets are now a no-op, and genuine changes keep the
  cached art for albums that survive instead of clearing every cover.
- Music Explorer album cards and the expanded panel now paint opaquely, so a
  repaint during an expand/collapse/switch reflow no longer briefly blanks the
  album art or text before redrawing it.
- Double-clicking an album in Music Explorer no longer replaces the queue,
  matching the library album grid: play actions come from the album's right-click
  menu or from selecting tracks in the expanded tracklist. Single click still
  selects and expands the album.

- Library-wide shuffle no longer grows a playlist while playing it. When the
  queue is mirroring a playlist, the fresh library tracks shuffle injects join
  the live queue only and are no longer saved into the playlist — those tracks
  were never part of it. Your own adds to a playlist-backed queue still mirror
  (and still prompt) as before.

- Closing the window to the tray (or quitting) while a playlist drop-import was
  running no longer crashes: the worker is kept alive on hide and cleanly stopped
  and joined on quit, leaving the tracks matched so far persisted.

- Shuffle now remembers playback order in both directions: after stepping back
  with Previous, Next (or auto-advance) replays the exact tracks you just
  retraced instead of re-rolling, and only resumes fresh randomness once the
  remembered trail is spent. Picking a track clears the forward retrace trail;
  reordering or editing the queue still resets shuffle memory.
- Manually picking a track while shuffle is on now refreshes the no-repeat
  shuffle bucket from that track, while keeping Previous able to return to the
  track you left.
- Under shuffle, the rows between the current track and a higher row played
  earlier are no longer mislabelled as "play next": any shuffle jump (forward,
  backward, or repeat-all wrap) now collapses the play-next region.
- The right sidebar's queue / track-info / album-art split is persisted reliably:
  sizes are saved only from real user drags (never transient or panel-hidden
  distributions), so the track-info pane's height survives restarts and toggles.
- The queue tables (full-screen and the right-sidebar panel) no longer draw a
  faint rounded outline on the cell you last clicked.

### Packaging

- `make build` no longer echoes build-time Last.fm credential values from `.env`
  while configuring CMake.
- AUR package metadata now includes the Python runtime required by the installed
  `muzaiten-import` helper, and lists `yt-dlp` as the optional dependency for
  YouTube playlist import enrichment.

## [2026.06.23]

### Added

- Playlist items can be reordered by mouse drag, using the same single
  insertion-line cue as the queue (now a shared, reusable behavior).
- Undo (`u`) in the playlist items pane reverts the last reorder or removal,
  re-adding removed rows; scoped to the playlist view so it doesn't leak.
- Dropping playlist files onto the playlist view now imports without freezing:
  placeholder playlists appear immediately with a spinner by their track count
  and fill live as matching runs in the background. Matching is interruptible
  with `Esc` (partial playlists are kept). Drops are accepted only in the
  playlist view.
- When the queue is playing a playlist and that playlist is open, its tracklist
  highlights the currently-playing row, linking the view to playback.
- Search results (and the add/edit modal) show a codec · sample-rate · bitrate
  badge next to each result's duration.
- Double-clicking a result in the add/edit modal confirms it, like Return.
- The listening-history modal remembers its `Ctrl`+wheel row height.
- A `muzaiten-import` companion CLI is installed alongside the binaries, with two
  subcommands: `convert` (offline conversion of CSV playlist exports to the
  import JSONL) and `youtube` (yt-dlp enrichment of a Google Takeout CSV, a
  playlist URL, or a list of links — inputs are auto-detected by kind).
- The playlist context menu offers "Resolve multi-matches (best guess)" when a
  list has unresolved multi-match rows: it picks each row's top candidate and
  marks it Approximate, flagged for a quick glance rather than a silent match.
- The playlist add/edit modal shows a reference line above the search box for
  what the row being edited expects — "Imported as:" while an import is
  unresolved, "Missing track was:" for a missing row, "Editing:" otherwise.

### Changed

- Playlist item reorder moved from `Alt`+n/p to `Shift`+n/p; the keyboard cursor
  now stays on the moved row so reorders chain.
- Playlist delete is now `Ctrl`+D (was `d`); the `Delete` key still works.
- The add/edit search modal opens nearly as wide as the main window, and returns
  the cursor to the just-edited row on close.
- Playback → Release device is available whenever a held card can be returned
  (DSD takeover or a bit-perfect profile), not only after a DSD takeover; it
  hands the card back to PipeWire and switches to shared output. The idle
  auto-release timer now applies to bit-perfect holds too.
- The Output profile dialog's two toggles are now labelled "Shared" and
  "Bit-perfect" (the trailing "mode" was redundant next to a mode selector).

### Fixed

- Restoring a tray-hidden instance with a bare `muzaiten` command (no arguments,
  same state root) no longer crashes; it raises the existing window.
- The playlist add/edit search box's built-in clear button no longer overlaps
  the right frame border.
- The track-count badge beside a drop-import's spinner now ticks up live as
  matches stream in, instead of appearing frozen until the import finished.
- Scrolling the tracklist with the mouse during a live drop-import no longer
  snaps back to the keyboard cursor on every new row.
- Removed a stray focus rectangle that appeared on clicked track-table cells.

## [2026.06.21.1]

### Fixed

- Output-profile changes now use readiness-gated PipeWire hand-offs: bit-perfect
  playback stops before a card is returned, and shared playback targets the
  freshly rebuilt physical sink instead of a transient fallback or loopback.
- Native DSD takeover from shared output promotes the session to bit-perfect,
  keeping subsequent PCM playback on the already-acquired device.
- Restoring an output profile preserves the current track position and
  play/pause intent, including a delayed Take over after a busy-device error.

## [2026.06.21]

### Added

- Added DSD library scanning for `.dsf` and `.dff` files.
- Added native bit-perfect DSF playback to a direct ALSA device, including a
  shared-output PipeWire-takeover prompt and a Playback → Release device action.

### Changed

- DSD plays through the normal GStreamer path as PCM when resampling is enabled,
  so shared output remains seamless without taking over the device.
- A declined or timed-out takeover skips the contiguous native-DSD block once,
  then prompts again after another track successfully starts.

### Fixed

- Tray-hidden playback retains the takeover controller until it can return an
  owned device to PipeWire, rather than leaking or interrupting native output.

### Packaging

- Documented `gst-plugins-bad` and `gst-libav` as optional DSD dependencies.

## [2026.06.20]

### Added

- Playlist import can create one playlist per dropped file, or import into the
  playlist currently open.
- The import preview now streams matching results while they are found and
  offers an exact-only mode.

### Changed

- Multi-match triage can explicitly clear an unwanted match, and Add Song uses
  the saved search-ranking configuration.
- Matching now preserves source strings, timestamps, external IDs, provenance,
  and valid duplicate library copies for safe repeat imports.

### Fixed

- Fuzzy import matching better rejects confident-but-wrong matches while
  recognizing title separators such as `&`, `and`, and `+`.

## [2026.06.18]

### Changed

- Refined responsive table restoration, headers, panel borders, separators,
  and live theme updates for a more consistent native Qt appearance.
- Playlist sidebar sizing is now persisted without proportional-stretch drift.

### Fixed

- Table relayout and player-bar stylesheet changes no longer leave stale visual
  state behind.

### Added

- Added deterministic offscreen screenshot and typed-search demo capture tools
  used for publishing documentation.

## [2026.06.17]

### Changed

- Moved playback, MPRIS, IPC, scrobbling, tray ownership, and window lifetime
  under `AppCore`, allowing them to operate without a live widget tree.
- Closing to the tray now releases and rebuilds the main window safely while
  preserving active scan and playback state.

### Fixed

- Restoring the window correctly resumes playback and persists state on tray
  quit; the tray icon appears reliably after construction.

### Performance

- SQLite caches are shrunk after the window is released.

## [2026.06.15]

### Added

- Added per-output-mode device selection and bit-perfect PipeWire takeover.
- Added configurable track-information fields, order, display conditions, and
  resettable settings.

### Changed

- Extracted reusable track-info, reorderable-table, and settings components;
  album-grid sizing now packs cleanly at exact viewport widths.

### Fixed

- Fixed track-info condition editing, queue metadata enrichment, album-grid
  wrapping/flicker, and playback resume after bit-perfect takeover.

## [2026.06.13]

### Added

- Added repeat and shuffle modes, including library-wide shuffle, MPRIS state,
  and a gapless-safe next-track policy.
- Added fold-aware search across diacritics, non-Latin scripts, and Japanese
  readings, with a persistent on-disk index cache.
- Added `muzaiten search`, including streaming output and an interactive fzf
  picker, plus an IPC command for enqueuing multiple tracks.

### Changed

- Search indexing now streams and loads incrementally, keeping large-library
  startup responsive.

### Fixed

- Queue and playlist playback now keep their source identity and UI state in
  sync during play and restore.

## [2026.06.11]

### Added

- Added a dedicated playlist database and view, song search, sorting,
  M3U8/CSV export, saved-queue snapshots, and playlist-aware queue actions.
- Added playlist import from track lists and YouTube/YT Music via `yt-dlp`, with
  candidate matching, comments, and bulk import UI.
- Added local listen history, shared offline scrobble buffering, a local command
  socket, and the `muzaiten` client.

### Changed

- System-tray behavior, single-instance handling, transport state, and queue
  persistence were consolidated around the new playback core.

### Fixed

- Fixed playlist menu availability, progress updates during transitions, IPC
  startup races, external-volume persistence, and stale queue metadata rows.

## [2026.06.06]

### Added

- Added a faster scanner pipeline: parallel enumeration, placeholder-first
  inserts, lazy background tag filling, adaptive throttling, bit-depth capture,
  and path-metadata guessing.
- Added scan progress and safer missing-track handling, including queue
  play-next behavior and broader lazy folder-art fallback.

### Changed

- Tuned SQLite for burst scans and queries, batching scan updates and removing
  redundant per-track work.

### Fixed

- Rating updates now patch only the affected UI rows, and manual queue jumps no
  longer incorrectly mark skipped tracks as play-next.

## [2026.06.02]

### Added

- Added freedesktop installation, release packaging, AUR package definitions,
  user-space install/uninstall support, and distribution documentation.
- Added a full-screen queue, responsive table-column policies and configuration,
  incremental queue search, and a drag-and-drop panel-order editor.

### Changed

- Replaced RAM-copy audio preload with kernel read-ahead and reduced memory use
  in the search index.

### Fixed

- Hardened GStreamer preload/resume, MPD protocol parsing and cancellation,
  artwork decoding, scrobbling failures, and cross-thread scan cancellation.

## [2026.05.31]

### Added

- Added an fzf-style library search view with ranking, glob exclusions,
  keyboard-driven navigation, and configurable main-panel key bindings.
- Added live Qt scheme switching and improved album-grid/table navigation.

### Changed

- Search was refactored around a reusable matcher and optimized for lazy,
  low-allocation highlighting.

### Fixed

- Fixed restored paused-session audio blips, Last.fm authentication and form
  submission edge cases, queue play-next state, and popup-menu styling crashes.

## [2026.05.29]

### Added

- Added Last.fm scrobbling alongside ListenBrainz, with authentication, tests,
  now-playing updates, and persisted session behavior.
- Added a parallel incremental scan pipeline, compressed full-tag storage,
  SQLite artwork cache, lazy embedded-art extraction, and missing-track state.
- Added a keyboard-oriented file explorer with bookmarks, metadata columns,
  sorting, and configurable row density.

### Changed

- Queue layout, sorting, play-next controls, album-grid ordering, and overlay
  scrollbars were substantially refined.
- Adopted XDG-compliant data/state/cache/config storage with explicit path
  overrides and an INI configuration layer.

### Fixed

- Playback reliably releases an output device on pause or queue end and avoids
  stale queue-state drift during structural changes.

## [2026.05.25]

### Added

- Added MPRIS integration, configurable local source roots, source-directory
  settings, a reusable file explorer, queue drag reordering, and click-to-seek.
- Added explicit models for track and queue tables, Ctrl+wheel sizing, and
  persistent playback resume state.

### Changed

- Improved library scan responsiveness through deferred artwork loading and
  incremental album-grid population.

### Fixed

- Fixed pending rating visibility/synchronization, album-grid selection flicker,
  queue drop boundaries, and stale fallback artwork.

## [2026.05.24]

### Added

- Added a GStreamer playback backend with selectable output profiles.
- Added read-only MPD configuration parsing, protocol client, background library
  metadata import, and source-path lookup UI.
- Added track-information and compact-menu modes, queue context actions, and
  persisted explorer/queue layout state.

### Fixed

- Hardened prepared playback transitions and restored queue switching while
  exposing the imported MPD library.

## [2026.05.23]

### Added

- Established the application scaffold, SQLite library schema, tests, and a
  read-only local-library browser with folder artwork.
- Added background library scanning, an album grid, a persistent player bar,
  basic playback, a global queue, and rating controls.
- Added initial ListenBrainz scrobbling support.
