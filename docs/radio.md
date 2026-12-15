# Radio — the offline recommendation engine

Everything here runs locally against your own library and listening
history. There is no cloud, no account, and nothing leaves your machine.

## Starting a session

- **Start Radio** from any track's context menu (library, queue, playlists,
  explorers, search results), from `Radio > Start radio from current track`,
  or `muzaiten start-radio <path>`. The seed's genres, era, and sound set
  the session's initial direction.
- **Artist radio** from the artist sidebar's context menu or
  `Radio > Start artist radio`. Artist radio opens with the artist's
  highest-rated and highest-affinity track and constructs a synthetic artist
  seed from the artist's top canonical genres, median release year, and (when
  compatible CLAP embeddings are available) an L2-normalized centroid averaged
  over the unit embeddings of up to 8 distinct eligible analyzed audio groups
  by that artist, favoring rated and high-affinity tracks while excluding
  `Never play on radio` tracks and duplicate copies. When zero compatible
  analyzed groups qualify, the artist seed falls back to genre and era scoring.
  Newly started and restored artist sessions derive the same seed context
  without excluding the artist's remaining songs from future picks.
- **Radio shuffle** is the ambient variant: the shuffle button cycles to a
  taste-aware mode that uses the radio engine for library pulls without a
  visible session. It starts its rolling mood from the current library track,
  including the same genre, tempo, energy, sonic-neighbor, and CLAP audio
  context as Start Radio, then follows the rolling context as tracks play. Its
  pull chance is configurable at
  `Radio > Radio shuffle percent…` (default 80%).
- **Mixes**: `Radio > Play Rediscovery mix` (loved-but-forgotten) and
  `Play Deep cuts mix` (rarely surfaced album tracks).

Starting radio snapshots the current queue first, so "Restore saved queue…"
can undo it. While a session runs, a radio indicator appears in the player
bar. Click to stop (the queue is kept), or right-click for session options.
Closing the window to the tray does not stop the session; reopening it restores
the indicator and its session controls.
Starting from the track that is already playing keeps its playback position
and replaces only the queue around it. Starting from another track plays that
seed immediately. In both cases recommendations load in the background and an
indeterminate status-bar indicator remains visible until the new tail arrives.

Every session is prepared in the background, so the window stays responsive
however large the library is: the library-wide song identity pass, the
candidate pool, listening affinities and sound data are read on a worker with
its own read-only connections. Artist radio, mixes and taste seeds keep the
current queue and any running session until their preparation finishes; the
`Loading radio` indicator shows meanwhile, and the queue changes only when the
new session is ready. A mix or seed that cannot produce a session says so in
the status bar and leaves everything as it was. A later start replaces a start
still preparing, and Stop discards it; neither ever plays or records picks
from the discarded one. If the library changes while a session prepares (a
scan writing tracks, a rating edit), it is prepared once more from the changed
library. A library that keeps changing, as during a first import, does not hold
the start back: the second preparation is used even if the library moved
again, after checking what plays at once against the current library. A seed
that has left it ends the start, an artist whose chosen opening track has left
it reports that radio is unavailable, and an opening mix or taste-seed pick
that has left it is skipped. Later picks are always checked against the
current library before they are queued. Resuming a saved session at startup and the
Radio shuffle session are prepared the same way: a start or Stop made in the
meantime wins over the resumed session.

### Isolated catalogue generations

A selected catalogue generation supplies local files, ratings and listening
history to the radio worker. It uses the configured library roots, the
installation's captured tags and the analysis store's content groups.
Restored bridge files need an accepted local source and installation-trusted
bridge records. A file can start playback when its local copy is available.
If a copy is blocked or missing, radio can choose another accepted local
source. Service listings stay outside radio and library shuffle.

`Never play on radio` and `Don't learn from this` are stored against the
recording observed on each file. Accepting a recording link preserves the
flags on each copy. The track menu applies a flag to the copies grouped by
content, MusicBrainz recording ID and folded tags. Content pins select a
preferred file when it is still eligible. Changes to flags and pins
invalidate an in-flight radio library snapshot.

Queue and search menus load taste flags for their current tracks in the
background while playback remains available.

