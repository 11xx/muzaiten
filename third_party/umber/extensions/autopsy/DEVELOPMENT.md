# Autopsy

An extension for programmatic rendering-cost profiling, self-contained `.umbf` frame captures,
leave-one-out ablation, and profile-to-profile comparison. It builds against umber's public API
alone (`include/umber.h`) into `libumber_autopsy.a`, alongside the standalone `umber-autopsy`
command-line tool in `tools/umber-autopsy.c`.

## The `.umbf` capture format

A `.umbf` file holds everything needed to replay one frame or a frame sequence on any machine or
device without external font or image files. All multi-byte integers are little-endian and all
floats are little-endian IEEE 754 `binary32`.

### Header (48 bytes)

| Offset | Type | Field | Constraints |
| --- | --- | --- | --- |
| 0 | `char[4]` | `magic` | `"UMBF"` |
| 4 | `uint32_t` | `version` | `1`, `2`, `3`, or `4` (`4` when any frame carries screen-space reflection fields: `UMBER_BACKDROP_SCREEN`, non-zero `lens.reflect_sources` or `placement.reflect_sources`, or non-zero `command.plane` or `command.reflect`; else `3` when any frame carries materials, placements, a studio rig, or `UMBER_MATERIAL`; else `2` when any lens carries non-zero `rim_curve` or any `UMBER_BORDER` has non-zero `p[2]`; else `1`) |
| 8 | `uint32_t` | `flags` | Bitmask of optional wire features: `0` or `UMBER_CAPTURE_FLAG_FACE_DEDUP` (`1u << 0`, set by `umber_capture_write` when at least one font face deduplicates an earlier blob); unknown bits are rejected on read |
| 12 | `uint32_t` | `width` | `1..65536` target pixel width |
| 16 | `uint32_t` | `height` | `1..65536` target pixel height |
| 20 | `uint32_t` | `face_count` | `0..UMBER_MAX_FACES` |
| 24 | `uint32_t` | `image_count` | `0..UMBER_MAX_IMAGES` |
| 28 | `uint32_t` | `name_count` | `0..65536` element labels |
| 32 | `uint32_t` | `frame_count` | `1..65536` frames in sequence |
| 36 | `uint32_t` | `reserved` | `0` |
| 40 | `uint64_t` | `payload_fnv` | FNV-1a 64-bit hash of bytes `[48..EOF)` |

### Sections

In v3 and v4 captures, a self-describing **metadata section** immediately follows the 48-byte header
(covered by `payload_fnv`):

- `uint32_t meta_bytes` — exact byte length of the remaining metadata fields (`36 + (ref_family_count + ref_image_count) * 4`).
- Semantic Umber API version tags: `uint32_t api_major`, `api_minor`, `api_patch`, `api_tweak`.
- Serialized wire record sizes: `uint32_t material_record_bytes` (`196` when all materials have
  `rim_softness == 0`, or `200` when any material has `rim_softness > 0`), `uint32_t placement_record_bytes`
  (`84` in v3, `88` in v4), and `uint32_t studio_record_bytes` (`232`).
- Referenced resource ID tables (strictly ascending unique IDs matching all frames in the capture):
  - `uint32_t ref_family_count`, followed by `ref_family_count` `uint32_t` font family IDs referenced
    by `UMBER_TEXT` commands (`0 <= family < INT_MAX`).
  - `uint32_t ref_image_count`, followed by `ref_image_count` `uint32_t` image slots referenced by
    `UMBER_IMAGE` commands (`1..UMBER_MAX_IMAGES`, each present in the images section).

Four data sections follow in order, ending at exact EOF:

1. **Font faces (`face_count` entries):**
   `int64_t index`, `int32_t weight`, `int32_t family`, `int32_t group`, `uint32_t data_size`.
   When `data_size > 0` (`1..64 MiB`), `data_size` raw font bytes follow inline. When
   `UMBER_CAPTURE_FLAG_FACE_DEDUP` is set in the header and `data_size == 0`, a single
   `uint32_t ref_face` (`ref_face < i`, naming an earlier inline-blob face) follows instead of raw
   font bytes; `umber_capture_read` points face `i` at face `ref_face`'s shared owned buffer and
   frees each inline buffer once in `umber_capture_free`. When writing a capture,
   `umber_capture_write` embeds path-backed face files once and deduplicates subsequent faces with
   matching paths or identical raw byte payloads into back-references.
