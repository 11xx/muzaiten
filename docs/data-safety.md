# Your files, backups and recovery

## Library contract

You can browse folders, scan your library and make playlists without
changing your music files. muzaiten leaves filenames, folders and cover
art alone. Removing a song from a playlist leaves the file on disk.

**A star rating can change a music file.** Rating a recording can queue
a background write to the rating tag of each eligible local copy.
muzaiten checks the file before writing and reads it back to verify the
result. Rating a release or marking a song as liked or disliked stays in
the library.

Under **Library > Rating tags**, use **Review pending ratings...** to
compare the rating in the library with the one on disk. Check the path,
especially if you have multiple copies. Choose **Apply to file** to use
the library value or **Keep file** to leave that copy alone. The same
menu offers **Sync current track**, **Sync artist** and **Sync all**.
If a warning names a preserved original, keep it until you've checked
both files.

If a drive is offline, reconnect it and scan again. Missing playlist
entries can become playable when a scan finds a suitable copy. Avoid
removing entries just because a drive is unavailable.

## Storage

These are the default locations. Each XDG variable names the parent of
the `muzaiten` directory.

| Folder | Parent override | What to keep |
| --- | --- | --- |
| `~/.local/share/muzaiten` | `XDG_DATA_HOME` | Library, playlists, queues, history, extension data and optional `features.sqlite` |
| `~/.local/state/muzaiten` | `XDG_STATE_HOME` | Session and workspace, pinned folders, settings and service state |
| `~/.config/muzaiten` | `XDG_CONFIG_HOME` | `muzaiten.conf`, layouts, skins, `keybindings.dsl`, `radio-profiles.json` and `radio-taste-seeds.json` |
| `~/.cache/muzaiten` | `XDG_CACHE_HOME` | Artwork, search indexes, optional models and any captures you want to keep |

Some player settings and pending deliveries can sit inside the data
directory. Back up the whole tree. Under state, `umber/session.state`
remembers your window and selection, `umber/files.state` remembers folders
and `umber/workspace.state` holds adjustments to your [layout](customizing.md).

### Artwork cache

Use **View > Artwork cache...** to set a disk budget and **View > Retry
missing artwork** to try again. The cache includes `artwork-v2.sqlite` and
`artwork-v2/`. Clearing cached artwork can cost time or network traffic
when you next browse. Deleting the model cache requires another download.

## Back up while the player runs

```sh
muzaiten backup create /path/to/folder
muzaiten backup verify /path/to/folder/muzaiten-backup-20260102-030405
```

This copies the library, playlists, history, settings, layouts and skins
into a new private directory and checks the result. You can keep playing
and editing. The folder must exist outside muzaiten's own directories,
preferably on another drive. The command names what a backup leaves out,
such as music, sound analysis, extensions and sign-ins in the desktop
keyring. A backup can hold listening habits, file paths and older sign-ins,
so keep it private.

To restore on a new computer or into an empty profile, close the player
and run `muzaiten backup restore` with the backup directory. It never
replaces an existing file, and you can run it again if it was interrupted.
Sending listens starts switched off, because the services may already have
the listens that were waiting when the backup was made.

A library on Core storage uses [recovery points](#recovery-points) instead,
and `backup create` says so.

## Move your music or change computers

On the older storage, ratings, playlists, history and the queue hold the path
of each song. After you move or rename a music folder, tell the player where
the songs are now:

1. For another computer, copy the music and restore a
   [backup](#back-up-while-the-player-runs) there.
2. Run `muzaiten relocate OLD NEW` with the old and the new place of the
   folder. The old one doesn't need to exist any more.
3. Read what was found. Then close the player and run the command that is
   shown at the end. It makes a backup before it changes anything.
4. Open the player and scan the library once.

A song is found at the same place below the new folder, or under another name
if exactly one file has its artist, title, album, track number and length. A
song in doubt keeps its old path, for example when another recording has its
place or when two files could be the one. So does a song that is missing, and
one that has different ratings under both paths. You can run the command
again after you have sorted them out.

It also works after you have scanned the new folder, and after you have
cleared the songs that were gone. Sound analysis isn't moved. Songs on
Core storage are followed by their content during a scan instead.

To undo it, set the current profile aside and restore the backup.

## Back up the whole profile

1. Use **Help > Quit** and wait for the player to exit. If you started
   it separately, check `muzaiten runtime status`. Close other tools
   using these files.
2. Copy data, state and configuration together. Keep all subdirectories,
   permissions and any SQLite companion files such as `-wal` and `-shm`.
   Use the [actual paths](cli.md#profile-paths) if you set overrides.
3. Back up your music separately. Store the copies on another device and
   keep them private. A backup can contain listening habits, file paths
   and credentials. Keep valuable captures separately too.

To restore a complete copy, stop the player, set the existing directories
aside and put the matching folders back together at their original paths.
Run `muzaiten gui --check-storage` before opening the player. A warning
about an optional cache can still allow playback. If a required check
fails, keep the untouched copy and check the reported path and permissions.
A backup doesn't include your desktop keyring. Changing profile location
can require signing in again.

## Recovery points

For automatic copies of library records and history, open **Settings >
Recovery & checkpoints...**. Enter an existing folder you own outside the
profile, preferably on another drive. **Save folder** creates a private
**Muzaiten Recovery** directory inside it. **Current work protected**
means the last verified point covers the current library and history.

Select a point and leave **Destination directory** blank to **Verify
selected**. To restore, enter a new directory name under a private parent
outside the archive and active profile. **Verify only** checks the choice.
**Restore selected** creates a separate copy. If only part of the archive
is usable, check which later changes you'll lose before accepting.

Keep the entire recovery directory. Later points can depend on earlier
files. Recovery doesn't copy the audio, analysis, sign-ins or complete
settings. An extra copy of some display settings can fail independently
and isn't restored by these controls. Keep your own configuration backup.
For an unavailable player or a damaged database see
[offline recovery](internals/checkpoint-survivor.md#private-recovery-checkpoints).

## Sharing

**Sharing copy (omit private data)** on a [portable export](playlists.md#portable-files)
keeps public information. Song choices and order can still identify you.
The [CLI](cli.md#portable-files) can also include personal or unclassified
information. Keep private exports and recovery folders to yourself.

Local analysis, library search and Radio work offline once any required
model is installed. Downloads, online playlist imports, connected
[extensions](extensions.md), scrobbling and [recording lookups](cli.md#identify-recordings)
can contact outside services. Scrobbler offline mode only buffers listens.
Changing a server URL can send pending listens to the new address.
Removing a destination discards its pending deliveries and credentials
while keeping local history.

Taste files can disclose preferred genres, decades and patterns in the
music you play. Feature packs carry audio hashes that can identify songs.
If you enable [diagnostic logs](cli.md#diagnostics), look under
`telemetry/` in the player state directory for files ending in
`-runtime.jsonl`. Review them before sharing and delete them when done.
