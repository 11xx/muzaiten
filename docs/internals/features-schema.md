# features.sqlite Schema

The `muzaiten features` command writes `features.sqlite`. Playback and
library queries read this database through the runtime.

The analysis folds the write-ahead log back when it ends, also after a
cancelled run. A reader with an open snapshot can prevent that. The player
opens the database read-only and cannot fold the log through that connection,
so its maintenance step after the start does it with a separate connection when
the log exceeds 8 MiB and no analysis holds the writer lock.

Schema version 5. The SQL sketch shows columns and selected constraints.
See [FeaturesMain.cpp](../../src/indexer/FeaturesMain.cpp) for generation
uniqueness and the embedding and neighbor foreign keys.

```sql
meta(key TEXT PRIMARY KEY, value TEXT);

files(
    path TEXT PRIMARY KEY,
    mtime INTEGER NOT NULL,
    size INTEGER NOT NULL,
    duration_ms INTEGER,
    decode_hash TEXT,
    chromaprint_fp BLOB,
    content_group_id INTEGER,
    analyzed_at INTEGER NOT NULL,
    status TEXT NOT NULL DEFAULT 'ok'
);

-- Group membership is read per radio pick and in bulk while grouping;
-- without this the lookup is a full scan of files.
CREATE INDEX idx_files_content_group ON files(content_group_id);

content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT);

features(
    content_group_id INTEGER PRIMARY KEY,
    tempo_bpm REAL,
    loudness_lufs REAL,
    loudness_std_db REAL,
    spectral_centroid_mean_hz REAL,
    spectral_centroid_std_hz REAL,
    spectral_flatness_mean REAL,
    zero_crossing_rate REAL,
    onset_rate_hz REAL,
    energy REAL,
    extractor TEXT NOT NULL,
    version TEXT NOT NULL
);

file_features(
    path TEXT PRIMARY KEY,
    tempo_bpm REAL,
    loudness_lufs REAL,
    loudness_std_db REAL,
    spectral_centroid_mean_hz REAL,
    spectral_centroid_std_hz REAL,
    spectral_flatness_mean REAL,
    zero_crossing_rate REAL,
    onset_rate_hz REAL,
    energy REAL,
    extractor TEXT NOT NULL,
    version TEXT NOT NULL
);

semantic_generations(
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    capability TEXT NOT NULL,
    model TEXT NOT NULL,
    checkpoint_sha256 TEXT NOT NULL,
    feature_revision TEXT NOT NULL,
    vector_dim INTEGER NOT NULL,
    provider_path TEXT,
    provider_version TEXT,
    created_at INTEGER NOT NULL,
    completed_at INTEGER,
    active INTEGER NOT NULL DEFAULT 0
);

embeddings(
    content_group_id INTEGER NOT NULL,
    generation_id INTEGER NOT NULL,
    dim INTEGER NOT NULL,
    vector BLOB NOT NULL,
    PRIMARY KEY(content_group_id, generation_id)
);

track_neighbors(
    content_group_id INTEGER NOT NULL,
    neighbor_group_id INTEGER NOT NULL,
    rank INTEGER NOT NULL,
    cosine REAL NOT NULL,
    generation_id INTEGER NOT NULL,
    algorithm_revision TEXT NOT NULL,
    top_k INTEGER NOT NULL,
    PRIMARY KEY(content_group_id, generation_id, rank)
);
```

The native orchestrator creates the schema and holds the feature-store
lock. The provider writes semantic generations, source evidence, vectors,
neighbors and graph state. It can retire earlier generations.

Every `muzaiten features` command accepts a selected pair. Refresh then takes
its songs from Core: files the scanner placed in the enabled source folders,
and files carried over from the older library that no scan has placed yet.
The profile library file supplies only the source folders and excluded folders.
Both kinds of song keep the recorded size and modification time, so an existing
result still matches its file. A `--library` path other than the profile library
is read as an older library. An ordinary profile accepts only its own store
paths. [AnalysisService](../../src/runtime/AnalysisService.cpp) invokes the same
refresh and provider-status commands for the desktop.

## Selected library source evidence

