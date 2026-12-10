# Changelog

umber follows the [PVP](https://pvp.haskell.org/) (`MAJOR.MINOR.PATCH.TWEAK`).
It is currently a source-level C11 API and promises no stable ABI yet.

## 0.1.4.0

- Autopsy UMBF v4 capture format (`UMBER_CAPTURE_VERSION_V4` in `extensions/autopsy/autopsy.h`, `extensions/autopsy/autopsy.c`): persists screen-space reflection fields (`UMBER_BACKDROP_SCREEN`, `umber_command.plane`, `umber_command.reflect`, `umber_lens.reflect_sources`, and `umber_material_placement.reflect_sources`) in 68-byte lens, 80-byte command, and 88-byte material-placement records when any screen-space reflection feature is present while keeping v1–v3 captures byte-for-byte unchanged otherwise, rejects forged screen-space backdrop references in v1–v3 captures and non-zero reserved command bytes in v4 captures, and preserves `UMBER_BACKDROP_SCREEN` across autopsy filtering and ablation (`remap_kept_command`) with unreflected parent-plane fallback sentinels.

## 0.1.3.3

- Universal single-frame CPU optimizations (`src/text.c`, `src/core.c`, `src/vulkan.c`): split the glyph cache into a 64 KiB `uint16_t` index plus dense 32-byte L1-resident glyph pool with cached `run_glyph` slot lookups, precomputed UVs, ratio-independent run clip bounds, and a specialized `place_run_fast` path; added `compact_batch` on bindless Vulkan to keep compact-eligible mono glyphs and sharp fills out of full-shader pipelines, removed redundant batching passes and `opt_instances`/`batch_tmp` copies, skipped non-occluding kinds with bulk `memcpy` compaction in `occlude_stretch`, eliminated double-copies in `compose_one_block`, and added 4-way unrolled buffer fingerprinting and `stale_slots` bitmask tracking.
- GPU glass pass and shader optimizations (`src/vulkan.c`, `shaders/shapes.slang`, `src/shaders.h`, `shaders/wgsl/shapes.wgsl`): packed separable `down_h` slices side-by-side into one `down_mid` render pass per take wave (eliminating per-slice GPU barriers and pipeline/descriptor binds), and added far-from-fold early-outs plus `(d, u, h)` reuse in `eval_material_rim`.
- Cross-frame temporal coherence and optical backdrop reuse (`src/core.c`, `src/text.c`, `src/vulkan.c`): added 128-bit padding-free frame input fingerprinting and whole-frame plan reuse with exact text tile LRU preservation (`plan_generation` skips `plan_frame_runs` and buffer fingerprinting/uploads on unchanged frames), plus slot-local per-lens optical backdrop caching (`r->lens_cache`) for both screen-space compose waves and prefix fast-path takes with tightened compose render areas on partial misses and full transitive invalidation across nested glass planes, text/atlas updates, image updates, optical capture-margin edits, and target resizes.

## 0.1.3.2

- Core CPU clear-fill and batching optimizations (`src/core.c`): reverse-scan for clear-colored fills in `mark_clear_fills` (returning immediately on zero matches and capping the occlusion tracking loop at the last matching fill), carry the lookahead pipeline across iterations in `build_batch_nodes`, trim `batch_chunk` copies to the modified `[first_diff, last_diff)` range while keeping bit-for-bit oracle parity, and stop `batch_stretch_instances` at the final pipeline switch.

## 0.1.3.1

- Folded shadow and outer-glow SDF optimizations (`shaders/shapes.slang`): added far-tail zero-alpha early-out (`d_box >= 4 * denom`) in `eval_material_shadow`, exact `q_box` outside-fold short-circuit for `exterior_mode == 2`, and a smooth-sidewall fold-clamped Newton exterior distance solver (`folded_exterior_dist_glow_smooth`), eliminating the 185-iteration general search on smooth vertical sidewalls.
- Core CPU intake/batching optimizations (`src/core.c`): check `quad_hits_compose_rects` before copying 160-byte instances in `compose_one_block`, fast-reject non-occluding primitive kinds before `finite_safe_box` in `extract_occluder`, replace backward-copy + in-place struct reversal in `occlude_stretch` with a reverse patch scan and pre-reserved forward copy, and switch `build_batch_edges` to 16-node sub-block bounding boxes with sparse `ctz64` blocker updates.

## 0.1.3.0

- Order-independent screen-space glass backdrop composition (`UMBER_BACKDROP_SCREEN`, `UMBER_UNREFLECTED`, `umber_command.plane`, `umber_command.reflect`, `umber_lens.reflect_sources`, `umber_material_placement.reflect_sources`, `umber_lens_row.backdrop`, `umber_record.backdrop_passes`, `umber_record.backdrop_instances`, and parallel `lens_backdrops` JSON serialization): screen-space glass reads reflectable commands strictly below its plane across Vulkan 1.3 dynamic rendering, Vulkan 1.1 render passes, device-loss replay, and WebGPU, reusing in-place takes with zero overhead when member sets match a command prefix and composing scissored, target-owned scratch backdrop blocks (outside the 128 MiB lens budget) otherwise.
- Wave-batched Vulkan backdrop takes collapsing consecutive same-source lens downsamples and separable blurs across batched image barriers on both sync2 and Vulkan 1.1 paths, plus a zero-occluder forward fast path in `occlude_stretch`.
- Folded-SDF shader optimization adding exact span and Lipschitz far-field guards, a safeguarded 5-step smooth-sidewall Newton exterior AA solver, and scalar `FoldedCrit` selection eliminating dynamic local stack-array spills across SPIR-V and WGSL while preserving `material_ref` parity; also silenced `-Werror=unused-parameter` in `extensions/material_ref/material_ref.c`.
- Whole-pixel edge-snapping and pointer conversion helpers (`umber_rect`, `umber_snap_edge`, `umber_snap_rect`, `umber_snap_clip`, `umber_logical_to_pixel`, `umber_rect_contains_pixel`).

## 0.1.2.1

- Bounded Vulkan WSI window waits: `umber_window_options.acquire_timeout_ns` (default 100 ms when zero, `UINT64_MAX` for unbounded waiting) shares one deadline across in-flight window frame-slot fence settlement and `vkAcquireNextImageKHR`, returning a non-fatal busy skip (`UMBER_RECORD_SKIPPED | UMBER_RECORD_BUSY`, `umber_vulkan_window_presented == 0`, `umber_vulkan_window_busy == 1`) on `VK_TIMEOUT` or `VK_NOT_READY` without marking the surface or backend lost or reusing unsignaled synchronization objects.
- Bounded retirement and teardown `vkWaitForFences` waits (1 s) so stalled presentation fences defer retirement or abandon unsafe teardown cleanly instead of blocking indefinitely.

## 0.1.2.0

- Principled 2D material model (`UMBER_MATERIAL`, `umber_material`, `umber_material_placement`) with analytic rim refraction, folded dome bulge, smooth and mitred tight-corner bevels, linear frost transport, copy-only clear takes, studio softbox lighting with anchors and positional rim light, metallic Fresnel, Beer-Lambert absorption, self-emission, additive outer glow, elevation shadows, turned-glass rendering, 2D isotropic rim backdrop softness (`rim_softness`), and the normative C11 `material_ref` scalar reference.
- Full-shape rendering on Vulkan 1.1 devices, two-tier persistent `VkPipelineCache`, device 2D render extent enforcement, multi-GPU recovery hardening, and raised lens limits (up to 64 lenses and a 128 MiB blur budget per frame).
- Autopsy profiler (`umber-autopsy`) and `.umbf` v3 material captures with interleaved DVFS-safe comparisons, GPU clock/cycle and overdraw diagnostics, optimizer ablation flags (`--no-batch`, `--no-occlusion`, `--no-coalesce`, `--no-material-compact`), and per-term material ablations.
- Core, text, and GPU throughput improvements: decoupled 32-byte compact GPU instances with specialized fast pipelines, separable 1D linear-light backdrop tent downsampling on Vulkan and WebGPU, prepared GPU material/studio precomputation and zero-coverage fragment early-outs, `256x256` bitset dependency batching and sorted lens-event scheduling, wrapped paragraph measurement cache with generational run-cache eviction, sparse 16-rect glyph atlas dirty tracking, clip-culled glyph rasterization, generation-aware selective GPU uploads, WebGPU lens bucket reuse, and private `suhush` checked-math and UTF-8 primitives.

## 0.1.1.0

- Single-line UTF-8 ellipsization (`umber_ellipsize`) and Wayland window-present observation (`umber_vulkan_window_presented`), plus hardened transparent Wayland swapchain lifecycle and HarfBuzz failure propagation.
- Compact R8 glyph atlas with four-plane premultiplied colour emoji (cutting fixed texel storage from 32 MiB to 8 MiB), independent tile-level and sized-face LRU eviction, smooth fractional text scaling with subpixel positioning, dynamic glyph placement growth, and byte-verified run cache keys.
- Lazy punch and lens pipeline creation on first use, batched extension discovery, and size-class device-memory pooling for uploaded RGBA images with full retirement and reclamation.
- Explicit host-selected glass tiers (`umber_glass_mode`: `UMBER_GLASS_FULL`, `UMBER_GLASS_REDUCED`, `UMBER_GLASS_FALLBACK` with `UMBER_LENS_DISABLED`), compatibility-only software Vulkan on CPU devices by default (opt-in via `umber_vulkan_options.cpu_lenses`), atlas-generation capture-after-loss protection, single-core backend enforcement, dynamic Vulkan instance extension forwarding, and image dimension bounds.

## 0.1.0.2

- The public-domain dedication is distributed as `UNLICENSE`.

## 0.1.0.1

- An installed static library reports its configured prefix, include directory and library directory through pkg-config.

## 0.1.0.0

- Initial standalone release of umber: C11 command-list renderer, FreeType/HarfBuzz text engine,
  Vulkan 1.3 backend, WebAssembly/WebGPU backend, Slang shaders with committed SPIR-V and WGSL
  outputs, and the inspector overlay extension.
- Applied settled header contract, comment, strict warning, and WebGPU C/JS layout checks.
