# Playlists and the queue

Open **Queue** to change what plays next. Shift-click to select a range
or Ctrl-click individual songs. Drag a selected row to move the group.
If a song appears twice, you can move just one copy.

To keep a few songs, right-click the selection and choose **Add selected
to Playlist...**. To save the whole queue for later, choose **Queue >
Save current queue as...**. In **Queue > Restore saved queue...**, restoring
replaces the queue. **Merge (play next)** inserts the saved songs after
the one playing.

## Listen before keeping an edit

Open **Playlists**, select a list and choose **Playlists > Play playlist**.
To keep the current queue, use **Playlists > Play playlist next** or
**Playlists > Add playlist to queue** instead.

While the queue is linked to a playlist, you can try a different order.
By default those edits wait for you to choose **Review Diff...**. If you
play something else first, the edited queue is kept under **Queue >
Restore saved queue...**.

- Tick individual changes and choose **Apply selected changes** to keep
  them or **Revert selected changes** to undo them in the queue.
- With nothing ticked, **Update Playlist from Queue** applies the changes
  together. **Reset Queue to Playlist** restores the saved order.
- A save happens completely or not at all. If the playlist changed in the
  meantime, for example in another window, nothing is saved. Open **Review
  Diff...** again to see the current changes.
- A save is one step. To bring back the former songs with their notes, open
  the playlist and press **Ctrl+Z**. **Ctrl+Shift+Z** repeats the save. The
  step belongs to the running player and to the window that saved. It is gone
  once the player quits.
- **Fork as New Playlist...** saves the queue as a new playlist and leaves
  the linked one alone.
- Temporary additions and recommendations stay out of the comparison by
  default. Turn on **Live Mirror** only if you want eligible queue edits
  to change the local playlist as you go.

To edit the playlist directly, return to its saved order before dragging
tracks. Press **Ctrl+Z** to undo and **Ctrl+Shift+Z** to redo. **Ctrl+U**
removes duplicates. A song goes only when the same recording, file or
service track is already in the list. Songs that merely share a title or a
file name stay, and so do approximate matches.
[Keyboard shortcuts](umber.md#keyboard-shortcuts) cover both panes.

## Import a track list

1. Choose **Playlists > Import playlist...** or press **i** in the sidebar.
   Paste a list or open one readable file, such as TXT, M3U, PLS, XSPF, CSV or
   [JSONL](internals/playlist-import-jsonl.md). A YouTube URL needs network
   access. For batch conversion see [muzaiten-import](../tools/playlist-import/README.md).
2. Enter a name and choose **Match**. Use **Exact only** to restrict the
   matches. Check the proposed songs, especially when several files match.
3. Choose **Import**. The button can include the song count. Check the
   resulting playlist against your source. Inputs are limited to 8 MiB
   and 10,000 parsed songs. Unusable lines can be skipped without a count.
   For repeated external IDs only the first entry in this import survives.

Each import creates a playlist, even if the name matches one you have.
To fix a match, highlight the song and press **e**. Pick an available
candidate or search the library. Missing songs keep their titles and notes.
A missing song never enters the queue. Saving the queue over the playlist
keeps it after the song it followed, even if its file is back by then. To
take it out, remove it in the playlist.

## Portable files

Use **Playlists > Import portable data...** or drop one local file onto
Playlists. Import works offline. For an incremental library bundle supply
its earlier files in order, starting with the first one.

| To save | Choose under **Playlists** |
| --- | --- |
| A playlist (.mzt) | **Export playlist...** |
| Listening history (.mhm) | **Export listener history (.mhm)...** |
| A library bundle (.mlb) | **Export library bundle (.mlb)...** |

For a playlist, choose **Portable .mzt** in the format selector.
Enter the absolute path of a new file. An export never replaces a file that
is already there. An MZT can refer to songs outside your library. These
files carry records and references. Keep a separate copy of the audio.
A USB drive or network share works too. On a drive formatted as exFAT or
FAT, anyone who can open the drive can read the file.
Read [what a sharing copy includes](data-safety.md#sharing) before sending one.

Imported queues appear as saved queues. A competing playlist order can
arrive as a proposal while your current order stays in place. Use the
[command line](cli.md#portable-files) to inspect it. Importing listening
history doesn't send those listens to a scrobbler.

## Playlists from extensions

Opening your own editable service playlist can save or refresh a local
copy. For a community or editorial list, use **Save local copy** in its
detail menu to keep an independent version. You can read saved entries
offline. Streaming still needs a working source and the right account.

Choose **Playlists > New service playlist...** to create one on a service
that allows it. To send local edits, choose **Playlists > Review upstream...**
and check the destination account and order. Saving edits locally leaves
the service unchanged.

Removing and adding songs again can change their dates on the service.
If a request ends without a clear answer, check the service before retrying.
To follow its order again, finish loading the list, settle any local edits,
detach the queue and choose **Follow service again...** in the playlist editor.