Schema 5 can carry private provenance tables alongside the analysis rows.
`analysis_file_sources` records the version of each file observed during analysis
and the DSP revision that produced its per-file scalars. The source version
includes device, inode, size, and nanosecond modification and change times.
`analysis_scalar_adoptions` binds an imported v1 scalar row to its matching
representative and source version. `analysis_embedding_sources` records the representative path and source version
for an embedding in a particular semantic generation. `analysis_neighbor_graph`
identifies generations with a completed graph. Refresh rebuilds the graph after
new embeddings, and when the active embeddings have no completed graph. Vector or graph row changes
invalidate the corresponding evidence until the writer publishes it again.

The selected library confirms the file against its current placement and the
analyzer's evidence. A restored catalogue locator becomes eligible after a
local scan verifies its placement. If the path changed, a bounded content read can locate the
same source. For ordinary stereo PCM16 WAVE, the content key covers every
interleaved left and right sample, the frame count and sample rate, so a valid
retag can qualify. For other formats the key covers the entire file. A content
read is limited to 64 MiB per file and 256 MiB per view. A file with a verifiable
unchanged version can qualify without reading its payload. File, scalar,
embedding and graph evidence is read from one SQLite snapshot.

The current representative must agree with the source used for the retained
analysis. DSP rows use the per-file extractor and revision. A compatible scalar pack
adoption applies while its matched representative is current. An embedding must
have a known active model, checkpoint digest, feature revision and dimension.
Text search requests a query vector only when the selected library has at least
one usable audio embedding. The radio reads compatible rows from the completed cosine graph, up to its
recorded top-k, and omits neighbors whose selected files or embeddings fail
qualification. The surviving graph is a candidate list for radio.

Schema-5 stores without source observations remain readable in the legacy
profile. An explicit refresh, before or after selecting Core, records source evidence for
eligible files it analyzes. Existing model output with no source observation
requires a semantic refresh to become eligible. Selecting a generation never
starts either refresh or writes the analysis database.

## Meta Keys

- `schema_version`: `5`.
- `indexer_version`: `cpp`.
- `dsp_version`: the analyzer version recorded when the indexer last initialized
  the store (`status` and `doctor` never write the store). It is
  diagnostic; app-side freshness is decided from each feature
  row's `version` against the version expected by the running build.
- `created_at`: Unix epoch seconds when the database was first initialized.
- `last_scan_finished_at`: Unix epoch seconds for the last successful full
  audio analysis scan.
- `last_scan_elapsed_secs`: wall time for that scan.
- `last_scan_scanned`, `last_scan_skipped`, `last_scan_failed`: file counts
  from the last successful full scan.
- `last_scan_mean_ms_per_track`: elapsed milliseconds per scanned track.
- `last_scan_power`: `background`, `balanced`, or `turbo`.

Schema v1/v2 files are upgraded in place by `muzaiten features refresh`; their old
bliss-era `features` shape is dropped and recreated because no shipped database
contains authoritative rows in that shape. Schema v3/v4 scalar rows are
preserved. The v5 migration assigns a uniform known CLAP corpus to its current
generation; mixed or unknown semantic rows become inactive and require refresh.
Refresh refuses a store with a newer schema before it changes anything.
`muzaiten features status` and `doctor` check schema 5 in `meta`, the
seven tables in the sketch besides `meta`, the current `features` shape,
the two `generation_id` columns and absence of v4 migration remnants.
Provenance tables are optional. Absent, incompatible or unreadable stores
yield exit 4 without changes. `status --semantic-only` skips store access.

Indexes are not part of that check: a schema-5 store without
`idx_files_content_group`, last written before the index shipped, is current,
and `status` lists the index under `missing_indexes`. Such a store gains it
from any `refresh`, from `muzaiten features indexes` (which adds missing
indexes under the writer lock), or from legacy startup when the schema
is current and an index is missing. The app reads through its own
read-only connection.

## Identity Columns

- `decode_hash`: SHA-256 over the canonical `ffmpeg` decode:
  `f32le`, mono, 22050 Hz. This is exact decoded-audio identity for this
  canonical path.
- `chromaprint_fp`: raw Chromaprint fingerprint integers for the first 120 s,
  stored as little-endian signed 32-bit values and kept compatible with
  `fpcalc -raw -json -length 120` output.
