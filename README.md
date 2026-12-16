# muzaiten

A native Linux music player for people with a local library and opinions
about it. Fast script-agnostic search, careful queue-first playback, and a
**fully offline recommendation engine** that learns your taste without
sending a byte anywhere.

Umber and SDL3 power the desktop. The C++26 runtime uses Qt 6, SQLite,
TagLib and GStreamer. In active
development — see [CHANGELOG.md](CHANGELOG.md) for the detailed record.

Press **F11** for [fullscreen Now Playing](docs/umber.md#fullscreen-now-playing).
Use **F10** to choose Glasswave, Sleeve, Groove, Aurora or an imported
design. **V** cycles through the collection. **Esc** returns to Classic.

## Historical screenshots

These images show the Qt Widgets test interface. For the V2 desktop, see the
[Umber guide](docs/umber.md) or try `muzaiten-umber --demo-fixture`.

<table>
  <tr>
    <td align="center" width="50%">
      <picture>
        <source media="(prefers-color-scheme: dark)" srcset="demo-screens/KvGnomeDark/05-file-explorer-library.png">
        <source media="(prefers-color-scheme: light)" srcset="demo-screens/KvGnome/05-file-explorer-library.png">
        <img alt="Library file explorer" src="demo-screens/KvGnome/05-file-explorer-library.png" width="380">
      </picture>
      <br><sub><b>File explorer</b> — browse library folders, search metadata, queue tracks</sub>
    </td>
    <td align="center" width="50%">
      <picture>
        <source media="(prefers-color-scheme: dark)" srcset="demo-screens/KvGnomeDark/02-search.png">
        <source media="(prefers-color-scheme: light)" srcset="demo-screens/KvGnome/02-search.png">
        <img alt="Search demo" src="demo-screens/KvGnome/02-search.png" width="380">
      </picture>
      <br><sub><b>Search</b> — fzf-style, any script by romanization, live results</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <picture>
        <source media="(prefers-color-scheme: dark)" srcset="demo-screens/KvGnomeDark/03-queue.png">
        <source media="(prefers-color-scheme: light)" srcset="demo-screens/KvGnome/03-queue.png">
        <img alt="Playback queue" src="demo-screens/KvGnome/03-queue.png" width="380">
      </picture>
      <br><sub><b>Queue</b> — reorderable, play-next priority, missing-track marks</sub>
    </td>
    <td align="center" width="50%">
      <picture>
        <source media="(prefers-color-scheme: dark)" srcset="demo-screens/KvGnomeDark/04-playlists.png">
        <source media="(prefers-color-scheme: light)" srcset="demo-screens/KvGnome/04-playlists.png">
        <img alt="Playlists" src="demo-screens/KvGnome/04-playlists.png" width="380">
      </picture>
      <br><sub><b>Playlists</b> — import &amp; match, drag-drop batch import</sub>
    </td>
  </tr>
  <tr>
    <td align="center" colspan="2">
      <picture>
        <source media="(prefers-color-scheme: dark)" srcset="demo-screens/KvGnomeDark/01-library.png">
        <source media="(prefers-color-scheme: light)" srcset="demo-screens/KvGnome/01-library.png">
        <img alt="Library browser" src="demo-screens/KvGnome/01-library.png" width="760">
      </picture>
      <br><sub><b>Library</b> — artist sidebar, album grid, track table</sub>
    </td>
  </tr>
</table>

## What it does

**Search that ignores encoding.** Queries match by sound/shape across
scripts, under each script's common romanizations: `cafe` finds `Café`,
`sanshin no hana` finds `三線の花`, `ak dan chil` finds `악단광칠`, `sawasdee`
finds `สวัสดี`. fzf-style in-app, and from the terminal via
`muzaiten search` (with an actual fzf picker). Field filters, quality
filters, configurable ranking. → [docs/search.md](docs/search.md)

**Radio, entirely yours.** Start Radio from any track or artist, taste-aware
Radio shuffle, Rediscovery and Deep-cuts mixes — scored from your genres,
eras, ratings, and listening history, and every pick can explain itself.
Analyze your library's audio (one menu action) and picks also follow tempo,
energy, and how tracks actually *sound* (CLAP embeddings), with duplicate
copies resolved to the best quality. Tune the weights, curate genres, or
let it learn from your skips — suggestions only, never behind your back.
→ [docs/radio.md](docs/radio.md)

**A queue you can trust.** Play-next priority, saved/restorable queues,
playlist-linked mode with both-ways edits, and missing files marked instead
of silently dropped. Playlists import from pasted tracklists, m3u/csv/jsonl,
or YouTube playlists via `yt-dlp`, resolving against your library with live
match preview and triage. → [docs/playlists.md](docs/playlists.md)

**And the rest:** two file explorers with Vim/Dired key profiles
([docs/controls.md](docs/controls.md)) · ratings with MusicBee-compatible
tag sync · scrobbling to Last.fm, ListenBrainz, and any number of
ListenBrainz-compatible servers, with full history backfill ·
MPD metadata import · bit-perfect DSD (`.dsf`) to direct ALSA devices ·
persistent UI state throughout.

**Your library is safe.** muzaiten never moves, renames, deletes, or writes
artwork into your music. Setting a local track's rating queues a narrow,
verified background write to its rating tag. The write and retry behavior is in
[docs/data-safety.md](docs/data-safety.md).

## Install

Arch Linux (AUR): `muzaiten-bin` (prebuilt, bundled Last.fm key) or
`muzaiten-git` (builds latest, bring your own key).

From source — user-space by default, no root needed:

```sh
make build CMAKE_BUILD_TYPE=Release
make install                       # -> ~/.local
sudo make install PREFIX=/usr      # system-wide instead
make uninstall                     # reverse it (mirrors the PREFIX used)
```

The installation includes the `muzaiten` launcher and CLI, the `muzaiten-umber`
desktop, the headless `muzaiten-runtime` and the `muzaiten-import` playlist
tool, plus a desktop entry and icon. Umber is the only desktop in V2.
Audio analysis is available through `muzaiten features`. Packaging details
and the Last.fm credential model:
[docs/distribution.md](docs/distribution.md).

Semantic/audio-similarity analysis is disabled by default and separately
installed: `muzaiten-features-clap` from the AUR, or the published Python
tool on any distribution. The app never runs a package manager or downloads
a model without consent:

```sh
uv tool install 'muzaiten-features-clap[model]'
```

Setup, model provenance, CPU/CUDA choices, and refresh behavior:
[docs/semantic-analysis.md](docs/semantic-analysis.md).

## Build

Building requires CMake 4.x, Ninja, Python 3, C11 and C++26 compilers,
Qt 6.11+ (Concurrent, Core, DBus, Network, Sql), TagLib 2.x,
Chromaprint, GStreamer 1.x (audio + pbutils), libsecret, libsodium, zstd,
libpng, libjpeg-turbo, SQLite, GLib and FFmpeg development libraries.
Optional native artwork decoders include `libwebp`, `libtiff-4` and `giflib`.
Optional for DSD: `gst-plugins-bad` + `gst-libav`.
Optional: `libpipewire-0.3`, so the native PipeWire transport can follow mixer
moves (without it, Auto uses the PulseAudio transport).
The CLI and runtime use Qt libraries. Only isolated historical tests use
Qt Widgets. See [verification](docs/verification.md) for test coverage.
For the Umber client, `gishur`, `umber`, and `umber-shell`
are vendored under `third_party/` and require system `vulkan-headers`, `sdl3`,
`freetype2`, `harfbuzz`, `libjxl`, and `libjxl_threads` (optional `fontconfig`
and `libsystemd`) — see [docs/umber.md](docs/umber.md).

```sh
make build        # configure + compile (wraps CMake/Ninja)
make test         # prepare and run the landing witnesses
make test-all     # build and run the full CTest inventory
make dev          # build + run against an isolated ./dev-state profile
```

[Copy-on-write worktree builds](docs/verification.md#seeding-worktree-builds) · [Verification commands and coverage](docs/verification.md)

Plain CMake works too: `cmake -S . -B build -G Ninja && cmake --build build`.
After a compiler, Qt, or packaged dependency upgrade, `make build` recompiles
the build directory from scratch on its own; driving CMake directly needs
`cmake --build build --clean-first` instead, since a package manager can
install new headers that are older than the objects built from the previous
ones, and a build tool comparing timestamps sees nothing to redo.

## Quick orientation

Run `muzaiten gui` or start `muzaiten` in a graphical session. The launcher
also accepts `muzaiten gui --ui umber`. See the [launcher rules](docs/cli.md#select-the-desktop-frontend)
for older profiles and explicit Qt requests.

Press `1` for Queue, `2` for Library, `3` for Playlists, `4` for Search,
`5` for Files, `6` for History or `7` for Extensions. Press `2` again for
Music Explorer. Use `o` to find the playing track. **Settings > Keybindings...**
shows your shortcuts and lets you change them. See the
[shortcut table](docs/umber.md#keyboard-shortcuts).

`muzaiten` drives a running instance (transport, queue, rating) and
works standalone for search, radio tuning, audio-analysis inspection, and
scrobble backfill. Full reference: [docs/cli.md](docs/cli.md).

## Documentation

| Doc | Covers |
|-----|--------|
| [docs/search.md](docs/search.md) | Search view, query syntax, ranking, CLI search |
| [docs/radio.md](docs/radio.md) | The recommendation engine: sessions, tuning, curation, audio analysis |
| [docs/playlists.md](docs/playlists.md) | Playlist view, importing, queue linking |
| [docs/controls.md](docs/controls.md) | Keys, context menus, explorer profiles |
| [docs/umber.md](docs/umber.md) | Qt-free `muzaiten-umber` client, `.layout`/`.skin` customization, Studio/Pins, IPC v2 |
| [docs/cli.md](docs/cli.md) | `muzaiten` reference and related binaries |
| [docs/state-and-paths.md](docs/state-and-paths.md) | XDG paths, overrides, config vs. state ownership, recovery snapshots |
| [docs/data-safety.md](docs/data-safety.md) | The library-safety contract |
| [docs/features-schema.md](docs/features-schema.md) | `features.sqlite` layout (analysis data) |
| [docs/semantic-analysis.md](docs/semantic-analysis.md) | Optional CLAP provider, model consent, provenance |
| [docs/extensions.md](docs/extensions.md) | Optional helper programs, catalogue browsing, media sources and playback reporting |
| [docs/async-core.md](docs/async-core.md) | Runtime ownership, asynchronous commands and storage workers |
| [docs/distribution.md](docs/distribution.md) | Packaging, releases, credential model |
| [docs/demo-screens.md](docs/demo-screens.md) | Umber capture guide and historical screenshots |

## Notes

- App ID is `org.11xx.muzaiten` when a matching desktop entry is installed;
  development launches without one skip portal app-ID registration.
- Distribution builds may embed default Last.fm credentials at configure time
  via the `MUZAITEN_LASTFM_API_KEY` and `MUZAITEN_LASTFM_SHARED_SECRET`
  environment variables (or a local `.env` with `make` / `build-release.sh`);
  they are kept out of `CMakeCache.txt`, XOR-obfuscated in the binary, never in
  source, and users can always supply their own — see
  [docs/distribution.md](docs/distribution.md).
