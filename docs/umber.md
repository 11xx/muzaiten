# Umber desktop client (`muzaiten-umber`)

`muzaiten-umber` is a Qt-free C11 desktop client for Muzaiten built on Umber (Vulkan GPU renderer with fast CPU startup and asynchronous Vulkan handoff), Gishur layout, and SDL3. It drives the headless `muzaiten-runtime` daemon strictly over the versioned IPC v2 socket protocol while sharing the same library, playlists, listening history, extensions, and profile resolution as the Qt desktop (`muzaiten-desktop`) and CLI (`muzaiten`).

Both desktop clients coexist in the same installation and operate on the same XDG profile.

## Build and installation

`muzaiten-umber` is enabled by default in CMake (`-DMUZAITEN_BUILD_UMBER=ON`) and checked at configure time to link zero Qt libraries. Building it requires:

- `gishur`
- `umber` (plus `libumber_studio`, `libumber_inspector`, and `libumber_autopsy` when `-DMUZAITEN_UMBER_DEV_TOOLS=ON`)
- `sdl3`
- `freetype2` and `harfbuzz`
- `libpng`, `libjxl`, and `libjxl_threads`
- Optional: `libsystemd` (`sd-bus` StatusNotifierItem + DBusMenu system tray) and `fontconfig` (CJK fallback font discovery alongside standard Noto Sans CJK paths)

`make install` installs `muzaiten-umber` alongside `muzaiten`, `muzaiten-desktop`, and `muzaiten-runtime`. Configure with `-DMUZAITEN_UMBER_DEV_TOOLS=OFF` for release packaging without Umber Studio, Inspector, or Spatial Pins, or `-DMUZAITEN_BUILD_UMBER=OFF` to omit `muzaiten-umber` entirely.

## Launching and runtime attachment

`muzaiten-umber` resolves profile directories using the exact same six-tier precedence as `muzaiten`:

1. Explicit CLI directory overrides (`--data-dir`, `--state-dir`, `--cache-dir`, `--config-dir`)
2. Environment variables (`MUZAITEN_DATA_DIR`, `MUZAITEN_STATE_DIR`, `MUZAITEN_CACHE_DIR`, `MUZAITEN_CONFIG_DIR`)
3. Combined profile root (`--state-root` or `MUZAITEN_STATE_ROOT`)
4. Development profile (`--dev-state` or `MUZAITEN_DEV_STATE`)
5. `[paths]` entries in `<config>/muzaiten.conf`
6. Standard XDG directories (`$XDG_DATA_HOME/muzaiten`, `$XDG_STATE_HOME/muzaiten`, `$XDG_CACHE_HOME/muzaiten`, `$XDG_CONFIG_HOME/muzaiten`)

From the resolved state directory, `muzaiten-umber` computes the profile's `AF_UNIX` runtime socket (`$XDG_RUNTIME_DIR/muzaiten-<sha1[0..8]>.sock`). When no runtime is listening on that socket (and neither `--no-start-runtime` nor an explicit `--socket` path is set), `muzaiten-umber` automatically spawns a detached sibling `muzaiten-runtime` located next to its own executable (falling back to `PATH`), waits for readiness, and attaches.

### System tray and shutdown lifecycle

When built with `libsystemd` and a StatusNotifierHost is active on the session D-Bus (and `--no-tray` is not passed), `muzaiten-umber` registers an `org.kde.StatusNotifierItem` icon with a `com.canonical.dbusmenu` context menu (Show/Hide, Play/Pause, Next, Previous, Stop, Quit, and Detach UI when attached to a pre-existing runtime; wheel scroll over the icon adjusts volume):

- **Closing the window** hides `muzaiten-umber` to the system tray while playback continues and the hidden client sleeps without redrawing; if no tray host is active or `--no-tray` is set, closing the window performs a clean quit instead.
- **Quitting (`Ctrl+Q`, tray `Quit`, `SIGTERM`/`SIGINT`, or closing without a tray)** saves session state and cleanly shuts down `muzaiten-runtime` (`runtime-shutdown`) if `muzaiten-umber` auto-spawned it (or when explicitly choosing tray `Quit`). Choosing tray `Detach UI` when attached to an externally started runtime exits the UI while leaving that runtime running.