Radio checks the accepted recording for a user rating, then checks the
file's observed recording if there is no rating decision. If neither has
a rating decision, radio uses the file's captured tag. A cleared rating
counts as a user decision.
Rediscovery uses an active user rating of 70 or higher as one signal
that a track is loved. Like and dislike annotations remain independent of radio ratings.
Genre matching applies aliases and omits radio-ignored genres from the match.
History matches by file or accepted recording and applies the learning
exclusion before pooling across copies. Forgotten behavior is filtered at the
recorded cutoff for the grouped paths and the track's accepted and observed
recordings. Overlapping service playcounts contribute their maximum.
Pick and queue-removal events train the offline weight learner, while
listens, play outcomes and playcount baselines supply radio affinity.

## Anchor for new sessions

`Radio > Anchor for new sessions` sets how far a new session may travel from
where it started. `Stay near the starting song` (the default) keeps every pick
close to the track you seeded from. `Drift with what plays` lets the direction
move as the session runs: queued picks nudge it, and a song that actually starts
playing steers it strongly. Rows you remove, refresh, or skip past stop steering
it. The choice applies to new seeded and artist sessions; a running session,
Mixes, and Radio shuffle are unaffected.

## Multiple starting points

Selecting several tracks and choosing `Start Radio (N)` plays the first one and
treats the rest as equal starting points, taking turns between them rather than
averaging them together. Rows that are not in your library are ignored.

## How picks are scored

Every pick blends **era** proximity, **ratings**, **listening history**
(local plays + imported scrobbles, pooled across duplicate copies), a
**novelty** bonus for the unheard, and penalties for recent plays, high skip
rates, and repeating artists. The first five radio picks use the full novelty
and rating weights; subsequent picks linearly taper those two signals by 10%
per pick to small floors, so the session naturally settles into its rolling
sound without losing discovery or taste history entirely. When the rolling context and a candidate share a
complete tempo-and-energy pair or matching CLAP embeddings, **tempo** and
**energy** proximity plus **audio** similarity by CLAP embedding are the
primary match signal. In that case genre tags are intentionally ignored. If
neither audio signal is available, radio falls back to shared **genres**
(alias-canonicalized and rarity-weighted, so `shoegaze` counts more than
`rock`) rather than combining incomplete audio with potentially incorrect
tags.

Hover a radio pick in the queue to see exactly why it was chosen — a
human-readable summary plus the numeric component breakdown.

Sessions throttle artists and albums, never repeat a song (MusicBrainz
recording identity, falling back to folded artist+title), and resolve
duplicate copies to the best available quality (see duplicate pinning
below).

## Steering a session

- **Exploration** (`Radio > Exploration…`, 0–100) controls how far picks
  may stray from the seed's mood; **Adventurous (this session)** is a
  one-session boost.
- **Never play on radio** and **Don't learn from this** are per-track
  taste flags on every track context menu. The first excludes a track from
  radio permanently; the second keeps a track's listening history out of
  the engine's taste signals (guilty-pleasure mode).
- **Batch size** (`Radio > Radio batch size…`) sets how many picks queue
  ahead at a time. At 1, radio chooses each pick while the previous track
  plays and queues that pick when the track ends or you press Next. Radio
  history records only picks that played: a pick dropped because the queue or
  the session's settings changed first, or because its track was marked Never
  play on radio, does not count against the artist, album and repeat limits.
- **Refill padding** (`Radio > Radio refill padding…`) sets how many queued
  tracks may remain before the next batch starts loading. The default is 5;
  use 0 to wait until playback reaches the final queued track.
- **Refresh picks below** appears when you right-click a queue row during a
  radio session. It replaces only the unplayed radio picks below that row;
  earlier rows and manually queued tracks are kept.
- During an explicit radio session, ordinary **Add to queue** actions become
  play-next operations while preserving selection and album order. When radio
  stops, they return to appending at the tail.

## Tuning the scoring

`Radio > Customization…` edits every scorer weight and the session-decay
controls with validated ranges. Profiles are named and persisted in the
application configuration directory, with the active profile restored at
startup. New, Duplicate, Rename, Delete, and Reset to Default manage the
profile list; the Default profile cannot be deleted. Each profile retains its
own most recent 50 changes for Undo and Redo.

