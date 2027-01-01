# Command line

Run `muzaiten --help` for commands and `muzaiten --version` for the
installed version. `--help` or `-h` after any command shows help and does
nothing else. A command that takes no values refuses extra words. For a keyboard shortcut, bind `muzaiten play-pause`.
It needs a running player, which can be playing without a window.

A command that fails exits with a nonzero status and explains why on
standard error. With `--json` the reason goes to standard output instead,
as `{"ok":false,"error":"..."}`.

<a id="select-the-desktop-frontend"></a>
## Start and stop the player

| Command | What it does |
| --- | --- |
| `muzaiten gui` | Open or raise the [desktop](umber.md), starting a player if needed |
| `muzaiten runtime` | Run the player in this terminal |
| `muzaiten runtime start` | Start a separate player in the background |
| `muzaiten runtime status --json` | Check whether the player is running |
| `muzaiten runtime stop` | Shut down the player and wait for it to finish |

The desktop is Umber. If a launcher setting prevents startup, try
`muzaiten gui --ui umber`. This takes precedence over `MUZAITEN_UI` and
the `ui` setting in `muzaiten.conf`.

Start and stop wait up to 15,000 ms by default. Choose `--wait` or
`--no-wait` and set `--timeout MS` from 0 to 3600000. Zero leaves no
time to wait. Use `muzaiten gui --attach-runtime` to require an existing
player. Add `--no-tray` to disable the tray icon.

## Search with the player open or closed

```sh
muzaiten search 'artist:davis !live'
muzaiten search --plain bjork
muzaiten search --json --limit 5 --fuzzy mlsdvs
muzaiten semantic-search 'quiet piano' --limit 10
```

