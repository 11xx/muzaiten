# Runtime state and paths

By default, muzaiten uses XDG paths:

- data: `$XDG_DATA_HOME/muzaiten` or `~/.local/share/muzaiten`
- state: `$XDG_STATE_HOME/muzaiten` or `~/.local/state/muzaiten`
- cache: `$XDG_CACHE_HOME/muzaiten` or `~/.cache/muzaiten`
- config: `$XDG_CONFIG_HOME/muzaiten` or `~/.config/muzaiten`

The data directory holds the library (`library.sqlite`), playlists
(`playlists.sqlite`), listening history (`history.sqlite`), and audio-analysis
results (`features.sqlite`). State holds UI and queue state (`state.sqlite`);
cache holds artwork and the search index. The restored free-roam
file-explorer directory must be a nonempty, existing, readable directory. If
that saved directory is no longer browsable, Muzaiten immediately repairs only
that setting to the cleaned home directory, or to the filesystem root when the
home directory is not browsable, while preserving the other window settings.

Stop after conditions are process-local. They are never persisted and are not
restored after restart.

The [Core catalogue store](core-store.md) is available to internal callers
under an isolated profile. Its schema and generation paths are separate
from the runtime files above.

## Extensions

Extension manifests (`*.extension.json`) are discovered in the data directory's
`extensions/` folder and each `$XDG_DATA_DIRS/muzaiten/extensions` folder.
`MUZAITEN_EXTENSIONS_PATH` adds colon-separated discovery directories.
An isolated state root or dev profile scans only its own `data/extensions/`
and explicitly supplied extension paths, excluding host discovery directories.

Each helper receives its own data directory under `extensions-data/<id>/`,
state directory under `extensions/<id>/`, and cache directory under
`extensions/<id>/` in the corresponding XDG roots. The host's reporting
store is `extensions.sqlite` in the state directory. It holds pending playback
facts, session recovery checkpoints, private connection associations and durable
work snapshots. Removing a helper preserves these records. The host stores a
digest of the helper's opaque account reference and keeps the operational
connection ID local to the installation. The optional passphrase vault is
`extension-credentials/vault` in the state directory. It uses a private
directory and file, separate from SQLite and portable exports. Its
authenticated profile association resolves directory aliases, so moving or
cloning a profile to a different location requires fresh credentials.
Host-persisted extension preferences live in per-extension atomic JSON files
under `extension-settings/<id>.json` in the state directory, isolated from
`state.sqlite`, helper state directories, credentials, and portable exports.

Native scrobbler sessions use this profile’s keyring, vault or process memory.
The library’s `scrobbler_session_routes` table records the selected backend
and slot identity for each destination. The table contains routing metadata.
A retained legacy row has authority only while the destination has never
been moved or disconnected. Last.fm application credentials and the active
listen threshold policy (`scrobble.threshold` in `app_settings`, storing
`scrobble_percent` and `scrobble_min_secs` atomically) have their own local
settings. Portable MZT, MHM and MLB files carry no scrobbler sessions,
threshold settings or storage routes.

An explicitly selected isolated generation stores listening history in
`data/generations/<gen>/history.sqlite`. Its upload backlog and backfill
progress live in `state/scrobble-delivery.sqlite`, a private WAL database.
Each delivery refers to a generation, portable listen ID and permanent
destination. The submission snapshot includes track metadata and identifiers.
Destinations enabled when a native listen is recorded receive obligations.
Imports and count baselines are observations. A staged delivery becomes
eligible once the native listen is durable. The runtime resolves staged
deliveries against History on startup. Portable exports omit the delivery
database.

Saved queue items use stable `muzaiten-ext:` media identities. Resolved
stream URLs and their expiry are transient and are resolved again for a
saved item. See [Extensions](extensions.md).

## Artwork cache

The runtime stores a disposable index in `artwork-v2.sqlite` and rendered
covers under `artwork-v2/` in the cache directory. A track identifies
the subject. A provider reference locates a picture. A digest identifies the
exact bytes received. Different sources can share pixel storage while
preserving separate evidence about ownership.

A local album can use a cover beside the audio files or a picture embedded
in the track. The runtime checks for changes when resolving a local source.
Service covers can appear before playback and remain available on a repeat
visit. A public image can be reused across accounts. An account-specific
binding stays with its owner. A temporary service thumbnail can fill the
space until a confirmed image arrives.

