# Legacy library parity

`make build BUILD_TESTING=ON` builds the `legacy_parity_fixture` adapter. Run
`tools/test-session build python3 -I tests/legacy_parity/check.py tests/legacy_parity/expected.json build/tests/legacy_parity/legacy_parity_fixture`
to execute the parity comparison manually. It needs Python 3, `unshare` with
user and network namespace support, `dbus-run-session`, and writable `/dev/shm`.
Each invocation creates one temporary profile with its own bus, network
namespace and empty helper search path. Playback uses `RuntimeTest::InertPlayback`.

`check.py` generates three deterministic PCM WAV files with ID3 tags. The two
copies of `Chorus` have identical bytes and the same MusicBrainz recording ID.
`Interlude` has different audio and a different recording ID. The adapter
scans the files, populates the profile, shuts it down and opens it again.
`expected.json` is hand-maintained. The runner never writes it.

| Scenario | Production paths and observations |
| --- | --- |
| Library and absence | `CoreClient` submits `ScanService::startScan`. `LibraryReader` uses the frontend's `Database::tracksForPaths` and enriches the rows with `enrichTrackForStatus`. Check path, title, artist, recording ID, and the empty position for `absent.wav`. |
| Rating | Read the literal `RATING` property with TagLib. The legacy scanner rounds `87` to `90` before storage. The library returns effective rating `90` with MusicBee-compatible provenance, no user override, and the presentation helper displays four and a half stars. When the domain reader takes over this case, its exact rating should be `87` before presentation rounding. |
| Playlist | `PlaylistDatabase` creates, appends and reorders rows. `LibraryReader` uses the same playlist item read as the frontend. Check the two distinct `Chorus` occurrences around `Interlude`, ordinals, title snapshots and a fourth row with a deliberately absent path and a persisted missing status. |
| Queue | `PlayerClient::resetQueue` and `QueueSnapshotStore` write a named snapshot and a separate current queue. Check both ordered path lists including repeats, both cursors and play-next boundaries, and the saved snapshot's distinct identity and lookup. |
| History | `HistoryWriter` seeds completed listens and play events on two fixed dates for the same file. Read them through `LibraryReader` using the listening-history panel's `historyRows` and the store's `recentPlayEvents`. Check row identity, newest-first order, times, and zero delivery obligations. |
| Flags | `Database::setTrackFlag` seeds different flags on the two files. Read back both `flaggedPaths` sets as the track menus do. Run `AppCore::setTrackFlagForSong` on the copy whose radio flag is already clear. Check that the command also clears the original file's radio flag and leaves the learning flag file-specific. |

The adapter accepts the generated music directory as its only argument. It takes
its private profile from `MUZAITEN_STATE_ROOT` and emits one JSON object on stdout.
To exercise a different adapter, run `python3 -I tests/legacy_parity/check.py
tests/legacy_parity/expected.json <adapter>`. Add `--show` to print a passing
observation. Paths are relative to the media root. Occurrence names come from
the IDs returned by the writes, so reusing an ID or losing a row is observable.
The saved queue's generated ID is checked by lookup and by comparison to the
current queue ID. The generated save timestamp is outside the comparison.

The comparison reports the field and both values for each mismatch. Queue coverage ends at save and lookup. History
coverage starts with synthetic events handed to the writer. Radio coverage
ends at the flags, missing-file coverage starts at a deliberately seeded
playlist row, and rating coverage ends at tag-to-display conversion.