```sh
# Launch against the default profile (auto-spawns muzaiten-runtime if needed)
muzaiten-umber

# Launch against an isolated profile root
muzaiten-umber --state-root /path/to/isolated-profile

# Attach to an explicit runtime socket without spawning a runtime
muzaiten-umber --socket "$XDG_RUNTIME_DIR/muzaiten-12345678.sock" --no-start-runtime

# Launch with the built-in offline fixture (no runtime required)
muzaiten-umber --demo-fixture
```

### CLI flags

| Flag | Purpose |
|------|---------|
| `--socket`, `--runtime-socket <path>` | Connect to an explicit `AF_UNIX` runtime IPC socket |
| `--state-root <dir>` | Combined profile root (same as `MUZAITEN_STATE_ROOT`) |
| `--data-dir`, `--state-dir`, `--cache-dir`, `--config-dir <dir>` | Override an individual profile directory |
| `--dev-state` | Use `<cwd>/dev-state` as the combined profile root |
| `--no-start-runtime` | Do not auto-spawn sibling `muzaiten-runtime` when no socket is listening |
| `--no-tray` | Disable the StatusNotifierItem system tray icon (window close quits directly) |
| `--demo-fixture` | Run offline against the built-in Classic demo dataset |
| `--backend auto\|cpu\|vulkan` | Presentation backend (default: `auto`, fast CPU Frame 0 with async Vulkan handoff) |
| `--wait-vulkan` | In `auto` mode, wait for Vulkan handoff before completing an offscreen capture |
| `--size <WxH>`, `--width <px>`, `--height <px>` | Window or offscreen render dimensions (default: `1280x800`) |
| `--font <path>` | Override the primary sans TrueType font |
| `--preset classic\|queue-focus\|compact` | Select a built-in workspace layout preset (default: `classic`) |
| `--theme light\|dark` | Select a built-in color theme (default: `light`) |
| `--layout <path>` | Load a workspace layout file (`.layout` or `.json`) |
| `--view <name>` | Initial view: `library`, `queue`, `playlists`, `search`, `files`, `history`, `extensions`, or `diagnostics` |
| `--submode <name>` | Initial submode: `explorer`, `panels`, `freeroam`, `library`, `scrobblers`, or `history` |
| `--search-query <text>` | Initial search query text |
| `--open-menu <0..9>` | Open a top menu dropdown by index on startup |
| `--open-popover <name>` | Open a floating popover on startup (`volume`, `heart`, `ext`, or `details`) |
| `--sheet`, `--open-sheet none\|settings\|auth` | Initial modal sheet (default: `none`) |
| `--sheet-demo-state` | Populate deterministic sheet state for offscreen rendering |
| `--capture`, `--offscreen-shot`, `--capture-png <path>` | Render one frame offscreen, save lossless `.jxl` or `.png` by extension, and exit |
| `--dump-umbf <path.umbf>` | Write a self-contained Umber UMBF v4 scene capture and exit |
| `--pins <path.json>` | Load and save node-anchored spatial pin annotations at an explicit path |
| `--open-pin <idx>` | Open a pin card by index on startup |
| `--studio` | Start with the Umber Studio panel open (`F12` toggles at runtime) |
| `--studio-tab element\|theme\|layout\|inspector` | Initial Umber Studio tab |
| `--studio-boxes` | Enable persistent OKLCH Gishur layout boxes (`Ctrl+B` toggles in Studio) |
| `--inspector` | Enable integrated Umber Inspector overlay layers via Studio |
| `--timing` | Print startup and frame timing JSON (`TIMING_JSON`) |
| `--smoke-ipc`, `--smoke-runtime` | Run live IPC v2 handshake, query, mutation, undo, and capture verification |
| `--smoke-sheets`, `--smoke-layout`, `--smoke-pins`, `--smoke-studio` | Run automated self-checks for modal sheets, layout persistence, spatial pins, or Studio |

## Configuration vs. runtime state ownership

`muzaiten-umber` separates user-owned configuration from app-owned runtime state so version-controlled dotfiles and read-only Nix or Stow symlinks stay clean while interactive GUI tweaks still persist across restarts:

- **User-owned configuration (`$XDG_CONFIG_HOME/muzaiten/`):** holds `muzaiten.conf`, `layouts/*.layout` (default `layouts/classic.layout`, plus `.json` layout files), and `skins/*.skin` (default `skins/classic.skin`). Ordinary clicking, splitter dragging, column resizing, tab reordering, and `Ctrl+Scroll` zooming never auto-write files under `$XDG_CONFIG_HOME/muzaiten/`. Muzaiten writes a `.layout` or `.skin` file there only when you explicitly choose `View > Save layout to config...` or `View > Save skin to config...`.
- **App-owned runtime state (`$XDG_STATE_HOME/muzaiten/umber/`):** auto-written in two distinct slices alongside `pins.json`:
  - `session.state`: ephemeral session state (window geometry, active view and submode, scroll offsets, last browsed folder, open album drawer).
  - `workspace.state`: live workspace adjustments (dragged splitter ratios, column widths and order, `Ctrl+Scroll` row and cover density, reordered navigation tabs, column and pane visibility tweaks). Keeping adjustments separate from `session.state` lets `View > Reset layout to base` revert layout tweaks without discarding window or playback session state.
- **Hash-aware precedence:** `workspace.state` stores the content hash of the active `.layout` file it was derived from. While the `.layout` file on disk is unchanged, saved adjustments in `workspace.state` layer cleanly on top. When you hand-edit the `.layout` file on disk and its content hash changes, the edited `.layout` takes precedence immediately and clears stale deltas so manual configuration edits are never silently shadowed.