2. **RGBA images (`image_count` entries):**
   `uint32_t ref` (`1..UMBER_MAX_IMAGES`), `uint32_t width`, `uint32_t height`, followed by
   `width * height * 4` straight RGBA8 bytes.
3. **Element names (`name_count` entries):**
   `uint32_t element`, `uint32_t name_len` (`<= 4096`), followed by `name_len` UTF-8 bytes
   (stored without a terminating NUL and NUL-terminated on read).
4. **Frames (`frame_count` entries):**
   - Frame header: `uint32_t clear`, `uint32_t command_count`, `uint32_t clip_count`,
     `uint32_t lens_count`, `uint32_t text_pool_bytes`.
   - Clips: `clip_count * 4` `int32_t` tuples (`x, y, w, h`).
   - Lenses: `lens_count` records — 60 bytes in v1 (`deviation`, `reach`, `band`, `scatter`,
     `vivid`, `opacity`, `fold`, `waist`, `span`, `tint[4]`, `backdrop`, `fallbacks`), 64 bytes
     in v2/v3 adding `float rim_curve` (`0..1`, defaulting to `0` in v1), or 68 bytes in v4
     adding `uint32_t reflect_sources` (defaulting to `0` in v1..v3). `backdrop == UMBER_BACKDROP_SCREEN`
     is valid in v4 captures and rejected in v1..v3 captures.
   - Commands: `command_count` records — 76 bytes in v1..v3 (`uint16_t kind`, `uint16_t clip`,
     `uint32_t element`, `float x, y, w, h`, `float radii[4]`, `uint32_t colour, colour2`,
     `float p[4]`, `uint32_t ref`, `uint32_t length`, `uint32_t text_offset`), or 80 bytes in v4
     adding `uint16_t plane`, `uint8_t reflect`, and `uint8_t reserved` (`0`; non-zero rejected on
     read; `plane` and `reflect` default to `0` in v1..v3). When reading a v1 capture,
     `UMBER_BORDER` commands clear `p[1..3]` to `0` so legacy captures retain flat-border
     semantics. `UMBER_MATERIAL` commands are valid in v3/v4 captures and rejected in v1/v2 captures.
   - Text pool: `text_pool_bytes` UTF-8 bytes. Every command with `length > 0` satisfies
     `text_offset + length <= text_pool_bytes`.
   - **Material section (v3 and v4):**
     - `uint32_t material_section_bytes` — exact byte length of the remaining material section
       (`12 + material_count * material_record_bytes + placement_count * placement_record_bytes + (has_studio ? 232 : 0)`).
     - `uint32_t material_count` (`0..65536`), `uint32_t placement_count` (`0..65536`),
       `uint32_t has_studio` (`0` or `1`).
     - `material_count` fixed little-endian `umber_material` records (`196` or `200` bytes as
       declared by `material_record_bytes`): `base_colour[4]`,
       `metallic`, `roughness`, `emission[4]`, `emission_glow`, `transmission`, `frost`,
       `uint32_t frost_space`, `refraction`, `ior`, `absorption[4]`, `rim_band`, `rim_curve`,
       `edge_gain`, `rim_scatter`, `vivid`, `tint[4]`, `uint32_t light_anchor`,
       `rim_light_colour[4]`, `rim_light_colour2[4]`, `rim_light_width`, `rim_light_angle`,
       `rim_light_tail`, `studio_gain`, `elevation`, `bulge`, `fallback_colour[4]`,
       `uint32_t flags`, followed by `float rim_softness` (`0..4096`) when
       `material_record_bytes == 200` (defaulting to `0` when reading `196`-byte records).
     - `placement_count` fixed little-endian `umber_material_placement` records (`84` bytes in v3,
       `88` bytes in v4): `material`, `backdrop`, `fallbacks`, `flags`, `opacity`, `fold`, `waist`,
       `span`, `tint[4]`, `rim_light_colour[4]`, `rim_light_colour2[4]`, `rim_light_angle`,
       followed by `uint32_t reflect_sources` in v4 (defaulting to `0` in v3).
       `backdrop == UMBER_BACKDROP_SCREEN` is valid in v4 captures and rejected in v3 captures.
     - Optional fixed 232-byte little-endian `umber_studio` record when `has_studio == 1`
       (`light_count`, four 44-byte `umber_material_light` records, `ambient_zenith[3]`,
       `ambient_horizon[3]`, `ambient_nadir[3]`, `shadow_dir[2]`, `shadow_blur_scale`,
       `shadow_alpha`).