- `content_group_id`: assigned by the indexer after grouping.
- `status`: `ok`, `decode_failed`, `fp_failed`, or `oversized` (the decode
  passed the per-track `--decode-ceiling`; such a row has no duration,
  identity or fingerprint, and no scalar row). A row other than `ok` is final
  for its size and modification time. A file that cannot be opened or read
  gets no status: its row stays as it is, the run counts it in `failed`, and
  the next run tries it again. `meta.decode_failures_verified` marks a store
  whose `decode_failed` rows were all recorded under this rule. Refresh clears
  the earlier ones once and tries them again.

## Grouping

Grouping uses these two identity relations after changed files are analyzed:

1. Files with identical `decode_hash` are unioned into the same group.
2. Files whose durations differ by at most 2000 ms are compared by Chromaprint
   bit-error rate over offsets `-3..=3` frames. Pairs with minimum BER `< 0.15`
   are unioned.

AcoustID lookup is intentionally out of scope.

The first scan computes those relations across every successful file. Normal
incremental scans instead treat each unaffected existing group as an already
known connected component and compare only new or changed files plus all
members of a changed file's previous group. This preserves exact split, merge,
and stable-group-id behavior. A changed file with the same `decode_hash`, such as
one with a new tag, starts from its previous group, so its embeddings and pinned
copy remain. This works without repeating Chromaprint comparisons between
unchanged groups. A full regroup remains the recovery path when successful
ungrouped rows predate the current process, such as after cancellation between
file analysis and grouping. The incremental path keeps lightweight metadata and
exact hashes globally visible but hydrates Chromaprint blobs only for affected
tracks and candidates within their duration windows; a large affected set
automatically switches back to one ordered blob scan.

## Per-file Feature Rows

`file_features` is the durable scalar result for each successfully analyzed
path. The file phase already decodes a changed file once for its SHA-256
identity, Chromaprint, and `Dsp::analyze`; schema v4 persists that analysis at
the same time instead of keeping it only in a process-local cache. Rows use the
same scalar columns, extractor, DSP version, and NULL semantics as group rows.
A row with NULL optional scalars is therefore a known result, not a request to
decode the file again.

The cache is strictly versioned. A row is copyable only when
`file_features.version` matches the DSP version expected by the running
indexer. Changed paths overwrite their row after successful analysis; failed
files are never representatives, and orphan rows are swept when their `files`
row is removed. The path key intentionally matches the lexicographic
representative policy and the indexer's incremental path/mtime/size identity.
A rename is analyzed once under its new path.

## Group Feature Rows

`features` contains one row per content group. The representative is the
lexicographically first successfully analyzed path in the group, matching the
embedder representative policy. After grouping, the feature phase copies a
fresh representative `file_features` row into `features` without touching the
audio. If that per-file row is missing or stale, the existing parallel fallback
decodes and analyzes the representative once, writes both rows, and thereby
backfills the copy path for a retry or later refresh. If the representative
cannot be read, that decode uses the first copy in path order that can. Files analyzed in the
same scan already have their per-file row, so they are never decoded a second
time merely to create the group row.

Group rows persist across rescans: a group that keeps its id keeps its feature
row as long as the row's `version` matches the current `Dsp::kDspVersion`.
Feature-only refreshes also skip Chromaprint regrouping when no successful file
is awaiting a group id. The steady-state phase is therefore O(stale groups)
SQLite copying; decode is reserved for genuinely missing or invalidated
per-file results.

The app and radio serve scalar rows only when `features.version` matches the
DSP version expected by the running build. This strict row-level check also
covers an untouched old store after an application upgrade and mixed-version
stores produced by canceling and resuming a refresh. A missing or empty
`meta.dsp_version` is shown as unknown but does not override per-row freshness:
matching rows remain readable and non-matching rows remain stale.

The active scalar version is `muzaiten-dsp-v2`. It replaces the 2048-point
complex-double STFT with Muzaiten's allocation-free fixed-size real-float FFT,
while retaining double-precision power values and downstream reductions.
The centroid tolerance is `0.0001 Hz` and the flatness tolerance is
`1e-9`. Scalar v1 rows refresh through the resumable
**Writing features** phase; identity hashes, Chromaprint, and content groups
do not change.

