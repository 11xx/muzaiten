# Controls and keybindings

Press `1` for Queue, `2` for Library, `3` for Playlists, `4` for Search,
`5` for Files, `6` for History or `7` for Extensions. Press `2` again for
Music Explorer, or `5` again to switch between the last library folder and the
last folder outside it. Use `o` to locate the playing
track and `Ctrl+O` to locate the selection.

For V2 see [keyboard shortcuts](umber.md#keyboard-shortcuts),
[menus and playback](umber.md#menus-and-playback-controls),
[files and scans](umber.md#files-and-library-scans) and
[tray and shutdown](umber.md#system-tray-and-shutdown-lifecycle).

## Umber client

The Qt-free [`muzaiten-umber`](umber.md) desktop client shares Muzaiten's
interaction vocabulary (two-column neighbor resizing, responsive column hiding,
drag-to-reorder columns and tabs, separate or inline album artwork with four fit
modes, `Ctrl+scroll` density zoom, smooth scrolling, floating overlay
scrollbars, context menus, and the 10-menu top bar). Library panes use compact
floating top-right corner icon popovers (grouping, sorting, alignment, and
columns) paired with an on-demand bottom `/` panel search bar across Library,
Queue, Playlists, and Files. Per-scope keybindings (`[navigation]`, `[queue]`,
`[library]`, `[explorer]`), presets (`dired_hjkl`, `vim`, `dired`), and optional
explicit Library `focus-order` overrides are stored in declarative
`keybindings.dsl` (migrated once read-only from `state.sqlite` on first launch)
and edited in `Settings > Keybindings...`. By default Library `h`/`l` (and
remapped panel focus keys) traverse visible panels in `View > Panel order...`
order, skipping hidden panes. An explicit `[library] focus-order` overrides that
layout order until returned to automatic via **Follow Panel Order** in
`Settings > Keybindings...`.

Use **Help > Quit** in the full or compact menu to close the window and stop
the player. **Ctrl+Q** leaves a separately started player running. To close
only the window when attached, the tray also offers **Detach and Quit**.

**F11** opens [fullscreen Now Playing](umber.md#fullscreen-now-playing).
Inside it, **F10** opens the design chooser. **1** through **4** select
Glasswave, Sleeve, Groove and Aurora. **V** cycles through designs,
**M** toggles reduced motion and **Q** opens the Classic queue.
Development builds also provide [Now Playing Studio](umber.md#now-playing-studio)
on **F12** and spatial pins on **F9**.

In Classic, development builds with Umber Studio support these shortcuts.

- `F12`: toggle the live Umber Studio panel (`Element`, `Theme`, `Layout`, and
  `Inspector` tabs)
- `F9`: toggle node-anchored Spatial Pin mode (click any element to attach a
  note and capture a lossless `.jxl` + `.umbf` pair). Use `Enter` to save
  the note. Settings and ordinary dialogs accept pins. Credential screens
  block capture and shortcut recording receives its own keystrokes.
- `Ctrl+B`: toggle persistent OKLCH layout bounding boxes while Studio is open

See [Umber desktop client](umber.md) for the complete `muzaiten-umber` shortcut
table, `.layout`, `.skin`, and `keybindings.dsl` customization, and CLI options.

<details>
<summary>Historical Qt Widgets controls for isolated regression tests</summary>

The mappings, menus and dialog behavior below describe the historical
test fixture. Use the [Umber guide](umber.md) for installed builds.

The player bar, menus and navigation appear while the library opens. Choose a
tab to see its loading state. The selected view fills in when the runtime is
ready. Playback and storage changes become available after recovery and queue
restoration. A storage error identifies the affected store and offers a retry.

## Global

- `1` — queue view (press again to reveal the currently playing row)
- `2` — library panels view (artist sidebar, album grid, track table); press
  again to switch to the music explorer
- `3` — toggle between the library explorer and free-roam file explorer
- `4` — library search view ([search.md](search.md) has the full key
  table and query syntax)
- `5` — playlist management view ([playlists.md](playlists.md))
- `o` — find the current track in the active library view
- `r` / `s` — cycle repeat / shuffle modes (shuffle includes the
  taste-aware Radio shuffle; right-click a mode button to reset it)
- `Ctrl+scroll` over the queue, search results, or file explorers —
  adjust row height

`Settings > Keybinds…` shows every screen's keys. On the Queue, Library and
File explorer screens it changes them over a chosen preset: select an action,
then **Add key** and press the key, or click a key to remove it. Actions with
no key by default can be given one. A key another action already uses asks before
it moves; the window keys (`1`–`5`, `o`, `r`, `s`) are refused, since the
window handles them before any screen. A key you give an action runs it even
where the screen otherwise uses that key itself (such as `Return` or `/` in the
file explorer), and a key you remove does nothing. In the queue's search field,
the Close search, Next match and Previous match keys apply; a key that types
text stays text there. **Reset to preset** undoes one action, taking back its
preset keys from any action that took them, and **Restore the … defaults** a
whole screen. **Find a key…** shows what the next key you press does on that
screen. With changed keys, the file explorer's key hints list the keys in
effect. Search, playlist and window keys are fixed.

The player bar carries the current track's album art on every view except the
library ones, where the right sidebar shows it at full width. Service tracks
show their verified cover when the playing source and its account authorize
artwork delivery. The cover is available with the service catalogue closed.
Missing or unavailable covers use the placeholder. Right-click the art for
**Find in library** and **Open containing directory**.

## Queue

The queue view and the library's queue sidebar share these keys:

- `j`/`k` (or `n`/`p`, arrows) move the cursor; `Return` plays the cursor row
- `Shift+N` / `Shift+P` move the selected rows one place down / up; a
  contiguous selection moves as a block, otherwise the cursor row moves

While the sidebar refreshes after a queue edit such as **Play Next**, cached
tracks stay visible. Wait for the refresh to finish before selecting, playing
or moving those rows.

Playing a track keeps the queue where it is and moves the cursor to the
playing row, scrolling only when that row is off screen. `1` and `o` in the
queue view center the playing row. Clicking the player bar's buttons and
sliders leaves keyboard focus in the current view, so its keys keep working;
Tab still reaches them.

Muted extension rows show their waiting reason on hover. When playback waits
for accounts to load, the queue cursor and the play-next range stay in place.
On startup, a restored service track waits for its account, then prerolls
paused at the saved position. Press Play to listen and start its provider
playback session. Local files restore their saved playing or paused state.

## Context menus

Every track surface (library table, queue, playlists, search results,
explorers, music explorer) shares one menu vocabulary: play/queue actions,
`Add to playlist…`, `Start Radio` (`Start Radio (N)` for a multi-selection), the
taste flags (`Never play on radio`, `Don't learn from this`), `Find in library`,
`Open containing directory`, `Copy path`, and `Properties`. Albums and artists
carry collection-level equivalents (play/queue all, add album to playlist,
start radio). A mixed selection ignores rows that are not in the library; the
first library track plays and the other library tracks become equal starting
points. Right-clicking
**empty space** opens view-level menus: queue-wide actions in the queue,
play-all/layout in the track table, search options in search, sort/alignment in
the album views.

Refreshing a track list or playlist keeps your selection, the keyboard cursor, and the scroll position on the same rows, even when the rows move.

## Extensions

`Extensions → Manage extensions…` opens the manager: enable or disable
helpers, inspect their state, errors, and reporting backlog, and run their
actions. An enabled helper starts on demand; its extension-provided actions
appear as `Extension: Action` entries in the same menu.

With the GStreamer backend, an extension stream has eight seconds to preroll.
After playback starts, ten seconds without audio pauses the stream. Seeking
gives the stream a fresh ten seconds to deliver audio at the requested position.
These deadlines apply while playback is requested. The queue row and status bar show which timeout occurred. Press Play
to retry the selected row, or activate another row to play it.

During a seek just after playback starts, Play/Pause pauses the track
at the requested position.

Stopping playback or disabling an extension cancels its active and
prepared reads. Each closed reader returns its streaming capacity.

A failed source reports one error if recovery fails. Once a replacement
opens, errors from the discarded source do not interrupt it.

## Stop after

Choose `Playback > Stop after`, or right-click anywhere on the player timeline.
Both offer `15 minutes`, `30 minutes`, `1 hour`, `2 hours`, `Current song`, `3
songs`, `5 songs`, `10 songs`, and `Custom…`. `Custom…` opens a dialog with
minute values from 1 to 1440 or song values from 1 to 999. Arming a new
condition replaces the previous one. `Cancel Stop after` is available while a
condition is armed.

Song conditions count songs that finish naturally. Manual Next, Previous,
direct queue jumps, seeking, and pausing do not count. A deadline pauses
playback in place, and Play resumes the same position. After the last counted
song, an existing next song is ready to play but remains paused; if there is no
existing next song, playback stops on the completed song. Queue contents and
order, radio activity, and radio refill behavior are unchanged.

The `Stop after …` indicator is in the player bar between the timeline and
volume; click it to cancel immediately. Stop-after conditions are process-local
and are not restored after restart.

## Settings worth knowing

Use `Ctrl+,` to open Preferences & layout. Type a setting in **Find a
setting** (`Ctrl+F`), use the arrow keys to choose a result and press
`Enter`. `Ctrl+Tab` and `Ctrl+Shift+Tab` move between categories.

Choose a switch, option or stepper to change it immediately. Press
`Enter` or leave a text field to commit a valid edit. `Escape` cancels
an unfinished edit. Closing Settings keeps completed changes.

- **Appearance > Display** controls the color scheme, track row height,
  cover column, player bar position and long text in Track Info.
  **Reset appearance** restores these controls to the Classic defaults.
- **Appearance > Layout** contains workspace presets, skins, bar visibility,
  the Album and Rating columns and the position of the current tab.
  Use **Panel order** for Library panes and **Shortcuts** for traversal.
- **Queue** controls how Play handles tracks, albums, playlists and mixes,
  plus Autoplay and its source. Adjust volume, repeat and shuffle in the player.
- **Audio output** applies profile changes to playback. **Take over** and
  **Release** act on the displayed device only when you press them.
- **Audio analysis** remembers the power choice for the next analysis job.
  Starting analysis, setting a provider executable and checking the provider
  are separate actions.

- The artist sidebar shows a loading message during its first read. If the
  read fails, the sidebar displays the error. A completed empty listing shows
  **No artists in this library.**
- `Library > Source directories…` — scan-enabled and library-visible roots;
  `Library > Link roots…` maps stored paths to local mounts.
- `Library > Audio analysis ▸` — run the audio analyzer, choose
  `Analysis power ▸ Background`, `Balanced`, or `Turbo`, inspect coverage,
  manage duplicate copies ([radio.md](radio.md)). `Stop analysis` keeps all
  completed work — running the analyzer again resumes where it stopped —
  and changing the power during a scan applies immediately by restarting
  the scan at the new level.
  `Semantic provider setup…` and `Download semantic model…` show a cancellable
  waiting dialog while checking provider status, with a 45-second timeout.
  Playback and the main window remain responsive during the check. Starting
  another setup or download request, changing a provider or analysis-store
  path, or closing the main window cancels pending status and consent.
  A model download starts only after confirming its source, license, size,
  cache location, and checksum; providers that report an audio-only size
  also offer `Audio only` beside `Full model`.
- `Playback > Output profile…` — transport and output, direct device,
  software volume, resampling, sink release on pause, read-ahead. Native
  bit-perfect DSD
  (`.dsf`) needs a direct-capable device selected here with resampling
  off; with **Allow resampling** DSD decodes to PCM for shared output.
  A saved DSD track that needs device takeover waits for the first window and
  prompts there. A newly started DSD track that needs takeover is skipped
  after the window has been closed to the tray; open it to approve a new start.
  If an output choice cannot be saved, the status bar reports the storage
  error. The choice remains active until the app exits; the next launch uses
  the last saved profile.
  See [Audio output](#audio-output) for how the destination is chosen.
- `Playback > Resume behavior…` — whether position and playback state are
  restored across launches.
- `Radio > Anchor for new sessions` — choose `Stay near the starting song` or
  `Drift with what plays` for new seeded and artist sessions.
- `Radio > Customization…` / `Radio > Genre curation…` — engine tuning
  ([radio.md](radio.md)).
- `View > Track information panel…` chooses fields shown in the right-side
  info pane. `View > Album art resolution…` sets the local Now Playing size.
  Grid and service views request their own sizes. `View > Artwork cache...`
  shows disk use and the recommended budget. Choose `Use Auto` to follow
  library growth or set a fixed size in MiB. `Clear Cache` requests fresh
  covers and asks enabled artwork extensions to clear cached images on
  their next use. See [cache behavior](state-and-paths.md#artwork-cache).
- `View > Retry missing artwork` checks the covers missing from the visible
  rows and the player. It keeps existing covers on screen.

The History menu and **Settings > Preferences & layout > Scrobbling** open
the same two tabs, **Scrobblers** and **Listening history**. The entry
determines the initial tab.

The **Threshold** line uses whichever comes first, a percentage of the
track or a number of seconds played. The defaults are 50% and 240 seconds.
For a track of unknown length, only the seconds value applies. Drag a number
sideways or turn the wheel over it. One wheel step changes the value by one.
Click to type a whole number (1–100% or 1–3600 seconds), press `Enter` to
confirm or `Esc` to cancel. Changes apply to the next play.

- `History > Scrobblers ▸ > Manage scrobblers…` — every scrobbling
  destination in one list: Last.fm, ListenBrainz, and any number of
  ListenBrainz-compatible servers such as Koito. Each row carries its own
  switch, name, **Credentials…**, status and pending count. ListenBrainz and
  Last.fm use fixed names and endpoints. Click the name or address beside a
  pencil to edit that field on a custom server. Press `Enter` or leave the
  field to save, or press `Esc` to cancel. A custom server keeps its
  credential and delivery history when renamed or moved. **Test** checks the
  saved credential at the current address and reports the account, a refusal
  or a missing response. A storage failure is shown in the row and in
  **Credentials…**. A server with no address cannot be enabled.
- **Credentials…** shows whether a legacy settings copy is in use or retained.
  To keep using the legacy credential, close the dialog. To use private
  storage, choose **System keyring** or **Passphrase vault** and select
  **Move to private storage**. Muzaiten verifies the destination copy before
  using it and keeps the original settings copy. If a copy fails, the
  previous credential stays in use. If storage is locked or unavailable
  after a successful move, delivery waits for the private credential.
- For a new compatible destination, select storage, enter the token and
  choose **Save token**. The password field starts empty, including when
  replacing a token. **Session only** keeps the credential until Muzaiten
  exits. **Create vault…**, **Unlock vault…** and **Lock vault** manage the
  profile’s vault. **Refresh status** checks storage. **Resume scrobbling**
  appears for an enabled destination with a saved credential and a recorded
  error. It retries the credential and resumes delivery when online. Use the
  row switch to enable a disabled destination.
  **Disconnect** confirms removal of the active credential and any retained
  settings copy for that destination. Its pending listens stay queued.
- **Last.fm API settings…** configures Last.fm application credentials.
  Choose storage for a new user sign-in, or use **Credentials…** to manage an
  existing session. **Authorize again** replaces a protected user session
  after browser authorization and verified storage. **Log out** removes the
  user session. The API key and shared secret are application credentials.
- A destination enabled in the middle of a track announces the current
  track. A listen becomes due to a destination only if it was enabled before
  the track counted as listened. Confirming removal of a custom destination
  lets accepted history queue edits finish, deletes its credential, discards
  its delivery records and removes it from the configuration. This continues
  if you close the Scrobblers manager while Muzaiten is running. Local
  listening history and other destinations are kept.
- If storage refuses credential deletion or the result cannot be confirmed,
  the destination and its delivery records stay configured. If a later step
  fails, the disconnected destination remains available for retry. Reopen the
  manager and hover over **Removal incomplete** for the outcome. Unlock or
  restore storage as needed, then confirm removal again. A retry also works
  after an app restart if the destination is still listed.
- The Scrobblers menu also provides offline mode and history backfill.
- `History > Listening history…` — pick one or more destinations to see and
  manage their delivery state, or pick none for a read-only overview. The
  destination popup stays open while you toggle entries, so several can be
  picked in one visit; the `Scrobbled` column, the summary, and the queue,
  retry and clear actions all apply to exactly what is picked. The choice
  lasts as long as the window.

## Audio output

**Shared** output plays through the system sound server (PipeWire, or
PulseAudio). The session manager chooses the destination of every stream
muzaiten opens: it follows the system default output and remembers where
muzaiten was last moved in a mixer such as pavucontrol or Wiremix. A move
made while a track plays holds for the tracks after it, including across
pauses, sample-rate changes between tracks and error recovery.

When an output disappears, the sound server moves playback to another one.
muzaiten never treats that fallback as a choice: the next stream it opens
asks for no particular output, so the session manager can put playback back
once the original output returns.

In `Playback > Output profile…`, the **Shared** side has two separate
choices. **Transport** is how muzaiten talks to the sound server: Auto uses
GStreamer's PipeWire plugin when it is installed (and the build can follow
PipeWire streams) and PulseAudio otherwise;
the ALSA transport cannot choose an output. **Output** is where shared audio
goes: `System managed` (the behavior above), or one listed playback output,
virtual outputs such as an equalizer included. A chosen output is kept by its
stable name, so it survives being unplugged, switched off or renumbered, and
other devices appearing or becoming the default do not move playback off it.
It affects muzaiten only; system defaults are never changed. The saved
output applies from startup, including when muzaiten starts in the tray and
plays before its window opens.

**Release output device on pause** closes the playback stream while paused.
Resuming restores the held position before audio becomes audible. With the
native PipeWire transport, reconnecting stays silent while the stream becomes
ready for that seek; pausing or seeking during reconnect keeps the latest
requested state and position, and the position display follows an explicit
seek immediately. Pressing Play while a paused track is still reconnecting
resumes from that position. Direct ALSA and native DSD pauses release their
exclusive device regardless of the shared-output preference.

If you pause just before a gapless track change, Play resumes the track
you were hearing at its held position. The next track stays queued and
starts at zero when the current track ends.

If a held position cannot be restored, playback stops with an error instead of
starting from the beginning silently. That happens when the stream is not ready
for its seek within 15 seconds of resuming, when the source refuses the seek,
or when the pipeline fails during the restore. The output stays silent, and
Play starts the current track from its beginning. An output that returns
afterward does not start it.

A resume from the beginning holds no position to restore. If the pipeline fails
while that start prerolls, the error is reported as a pipeline error. The
abandoned start cannot begin playback when its preroll completes afterward, and
playback stays stopped until Play is pressed.

While a chosen output is missing, playback pauses at its position and resumes
there when the output returns, if it was playing; pausing, seeking or picking
another track meanwhile is respected. With **Play through the system output
while it is missing** checked, playback continues on the system-managed output
instead and moves back when the chosen one returns. When the output vanishes
mid-track, the sound server can play a moment of audio elsewhere before
playback pauses. Choosing another output meanwhile continues the held track
there, at its position, playing or paused as it was. A missing output stays
selected in the dialog, marked `(unavailable)`; a fallback never replaces it.

With a chosen output, moving muzaiten's stream to another output in a mixer
takes effect at once for every stream that follows, including the next track
and a sample-rate change. A second later it becomes the new choice, saved as
if picked in the dialog, also while muzaiten plays from the tray without its
window. With `System managed`, the session manager remembers mixer moves;
muzaiten keeps that setting. A move the sound server made because the output
the stream was on disappeared is a fallback and never becomes the choice.
Both transports see where the stream is linked: PulseAudio reports it, and
with the PipeWire transport muzaiten follows its own stream's links in the
PipeWire graph. A
build without PipeWire support cannot do the latter, so there Auto uses the
PulseAudio transport, and an explicit PipeWire choice says in the status line
that mixer moves are not followed.

**Bit-perfect** output opens one ALSA card directly. A card picked from the
list is remembered by its stable identity rather than its number (`hw:N`),
which changes across reboots and replugs and can pass to another card. Before
every open, retry, takeover or release, muzaiten looks the card up by that
identity. While it is absent, playback waits at its position, as for a missing
shared output, and resumes when the card returns under whatever number it now
has; muzaiten never opens, takes over or releases the card that took its old
number. The dialog lists an absent card as `(unavailable)` and keeps it
selected. A device typed by hand (such as `hw:CARD=Name,DEV=0`), or saved
before identities were recorded, is opened exactly as written. Native DSD
playback uses the same card under the same rule.

When the output reports that it is busy, local tracks and streams both show
“Could not open the audio output. Another application is using it.” In
bit-perfect mode, open **Audio output** and choose **Take over** if PipeWire
holds the selected card. This disconnects other applications from the card.
A file or decoding error alone does not indicate a busy output.

The line under both sides reports the transport in use (and why Auto chose
it), where playback is going, and whether it is waiting or falling back. A
waiting or falling-back output also shows in the status bar, and
`muzaiten status` reports it (see [cli.md](cli.md)).

## File explorers

`/` filters the open folder by name. Panel search (`Ctrl+F` or `Ctrl+S`) steps
through the displayed name/title, artist and album fields.
It does not match hidden parent paths or a tagged track's on-disk filename.
Untagged tracks show their complete filename, including extension; absent artist
and album values appear as muted em dashes. These are display fallbacks and do
not change the tags or stored metadata.

In a Core library, playing a file whose metadata
is pending prioritizes that file and starts it automatically when the read
succeeds. The status bar reports when the file cannot be played. Selecting
another track for playback, using the transport controls, stopping the scan,
or leaving the view cancels an outstanding play request.

Selectable keybinding profiles from the explorer context menu:

- **Vim-style**: `j/k/h/l` move, `gg`/`G` top/bottom, `Space` play, `a` add to playlist,
  `q` add to queue, `p` play next,
  `i` import, `f` open containing directory, `b` jump to start folder,
  `~` home.
- **Emacs/Dired-style**: `n/p` move, `Space` play, `a` add to playlist,
  `s` add to queue, `!` play
  next, `i` import, `f` open containing directory, `b` jump to start
  folder, `~` home.

`Backspace`, `Alt+Up` and the **Up one folder** button open the parent folder.
Press `Ctrl+L` to type a path. Set a start folder from the context menu; `b`
jumps back to it. See [Files layouts](umber.md#files-layouts) for the folder
panes, pinned folders and previews. The scanner and the explorer recognize AAC, AIFF, Monkey's Audio, DSD,
FLAC, MP2/MP3, M4A/M4B (MP4 audio), Matroska Audio, Musepack, Ogg
(`.oga`, `.ogg`, `.ogx`, `.opus`), True Audio, WAV, Windows Media Audio, and
WavPack files. Bare `.mp4` is not scanned, since a video file carrying an audio
track is indistinguishable from an audio one by extension. Playback still
requires a matching GStreamer decoder plugin.

In the default library, a file with a recognized extension that cannot be
read as audio still becomes a library row. `Track properties` shows the
reason under **Scan**. It exists
on disk, so it is not hidden. It is left out of radio candidates and of the
audio analysis pass, which would otherwise offer it up to be played or spend a
decode attempt on it. The reason is written when the file is scanned, so a
library built before this existed shows it after `Library > Force full rescan`.
Unsupported files are hidden by default — enable `View > List unsupported
files in explorer` while in an explorer view to show them.

Files reads folders from disk and marks the tracks the library holds. When a
drive or network share cannot be read, it lists the tracks the library has
recorded there and says so.

The scanner hands new files and tag results to a background library writer in
batches and waits for each one to be saved, and for the window to take in each
saved tag batch, before passing on the next. The window refreshes its views
from saved rows and makes none of the scan's writes itself, and a busy window
holds at most two tag batches, never a whole scan. The background metadata fill
works the same way.
If the library database rejects a batch, the scan or fill stops there: the
status bar shows one `Scan failed: …` or `Metadata fill stopped: …` message, a
source directory records it as its last-scan status, and a stopped fill waits
for the next scan instead of retrying the same files.

## Ratings and preferences in an isolated Core profile

The player bar and track stars draw the nearest half star. Hover over the
stars to read the exact score, such as **85/100**. Clicking a star sets its
half-star step. The player bar’s **Details** button and the track menu’s
**Rating & preference** submenu show the exact score and its stored state.

Use the heart to **Like** the playing track. Click a filled heart to **Clear
like**. The arrow beside the heart opens the preference actions, including
**Dislike**. A disliked track shows a separate **Clear dislike** control.
The heart can replace a dislike with a like. The same actions are available
from a single track’s **Rating & preference** submenu. A cleared preference
is distinct from a preference that has never been set. Preference edits have
no effect on star ratings, file tags, radio, collections or provider favourites.

Open **Rating conflict** or **Preference conflict** to see the held values,
origins and revision IDs. Select a row and choose **Resolve rating with
selected value** or **Resolve preference with selected value** to commit a
resolution. **Resolve by clearing rating** and **Resolve by clearing
preference** are also available. Withheld values appear as withheld. The
release’s stars and **Release rating** menu edit that release’s own rating.

## File ratings in the isolated catalogue

Use **File → Rating tags → Pending rating writes** to inspect each file
in a recording edit. The list shows the intended score or clear, the
latest captured observation and the file's outcome. Select a row and use
**Apply** to authorize writing the intended rating to that copy after its
current binding and capture are checked. Use **Keep file** to decline
the selected write. An exact score of 0 is a rating. Clear removes the
two interpreted rating tags. Applying a file rating leaves the recording's
already committed rating in place.

In an isolated Core desktop, use a track's rating stars in Browse or
**Rating** in the Library Explorer or Search row menu. The action checks
the file identity retained by the selected row and saves the recording
rating in Core. A view with only a path asks you to confirm the current
file, title and album before saving the rating. The file’s current capture
and binding are checked again before a local recording rating commits.

In the pending writes dialog, **Current recording copies** shows local
files whose captured tags differ from the current recording rating. Open
the same review from an explorer row with **Rating → Review file ratings**.
It includes copies added after the rating was saved. The file row shows the
edition or binding and the observed native rating fields. Apply authorizes
the selected capture. Keep file dismisses that comparison until its file,
binding or rating evidence changes.

**Split recording match** withdraws a selected local match between
recordings. It leaves the audio files alone and opens a review of prior
tag writes attributable to that match. The review shows the exact prior
rating fields. Use **Apply correction** to restore those fields to the
selected file after its current contents and binding are checked. Use
**Keep file** to retain its current tags. **Earlier splits** reopens this
review. A file that received another local rating or was changed
externally keeps its current contents.

The file worker retires its recovery original after Core has recorded
the verified publication and retained the prior rating fields. A retained
original is shown in the file outcome if the worker cannot prove or
complete retirement.

</details>