`umber_capture_write` and `umber_capture_read` share identical limits (maximum 512 MiB total file
size enforced centrally during serialization, valid command kinds `UMBER_FILL..UMBER_MATERIAL`,
valid non-negative font metadata `0 <= family < INT_MAX`, clip/lens/material/placement/image
references, non-overflowing clip bounds, finite safe geometry and material/studio parameters, and
in-bounds structural spans for `turn.ref`, `lens.backdrop`, `lens.fallbacks`, `placement.backdrop`,
and `placement.fallbacks`). `umber_capture_read` verifies the header, payload checksum, v3 metadata
lengths, record sizes, and resource ID consistency, preflight section byte sizes, structural
validity, and exact file length before returning. Any mismatch leaves the output zeroed and reports
a diagnostic reason.

## Capture API

```c
umber_capture cap = {
    .width = w, .height = h,
    .faces = faces, .face_count = face_count,
    .images = images, .image_count = image_count,
    .names = names, .name_count = name_count,
    .frames = &frame, .frame_count = 1,
};
umber_capture_write("frame.umbf", &cap, why, sizeof why);

umber_capture loaded = {0};
if (umber_capture_read("frame.umbf", &loaded, why, sizeof why)) {
    /* replay or profile */
    umber_capture_free(&loaded);
}
```

## Autopsy Engine

`umber_autopsy_run` profiles a capture through a live `umber` core and `umber_target`:

1. **Setup and priming:** Validates the capture, resizes the target if needed, loads embedded faces
   and RGBA images, selects the configured glass tier, enables `UMBER_RECORD_ELEMENTS |
   UMBER_RECORD_PASSES | UMBER_RECORD_LENSES | UMBER_RECORD_KINDS` (adding
   `UMBER_RECORD_VIEWPORT_AREA` only during first-round full and floor draws so warmup, element
   ranking, timing-only rounds, and ablations avoid discarded per-instance viewport work), primes
   caches with `umber_prepare`, and runs `warmup` full passes (default 3) with `umber_finish`
   synchronization.
2. **Variant construction:**
   - **Full baseline:** the capture verbatim when no commands match any configured `without`/`only`
     filter, or the filtered sequence when commands are excluded.
   - **Floor:** an empty frame (`count = 0`) with the same clear colour and target, isolating fixed
     clear and submission overhead from scene work.
   - **Primitive-kind ablations:** leaves out one `umber_kind` at a time (`fill`, `gradient`,
     `border`, `arc`, `shadow`, `text`, `image`, `lens`, `punch`, `material`) only for kinds
     directly matched in the filtered capture.
   - **Per-term material ablations:** optional bitmask `options.material_ablation`
     (`UMBER_ABLATE_NO_SPECULAR`, `UMBER_ABLATE_NO_DOME`, `UMBER_ABLATE_NO_RIM_LIGHT`,
     `UMBER_ABLATE_FORCE_FALLBACK`) non-destructively clones frame material and placement tables
     without mutating the caller's capture (`NO_SPECULAR` zeroes `studio_gain` and sets `ior = 1.0`,
     `NO_DOME` zeroes `bulge`, `NO_RIM_LIGHT` zeroes `rim_light_width` and material/placement
     rim-light alpha channels while preserving `UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE` so GPU
     material row cardinality and `material_bytes` remain unchanged, and `FORCE_FALLBACK`
     overrides the run's effective glass mode to `UMBER_GLASS_FALLBACK`). Unknown mask bits fail
     validation cleanly.
   - **Optimizer ablations:** optional bitmask `options.optimizer_disable`
     (`UMBER_OPT_NO_BATCH`, `UMBER_OPT_NO_OCCLUSION`, `UMBER_OPT_NO_COALESCE`,
     `UMBER_OPT_NO_MATERIAL_COMPACT`) selectively disables core CPU optimizer passes via
     `umber_optimizer()` while saving and restoring the caller's mask on exit. Setting
     `options.verify_optimizer_pixels` (or calling `umber_autopsy_verify_optimizer_pixels`)
     renders every frame with full optimization and with `optimizer_disable`, verifying bit-for-bit
     RGBA8 pixel equivalence before timed rounds run. Unknown mask bits fail validation cleanly.
   - **Element ablations:** collects tagged non-zero elements across all frames (skipped when
     `no_elements` is set; setting `elements_truncated` whenever core sets
     `UMBER_RECORD_ELEMENTS_OVERFLOW` and treating any executed element missed by overflow in any
     frame as incomplete without publishing partial or invented pixel/instance averages), ranks
     completely measured elements by summing per-frame owned pass GPU time plus per-frame
     pixel-apportioned main-pass share, and ablates the top `top_elements` complete elements
     (default 16, or all tagged elements when `all_elements` is set).
