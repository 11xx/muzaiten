# Desktop diagnostics and capture

## Accessibility and local automation

On Linux, the native accessibility bridge uses libsystemd and the atspi-2 headers.
Visible controls expose names, roles, bounds, selection and keyboard focus. A
modal surface owns the accessible controls until it closes. Text that the frame
draws and no control names is read from the drawing commands. It becomes the
description of its row or control, or a label in its panel, so a screen needs no
code of its own for it. Windows that can show a password or token are left out.
An unregistered desktop does not build a control tree unless an agent connection was requested.

The demo fixture skips ordinary session persistence. Explicit image and
scene captures still write files.

The optional json-c transport accepts Mahaf desktop protocol requests. Enable
it explicitly on a new instance with an unused absolute socket path in a private
directory. The socket has mode 0600 and accepts local peers with the same user
ID. A connected agent can use the controls of this instance, including actions
with persistent effects. Use the offline demo for automation experiments.

```sh
dir=$(mktemp -d "$XDG_RUNTIME_DIR/muzaiten.XXXXXXXX")
muzaiten gui --demo-fixture --no-start-runtime --no-tray --view queue --protocol "$dir/gui.sock" &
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

## Lossless JXL and PNG capture

Offscreen screenshot capture (`--capture`, `--offscreen-shot`, or `--capture-png`) dispatches encoding from the output file extension:

- **`.jxl`**: mathematically lossless JPEG XL via `libjxl` (`uses_original_profile`, lossless frame flag, distance `0.0`, effort `5`, threaded via `libjxl_threads`). Spatial pins default to `.jxl` (`pin-NN-YYYYMMDD-HHMMSS.jxl`) for compact, bit-exact captures.
- **`.png`**, lossless 8-bit RGBA PNG via `libpng`, useful for direct viewing in browsers and standard image viewers.

Only development builds with `MUZAITEN_UMBER_DEV_TOOLS=ON` support scene dumps. Pass `--dump-umbf <path.umbf>` alongside or instead of an image path to export a self-contained Umber UMBF v4 scene archive (commands, layout geometry, font metrics, and embedded images). In `auto` backend mode, add `--wait-vulkan` to wait for asynchronous Vulkan initialization to complete before capturing the final frame.

```sh
# Capture a lossless JPEG XL frame of the Library view
muzaiten gui --demo-fixture --view library --capture library.jxl

# Development build only, PNG and UMBF after Vulkan handoff
muzaiten gui --demo-fixture --view queue --wait-vulkan --capture queue.png --dump-umbf queue.umbf
```

## Time a desktop launch

`muzaiten gui --startup-probe [--samples N] [--input] [--json]` measures
Umber startup and exits. Use an isolated profile with no desktop owner.
The probe needs an interactive presentation host and a live runtime. It
refuses demo data and capture modes. It takes the desktop lock even with
a dummy video driver.

```sh
muzaiten --state-root /path/to/isolated-profile gui --startup-probe --samples 3 --input --json
```

The launcher runs 1 to 20 sequential samples, defaulting to one. Each
records `runtime_ready`, `first_frame`, `frame_event_loop_ready` and
`first_meaningful_frame`.
The first frame can appear while the runtime is still loading content.
`--input` adds a synthetic pointer movement and records `first_input_handled`.
JSON includes individual `samples`,
the median `runtime_ready` time in `median_ms` and per-phase medians in
`median_phases_ms` for phases successful across all samples.
The launcher owns `--samples`. A direct build-tree `build/muzaiten-umber`
probe accepts `--startup-probe` and `--input` for a single run.

### Rendering and logging

Use `muzaiten gui --open-dialog playback-profile` to start in a dialog.
`--adaptive-glass` or `MUZAITEN_ADAPTIVE_GLASS=1` enables automatic quality
adjustment. `--glass-mode full|reduced|fallback` sets the quality explicitly.
`MUZAITEN_VK_PRESENT_MODE=fifo|mailbox` overrides `MUZAITEN_VK_VSYNC`.
Use `--verbose` for diagnostics and `--debug-telemetry` for saved event
logs. `MUZAITEN_LOG` selects log categories, `MUZAITEN_STARTUP_TIMING=1`
enables runtime startup timing and `MUZAITEN_ARTWORK_TIMING=1` controls
desktop artwork timing. Review logs and captures before sharing.

## Time playback from request to first sound

Use `muzaiten playback-timing --last --json` for the latest playback
attempt. Omit `--last` to list retained attempts. To follow a particular
play, use the correlation returned by the playback command.

```sh
muzaiten playback-timing --correlation attempt-1 --wait first-audio-rendered --timeout 15000 --json
```

Replace `attempt-1` with the actual identifier. A wait follows one attempt
even if another track starts. A failed stage, unknown attempt or expired
deadline returns a nonzero status.

Capture the headless runtime's standard error directly. Use an isolated
test profile with an enabled service and no running owner. In Bash, start
the runtime in the foreground.

```bash
MUZAITEN_STATE_ROOT=/path/to/isolated-profile MUZAITEN_PLAYBACK_TIMING=1 \
  muzaiten runtime 2> >(grep '^playback ' > playback.log)