The runtime keeps a bounded set of original service images in memory for
measurement. After a restart or eviction, opening a live catalogue view
can request an original again if a linked recording lacks measurements.
The cached cover remains available during the check. Only bytes matching
the displayed image qualify. A changed image needs its own observation.
Export uses the evidence already held for the selected revision and
cannot initiate a download.

Views request 64, 128, 256 or 512 pixels. Now Playing can also request
1024 pixels. The cache stores opaque covers as JPEG and covers with
transparency as PNG. Smaller sizes can be generated during the same decode.
The original image in the library remains untouched.

### Budget and retention

`View > Artwork cache...` controls a common disk budget for local and
service renditions. `Use Auto` takes the album count, display size,
recently used service covers, Now Playing and available space into account.
A fixed budget starts at 64 MiB and is recorded as
`artwork.cacheBudgetBytes` in `state.sqlite`. The index, SQLite journal,
extension caches and graphics memory have separate costs.

The runtime evicts least recently used renditions under pressure. A view
can continue showing a cover it already holds. A later visit can regenerate
missing sizes from the source. Clearing the cache invalidates displayed
renditions and requests fresh covers for visible rows. Supported extensions
receive a cleanup request for their image files. Idle helpers receive it
when they next start. Clearing keeps saved playlists, valid provider
locators and durable artwork measurements.

### Runtime memory reclamation

Clean file-backed projections (`catalogue-<generation>.idx`,
`source-index-*.idx`) stay memory-mapped across idle periods so library browse
and search remain fast while the OS can reclaim clean pages under pressure.
After library, search, scan, or artwork activity settles, `muzaiten-runtime`
runs a single-shot idle pass (default 30 s, overridable via
`MZT_RUNTIME_IDLE_TRIM_MS` for tests) that releases non-default heap browse
indexes, shrinks SQLite page caches across reader, coordinator, search, and
artwork-signing threads, clears transient search narrowing vectors, and returns
unused allocator pages to the OS before disarming so idle runtimes run no
repeating timer. With mimalloc 3, the allocator defaults transparent huge
pages off and uses a 64 KiB minimum purge unit unless overridden by
`MIMALLOC_*` environment variables, preventing sparse long-lived allocations
from pinning 2 MiB anonymous pages.

## Queue state

The saved queue is restored once at process startup, before IPC and desktop
media controls accept commands. Closing the window to the tray keeps the live
queue, its source, the current index, and shuffle and radio state. Queue saves
continue while the window is closed, and reopening displays that live session.
A saved DSD start that needs device takeover waits for the first window's
approval without advancing the queue. Its saved pause state and position are
used if the takeover is accepted.

The queue survives a restart through two keys in `state.sqlite`. `queue.state`
holds the tracks and the queue's identity (its id, source kind, source
playlist, and name) and is rewritten only when one of those changes.
`queue.cursor` holds the current index and the play-next boundary, tagged with
the id of the queue they belong to, and is written on every save, so stepping
through a long queue costs a few bytes per track change. On load, a cursor
whose id matches the saved queue wins; otherwise the cursor fields that
`queue.state` may carry are used, and the index is clamped to the saved track
count either way. Saved and automatic queue snapshots live under
`queue.snapshots`.

## Umber client paths

The Qt-free [`muzaiten-umber`](umber.md) desktop client keeps user-owned
configuration separate from app-owned runtime state and disposable caches:

- `$XDG_CONFIG_HOME/muzaiten/layouts/` — user-owned declarative `.layout`
  workspace files (and `.json` layout files).
- `$XDG_CONFIG_HOME/muzaiten/skins/` — user-owned `.skin` visual theme files.
- `$XDG_CONFIG_HOME/muzaiten/keybindings.dsl`: declarative per-scope keybinding
  profiles, overrides, and optional explicit Library `focus-order` (`[navigation]`,
  `[queue]`, `[library]`, `[explorer]`), seeded once on first live startup from the
  read-only `ui-legacy-settings-export` IPC snapshot of `state.sqlite` when
  absent. `focus-order` is written only when explicitly configured (or migrated
  from `mainPanel.focusOrder`). When omitted (or set to `focus-order auto`),
  Library panel traversal follows `layout.panel_order` from the active `.layout`
  or `workspace.state`. Under `--state-dir` isolated profiles it is stored at
  `<state_dir>/umber/keybindings.dsl`. The `--demo-fixture` option never writes to disk.
