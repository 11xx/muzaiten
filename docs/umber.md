# Umber desktop client (`muzaiten-umber`)

`muzaiten-umber` is the V2 desktop. It uses C11, Umber, Gishur and SDL3,
with Vulkan presentation and CPU rendering support. It talks to the headless
`muzaiten-runtime` over IPC v2. The CLI uses the same profile and runtime.

## Build and installation

The desktop builds as part of Muzaiten and links no Qt libraries. The source
tree pins Gishur, Umber, Umber Shell and [Ushpar](../third_party/ushpar/SOURCE)
under `third_party/`. Each component has a `SOURCE` record and a
`SHA256SUMS` manifest. Ushpar includes the player documents, source
compiler, compiled scene tables, Vulkan shaders, CPU painter and Sleeve
V2 artwork generator. A normal desktop build uses the bundled files.

To update the player from a clean, trusted checkout, use
`scripts/refresh-ushpar USHPAR_CHECKOUT FULL_COMMIT`. Refresh requires a
C11 compiler, Python 3, Make and `glslangValidator` with SPIR-V validation.
In addition to the [shared build dependencies](../README.md#build), the desktop uses these
system packages.

- `sdl3`
- `freetype2` and `harfbuzz`
- `libpng`, `libjpeg`, `libjxl`, and `libjxl_threads`
- Vulkan headers (`vulkan-headers`) for dynamic loading of `libvulkan.so.1`
- Optional `libsystemd` for the tray, `libsystemd` and `atspi-2` headers for
  accessibility, `json-c` for local agent controls, `fontconfig` for font
  fallback discovery and `libwebp` for WebP artwork

To link against externally installed `gishur`, `umber`, and `umber-shell` libraries via `pkg-config` (including `~/.local/lib/pkgconfig`) during local engine development, pass `-DMUZAITEN_USE_SYSTEM_UMBER_STACK=ON`. To update a vendored snapshot from an upstream checkout, run `scripts/refresh-gishur`, `scripts/refresh-umber`, or `scripts/refresh-umber-shell`.

`make install` installs `muzaiten`, `muzaiten-umber`, `muzaiten-runtime` and
`muzaiten-import`. Local builds enable Umber Studio, Inspector, Autopsy and
Spatial Pins by default. Release packaging uses
`-DMUZAITEN_UMBER_DEV_TOOLS=OFF` to omit those development tools.

## Launching and runtime attachment

Start Umber with `muzaiten gui`, bare graphical `muzaiten` or
`muzaiten-umber`. The launcher accepts `--ui umber` and `MUZAITEN_UI=umber`.
An explicit Qt request exits with status 2. A saved `ui=qt` setting produces
a warning and selects Umber for this launch, leaving the file intact.
See the [launcher rules](cli.md#select-the-desktop-frontend).

`muzaiten-umber` resolves profile directories using the exact same six-tier precedence as `muzaiten`:

1. Explicit CLI directory overrides (`--data-dir`, `--state-dir`, `--cache-dir`, `--config-dir`)
2. Environment variables (`MUZAITEN_DATA_DIR`, `MUZAITEN_STATE_DIR`, `MUZAITEN_CACHE_DIR`, `MUZAITEN_CONFIG_DIR`)
3. Combined profile root (`--state-root` or `MUZAITEN_STATE_ROOT`)
4. Development profile (`--dev-state` or `MUZAITEN_DEV_STATE`)
5. `[paths]` entries in `<config>/muzaiten.conf`
6. Standard XDG directories (`$XDG_DATA_HOME/muzaiten`, `$XDG_STATE_HOME/muzaiten`, `$XDG_CACHE_HOME/muzaiten`, `$XDG_CONFIG_HOME/muzaiten`)

Umber derives the profile's runtime socket from the resolved state directory
(`$XDG_RUNTIME_DIR/muzaiten-<sha1[0..8]>.sock`). It attaches to an existing
runtime when available. Otherwise it starts the sibling `muzaiten-runtime`
executable, searching `PATH` if needed. An explicit socket or
`--no-start-runtime` disables automatic startup. Use `--attach-runtime` to
require a running profile runtime. Adding `--start-runtime` allows a standalone
runtime to start when the profile runtime is missing. It stays running
after detachment. An explicit socket always requires a listening runtime.

The interactive window opens while the runtime checks the stores. You can
inspect the window or close it during startup. A connecting notice indicates
that playback controls and saved content are pending. Library readiness
requires a successful tracks response, including a confirmed empty result.
A matching source index can be reused after unrelated writes once the runtime
has checked every group against the current store.

### Desktop activation

An ordinary graphical launch checks for a desktop owner before opening a window
or starting a runtime. Launching again against the same resolved state directory
asks the existing Umber desktop to show, restore and raise its window.
The second process exits successfully when the owner accepts the request.
The window manager decides whether to grant focus. Startup options such as
`--view` are not forwarded. Set `MUZAITEN_REFUSE_SECOND_INSTANCE=1` to exit
with code 1 without disturbing the owner. An unreachable owner or a rejected
request also causes a nonzero exit.

Different state directories have independent owners. A headless runtime can
serve the first desktop and additional clients. For another independent Umber
client, pass `--socket PATH` or `--runtime-socket PATH` explicitly.
`--no-start-runtime` alone still checks for an existing desktop. Demo fixtures,
captures, frame dumps, benchmarks, smoke checks and explicit SDL `dummy` or
`offscreen` drivers bypass desktop ownership during ordinary launches.
A [startup probe](cli.md#time-a-desktop-launch) requires ownership even
with a dummy or offscreen video driver.

Umber uses `desktop.lock` and a per-profile control socket for activation
and [desktop commands](cli.md#navigate-and-inspect-the-desktop) including
`instance`, `startup`, `ui state`, `navigate` and `quit`. For individual
controls, enable the separate [agent socket](#accessibility-and-local-automation).
A raise must match the owner's runtime generation. For [selected stores](state-and-paths.md#store-generation), an
Umber launcher resolving a selection pointer uses `muzaiten runtime status --json`
from the sibling CLI or `PATH` to verify the generation. Activation fails if
the selection cannot be verified. A window without a runtime shows no store,
so it accepts any verified selection. If the owner exits instead of answering,
the launcher takes over the profile and opens its own window.

### When the runtime goes away

On an ordinary launch, Umber waits up to three seconds for the first
handshake. If the connection closes or the handshake stalls, Umber checks
again for a listening runtime and starts its own if necessary. Each further
attempt waits longer, up to 24 seconds, so a busy runtime is still reached.
The child waits up to ten seconds for the previous owner to release the
profile.
Once a separately started runtime completes the handshake, Umber waits
for it to return if it disconnects.

After startup, Umber supervises its link to the runtime. A notice in the lower
left corner shows the state, and `muzaiten instance --json` reports it as
`runtime_state`:

| State | Cause | Response |
|---|---|---|
| `ready` | The runtime is attached | None |
| `reconnecting` | The connection closed while the child still runs | Reconnects, or acts on the child's exit |
| `restarting` | The child crashed, or a start was requested | Starts a new child |
| `stopped` | The child exited cleanly or received `SIGTERM` or `SIGINT` | Waits for a request. A window hidden in the tray exits |
| `detached` | A runtime Umber did not start is gone | Waits for it to return |
| `failed` | The child exited with an error, or crashed again after three restarts | Waits for a request. A window hidden in the tray is shown |

Restarts after a crash wait one, two, then four seconds. The count starts again
after a minute of normal operation. To start a missing runtime, click the
notice, click the tray icon or launch Muzaiten again. In every state Umber
also attaches to a runtime started elsewhere. With `--attach-runtime`,
`--no-start-runtime` or `--socket`, Umber only waits and never starts one.

### System tray and shutdown lifecycle

Umber uses the packaged Muzaiten desktop identity and icon. It allows display
sleep by default, including during audio playback. An explicit
`SDL_VIDEO_ALLOW_SCREENSAVER` setting takes precedence.

With `libsystemd`, Umber registers a StatusNotifierItem on the session bus.
The tray icon is active while the window is hidden or minimized. When the
window is visible, Umber requests a passive icon unless the profile requests an
always-visible icon. The desktop decides how to display
passive icons.

- **Close** hides the window and keeps playback running only if a runtime is
  attached, a tray host is available and registration succeeded. If the tray disappears while the
  window is hidden, Umber shows the window again. With `--no-tray`, failed
  registration, no host or no attached runtime, closing quits.
- On the first Close that would hide the window in a profile, a dialog
  explains how to return and quit. Choose **Hide** (Enter) or **Quit**, or
  press Esc to stay in the window. With no response it hides after eight
  seconds. Launch Muzaiten again or click its tray icon to return.
  The tray's **Hide muzaiten** and desktop commands skip the dialog.
- **Click the icon** to restore and raise the window. The menu offers
  **Show muzaiten** or **Hide muzaiten**, **Play / pause**, **Next**,
  **Previous**, **Stop** and **Quit**. Middle-click toggles playback.
  Scrolling over the icon adjusts volume in five-point steps.
- **Help > Quit** and **Quit** in the tray menu both close the window and
  stop the player, including a player started separately. `Ctrl+Q`, `SIGTERM`, `SIGINT`
  and closing without a tray stop only an automatically spawned child.
  When attached to an existing runtime, **Detach and Quit** exits just the UI.
- If the desktop or player stops responding, use
  [`muzaiten quit --force`](cli.md#stop-a-profile-that-will-not-quit) to stop
  both, including a separately started player.
- If the window exits unexpectedly, its child shuts down. If shutdown is
  already in progress, the window's exit lets the runtime finish closing
  its stores under its own timeout.

```sh
# Launch via the unified muzaiten launcher
muzaiten gui --ui umber

# Launch via MUZAITEN_UI or directly (auto-spawns muzaiten-runtime if needed)
MUZAITEN_UI=umber muzaiten gui
muzaiten-umber

# Launch against an isolated profile root
muzaiten gui --ui umber --state-root /path/to/isolated-profile

# Attach to an explicit runtime socket without spawning a runtime
muzaiten-umber --socket "$XDG_RUNTIME_DIR/muzaiten-12345678.sock" --no-start-runtime

# Launch with the built-in offline fixture (no runtime required)
muzaiten-umber --demo-fixture
```

### Accessibility and local automation

On Linux, the native accessibility bridge uses libsystemd and the atspi-2 headers.
Visible controls expose names, roles, bounds, selection and keyboard focus. A
modal surface owns the accessible controls until it closes. An unregistered
desktop does not build a control tree unless an agent connection was requested.

The optional json-c transport accepts Mahaf desktop protocol requests. Enable
it explicitly on a new instance with an unused absolute socket path in a private
directory. The socket has mode 0600 and accepts local peers with the same user
ID. A connected agent can use the controls of this instance, including actions
with persistent effects. Use the offline demo for automation experiments.

```sh
dir=$(mktemp -d "$XDG_RUNTIME_DIR/muzaiten.XXXXXXXX")
muzaiten-umber --demo-fixture --no-start-runtime --no-tray --view queue --protocol "$dir/gui.sock" &
```

Send one UTF-8 JSON request per line to the agent socket. In the demo,
wait for each reply before sending the next request. The `hello` reply
lists available and unsupported operations. Inspect the tree before
activating Search and inspect again before typing into its editor.

```jsonl
{"id":1,"op":"hello","protocol":"mahaf-protocol/1"}
{"id":2,"op":"inspect.tree"}
{"id":3,"op":"act.activate","node":"frame/tab[search]"}
{"id":4,"op":"observe.rest"}
{"id":5,"op":"inspect.tree"}
{"id":6,"op":"act.text","node":"search/query","text":"Miles"}
```

Inspect the latest frame with `inspect.tree`, `inspect.node` or
`inspect.layout`. Use the returned node ID and revision for state-dependent
actions. A stale revision requires a fresh inspection.

The action families are `act.activate`, `act.focus`, `act.text`, `act.key`,
`act.pointer` and `act.scroll`. Observe focus and navigation with `observe.events`
and wait for settled state with `observe.rest`. Protected editor contents are
excluded. A hidden window has no interactive targets. Frame capture, command
inspection, environment overrides and saved scenarios are outside this host's
advertised capabilities. The socket is removed on clean shutdown.

### CLI flags

Use the launcher for [storage inspection](state-and-paths.md#diagnostics)
and [startup probes](cli.md#time-a-desktop-launch). The options below apply
to `muzaiten-umber`.


| Flag | Purpose |
|------|---------|
| `--socket`, `--runtime-socket <path>` | Connect to an explicit `AF_UNIX` runtime IPC socket |
| `--state-root <dir>` | Combined profile root (same as `MUZAITEN_STATE_ROOT`) |
| `--data-dir`, `--state-dir`, `--cache-dir`, `--config-dir <dir>` | Override an individual profile directory |
| `--dev-state` | Use `<cwd>/dev-state` as the combined profile root |
| `--attach-runtime` | Require a running profile runtime |
| `--start-runtime` | With `--attach-runtime`, allow starting a missing profile runtime |
| `--tray` | Enable tray integration where available |
| `--no-start-runtime` | Do not auto-spawn sibling `muzaiten-runtime` when no socket is listening |
| `--no-tray` | Disable the StatusNotifierItem system tray icon (window close quits directly) |
| `--protocol <path>` | Serve local agent requests on a private Unix socket during an interactive session |
| `--demo-fixture` | Run offline against the built-in Classic demo dataset |
| `--backend auto\|cpu\|vulkan` | Presentation backend (default: `auto`, direct Vulkan WSI swapchain on desktop displays with graceful fallback) |
| `--wait-vulkan` | In `auto` mode, wait for Vulkan handoff before completing an offscreen capture |
| `--bench-frames <N>` | Run `N` synthetic sub-pixel scroll frames across views and emit `BENCH_JSON` percentiles |
| `--size <WxH>`, `--width <px>`, `--height <px>` | Window or offscreen render dimensions (default: `1280x800`) |
| `--font <path>` | Override the primary sans TrueType font |
| `--preset classic\|queue-focus\|compact` | Select a built-in workspace layout preset (default: `classic`) |
| `--theme system\|light\|dark` | Follow the system palette or choose a theme (default: `light`) |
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
| `--smoke-scrobblers` | Exercise History controls against local socket peers with demo data (requires `BUILD_TESTING=ON`) |
| `--smoke-sheets`, `--smoke-layout`, `--smoke-pins`, `--smoke-studio` | Run automated self-checks for modal sheets, layout persistence, spatial pins, or Studio (requires `BUILD_TESTING=ON`) |
| `--version` | Print the build version and exit without touching state or IPC |

By default, `--smoke-pins` writes its annotations and pin captures to a private
directory under the cache root and removes that directory on exit. Pass
`--pins <path.json>` to keep the smoke annotations and their captures.

## Configuration vs. runtime state ownership

`muzaiten-umber` separates user-owned configuration from app-owned runtime state so version-controlled dotfiles and read-only Nix or Stow symlinks stay clean while interactive GUI tweaks still persist across restarts:

- **User-owned configuration (`$XDG_CONFIG_HOME/muzaiten/`):** holds `muzaiten.conf`, `layouts/*.layout` (default `layouts/classic.layout`, plus `.json` layout files), `skins/*.skin` (default `skins/classic.skin`), and `keybindings.dsl` (declarative per-scope keybinding profiles, overrides, and optional explicit Library `focus-order`, parsed and formatted with `libush_dsl`). Ordinary clicking, splitter dragging, column resizing, tab reordering, and `Ctrl+Scroll` zooming never auto-write files under `$XDG_CONFIG_HOME/muzaiten/`. Muzaiten writes a `.layout` or `.skin` file there only when you explicitly choose `View > Save layout to config...` or `View > Save skin to config...`, and writes `keybindings.dsl` when saving in `Settings > Keybindings...` (or once on first live launch when migrating existing `state.sqlite` keybinding settings via the read-only `ui-legacy-settings-export` IPC command; under `--state-dir` isolated profiles it lives at `<state_dir>/umber/keybindings.dsl`, and `--demo-fixture` never writes to disk).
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
    tab files icon=files visible=yes mode=library layout=places row-height=18
    tab history icon=history visible=yes row-height=18
    tab extensions icon=radio visible=yes grid-cover=152 list-row-height=48
```

Responsive Column Options has tabs for Library Tracks, Queue, Playlists, Files,
History, and Extensions. Each tab controls the column order, visibility,
preferred and minimum widths, drop behavior, and drop order for its table. Lower
positions in the drop order are considered first within the same drop behavior.
The Queue, Playlists, Files, History, and Extensions column blocks are written
as `columns queue`, `columns playlists`, `columns files`, `columns history`,
and `columns extensions` directly under `layout`. Their `col` rows follow the
same syntax as Library Tracks. An optional `drop-order` row takes comma-separated
column keys. `files-start-dir` takes a path with reserved characters encoded as
percent escapes, for example `files-start-dir /music/Live%20Albums`. On
`tab files`, `layout` accepts `places` (default), `columns` or `covers`, and
`mode` chooses where Files first opens: `library` or `system` (home).

Legacy JSON layout files (`*.json`) remain supported when passed to `--layout` or present in `$XDG_CONFIG_HOME/muzaiten/layouts/`.

On `tab playlists`, `subtitle` accepts `classic` (default), `modified`,
`created`, `comment` or `none`. A single-token date pattern such as
`date-format=dd/MM/yyyy` works directly. Saved custom formats use
`date-format=hex:` followed by the hexadecimal UTF-8 bytes to preserve
spaces, punctuation and literal text.

## Visual `.skin` themes

Look and feel live in `.skin` files under `$XDG_CONFIG_HOME/muzaiten/skins/`, completely separate from `.layout` workspace structure. Built-in themes provide Adwaita-matched `light` and `dark` palettes, toggleable at any time with `Ctrl+Shift+T` or `Settings > Light / Dark theme`.

The light and dark palettes use the same text settings on CPU and Vulkan.
Native outline glyphs use quarter-pixel horizontal placement on compatible
Umber builds. Gamma defaults to 1.6 and contrast to 0.35. Set
`MUZAITEN_TEXT_GAMMA` (1 to 3) or `MUZAITEN_TEXT_CONTRAST` (0 to 1) to override
either setting. An invalid override falls back to that setting's default.
In dark mode, the playing row uses neutral metadata text until selected.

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

## Fullscreen Now Playing

Open **View > Now Playing** or press **F11** from Classic. A fullscreen
window opens on the current display. The window manager controls final
placement. Playback, volume and the queue belong to the same running
player in both windows. Closing Now Playing leaves the music running.
If you hide Classic to the tray while Now Playing is open, closing Now
Playing keeps Classic hidden. **Open queue** explicitly shows it again.
The **Now Playing** command in **Views** can be rebound in Keybindings.

Click the design name or press **F10** to open the chooser. It previews
the built-in and installed designs without interrupting playback. Arrow
keys move the focus, **Enter** applies the selection and **Esc** or
**Done** closes the chooser. Press **V** outside the chooser to cycle
through the catalog. Muzaiten remembers the last selected design. Motion
follows the system preference until a manual change in the desktop session.

| Shortcut | Design | What to try |
| --- | --- | --- |
| **1** | Glasswave | Drag the magnifying sphere through the fins to seek. The wave responds to the music and settles on pause. |
| **2** | Sleeve | Follow the current artwork and its colors with fewer moving parts. |
| **3** | Groove | Turn the record to scrub, drag the small Studio light dial or use the wheel over the upcoming covers. |
| **4** | Aurora | Change tracks to see the new print light the flowing sheets. |

In Groove, a tap on the vinyl toggles playback. The default platter moves
five seconds per turn. Move outward or hold **Shift** for finer control.
A flick can coast briefly before it commits a single seek. Catch the
moving record to refine the position. Reduced motion commits on release.
The small dial changes the scene lighting independently of playback.
A wheel over the carousel changes its focus without starting a track.

| Key | Action |
| --- | --- |
| **M** | Toggle reduced motion |
| **Space**, **P**, **N** | Play or pause, go to the previous track, go to the next track |
| **Left**, **Right** | Seek five seconds |
| **Down**, **Up** | Adjust volume by five percentage points |
| **Tab**, **Shift+Tab**, **Enter** | Move focus and activate a control |
| Arrows on a focused dial | Adjust the dial. Hold **Shift** for fine steps or use **Home** and **End** for its limits |
| **Shift+Left**, **Shift+Right** | Move a focused upcoming track one place |
| **Q** | Return to the Queue in Classic |
| **Esc** | Cancel a drag or close the active tool. Return to Classic when idle |
| **F11** | Leave Now Playing |

The time and volume controls preview a drag locally and commit on release.
Click a cover below the controls to play that queue entry. Drag it onto
another entry to reorder the queue. A track can appear more than once.
Each card identifies one occurrence. If the queue changes during a drag,
the old gesture is canceled. Up to five upcoming entries fit across the
window and up to three fit in portrait mode. With shuffle on, **Queue**
shows the stored order. The next shuffle draw can differ.

**Like** appears when the active recording has an unambiguous editable
preference. The heart follows the saved result. A stopped queue can be
started with **Play queue**. With an empty queue, use **Open queue** and
add music in Classic.

The player requests artwork through Classic's existing artwork cache.
While a cover is unavailable, Sleeve generates a deterministic illustration
from the artist and album or track title. It stays local to the presentation
and never becomes the recording's artwork. If the runtime supports audio
analysis, Glasswave, Groove and Aurora can request 32 frequency bands
during playback. Hidden windows, Sleeve, the chooser, frozen scenes and
reduced motion suspend those requests. Unsupported analysis leaves the
ambient motion available. No audio is recorded with a design.

### Designs and rendering

The chooser's **Import** accepts a local `.ushpack` path. You can also
drop one onto Now Playing. The desktop checks the package, the editable
source, the capabilities and the scene against the current viewport when
available. A player package carries source only. Duplicate IDs, extra
images and unsupported designs are refused. **Export variant** writes a
copy with its own identity. Use **Copy path** to find it or import it to
make the variant available in the chooser. Repeating the export of an
unchanged design reuses the identical package. A changed file at that
path is protected. The chooser reports skipped packages and unavailable
saved designs. Selecting another design saves the new choice.
**Reload** rereads changes
made by another editor. An invalid edit or a pending local change can
prevent reload. Preserve local work with **Export variant** first.

**Auto** follows the design's optical quality policy and frame budget.
**Full**, **75%** and **50%** override that choice for the current
window. Scaling applies to the Vulkan backdrop. Text, artwork, control
surfaces and hit targets retain native coordinates. The CPU painter
simplifies refraction and lighting and targets at most 60 frames per
second. The player can show an initial CPU frame while the graphics
driver builds its pipelines.

With `--verbose`, closing the window reports the most recent 512 samples
of each timing distribution. Draw time covers preparation through renderer
submission. Input time runs from the latest SDL input in a batch through
submission. Neither measures display scanout. A skipped swapchain image
triggers a retry and cannot publish new targets or a capture.

### Now Playing Studio

With desktop developer tools enabled, **F12** opens or closes Studio.
Pick a surface to edit it. **A** shows all controls, **S** opens the site
picker and **D** moves the panel to the opposite edge. Use the wheel,
drag the scroll bar or drag a row label to scroll. **Esc** cancels a
gesture or text edit first, then closes Studio.

**Tab**, **Shift+Tab** and **Up/Down** move between controls.
**Home/End** select the first or last. **Left/Right** adjust the focused
value. Hold **Shift** for finer steps. Named choices such as play
material, render quality and queue layout move one option at a time.
Click a number or expression, or press **Enter**, to edit it.
**Ctrl+A** selects the field, **Ctrl+C** copies the selection and
**Ctrl+V** pastes. **Enter** applies. Numeric calculations save their
result. Expression fields keep the formula and show its evaluated result
and inputs. The footer identifies the source line and property.

Drag an element to move it, its square handle to resize it or its ring to
rotate it. The available handles depend on the editable parameters in
the design. Formula-driven geometry remains editable through its expression.

**F** freezes or resumes scene motion. While frozen, drag the scene-time
slider or use **[** and **]** to step by 0.1 seconds. Hold **Shift** for
0.01 seconds. Recent motion history holds roughly ten seconds of wave
and spectrum samples in memory while visible. The nearest preceding pose
applies within that range. Beyond either end the pose holds. A seek or
track change clears the history. Scrubbing leaves playback alone.

**B** toggles a read-only view of the design as it looked when Studio
opened. **Shift+B** toggles a split comparison. The left scene shows
the opening design. Changes made in the panel update the right scene.
Return to one scene for direct dragging or scene-time controls.

**Ctrl+Z** undoes and **Ctrl+Y** or **Ctrl+Shift+Z** redoes. **R**
resets matching controls and expressions to the original design in one
undo step. Studio saves each completed edit under
`now-playing/<design-id>.ush` in the configuration directory. A drag
or held arrow key saves once on release. A save conflict keeps the edit
in memory and protects the changed file. **F10** opens the design
picker, where **Export variant** can preserve the working copy.

Use **Motion** to change the ambient rate and **Response** to change
audio sensitivity. Dragging a viewer dial changes a live value. Editing
its Angle in Studio changes its authored default. For saved files,
see [Now Playing designs](state-and-paths.md#now-playing-designs).

### Spatial pins

With developer tools enabled, **F9** opens pins for the current design.
Click a point, type a note and press **Enter** to save it. Click a
marker to edit, drag to re-anchor or use **Retake** for another frame.
**F9** returns to the player. Editing consumes player input. A queue
annotation follows one occurrence while it is visible.

A capture contains a clean Umber frame, a JPEG XL image when available,
the exact editable source, a `.replay.json` metadata file and a
`.replay` snapshot for the Ushpar player. Use
`ushpar-player --replay NAME.replay --shot scene.png` with the matching
engine. Add `--cpu` to inspect on a host without Vulkan. Reproducing
exact pixels requires the same renderer, shaders and driver.
**Treat captures as private listening data.** Covers, visible labels,
instantaneous levels, playback position and authored comments can all
appear in the files. A design export excludes these captures.

## Interaction and desktop controls

The Library track table starts with the first page from the runtime and applies
any restored artist or album selection. With album artist grouping and hidden
placeholders, browsing can reuse a local index. A missing or stale index
requires a fresh read of the catalogue. The runtime saves a replacement in
the background on supported local filesystems. Quitting can interrupt that
work, so the next launch may need to read the catalogue again.

With `--timing`, the first meaningful Library frame requires an initial status,
a queue and a successful first track page. An empty page qualifies. A loading
message or failed track request does not.

Right Sidebar Track Info follows the
current playback track, remains visible while paused, and clears when playback
stops or the runtime disconnects. Open Properties to inspect a selected track.
Rating and flag controls become available once that track's details load.
Unknown channel counts and disc numbers appear as a dash.

Click **Details** or right-click the playing title and choose **Rating and
preference** to inspect the recording. Each revision shows its value and
origin. **Never set** means the runtime returned an empty revision list.
**Cleared** is a recorded decision, and a zero score is a rating. Playback
values are separate from personal revisions. If playback changes during
inspection, reopen the dialog for the new track. Use **Inspect conflict...**
from the track menu to resolve competing revisions. **Properties** remains
available from the playing title's menu.

Track Info scrolls each line that is too wide, including the file path. After
a three-second rest the full value moves left and repeats, even while playback
is paused. Hover over a field to see its full value. Extension tracks show
their source attribution or “Extension stream”. Empty fields take no space.

To keep the panel still, right-click Track Info, choose **Configure track
information...**, and set **Overflow** to **Truncate**. New layouts and the
settings reset use **Scroll**. Saved choices take precedence, including
**Truncate** stored by an earlier version.

Other clipped labels scroll on hover, including the Player Bar, table cells,
album captions, playlists and extension cards. Keyboard navigation also
reveals clipped text in focused rows and cards. Tapping a clipped label can
replay it twice. System reduced motion keeps all these labels still.

Click a row in the Library sidebar queue to focus that queue. Its selection
is independent of the Library track table. Use Shift-click for ranges,
Ctrl-click or Cmd-click to toggle rows, and Ctrl+A or Cmd+A to select the
whole queue. Use Up, Down, Page Up, Page Down, Home, and End to navigate,
and hold Shift to extend the selection. Double-click or press Enter to play
an occurrence. Delete or Backspace removes the selected occurrences.
Drag a selected row to move the group. Holding the pointer near either
edge scrolls the queue during the drag. Right-click a selected row to keep
the group and open its queue actions. Properties and Alt+Enter open the
track for the clicked or focused occurrence, respectively.

Queue and Saved Queue rows mark Play-Next priority, missing files, unavailable
service routes, stalled playback, and radio picks. Right-click the Queue header
to toggle Play-Next badges and enable Live Mirror for a linked playlist. The
playlist difference bar shows additions, removals, moves, or temporary detours.
It hides when the queue is in sync and Live Mirror is off.

A finite playlist loads more tracks as you scroll or play toward the end.
This works with Autoplay off and with Repeat All.

- **Enqueue** puts your song after the full selection and before generated
  recommendations. Later playlist pages arrive ahead of your song.
- **Play** starts the song immediately. A new song keeps its position after
  the selection.
- **Play Next** takes priority over the remaining playlist tracks.

You can move or remove the last loaded track. Loading continues while at
least one track from the selection remains. Clearing or replacing the Queue
ends that session. Restarting the runtime restores loaded tracks and the
linked playlist draft. Reopen the collection to load more from the service.
An expired page can resume only after the service confirms the order of
tracks already read. A failed refresh leaves a **Retry** action on the saved
view.

When you reopen a service playlist, the header shows how many displayed
rows the service has confirmed. Rows marked **Saved** show the previous
listing. Double-click a saved track or press Enter on it to speed up the
check through that position. Leaving the view or switching windows cancels
the speed-up. The service may have changed the order or removed a track.
Select the confirmed track and activate it again to play.

The continuation tail follows the last row in Queue and Extension track lists.
Automatically paged lists reserve inline skeleton rows while more pages remain
and measure paging distance to the last loaded track. Manual actions show a
centered button, failed pages show a **Retry** action inline, and expired lists
show a **Refresh** action inline. Press **End** to reveal the last loaded track
and **Ctrl+Enter** to activate an inline continuation action with Queue focused.
Starting Extension Radio switches the Queue (and the Library sidebar queue)
immediately to the seed track with the radio divider and inline skeleton rows
below it; after five seconds the divider notes that radio is still loading,
right-clicking the pending divider offers **Cancel radio**, and a failure after
queue edits shows **Could not load radio** with a **Retry** button. When Queue
is hidden, a toast confirms the start. Skeleton placeholders animate while the
window is visible, freeze under system reduced motion or after ten seconds, and
expose a single **Loading tracks** accessibility status entry. Scrolling and
pressing End never generate recommendations. Local recommendations use the
library's Radio engine.

Umber warms playlist lists, saved queue snapshots, and the remembered playlist
on connect, holds observed playlists below local playlists until local playlists
settle, and keeps loaded playlist tracks in a 24 MB byte-capped LRU cache keyed
by store generation and revision. Switching to a current cached playlist renders
immediately without an IPC read; switching to a stale cached playlist renders
immediately while refreshing in the background and blocks playlist edits until
the refreshed basis arrives. Switching to an uncached playlist holds the
previous rows inert for 100 ms before showing track skeletons at the playlist's
known count (and up to 8 sidebar skeletons past 100 ms while the playlist list
loads, exposed as a single **Loading playlists** accessibility status node).
Library, Files, History, and out-of-slice Queue rows (which keep their real
1-based index numbers) likewise show table skeletons past 100 ms. Extension
detail routes render the clicked item's known title, artist, and artwork
immediately while skeletoning unknown metadata, bio, and tracks (omitting action
buttons until data arrives); uncached extension browse routes show three
skeleton shelves with real card sizing, and extension search shows inline track
row skeletons while loading.

When the window is focused and idle (no active drag, scroll, touch gesture, or
open overlay), hovering a navigation tab (80 ms) or sidebar playlist row
(120 ms), or pressing the mouse button before release, prefetches one target at
a time into cache without changing the visible view: Playlists prefetches the
list and remembered selection, History prefetches the first 200 rows (dropped
after 30 seconds unused), Files prefetches roots and up to 500 entries of the
current folder (dropped after 30 seconds unused), and Extensions prefetches
extension status and the saved disk view without opening live extension routes.
Library, Queue, and Search do not hover-prefetch. Clicking a target whose
prefetch is already in flight adopts that request instead of sending a
duplicate.
Use **Playback > Autoplay source**, the Queue context menu (`Autoplay source: …`),
or right-clicking the player bar Autoplay button to keep **Automatic** selection
or pin **Local Radio** or a specific enabled radio-capable extension mid-session.
When an active extension declares a manifest `recommendation_label`, the Queue
divider and continuation button use that label. Otherwise they default to
`Autoplay · <Source>` and `Add recommended tracks`. If a selected source is
unavailable or has no eligible track in the queue, the Queue footer shows the
reason alongside a **Use Automatic** recovery button.

Hover over a track, rating, album, scrobbler, or playback control for details.
An output warning opens the playback profile. A DSD takeover request shows
the device and time remaining and lets you accept or decline.

`muzaiten-umber` implements the desktop interaction vocabulary of Muzaiten:

- **Top menu bar:** 10 top-level menus (`Library`, `View`, `Queue`, `Playlists`, `Playback`, `Radio`, `History`, `Extensions`, `Settings`, `Help`).
  The Extensions menu lists destinations and menu actions advertised by
  available extensions.
- **Library playback:** the album and artist context menus play or enqueue all
  matching tracks. Enter plays all tracks from the marked albums, or from the
  focused album when no albums are marked. **Import directory into library**
  scans a Files directory once and keeps the configured source directories.

- **Add albums to a playlist** with `a` in the Albums pane or **Add to Playlist...**
  on an album. Marks take precedence in grid order. With no marks, the key
  uses the current tile and the menu uses the clicked tile. Choose an existing
  playlist or **+ New Playlist**. The runtime adds each full edition in disc
  and track order, including tracks outside the loaded window or track filter.
  A recording in multiple positions keeps each position. If a selection
  changes or cannot be resolved, refresh the Library and select again. After
  a disconnect, check the playlist before retrying.
- **Uncapped dynamic collections:** artists, albums, tracks, playlists, search results, history pages, extensions catalogues, and add-to-playlist menus grow dynamically with no fixed client-side item caps, matching albums by `selection_key` so same-title editions highlight distinctly and backing visible covers with 384 GPU texture slots.
- **Two-tier status UI:** transient notices and confirmations appear in a floating bottom-left toast bubble, while a docked status bar appears only while a real runtime job (library scan, scrobble backfill, or audio analysis) is active.
- **File drops** work in the main Playlists view. Close dialogs, menus
  and Studio before dragging a file in. A hint marks the drop target. Drop
  one local MZT, MHM or MLB file to open **Import Portable Data** for review.
  A single M3U, M3U8, CSV, TXT, JSONL, NDJSON, JSON, PLS or XSPF file opens
  **Import Playlist** with a match preview. Check the preview before importing.
  Umber rejects mixed, unsupported or multiple files together and leaves any
  open dialog intact. Press `Esc` to cancel a drag.
- **Playlists and 3-group saved queues drawer:** the scrollable Playlists sidebar pairs user playlists (with sidebar multi-select and keyboard editing shortcuts matching `PlaylistView`) with a bottom-pinned, foldable 3-group drawer (`Saved queues`, `Auto-saved`, `Radio sessions`) and an on-demand bottom `/` `PanelSearchBar`. Both Queue rows and Playlist tracks support drag-to-reorder, `Add to Playlist` opens an uncapped scrollable picker, and playlist-linked queues provide a `Review Diff` modal to inspect and sync edits back to the source playlist. Use **Include temporary detours** to show those tracks
  in the diff. Enter or double-click plays the chosen playlist track.
  Missing or unresolved rows show a notice. Ctrl+Z and Ctrl+Shift+Z operate
  on the main Queue or a focused sidebar Queue. Playlist undo is unavailable.
- **Desktop text input (`p6_text_input`) and multi-script typography:** single-line text editing uses Umber shaped-run geometry and UAX #29 grapheme/word boundaries with click/drag/double/triple-click selection, horizontal scrolling, coalescing undo/redo, SDL clipboard, IME preedit/input-area positioning, blinking caret, and I-beam cursor across Search (`Ctrl+F` fuzzy toggle with compact status indicator and hidden-match count, `Ctrl+S` semantic toggle, `Tab`/`Ctrl+Space` mark toggle, UTF-8 highlight spans, and scroll pagination), Extensions Search, on-demand bottom `/` `PanelSearchBar` instances, inline Scrobbler Name/URL fields, and text-prompt modals (`New Playlist`, `Rename Playlist`, `Save Queue As`). Both Vulkan and CPU backends discover deduplicated Fontconfig fallbacks for Latin, CJK, Thai, Arabic, Devanagari, Hebrew, Symbols/Symbols2, and Color Emoji, filtering UMBF capture faces per Unicode script block so captures stay compact.
- **Selection, scrubbing, and overlay hygiene:** the seek bar supports drag scrubbing and floating hover timestamp previews; the PlayerBar shows Heart, Dislike, and Details controls only when a personal extension provider is active, displays a clickable `Stop after` indicator when armed, offers a Radio button right-click menu, and provides `Go to album`, `Go to artist`, and `Browse in Muzaiten Files` in its context menu; the NavigationBar surfaces an extension attention badge whenever an extension requires sign-in or user action; tables support dynamic multi-select (`Ctrl`-click, `Shift`-click, `Ctrl+A`) and keyboard row navigation with auto-scroll; base-layer hover highlights are suppressed whenever any menu, popover, or modal overlay is open.
- **Library, Queue, RightSidebar, Files, and History controls:** Library panes start cleanly at content with compact floating top-right icon buttons opening collision-aware popovers: Artists offers 8 grouping modes (`Album Artist`, `Artist`, `Genre`, `Label`, `Year`, `Directory`, `Rating`, `Unrated`) and `/` filtering; Albums offers 6 sort keys (`Artist`, `Year`, `Title`, `Added`, `Rating`, `Plays`), Ascending/Descending, `Reverse groups too`, `Left`/`Center` caption alignment, album multi-select/marking (`m`/`M`/`u`/`U`, `Shift`/`Ctrl`), and inline star ratings; Tracks offers clickable column-header sorting and a floating Columns/responsive-priority popover; Music Explorer renders the full viewport drawer grid with culling; pressing `/` or `Ctrl+S` opens a compact bottom `PanelSearchBar` with live filtering, match counts, and `Alt+N`/`Alt+P` (`Enter`/`Shift+Enter`) navigation across Library panes, Queue, Playlists, and Files. Full-screen Queue provides an Extension Radio Tuner bar, a centered `Load more tracks` button below the last track, a bottom `Autoplay` toggle bar, and a track clipboard (`Cut`, `Copy`, `Paste`) alongside full context-menu actions (`Go to album`, `Go to artist`, `Start Extension Radio`, `Move to top`/`bottom`/`after playing`, `Remove duplicates`, `Clear play next priority`). Both Queue context menus offer artist and album navigation for local library tracks or authorized extension targets, and Extension Radio for tracks with an authorized radio session. Track Info in the Right Sidebar links local library artists and albums, local files, and extension artists or albums with an authorized catalogue detail target. Other values are plain text. Track Info also provides right-click `Copy` and `Configure track information...` plus an inline Queue continuation control. Files offers three [layouts](#files-layouts), a bottom keybind hint bar (`?` toggles), per-directory selection memory when stepping in and out of folders, and context-menu actions (`Sort by`, `Set as start directory`, `Import directory into library`). History supports unbounded pagination and live action controls.
- **Two-column neighbor resizing:** dragging a table column divider (6 px grip; the rightmost visible edge stays locked) trades width strictly between the two adjacent columns (`NeighborColumnResizer` behavior) so resizing one column never squishes unrelated columns across the table.
- **Responsive column hiding:** columns carry priority tiers (`Keep`, `Normal`, `HideEarly`) and drop gracefully in drop order when a viewport narrows, allocating surplus to the absorber column and restoring hidden columns automatically as space returns.
- **Drag-to-reorder:** table column headers, navigation bar tabs, queue rows, and playlist tracks can be dragged to reorder.
- **Table artwork presentation:** covers can be displayed in a dedicated `Art` column (`separate`, default), inline within the `Title` column (`inline`), or both (`both`), with four fit modes (`Fit inside cell`, `Fill cell (crop)`, `Fill width`, `Fill height`).
- **Draggable splitters:** sidebar and view splitters drag smoothly while enforcing minimum pane floors (library left/center/right: `180`/`500`/`220 px`; album grid/track table: `140`/`140 px`; right sidebar queue/track info/album art: `60`/`48`/`120 px`; playlists list/items: `180`/`360 px`).
- **Smooth sub-pixel scrolling and overlay scrollbars:** Tables, sidebars, dialogs, overflowing menus and pickers, and horizontal Extensions shelves scroll at sub-pixel precision within their viewport bounds. Discrete wheel input glides `144 px` per notch and stops after `0.30 s` by default. Precision trackpad input follows the gesture directly, and the system reduced-motion preference makes discrete steps immediate. Use horizontal wheel input or `Shift+Scroll` on Extensions shelves. Floating zero-gutter overlay scrollbars rest as a 2 px hairline and expand to a 10 px handle on a 16 px edge hover zone.
- **Display-paced presentation and async artwork decode:** interactive windows present directly on a Vulkan WSI swapchain (`frames_in_flight = 2`, tear-free `FIFO` by default; `MUZAITEN_VK_VSYNC=0` requests low-latency `MAILBOX`) without per-frame GPU-to-CPU readbacks, coalescing mouse motion, wheel, and resize bursts while pacing active animations to the display's native refresh rate (up to `360 Hz`, overrideable via `MUZAITEN_TARGET_HZ`) and sleeping cleanly when idle. Cover PNG files decode on a background worker thread and upload in bounded per-frame batches so fast scrolling stays smooth.
- **`Ctrl+Scroll` density zoom:** adjusts per-view row height, padding, or cover size within each surface's bounds:
  - Track table, queue, right-sidebar queue, playlists list/items, and listening history: `18–48 px`
  - Artist sidebar: `18–40 px`
  - File explorers: `16–40 px`
  - Search result row padding: `6–40 px`
  - Album grid cover tiles: `96–260 px`
  - Extension catalogue grid covers (`72–240 px`) and list rows (`18–64 px`)
- **Context menus:** right-clicking tracks, albums, artists, playlists, queue rows, file explorer items, extension items, empty view areas, and the player bar opens context-appropriate action menus.

In Music Explorer, double-click a track in the expanded album drawer to play
that recording. The drawer highlights the active recording by its identity.

Files leaves the list unselected until you choose a row, and `Enter` opens
nothing until then. Search highlights the first result. `Enter` queues it
while it is in view, and can still submit an edited search. In both, either
arrow key (Up or Down) starts at the first visible item. The same applies to
`J` and `K` in the Files Vim preset and when browsing Search results outside
the text box. In Search, `Tab` and `Ctrl+Space` start marking at the first
visible result.

In Files, use the mouse Back and Forward buttons or Alt+Left and Alt+Right to
revisit directories with their selection and scroll position. Left, Backspace
and the Up button open the parent directory and record a visit in the history.
The parent button, path buttons and reopening a folder also restore your last
position and selection in that folder. Going up to a parent for the first time
selects the folder you just left. Other new folders open at the top with
nothing selected.

## Extensions and Extensions Manager

Umber supports optional provider extensions.

- **Lazy activation and uncapped catalogue browsing:** enabled extensions with catalogue capability start on demand when opened, queuing initial browse/search queries until the helper finishes startup. The Extensions workspace renders all advertised destinations, full vertical scrolling, uncapped dynamic sections/cards/rows/actions, cursor pagination, unlimited detail breadcrumb navigation, account switching, and full item context menus.
- **Browse history:** Back and Forward buttons, mouse Back and Forward, and
  Alt+Left and Alt+Right revisit destinations, searches, and detail pages. Each
  extension retains its own visit position and scroll offsets. Choose
  `Resume <extension>` from the navigation dropdown to return to its last visit
  when multiple extensions are available.
- For the PlayerBar, Track Info, and Queue, the runtime resolves typed artist and release references against the owning extension's declared service items and current catalogue connection. A link opens its detail page in Extensions. Queue offers `Start Extension Radio` for eligible extension tracks and reports whether the extension returned a playable queue.
- **Extensions Manager (`Ctrl+Shift+A` or `Extensions > Manage Extensions...`):** manages extension enable/disable, updates, local archive installs, and auto-update toggles; drives guided browser and credential sign-in flows; manages connections and secret storage backends (OS keyring, local encrypted passphrase vault create/unlock/lock, and session memory); and scrubs sensitive credential buffers immediately when closing or switching flows.

The Extensions Manager shows capability readiness, account activity, and
undelivered reports. Disabling an extension with pending work requires
confirmation. Catalogue pages indicate when the client uses standard details.

In **Extensions Manager > Manage**, choose **Grant capabilities...** to approve
an available optional capability, **Run action...** to invoke an extension's
declared action, **Copy credentials...** to copy an active account's registered
credentials between storage backends, or **Preferences...** (also available as
the **Preferences** button in the detail action bar for extensions that declare
preferences) to edit extension-global `bool`, `choice`, `int`, and `text`
preferences with inline validation, automatic saving, **Reset to defaults**, and helper
restart notices. See [Extension preferences](extensions.md#extension-preferences).

## Library and queue workflows

- Use **Library > Rating tags** to sync tags or review pending
  writes. With a Core library, the review shows intended and observed values for
  each file. Choose **Apply** or **Keep file**. A recording review can also split
  a recording match and review any resulting file corrections. Track menus offer
  preference and rating overrides, plus **Inspect conflict...** for a recording
  with personal annotations.
- Open **Library > Audio analysis > Duplicate copies...**.
  Select a group and a copy to inspect its path and audio metadata. Pin that copy
  for playback or unpin the group to restore automatic selection.
- **Queue > Restore saved queue...** lists snapshots by name,
  source, timestamp, and track count. Restore replaces the current queue.
  **Merge (play next)** preserves the current queue and inserts the snapshot in
  the play-next range. Set regular and radio backlog limits in **Playback
  Resume**.
- Live Mirror offers temporary Play Next and Add to Queue actions. Queue Diff can apply or revert selected changes,
  reset to the playlist, or fork the current queue into a new playlist. The diff
  must still match the queue and local playlist when an edit is submitted.
  **Push to Remote...** is available when queue tracks resolve to an extension
  with playlist-write access. Choose an account and a writable playlist. Review the
  destination and the proposed playlist operations before confirming. A
  changed queue or destination requires a fresh review. See
  [playlists from extensions](playlists.md#playlists-from-extensions).
- Choose a scan power or toggle **Show guessed metadata while scanning** from
  the Library menu. **MPD source...** saves a host, port, and
  music directory and imports metadata from that server. The optional password
  field masks its contents. For a Core library, rescan sources to refresh missing
  files. A legacy library can remove files already marked missing.
- **Track Info** can show the sample rate, bit depth, channel count, and codec
  as individual metadata items. The metadata list supports reordering, a custom
  separator, and fixed or justified vertical line spacing.

### Files layouts

Files is a read-only explorer: it opens, plays and queues, and never renames,
moves or deletes. Choose a layout under **Files layout** on the Layout page of
Settings, or with the three buttons at the right of the Files toolbar.

- **Places** (default) shows library folders, home, pinned and recent folders,
  the sortable details table, and a preview of the selection.
- **Columns** shows one column for each folder on the path, and a preview.
- **Covers** shows a folder tree beside cover tiles, with the folder's files
  listed below them. The arrow keys move across and between the tiles.

The side pane and the preview give way to the list in a narrow window. The
preview shows the cover, length, format, rating and library state of a file, or
a summary of a folder.

The toolbar has Back, Forward and Up. Click a folder in the path to open it, or
the empty part of the path bar to type a path. **Tab** completes a folder name
and `~` stands for home. The filter field hides names that do not match in the
open folder.

Right-click a folder to play it, queue it, or choose **Pin folder**. Folder
playback uses the tracks directly inside the folder. Pinned, recent and
expanded folders are kept in `files.state` beside the session.

### Files and library scans

Files loads a directory one page at a time and draws the first page as soon as
it arrives. When returning to a folder, Files uses the cached listing or waits
for the pages needed to restore your place before showing rows. If the selected
item has moved, Files scrolls it into view. Cached listings are checked again
in the background, and the parent folder and the selected folder are read ahead.
Sorting, filtering, panel search and selection use the complete listing. If a
page fails, choose **Retry**. A directory that changes during loading is read
again from the start.

In **View > List unsupported files in explorer**, choose whether Files
includes non-audio files such as cover images. The setting starts off
and is saved with the session. These files have document icons. You can search
for them and show them in your file manager. Playback and queue or playlist
actions use only audio files.

To locate a local track, right-click it in a track list, either Queue, or the
player bar and choose **Browse in Muzaiten Files**. To select a local file on
the desktop, right-click it in Files and choose **Show in File Manager**. This
requires D-Bus support and a running file manager that accepts FileManager1
requests. If the service is unavailable, the selection stays in Files.

In **Settings > Keybindings...**, assign Browse under Queue or Library and
Show under File explorer. Both actions start unbound. Plain `F` is free by
default. Existing custom bindings keep their meaning, including Files search.
The default panel search keys are `Ctrl+F` and `Ctrl+S`. `/` filters the open
folder.

**Library > Open library directory...** opens the system folder picker.
Choose a folder to request a scan of that folder and stay in the current
view. Cancel to leave the library untouched. In Files, **Import directory
into library** uses the selected directory.

### Queue selection and playlist order

In Queue, Shift-click selects a range and Ctrl-click toggles individual rows.
Use Shift+N or Shift+P to move the selection down or up as one block in queue
order. Drag any selected row to move the group. Release at the insertion
marker to drop it, or press Escape to cancel. The same group moves to the
top, bottom or after the playing track through the context menu. Repeated
tracks keep separate places. One Queue undo restores the previous order.

Paste inserts after the focused row, or after the row whose menu you opened.
A changed queue or an unloaded target can require selecting the rows again.
If any requested file is unavailable to the runtime, Queue Paste and Search
leave the queue unchanged.

When syncing a playlist to the Queue, Muzaiten keeps the current Queue,
playback and playlist link if the playlist contains entries but none can
be loaded. Syncing a deliberately empty playlist clears the Queue.

In an editable playlist, Shift+N or Shift+J moves all selected tracks down
one position. Shift+P or Shift+K moves them up. If any selected track is
already at that edge, the group stays put. Use `<` or `>` to move the
selection to the top or bottom, or drag a selected track to the insertion
line. The tracks keep their playlist order. Press Esc to cancel a drag.
Return to saved playlist order before moving tracks in a sorted view.

Alt+W copies the selected tracks in display order. Press `y` to insert
them after the focused occurrence in the saved order, even when viewing
tracks by date. An empty playlist accepts the first paste without a
selection. Each move or paste takes one Ctrl+Z to undo. A changed playlist
or an unavailable input can cause the runtime to refuse the edit. Imported
playlists with full history support reordering and undo. Pasting into
these playlists is unavailable.

### Playlist captions

**View > Playlist metadata display...** controls the second line in the
Playlists sidebar. **Classic** shows track counts with the last modification
time or the saved queue type. **Modified timestamp** and **Created timestamp**
show the chosen time on playlists and the save time on saved queues.
**Comment** shows playlist comments only. **None** hides the second line.
Missing values leave the line blank. Counts beside names remain visible.

Set **Date format** in local time, for example `d MMM yyyy` or
`dd/MM/yyyy HH:mm:ss`. Use `yy` or `yyyy` for years, `M` through `MMMM`
for months, `d` or `dd` for days, and `ddd` or `dddd` for weekdays.
`H`, `m` and `s` give 24-hour time, minutes and seconds. Double them for
leading zeroes. Put literal words in single quotes and double a quote
to print it. The limit is 63 UTF-8 bytes. A blank field restores
`yyyy-MM-dd HH:mm`.

Space opens the list, arrow keys move through choices and Enter selects.
Tab switches between the list and the date field. The metadata choice takes
effect immediately. Enter or leaving the date field saves a valid format.
Escape cancels the unfinished date edit. Use **View > Save layout to
config...** to write the workspace settings to the layout file.

## Scrobblers and dialogs

**Settings > Preferences & layout** (`Ctrl+,`) opens the Classic settings
window. **Appearance** groups the **Display** and **Layout** tabs.
**Queue** groups playback placement and Autoplay. Changes take effect in the
open window. Search by category or setting name, including `take over`,
`threshold`, or `history`. The sidebar and menu shortcuts share the same
editors and the same runtime state. **Scrobbling** keeps **Listening
history** and **Scrobblers** together. The built-in services show their
fixed name. Each custom service has independent inline name and URL
editors. See [desktop controls](controls.md#settings-worth-knowing) for
the numeric gestures, limits and save behavior.

- Failed reads in Library, Search, Files, Playlists, and History have a scoped
  **Retry** and dismiss control. Search and Semantic Search show runtime index
  status and explanations when available.
- **Settings > Recovery & checkpoints...** lists points and their lineage.
  Leave **Destination directory** blank for **Verify selected**. A separate
  destination enables **Restore selected** and **Verify only**. Use a fresh
  path under a private parent outside the running profile. **Parent...**
  suggests a new `muzaiten-restored` folder there. Check the path before restoring. Restoring a
  prefix requires explicit acceptance of the omitted suffix. For an existing
  installation, see [offline checkpoint recovery](cli.md#private-recovery-checkpoints).
- **Settings > Legacy library adoption...** shows status. For an existing
  bridge, **Reconcile** schedules identity reconciliation. Initial
  conversion requires the [offline bridge](cli.md#inspect-a-legacy-library).
- Source Directories warns about
  overlapping roots. **Browse...** opens native pickers for source roots, link
  roots, checkpoint destinations, and playlist imports. In the Extensions
  Manager, choose an archive directly or browse for one inside a selected
  folder.
- **Search ranking:** `Settings > Search ranking...` edits ordered criteria
  and exclusions. Enable criteria individually and move them up or down.
  Preferred directory accepts a path. Exclusion globs can match paths or any
  search field. The Search summary shows index status and hidden matches.
- Use **Radio > Radio customization...** to create and manage profiles, import
  and export JSON, edit scoring weights and session decay, or adjust the
  Library and Radio shuffle percentages. Profile edits support undo and redo. Taste Profile lists
  imported seeds and shows the active one. Genre Curation's Vocabulary tab
  can be filtered by genre, canonical name, status, sample artist, or flag.
  Audio Analysis shows the current phase, model, DSP version, and index
  maintenance status, and offers Background, Balanced, and Turbo power. Enable
  semantic feature generation, set an executable provider, and check its model
  information before requesting a download.
- Last.fm uses a username, API key, and API secret.
  Destination rows show connection health and offer private storage migration
  or resuming delivery when available. History Forget can also remove matched
  imported listens.
  The vault passphrase has a separate protected field from the service token
  or API secret.


- **Dual History and Scrobblers presentation:** clicking `History` in the NavigationBar opens the tabbed in-window workspace view (`Listening History` and `Scrobblers`), while selecting `History > Listening history...` or `History > Scrobblers > Manage scrobblers...` from the Menu bar opens the same tabbed UI as an in-window Umber modal overlay. Both surfaces share live runtime IPC controls: a sticky multi-select `Destination` filter menu, footer actions (`Scrobble selected`, `Forget track's listening behavior...`, `Retry pending`, `Clear backlog`, `Refresh`), inline-editable Scrobbler Name and URL fields, `Add server...`, `Last.fm API settings...`, offline-mode toggling, credentials and connection testing, pending counts, and listening-history backfill controls.
- **Retry pending** asks enabled servers in the current filter to retry.
  Disabled servers keep their queues. Turn off Offline mode before retrying.
  A request can be accepted while an upload is already in progress. Check
  pending counts in **Scrobblers** to track delivery.
- **Clear backlog** discards pending deliveries for the destinations in the
  current filter, including disabled servers. **Show all destinations** includes
  every listed server. Local listens and sent records stay intact. Wait for the
  confirmed count in History. If a destination disappears, check the filter
  before trying again.
- Server switches and **Offline mode** show the last confirmed settings.
  Clicking again while a change is pending reverses the request. A refused
  change displays an error. Check the settings after a disconnect before
  assuming delivery has stopped.
- While status refreshes, the list shows the last confirmed servers.
  Only a complete status response replaces the list. If a read fails,
  retry it before editing a server.
- Click a custom server name or URL to edit it. Enter or clicking outside
  the field submits the changed value alone. Escape cancels. The editor
  follows the server through reordering. If the server disappears, the
  connection changes or someone edits the same field, check the server
  again before retrying.
- In either **Scrobblers** tab, click the trash icon beside a custom server
  to review its name and pending listen count. **Remove** permanently discards
  those pending listens, the server’s delivery records and any saved access
  token. Your local listening history stays intact. To pause delivery and
  keep the server, turn off its switch instead. Built-in destinations cannot
  be removed.
- **Cancel** is selected when the prompt opens. Press Enter or Escape to
  cancel, or use Tab to select **Remove** and Enter to confirm. If the server
  changes or the runtime reconnects, check the destination again before
  retrying. Wait for the runtime to confirm removal.
- History loads when either surface opens or the active tab changes. The
  workspace and modal keep their own tabs, filters and selections. The
  **Destination** filter scopes the delivery status shown on each row.
  Plays you have never sent to those destinations remain visible. Use
  **Refresh** to retry a failed load.
- Use Shift to select a range or Ctrl to toggle individual listens. Choose
  only locally recorded plays for **Scrobble selected**. Imported listens
  are ineligible. Each play keeps its original time and track details,
  including repeat plays of the same recording. Only enabled destinations
  in the filter receive new deliveries. **All destinations** includes all
  enabled servers. Pending and sent pairs are skipped. The confirmation
  counts newly queued deliveries, so one play queued to two servers counts
  as two. Offline mode keeps them pending. If a play or destination is
  unavailable, refresh and check the selection before retrying.
- **Forget track's listening behavior...** requires a single loaded listen
  with a track path and opens a confirmation.
- **Desktop dialog suite:** modal sheets and dialogs cover Preferences and Settings (workspace layout, visual theme, audio output and playback options, library roots and scanning, artwork resolution and cache budget, radio tuning), Keybindings (`Settings > Keybindings...`, editing `[navigation]`, `[queue]`, `[library]` — including active Library panel traversal precedence and returning an explicit `focus-order` override to automatic — and `[explorer]` presets and overrides saved to `keybindings.dsl`, plus read-only reference tabs for Search and Playlists), Panel Order (`View > Panel order...`, reordering and toggling Library panes while surfacing any overriding keyboard `focus-order`), Extensions Manager (sign-in and credential vault), Track Details/Properties, Track Information Panel configuration, Listening History Statistics, Review Queue/Playlist Diff, Customize Tabs, Add to Playlist, real text-input prompts (`New Playlist`, `Rename Playlist`, `Save Queue As`), and About.

Open sheets, dialogs, and popovers capture pointer and keyboard input. Escape
closes the frontmost overlay and returns focus to the control that opened it.

### Menus and playback controls

Press **F10** to open the menu bar. **Left** and **Right** switch menus. With a
compact or hidden menu bar, F10 opens the menu list instead. Select a menu and
press **Right** or **Enter** to open it. The saved layout stays unchanged.

Press **Shift+F10** or the **Menu** key for the focused item’s context menu.
**Alt+Down** opens the root selector in Files or the destinations menu on the
Extensions tab. With the heart button focused, Shift+F10 opens its preference menu.

Use **Up** and **Down** to move between enabled items, **Home** and **End** to
jump to the first and last items, and **Enter** or **Space** to select.
**Right** opens a submenu. **Left** returns to its parent. **Escape** closes one
level at a time and returns focus to the originating control. Workspace
shortcuts stay inactive while a menu is open. Outside menus, explicit workspace
bindings take precedence and active text composition keeps its keys.

From a list, press `Tab` or `Shift+Tab` to move through the visible player
controls in either direction. An accent outline shows which control has
focus. Press `Enter` or `Space` to activate a button. On the seek bar, use
`Left` or `Down` to go back five seconds and `Right` or `Up` to go forward
five seconds. `Home` and `End` seek to the start and end. Seeking requires a
playing or paused track with a known duration.

Press `Escape` or continue past the last control in either direction to
return to the same pane and selection. Editors, open menus and dialogs
keep their own keys. Search keeps `Tab` for marking results, and assigned
shortcuts take precedence when entering the player.

**Stop After** is available from Playback and by right-clicking the player timeline.
Both offer 15 or 30 minutes, 1 or 2 hours, the current song, or 3, 5, or 10 songs.
Choose `Custom…` to type a whole number from 1 to 1440 minutes or 1 to 999 songs.
The arrow keys and stepper change the value by one. Press `Tab` to choose a
condition, including `Current album` and `End of queue`. Press `Enter` or
click `OK` to apply it. An armed timer shows the remaining time or songs in
the player bar. Click the indicator or choose `Cancel Stop after` to clear it.
Song counts advance on natural finishes.

### Keyboard shortcuts

In **Settings > Keybindings...**, select an action and choose **Add key** for
one keystroke or **Add chord** for two. To use a chord, press its second key
within 1.2 seconds of the first. Press Escape to stop recording. Click a
shortcut’s **x** to remove just that shortcut. Each action accepts up to six
shortcuts.

If another action in the same scope owns a shortcut, **Keep** leaves it there.
**Reassign** transfers only that shortcut. A single key cannot also start a
chord in the same scope. A local shortcut cannot take a key used by Navigation.
**Reset to preset** restores the selected action. **Restore Queue defaults**,
for example, restores the whole Queue scope. Each completed change writes
`keybindings.dsl` immediately. If storage fails, the previous bindings
stay active and the editor reports the error. Demo edits stay in memory.

The regular and compact menus and row context menus show shortcuts for the
focused pane. A hint describes the command after you dismiss the menu. For
example, in Queue, `Ctrl+N` moves down and `Alt+Enter` opens Properties. In
Search, `Alt+Enter` plays the selected results. Use the Navigation tab in
**Settings > Keybindings...** to check your view shortcuts. The Global tab
lists commands available outside text editors in the current view.

With focus on playlist items, `S` cycles through newest additions first,
oldest additions first, and saved playlist order. Equal dates use the saved
position as the tie-breaker. The order affects the display only. Focus and
marks stay with the same items, including repeated tracks. Return to saved
order before moving items. In the playlist sidebar and saved queue previews,
`S` keeps its shuffle fallback. An explicit Navigation binding for `S` takes
priority over both fallback actions.

Page Up and Page Down use the size of the focused pane and the current zoom.
In Queue, the Library sidebar queue, Library tracks, Playlists and Files,
a page keeps one row in common when possible. With 25 full rows visible,
Page Down advances 24 rows. Hold Shift to extend a selection from its anchor.
In the Library, paging the artist list or album grid leaves the track cursor
alone. Search pages by whole result cards. Extension catalogues follow the
displayed rows and account for cards, headings and the visible detail header.

Escape goes back one visit in the catalogue. An open popup, active text
composition or focused search field takes Escape first. Press Escape again
after leaving the field to go back. At the start of the history, Escape
keeps the catalogue open. Alt+Right still goes forward.

Per-scope keybindings are stored in `keybindings.dsl` (`[navigation]`, `[queue]`, `[library]`, `[explorer]`) and dispatched according to the active view and focused pane so scope bindings (such as `Space`, `n`, `s`, `/`, `a`, `q`) never collide with global shortcuts. `Settings > Keybindings...` edits all four scopes and per-scope presets (`dired_hjkl`, `vim`, `dired`).

In Library, **Previous panel** and **Next panel** (`h` and `l` by default)
follow **View > Panel order...** and skip hidden panes. Each pane keeps its
focus and scroll position. Music Explorer hides Tracks.

An explicit `focus-order` in the `[library]` section of `keybindings.dsl`
takes precedence, even when the list matches the original order. This
includes an order imported from `mainPanel.focusOrder`. Both editors show
which order is active. To follow the layout again, choose **Follow Panel
Order** on the Library tab of **Settings > Keybindings...**. You
can also write `focus-order auto` or remove the line. Other bindings stay
intact. Changing panel positions preserves an explicit keyboard order.

| Scope / Key | Default action |
|-------------|----------------|
| `1`..`5` (navigation) | Switch to Queue, Library (press again for Music Explorer), Playlists, Search, Files (press again to switch between the last library folder and the last folder outside it) |
| `6` / `7` | Switch to History / Extensions view |
| `o` (navigation) | Find the playing or paused track at its source, regardless of the highlight |
| `Ctrl+O` (navigation) | Find the highlighted track at its source, even when playback is stopped |
| `r` / `s` (global fallback) | Cycle Repeat / Shuffle when the active scope leaves the key free |
| `[` / `]` | Previous / Next track |
| `/` (Files) | Filter the open folder by name (`Enter` returns to the list, `Esc` clears the filter) |
| `Ctrl+L` / `Alt+Up` (Files) | Type a folder path (`Tab` completes it) / open the parent folder |
| `/` (Library, Queue, Playlists), `Ctrl+S` or `Ctrl+F` | Open on-demand bottom `PanelSearchBar` (`Alt+N`/`Alt+P` or `Enter`/`Shift+Enter` next/prev match, `Esc`/`Ctrl+G` close) |
| Library (`dired_hjkl`) | `h`/`l` step focus across visible panels (following `View > Panel order...` unless `[library] focus-order` is explicitly set), `j`/`k`/`n`/`p` move, `m`/`M`/`u`/`U` mark/unmark, `Space` enqueue, `Alt+Space` play next, `Enter` play now, `Shift+N`/`Shift+P` reorder only in the focused queue sidebar, `q` focus queue, `a` add to playlist |
| Queue (`dired_hjkl`) | `j`/`k`/`n`/`p` move, `N`/`P`/`<`/`>` reorder, `m` play next, `Ctrl+W`/`Alt+W`/`y`/`Ctrl+Shift+V` cut/copy/paste, `u`/`Ctrl+Z`/`Ctrl+R`/`Ctrl+Shift+Z` undo/redo, `d`/`Delete`/`Backspace` remove, `D` deduplicate, `c` clear, `x` clear play-next, `l` find highlighted track at source, `1` return to the playing row |
| Files (`vim`, `dired`, `dired_hjkl`) | Preset-driven navigation (`vim` supports `gg`/`G`, `h`/`l`/`j`/`k`, `Space` play, `q` enqueue, `p` play next, `a` playlist, `b` start dir, `~` home; `?` toggles the bottom hint bar) |
| Playlists | `h`/`Left` focus the sidebar, `l`/`Right` focus tracks, `j`/`n` and `k`/`p` move in the focused pane |
| Search | `Ctrl+A` select all results, `Home`/`End` jump to first/last result, `Ctrl+F` toggle Fuzzy matching, `Ctrl+S` toggle Semantic search, `Tab`/`Ctrl+Space` toggle row mark |
| `Ctrl+,` / `Ctrl+Shift+A` / `Ctrl+Shift+T` | Open Settings / Extensions Manager / toggle Light and Dark theme |
| `Esc` / `Ctrl+Q` | Close the frontmost overlay or search bar with Esc. Use Ctrl+Q from the workspace to quit and stop an auto-spawned runtime |
| `F12` / `F9` / `Ctrl+B` | Toggle Umber Studio / Spatial Pins / OKLCH layout boxes (when built with `MUZAITEN_UMBER_DEV_TOOLS=ON`) |

**Find track at source** in either Queue menu targets the clicked occurrence.
**Find playing track at source** in Playback and the player bar always targets
the playing track. Both shortcuts can be changed in **Keybindings → Navigation**.
If song A is playing and song B is highlighted, `o` opens A and `Ctrl+O` opens B.
Neither command starts playback or changes the Queue.

Local navigation selects the exact track in its Library release. For service
tracks, the runtime verifies the Queue occurrence, account and album link
before opening that release in the extension catalogue. An absent, stale or
ambiguous target displays a notice. Text editing and input composition keep
priority over these shortcuts.

Removing a preset key disables it in that scope. Assigning the key to a
different action runs that action. Queue and Library search fields use the
configured **Close search**, **Next match** and **Previous match** keys.
Printable keys enter text. During composition, `Esc` cancels the composition
first. In Search, `Ctrl+A`, `Home` and `End` target results even while typing.
With either the query field or the results focused, `Enter` appends the
selection in order, including repeated tracks. `Alt+Enter` also starts
playback at the first new queue entry. Wait for the results to load and
finish composing text before using either command.

In Files, `i` imports the selected directory. Selecting a file or clearing
the selection leaves the library unchanged. Use the background context menu
to import the current directory.

Playlists opens with focus on the sidebar. Click a row or use the pane keys
to change focus. In the sidebar, `Space` appends the focused playlist or
saved queue and `Enter` plays it from the start. Hold Shift while moving to
extend the selection across expanded groups. `Ctrl+D` or `Delete` asks
before deleting selected entries. In the track pane, `Space` appends the
selected tracks, `Enter` plays from the focused track, and `Ctrl+D` or
`Delete` removes selected playlist items. Saved queue tracks are read-only.

In Queue and editable playlists, `Ctrl+W` needs a path and a removal identity
for every selected track. If a track is unresolved or outside the loaded
queue window, Cut leaves the selection and the track clipboard intact.

## Umber Studio, Inspector, and Spatial Pins

When built with `-DMUZAITEN_UMBER_DEV_TOOLS=ON` (the default for local development builds; set `OFF` for release packaging), `muzaiten-umber` links `libumber_studio`, `libumber_inspector`, and `libumber_autopsy` directly so live layout inspection, theme tweaking, and visual bug reporting work inside the running client:

- **Umber Studio (`F12` or `--studio`):** opens a docked, floating, or popped-out OS Studio window with four tabs (`Element`, `Theme`, `Layout`, `Inspector`, selectable via `--studio-tab`). Studio supports picking any Gishur element with breadcrumb trails, live color overrides with undo/compare, layout toggles, frame-size presets (`Full`, `1440x900`, `1280x800`, `1024x640`, `412x892`), and on-demand UMBF captures written to `$XDG_CACHE_HOME/muzaiten/umber/studio-capture-NNN.umbf`.
- **Layout boxes (`Ctrl+B` or `--studio-boxes`):** renders persistent OKLCH color-coded Gishur layout boxes over the live workspace.
- **Umber Inspector (`--inspector` or Studio's `Inspector` tab):** overlays draw boxes, lenses, GPU/CPU heatmaps, frame totals, and event counters over the rendered frame.
- **Spatial Pins (`F9`):** toggles pin visibility and arms node-anchored pin mode (pressing `F9` again hides all pin overlays and disarms). Clicking any element drops a pin anchored to its Gishur node and opens an inline wrapped note card (`Enter` saves, `Shift+Enter` inserts a newline, `Ctrl+V` pastes clipboard text, `Esc` closes) that captures keyboard and pointer input while open. Existing pins in `$XDG_STATE_HOME/muzaiten/umber/pins.json` (or `--pins <path.json>`) are loaded automatically across restarts without showing the overlay until `F9` or `--pins` is used, saved atomically (preserving unsaved notes to a sibling `pins-unsaved-*.json` recovery file on external conflicts and refusing to overwrite unreadable files), and each capture writes a unique lossless image (`pin-NN-YYYYMMDD-HHMMSS.jxl`) paired with a self-contained UMBF archive (`pin-NN-YYYYMMDD-HHMMSS.umbf`) in the same directory.

## Lossless JXL and PNG capture

Offscreen screenshot capture (`--capture`, `--offscreen-shot`, or `--capture-png`) dispatches encoding from the output file extension:

- **`.jxl`**: mathematically lossless JPEG XL via `libjxl` (`uses_original_profile`, lossless frame flag, distance `0.0`, effort `5`, threaded via `libjxl_threads`). Spatial pins default to `.jxl` (`pin-NN-YYYYMMDD-HHMMSS.jxl`) for compact, bit-exact captures.
- **`.png`** — lossless 8-bit RGBA PNG via `libpng`, useful for direct viewing in browsers and standard image viewers.

Pass `--dump-umbf <path.umbf>` alongside or instead of an image path to export a self-contained Umber UMBF v4 scene archive (commands, layout geometry, font metrics, and embedded images). In `auto` backend mode, add `--wait-vulkan` to wait for asynchronous Vulkan initialization to complete before capturing the final frame.

```sh
# Capture a lossless JPEG XL frame of the Library view
muzaiten-umber --demo-fixture --view library --capture library.jxl

# Capture a PNG frame after Vulkan handoff plus a UMBF v4 scene dump
muzaiten-umber --demo-fixture --view queue --wait-vulkan --capture queue.png --dump-umbf queue.umbf
```

## `muzaiten-runtime` IPC v2

`muzaiten-umber` communicates with `muzaiten-runtime` over newline-delimited JSON messages on the profile's `AF_UNIX` socket using protocol version `2` (with 2 MiB outbound/reply buffer caps). `muzaiten-runtime` links the headless native-codec `muzaiten_artwork` library (`libpng`, `libjpeg-turbo`, built-in BMP, and optional `libwebp`, `libjxl`, `libtiff-4`, `giflib`) and hosts `LibraryReader`, a resident `SearchWorker`, and `ArtworkCache` directly on the runtime side with no `Qt6::Gui` or `Qt6::Widgets` dependency.

On handshake, `hello` and `runtime-info` advertise `protocol_version: 2` and `v2_capabilities`:

`library`, `search`, `artwork`, `playlists`, `files`, `history`, `history-local-scrobbles`, `scrobble`, `scrobble-threshold`, `ratings`, `extensions-catalogue`, `radio`, `timebase`.

Clients subscribe to push deltas across 11 domains via `subscribe`:

`queue`, `playback`, `milestones`, `prompts`, `library`, `search`, `artwork`, `playlists`, `scrobble`, `extensions`, `radio`.

### Protocol highlights

- **Request-ID multiplexed IPC:** requests carry an opt-in `request_id` (advertised via `multiplexed_requests` on `hello`/`runtime-info`) so replies correlate out-of-order without head-of-line blocking behind slow reader, artwork (up to 32 concurrent in-flight requests), or extension queries while preserving FIFO ordering when `request_id` is omitted.
- **Authoritative live track-advance sync:** `status` and `playback` deltas carry current track metadata from `PlayerCore::currentTrack()`, firing on track change, metadata update, and duration change with generation-guarded current artwork updates and a monotonic `timebase` snapshot (`PlayerCore` anchor position, timestamp, and playback rate) for 60 fps seek-bar interpolation without polling.
- **Uncapped list queries and viewport-sliced queue:** runtime list RPCs accept `limit: 0` for unbounded reads while `queue` and `queue-slice` support `offset`, `limit`, and `around_current`; `status` exposes `dynamic_queue_has_more`/`loading`/`generated` and `active_jobs`, and `trackToJson` includes `duration_ms`, top-level `occurrence_id`, audio format fields, ratings, flags, artwork keys, and extension metadata sparsely.
- Queue edits use `expected_queue_revision`. Removal and move requests
  identify every selected occurrence. Insert and move requests specify
  `before_start` or an `after_occurrence` anchor. For queues over 512 items,
  the desktop can fetch missing rows or anchors across up to 64 windows
  within five seconds. A change in connection, Queue revision or runtime
  incarnation invalidates the whole edit.
- Active-track status, track details and queue rows can carry `entity_links.artist` and `entity_links.album`. Pass the published object as `target` to `extension-catalogue-detail` with the track's `occurrence_id` and `field` (`artist` or `album`). The reply opens a route at the detail result. `extension-radio-start` takes `occurrence_id` and the row's `extension_radio` target, switches the queue to the seed row immediately, and replies with `pending: true` and `request_id` while `status.queue_radio_start` (and `dynamic_queue` events) tracks pending or failed state (`null` when idle). `queue-radio-cancel` (optional `id`) cancels an in-flight start and restores the previous queue when unedited. Both start commands validate the target against the current extension connection.
- **Core playlist writes** accept an ordered array of library file paths in
  `paths` for `playlist-create` and `playlist-add-items`. Every occurrence
  gets a separate ID, including repeated files. An invalid, unavailable or
  ambiguous file rejects the entire edit. Omit `paths` or supply an empty
  array to create an empty playlist. Playlist undo and redo belong to the
  actor that submitted the edit.
- **Album playlist writes** use the same two commands when `library-albums`
  advertises `playlist_editions`. Supply `albums` in the intended order using
  exact `selection_key` values and a parallel `album_artists` array from those
  rows. Legacy libraries group each title by album artist. Include
  `store_generation`, the album page's `revision` as `library_revision` and,
  for append, the selected playlist's IDs and the playlist list's `revision`
  as `playlists_revision`. Leave out `paths` and `tracks`. The matching reply
  confirms the playlist and the number of tracks added.
- **Resident library search:** `search-query` runs against the runtime's resident search index (supporting libraries of 98k+ tracks) and returns paged hits, UTF-8 byte highlight spans (`title`, `artist`, `album`, `path`), narrowing-cache state, and `timing_us` telemetry. A query sent while an earlier one is still being prepared may be answered first, so match replies by request id or `query_id`.
- **Artwork delivery** uses `artwork-resolve` for one request and
  `artwork-sync` for an ordered set of visible and anticipated items.
  Warm results can arrive in the reply. Later results use client-specific
  `artwork-ready` events. The runtime prioritizes the playing track and
  preserves demand order within a priority. The request key identifies the
  consumer. An optional generation distinguishes successive requests.
  The local delivery path names a content-addressed JPEG or PNG under
  `artwork-v2/`. Clients without shared storage can request
  `delivery=base64` from `artwork-resolve`. A forced check revalidates
  the source. A temporary failure permits retry.
- **Cache cleanup** reports local completion through `cleared`.
  `extension_requests_sent`, `extension_requests_deferred` and
  `extension_requests_unavailable` count extension cleanup requests.
  Sending a request does not establish that the extension has finished.
  See [artwork storage](state-and-paths.md#artwork-cache).

- **Saved playlist artwork** uses the observed revision. The
  `observed-playlists` export action accepts the default `private` profile or
  `sharing`. Every share excludes private image evidence. Public assertions
  requiring personal origin information are omitted unless the sharing
  request includes `include_personal=true`. The `coverage` counts distinguish
  matched, unbound, ambiguous, pending and excluded occurrences. Large
  exports require a new file path and the exact revision. Export reads
  held evidence without asking a provider to fetch images.

An Umber instance keeps its IPC identity through socket reconnects and allocates
increasing command IDs when issuing transport and queue actions. Cover artwork
stays visible during background revalidation and while a replacement decodes.
An explicit cache clear removes the materialized files and requests fresh covers
for the visible items.

- **Bounded playlist paging** keeps `playlists-list` and `playlist-tracks`
  replies inside the runtime's IPC outbound and ready-reply byte limits
  (4 MiB by default) even when playlists and items carry full 64 KiB comments
  or heavily JSON-escaped text. Both commands accept optional `offset`
  (default `0`) and `limit` (`playlists-list` defaults to `0`, meaning
  unbounded by item count. `playlist-tracks` defaults to `500`, with `0`
  requesting all remaining items). The runtime measures the actual compact
  UTF-8 JSON response bytes (including JSON escapes, framing, `request_id`,
  and playlist metadata) and ends a page before exceeding its per-reply byte
  budget (half of the active IPC cap minus framing margin), while always
  admitting at least one entry when entries remain at `offset`. Both replies
  return `revision`, `total_count`, `offset`, `limit`, and `has_more`.
  `playlist-tracks` also includes `playlist` and the full-playlist
  `playlist_basis` on every page. When `has_more` is true, continue from
  `offset` plus the returned array length while checking that `revision`,
  `total_count`, and (for `playlist-tracks`) `playlist_basis` stay constant,
  restarting from `offset: 0` if a concurrent edit changes them. Umber
  automatically follows `has_more` across pages for `playlists-list` and
  unbounded (`limit: 0`) `playlist-tracks` reads, staging entries until the
  final page completes without exposing partial playlists or losing comment
  bytes.
- **Playlist moves and insertions** use a complete `playlist-tracks` read
  (single-page or assembled across all pages with a matching `revision` and
  `playlist_basis`). Send its `playlist_basis` and its `revision` as
  `expected_playlist_revision`, with `store_generation` from the connection.
  `playlist-move-items` accepts the complete new order as `occurrence_ids` for
  Core or `item_ids` for a legacy library. `playlist-insert-items` takes
  ordered `paths` and one `after_occurrence_id` or `after_item_id`. An
  explicit null anchor is valid only for an empty playlist. Repeated files
  acquire distinct IDs. Older clients can use `playlist-reorder-items` and
  `playlist-add-items` without these preconditions. The runtime checks any
  supplied expected revision.

### IPC v2 command families

| Domain | Commands |
|--------|----------|
| Library | `library-artists`, `library-albums`, `library-tracks`, `library-track-details`, `library-roots-list`, `library-scan-start`, `library-scan-status`, `library-scan-cancel` |
| Search | `search-query`, `search`, `search-status`, `search-rebuild` |
| Artwork | `artwork-resolve`, `artwork-sync`, `artwork-cache-status`, `artwork-cache-set-budget`, `artwork-cache-clear` |
| Queue & transport extras | `queue-play-next`, `queue-deduplicate`, `queue-collapse-play-next`, `queue-set-autoplay`, `queue-set-autoplay-source`, `queue-set-live-mirror`, `queue-load-more`, `queue-playlist-diff`, `queue-playlist-sync`, `stop-after-set`, `shuffle-percent` (alongside v1 transport, `queue`, `queue-slice`, `repeat`, `shuffle`, `undo`/`redo`) |
| Playlists & queue snapshots | `playlists-list`, `playlist-tracks`, `playlist-create`, `playlist-rename`, `playlist-delete`, `playlist-edit-comment`, `playlist-add-items`, `playlist-remove-items`, `playlist-reorder-items`, `playlist-move-items`, `playlist-insert-items`, `playlist-play`, `playlist-enqueue`, `queue-snapshots-list`, `queue-snapshot-tracks`, `queue-snapshot-restore`, `queue-snapshot-save-as`, `queue-snapshots-remove` |
| Files | `files-roots`, `files-list`, `files-import-directory` |
| History & scrobblers | `history-list`, `history-stats`, `history-scrobble-selected`, `history-forget-behavior`, `scrobblers-status`, `scrobblers-set-offline`, `scrobblers-set-threshold`, `scrobbler-remove`, `scrobbler-retry-pending`, `scrobbler-clear-backlog` |
| Legacy settings export | `ui-legacy-settings-export` (read-only snapshot of Qt `state.sqlite` keybind and view settings for one-time client migration) |
| Ratings & track flags | `rate-album`, `track-flags-get`, `track-flags-set` (alongside `rate` and track preferences) |
| Extensions catalogue, sign-in, vault & preferences | `extension-catalogue-open`, `extension-catalogue-browse`, `extension-catalogue-search`, `extension-catalogue-detail`, `extension-catalogue-close`, `extension-catalogue-action`, `extension-catalogue-direct-action`, `extension-accounts-list`, `extension-account-switch`, `extension-signin-begin`, `extension-signin-view`, `extension-signin-answer`, `extension-signin-launch`, `extension-signin-cancel`, `extension-vault-status`, `extension-vault-select-backend`, `extension-vault-open`, `extension-vault-lock`, `extension-settings-get`, `extension-settings-set` |
| Radio | `extension-radio-start`, `queue-radio-cancel`, `radio-status`, `radio-toggle`, `radio-refresh`, `radio-config-set` |

`files-list` lists one directory, from the catalogue (`mode: "library"`) or
from disk (`mode: "system"`). With `page_entries: true`, directories, other
files and tracks share one cursor of at most 500 rows, and the reply carries
a `listing_key` that covers every row and its order, apart from the radio
marks `is_radio_pick` and `is_generated`.

- Send `basis` with the `listing_key` of an earlier page to read further pages
  from the same snapshot. When the runtime no longer holds it, the reply comes
  from a fresh read with the current `listing_key`. Restart if the key differs.
- Offset 0 without `basis` always reads the directory. Add `if_key` with a
  known `listing_key` to receive only `mode`, `directory`, `listing_key` and
  `unchanged: true` when nothing changed.
- Each track has `in_library`, omitted when the catalogue cannot be read, and
  `file_size` in bytes when it is known.
- A file whose size or modification time differs from its last scan keeps
  `in_library` but shows no recorded tags until the next scan.
- `offline: true` means the directory could not be read from disk and the rows
  come from the catalogue. Without catalogue rows the request fails with code
  `not-found` or `unreadable`. A disk that gives no answer in 10 seconds counts
  as unreadable.
- Entry pages add `track_count` and `representative_path` to a directory when
  the catalogue can count the tracks beneath it.
- The entry page at offset 0 has a `summary` of the audio files directly in the
  directory: `track_count`, `dir_count`, `other_count`, `duration_ms`,
  `size_bytes`, `in_library_count`, `representative_path` and `average_rating`
  (0 to 100). It includes `title` (the album), `artist`, `year`, `codec`,
  `sample_rate_hz` and `bit_depth` only when every file agrees.

`history-list` returns each play's `locally_recorded` flag, time, track
and deliveries. With `delivery_scope_only: true`, destination IDs limit the
delivery details on each row. The page includes unowed listens. By default,
destination IDs filter the listens themselves to those owed to any named
destination.

Use the `history-local-scrobbles` capability for **Scrobble selected**.
Send `history-scrobble-selected` with the current `store_generation`,
`destination_ids` or one `destination_id`, and exactly one list of listens.
Use positive numeric `ids` for legacy History and public `listen_ids` for a
selected generation. Keep the generation from the read. A stale generation,
unknown or imported listen, disabled or missing destination, or storage
failure rejects the whole request. The runtime resolves original times and
track snapshots from History. Caller-supplied metadata is ignored. A request
can contain up to 5,000 listens and 50,000 listen-destination pairs. Split
larger selections into separate requests. The reply echoes the distinct
`destinations` and reports newly queued pairs in `marked`. A zero count
means no new deliveries. Upload completion is separate.

`scrobbler-clear-backlog` takes a nonempty `destination_ids` array or a
single `id`. Repeated IDs count once. Umber sets `require_configured` to true
so a missing or retiring destination invalidates the entire operation. Omitting
this flag allows maintenance clients to clear orphaned deliveries. Success
returns the distinct `destinations` in request order and a nonnegative `cleared`
count. Read `scrobblers-status` for current per-server counts.

`scrobbler-retry-pending` accepts the same explicit array or singleton. An
empty scope, an unknown or retiring destination, Offline mode, or a selection
with no enabled server fails before dispatch. The response echoes the distinct
`destinations` and lists `enabled_destinations` separately. `retried: true`
acknowledges a retry request. Each worker checks its credentials and any
upload in progress. A `scrobble` event with the `backlog` key signals a change
in delivery state. Read `scrobblers-status` for updated counts.

`scrobblers-set-threshold` is an administrative command (advertised via the
`scrobble-threshold` capability in `v2_capabilities`) that updates the listen
threshold policy used by `ListenTracker`. Send integral `scrobble_percent`
(`1` to `100`) and `scrobble_min_secs` (`1` to `3600`). A track counts as
listened once playback reaches `min(duration * scrobble_percent / 100, scrobble_min_secs)`
in seconds. The defaults are 50% and 240 seconds. Tracks of unknown duration use
`scrobble_min_secs`. Invalid values or storage persistence failures reject the
request without mutating the active policy. Each play freezes the policy active
when it starts across duration updates and resumes, so edits apply starting on
the next track without duplicating resumed listens or reinterpreting historical
listens and delivery backlogs. Successful writes publish a `scrobble` domain
event with the `threshold` key carrying the updated `scrobble_percent` and
`scrobble_min_secs`, which are also echoed in the reply and in
`scrobblers-status`.

See [CLI reference](cli.md) for managing `muzaiten-runtime` from the command line (`muzaiten runtime start|status|stop`) and [Runtime state and paths](state-and-paths.md) for the complete directory layout.