3. **Structural command rewriting:**
   - Frames where zero non-turn commands match the filter are borrowed verbatim with no rewriting.
   - Dropping a `UMBER_LENS` or `UMBER_MATERIAL` removes its following `lens.fallbacks` or
     `placement.fallbacks` commands (without recursively expanding fallback spans of nested commands
     dropped only because they lie inside an outer dropped span) so fallback fills or fallback turns
     do not substitute for or outlive the ablated surface.
   - Keeping a `UMBER_LENS` or `UMBER_MATERIAL` remaps indexed `backdrop` values and `fallbacks` to
     the surviving command indices (leaving `UMBER_BACKDROP_SCREEN` untouched) and allocates an
     independent lens or placement entry per kept command while preserving `frame->materials` and
     `frame->studio`. When filtering removes every command inside a kept transmissive
     `UMBER_MATERIAL`'s non-empty fallback span, an inert zero-area unreflected fallback sentinel
     command sharing the parent `UMBER_MATERIAL`'s element tag and plane is emitted (`fallbacks = 1`)
     so scoped-fallback semantics are preserved without activating intrinsic `fallback_colour` or
     consuming an extra element recording slot; synthetic sentinels are excluded from reported
     baseline and per-element command counts.
   - Non-dropped `UMBER_TURN` commands are retained whenever they cover a surviving turnable command
     (treating transmissive `UMBER_MATERIAL` with `transmission > 0` as unturned like `UMBER_LENS`
     and opaque `UMBER_MATERIAL` as turnable like `UMBER_FILL`) or lie inside an outer active turn,
     rewriting `turn.ref` to the surviving span without guessing runtime glass vs fallback outcomes.
4. **Shuffled multi-round measurement:**
   Runs `rounds` (default 7) rounds. Each round executes every variant in a deterministic
   Fisher-Yates shuffle seeded by `seed`, calling `umber_finish` after every frame. Skipped draws
   fail cleanly rather than reporting zero-cost frames. Multi-frame averages accumulate exact 128-bit
   sums before dividing by `frame_count`. When a backend cannot deliver synchronous GPU timestamps,
   `gpu_available` is `false` (`gpu_samples` records valid rounds) and CPU metrics remain populated.
   Paired round differences (`full[r] - without[r]`) yield median GPU and CPU deltas, per-pass
   deltas (`upload`, `main`, `lens-down`, `lens-blur-x`, `lens-blur-y`, `present`, `readback`),
   signed draw and pass-break deltas, and MAD spread, mitigating sensitivity to monotonic thermal or
   clock drift.
5. **Additivity and variance audit:**
   Reports `scene = median(full - floor)`, the ratio `sum(delta) / scene` for both primitive and
   element ablations (GPU and CPU), the median relative MAD and IQR across variants, and a `noisy`
   flag when relative MAD exceeds 15% (using CPU MAD when `gpu_available` is `false`).