A [text query](search.md#query-syntax) prints tab-separated rows by
default. `muzaiten search` alone opens fzf in a terminal. **Enter** queues
a song and **Alt+Enter** plays it through the running player. Redirect
output to get all rows. Use `--cache-info` to see the cache decision and
source revision, `--refresh` to rebuild or `--clear-cache` to delete it.

Semantic search needs the full [sound model](semantic-analysis.md).
It returns up to 20 matches by default. `--no-cache` skips the query cache.

## Control a running player

```sh
muzaiten status --json
muzaiten enqueue --next "$HOME/Music/song.flac"
muzaiten queue --around-current --limit 10 --json
muzaiten seek +30
muzaiten volume 70
muzaiten repeat all
muzaiten shuffle queue
```

- Use `play`, `pause`, `play-pause`, `stop`, `next` or `prev` after `muzaiten`.
  `seek` takes seconds or `mm:ss`. Use a sign for a relative seek or volume
  change. Volume runs from 0 to 100. Repeat accepts `off`, `one` or `all`.
  Shuffle accepts `off`, `queue`, `library` or `radio`.
- `enqueue` appends paths. Use `--play` to start playing or `--next` for
  priority. `play-file PATH` appends one file and plays it. Pipe absolute,
  NUL-separated paths into `muzaiten enqueue --stdin0`.
- Page through the queue with `--offset N --limit N`. Use `jump ROW` or
  `queue ROW` with a row index or occurrence ID. Add `--revision N` from
  the queue reply to refuse a jump after the queue changes.
- `rate 4.5` sets stars, `rate raw 90` uses the 100-point scale and
  `rate clear` clears your [rating](data-safety.md#library-contract).
  `prefer like`, `prefer dislike` and `prefer clear` are separate choices.
- `enqueue`, `play-file` and `start-radio` accept `--file ID` or
  `--recording ID` in place of paths. Don't combine IDs with paths or
  standard input. `rate` and `prefer` also accept `--occurrence ID`.
  All five take `--revision N`. The player checks whether the target is
  still available and eligible for that action.
- Use `start-radio PATH` or `start-artist-radio NAME`. For a mix, use
  `start-mix rediscovery` or `start-mix deepcuts`. Inspect picks with `radio-reasons --json`.
  `stop-radio` keeps the queue.

### Follow the player

```sh
muzaiten watch
muzaiten watch --json --retry
```

`watch` prints the first line of `status` now and again whenever it
changes. With `--json`, each line is the object that `status --json`
prints. A line follows every change of song, state, position, volume or
queue, and nothing is printed while a song simply plays on. To show the
time, count on from `elapsed` while `state` is `playing`.

`watch` ends when the player closes. With `--retry` it prints
`not running` or `{"ok":false,"running":false}` and waits for the player
to come back, which suits a status bar.

```sh
muzaiten watch --retry | while read -r line; do notify-send "$line"; done
```

### History

`muzaiten scrobble-backfill listenbrainz` imports listens and
`muzaiten scrobble-backfill lastfm` imports play counts. Both need a
configured service and a running player. Use `scrobble-backfill status`
or `scrobble-backfill cancel`. After the job stops, `scrobble-backfill
reset listenbrainz` lets the next import revisit older dates.

### Extensions

Use `muzaiten extensions list` or `muzaiten extensions status ID` to
inspect a helper without starting it. `extensions enable ID` approves
[unsandboxed code](extensions.md). Repeat `--grant CAPABILITY` for optional
access. `extensions connect ID` starts the helper. `extensions update ID`
approves local changes. `extensions check-updates ID` checks for releases.
Both listings show `first-party` or `third-party` for a release with a checked
signature and `Unverified` for anything else. `extensions status` also
reads as `Unverified` when the installed files of a release have changed.
`extensions disable ID` keeps pending reports and can require
`--acknowledge-backlog`.

Use `extensions install ARCHIVE --signature FILE` for a signed release.
Confirm a new key with `--confirm-key FINGERPRINT` after verifying it.
`extensions online-checks on` enables periodic checks. Use
`extensions install-update ID` for a manual update or
`extensions auto-update ID on` for signed updates when idle.
`extensions invoke ID ACTION` runs a declared action.

## Control an open window

```sh
muzaiten instance --wait --json
muzaiten startup --wait first_meaningful_frame --timeout 15000
muzaiten raise
muzaiten navigate library --wait
muzaiten ui state --json
muzaiten quit --wait
```

Navigation needs a visible, available tab. Use `queue`, `library`,
`playlists`, `search`, `files`, `history` or `extensions`. A dialog or
focused editor can block the change. Desktop waits default to 5000 ms
and accept 0 to 3600000. Omit `--wait` and `--timeout` for `ui state`.

Quitting leaves a separately started player running. If normal shutdown
fails, `muzaiten quit --force` also targets the separate player and its
helpers. It can kill unresponsive processes and lose recent edits.

## Return to the older library

Quit the player first. These commands work on a library that was
[upgraded from the older databases](data-safety.md#return-to-the-older-library).

```sh
muzaiten legacy-bridge go-back --preview
muzaiten legacy-bridge go-back
```

The preview lists what goes back and what stays, with counts and the names of
up to 50 songs per kind, and writes nothing. Add `--json` after `muzaiten` for
one JSON reply. Long names are shortened. If the command is interrupted, run it
again with the same directories, and leave its `go-back-` folders in place until
then. It says which directories or folders it needs when they differ. When it
says that the upgraded library still needs the older databases, start the player
once with that library and quit it first.

To use the new storage again, run `muzaiten legacy-bridge upgrade`. It converts
the older library as it is then, with what went back and what you changed since.
A return that stopped halfway has to be finished with `go-back` first.

## Portable files

Import and export work with the player open or closed. Use a new output
path. Replace uppercase arguments with the IDs for your library.

```text
muzaiten import songs.mzt
muzaiten import listens.mhm
muzaiten import tip.mlb --base root.mlb --base previous.mlb
muzaiten export playlist ID songs.mzt --sharing
muzaiten export history LISTENER listens.mhm
muzaiten export library library.mlb
muzaiten proposals PLAYLIST
```

Supply earlier bundles oldest first. `proposals PLAYLIST DIGEST FIRST`
shows up to 128 entries starting at zero-based position FIRST.
Repeat `--history ID` to restrict a listener's export to specific histories.

Exports are private by default. `--sharing` selects public information,
which can leave a history export empty. Add `--include personal` to allow
personal records such as listens, or `--include unclassified` for fields
without a privacy classification. Both require `--sharing` and can be
combined. [Review the risks](data-safety.md#sharing) before sending a copy.

## Radio profiles

```sh
muzaiten radio-weights list
muzaiten radio-weights export tuning.json
muzaiten radio-weights import tuning.json --dry-run
muzaiten radio-taste export taste.json --opt-in --dry-run
muzaiten radio-taste import taste.json --name Evening --dry-run
```

Drop `--dry-run` to write after checking the preview. Close the player
before changing weights or profiles. Importing saves a profile without selecting it.
Learned weights require `--allow-learned` on export. Taste export requires
`--opt-in` even for a preview. Add `--decades` to include eras. Use
`--replace` only to overwrite a file or a named profile or seed. An export
never replaces a link.

List or delete saved seeds with `radio-taste list` or `radio-taste remove
Evening`. Use `muzaiten start-taste-radio Evening` with a running player.

Use `radio-weights save NAME` and `radio-weights apply NAME` to keep
and select settings. `radio-learn --dry-run` previews a suggestion from
local listening data. `genre-report` lists genre spellings. `genre-alias
set ALIAS NAME` combines spellings and `radio-genre ignore GENRE` excludes
a tag from Radio.

## Sound analysis

```sh
muzaiten features status --semantic-only --json
muzaiten features refresh --power background --limit 100
muzaiten features query 'quiet piano' --device cpu --json
```

Status with `--semantic-only` checks the provider without reading analysis
results. Refresh defaults to `turbo` (all hardware threads). `balanced`
uses half with a minimum of two, `background` a quarter with a minimum of
one. `--force` measures every song again, including those with a result.
Add `--semantic` for sound comparisons after [setup](semantic-analysis.md).
Use `--progress=jsonl` for progress or `--json` for one result. Query
returns a text vector and accepts `auto`, `cpu` or `cuda` for this call.
Use `semantic-search` to get songs. If refresh or status refuses the
library, see [analysis limits](internals/features-schema.md).

`features-status` reports coverage. Use `duplicate-groups --min-size 2`
to find copies. With the player closed, `pin-copy GROUP PATH` selects
one for Radio and `unpin-copy GROUP` restores automatic selection.
See the [feature pack format](internals/features-schema.md#local-feature-pack-format)
for transferring measurements between libraries.

## Identify recordings

Close the player before writing matches. `muzaiten identity fingerprint
--all` computes local evidence. It saves each file as it goes, so you can
stop it and run it again for the rest. Try `muzaiten identity match --all
--no-auto-link` to avoid automatic links. Inspect `identity matches
--state candidate` before using `identity accept A B`, `identity reject A B`
or `identity retract A B` with recording IDs. Later matching keeps a
rejected or retracted pair apart, also through other copies of either
recording. For matches based on other evidence, `matches RECORDING`
supplies the basis for `match accept RECORDING OTHER BASIS`. Use `match
withdraw RECORDING OTHER LINK` with the accepted link ID.

To fingerprint one file, replace `--all` with `--file ID` or `--path PATH`.
`--features-db PATH` can reuse stored evidence and `--force` requests a
fresh pass. For saved extension observations, review `identity
convert-extension-observations --dry-run` separately. Applying the result
requires `--apply --confirm-digest DIGEST`.

`muzaiten authority status` works offline. `authority resolve` contacts
MusicBrainz and can link recordings unless you add `--no-apply-bindings`.
`authority lookup-acoustid` sends fingerprints and durations for candidate
matches and requires `MUZAITEN_ACOUSTID_API_KEY` or `--api-key KEY`.
Both process pending records by default, up to 100. Use `--limit N`,
`--mbid UUID` for MusicBrainz or `--file ID` for AcoustID.
A service that asks for a pause of more than five seconds is not asked again in
the same run.

## Profile paths

Use the same profile options before each command. `--state-root DIR`
groups data, state, configuration and cache under one directory.
`--data-dir`, `--state-dir`, `--config-dir` and `--cache-dir` override
individual locations. A state-only override puts keybindings under
`umber/` there unless you also set a configuration directory or combined
root. The sound model has its own XDG cache. See [storage](data-safety.md#storage).

## Upgrade an old library

Close Muzaiten, then move its library to the new storage:

```sh
muzaiten legacy-bridge upgrade --check
muzaiten legacy-bridge upgrade
```

`--check` changes nothing. It reports whether the upgrade can start, the free
space it needs and any library folder that is not present. Rating tags in an
absent folder are not read, and its songs, ratings and playlists are carried
over all the same.

The upgrade reads databases from every earlier release. It copies them, so the
old files stay as they are. Before switching it compares both sides: files,
ratings, songs kept out of the radio, playlists, queues, listens, settings and
scrobbles still to be sent. A difference stops it and names the number or the
setting, and the old library stays in use. A rating that only a file's tag
holds is carried over when the file is the one that was scanned. A later scan
reads the tag of a file that changed since.

Press `Ctrl+C` to stop. Run the command again after an interruption. It
finishes a switch that had begun and starts again otherwise. Exit 0 means the
library is on the new storage, or that there is no old library. Exit 1 means it
was refused or failed, with the reason. Add `--json` before `legacy-bridge` for
the full report. When the disk is too full, free some space and run the command
again. The old library stays in use until then.

A damaged database is refused by name, and nothing is converted. So is a
library whose selection is damaged or missing: the new library may hold your
changes, so the upgrade leaves it in place and names its folder. Keep that
folder and restore `generations` from a [backup](data-safety.md#back-up-the-whole-profile)
if you have one. Files that the upgrade did not make itself are never removed
from its working folder. The report names them.

Muzaiten 2026.05.23 to 2026.05.25 kept everything in one folder with a `data`
folder inside: `dev-state` beside the program, or `~/.local/share/11xx/muzaiten`
when started with `--xdg-state`. Name that folder in the command:

```sh
muzaiten --state-root ~/.local/share/11xx/muzaiten legacy-bridge upgrade
```

The new library stays in that folder. With `--state-root` the player opens the
old library unless you ask for the new one, so start it with the whole command:

```sh
MUZAITEN_STORE_GENERATION=selected muzaiten --state-root ~/.local/share/11xx/muzaiten gui
```

The upgrade prints this command for your folder. Put the same setting before
other `muzaiten` commands for that library. An upgraded library in the usual
place needs neither.

## Diagnostics

With the player closed, use `muzaiten gui --check-storage`. Exit 0 includes
optional warnings. Exit 2 means a required check failed. See [recovery
points](data-safety.md#recovery-points) before changing anything.

With the player running, use `muzaiten telemetry-query status`,
`telemetry-query enable` or `telemetry-query disable`. Use `enable --path FILE`
to choose a log file. For missing covers try
`muzaiten telemetry-query artwork --missing --limit 20 --json`. The limit
is 1 to 500. Use `--offset N` to page and `--view queue` or `--view current`
to narrow the results. Logs can contain private paths. See [diagnostics](internals/diagnostics.md) and
[the runtime protocol](internals/runtime-ipc.md).