Edits preview immediately in a running radio or Radio Shuffle session: newly
generated picks use the changed settings, while tracks already queued keep
their existing order. A 500 ms pause saves one history step. Apply sets the
Revert baseline; Revert restores that baseline and applies it live.

The same profile operations exist client-side:

```sh
muzaiten radio-weights get | set '<json>' | save <name> | apply <name> | list | remove <name>
muzaiten radio-learn [--dry-run] [--min-samples N]
```

These commands edit the same `radio-profiles.json` store as the dialog: `set`
changes the active profile's weights, `save` copies it to a named profile, and
`apply` chooses the profile used on the next application launch. `remove`
cannot delete Default. `radio-learn` creates or updates a suggestion-only
`learned-YYYYMMDD` profile; learned profiles are CLI-first and are not shown as
suggestions in the dialog. GUI profile changes take effect for the next
generated pick.

`radio-learn` labels each recorded pick by what happened to it within the
following twelve hours. A pick that started playing is labeled by its play:
an early skip is a rejection, anything else is not. A pick removed from the
queue before it played is a rejection too, at half the weight of a skip, since
you turned the track down without hearing it. The command reports how many
picks were labeled from plays and how many from unheard removals.

### Local profile exchange

Export… and Import… in `Radio > Customization…` exchange local JSON files.
Export discloses the contents before opening a file picker. Import shows the
name, origin, all scoring weights and session-decay values before saving. A
matching name requires checking **Replace existing profile**. Import keeps the
active selection; replacing the active profile applies its tuning to newly
generated picks. Replacement starts a fresh undo history for that profile.
CLI import requires the app to be closed; it refuses a running instance so a
later in-memory GUI save cannot overwrite the imported profile. A successful
CLI import affects the next application launch. Dry-run and export remain
available while the app runs.

```sh
muzaiten radio-weights export evening.json --profile Evening
muzaiten radio-weights import evening.json --dry-run
muzaiten radio-weights import evening.json
muzaiten radio-weights import evening.json --replace
```