### GPU clock acquisition and cycle attribution

During `umber_autopsy_run` and `umber_autopsy_run_interleaved`, clock acquisition is slot-local and
resolves after warmup and element probing, immediately before measured rounds begin:

- **Operator override precedence:** A non-empty `umber_autopsy_options.gpu_clock_path` (or
  `--gpu-clock-path`) takes precedence over a non-empty `UMBER_AUTOPSY_GPU_CLOCK_PATH` environment
  variable, which in turn takes precedence over automatic discovery. An empty path string falls
  through to the next source. An explicit source is treated as operator-provided and tracked
  independently of backend device identity; if it is absent, unreadable, empty, oversized, or
  malformed, automatic discovery is skipped and clock fields stay unavailable. When GPU timestamps
  are unavailable, a valid explicit source still populates clock MHz while cycle fields remain null.
- **Profiled clock record format:** Both automatic and explicit profiled reads require complete,
  bounded, NUL-free clock records with no trailing invalid content. Supported scalar records are a
  positive decimal value with optional case-insensitive `Hz`, `kHz`, or `MHz` unit (unitless DRM
  `gt_act_freq_mhz` values are read in MHz, unitless `devfreq`/`gpuclk` values are read in Hz of at
  least 1 MHz, and unitless explicit scalars scale values `>= 10,000,000` as Hz, `>= 20,000` as
  kHz, and otherwise as MHz) yielding `0 < MHz <= 20,000`. Supported active DPM records (`pp_dpm_sclk`
  and explicit DPM files) consist exclusively of `<index>: <value> <unit> [*]` rows (using `Hz`,
  `kHz`, or `MHz` units) with valid finite rows and exactly one active `*` entry in `(0, 20,000]`
  MHz.
- **Verified automatic discovery (Linux Sysfs):** When no explicit override is active, automatic
  clock lookup requires a live non-CPU backend identity from `umber_device_info` carrying verified
  kernel identifiers (`UMBER_DEVICE_ID_DRM_PRIMARY`, `UMBER_DEVICE_ID_DRM_RENDER`, or
  `UMBER_DEVICE_ID_PCI_BDF`, populated from optional `VK_EXT_physical_device_drm` and
  `VK_EXT_pci_bus_info` properties when advertised by the selected Vulkan physical device). Every
  advertised identifier must resolve under `/sys` to the exact same canonical device endpoint
  (`/sys/dev/char/<major>:<minor>` verified against DRM subsystem, node class, owner-confined `dev`
  attribute, and `device` link; `/sys/bus/pci/devices/<domain>:<bus>:<device>.<function>`). Every
  opened clock file must resolve on exact path-component boundaries to a regular file inside its
  verified canonical owner without traversing intermediate symlinks outside that owner (preserving
  legitimate sysfs class aliases that resolve to the same proven source). Supported automatic
  interfaces on that matched canonical endpoint are:
  - DRM primary card `gt_act_freq_mhz` (owned by the unique DRM primary card linked to the
    endpoint),
  - GPU device `pp_dpm_sclk` (owned by the canonical GPU endpoint),
  - `devfreq` (`/sys/class/devfreq/<entry>/cur_freq`) owned by the unique `devfreq` entry whose
    `device` symlink resolves to the exact same canonical GPU endpoint,
  - KGSL (`/sys/class/kgsl/<entry>/devfreq/cur_freq`, or `gpuclk` only when `devfreq` or
    `devfreq/cur_freq` is absent) where the KGSL entry's `device` symlink resolves to the exact same
    canonical GPU endpoint and any `devfreq` symlink leaving the KGSL entry carries its own `device`
    link to that same endpoint. An existing malformed, redirected, or inaccessible preferred
    `devfreq/cur_freq` leaves automatic clock fields unavailable without falling back to `gpuclk`.
  Unqualified global clock files, CPU renderers, backends without a verified device identity,
  conflicting identifiers, ambiguous topology (multiple distinct endpoints or distinct clock files
  for one device), common bus parents, and non-Linux hosts leave automatic clock and derived
  cycle/drift fields unavailable.
