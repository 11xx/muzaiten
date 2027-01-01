# Known issues

Faults that are known and not repaired yet, with a way around them where there
is one. The number leads to the discussion on GitHub. If you meet something that
is not listed, [open an issue](https://github.com/11xx/muzaiten/issues).

## Ratings and tags

- A song whose file is renumbered, replaced by another version or retitled at
  the same path can lose its rating. The same goes for two songs that swapped
  file names. The old rating is not deleted. It stays with the former entry.
  ([#621](https://github.com/11xx/muzaiten/issues/621),
  [#622](https://github.com/11xx/muzaiten/issues/622))
- On the new storage, a renamed song that an earlier release listed twice can
  keep a second row under "Unknown release", if that row was played or rated.
  Commands that rate by path are refused for such a song. Rate it in the window.
- When one of two identical copies of a song is renamed, the renamed copy starts
  without the plays and playlist places of its old name.
- A file replaced by another song shows the play count of the song before.
- A queued song can show its former rating after a restart.
- Ratings cannot be saved into M4A files on the new storage. They stay in the
  library. ([#24](https://github.com/11xx/muzaiten/issues/24))
- Songs without tags are listed under an unknown artist, even when their folders
  name one. ([#831](https://github.com/11xx/muzaiten/issues/831))
- On the older storage, a tag edited within the same second as the last scan can
  be missed. Save the file again.
  ([#23](https://github.com/11xx/muzaiten/issues/23))

## Playback

- Repeat One and shuffle can leave a very short silence between songs.
  ([#824](https://github.com/11xx/muzaiten/issues/824))
- **Bit-perfect** may convert a song that the device cannot take, without saying
  so. ([#822](https://github.com/11xx/muzaiten/issues/822))
- An audio device that is slow to open holds up the controls for that time. The
  shared system output avoids most of it.
  ([#612](https://github.com/11xx/muzaiten/issues/612))
- The player can, rarely, stop answering while a song starts or closes. Use
  `muzaiten quit --force` and start it again.
  ([#77](https://github.com/11xx/muzaiten/issues/77))
- With some outputs, a level set in the system's mixer is replaced at the next
  song.
  ([#855](https://github.com/11xx/muzaiten/issues/855))
- With ReplayGain on, songs without loudness tags play at a different level than
  tagged ones, often louder.
  ([#759](https://github.com/11xx/muzaiten/issues/759))
- Scripts can store crossfade, gapless, buffer length and an exact resample rate,
  but these settings change nothing. ([#11](https://github.com/11xx/muzaiten/issues/11))
- DFF files are listed but do not play. Convert them to DSF.
  ([#18](https://github.com/11xx/muzaiten/issues/18))

## Library, search and storage

- A library on the new storage takes far more disk space than the older one, about
  ten times as much in one measured library. ([#742](https://github.com/11xx/muzaiten/issues/742))
- On the older storage, pages of a very large library open slowly. The new
  storage avoids this. ([#583](https://github.com/11xx/muzaiten/issues/583))
- On the older storage, **Recovery & checkpoints...** makes no copies. Back up
  the data folder while the player is closed.
  ([#210](https://github.com/11xx/muzaiten/issues/210))
- After `muzaiten legacy-bridge upgrade`, songs in the queue that were opened
  from **Files** and never scanned are passed over. They stay in the queue. Add
  their folder to the library and scan it.
- When automatic copies stop, **Recovery & checkpoints...** can fail to say so.
  Look at the date of the last copy there now and then.
- An album can be split when its discs are in separate folders or its songs carry
  different release details.
  ([#769](https://github.com/11xx/muzaiten/issues/769))
- On the new storage, MusicBrainz details of a large tagged collection can stay
  incomplete after a scan.
  ([#125](https://github.com/11xx/muzaiten/issues/125))
- Search results stay as they were after **Rebuild search index** until the
  search text changes.
- On the new storage, saving the queue takes longer the more it was changed.
  ([#113](https://github.com/11xx/muzaiten/issues/113))
- Search can miss a name when apostrophes, slashes or `&` are typed differently.
  ([#771](https://github.com/11xx/muzaiten/issues/771))
- The filter in the Library lists needs accents and other scripts as written.
  Search finds them either way.
  ([#770](https://github.com/11xx/muzaiten/issues/770))
- A full path as an excluded folder is accepted and hides nothing. Enter it
  relative to the music folder.
  ([#21](https://github.com/11xx/muzaiten/issues/21))
- Songs whose full path is 512 bytes or longer cannot be played or rated from
  the desktop. ([#551](https://github.com/11xx/muzaiten/issues/551))
- AcoustID lookup asks about the same first files on every run. Name others with
  `--file`. ([#201](https://github.com/11xx/muzaiten/issues/201))

## Playlists

- On the new storage, a playlist edit can be refused with "Core frontier does not
  match the command" when something else is saved at that moment. Repeat the
  edit. ([#867](https://github.com/11xx/muzaiten/issues/867))
- A script that updates a playlist with `queue-playlist-sync` removes songs whose
  file is missing. Save the queue in the window to keep them.
- A playlist export that reports a failure can leave an incomplete file. Delete
  it and export again.
- A CSV playlist loses its comments, match status and order numbers on import. A
  comment with a line break becomes an extra song, and songs of 30
  seconds or less get a wrong length.
  ([#44](https://github.com/11xx/muzaiten/issues/44),
  [#40](https://github.com/11xx/muzaiten/issues/40),
  [#39](https://github.com/11xx/muzaiten/issues/39))
- Lines that cannot be read are left out of an import without a count.
  ([#42](https://github.com/11xx/muzaiten/issues/42))
- Service playlists over 5,000 songs, or more than 500 playlists, cannot be read.
  ([#46](https://github.com/11xx/muzaiten/issues/46))
- `muzaiten-import --dry-run` creates the output folder and looks up links
  online. ([#49](https://github.com/11xx/muzaiten/issues/49))

## Radio

- Skipping a song does not steer Radio away from songs like it.
  ([#766](https://github.com/11xx/muzaiten/issues/766))
- In a partly analyzed library, Radio prefers songs without sound analysis.
  Analyze the whole library.
  ([#154](https://github.com/11xx/muzaiten/issues/154))
- Radio can call a song heard once a longtime favorite.
  ([#150](https://github.com/11xx/muzaiten/issues/150))
- Importing or exporting a Radio profile in the window acts at once, without a
  preview. The command line has one.
  ([#34](https://github.com/11xx/muzaiten/issues/34))

## Scrobbling

- **Test** on a Last.fm scrobbler does not ask Last.fm.
  ([#172](https://github.com/11xx/muzaiten/issues/172))
- A scrobbler keeps showing its last error after it has recovered. Press
  **Test**. ([#163](https://github.com/11xx/muzaiten/issues/163))

## Window and access

- Many controls outside menus cannot be reached with `Tab`, and screen readers
  miss part of the text, such as the length in song rows.
  ([#202](https://github.com/11xx/muzaiten/issues/202),
  [#664](https://github.com/11xx/muzaiten/issues/664),
  [#661](https://github.com/11xx/muzaiten/issues/661))
- Some small grey texts are hard to read.
  ([#774](https://github.com/11xx/muzaiten/issues/774))
- In a narrow window, below about 700 pixels, **Settings** and **Help** are cut
  off.
  Start with `muzaiten gui --preset compact`.
  ([#835](https://github.com/11xx/muzaiten/issues/835))
- Numbers in Hebrew and Arabic titles are drawn backwards.
  ([#862](https://github.com/11xx/muzaiten/issues/862))
- While the player is busy, the window does not say so.
  ([#749](https://github.com/11xx/muzaiten/issues/749))
- The **Close** button of Extensions Manager is invisible but works. `Esc` closes
  the window too. ([#659](https://github.com/11xx/muzaiten/issues/659))
- The open window uses more processor time than needed while a song plays.
  Minimize it to avoid that.
  ([#587](https://github.com/11xx/muzaiten/issues/587))
- Nine values in a skin file change nothing.
  ([#552](https://github.com/11xx/muzaiten/issues/552))
- After a failed reload, songs in an extension list cannot be played until the
  list is opened again.
  ([#204](https://github.com/11xx/muzaiten/issues/204))