When automatic recovery checkpoints are enabled, `RecoveryFolder` bundles `config/muzaiten.conf`, `config/layouts/*.layout` and `*.json`, `config/skins/*.skin`, and `state/umber/workspace.state` into a verified companion `ui-config/` snapshot alongside each checkpoint. See [Runtime state and paths](state-and-paths.md#recovery-ui-configuration-snapshots).

## Declarative `.layout` DSL

Workspace composition is orthogonal to visual skins. A `.layout` file under `$XDG_CONFIG_HOME/muzaiten/layouts/` describes what panes, bars, tabs, columns, and density settings make up the workspace without embedding colors or procedural scripts.

`.layout` uses a strictly declarative **2-space-indented tree** grammar:

- `#` starts a line comment; blank lines are ignored.
- Each node begins with a head keyword followed by space-separated `key=value` attributes.
- Child nodes are indented by two spaces beneath their parent.
- There are no braces, closing-parenthesis ladders, or embedded scripting expressions; behavioral extensions live behind `muzaiten-runtime` rather than inside layout files.

Three built-in workspace presets are available via `--preset` or the layout controls:

- `classic` — full menu bar, navigation bar, left artist sidebar, album grid + track table center, and right sidebar (queue, track info, album art), opening on `library`.
- `queue-focus` — full-width queue center with right sidebar (track info and album art, without the compact queue pane), opening on `queue`.
- `compact` — minimal chrome with navigation bar, bottom-docked player bar, and no sidebars, opening on `queue`.

Canonical 2-space `.layout` structure:

```text
# Muzaiten workspace layout
layout version=1 preset=classic theme=light skin=classic default-view=library status-bar=no art-resolution=512
  chrome
    menu-bar visible=yes compact=no
    player-bar dock=top height=62
      cover size=50
      controls prev play next
      track-info
      rating stars=5 half=yes
      preference split=yes
      volume popover
  tabs position=top width=186 visible=yes
    tab queue icon=queue visible=yes row-height=20
    tab library icon=library visible=yes mode=panels
      split horizontal sizes=197,1296,298 mins=180,500,220
        panel artists row-height=18 show-counts=yes group-by=album_artist visible=yes
        split vertical sizes=540,430 mins=140,140
          panel albums art-size=176 sort=year desc=no visible=yes
          panel tracks row-height=20 art-mode=separate art-fit=fit
            columns
              col track width=48 min=36 priority=hide-early visible=yes
              col cover width=36 min=20 priority=normal visible=yes
              col title width=360 min=160 priority=keep absorber=yes art=none visible=yes
              col album width=180 min=80 priority=normal visible=yes
              col artist width=160 min=80 priority=normal visible=yes
              col duration width=70 min=48 priority=hide-early visible=yes
              col year width=58 min=40 priority=hide-early visible=yes
              col date width=96 min=60 priority=hide-early visible=no
              col rating width=96 min=56 priority=hide-early visible=yes
        panel right-sidebar show-track-info=yes show-queue=yes show-art=yes visible=yes queue-row-height=18 split=519,152,286
    tab playlists icon=playlists visible=yes split=269,331 list-row-height=18 row-height=20
    tab search icon=search visible=yes row-pad=16
    tab files icon=files visible=yes mode=library row-height=18
    tab history icon=history visible=yes row-height=18
    tab extensions icon=radio visible=yes grid-cover=152 list-row-height=48
```

Legacy JSON layout files (`*.json`) remain supported when passed to `--layout` or present in `$XDG_CONFIG_HOME/muzaiten/layouts/`.

## Visual `.skin` themes

Look and feel live in `.skin` files under `$XDG_CONFIG_HOME/muzaiten/skins/`, completely separate from `.layout` workspace structure. Built-in themes provide Adwaita-matched `light` and `dark` palettes, toggleable at any time with `Ctrl+Shift+T` or `Settings > Light / Dark theme`.

`.skin` files use a flat Mahaf-style `[section]` format (`[light]`, `[dark]`, `[geometry]`, `[type]`, `[radius]`, `[border]`, `[shadow]`, `[motion]`) with `#` comments and whitespace-separated `key prop val` entries (no `=` and no scripting):

```text
# Muzaiten skin

[dark]
chrome bg #2e2e32
popup bg #343438
surface bg #242424
header bg #2c2c30
row alt #2b2b2b
row selected #2a4468
row playing #233752
seek fill #3584e4
text primary #ebebeb
text secondary #b5b5b5
text muted #808080

[geometry]
menu height 24
player height 62
nav height 32
header height 22
splitter grip 6

[motion]
scroll friction 10.0
scroll stop 0.30
```

## Interaction and desktop controls

`muzaiten-umber` implements the desktop interaction vocabulary of Muzaiten:

- **Top menu bar:** 10 top-level menus (`Library`, `View`, `Queue`, `Playlists`, `Playback`, `Radio`, `History`, `Extensions`, `Settings`, `Help`).
- **Two-column neighbor resizing:** dragging a table column divider (6 px grip; the rightmost visible edge stays locked) trades width strictly between the two adjacent columns (`NeighborColumnResizer` behavior) so resizing one column never squishes unrelated columns across the table.
- **Responsive column hiding:** columns carry priority tiers (`Keep`, `Normal`, `HideEarly`) and drop gracefully in drop order when a viewport narrows, allocating surplus to the absorber column and restoring hidden columns automatically as space returns.
- **Drag-to-reorder:** table column headers and navigation bar tabs can be dragged to reorder.
- **Table artwork presentation:** covers can be displayed in a dedicated `Art` column (`separate`, default), inline within the `Title` column (`inline`), or both (`both`), with four fit modes (`Fit inside cell`, `Fill cell (crop)`, `Fill width`, `Fill height`).
- **Draggable splitters:** sidebar and view splitters drag smoothly while enforcing minimum pane floors (library left/center/right: `180`/`500`/`220 px`; album grid/track table: `140`/`140 px`; right sidebar queue/track info/album art: `60`/`48`/`120 px`; playlists list/items: `180`/`360 px`).
- **Smooth scrolling and overlay scrollbars:** wheel scrolling uses finite-stop velocity smoothing (`192 px` base step, `0.30 s` stop) with immediate 1:1 passthrough for precision touchpads; floating zero-gutter overlay scrollbars rest as a 2 px hairline and expand to a 10 px handle on a 16 px edge hover zone.
- **`Ctrl+Scroll` density zoom:** adjusts per-view row height, padding, or cover size within each surface's bounds:
  - Track table, queue, right-sidebar queue, playlists list/items, and listening history: `18–48 px`
  - Artist sidebar: `18–40 px`
  - File explorers: `16–40 px`
  - Search result row padding: `6–40 px`
  - Album grid cover tiles: `96–260 px`
  - Extension catalogue grid covers (`72–240 px`) and list rows (`18–64 px`)
- **Context menus:** right-clicking tracks, albums, artists, playlists, queue rows, file explorer items, empty view areas, and the player bar opens context-appropriate action menus.

### Keyboard shortcuts

| Key | Action |
|-----|--------|
| `1` | Switch to Queue view |
| `2` | Switch to Library view (press again to toggle Music Explorer) |
| `3` | Switch to Playlists view |
| `4` | Switch to Search view |
| `5` | Switch to Files view (press again to toggle Library Explorer / Free-roam) |
| `6` | Switch to History view |
| `7` | Switch to Extensions view |
| `Space` | Play / Pause |
| `[` / `]` | Previous / Next track |
| `o` | Find current track in Library |
| `r` / `s` | Cycle Repeat / Shuffle modes |
| `/` or `Ctrl+F` | Focus Search input |
| `Ctrl+Z` / `Ctrl+Shift+Z` | Undo / Redo queue edit |
| `Delete` | Remove selected row in Queue |
| `n` | Play selected track next |
| `Up` / `Down` / `PageUp` / `PageDown` | Scroll active view |
| `Ctrl+,` | Open or close Preferences / Layout sheet |
| `Ctrl+Shift+A` | Open or close Extensions / Auth sheet |
| `Ctrl+Shift+T` | Toggle Light / Dark theme |
| `Esc` | Close active popup, menu, or modal sheet |
| `Ctrl+Q` | Clean quit (stops an auto-spawned runtime) |
| `F12` | Toggle Umber Studio panel (when built with `MUZAITEN_UMBER_DEV_TOOLS=ON`) |
| `F9` | Toggle Spatial Pins visibility and arming (when built with `MUZAITEN_UMBER_DEV_TOOLS=ON`) |
| `Ctrl+B` | Toggle persistent OKLCH Gishur layout boxes (when Studio is open) |

## Umber Studio, Inspector, and Spatial Pins

When built with `-DMUZAITEN_UMBER_DEV_TOOLS=ON` (the default for local development builds; set `OFF` for release packaging), `muzaiten-umber` links `libumber_studio`, `libumber_inspector`, and `libumber_autopsy` directly so live layout inspection, theme tweaking, and visual bug reporting work inside the running client:

- **Umber Studio (`F12` or `--studio`):** opens a docked, floating, or popped-out OS Studio window with four tabs (`Element`, `Theme`, `Layout`, `Inspector`, selectable via `--studio-tab`). Studio supports picking any Gishur element with breadcrumb trails, live color overrides with undo/compare, layout toggles, frame-size presets (`Full`, `1440x900`, `1280x800`, `1024x640`, `412x892`), and on-demand UMBF captures written to `$XDG_CACHE_HOME/muzaiten/umber/studio-capture-NNN.umbf`.
- **Layout boxes (`Ctrl+B` or `--studio-boxes`):** renders persistent OKLCH color-coded Gishur layout boxes over the live workspace.
- **Umber Inspector (`--inspector` or Studio's `Inspector` tab):** overlays draw boxes, lenses, GPU/CPU heatmaps, frame totals, and event counters over the rendered frame.
- **Spatial Pins (`F9`):** toggles pin visibility and arms node-anchored pin mode (pressing `F9` again hides all pin overlays and disarms). Clicking any element drops a pin anchored to its Gishur node and opens an inline wrapped note card (`Enter` saves, `Shift+Enter` inserts a newline, `Ctrl+V` pastes clipboard text, `Esc` closes) that captures keyboard and pointer input while open. Pins are saved to `$XDG_STATE_HOME/muzaiten/umber/pins.json` (or `--pins <path.json>`), and each pin captures a clean pre-overlay lossless image (`pin-NN.jxl`) paired with a self-contained UMBF archive (`pin-NN.umbf`) in the same directory.

## Lossless JXL and PNG capture

Offscreen screenshot capture (`--capture`, `--offscreen-shot`, or `--capture-png`) dispatches encoding from the output file extension:

- **`.jxl`** — mathematically lossless JPEG XL via `libjxl` (`uses_original_profile`, lossless frame flag, distance `0.0`, effort `5`, threaded via `libjxl_threads`). Spatial pins default to `.jxl` (`pin-NN.jxl`) for compact, bit-exact captures.
- **`.png`** — lossless 8-bit RGBA PNG via `libpng`, useful for direct viewing in browsers and standard image viewers.

Pass `--dump-umbf <path.umbf>` alongside or instead of an image path to export a self-contained Umber UMBF v4 scene archive (commands, layout geometry, font metrics, and embedded images). In `auto` backend mode, add `--wait-vulkan` to wait for asynchronous Vulkan initialization to complete before capturing the final frame.

```sh
# Capture a lossless JPEG XL frame of the Library view
muzaiten-umber --view library --capture library.jxl

# Capture a PNG frame after Vulkan handoff plus a UMBF v4 scene dump
muzaiten-umber --view queue --wait-vulkan --capture queue.png --dump-umbf queue.umbf
```

## `muzaiten-runtime` IPC v2

`muzaiten-umber` communicates with `muzaiten-runtime` over newline-delimited JSON messages on the profile's `AF_UNIX` socket using protocol version `2` (with 2 MiB outbound/reply buffer caps). `muzaiten-runtime` links the headless native-codec `muzaiten_artwork` library (`libpng`, `libjpeg-turbo`, built-in BMP, and optional `libwebp`, `libjxl`, `libtiff-4`, `giflib`) and hosts `LibraryReader`, a resident `SearchWorker`, and `ArtworkCache` directly on the runtime side with no `Qt6::Gui` or `Qt6::Widgets` dependency.

On handshake, `hello` and `runtime-info` advertise `protocol_version: 2` and `v2_capabilities`:

`library`, `search`, `artwork`, `playlists`, `files`, `history`, `scrobble`, `ratings`, `extensions-catalogue`, `radio`, `timebase`.

Clients subscribe to push deltas across 11 domains via `subscribe`:

`queue`, `playback`, `milestones`, `prompts`, `library`, `search`, `artwork`, `playlists`, `scrobble`, `extensions`, `radio`.

### Protocol highlights

- **60 fps playback timebase:** `status` and `playback` deltas carry a monotonic `timebase` snapshot (`PlayerCore` anchor position, timestamp, and playback rate), letting clients interpolate the seek timeline at 60 fps without polling.
- **Viewport-sliced queue and sparse track payloads:** `queue` and `queue-slice` support `offset`, `limit`, and `around_current`, while `trackToJson` includes `duration_ms`, top-level `occurrence_id`, audio format fields, ratings, flags, artwork keys, and extension metadata sparsely.
- **Resident library search:** `search-query` runs against the runtime's resident search index (supporting libraries of 98k+ tracks) and returns paged hits, UTF-8 byte highlight spans (`title`, `artist`, `album`, `path`), narrowing-cache state, and `timing_us` telemetry.
- **Local and remote-ready artwork resolution:** `artwork-resolve` accepts `delivery` of `path` (default for local clients: atomically materializes content-addressed PNG files in `$XDG_CACHE_HOME/muzaiten/artwork-files/` with `0700` permissions), `base64` (returns `bytes_b64` inline for remote transport without shared storage), or `auto`.

### IPC v2 command families

| Domain | Commands |
|--------|----------|
| Library | `library-artists`, `library-albums`, `library-tracks`, `library-track-details`, `library-roots-list`, `library-scan-start`, `library-scan-status`, `library-scan-cancel` |
| Search | `search-query`, `search`, `search-status`, `search-rebuild` |
| Artwork | `artwork-resolve`, `artwork-cache-status`, `artwork-cache-set-budget` |
| Queue & transport extras | `queue-play-next`, `queue-deduplicate`, `queue-collapse-play-next`, `queue-set-autoplay`, `queue-set-live-mirror`, `stop-after-set`, `shuffle-percent` (alongside v1 transport, `queue`, `queue-slice`, `repeat`, `shuffle`, `undo`/`redo`) |
| Playlists & queue snapshots | `playlists-list`, `playlist-tracks`, `playlist-create`, `playlist-rename`, `playlist-delete`, `playlist-add-items`, `playlist-remove-items`, `playlist-reorder-items`, `playlist-play`, `playlist-enqueue`, `queue-snapshots-list`, `queue-snapshot-tracks`, `queue-snapshot-restore`, `queue-snapshot-save-as`, `queue-snapshots-remove` |
| Files | `files-roots`, `files-list`, `files-import-directory` |
| History & scrobblers | `history-list`, `history-stats`, `scrobblers-status`, `scrobblers-set-offline` |
| Ratings & track flags | `rate-album`, `track-flags-get`, `track-flags-set` (alongside `rate` and track preferences) |
| Extensions catalogue | `extension-catalogue-open`, `extension-catalogue-browse`, `extension-catalogue-search`, `extension-catalogue-detail`, `extension-catalogue-close`, `extension-catalogue-action`, `extension-catalogue-direct-action`, `extension-accounts-list`, `extension-account-switch` |
| Radio | `radio-status`, `radio-toggle`, `radio-refresh`, `radio-config-set` |

See [CLI reference](cli.md) for managing `muzaiten-runtime` from the command line (`muzaiten runtime start|status|stop`) and [Runtime state and paths](state-and-paths.md) for the complete directory layout.