- **Per-sample identity and ownership validation:** For automatic sources, Autopsy captures the
  canonical Sysfs file, owner directory, endpoint, renderer identity, and backend device generation
  at selection, and verifies before and after each measured full and floor observation that
  `umber_device_info` still reports the exact same identity and generation and that re-opening the
  bound Sysfs attribute still resolves to the exact same regular file owned by the matched endpoint.
  A renderer identity or generation change (including recovery), mid-run source replacement or
  disappearance, or invalid reading invalidates automatic clock-derived output for that slot for the
  rest of the run without affecting its CPU/GPU timing or other slots.
- **Standalone sampler:** `umber_autopsy_sample_gpu_mhz` is a device-less standalone read that
  honors explicit path and `UMBER_AUTOPSY_GPU_CLOCK_PATH` ahead of legacy unscoped Sysfs paths with
  legacy permissive parsing and makes no claim of association with any rendering device.
- **Native test environment:** The Autopsy native test suite (`tests/test_autopsy.c`, run by
  `make check`) uses Bubblewrap (`bwrap`) with Linux user and mount namespaces to mount a private
  synthetic `/sys` tree for the device-clock proof without reading host Sysfs. Its Vulkan property
  interposer guards `VK_EXT_physical_device_drm` and `VK_EXT_pci_bus_info` with the same optional
  header checks as the library so older Vulkan headers lacking either or both declarations remain
  buildable.

`umber_autopsy_json` serializes a report as locale-independent RFC 8259 JSON (`"umber-autopsy/2"`),
including per-baseline `material_bytes` upload accounting under `"counts"` alongside
`bytes_uploaded`, `instance_bytes`, `glyph_bytes`, and `image_bytes`. `umber_autopsy_parse_json`
strictly validates and restores `"umber-autopsy/2"` reports (requiring complete maps, valid UTF-8,
no embedded NULs, no duplicate decoded keys in any object, no duplicate primitive/element rows,
strict integer syntax, consistent `gpu_available`/`gpu_samples`/`rounds` counts, and exact 64-bit
integers, while defaulting absent `"material_bytes"` or `"kinds.material"` to `0` for older saved
`"umber-autopsy/2"` reports) and also accepts legacy `"umber-autopsy/1"` reports in both their
original 15-field form (`gpu_available = false`, `gpu_samples = 0`, `elements_truncated = false`)
and extended 18-field form (preserving explicit availability metadata). `umber_autopsy_diff` /
`umber_autopsy_diff_json` (`"umber-autopsy-diff/2"`) compare two reports while tracking per-side GPU
availability (`base_gpu_available`, `candidate_gpu_available`), undefined zero-base relative
percentages (`has_pct = false`, `"delta_pct": null`), and item presence (`in_base`, `in_candidate`)
so measured values on either side are preserved and unavailable or one-sided deltas never fabricate
performance changes.

### Viewport-intersected quad-area diagnostics

Alongside the command-clipped quad pixel tallies (`total_pixels`, `kinds.<k>.pixels`, primitive
`pixels`, element `pixels`, and raw saved-diff `pixels_base`/`pixels_candidate`), Autopsy records
optional viewport-intersected surviving scene quad areas (`viewport_pixels_available`,
`viewport_total_pixels`, `kinds.<k>.viewport_pixels`, and primitive `viewport_pixels`). Each value
sums, with multiplicity and `UINT64_MAX` saturation, the floor/ceil-placed, padded, command-clipped
scene quad areas intersected with the backend's verified submitted physical target viewport,
excluding overlay instances and backend-folded deferred clear fills. Lightweight submitted extent
provenance (`UMBER_RECORD_VIEWPORT_EXTENT`) is verified across every contributing measured round:
`full` and `floor` require matching submitted dimensions on every frame of every measured round,
and each primitive row requires matching submitted dimensions on both sides of its paired ablation
comparison (`full` and its leave-one-out variant) across every measured round. A missing or
mismatched submitted extent in any contributing round marks the affected baseline or primitive row
unavailable while preserving raw counts and signed timing deltas.

