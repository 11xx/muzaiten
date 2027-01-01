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

After a library from an older version is upgraded, you can play, rate and
search its songs before the first scan. This needs the library folder to be
enabled and the file to have the size and modification time that the older
version recorded. The player checks this when it prepares a song, which can be
while the one before it still plays. A changed or missing file is skipped with
a message. If its drive was offline, reconnect it and play the song. If you
scanned while the drive was offline, or the file changed or moved, scan the
library. A rating you give before that scan stays in the
library. To write it to the file afterwards, use **Review pending
ratings...** and **Apply to file**.

When you rename or move songs and scan again, each song keeps its rating, its
listens and its place in playlists, and is listed once under its album. A copy
that you rated, played or put into a playlist on its own stays listed beside
it. If another song takes the place of the file, it is listed as a new song.

A scan checks the content of files up to 32 MiB. It recognises a larger file by
its size, time and tags when it stays on the same drive and has a title. After
you rated such files, wait until the ratings are written into them before you
rename their folder.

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

### After an upgrade of the library

`muzaiten legacy-bridge upgrade` writes the new library to
`~/.local/share/muzaiten/generations` and keeps a record of the move in
`~/.local/share/muzaiten/legacy-upgrade`. The databases of the old library stay
beside them, unchanged, until you [remove them](#remove-the-older-library). See
[the command](cli.md#upgrade-an-old-library).

Keep `generations` complete. The file `selected.cbor` in it tells which library
opens. When it is lost or damaged, the upgrade refuses and leaves every library
in place. Keep nothing of your own in `legacy-upgrade`, and do not use a folder
inside it as a state root.

### Artwork cache

Use **View > Artwork cache...** to set a disk budget and **View > Retry
missing artwork** to try again. The cache leaves disk space free for other
programs, so on a nearly full disk it keeps only the most recent covers. It
includes `artwork-v2.sqlite` and `artwork-v2/`. Clearing cached artwork can
cost time or network traffic when you next browse. Deleting the model cache
requires another download.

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

A library adopted from the older databases also opens from a restored backup,
a new disk or a moved home directory, and after those databases are gone. If
you adopted it with an earlier version, start the player once in its present
place before you copy or move it. Going back with `legacy-bridge rollback`
still needs the original databases where they were.

If you run a copy beside the original, both can send listens that were
waiting when you made the copy.

## Return to the older library

An upgraded library can go back to the older databases and take your changes
along. Quit the player and run `muzaiten legacy-bridge go-back --preview` to
see what goes back, then the same command without `--preview`. An upgraded
library that still needs the older databases can't go back. The command says so:
start the player once with the upgraded library, quit it and try again.

Ratings, playlists, queues, listens, waiting scrobbles, genre rules, music
folders and player settings go back. Items you didn't change keep their old
contents. Ratings show in half stars. A song added since the upgrade goes back
when a rating, playlist or queue refers to it, and the next scan finds the
rest. Queue entries added for a while stay temporary.

The preview also lists what stays in the newer library, by kind and count:

- likes and dislikes, song matches, new preferred copies and service sign-ins,
  which have no place in the older databases
- album ratings whose files carry no disc and track numbers, and different
  ratings of releases that the older library shows as one album
- edits of a song whose file was replaced by another one. If it is the same song
  with new contents, let the newer library scan it first and its edits go back
- a second listen with the same second, artist and title as another one
- scrobbles that wait for such a listen, or that were waiting before the library
  was restored from a recovery point
- a player setting at its default while the older library holds another value.
  The older value stays, and so does an excluded artist, album or path that is
  missing in the newer library
- radio profiles, when the library was upgraded in a directory of its own

The command keeps two things in a dated `go-back-` folder in the data
directory. The state directory has a folder of the same name:

- `originals`, the older databases exactly as they were at the upgrade.
  `library.sqlite`, `playlists.sqlite` and `history.sqlite` are in the data
  directory's folder and `state.sqlite` is in the state directory's folder
- `generations`, the newer library in full, in the data directory's folder

`report.json` beside `generations` repeats what went back and what stayed.

`legacy-return.json` in the data directory names both folders. Leave them where
they are until it says `"complete": true`. If one was moved before that, the
command changes nothing and says which folders to put back. After that, delete
them once you no longer need them. They take as much space as the libraries they
hold.

A command that was stopped while it prepared the copies can leave a `go-back-`
folder that nothing uses. Such a folder has an `updated` folder, an empty
`originals` folder or none, and no `generations`. With the player closed, you
can delete it and the folder of the same name in the state directory, unless
`legacy-return.json` names it and doesn't say `"complete": true`.

The older databases must still be in place with the contents they had at the
upgrade. If they are missing or changed, the command says which and the newer
library stays in use.

### Remove the older library

The older databases stay until you remove them. Open **Settings > Recovery &
checkpoints...** and find **Older library**, which shows their size and folders.
It is only there while an upgraded library still has older databases beside it.
**Copy command** copies the command for going back.

**Remove...** asks first, because going back is not possible afterwards. It
deletes `library.sqlite`, `playlists.sqlite` and `history.sqlite` from the data
directory and `state.sqlite` from the state directory, with their `-wal`,
`-shm` and `-journal` files. The library you use and your music files stay as
they are. Before that, Muzaiten checks the current library and compares each
older database and its `-wal` file with the record of the upgrade. It removes
nothing when:

- the current library does not pass its check, or was not started once since it
  was upgraded
- an older database changed after the upgrade, because it may hold something
  the current library does not have. Both libraries then stay
- the scrobbler sign-ins from the older library are not kept in the current one.
  Start Muzaiten once more, which copies them again
- the record of the upgrade does not say that sign-ins and waiting listens were
  kept
- the data and state directories do not belong to each other, because another
  library may use one of them too. They do when both are the usual ones in your
  home directory, or both are directly in the directory given with
  `--state-root`. Going back is refused for the same reason
- another program uses the older library
- a link, a directory or another file has the name of a database

The page then shows the reason. If the computer stops during the removal, the
current library opens as usual and you can remove the rest the same way.

A library that was never upgraded keeps its own files under some of these
names. Muzaiten shows no older library there, and you should not delete them by
hand.

## Recovery points

Muzaiten can copy library records and history to a recovery folder by itself. A
copy starts shortly after a change and gives way to everything else the computer
does. With a large library, each copy is followed by a pause of up to 30 minutes,
so new changes can take that long to be covered. If nothing changed since the last
copy, a new start of the player keeps it and reads it again once a week.

Automatic copies need a library that was [upgraded](#after-an-upgrade-of-the-library).
For the older databases the page says **No automatic copies of this library**.
[Back up the whole profile](#back-up-the-whole-profile) instead.

For automatic copies of library records and history, open **Settings >
Recovery & checkpoints...**. Enter an existing folder you own outside the
profile, preferably on another drive. **Save folder** creates a private
**Muzaiten Recovery** directory inside it. If that directory exists, it is used
again, whether you enter it or the folder around it. If another drive with a
directory of the same name took its place, the page keeps saying that it was
replaced. To use that one from now on, enter the folder around it.
**Current work protected** means the last verified point covers the current
library and history.

A copy that fails is tried again by itself: after 1, 5 and 30 minutes, then
after 2 and 6 hours, then once a day. A failure that does not pass by itself,
such as a damaged file in the recovery folder, is tried again after 6 hours and
then once a day. The first attempt with another version of Muzaiten starts at
once. A folder that cannot be reached, such as one on a drive that is not
connected, is looked for again every 5 minutes. No wait gets longer when the
computer sleeps or its clock changes.

When copies keep failing, the window says so. If no window is open, the next one
that opens says it. **Recovery & checkpoints...** shows the reason, the number of
attempts and the date of the last good copy, and follows a copy while it is open.

After you set the library back to an earlier backup, choose another folder for
new copies. The copies in the old folder stay as they are and can be restored.

Select a point and leave **Destination directory** blank to **Verify
selected**. To restore, enter a new directory name under a private parent
outside the archive and active profile. **Verify only** checks the choice.
**Restore selected** creates a separate copy. Each copy in the archive can add a
part to the earlier ones. When the selected point leaves out later parts, because
they are damaged or because you chose an earlier point, the page says how many.
Tick **Restore without the last part of the copies** to agree to lose the changes
in them.

A point from an early version can lack the note whose library it is. The page can
verify it, but only the command line can restore it:

1. Run `muzaiten checkpoint discover` with the path of the **Muzaiten Recovery**
   directory. It prints the `installation`, `core_origin` and `history_origin` of
   the copies and the `generation` and `sha256` of each point.
2. Run `muzaiten checkpoint preview DIRECTORY INSTALLATION CORE_ORIGIN
   HISTORY_ORIGIN GENERATION SHA256 --ordinary` with these values. It changes
   nothing. `local_listener` is the listener of the library that you use now. If
   the point is from another library, take the listener with your ratings and
   listens from `source_listeners`.
3. Run `muzaiten checkpoint restore` with the same six values, a new directory
   name under a private parent, a name for this restore such as `restore-1`, and
   `--own-library --listener LISTENER_ID`.

If the point leaves out later parts of the copies, both `preview` and `restore`
refuse. `muzaiten checkpoint inspect` with the same six values lists those parts
under `unrecovered_suffix`. Add `--accept-prefix` to both commands to agree to
lose the changes in them.

The restored copy has no files until you add your music folders and scan
them. Ratings, likes, plays and playlist entries return to a file at the
same path if its length and its title, or its MusicBrainz recording, are
unchanged. A file without a title also needs its former size. A file in
another folder or with another title counts as a new song. Its old rating
stays in the library without a file.

Keep the entire recovery directory. Later points can depend on earlier
files. A copy on another computer works if only you can write to it.
Recovery doesn't copy the audio, analysis, sign-ins or complete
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