## Scan JSON

`muzaiten features refresh --json` includes the stable count fields
`scanned`, `skipped`, `failed`, `groups`, and `featured_groups`, plus:

- `featured_fresh`: existing feature rows whose `version` matches this build.
- `featured_stale`: existing feature rows awaiting re-analysis because their
  `version` does not match this build. Missing group rows are pending work but
  are not included in either existing-row count.
- `elapsed_secs`: scan wall time.
- `power`: effective analysis power (`background`, `balanced`, or `turbo`).
- `jobs`: effective worker count after `--power` and `--jobs` resolution.
- `canceled`: true when SIGTERM/SIGINT requested a cooperative stop.
- `timings`: per-stage `stage_wait`, `decode`, `hash`, `dsp`, and `fp`
  aggregates with `total_ms`, `mean_ms`, `p50_ms`, and `p95_ms`. `stage_wait`
  is the time a decode slot spent waiting for its file's staged bytes; it is
  zero throughout when `--staging-bytes` is off.
- `staging`: `budget_bytes` (the effective `--staging-bytes` value, 0 when
  off) and `fallback_extensions`, the lowercase extensions whose staged decode
  failed and were read from their path for the rest of the run.
- `decode_budget`: decoded-memory admission across the file and feature
  phases. `budget_bytes` and `ceiling_bytes` are the effective
  `--decode-budget` and `--decode-ceiling` values; `peak_reserved_bytes` is
  the most decoded memory reserved at once; `exclusive_admissions` counts
  tracks larger than the budget that ran alone; `yields` counts decodes that
  outgrew their estimate while every reservation was waiting to grow and
  restarted behind an older one; `oversized` counts tracks stopped at the
  ceiling (they are also in `failed`).

NULL means the extractor could not report that value for the representative.
Near-silence has NULL loudness and energy; a flat or empty onset envelope
(true silence) has NULL tempo.

Known tempo caveats:

- Tempo is quantized. `estimateBpm` picks an integer autocorrelation lag over
  an onset envelope sampled at `kSampleRateHz / kHop`, so every value is
  `2583.98 / lag` for some integer lag, and only a few dozen values are
  achievable at all. Near 120 BPM consecutive lags are ~5.7 BPM apart, a ±2.8
  BPM quantization floor; near 172 BPM the step is ~11 BPM. Never treat a small
  BPM difference as meaningful, and never compare tempo for exact equality.
- The global estimate may fold to the half or double octave toward the edges
  of the common range (a 180 BPM track can report 90), the standard
  limitation of autocorrelation tempo estimation under a 120 BPM-centered
  prior; octave-equivalent values should be treated as matching.
- A short input or a window without positive onset energy can yield NULL
  even for audible material. On eligible weakly rhythmic windows the prior
  can pull the estimate toward 120 BPM.

- `tempo_bpm`: global tempo estimate in beats per minute.
- `loudness_lufs`: BS.1770-style integrated loudness in LUFS.
- `loudness_std_db`: standard deviation of gated 400 ms block loudness, in dB;
  this is a simple dynamics proxy, not EBU Tech 3342 LRA.
- `spectral_centroid_mean_hz`: mean spectral centroid in Hz.
- `spectral_centroid_std_hz`: standard deviation of spectral centroid in Hz.
- `spectral_flatness_mean`: mean spectral flatness over non-silent frames,
  unitless `0..1`.
- `zero_crossing_rate`: fraction of adjacent canonical samples that cross zero,
  unitless `0..1`.
- `onset_rate_hz`: detected onsets per second.
- `energy`: unit-scale perceived-intensity blend versioned by `dsp_version`.
- `extractor`: `muzaiten-dsp`.
- `version`: the `dsp_version` used for this row.

Caveats:

- Tempo is quantized to the integer-lag grid; small BPM differences are not
  meaningful.
- Tempo may fold to a half/double octave at extreme BPM.
- Weakly rhythmic input can produce an unreliable estimate or NULL.

## Local feature-pack format