Derived CLI and JSON diagnostics (`overdraw_x` in multiples of viewport area, `kpx_per_inst` in
thousands of viewport-intersected quad pixels per instance, and `us_per_mpx` in signed microseconds
per viewport-intersected megapixel) use this viewport-intersected quad-area estimate rather than
raw command-clipped area. The estimate includes quad padding and overlapping quads repeatedly, can
exceed `1x`, and does not measure shaded fragments, hardware coverage, target writes, shader
discards, tighter main-pass scissors around glass, or offscreen primitive work. A measured zero
viewport area is valid (`overdraw_x` is `0`, `kpx_per_inst` is `0` when instances > 0) and leaves
`us_per_mpx` undefined (`null` in JSON, `n/a` in CLI), as do absent GPU timestamps or a zero
instance divisor for `kpx_per_inst`. Older saved reports without viewport counts parse and
round-trip with `viewport_pixels_available = false` and `null`/`n/a` derived ratios rather than
reconstructing them from raw pixel counts.

## Command-line tool (`umber-autopsy`)

- `umber-autopsy run [options] CAPTURE.umbf` — runs an autopsy on a capture and prints a formatted
  summary table, with optional `--json OUT.json`. Supports `--rounds`, `--warmup`, `--seed`,
  `--top-elements`, `--no-elements`, `--no-primitives`, `--no-specular`, `--no-dome`,
  `--no-rim-light`, `--force-fallback`, `--no-batch`, `--no-occlusion`, `--no-coalesce`,
  `--no-material-compact`, `--verify-pixels`, `--no-verify-pixels`,
  `--glass full|reduced|fallback`, `--profile vk13|vk11|custom`, `--compat-flags MASK`, `--cpu`,
  `--cpu-lenses`, `--validation`, and repeatable `--without prim=KIND|element=ID` /
  `--only prim=KIND|element=ID`. Toggling any optimizer disable flag enables pixel-equivalence
  verification against full optimization by default unless `--no-verify-pixels` is set.
- `umber-autopsy compare [options] CAPTURE.umbf` — runs the capture across `--profiles P1,P2,...`,
  `--glasses G1,G2,...`, and `--optimizers O1,O2,...` (e.g.
  `all,no-batch,no-occlusion,no-coalesce,no-material-compact,none`, interleaved by round by
  default, or one row at a time with `--sequential`) and prints a side-by-side table plus diffs
  against the first run.
- `umber-autopsy diff BASE.json CANDIDATE.json [--json OUT.json]` — compares two saved JSON reports.
- `umber-autopsy synth OUT.umbf [--width W --height H --font FONT.ttf --frames N --with-materials]` —
  generates a self-contained synthetic multi-primitive UI capture (or a v3 capture with opaque and
  glass materials, overrides, scoped fallbacks, and a custom studio rig when `--with-materials` is
  set).

### Lens ablation breakdown and JSON semantics

When a capture contains `UMBER_LENS` commands and GPU timestamps are available, both the
`umber-autopsy run` breakdown and the `"umber-autopsy/2"` JSON / C API `lens` primitive row report
signed paired leave-one-out ablation deltas (`median(full[r] - without_lens[r])`), where removing
`UMBER_LENS` also removes its following `lens.fallbacks` command block:

- `primitives[kind="lens"].pass_delta_gpu_ns.main` (`Main pass delta` in CLI output) is the signed
  paired median change in the `main` pass across that ablation. It reflects every main-pass change
  caused by removing the lenses and their fallback blocks — including any pass breaks and glass
  compositing, fallback draws, and surrounding draws altered by occlusion or batching — and cannot
  isolate pass-break or composite cost from fallback or other main-pass work. Values may be
  positive, zero, or negative.
- `primitives[kind="lens"].delta_gpu_ns` (`Total ablation delta` in CLI output) is the signed paired
  median change in total GPU time across the whole lens ablation. Each pass delta (`lens-down`,
  `lens-blur-x`, `lens-blur-y`, `main`, etc.) is an independently paired per-pass median, so
  `Lens pass deltas` reports the sum of three independently paired medians (`down + blur-x + blur-y`)
  rather than a paired median of their sum, and pass deltas need not sum to `delta_gpu_ns`.
