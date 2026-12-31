# The desktop

Run `muzaiten gui`. To play a song straight away, open **Files**. To browse
by artist and album, choose **Library > Open library directory...** and
pick a folder. You can keep listening while muzaiten scans it.

## Library

Choose **Library > Source directories...** to check which folders belong
to your library. After adding music on disk, choose **Library > Scan
enabled source directories**. For a slower scan that reads tags again
even on unchanged files, use **Library > Force full rescan**.

DSDIFF songs (`.dff` and `.dsdiff`) are listed in the library but do not
play. When one comes up in the queue, a notice gives the reason and the
next song starts.
**Library > Show guessed metadata while scanning** lists songs before
their tags are read, with names taken from their folders.

If your music is on an MPD server, **Library > MPD source...** imports
its catalogue. Set the host, port and music directory so muzaiten can
find the files locally.

Select an artist to narrow the albums, then an album to narrow the songs.
Press **Enter** on a song to play it or **Space** to add it to the
[queue](playlists.md). To find a title across all artists, open
[Search](search.md). To keep listening to similar songs, start [Radio](radio.md).

If you keep several copies of an album, **Library > Audio analysis >
Duplicate copies...** lets you inspect the files and pin the copy you
prefer. Check [what a rating writes](data-safety.md#library-contract)
before giving songs stars.

<a id="files-layouts"></a>
## Files

Right-click a folder and choose **Play folder**, **Play folder next** or
**Add folder to queue**. These use the songs directly inside that folder.
Choose **Pin folder** to keep it handy. Browsing and playing files here
leaves them in place and requires no library scan.

**Import directory into library** in the same menu scans one folder. The
folder must be in an enabled source directory, since the library shows no
songs from elsewhere. Add another folder under **Library > Source
directories...** first.

The three buttons at the right of the toolbar change the view.

- **Places** shows your library folders, home, pins and recent folders
  beside a list of files and a preview.
- **Columns** lets you see the folders along the way to the one you opened.
- **Covers** puts album covers beside a folder tree and lists the songs below.

Click a folder in the path to go back to it. Click an empty part of the
path bar to type a path. **Tab** completes folder names and `~` means home.
The filter searches just the open folder. Press **5** again to switch
between your last library folder and the last folder you visited outside it.

## Audio output

Open **Playback > Output & playback profile...**. Choose **Shared** to
hear other applications too. **Bit-perfect** gives muzaiten exclusive
use of a supported ALSA device. Use **Playback > Release device** when
another application needs it.

In **Playback > Playback resume...**, choose whether to save the current
position and whether to restore playback on startup. Local files can
resume automatically, right at the saved position. Service tracks wait for
you to press Play.

Right-click the timeline to stop after a song or a length of time. Choose
**Custom…** for other counts, the current album or the end of the queue.
Song counts advance when songs finish naturally. Click the countdown to
cancel it. The timer lasts only for this session.

To seek with the keyboard, use **Tab** to reach the timeline from a list.
Left and Right step five seconds on a song with a known length. **Esc**
returns to your list. In Search, Tab marks songs instead.

## History

Open **History** to see what you played. To send listens to Last.fm,
ListenBrainz or your own ListenBrainz server, open **History > Manage
scrobblers**. For a custom server use **History > Add scrobbler destination...**.
If your build needs Last.fm API credentials, use **Last.fm API settings...**
on the **Scrobblers** tab.

**Scrobbler Credentials** shows where a scrobbler's sign-in is saved. To change
it, choose another **Storage**, enter a new token and use **Save credentials**.
**Move to vault** moves the sign-in you already saved. Unlock the vault first.
If the storage is locked, nothing changes and the dialog says so. That includes
an address or username you edited along with the token. If the connection to the
player ends while it saves, the dialog keeps what you typed. Check the sign-in
then, because the change may or may not be saved. Other scrobblers and
extensions keep their own storage. The Last.fm API key and secret stay in player
settings.

A server on your home network may only offer an `http` address, which is not
encrypted. Muzaiten asks before it uses one, because other people on the network
could read your token and listens. Choose **Use anyway** to accept it. Otherwise
the address you typed stays open for another edit. The **Scrobblers** tab marks
the address **Not encrypted**. Prefer `https` for a server you reach over the
internet.

By default a listen counts after half the song or four minutes, whichever
comes first. Changes to this threshold apply from the next song.
Select past listens and choose **Scrobble selected** to send them too.
**History > Offline mode (buffer listens locally)** holds new submissions
until you go back online. **Retry pending** tries again. **Clear backlog**
discards pending deliveries and keeps local history. Last.fm limits how many
scrobbles it takes in a day. The rest stay pending and are sent later. A listen
that a ListenBrainz server refuses stays pending, and the others are still sent.
The refused one is offered again after a while, at growing intervals.

To bring history in, first check the service on the **Scrobblers** tab.
**History > Backfill listening history** can start immediately. ListenBrainz
supplies individual listens. Last.fm supplies play counts.

## Keyboard shortcuts

These are the defaults. A text box, menu or dialog takes its own keys first.
**Settings > Keybindings...** lets you change navigation, Queue, Library
and Files bindings. Only Files offers a choice of presets. Search,
Playlists and Global show their shortcuts for reference.

| Where | Keys | What happens |
| --- | --- | --- |
| Views | `1`, `2`, `3`, `4` | Queue, Library, Playlists, Search |
| Views | `5`, `6`, `7` | Files, History, [Extensions](extensions.md) |
| Views | `o`, `Ctrl+O` | Find the playing song or the highlighted song at its source |
| Player | `[`, `]` | Previous or next song |
| Player | `Space`, `r`, `s` | Play or pause, cycle repeat, cycle shuffle when the pane leaves the key free |
| Menus | `F10`, `Shift+F10` | Open the menu bar or the focused item's menu |
| Settings | `Ctrl+,`, `Ctrl+Shift+A` | Preferences or the extensions manager |
| Library | `h`, `l`, `/` | Previous panel, next panel, search this panel |
| Library tracks | `Enter`, `Space`, `Alt+Space` | Play, queue, play next |
| Library / Search | `F5` | Scan enabled sources in Library or refresh the index in Search |
| Files (Vim) | `j`, `k`, `h`, `l` | Down, up, parent, open folder |
| Files (Vim) | `Space`, `q`, `p` | Play, queue, play next |
| Files path | `Ctrl+L`, `Ctrl+A` | Edit the current path or start over, select all of it |
| Queue | `Enter`, `m`, `a` | Play selection, put it after the playing song, add to playlist |
| Queue or playlist tracks | `Shift+N`, `Shift+P`, `<`, `>` | Move selection down, up, to the top or to the bottom |
| Queue or editable playlist | `Ctrl+Z`, `Ctrl+Shift+Z` | Undo or redo an edit |
| Playlists sidebar | `a`, `r`, `i`, `x` | Create, rename, import a track list, export |
| Playlists sidebar | `Enter`, `Space` | Replace the queue or append the playlist |
| Playlist tracks | `e`, `c`, `s`, `Ctrl+U` | Edit match, edit comment, cycle order, remove duplicates |
| Search | `Esc` | Clear the text, then leave the box so that `1` to `7` change the page |
| Search | `Ctrl+N`, `Ctrl+P`, `Tab`, `Ctrl+Space` | Next, previous, mark and advance, mark in place |
| Search | `Enter`, `Alt+Enter` | Queue the selection or play it now |
| Search | `Ctrl+F`, `Ctrl+S` | Toggle fuzzy matching or open semantic search |
| Views | `Ctrl+Shift+F` | Open **Library > Semantic search...** |

See [Customizing the desktop](customizing.md) for panel order and layouts.

<a id="lossless-jxl-and-png-capture"></a>

To save an image of a view, see [PNG and JPEG XL capture](internals/diagnostics.md#lossless-jxl-and-png-capture).

## System tray and shutdown lifecycle

With a working tray and a connected player, closing the window hides it
and the music keeps playing. Click the tray icon or run `muzaiten gui`
to return. Without a tray, or with one that gives no answer for two seconds,
closing exits the desktop.

**Help > Quit** and **Quit** in the tray stop the player too. **Ctrl+Q**
and closing without a tray leave a [separately started player](cli.md#start-and-stop-the-player)
running. In that case the tray also offers **Detach and Quit**.