`muzaiten features pack export|import FILE` exchanges existing scalar
analysis between feature stores without copying a database. Version 1 is UTF-8 NDJSON: one header object
on the first line, followed by exactly the declared number of record objects.
Every line, including the last, ends in a newline. The header contains exactly:

```json
{"format":"muzaiten-features-pack","version":1,"records":1}
```

Each record contains exactly `decode_hash`, `extractor`, `version` and
`scalars`. `decode_hash` is 64 lowercase SHA-256 hex digits for the source
group's representative, its lexicographically first successful path. The
other three fields come from that file's own `file_features` row, so a record
always describes the audio its hash names. `extractor` and `version`
are nonempty ASCII tokens of at most 128 characters using letters, digits,
hyphens, underscores and periods. The `scalars` object requires all nine
columns: `tempo_bpm`, `loudness_lufs`, `loudness_std_db`,
`spectral_centroid_mean_hz`, `spectral_centroid_std_hz`,
`spectral_flatness_mean`, `zero_crossing_rate`, `onset_rate_hz` and `energy`.
Each value is a finite JSON number or `null`, preserving SQL NULL semantics.
Numbers except loudness are nonnegative; flatness, zero-crossing rate and
energy are at most 1. Units and interpretation match the group rows above.

Files are limited to 64 MiB and 16 KiB per line excluding the newline. The
213,044-record guard derives from the shortest valid record line (315 bytes
including its newline), so every valid pack within the byte cap fits the
record guard. Export rejects an oversized pack without creating or replacing
the destination; dry-run enforces the same limits.
Unknown or missing keys at every level, unknown format versions,
duplicate keys (including escaped spellings), duplicate hashes, invalid
UTF-8, malformed or truncated lines, invalid values and record-count
disagreements are rejected before opening the store. A header count detects
truncation at a complete record boundary.

Export emits one record per content group whose representative has a current
`muzaiten-dsp` row in `file_features`. It never exports the group row: a group
keeps its id and row while its membership changes, so that row can hold an
earlier representative's analysis. Groups whose representative row is missing
or stale are counted as skipped, as are rows whose hash or values break the
record rules above; those are also counted as `invalid`. Export never invokes
extraction. Ambiguous representative
hashes require repairing the identity store with refresh before export.
Import requires an existing schema-5 store and performs no schema migration.
Refresh identity first so the recipient's hashes describe its current audio.
Only exact representative hashes with extractor `muzaiten-dsp` and the
running binary's `Dsp::kDspVersion` are compatible. A nonrepresentative
member's matching hash, similar fingerprint or matching MusicBrainz ID
cannot authorize adoption. Ambiguous destination hashes are mismatched.
Hashes cover the canonical ffmpeg decode, so installations whose ffmpeg builds
decode or resample a file differently compute different hashes and match
nothing for it.

The native writer holds the store's writer lock for preview, export and
import. The lock file is `<canonical store path>.lock`, so a symlink to the
store file, a relative spelling and a directory alias all contend with the
same lock. Hard links name one file through two paths and do not share it.
Valid imports write group rows in one transaction. Replacing a current
row requires `--replace`; missing rows and stale rows (any other version) are
written without it. Import does not modify identity,
per-file caches, semantic generations, neighbors or scan metadata. Readers
and refresh judge imported versions by their ordinary freshness rules.

The CLI report includes `format`, `version`, `operation`, `dry_run`,
`replace`, `contents`, `records`, `adopted`, `skipped`, `mismatched`,
`incompatible` and `existing`. For import, every incoming record is adopted,
skipped because a current local row already exists, or mismatched because its
extractor/version or representative hash does not qualify. `incompatible`
is the extractor/version subset of `mismatched`; `existing` is the
current-row subset of `skipped`. `adopted` means would adopt during dry-run.
Import also reports `destination_groups`, `destination_unmatched_groups`,
`destination_files` and `destination_unmatched_files`. Unmatched groups have
no compatible incoming representative record; unmatched files have no exact
hash in a compatible incoming record, regardless of group membership.
Export adds `exported` (would export during dry-run) and `invalid`, and uses
`skipped` for groups without an exportable representative row; `invalid` is
the subset of `skipped` whose local hash or values break the record rules.