- `primitives[kind="lens"].us_per_mpx` divides the whole lens ablation `delta_gpu_ns` by the
  baseline lens kind's viewport-intersected quad area when defined (`viewport_pixels_available` with
  `viewport_pixels > 0` and `gpu_available`). It is a normalized scene sensitivity rather than an
  isolated glass shader rate; zero viewport area leaves `us_per_mpx` undefined (`null`/`n/a`) even
  when offscreen glass passes execute.
- `full.counts.lenses`, `full.counts.lens_fallbacks`, and `full.counts.pass_breaks` are rounded
  per-frame means, and `pass_breaks_delta` is the difference of rounded per-frame means. CLI output
  marks `fallback-only` only on a single-frame report with `full.lenses == 0` and
  `full.lens_fallbacks > 0` (and `mixed` on a single-frame report with both positive). A zero
  rounded count in a multi-frame capture does not prove absence of lenses or fallbacks, and
  `lens_fallbacks == 0` does not exclude effects of a fallback block (for example, a zero-opacity
  lens that skips planning before incrementing `lens_fallbacks`). When `gpu_available` is `false` or
  the `lens` row is absent, numeric lens ablation timing is suppressed. Saved-report `diff` compares
  whole primitive `delta_gpu_ns` and raw pixels under the existing availability rules.

### Interleaved comparison ownership and residency

`umber_autopsy_run_interleaved` interleaves measurement rounds across slots (shuffled
deterministically per round while keeping per-slot warmup and full/floor pairing) to mitigate
thermal and frequency drift across compared configurations. Caller-supplied `umber_autopsy_slot`
entries may share a `core` and `target` when shared renderer state is intended, but shared slots
share writable backend state (including per-frame-slot Vulkan lens scratch images) and live backend
residency: alternating glass tiers with different scratch extents on one backend can recreate
scratch images during measured draws and carry retained lens scratch into a `fallback` slot's
`memory_allocated` snapshot. Passing a separately owned backend, core, and offscreen target per
slot is the caller contract for measuring each tier's steady-state cost and residency in isolation.

In default interleaved mode, `umber-autopsy compare` opens one Vulkan backend (with two frames in
flight), one `umber` core, and one offscreen target per `(profile, glass)` matrix row before
profiling, passes all slots in profile-major order to `umber_autopsy_run_interleaved`, emits
reports and base-row diffs in profile-major order, and releases every initialized owner in
`target`, `core`, `backend` order on both success and failure (including partial matrix
initialization, measurement failure, and validation failure). Ownership is bounded by the CLI
matrix limits of up to 8 profiles and 3 glass tiers per profile (at most 24 concurrent backends,
each with two foreground frame slots; single-tier comparisons open one backend per profile). With
`--sequential`, each `(profile, glass)` row runs with its own isolated backend, core, and target
and releases them before opening the next row.

Isolating each interleaved row trades higher concurrent process memory and setup cost for isolated
per-row residency and steady-state measurements; it does not reduce total process memory and
implies no hardware timing gain or lower latency. On a reference 96x96 single-lens capture under
software Vulkan (`llvmpipe` with validation, two frames in flight), an interleaved three-tier
(`full`, `reduced`, `fallback`) single-profile comparison isolates each row's live backend snapshot
(4,493,312 B for `full`, 4,455,424 B for `reduced`, and 4,362,240 B for `fallback`, eliminating
112,128 B of retained lens scratch carryover on `fallback`), while aggregate live backend snapshots
sum to 13,310,976 B across the three owners, combined peak live lens scratch rises by 93,184 B
(224,256 B vs 131,072 B with one shared owner), and peak process RSS rises to ~213 MiB (~218,116
KiB) versus ~127 MiB (~129,904 KiB) with one shared owner; exact figures vary with driver, capture
geometry, and matrix size.

## Android `arm64-v8a` cross-build

`scripts/build-android-autopsy.sh` cross-compiles `umber-autopsy` for Android `arm64-v8a` using an
Android NDK Clang toolchain and static arm64-v8a FreeType and HarfBuzz libraries supplied via
environment variables. Run it with `--help` for configuration options.
