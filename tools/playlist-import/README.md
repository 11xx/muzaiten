# Playlist import tooling

`muzaiten-import` converts external playlist exports into the JSONL format
consumed by muzaiten. It is a standalone tool: it does not build, launch, or
modify the application, its database, or an existing music library. Two
subcommands:

- `muzaiten-import convert`, the offline CSV converter (this document's bulk).
- `muzaiten-import youtube`, the network-using `yt-dlp` enricher (see below).

The examples below invoke the script from the repo (`tools/playlist-import/muzaiten-import`,
which is executable); once installed it is simply `muzaiten-import` on `PATH`.

The JSONL contract is [documented here](../../docs/internals/playlist-import-jsonl.md).

## `convert`, supported input

- Soundiiz CSV exports: semicolon-delimited `title`, `artist`, `album`, `isrc`,
  `addedDate`, `duration`, and `url` columns. The converter retains duration,
  derives a namespaced external identifier from a YouTube URL, ISRC, or Spotify
  URL, and writes `addedAt` for ISO-8601 timestamps with an offset, or for
  offsetless dates when given `--naive-timezone`. Duration accepts numeric
  seconds with an optional trailing s. Fractional seconds are truncated. Empty or invalid source dates remain absent rather than
  being replaced with conversion time.
- Rdio CSV exports: comma-delimited `Name`, `Artist`, `Album`, `Track Number`.
- SoundCloud CSV exports: a matching XML sidecar can supply numeric track IDs,
  retained as `soundcloud:<id>` external identifiers.
- muzaiten central authoritatives: a file named `<service>--gen-N--<kind>` (e.g.
  `spotify--gen-2--authoritative`, `spotify--gen-4--a-z`) is parsed by its CSV
  dialect like any other input; the name only sets a tidy playlist name
  ("Spotify Gen 2") and a `muzaiten central authoritative` provenance line. The
  Spotify central authoritatives are Soundiiz-dialect and convert directly.
  The YouTube `mus--gen-N` central files are `Video ID`/timestamp lists with no
  title and are skipped, they require metadata enrichment (e.g. yt-dlp) that
  this offline tool does not perform.

It recursively discovers CSVs, skips known metadata files, and writes one JSONL
file per non-empty playlist. Every output begins with a playlist header followed
by one item per input row. Source CSV line order remains the canonical playlist
order; no ordinal is written.

The header comment is readable provenance, for example:

```text
Source: Spotify via Soundiiz
Exported: 2020-11-09 20:48:16 UTC (filename timestamp)
File: Spotify - Forza - (484) playlistCSV1604954896.csv
```

When the filename does not carry a plausible `playlistCSV<epoch>` suffix, the
second line is instead `File modified: … UTC (filesystem timestamp)`. That is
only provenance for the exported file, never a claimed playlist creation date.
The converter does not synthesize per-item comments.
When a verified sidecar contributes metadata, the header appends a
`Supplemented by: <filename>` provenance line. Unpaired XSPF/XML files are not
emitted as duplicate playlists.

## `youtube`, YouTube enrichment

`convert` is offline and cannot handle YouTube, whose exports carry only video
ids. The `youtube` subcommand is the network-using companion: it resolves
metadata with `yt-dlp` and emits the same JSONL. It is a separate subcommand so
`convert` keeps its offline guarantee; this one is rate-limited, cached,
resumable, and meant to be run interactively.

Inputs are **positional and auto-detected**, mix any number freely. Each is
classified by what it is, not by a flag:

- **Takeout CSV** (the primary use), a file (or a directory of them) carrying
  the Google Takeout header: the `Video ID,<timestamp>` table or localized
  `ID do vídeo,Horário da adição`, with or without a playlist-metadata preamble.
  Per-video timestamps become `addedAt`. → one `.jsonl` per CSV.
- **playlist URL**, a YouTube / YouTube Music link with a `list=` query or
  `/playlist` path, enumerated with `yt-dlp --flat-playlist`. This lets the
  app's internal YouTube playlist parsing be superseded by importing the JSONL.
  → one `.jsonl` per playlist.
- **video URL/id**, a single `watch`/`youtu.be`/`shorts` URL or a bare 11-char
  id. All loose videos on the command line are grouped → one `youtube-videos.jsonl`.
- **links file**, a text file of video URLs/ids, one per line (`#` comments and
  blank lines ignored). → one `.jsonl` per file.

Detection is unambiguous (path vs URL; a Takeout header vs not; `list=` vs not).
The `--takeout` / `--playlist` / `--video` / `--links` flags are optional
**filters**: pass one or more to keep only inputs of those kinds (e.g.
`--playlist` skips loose videos and files); with none, every detected kind is
processed. A filtered-out playlist URL is never fetched.

A YouTube Music `track`/`artist`/`album` is used when present; otherwise the
title is split on `Artist - Title` and an `<Artist> - Topic` channel is
recognised. Unavailable/deleted videos (yt-dlp placeholder titles) are skipped.

**Network requests.** Playlist URLs require online enumeration even with
`--flat` or `--dry-run`. Flat mode skips individual video requests and may
lose artist or album information. A dry run creates the output directory,
lists pending IDs including cached ones and skips per-video resolution.
Use `--limit N` to take the first N entries per input before skipping
completed entries.

- `--sleep SECS` (default 1.0) paces fetches with jitter.
- `--retries N` (default 2) and `--backoff SECS` (default 3.0) control retries.
- `--jobs N` (default 1) sets concurrency. Services can throttle requests.
- `--cookies-from-browser BROWSER` or `--cookies FILE` allows authenticated
  yt-dlp requests. Use only an account intended for this purpose.

**Resumable output.** Each playlist's `.jsonl` is its own ledger: records are
appended (and flushed) as they resolve, in source order, so an interrupted run
leaves a valid partial file. Re-running the same command **resumes**. IDs
already in the target file are skipped (no re-fetch). To
start over, choose a new output directory. `--cache FILE`
memoizes resolved metadata across *different* outputs.

Open the JSONL with **Playlists > Import playlist...**. Each import creates
a playlist. Only the first occurrence of each nonempty external ID survives
within that import.

```sh
# auto-detected mix: a Takeout dir, a playlist URL, a links file, a loose video
tools/playlist-import/muzaiten-import youtube --out ./converted --cache ./yt-cache.json \
  "./Takeout/YouTube and YouTube Music/playlists" \
  "https://www.youtube.com/playlist?list=PL..." \
  ./links.txt https://youtu.be/dQw4w9WgXcQ
# read a file of individual video links
tools/playlist-import/muzaiten-import youtube --out ./converted --links ./dump.txt --sleep 1.5
# enumerate a playlist (flat metadata, no per-video fetch)
tools/playlist-import/muzaiten-import youtube --out ./converted --flat \
  "https://www.youtube.com/playlist?list=PL..."
# use the chosen account with four workers
tools/playlist-import/muzaiten-import youtube --out ./converted \
  --cookies-from-browser firefox --jobs 4 ./big-takeout-dir
```

## `convert`, usage

Preview discovery without writing output:

```sh
tools/playlist-import/muzaiten-import convert \
  --src ./exports \
  --out ./converted-playlists \
  --dry-run
```

Write the JSONL files to a dedicated output directory:

```sh
tools/playlist-import/muzaiten-import convert \
  --src ./exports \
  --out ./converted-playlists
```

Soundiiz exports commonly use timezone-less `addedDate` values. To preserve
them, declare their source timezone explicitly; otherwise they remain absent:

```sh
tools/playlist-import/muzaiten-import convert \
  --src ./exports \
  --out ./converted-playlists \
  --naive-timezone America/Sao_Paulo
```

The timezone must be an IANA name. Nonexistent local times are omitted; repeated
local times use the earlier UTC offset.

Review the generated files before importing them through the playlist-import
dialog. Re-running against the same output directory overwrites same-named
outputs; use a fresh directory when preserving an earlier conversion matters.