```

In a second terminal, use the same profile with `muzaiten gui --attach-runtime`.
Play a service track, then activate the same queue row again for a repeat
with the helper still running. After detaching, `muzaiten runtime stop`
with the same isolated profile ends the capture.

Each line contains `playback`, milliseconds on Linux's shared
`CLOCK_MONOTONIC` clock, the process (`host` or `ext:<extension id>`), a
correlation token, a stage name, and a success flag (`1` or `0`).
The host passes the switch to each helper and forwards complete timing
records from its stderr.
Sort by timestamp when reading across processes, since a pipe can delay
delivery. The host stamps `resolve-dispatch` after it queues the write.
A fast helper can stamp `resolve.received` before that host timestamp.
Both events fall between `resolve-link` and `resolve-reply`.
This command also prints the gap in milliseconds from the
preceding record. Restrict the comparison to the tokens for one attempt
when several requests overlap.

```sh
LC_ALL=C sort -s -k2,2n playback.log |
  LC_ALL=C awk '{printf "%9.3f ms  %s\n", NR == 1 ? 0 : $2 - last, $0; last = $2}'
```

| Host stage | What the timestamp measures |
| --- | --- |
| `play-request` | The player receives a track start or a Next or Previous command. Queue activation, MPRIS and IPC reach the same player. Each attempt has its own `attempt-N`. |
| `resolve-link` | `attempt-N/ext:<extension id>/<wire id>` associates the attempt with a specific helper and its decimal `media.resolve` request ID. IDs are local to the helper process. |
| `resolve-dispatch`, `resolve-reply` | The host queues the request on the protocol pipe, then processes its reply or terminal failure. Both stages carry the wire ID. |
| `lease-link`, `handle-accepted` | An accepted gateway lease links `attempt-N/lease-<digest>` to the helper's gateway stages. The digest is the first 16 lowercase hex digits of SHA-256 over the UTF-8 protocol lease ID. The player accepts the resolved source for this occurrence. |
| `durable-start-submitted`, `durable-start-committed` | The player submits the playback start for durable reporting and receives the storage result. These stages apply when the extension requires admission. |
| `backend-open` | GStreamer begins opening the selected source. |
| `fetcher-open` | The host stream fetcher validates the network handle policy and starts the HTTP request on its worker thread. |
| `source-headers`, `source-first-buffer` | The HTTP source reports its response headers and pushes its first encoded buffer into the playback pipeline. A successful HTTP status is 2xx. |
| `fetcher-first-byte`, `fetcher-low-watermark` | The host stream fetcher receives the first body byte into its memory buffer, then reaches its time-based low watermark (or end of stream). Playback prerolls immediately without waiting for the high watermark. |
| `prepared-hit`, `opening-cache-hit` | Playback starts from an already open prepared reader or a validated encoded opening held in RAM. |
| `fetcher-continuation-stalled` | The host stream fetcher detects a stalled or prematurely terminated network continuation while buffered audio may still be playing (recorded with `0`). |
| `preroll` | The pipeline reaches PAUSED from READY with the first decoded data prepared. |
| `resume-request` | Play resumes the selected source, including a restored track that has already prerolled. |
| `first-audio-rendered` | After playback is requested, the first buffer push returns with an increased sink render count, including during the transition to Playing. This measures software rendering. The sound server and hardware can add latency before the listener hears the sample. |
| `playback-error` | A playback failure occurred after initial audio had already rendered, carrying the fixed error code in `reason`. |
| `previous-source-retired` | A previous pipeline finishes closing after a track switch. This stage is recorded for retirements taking at least 100 ms and remains attached to the previous attempt. |

Network extension streams use the host stream fetcher by default, feeding
GStreamer from a bounded per-stream memory buffer (16 MiB default) driven by
time-based watermarks. The host signals the end of a stream when the
transfer completes and all buffered bytes have been delivered. The
declared length alone does not end playback.
Set `MUZAITEN_STREAM_FETCHER=gstreamer` or
`MUZAITEN_STREAM_FETCHER=host` (or the `streamFetcher` playback profile field)
to choose the HTTP fetcher explicitly, and `MUZAITEN_STREAM_BUFFER_MB` (or
`streamBufferMb`, clamped to 1 to 256 MiB) to override the per-stream buffer
budget. Both fetchers honour seeks and positioned restores on ranged,
sequential, and unindexed streams: when the demuxer cannot execute a native
flushing seek (such as push-mode WebM without `Cues` or a sequential stream
whose container index sits beyond the retained buffer), the audio sink drops
pre-target decoded buffers and adjusts its segment to start at the target
timestamp without issuing `Range` requests on sequential handles. Tracks that
used the audio-skip fallback advance to a prepared next track on end-of-stream
rather than arming an in-pipeline gapless handoff; natively sought tracks
retain gapless handoff.
The playback profile `openingCacheMb` sets a separate process-local encoded
opening budget (32 MiB by default, clamped to 1 to 256 MiB). Playback status
reports `opening_cache.used_bytes` and `opening_cache.budget_bytes` without
item identities. A matching ranged representation continues after its cached
opening only when the response validator agrees. A sequential opening remains
usable only while its original reader is open.

Subtract `resolve-dispatch` from `resolve-reply` for resolution time.
Subtract `handle-accepted` from `backend-open` for host admission and
opening work. Compare the helper's upstream first byte with
`source-first-buffer` to see gateway delivery time. From there to
`first-audio-rendered` includes demux, decoding, preroll and sink
synchronization. For cold versus repeat, compare `play-request` to
`first-audio-rendered` for each attempt and then compare individual gaps.

Local files skip HTTP and extension stages. Paused starts can reach
`preroll` and wait there until resumed. An open that ends before rendering
records its first outstanding stage with a zero. A capture ending while a
request is still open ends at the last observed stage.