Version 1 has no optional identifier or embedding section. It excludes paths,
filenames, file sizes, mtimes, analysis times, internal content-group IDs,
history, application state, ratings and timestamps. Taste/history is absent,
but hashes identify recordings; the pack is not anonymous library data.
Embedding exchange requires an enforceable exact model, checkpoint SHA-256,
feature revision and dimension match, together with verified source terms.

## Aggregate taste-profile format

`muzaiten-taste-profile` version 1 is a local JSON aggregate, separate from
feature packs and `features.sqlite`. Its required keys are `format`, `version`,
`genres` and `features`; `decades` is optional. No other keys are accepted.

```json
{
  "format": "muzaiten-taste-profile",
  "version": 1,
  "genres": {"jazz": 0.8, "rock": 0.2},
  "features": {
    "tempo_bpm": {"q25": 96, "q50": 104, "q75": 116},
    "energy": {"q25": 0.3, "q50": 0.4, "q75": 0.6}
  },
  "decades": {"1980": 0.8, "2000": 0.2}
}
```

Genre keys are folded canonical labels of at most 100 characters, containing
letters, numbers, nonspacing or spacing combining marks, spaces, hyphens,
ampersands, straight or curly apostrophes, periods or parentheses. Each share is finite and in
(0, 1]; nonempty share maps sum to 1 within 0.000001 and hold at most 256
buckets. Decade keys are multiples of ten from 1000 to 2990. Feature keys are
only `tempo_bpm` and `energy`, each optional, with exactly ordered numeric
`q25`, `q50`, `q75`. Tempo values lie in (0, 1000] BPM and energy in [0, 1].
At least one genre or feature distribution is required for a usable seed.
Input is complete UTF-8 JSON of at most 64 KiB; duplicate keys are rejected.

Export computes linear interpolated quartiles from existing fresh DSP values
served by `FeatureStore`, rounded to whole BPM for tempo and to hundredths for
energy. It drops each genre/decade bucket supported by fewer than five
distinct songs and each feature with fewer than five distinct samples,
counting duplicate song identities and content groups once. It renormalizes
retained shares without writing support counts or discarded labels, rounding
them to whole hundredths by largest remainder so each exported set sums to
exactly 1.00; a bucket that rounds to zero is left out. Import accepts any
finite in-range values within the sum tolerance and cannot attest source
support without the private source records. Embeddings, content hashes,
extractor identifiers, library identifiers, paths and per-record data are
absent. Of the exchange formats, only feature packs write analysis rows; taste
import never changes feature rows. Suppression and quantization limit disclosure
and precision but do not guarantee anonymity.

See [radio.md](../radio.md#taste-profiles) for the bounded scoring term and
[data-safety.md](../data-safety.md#sharing) for consent and
local seed storage.

## Embedding Rows

`muzaiten-features-clap` supplies CLAP embeddings and cosine neighbors through
the native orchestrator. Only one semantic capability generation is active in
v1. Activating a different checkpoint/revision/dimension hides old rows
immediately; partial new coverage is therefore truthful and resumable.

`embeddings` contains one row per content group and generation:

- `content_group_id`: the content group being represented.
- `generation_id`: provenance row containing capability, model, checkpoint
  SHA-256, stable feature revision, vector dimension, provider diagnostics,
  timestamps, and active state.
- `dim`: number of `float32` values in `vector`.
- `vector`: little-endian `float32` values, L2-normalized before storage.

The provider uses the lexicographically first successfully analyzed path in a
content group as representative audio. Model download is explicit, cached
outside the repository, checksum-verified, and atomic.

## Neighbor Rows

`track_neighbors` contains precomputed cosine nearest neighbors over normalized
embedding vectors. Rows are regenerated as a full table:

- `content_group_id`: source group.
- `neighbor_group_id`: neighboring group.
- `rank`: one-based rank within the source group's neighbors.
- `cosine`: cosine similarity from the vector dot product.
- `generation_id`: embedding generation used for both endpoints.
- `algorithm_revision` and `top_k`: provenance required by readers; stale or
  insufficient neighbor sets are rejected.

The embedder stores the top 100 neighbors per source group by default and breaks
equal-score ties by `neighbor_group_id` for deterministic output.