Without `--profile`, export uses the active profile. Both import and export
refuse an existing destination unless replacement is explicit; export's
`--replace` replaces the file, import's replaces the named local profile.
Without `--replace`, export refuses a file created during publication.
Filesystems with hard links publish the complete file atomically; other
filesystems create it exclusively while writing. See
[data safety](data-safety.md#radio-tuning-profile-files) for the publication guarantees.
`--dry-run` validates and previews an import, including whether replacement
is required, without saving anything. Importing a different name adds a
profile without selecting it. Importing the name Default also requires
explicit replacement when Default exists.

The `muzaiten-radio-profile` version 1 format contains only `format`,
`version`, `name`, `origin` (`manual` or `learned`), `weights` and
`sessionDecay`. It preserves every weight and all four decay controls.
Canonical exports use UTF-8 JSON with sorted keys, four-space indentation and
a final newline. Export, import, then export preserves the bytes. Unknown
formats, versions or keys, duplicate or missing keys, malformed JSON,
non-finite or out-of-range numbers, and files over 64 KiB are rejected before
any profile changes. Profile names must be 1–200 UTF-16 code units without
surrounding whitespace, control characters, invisible format characters or
unpaired surrogates. Writes
replace destinations atomically. See [data-safety.md](data-safety.md) for the
complete payload and privacy boundary.

Profiles created by `radio-learn` carry a durable learned origin. Renaming,
duplicating or tuning one preserves that origin. Reset to Default replaces
the tuning with manual factory values; Undo can restore its previous origin.
Legacy `learned-*` names are treated as learned; other profiles without origin
metadata, including migrated legacy weights, have unknown origin. Loading
does not guess that a profile is manual; the origin is persisted on the next
save. Learned and unknown-origin exports require `--allow-learned` or an
explicit dialog confirmation because tuning derived from listening can reveal
taste. An unknown-origin export is labeled learned so recipients retain this
warning.

```sh
muzaiten radio-weights export learned.json --profile learned-20260101 --allow-learned
```

The file contains no listening records or recording identifiers. Its custom
name is included verbatim, so choose one you are comfortable sharing. Exchange
uses local files only and makes no network requests.

## Aggregate taste seeds

`Radio > Taste profiles…` exports aggregate library taste and imports local
files as named seeds. **Preview library export…** generates an exact JSON
preview only after that action; **Export these contents…** deliberately opts
in to writing those bytes. The preview opens at once and reads the library in
the background; Cancel closes it without waiting. Decade shares are optional
and unchecked by default; both variants come from that one reading, so
toggling them is immediate. **Preview import…** validates and shows the aggregate contents;
choose a local seed name and press **Import seed** to save. Replacement needs
an explicit checkbox. Import does not start radio.

Select an imported seed and press **Start radio**, or use:

```sh
muzaiten radio-taste export taste.json --opt-in --dry-run
muzaiten radio-taste export taste.json --opt-in
muzaiten radio-taste import taste.json --name "Evening library" --dry-run
muzaiten radio-taste import taste.json --name "Evening library"
muzaiten start-taste-radio "Evening library"
muzaiten stop-radio
muzaiten radio-taste remove "Evening library"
```

Every CLI export, including its preview, requires `--opt-in`; consent is never
saved. The preview and export print only the exact file bytes to stdout, with
disclosure/status on stderr. Exports read the local library and current DSP
scalars without changing either store. They summarize scanned, present and
playable tracks inside source directories with **Library** enabled (every
library track when no source directory is configured). Tracks marked **Don't
learn from this** are left out; tracks marked **Never play on radio** stay in,
since the file describes the library's composition. Genre aliases are
canonicalized and ignored/placeholder genres omitted. Duplicate song
identities and duplicate content groups count once. Genres and decades with
fewer than five distinct tracks are omitted; each feature distribution needs
five distinct samples. Shares normalize over retained buckets; multi-genre
tracks support each of their distinct genres. Tempo and energy report
interpolated q25/q50/q75 quartiles, never individual rows or sample counts.

Every exported number is rounded. Shares are whole hundredths, assigned by
largest remainder so each set sums to exactly 1.00; a bucket that rounds to
zero drops out. Tempo quartiles are whole BPM and energy quartiles are
hundredths. Quantization limits precision and inference, but a rounded value
can still coincide with a track's value, and distinctive aggregates can reveal
recordings or narrow possible counts. It does not guarantee anonymity.

The selected seed contributes a fixed term from **0 to 3 score points** through
`RadioSession` and `TrackScorer`. Genre contributes twice the largest matching
canonical share, from 0 to 2. Tempo and energy each use
`max(0, 1 - abs(value - q50) / max(q75 - q25, floor))`, with floors of 20 BPM
and 0.1 energy. Their mean contributes from 0 to 1; missing candidate features
contribute zero. This term augments ordinary context scoring even when richer
audio features are available. Decade shares are informational and do not
change scoring. Pick reasons name the local seed, including picks with no
matching aggregates. The pool uses the same playable/enabled-root filters,
Never play on radio exclusions, artist/album throttles and duplicate prevention
as other radio modes, with the existing 5,000-candidate fallback cap.

**Stop radio** deactivates the seed. **Remove seed** in the dialog also stops
radio when that seed is active. Offline CLI removal prevents future selection;
a running or saved session owns its aggregate snapshot until stopped, so
removal/replacement does not invalidate it. Track, artist and seedless sessions
remain compatible. Names stay in `radio-taste-seeds.json` in the configuration
directory, in local session state and in radio-pick history, where they remain
after seed removal. They are absent from exchange files. Picks from seeded
sessions can inform ordinary local learning through their other score components.

The strict `muzaiten-taste-profile` v1 file is limited to 64 KiB, both as
received and once normalized to the export layout. Starting radio applies this
library's genre aliases, which merge or drop labels and renormalize the
remaining shares; a seed accepted near the limit can then exceed it. Radio does
not start, and the status bar (or `radio: taste-seed-too-large` from
`muzaiten start-taste-radio`) says so; nothing else changes. Unknown
keys, versions, duplicate keys, invalid shares,
unordered/out-of-range/nonfinite quartiles, invalid UTF-8 and incomplete
inputs are rejected before import changes. Existing export files and same-name
seeds require `--replace`. Writes are atomic; on filesystems without hard
links, such as FAT and exFAT drives, a new export file is instead created
exclusively. If the write fails, the export reports failure and may leave its
incomplete or unsynced file behind. It never removes whatever occupies the name.
A later export without `--replace` refuses that file. The app supplies no
transport, accounts, URLs or automatic export. Aggregates still reveal library
taste;
suppression and quantization do not guarantee anonymity. A seed biases picks
toward the source library's genre and feature mix; it does not model the source
listener's preferences. See
[data-safety.md](data-safety.md#aggregate-taste-profile-files).

## Genre curation

Scanned genre tags are matched through a folded, alias-canonicalized
vocabulary. `Radio > Genre curation…` edits aliases (`clássica` →
`classical`), radio-ignored genres (`soundtrack`), and shows the full
vocabulary with track counts for context. The corresponding CLI commands are
`genre-alias`, `radio-genre`, and `genre-report`. Each selected Core generation
has its own aliases and exclusions. Its private recovery checkpoint carries
them for own-library restore. The legacy library keeps separate settings.

## Audio analysis (content-aware tier)

`Library > Audio analysis > Analyze library audio` runs the bundled
`muzaiten features` over your library with live progress: one canonical decode
per file computes exact audio identity, Chromaprint content groups
(duplicate detection across formats/codecs), and clean-room DSP scalars
(tempo, loudness, energy, brightness) into `features.sqlite`. Progress
moves through file analysis, grouping, then a **Writing features** phase
that refreshes only missing or stale group feature rows (with its own n/m,
rate, and ETA). Stopping mid-run keeps completed work; the next analysis
resumes remaining files and stale groups. Terminal equivalent:

```sh
muzaiten features refresh --progress=jsonl
```

Radio finds a pick's duplicate copies through an index on the store's file
table, which every analysis run creates. A store written before that index
existed gains it when the app starts: a couple of seconds after launch, unless
an analysis is already running, the app runs `muzaiten features indexes` in
the background, which adds the index and changes nothing else. It shows
nothing when that works. When the helper is missing, another writer holds the
store or the run fails, the app writes one line to stderr and radio keeps
working; until the index exists, each pick on a large library costs a scan of
that table. An analysis started while the index run holds the store begins as
soon as it finishes.

`Library > Audio analysis > Analysis status…` (or
`muzaiten features-status`) reports coverage. `Duplicate copies…` (or
`duplicate-groups` / `pin-copy` / `unpin-copy`) inspects detected duplicate
groups and pins which copy radio should prefer.

The current `muzaiten-dsp-v2` analyzer makes full-track analysis substantially
cheaper with a first-party fixed-size real FFT. The v2 comparison kept the
tempo and energy values used by radio exactly stable across the synthetic
oracle and an isolated DSF/high-resolution corpus. Radio treats half- and
double-tempo estimates as equivalent, so an 85 BPM context matches a 170 BPM
candidate. Upgrading marks v1 scalar rows stale until the normal resumable
feature phase refreshes them; stale rows never enter scoring.

### Local scalar feature packs

`muzaiten features pack` exchanges scalar analysis through a local
`muzaiten-features-pack` v1 NDJSON file. Export writes each group
representative's own current analysis under that file's decoded-audio hash; it
never analyzes audio or generates embeddings. There are no accounts, uploads or
network transport.

```sh
muzaiten features pack export scalars.ndjson --dry-run
muzaiten features pack export scalars.ndjson
muzaiten features refresh --stage identity --no-semantic
muzaiten features pack import scalars.ndjson --dry-run
muzaiten features pack import scalars.ndjson
```

Run identity refresh on the recipient before previewing a pack. Adoption
requires the exact canonical decoded-audio SHA-256 of the recipient group's
representative, plus the running binary's extractor and DSP version. Matching
MusicBrainz IDs or similar Chromaprint fingerprints never qualify a record.
Lossy re-encoding normally changes that hash, even with identical tags.
Different metadata and genres do not affect the adoption key. The hash covers
ffmpeg's decoded and resampled output rather than the file bytes, so it also
depends on the decoder: installations whose ffmpeg builds decode or resample a
file differently compute different hashes for it and match nothing. Such a
miss is safe; the recipient analyzes those files itself.

Import preserves current group rows unless `--replace` explicitly permits
replacement. Stale rows from another DSP version never enter scoring, so
import replaces them without it. Export's `--replace` permits
overwriting an existing pack file. `--dry-run` previews either operation
without writing the pack or feature rows; `--json` reports counts for scripts.
Adopted current rows are skipped by the next scalar-analysis phase. Other
groups still need local analysis, and version upgrades make adopted rows stale
under the same freshness rules as locally analyzed rows.

A pack saves analysis work only where the recipient's group rows are stale,
typically after an upgrade that changes the DSP version. Identity refresh
skips unchanged files, so their per-file rows stay stale too, and the next
feature phase would decode each such group's representative again; an adopted
current row lets that phase skip the group. On a fresh installation, identity
refresh already decodes and analyzes every file, and the feature phase fills
group rows from that analysis without decoding, so a pack adds nothing there.
The exporting installation needs a completed refresh at the same DSP version.

The pack contains scalar features and extractor versions. Taste, ratings and
listening history are absent, but anyone with the same audio can use its
content hashes to identify recordings in the exporting library. Plain export
prints this disclosure before writing, and JSON reports include it in
`contents`. Paths, filenames, timestamps, file sizes,
internal group IDs and embeddings are excluded. Fingerprints and MusicBrainz
IDs are also excluded from v1; those identifiers must not be treated as private.
See [features-schema.md](features-schema.md#local-feature-pack-format) for the
strict format, limits and report fields.

**CLAP embeddings** (audio similarity + free-text search) are opt-in and
provided by the separately installed `muzaiten-features-clap` package. Native
analysis never needs Python. Install the provider yourself—the GUI never runs
uv—and explicitly consent to the model download:

```sh
uv tool install 'muzaiten-features-clap[model]'
muzaiten features model download
muzaiten features refresh --semantic
```

The saved policy is disabled by default. The orchestrator discovers and
handshakes the provider, holds the same feature-store lock across native and
semantic phases, uses durable inference batches, and rebuilds neighbors only
after embeddings change. Scans and queries never download the model implicitly.
See [semantic-analysis.md](semantic-analysis.md) for provider setup, device,
consent, progress, and provenance details.

With embeddings present, radio pools get augmented with sonic neighbors
(tag-poor tracks surface because they *sound* right) and free-text semantic
search works:

```sh
muzaiten semantic-search "melancholic shoegaze" --limit 10
```

The full `features.sqlite` layout — identity, scalar, and embedding tables,
with units and caveats — is documented in
[features-schema.md](features-schema.md).

## Mixed-queue Autoplay source choice

Queue Autoplay can continue local, extension, or mixed queues from one control.
The stored preference (`queue.autoplay.source`, changeable mid-session from
`Playback > Autoplay source`, the Queue context menu, or the player bar
Autoplay button right-click menu) accepts three modes:

- **Automatic** (default): follows an intact generated session through its own
  source, or seeds from the final playable explicit track in intended playback
  order using that track's own origin (Local Radio for admitted library files,
  or the owning extension and active account for service tracks).
- **Local Radio**: finds the latest playable explicit admitted library file in
  the queue and generates picks locally. Service tracks and loose files are
  skipped; service metadata is never passed to Local Radio.
- **Specific enabled provider** (`extension:<id>`): finds that provider's own
  latest playable explicit track in the queue bound to its active account.
  Local metadata and other services' tracks are never sent to that provider.

Finite playlist pages always load ahead of Autoplay generation, explicit
**Start Radio** sessions stay bound to the radio session that started them,
generated recommendations remain out of backing playlists unless explicitly
included via Diff, and replies whose queue tail, seed, account binding, or
source preference changed in flight are discarded. When the chosen source is
missing, disabled, signed out, or has no eligible track in the queue, Autoplay
skips generation without guessing, displays the reason, and offers a direct
switch back to **Automatic**.

## Telemetry and privacy

The engine records its own picks, your play/skip outcomes, and queue removals
into the local history database purely as training data for the weight
suggestions above. Previous and direct queue-row selections are recorded as
navigation, not as rejections; Next remains a skip. Live scoring never reads
that telemetry; nothing is transmitted anywhere.