- `$XDG_STATE_HOME/muzaiten/umber/` — app-owned runtime state split into
  `session.state` (window geometry, whether Close has explained the tray,
  active view, selections, sorting, folded
  sections, scroll offsets, and the last Files folders inside and outside the
  library), `files.state` (pinned, recent and expanded Files folders),
  `workspace.state` (live splitter, column, density, and tab adjustments tagged
  with the active `.layout` file's content hash), and
  `pins.json` (default `F9` spatial pin annotations).
- `$XDG_CACHE_HOME/muzaiten/umber/` — disposable caches and Studio captures,
  including `vk-cache/` (Vulkan pipeline cache) and `studio-capture-NNN.umbf`
  archives.

Files under `$XDG_CONFIG_HOME/muzaiten/` are never auto-written by ordinary
clicking, splitter dragging, column resizing, or `Ctrl+Scroll` zooming, keeping
them safe for dotfiles repositories and read-only Nix or Stow symlinks. When a
`.layout` file is edited on disk, its content hash changes and the edited file
immediately takes precedence over stale deltas in `workspace.state`. The
workspace also owns Library and Files view modes. Umber atomically saves session
changes after a short idle period and on hide or quit. An explicit `--size`,
`--width`, or `--height` uses the command-line window geometry for that launch.

## Overrides

CLI flags:

```sh
muzaiten --state-root /tmp/muzaiten-state    # everything under one root
muzaiten --data-dir /path/to/data
muzaiten --state-dir /path/to/state
muzaiten --cache-dir /path/to/cache
muzaiten --config-dir /path/to/config
muzaiten --dev-state                         # isolated ./dev-state profile
```

Environment equivalents:

```sh
MUZAITEN_STATE_ROOT=/tmp/muzaiten-state muzaiten gui
MUZAITEN_DEV_STATE=1 muzaiten gui
MUZAITEN_DATA_DIR=... MUZAITEN_STATE_DIR=... MUZAITEN_CACHE_DIR=... MUZAITEN_CONFIG_DIR=... muzaiten gui
```

`muzaiten` and `muzaiten features` resolve the same `MUZAITEN_*`
environment, so client and analysis commands target the matching instance.
Explicit analyzer automation can additionally pass `--library`, `--features`,
and `--state` paths.

### Store generation

Each process selects its profile once. Runtime workers open their own
connections using that selection. Before adoption, ordinary startup uses the legacy SQLite stores. Confirming the
legacy bridge selects Core and History for ordinary desktop and CLI launches.
Explicit `MUZAITEN_STORE_GENERATION=legacy` addresses the retained legacy stores.

A separate test installation uses an explicit combined root from
`MUZAITEN_STATE_ROOT`, `--state-root` or the dev-state shortcut. The root must
be separate from the ordinary XDG and config-defined profile. Category
overrides, explicit analyzer store paths, database files, sidecars, and client
subdirectories (`config/layouts`, `config/skins`, `state/umber`,
`state/umber/workspace.state`, `cache/artwork-files`, and `cache/umber`) must
resolve inside the isolated root, including through existing symlinks.
A selected `localgen_…` must name an existing Core and History pair. Setting
`MUZAITEN_STORE_GENERATION=selected` resolves the private canonical CBOR
pointer `data/generations/selected.cbor` inside the isolated root to its
activated `localgen_…` pair. Selection refuses unverifiable paths, symlinked
pointers or unavailable generations before opening the pair or starting runtime
workers. On the ordinary installation a confirmed selection lives at
`<data>/generations/selected.cbor`. Rollback makes the legacy stores active
for the next launch and retains the adopted generation.

`features.sqlite` remains in the profile's data directory when a Core and
History pair is selected. The selected reader admits analysis only for files
whose current placement and source evidence agree. See
[Selected library source evidence](features-schema.md#selected-library-source-evidence).

Portable admission operates within the selected pair. Core schema 17 adds
import receipts, original order meanings and inspectable order proposals to
Core schema 16. History schema 6 adds an indexed listening timeline to schema 5. The strict reader verifies the
complete artifact or bundle chain in private staging. An import publishes
its scoped facts and receipt atomically. A paired publication uses a SQLite
rollback super-journal and restores the regular WAL mode before the writer
queues continue. A pinned read can defer publication. Ordinary imports
carry foreign assertions with their original trust scope and keep recovery
configuration inert.

The runtime stores the selected installation’s recovery choice in
`state/recovery-<installation>.json` under the isolated profile. The file
holds the explicit opt-out or the canonical path of the private
**Muzaiten Recovery** directory, its marker identity, and the last reported
verified cut. The recovery directory is outside application data, cache, state
and configuration. Its private marker lets the app distinguish the chosen
directory from an empty directory left at a disconnected mount point. The
directory and its marker must be accessible before any write.
This choice belongs to the local installation and is outside portable
exports and checkpoint payloads. A newly restored generation has its own
choice.

#### Recovery UI configuration snapshots

Alongside each verified recovery checkpoint in the private **Muzaiten
Recovery** directory, `RecoveryFolder` publishes a companion `ui-config/`
snapshot containing a `manifest.json` (`muzaiten-ui-config-snapshot/1`,
recording each entry's relative path, byte size, and SHA-256 digest) and
private (`0700` directories, `0600` files) atomic copies of:

- `config/muzaiten.conf`
- `config/layouts/*.layout` and `config/layouts/*.json`
- `config/skins/*.skin`
- `state/umber/workspace.state`

Snapshots are bounded to 128 files and 1 MiB per file, exclude ephemeral
session state (`session.state`) and disposable caches, and refuse symbolic
links, hardlinks, and traversal components. Restoring a companion snapshot
validates the manifest schema, allowed relative paths, private permissions,
file sizes, and SHA-256 checksums for every entry and pre-checks all target
paths before atomically publishing any restored file.

Semantic policy lives in `state.sqlite` under
`analysis.semantic.enabled` (default `false`),
`analysis.semantic.providerPath` (default automatic), and
`analysis.semantic.device` (default `auto`). Model weights live under the XDG
cache at `muzaiten/models/`, never in the data or state databases.

## Config file

On first run, muzaiten writes a commented template at
`$XDG_CONFIG_HOME/muzaiten/muzaiten.conf`. It can set `paths.data`,
`paths.state`, and `paths.cache`. CLI flags and environment variables take
precedence over the config file.

## Diagnostics

The CLI handles `muzaiten gui --check-storage` directly. It prints a `muzaiten-storage-health/1` JSON
report and exits without starting services or creating database files. It honors the same
path overrides and can create their parent directories. Exit 0 means preflight
passed (`ready` or `degraded` for optional-store warnings). Exit 2 indicates
a required failure, including a refused generation selection. The check verifies access, schema versions and the
required tables and columns. Close other SQLite users before running it. Use
`muzaiten legacy-bridge inspect` when you need to inspect a closed legacy
source before upgrading.

Library, playlists, UI/queue state and listening history are required for normal
startup. Errors identify the store, resolved path and cause. For an offline
report, run the storage check with the same profile options. The `selection`
phase identifies a store-generation refusal. For a closed profile, see
[legacy inspection](cli.md#inspect-a-legacy-library) and
[checkpoint discovery](cli.md#private-recovery-checkpoints).
Quitting while the selected stores are opening preserves the saved queue,
playback position and
pending extension reports for the next launch. Playback saves preserve the
record and its timestamp when the queue index, track, position and transport
state match the saved values.

Migrations commit atomically per store; a failed migration rolls back its logical
changes. No store is reset, replaced or redirected automatically. Newer required
schemas are rejected. Artwork cache and analysis-feature failures produce
warnings and allow degraded operation; an unavailable artwork cache is bypassed.

```sh
muzaiten gui --verbose
MUZAITEN_VERBOSE=1 muzaiten gui
```

## Now Playing designs

The [fullscreen player](umber.md#fullscreen-now-playing) keeps its files
under `now-playing/` in the configuration directory.

| Relative path | Contents |
| --- | --- |
| `selected` | Last selected built-in or imported design ID |
| `<id>.ush` | Editable working source, including comments |
| `packages/<id>.ushpack` | Installed source package used for the original values |
| `exports/<id>.ushpack` | Exported variant with a distinct ID |

The built-in documents live in the desktop executable. When there is no
working source for Glasswave or Sleeve, a valid `<id>.material` supplies
its initial settings. The player preserves the legacy file. A changed
or unreadable working copy is protected against accidental replacement.

Fullscreen notes live beside Classic's pin file. The default names are
`pins-<style>.json` and `pins-<style>-<design-id>.json`. A note's
`shot_umbf` field identifies the capture. Its siblings can include
`.jxl`, `.ush`, `.replay.json` and `.replay` files. These may contain
personal artwork, visible track details and playback information.
