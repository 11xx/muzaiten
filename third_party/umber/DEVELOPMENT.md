# umber

umber is a GPU renderer for Clay-style command lists: a frame is the list of commands a layout
pass produces, in drawing order, and umber draws it, glass included, with every frame's cost
recorded. It is C11, depends on FreeType and HarfBuzz for text, and draws on Vulkan 1.1 or later, and in a
browser on WebGPU, compiled to WebAssembly. It is released into the public domain (`UNLICENSE`, the Unlicense).

## The pieces

| Path | What it holds |
| --- | --- |
| `include/umber.h` | The API: commands, frames and their lenses, faces, images, targets, records. Backend-free. |
| `include/umber_vulkan.h` | The Vulkan backend's options, window targets, presented readback and validation counts. |
| `include/umber_webgpu.h` | The WebGPU backend's opening, its canvas targets, its description, and why it declines lenses where it does. |
| `src/core.c` | Commands to instances, lenses planned, the pass order, the record and its JSON. |
| `src/text.c`, `src/text.h` | Faces, family fallback, synthetic bold, HarfBuzz shaping with a kept-run cache, measuring, the FreeType glyph atlas. |
| `src/backend.h` | The contract between the core and a backend: the plan a backend draws. |
| `src/vulkan.c` | The Vulkan backend. |
| `src/webgpu.c` | The WebGPU backend's planning: draws split into texture pages, lens backdrops between them, their uniform blocks. |
| `web/umber-webgpu.mjs` | The WebGPU backend's GPU side, in JavaScript, which the module imports as `umber_webgpu`. |
| `web/wasi.mjs` | The WASI a module needs in a page: files read from memory, output, clocks. |
| `shaders/*.slang` | Every shader, once, in Slang. |
| `shaders/generate.sh` | Compiles them to SPIR-V (`src/shaders.h`) and to WGSL (`shaders/wgsl/`); both committed. |
| `shaders/pinned-slangc` | Prints the path of the pinned Slang compiler, fetching it into `UMBER_TOOLS` first. |
| `web/build.sh` | Builds the core, FreeType and HarfBuzz for WebAssembly ([Building for the web](#building-for-the-web)). |
| `web/pinned` | Prints the path of a pinned tool or source the web build and its browser use, fetching it first. |
| `extensions/inspector/` | The inspector, an overlay extension: the frame's record drawn over the frame ([Overlays](#overlays)). |
| `extensions/autopsy/` | Autopsy extension: `.umbf` frame captures, leave-one-out ablation profiler and report diffing. |
| `tools/umber-autopsy.c` | Standalone CLI for running, comparing, diffing and synthesizing `.umbf` captures. |

## Terms

- **Extension:** code outside umber's core, built against one of umber's public seams, that umber
  neither ships as part of its core nor knows by name. An application or another project writes and
  owns it, and it can be shared between projects as a dependency. It is linked in: umber loads and
  discovers nothing at run time, so an extension is not a plugin, and since "module" already names a
  WebAssembly module and a C source file here, it is not a module either.
- **Seam:** a part of umber an extension is built against.
  - **Overlay** (public seam): draws over a frame after its commands, in the same frame, and may
    read the frame's record ([Overlays](#overlays)). The inspector in `extensions/inspector/` is an
    overlay extension.
  - **Backend** (internal contract in `src/backend.h`): draws umber's plans on a GPU API
    ([The backend contract](#the-backend-contract)). Vulkan and WebGPU are umber's own backends;
    `src/backend.h` is not yet a promised public extension interface.

## Drawing

A command is a fill, gradient, border, arc, shadow, text run, image, lens or punch over a box with
per-corner radii, in an optional clip rectangle, and carries the id of the element that drew it,
its elevation `plane`, and its `reflect` group. A lens's parameters are not in its command: the
frame holds a table of lenses, and a lens command names its entry by index, keeping commands
compact and fixed-size.

A turn (`UMBER_TURN`) draws the commands after it, as many as its `ref`, turned `p[0]` degrees
clockwise about its box's centre: the fills, gradients, borders, arcs, shadows, images and punches
among them, as a host fans cards or tilts a cover. It draws nothing itself; a text among its
commands draws unturned. A lens and a material use the enclosing turn for their surfaces.
Caller-authored fallback spans draw unturned. A turn within an executed span replaces the enclosing
turn, and its rotation applies after the fallback span through the end of its own range. Each instance a turn holds
carries the turn's cosine, sine and centre. The vertex shader turns each corner of its quad back
into the shape's own frame, and since a turn is affine the fragment shader is given its pixel's
centre turned back exactly, and works out everything there from it, so a turned shape's edges keep
the coverage rule below and an image is read between its texels where the turned pixel falls; an
unturned instance's pixels take their own position, and cost nothing more. Its
quad is the turned shape's bounds, and its clip is the target's, unturned. Its element's row counts
the turn among its commands and takes each turned command's turned bounds into its box; the turn's
own box, which draws nothing, is no part of it.
Every edge where a shape meets what lies beneath is antialiased by one coverage rule: a pixel
takes the share of the pixel-wide span across the outline at its centre that the shape covers.
For a band `wide` pixels in from the outline of a shape `thick` across (its box's shorter side),
that is the length of `[s - 1/2, s + 1/2]` within `[0, thick]`, `s` the pixel centre's depth inside
the outline, less its length within the band's open middle `[wide, thick - wide]`. A border's
outer edge therefore falls where its fill's does, its inner edge blends into the fill, and a border
under a pixel wide draws at the share it covers. Depth comes from the rounded box's signed
distance, whose level sets are the outline grown and shrunk with each corner's radius grown and
shrunk with it. A border with `p[2] == 0` (`UMBER_BORDER_FLAT`) draws flat in `colour`;
`UMBER_BORDER_GRADIENT` (`1`) blends `colour` to `colour2` along angle `p[1]` degrees (0 right, 90
down) across the box using the gradient projection `t = clamp(dot(p - centre, dir) + 0.5, 0, 1)`;
and `UMBER_BORDER_SPECULAR` (`2`) evaluates a symmetric directional specular rim along `p[1]`
(`colour` to `colour2` over `[0, 0.38]`, `colour2` over `[0.38, 0.62]`, and `colour2` to
`lerp(colour2, colour, clamp(p[3], 0, 1))` over `[0.62, 1]`).

When the very first visible command of a frame is an unturned, sharp-cornered, fully opaque
`UMBER_FILL` (`alpha == 255`, all corner radii `== 0`, finite origin in `[-16384, 0]` and extent
in `(0, 16384]`) whose box and clip cover the full target viewport `[0, 0, w, h]`, its
premultiplied colour folds directly into the pass clear colour and the redundant full-viewport fill
draw is skipped; the command still counts in its element row while emitting zero drawn instances.
On fixed-extent targets the core performs this fold at intake; on window targets whose swapchain
extent may change during acquisition, the core keeps instance 0 with its covered extent so the
backend folds it only when the acquired swapchain fits within that cover and falls back to the
original clear plus drawing instance 0 if the swapchain grew.

A shadow is the rounded box blurred analytically: its alpha at a point is the Gaussian's integral
past the point's distance from the box, the deviation half the blur. Text at whole pixel sizes is
shaped by HarfBuzz with FreeType's light vertical hinting. The origin and baseline sit on whole
pixels. By default each bitmap's left bearing is added to the floor of its pen position. The
pen carries its fractional advance from one glyph and run to the next.

With `umber_set_text_quarter(g, true)`, hinted glyph positions include the preceding runs and
HarfBuzz offsets before rounding. Monochrome outlines round to the nearest horizontal quarter
pixel. FreeType translates the hinted outline by the fractional part before rasterising it.
Fixed, colour and reduced strikes and embedded bitmaps round to the nearest whole pixel.
The baseline, advances and pen-relative editing coordinates stay the same. Measuring, wrapping,
ellipsis and placement use the resulting bitmap bounds, so a host must remeasure when switching
modes. Fractional sizes and continuous scaling use their own placement rules.

Each phase has its own ink and atlas entries. A run keeps its bounds at the initial pen and uses
the actual starting pen to look up any differing phases in a longer line. Up to four bitmaps
per glyph share the atlas budget. A cold ink lookup rasterises the glyph for measurement and
an atlas miss rasterises it for storage.

Fractional sizes shape and rasterise scalable outlines without hinting at reference sizes of 8, 32,
64 or 256 pixels. The size bands are below 8, through 48, through 128, and above 128 pixels.
For scalable faces (both SFNT OpenType and non-SFNT FreeType scalable outlines such as Type 1) in
smooth/continuous scaling, line metrics, HarfBuzz shaping advances and kerning, synthetic bold
advance/ink widening (`0.1 * size`), and glyph ink bounds are computed in unscaled font units and
scaled continuously by `size / units_per_EM`, keeping layout widths, line heights, glyph positions,
and caret/hit/selection geometry strictly linear and continuous across the 8, 48, and 128 px
reference-strike boundaries. Atlas coverage itself is still sampled from the active reference strike
band. The origin, baseline and pen preserve their fractional coordinates. The shader filters minified
coverage over a pixel and interpolates magnified coverage. By default (`umber_text_continuous(g) == false`),
exact whole-pixel sizes use hinted metrics and pixel-snapped placement; calling `umber_set_text_continuous(g, true)`
routes whole-pixel sizes through the same unhinted continuous scaling path, eliminating layout
discontinuities across integer size boundaries (e.g. `13.99` / `14.00` / `14.01`) as well.

A line extends from the leftmost of the initial pen and glyph ink to the rightmost of the final
pen and glyph ink. The final pen is floored for whole pixel sizes. The line starts at the box's
left edge, or with its initial pen there when `p[2]` is nonzero. The baseline uses the command
family's face (family 0's where that family has none), centred vertically in its box. A synthetic
bold adds a tenth of the face's pixels per em, floored, to each glyph's advance and smears its
coverage that many pixels to the right. Fixed strikes, including bitmap colour emoji, use the
nearest strike. At fractional sizes, advances, line metrics and bitmap quads scale from the
strike's nominal pixels per em. Oversized fallback strikes are downsampled to the height of
family 0's reference line for atlas storage. Fractional quads retain the display dimensions of
the original strike. At whole pixel sizes, the downsampled strike also sets the glyph's
display dimensions.

Monochrome glyph coverage passes through a foreground-luminance-aware perceptual curve controlled by
`umber_text_optics` (`gamma` in `[1.0, 3.0]` and dark-on-light `contrast` in `[0.0, 1.0]`, defaulting
to `umber_text_optics_default()` = `{1.6, 0.35}` and adjustable via `umber_set_text_optics` /
`umber_text_optics_get`). Setting `{1.0, 0.0}` passes atlas coverage through unchanged; `0` and `1`
endpoints are always preserved, and colour glyphs (`UMBER_COLOUR_GLYPH`) bypass the curve. The
reciprocal gamma and contrast travel in the frame push constants / uniform block across bindless
Vulkan, paged Vulkan, compact glyph pipelines, and WebGPU.

The atlas is a 2048 × 2048 R8 texture. Coverage occupies eight 512 × 512 regions and one
1024 × 1024 region. The remaining quadrant stores premultiplied colour in four 512 × 512
planes. Vulkan and WebGPU sample the same layout. The CPU buffer and GPU texture each carry
4,194,304 bytes of texels, 8 MiB total excluding device alignment and upload staging. RGBA8
storage of the same dimensions would carry 32 MiB total. A one-texel clear border separates
each glyph from its neighbours. Sampling stays within the centres of the outer texels of that
rectangle. The largest padded bitmap fits a 1024 × 1024 coverage region or
a 512 × 512 colour plane.

Each region packs glyphs in shelves. On pressure, the atlas reclaims the least recently used
eligible region that the current placement pass has yet to reference. If every fitting region is
in use, placement can restart after reclaiming one region that contains glyphs from earlier
frames. Each region can trigger at most one restart per frame. Only written rectangles and their
padding become dirty. Dirty tracking maintains up to 16 pairwise-disjoint rectangles merged by
transfer cost, so distant regions and colour glyph planes upload their tight changed sub-rectangles
rather than a full bounding box. When the shared glyph index fills, any cold region can release index
entries, independently of the region receiving the next glyph. The frame's atlas eviction count
is the number of indexed bitmaps reclaimed. The core keeps up to 256 opened sized faces.
Opening a face at capacity closes the least recently used face that the frame has yet to use.
The cache keys include the sized face's lifetime, and shaped runs compare their owned UTF-8
bytes. If a frame exhausts its sized faces or atlas regions, intake returns an error and a
subsequent frame can try again.

A text's characters fall back from the family it names to the families after it, each the first
that holds the character, but only to families in the same group (`umber_face.group`, 0 unless
set; every face of a family in one group). So faces added in a group of their own, after the
others, change nothing those others draw or measure: a host can give one core its app's faces and a
tool's faces, and the app's text, a character none of its faces hold included, draws and measures
as it would without the tool's. Two characters look back before they fall back: one the named family
lacks draws from the family of the character before it where that family holds it, so a punctuation
mark several scripts' faces hold, as the Indic scripts' danda is, draws in the face of the text it
ends; and one of the inherited script (a combining mark, ZWJ or ZWNJ, a variation selector) draws
from the family of the character before it wherever that family holds it, so a cluster is shaped
whole in one face even where an earlier face holds its joiner. A core holds at most
`UMBER_MAX_FACES` (128) faces and refuses more, saying so, rather than keeping the first of them;
a character's family is found among the families that have a face, each face of one looked at once.

A text is shaped in runs, each of one family and one script: a character of a script of its own
starts a run where it differs from the run's, and one of no script of its own (Common, Inherited:
spaces, digits, punctuation, marks) joins the run it is in. Latin, Greek and Cyrillic, which HarfBuzz
shapes alike, share a run in one face, its script the first of them. A text has as many runs as it
needs, every character in a face that holds it however often its faces and scripts alternate; a
frame with no memory for a text's runs fails, saying so in `umber_error`. Each run goes to
HarfBuzz with its script, that script's direction, and no language, so a face's default forms draw
whatever locale the host runs in, and two hosts shape alike. A right-to-left script's run is shaped right to left, its glyphs
drawn in the order HarfBuzz gives them, but runs follow one another left to right in the text's
order; and a line breaks only at spaces, so a script written without them stays one word however long.

### Coordinates and edge snapping

Drawing commands take device-pixel coordinates whose integer pixels `i` have centres at `i + 0.5`.
Hosts convert logical window points to device pixels with explicit per-axis surface scales
`(scale_x, scale_y)` (`pw / ww`, `ph / wh`) via `umber_logical_to_pixel`, avoiding scalar density
assumptions when fractional scaling makes the two axes differ.

To align logical edges to whole device pixels without 1 px seams or overlaps between adjacent
boxes, `umber_snap_edge(logical, scale)` applies `ceilf(logical * scale - 0.5f)` (returning `0.0f`
on non-finite inputs, `scale <= 0`, or float overflow, and normalising `-0.0f` to `+0.0f`). For any
continuous half-open device interval `[e0, e1)`, integer pixel `i` satisfies `e0 <= i + 0.5 < e1`
if and only if `ceil(e0 - 0.5) <= i < ceil(e1 - 0.5)`. Adjacent logical intervals `[a, b)` and
`[b, c)` therefore snap independently per edge to `[snap(a), snap(b))` and `[snap(b), snap(c))`
even at exact half-integers. `umber_snap_rect` snaps all four edges independently into a half-open
`umber_rect` `{x, y, w, h}` (returning all zeroes for invalid, overflowing, or empty results), and
`umber_snap_clip` produces saturated `int32_t[4]` bounds suitable for `umber_frame.clips` and
`umber_overlay_clip`. `umber_rect_contains_pixel(rect, px, py)` tests the matching half-open
interval `[rect.x, rect.x + rect.w) x [rect.y, rect.y + rect.h)` so hit-testing agrees with sharp
pixel-snapped fills, clips, and borders to 0 px.

For typography at fractional display scales, `umber_snap_text_scale(raw_density, max_logical_extent, previous_scale)`
recovers the exact `1/120` Wayland fractional-scale lattice point whenever `max_logical_extent > 120`
and `raw_density` lies within integer-buffer rounding error (`0.5 / max_logical_extent + 1e-5`) of a
lattice point, preventing per-pixel font-strike oscillation during interactive resize. Sub-120 extents
hold a valid `previous_scale`, invalid densities fall back to `previous_scale` or `1.0f`, and genuinely
off-lattice scales are returned unchanged.

## Measuring

`umber_measure(umber, text, length, size, weight, family, wrap, breaks, capacity)` gives a text's
extent as it draws: the same runs and faces, synthetic bold, shaping, kept runs and rounding, so a
text command whose box is as wide as its width draws within it. Its width is the widest line's,
its line the height of its family's face at that size and weight. A line breaks at each line break
and, where `wrap` is above 0, after the spaces before the first word that would take it past `wrap`
pixels, a line holding a word at least; each line after the first has its first byte written into
`breaks`, as many as `capacity`, and `breaks` says how many there are. It needs no backend, so
layout can measure, as a Clay measure callback does, on a core opened with none before anything
draws. At whole pixel sizes, a text in one face has SDL_ttf's width (`TTF_GetStringSize`). A text
in several faces can measure a pixel wider than SDL_ttf measures it, where SDL_ttf starts each face's run on a whole
pixel past the last. Measuring shares the generational kept-run cache drawing uses and counts its
hits and shapes apart in the record. Kept runs enter a bounded nursery segment (2,048 entries,
262,144 glyphs, 1 MiB keys) and promote on reuse into two alternating hot segments (2,048 entries,
262,144 glyphs, 1 MiB keys each), isolating one-shot text from persistent labels; a single run
exceeding the nursery pool grows it to hold that run. Complete measurement results (extent and up to
1,024 break offsets) are kept in a parallel bounded generational cache keyed by face revision,
scale, weight, family, wrap width and UTF-8 bytes.

`umber_ellipsize` fits a caller-supplied valid UTF-8 line within a finite, nonnegative width in pixels
using the same measuring path. Pass a positive size that fits in an `int`, the byte length, and a
writable buffer whose capacity includes the terminating NUL. Text that fits, including an exact
fit, is copied byte for byte. `UMBER_ELLIPSIZE_START` keeps a suffix after
U+2026, and `UMBER_ELLIPSIZE_END` keeps a prefix before it. If the ellipsis is too wide, the result
is an empty line. Input and output may share a buffer. The function returns 1 on success and can
give the resulting `umber_extent`; it returns 0 and leaves both outputs untouched if the buffer is
too small or the call fails. Use the output bytes as the text of a `UMBER_TEXT` command with the
same size, weight and family.

The search uses a logarithmic number of measurements and shapes each candidate with its ellipsis
in place. Cuts fall between UTF-8 code points. Marks (including variation selectors), emoji
modifiers, emoji tags, and ZWNJ stay with the preceding code point. ZWJ joins both adjacent sides,
and consecutive regional indicators are grouped in pairs from the start of each run. These cut
rules cover a subset of UAX #29 grapheme boundaries. For example, a cut may fall between Hangul
leading and vowel Jamo or after the virama inside an Indic conjunct. Widths can vary with shaping
context, so the resulting text fits without a guarantee that it retains the most possible characters.

A lens takes what the frame holds when its backdrop command is about to draw: the frame's pass
breaks, the region around the lens is averaged down by a tent to a texel every `factor` pixels (the
largest power of two up to 16 that keeps the blur at least three texels deep), blurred by a
separable Gaussian across and along, and the pass resumes. On Vulkan, any consecutive burst of
backdrop takes reading the same source image executes in waves (downsamples, horizontal blurs,
vertical blurs) separated by batched image barriers rather than per-lens barriers.

Setting `umber_lens.backdrop` or `umber_material_placement.backdrop` to `UMBER_BACKDROP_SCREEN`
(`UINT32_MAX`) enables order-independent screen-space backdrop composition. A command `c` belongs
to the backdrop of a screen-space glass surface on `plane P` with bitmask `reflect_sources = S`
when all of the following hold: `c.plane < P`, `c.reflect < 32` (`UMBER_UNREFLECTED` = `255` and
reserved values `32..254` are excluded from all glass), `S == 0 || (S & (1u << c.reflect)) != 0`,
and `c` is not a command-indexed glass or part of a command-indexed glass's fallback span. Commands
inside a glass fallback span inherit that glass's `plane` and `reflect` group, and an elevated
glass shadow emitted from a glass command inherits that command's `plane` so it is excluded from
its own backdrop while remaining visible to higher-plane glass. Screen-space lenses with equal
`(plane, reflect_sources)` coalesce into one group unless `UMBER_OPT_NO_COALESCE` is set. When a
group's exact member set equals the paint-producing commands in a prefix `[0, x)` (`UMBER_TURN` and
skipped fallback spans exempt) and none of its lenses are required by a side compose block, the
planner resolves the group in place at command `x` (`umber_lens_row.backdrop = x`,
`backdrop_passes = 0`). Otherwise, the planner demotes any lower-plane glass referenced by a side
block to a side block as well (iterating to a fixed point) and schedules side compose blocks in
ascending plane order before the main pass. Each side block clears a target-owned `RGBA8_UNORM`
scratch image over the clamped bounding area of its takes (widened by the block's largest
downsample factor) with premultiplied `frame.clear`, draws only member instances overlapping at
least one widened take region in source order (synthesizing a reflected clear-folded fill when
needed), and runs its takes from the scratch image. The scratch image is created lazily per target,
resized and freed with its target, counted in `memory_allocated`, and excluded from the 128 MiB
lens blur texture budget. `umber_record.backdrop_passes` and `umber_record.backdrop_instances`
report side compose blocks and their drawn instances separately from main-pass `instances`,
`pass_breaks`, kind counts, and element costs; `umber_lens_row.backdrop` (also serialized in the
parallel `lens_backdrops` JSON array) reports either the resolved in-place command index or
`UMBER_BACKDROP_SCREEN`.

The lens composites as an instance like
any other: its rim bends and scatters what it shows, its blur is drawn more saturated, the tint
lies over it, and the result is dithered to the 8-bit target. Its region reaches past the lens by
as far as its rim may read there, and by the blur's own taps. The rim reads outward by its reach where
that is positive; read inward, at a depth `d` inside the edge, it reads `-reach k^2 + scatter k`
further in, `k = 1 - d / band`, which passes the lens's far side only where the lens is thinner than
that and `d` together. Each lens's region takes its own such reach; a lens drawn in at a fold, whose
outline is no box, takes the whole of its reach and scatter. Setting `umber_lens.rim_curve` in
`(0, 1]` shapes the rim into a curved-edge optical meniscus tapered along straight sides: let
`local = p - centre` and `inner = max(half_size - min(r_corner, min(half_size.x, half_size.y)), 0)`
using the quadrant's corner radius `r_corner`; along the longer straight edge (`inner.x >= inner.y`
and `abs(local.x) < inner.x`, or symmetrically along `y`), let
`edge_pos = clamp(1 - abs(local.x) / max(inner.x, 1), 0, 1)` (0 on curved ends, 1 at straight-edge
midpoints) and `taper = 1 - 0.45 * rim_curve * (edge_pos^2 * (3 - 2 * edge_pos))`, giving
`bend_k = lerp(k^2, k^3, rim_curve) * taper` and `scatter_k = lerp(k, k^2, 0.5 * rim_curve) * taper`
(`rim_curve == 0` leaves `k^2` and `k` unchanged).
The host chooses a tier with `umber_glass_mode` for subsequent Vulkan and WebGPU frames. Full
is the default and samples out to four Gaussian standard deviations on each axis. Reduced
keeps the same downsampling and refraction, and truncates the Gaussian at two standard
deviations. It uses fewer blur samples and a smaller backdrop region. Fallback draws the
caller's fallback commands with no backdrop capture, downsampling or blur. A visible lens
using that tier has outcome `UMBER_LENS_DISABLED` (`disabled` in JSON). A backend without
glass support uses the fallback commands in either glass tier and reports
`UMBER_LENS_NO_BACKDROPS` (`no-backdrops`). Frame timing and resource pressure do not change
the host's selection.

A lens's outline is its command's rounded box, or, where its `waist` is above 0, that box drawn in at
a fold, as a timeline's range draws in around a stretch it folds away: at the target's row
`fold` each side lies `waist` pixels inside the box, easing back to it over `span` pixels above and
below. The outline there is the box's signed distance plus `waist (1 - t^2)^2`, `t` the row's
distance from the fold over the span, divided by its change across a pixel, so its edge keeps the
coverage of a distance and its rim bends and scatters along the drawn-in edge. Lenses past 128 MiB of blur textures
in a frame, or whose padded backdrop texture exceeds the device's 2D render extent limits, draw
their fallbacks. `umber_faults` draws lenses with deliberate faults, so a judge of
their quality can be shown catching each: the dither left out, averaging down four times too far,
averaging down by one read a texel without the tent, and the blur left out.

All instances of a frame share one canonical 160-byte core representation (`umber_instance`) for
planning, optimization, captures, and autopsy replay. Backends declare whether they split draw ops
by primitive kind (`split_pipelines`) while preserving strict painter's order: on paged Vulkan and
WebGPU (`split_pipelines = true`), draws split across `flat` (`UMBER_FILL`, `UMBER_GRADIENT`,
`UMBER_BORDER`, plus unblurred shadows), `solid` (`UMBER_ARC`, blurred `UMBER_SHADOW`), `textured`
(`UMBER_IMAGE`, `UMBER_GLYPH`), `lens` (`UMBER_LENS`), and `punch` (`UMBER_PUNCH`, sharing `flat`'s
shader with punch blending) so untextured pipelines declare no texture bindings for peak occupancy
on tile-based GPUs; on bindless Vulkan (`split_pipelines = false`), standard shapes and lenses plan
directly into one bindless draw run and split only at directional/specular borders, punches, and
backdrop takes. Backends may pack eligible unturned sharp solid rectangles and ordinary monochrome
atlas glyphs into decoupled compact GPU instance buffers and specialized fast shaders while keeping
`umber_instance` untouched in core and WebGPU.
A punch, as a transparent window's see-through region is cleared, takes away what lies beneath by
its rounded box's coverage, colour and alpha alike, through the punch pipeline whose blend keeps
only what the coverage leaves.

## Materials

`UMBER_MATERIAL` draws a 2D surface whose appearance lives in `umber_frame.materials` and whose
per-draw geometry, fold, backdrop capture point, opacity, and overrides live in
`umber_frame.placements` (referenced by `umber_command.ref`). Frame-level lighting and shadow
geometry live in `umber_frame.studio` (defaulting to `umber_default_studio()` when `NULL`). Use
`umber_default_material()`, `umber_default_studio()`, and `umber_default_placement(material)` to
initialize structs with neutral defaults.

Appearance and placement are separated so many placements can share one `umber_material` entry with
a single GPU material upload. Material rows are packed lazily on demand: only distinct referenced
base entries plus placement-derived rows (`UMBER_MATERIAL_FLAG_TINT_OVERRIDE` or
`UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE`, where an explicit transparent-black `{0, 0, 0, 0}` tint
override is distinguished by flag from an absent override) and active `UMBER_LENS` rows are packed
and uploaded. Frames with no surviving material or glass lens instances upload zero material bytes
(`umber_record.material_bytes == 0`), even when `umber_frame.materials` is non-empty.

- **Opaque materials (`transmission <= 0`):** render through the dedicated opaque material pipeline
  inside the main pass with zero backdrop takes, zero pass breaks, zero lens rows, and direct-to-
  swapchain compatibility, shading rounded or folded outline coverage with `base_colour`, metallic
  and dielectric Fresnel studio lighting (when `studio_gain > 0`), self-emission (`emission`),
  positional rim light (when `rim_light_width > 0`), `placement.opacity`, and dithering, preceded
  by an analytic additive outer glow draw when `emission_glow > 0`. Any `placement.fallbacks`
  commands following an opaque placement with positive opacity are skipped during both take
  planning and command intake.
- **Transmissive materials (`transmission > 0`):** plan a backdrop take under the same
  `UMBER_MAX_LENSES`, 128 MiB planner budget, device 2D extent limits, and `umber_glass_mode`
  controls as `UMBER_LENS`, recording distinct `umber_lens_outcome` values (`glass`, `no-backdrops`,
  `too-many`, `past-budget`, `backdrop-after`, `unnamed`, `unseen`, `disabled`). When `frost > 0`,
  the take allocates two ping-pong `RGBA16F` scratch images, charges `16` bytes per low-resolution
  texel against the 128 MiB frame budget (matching legacy `UMBER_LENS`), and runs the tent
  downsample plus separable horizontal and vertical Gaussian passes; when `frost == 0`, it plans a
  1:1 copy-only take (`factor = 1`, `sigma = 0`, `radius = 0`) that allocates a single `RGBA16F`
  scratch image, charges `8` bytes per texel against the 128 MiB frame budget, requires only the
  downsample/decode pipeline (`down_main`, never `blur_main`), and executes only that single pass
  (recording one backdrop pass instead of three). The planner's per-take budget policy (`8` B/texel
  for copy-only takes, `16` B/texel for blurred and legacy takes) is distinct from the backend's
  observed live-allocation counter (`umber_memory`), which reports actual live device allocations
  across targets, textures, buffers, and scratch images. The backdrop take region adds a closed-form
  conservative sample margin covering `rim_band > 0` displacement, scatter, and rim softness
  (`1.70 * |refraction| + 1.35 * rim_scatter` for smooth corner bevels with any corner
  `r_i < band_eff`, and `|refraction| + rim_scatter` when `UMBER_MATERIAL_FLAG_MITRED_CORNERS`
  is set or all four corners satisfy `r_i >= band_eff`, plus `3.5 * rim_softness`) plus the analytic dome slope bound
  (`8 / (3 * sqrt(3)) * |bulge|` unfolded, plus
  `2 * rho0 * alpha * (16 / (3 * sqrt(3))) * |bulge| / span` when folded, where
  `rho0 = 0.5 * min(w, h)`, `wr = clamp(waist / rho0, 0, 1)`, and `alpha = wr * (2 - wr)`).
  Active transmissive geometry evaluates the analytic 2.5D heightfield: inradius-clamped rim band
  (`band_eff = min(rim_band, rho0)`), per-quadrant corner bevels (by default a unified C²
  super-ellipse `Lp` smooth corner guide with exponent `p = 4 - 2 * u` where `u = r_q / band_eff`
  and smooth boundary `k_cap` fade into `1` on straight edges when `r_q < band_eff`, or a crisp
  45-degree mitred cut-glass bevel directly on true radii `r_i` when
  `UMBER_MATERIAL_FLAG_MITRED_CORNERS` is set, while keeping coverage on true radii `r_i`, passing
  the raised optical radii `r_opt = min(max(r_true, band_eff), rho0)` to `continuous_edge_taper`
  in both modes, and producing byte-identical output across both modes for every wide quadrant
  with `r_q >= band_eff`),
  analytic rounded-box and normalized analytic folded-outline gradients, cubic/quartic rim slope
  (`rim_curve`), continuous whole-side `edge_gain` taper across all four sides between corner
  tangency points, inward `rim_scatter`, and the C¹ squared-distance spine dome (`bulge`,
  folded cleanly with `waist`/`span`), displacing samples by `q = p + refraction * (disp_rim + grad_dome)`.
  For an unfolded dome, non-inverting everyday magnification at the centre satisfies
  `4 * refraction * bulge / rho0 < 1` (positive centre transverse Jacobian
  `1 - 4 * refraction * bulge / rho0 > 0`); stronger curvature inverts the interior image
  deliberately, while folded geometry adds the pinch derivative and rim displacement also alters
  the sample mapping. By default (`UMBER_FROST_LINEAR`), backdrop downsampling decodes each
  premultiplied sRGB source texel to premultiplied linear light before tent weighting — splitting
  factors `f >= 2` (and `UMBER_FROST_EXACT` factors `f >= 8`) into a horizontal 1D tent pass into
  a shared size-bucketed `RGBA16F` scratch image clamped to the active vertical source span
  followed by a hardware-bilinear-paired vertical 1D tent pass — blurs in
  linear `RGBA16F`, applies Rec.709 `vivid` without upper clamp, blends linear `tint` and partial
  `transmission` (`base_colour`), and encodes once to sRGB; setting `UMBER_FROST_EXACT` or
  `UMBER_MATERIAL_FLAG_EXACT` keeps encoded-sRGB downsampling, blurring, and clamped grading.
  When `rim_band > 0` and `rim_softness > 0`, the take additionally plans a dedicated 2D isotropic
  separable Gaussian rim backdrop at effective sigma `hypot(frost, rim_softness)` (charging `16`
  bytes per rim texel against the 128 MiB budget and requiring the blur pipeline even when
  `frost == 0`), while keeping the body take untouched so clear glass (`frost == 0`) stays sharp in
  the interior. In the fragment shader, rim reads blend smoothly from the body backdrop to the
  softened rim backdrop over `smoothstep(0, 1, 2 * k) * clamp(2 * rim_softness, 0, 1)` while
  preserving `refraction` and inward `rim_scatter`. When `rim_softness == 0`, no rim take is
  planned and rendering takes the unmodified body path.
  Transmissive materials preserve destination alpha by coverage-weighted replacement
  (`out = c * S_premul + (1 - c) * D_premul`), using single-pass dual-source blending on Vulkan
  devices that support `dualSrcBlend` (`glass_blend=dual`) and a portable per-instance
  `PUNCH + ADD` pair in painter's order on Vulkan devices without `dualSrcBlend`
  (`glass_blend=punch_add`) and unconditionally on WebGPU. Against the float32 L1 scalar reference,
  transport precision per pane is bounded by `<= 1` LSB/channel for `UMBER_FROST_EXACT` across
  `vivid` in `[-1.0, 1.0]` (covering Liquid Glass saturation in `[0.0, 2.0]`) and for
  `UMBER_FROST_LINEAR` across `vivid` in `[-1.0, 0.5]` (covering Liquid Glass saturation in
  `[0.0, 1.5]`). Outside those intervals, 10-bit `RGBA16F` half-ULP rounding (`2^-12` per pass)
  amplified by Rec.709 channel cancellation is bounded per pane by `<= 1 + ceil(0.4 * g)`
  LSB/channel in `UMBER_FROST_EXACT` (across up to three `RGBA16F` passes: `g = vivid` for
  `vivid > 1.0`, `g = -1.0 - vivid` for `vivid < -1.0`) and `<= 1 + ceil(1.5 * g)` LSB/channel in
  `UMBER_FROST_LINEAR` (where channel cancellation lands in the `12.92x` sRGB dark toe:
  `g = vivid` for `vivid > 0.5`, `g = -1.0 - vivid` for `vivid < -1.0`). Because the `<= 1` LSB parity contract applies per pane, `N` stacked
  partially translucent `RGBA8` composites may accumulate up to `N` LSB against sequential
  floating-point L1 composition, while Vulkan `glass_blend=dual` and `glass_blend=punch_add` agree
  within `<= 1` LSB per pane. Universal interleaved-gradient
  screen-pixel dithering (disabled by `UMBER_FAULT_UNDITHERED`) applies across opaque, fallback,
  exact, and linear glass outputs, scaled by output alpha so transparent pixels stay zero;
  `roughness` stays independent from `frost`. `UMBER_LENS` lowers onto a legacy-compatibility
  exact-mode transmissive GPU material row preserving `UMBER_STAT_LENS`, legacy Liquid Glass
  rim/fold semantics, legacy opaque-alpha `OVER` compositing, and all lens counters.
- **Studio lighting, anchors, and positional rim light:**
  - **Studio softboxes and ambient (`studio_gain > 0`):** both opaque/fallback and transmissive
    materials evaluate the un-tapered analytic surface normal gradient `grad_normal = grad_rim + grad_dome`
    (independent of `refraction`, so sloped bevels and domes reflect even when `refraction == 0`).
    The view reflection vector `R = (-2 * g.x, -2 * g.y, 1 - |g|^2) / (1 + |g|^2)` stays finite and
    smooth across grazing `>= 45°` slopes (`|g| >= 1`, `R.z <= 0`) without `R_z` division, guarding
    extreme gradients cleanly toward `(0, 0, -1)`. The studio rig evaluates a three-band ambient
    hemisphere (`ambient_zenith`, `ambient_horizon`, `ambient_nadir`) plus up to four rectangular
    angular softboxes (`studio.light_count`, clamped to `4`) whose directions shift subtly with the
    normalized anchor coordinates `(ax, ay)` and whose `right` orientation hints are
    exponent-rescaled on the CPU without mantissa rounding and normalized/orthogonalized in extended
    double-float precision on the GPU (falling back to a Duff orthonormal basis when zero or
    collinear with the shifted light direction). `roughness` softens the softbox edges independently
    of glass `frost`.
    Dielectric and metallic Fresnel coupling (`ior`, `metallic`, Schlick
    `f_d = f0 + (1 - f0) * (1 - cos_theta)^5`, conductor `f_m = base_lin + (1 - base_lin) * (1 - cos_theta)^5`,
    `f_eff = lerp(f_d, f_m, metallic)`) blends the diffuse-environment-lit body (`studio_diffuse_env`)
    with studio reflection and self-emission (`emission`) in linear light
    (`body_lin * (1 - metallic) * (1 - f_d) + f_eff * lstudio + em_lin`), updating premultiplied
    output alpha (`sa = body_a + (1 - body_a) * max(spec_a, metallic, clamp(emission[3], 0, 1))`)
    before sRGB encoding and dithering. Setting `studio_gain == 0` disables studio lighting and
    diffuse-environment scaling while keeping metallic attenuation, Beer-Lambert absorption, and
    self-emission active.
  - **Beer-Lambert absorption (`absorption`, `elevation`):** transmissive materials (both linear
    and exact frost modes) and intrinsic `fallback_colour` fallbacks attenuate transmitted linear
    radiance per channel by `exp(-absorption * thick)`, where
    `thick = max(elevation, 0) + max(h_rim + h_dome, 0)` sums virtual elevation with the analytic
    bevel and dome heightfield thickness. Attenuation covers the entire finite float32 thickness
    range (`elevation + max(h_rim + h_dome, 0) <= FLT_MAX`) within `<= 1` LSB of
    `umber_ref_composite_rgba8`, and explicitly short-circuits zero-absorption channels
    (`absorption[c] <= 0`) to `1.0` so overflowing thickness sums
    (`elevation + max(h_rim + h_dome, 0) > FLT_MAX`) never trigger IEEE `0 * Inf = NaN`.
  - **Self-emission and analytic outer glow (`emission`, `emission_glow`):** `emission[0..2]`
    (straight sRGB) scaled by linear strength `emission[3]` adds directly in linear surface light.
    When `emission_glow > 0`, `emission[3] > 0`, and `emission[0..2]` is non-black, the core emits
    an analytic outer glow instance (`UMBER_PIPE_MATERIAL_GLOW`, zero backdrop bindings, expanded
    in IEEE double precision until the Gaussian tail falls below `0.35 / 255` and clipped to the
    active clip/viewport before quad placement) immediately before the
    material surface (and after any backdrop take, so glass never refracts its own glow; suppressed
    when a transmissive placement falls back to caller-authored `placement.fallbacks > 0` commands).
    The glow shader evaluates the exact rounded-box or folded exterior distance, Gaussian coverage
    `0.5 - 0.5 * erf(d / (emission_glow * sqrt(2) / 2))`, linear-to-sRGB radiance
    `glow_srgb = linear_to_srgb(em_base * scale)`, and premultiplied alpha
    `glow_a = max(clamp(scale, 0, 1), max(glow_srgb))` with hardware additive (`ONE`, `ONE`)
    blending on `RGBA8_UNORM`. Over opaque black or punched clear targets, hardware additive output
    matches linear-light addition within `<= 1` LSB/channel while preserving `RGB <= A` and direct-
    to-swapchain execution (zero pass breaks, zero `RGBA16F` scratch); over lit non-black targets,
    hardware `ONE, ONE` accumulates in encoded `RGBA8_UNORM` without requiring a backdrop readback.
  - **Light anchors (`light_anchor`):** `UMBER_ANCHOR_SCREEN` (the default) anchors both studio
    softbox parallax `(ax, ay)` and positional rim-light projection to the full viewport (and rotates
    `grad_normal` into screen space on turned placements), so identical elements placed at
    different screen coordinates reflect their shared environment consistently; `UMBER_ANCHOR_ELEMENT`
    (or `UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT`) anchors both to the element's local box, so identical
    elements shade identically regardless of screen position.
  - **Positional rim light (`rim_light_width > 0`):** evaluates a directional specular band along the
    true outline SDF (`band_cover(-d_true, min(w, h), rim_light_width)`) across opaque, fallback, and
    transmissive materials (skipped on legacy `UMBER_LENS`), interpolating `rim_light_colour`,
    `rim_light_colour2`, and `rim_light_tail` along `rim_light_angle` (with per-placement colour and
    angle overrides via `UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE`). The rim highlight composites
    Porter-Duff `OVER` the shaded material surface in the same draw: opaque outputs
    `rim + (1 - rim.a) * surface`, while transmissive outputs `rim + (1 - rim.a) * surface` with
    combined coverage `cover + rim.a - cover * rim.a` identically across both `glass_blend=dual` and
    `glass_blend=punch_add` (including `material_glass_punch_main`). Because the rim highlight is
    composed in floating point before a single target blend, it stays within `<= 1` LSB/channel of
    continuous single-pass floating-point compositing (and `<= 1` LSB between `glass_blend=dual` and
    `glass_blend=punch_add`), while sequential two-pass `uint8_t` compositing (`surface` quantized
    to 8-bit, then `rim_light` quantized to 8-bit) can differ by up to `<= 2` LSB whenever either
    surface or rim alpha is non-trivial (`0 < a < 1`, including intrinsic translucent surface or rim
    alpha even at full geometric coverage and full placement opacity).
- **Fallback contract:** when a transmissive placement draws as glass, any following
  `placement.fallbacks` commands are skipped during both take planning and command intake. When
  glass cannot draw:
  - With `placement.fallbacks == 0`, the material renders through the opaque material pipeline
    using its opaque `fallback_colour` (zero takes, zero pass breaks).
  - With `placement.fallbacks > 0`, no material instance is emitted and the following
    `placement.fallbacks` commands execute and are planned in place with unturned placement geometry.
- **Input sanitization:** non-finite (`NaN`, `±Inf`) and out-of-range material, placement, and
  studio inputs are normalized deterministically before both backdrop take planning and GPU packing:
  - Clamped to `[0, 1]` with non-finite mapped to `0`: `base_colour`, `emission[0..2]`, `tint`,
    `rim_light_colour`, `rim_light_colour2`, `fallback_colour[0..2]`, `rim_light_tail`, `metallic`,
    `transmission`, `rim_curve`, `edge_gain`, `placement.opacity`, and `studio.shadow_alpha`.
  - Clamped to `[0, 1]` with non-finite mapped to `0.15`: `roughness`.
  - Positive finite with non-positive or non-finite mapped to `1.5`: `ior`.
  - Non-negative finite with negative or non-finite mapped to `0`: `frost`, `rim_band`,
    `rim_scatter`, `rim_softness`, `studio_gain`, `elevation`, `emission[3]`, `emission_glow`, `absorption[0..2]`,
    `rim_light_width`, studio `half_angle_x`/`half_angle_y`, `radiance`, `ambient_*`, and
    `shadow_blur_scale`.
  - Signed finite with non-finite mapped to `0`: `refraction`, `vivid`, `bulge`, `rim_light_angle`,
    studio `dir`, `right`, and `shadow_dir`.
  - Fold pinch (`fold`, `waist`, `span`) is active only when all three values are finite with
    `waist > 0` and `span > 0`; otherwise the fold is disabled (`fold = 0`, `waist = 0`, `span = 1`).
  - Fallback and turn command counts saturate at `frame.count` without 32-bit wraparound.

Materials upload into a dedicated read-only GPU storage buffer (`192` bytes per entry, bounded by
the device's `maxStorageBufferRange` on Vulkan) paired with a `256`-byte studio uniform block bound
only by the dedicated opaque, glow, and glass material pipelines (set 1 on bindless Vulkan, set 2 on paged
Vulkan and WebGPU), keeping `umber_instance` at `160` bytes and leaving the standard
flat/solid/textured shaders untouched. `umber_record.material_bytes` reports the uploaded material
and studio bytes and is included in `bytes_uploaded` and `umber_record_json`.

### Material property reference

Core planning and command intake use `transmission` to select the opaque or glass pipeline, `frost`,
`refraction`, `rim_band`, `rim_scatter`, `rim_softness`, `bulge`, and fold parameters to size backdrop takes,
`emission` and `emission_glow` to size and schedule additive outer glow instances, and
placement `backdrop` and `fallbacks` to schedule backdrop capture and fallback spans. Both the
opaque and transmissive material shaders evaluate shape coverage (including placement `fold`,
`waist`, and `span`), analytic rim and dome surface normals and heights (`rim_band`, `rim_curve`,
`bulge`), Beer-Lambert optical absorption (`absorption`, `elevation`), metallic and dielectric
Fresnel studio softbox and ambient lighting (`metallic`, `studio_gain`, `roughness`, `ior`,
`light_anchor`, and `umber_studio`), self-emission (`emission`), positional rim light
(`rim_light_*` and placement rim-light overrides), placement `opacity`, and dithering; the
transmissive glass shader additionally evaluates rim displacement (`refraction`, `edge_gain`), rim
scatter (`rim_scatter`), 2D isotropic rim reflection softness (`rim_softness`), and colour grading (`vivid`, `tint`, and placement `tint` override). The
`umber_studio` elevation shadow fields (`shadow_dir`, `shadow_blur_scale`, `shadow_alpha`) control
a premultiplied black shadow for positive elevation. The direction times elevation offsets the
shadow in screen space, and the blur diameter is at least one pixel. Placement opacity multiplies
the studio shadow alpha.

A material emits its shadow after its backdrop take and before its glow and surface. Subsequent
takes can see the shadow. For turned glass, the take bounds enclose the turned footprint plus
optical displacement and filtering support, aligned to the downsample grid. The clip gates writes,
and the shader rotates local refraction and scatter into screen space before sampling the take.
Intrinsic fallback emits the shadow, while a scoped fallback span
supplies its own drawing. The shadow quad is clipped independently of the surface. Simple
unturned, uniform-radius outlines with precise shifted origins reuse the rounded-box shadow
pipeline. Other outlines use the opaque material pipeline to evaluate the shifted silhouette.
Both paths blend over the target and are excluded from opaque occlusion.

| Group | API field | Scope / default | Contract and units |
| --- | --- | --- | --- |
| Surface | `base_colour[4]` | Material; `(1, 1, 1, 1)` | Intrinsic straight sRGB RGBA surface colour in `[0, 1]`; shaded by the opaque pipeline and partial-transmission glass (`1 - transmission`), modulated by `studio_diffuse_env` when `studio_gain > 0`, and used as conductor Fresnel reflectance when `metallic > 0`. |
| Surface | `metallic` | Material; `0` (`0..1`) | Dielectric (`0`) to conductor (`1`) metallic factor blending dielectric Fresnel `f_d` to conductor Fresnel `f_m` and attenuating diffuse/transmitted body light by `1 - metallic`. |
| Surface | `roughness` | Material; `0.15` (`0..1`) | Specular roughness factor controlling studio softbox edge softness independently from glass `frost`. |
| Surface | `emission[4]`, `emission_glow` | Material; `0` | Unlit straight sRGB RGB in `[0, 1]`, non-negative linear strength in `emission[3]` added in linear surface light, and outer glow Gaussian diameter in px emitted via `UMBER_PIPE_MATERIAL_GLOW` (`ONE`, `ONE` additive). |
| Optics | `transmission` | Material; `0` (`0..1`) | Clamped to `[0, 1]`; `<= 0` selects the opaque pipeline and skips backdrop capture, `> 0` plans a glass backdrop take. |
| Optics | `frost` | Material; `0` px | Non-negative Gaussian blur standard deviation in pixels for the captured backdrop take (`0` runs a 1:1 copy-only single-pass take with one scratch image and no blur passes). |
| Optics | `frost_space` | Material; `UMBER_FROST_LINEAR` | Backdrop transport and grading space (`UMBER_FROST_LINEAR` decodes to linear light per texel before tent filtering and encodes once after grading; `UMBER_FROST_EXACT` or `UMBER_MATERIAL_FLAG_EXACT` blurs and grades in encoded sRGB). |
| Optics | `refraction` | Material; `0` px/slope | Signed finite backdrop sample displacement per unit height slope ("Bends inside / outside"): negative pulls outside content inward (Liquid Glass rim pull); positive magnifies inward. |
| Optics | `ior` | Material; `1.5` | Positive finite index of refraction governing dielectric Schlick Fresnel coupling (`f0 = ((ior - 1) / (ior + 1))^2`) when `studio_gain > 0`; defaults to `1.5` on invalid input. |
| Optics | `absorption[4]` | Material; `0` | Non-negative RGB optical density per pixel attenuating transmitted and intrinsic fallback linear light by `exp(-absorption * thick)` over `thick = max(elevation, 0) + max(h_rim + h_dome, 0)`. |
| Rim & Grade | `rim_band` | Material; `0` px | Non-negative width of the perimeter bevel inward from the outline, clamped to the inradius `rho0 = 0.5 * min(w, h)`; corners with `r_i >= band_eff` use the circular bevel, while tight corners (`r_i < band_eff`) use a smooth C² super-ellipse (`Lp`, `p = 4 - 2u`) bevel by default or a 45-degree mitred facet when `UMBER_MATERIAL_FLAG_MITRED_CORNERS` is set (skin key `rim-corners`: `smooth` \| `mitred`; Studio observable `Corner bevel`), while coverage always stays on true radii `r_i`. |
| Rim & Grade | `flags` (`UMBER_MATERIAL_FLAG_MITRED_CORNERS`) | Material; `0` (`smooth`) | Selects mitred 45-degree cut-glass corner bevels on `r_i < band_eff` (skin key `rim-corners`: `smooth` \| `mitred`; Studio observable `Corner bevel`). Leaves wide quadrants (`r_q >= band_eff`) byte-identical via shared `r_opt` edge-taper tangencies and keeps the `1.0` take-margin bound (`|refraction| + rim_scatter`) instead of the `1.70 / 1.35` smooth tight-corner bound. |
| Rim & Grade | `rim_curve` | Material; `0` (`0..1`) | Blends the rim bevel slope from quadratic (`0`) to a sharper cubic meniscus (`1`). |
| Rim & Grade | `edge_gain` | Material; `0` (`0..1`) | Continuous whole-side displacement taper in `[0, 1]` that softens rim pull and scatter along straight edges between optical corner tangency points (does not attenuate `grad_normal`). |
| Rim & Grade | `rim_scatter` | Material; `0` px | Non-negative anisotropic inward spread across the rim band softening sharp refracted edges. |
| Rim & Grade | `rim_softness` | Material; `0` px | Non-negative 2D isotropic Gaussian softness sigma in pixels for the rim's reflected backdrop read, independent of interior `frost` (`0` disables the dedicated rim blur take). |
| Rim & Grade | `vivid` | Material; `0` | Signed finite Rec.709 saturation adjustment applied to the transmitted backdrop grade. |
| Rim & Grade | `tint[4]` | Material (+ placement override); `0` | Straight sRGB RGBA scattering colour in `[0, 1]` blended over the transmitted backdrop. |
| Highlight | `light_anchor` | Material; `UMBER_ANCHOR_SCREEN` | Light anchor enum (`UMBER_ANCHOR_SCREEN` anchors studio parallax and rim light to the viewport; `UMBER_ANCHOR_ELEMENT` or `UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT` anchors both to the element box). |
| Highlight | `rim_light_colour[4]`, `rim_light_colour2[4]`, `rim_light_width`, `rim_light_angle`, `rim_light_tail` | Material (+ placement override); width `0`, angle `60` deg | Directional specular rim highlight colours in `[0, 1]`, non-negative width in px, signed angle in clockwise degrees (0 right, 90 down), and `tail` in `[0, 1]`, composited `OVER` the shaded surface. |
| Highlight | `studio_gain` | Material; `1` | Non-negative studio light and diffuse-environment scale factor (`0` disables studio lighting). |
| Depth | `elevation` | Material; `0` px | Non-negative virtual height in pixels added to positive heightfield thickness for Beer-Lambert optical absorption and used to scale the studio shadow offset and blur. |
| Depth | `bulge` | Material; `0` | Signed finite C¹ squared-distance dome curvature parameter across the interior spine (folded cleanly with `waist`/`span`, driving both glass refraction and studio surface normals); for an unfolded dome, non-inverting everyday magnification at the centre satisfies `4 * refraction * bulge / rho0 < 1` (folded geometry adds the pinch derivative and rim displacement also alters the sample mapping). |
| Fallback | `fallback_colour[4]` | Material; `(0.9, 0.9, 0.92, 1)` | Opaque straight sRGB RGB in `[0, 1]` rendered when a transmissive placement falls back with `placement.fallbacks == 0`. |
| Placement | `fold`, `waist`, `span` | Placement only; `0` | Horizontal pinch around row `fold` with depth `waist` and half-span `span` in pixels; active only when all three are finite with `waist > 0` and `span > 0`. |
| Placement | `backdrop`, `opacity`, `fallbacks`, `flags` | Placement only; `opacity = 1` | Command-stream backdrop capture point, opacity clamped to `[0, 1]` (non-finite -> `0`), optional scoped fallback command count, and override bitmask. |

## Targets and lifetimes

A backend is the device; what a frame draws into is a target, made apart from it:
`umber_offscreen_target` keeps its pixels for `umber_target_capture` and `umber_target_read`, and
the Vulkan backend's `umber_window_target` presents to a surface made with the backend's instance,
and the WebGPU backend's `umber_webgpu_canvas_target` to a page's canvas.
`umber_background_target` is an offscreen target for work no frame shown waits for (see
[Background targets](#background-targets)). `umber_draw(umber, target, frame, record)` draws one
frame into one target. `umber_target_resize` makes a target another size without waiting: the image
it had goes once the frames that use it have finished. A window's target makes its swapchain again
before its next frame, and whenever the surface says it is out of date or suboptimal, at the size the
surface gives where it gives one, without waiting: the swapchain before and its present semaphores
go once the presents to them have finished (see [The Vulkan backend](#the-vulkan-backend)). A
surface with no area draws nothing until it has some, and what that frame would have uploaded, the
glyphs it placed and the images given before it, goes up with the next frame drawn. A frame kept
by `umber_target_capture` has the size it was drawn at, which a window's target may have taken from
its surface during the draw: `umber_target_captured` gives it, and `umber_target_read` copies the
frame only into a buffer that holds it. `umber_target_read` waits for the kept frame;
`umber_target_done` is a strictly side-effect-free, non-blocking query that reports whether the
captured frame is ready to read without triggering device recovery or capture replay, and `umber_target_ready`
whether a frame drawn into a target now would start without waiting for an earlier frame of its
lane. `umber_backend_query_info(backend, &info)` (and `umber_query_backend_info(umber, &info)`)
returns a non-blocking, side-effect-free snapshot of backend render limits (`max_render_width`,
`max_render_height`), glass/queue capabilities (`no_lenses`, `no_blur`, `background_apart`, `lost`),
a monotonic `device_generation` (starting at `1` and incremented on every device recovery or switch),
cumulative recovery counters (`recovered_devices`, `recovered_memory`, `recovered_surfaces`,
`recovered_cpu`), and a deterministic machine-readable `cache_id` that excludes warm/cold pipeline
cache state. `umber_target_wait_presents(target, max_in_flight, timeout_ns)` bounds in-flight window
presents using `VK_KHR_present_wait2` (or `VK_KHR_present_wait` when unavailable), returning `1` when
satisfied or unsupported, `0` on timeout, and `-1` on unrecoverable error; `umber_vulkan_describe`
reports `present_wait=wait2|wait1|off`. `umber_target_set_stale_check(target, check, ctx)` registers
an optional pre-acquire callback that skips stale frames cleanly before swapchain acquire (setting
`UMBER_RECORD_SKIPPED | UMBER_RECORD_STALE` without acquiring a swapchain image or idling the device).
Closing an offscreen target waits for nothing: its memory goes once the frames drawn so far
have finished. A window's target waits for its presents and the device as it closes, as its swapchain must.

Images have explicit lifetimes: `umber_image` makes or replaces one, `umber_image_drop` lets it
go, and either frees the image it displaces only once the frames drawn with it have finished,
without waiting for the device. `umber_faces` replaces the faces text draws in. `umber_prepare`
readies a frame so that drawing it first costs what drawing it again does: it shapes and rasterises
the frame's text, draws the frame once into an offscreen target of its own, out of sight, and waits
for it, so its glyphs and images go up and every texture it reads is read once, then makes its
lenses' textures in each slot of the frames in flight that holds no unfinished frame. A cold first
frame need not show. With no backend, or one without the `prepare` op, it shapes and rasterises
alone.

### Wayland layer-shell overlays

Open the Vulkan backend with `VK_KHR_surface` and `VK_KHR_wayland_surface` in its instance
extensions. Create a `wl_surface` and give it a `zwlr_layer_surface_v1` role. Set its layer-shell
properties, commit the surface without a buffer, then wait for and acknowledge its first configure.
[Layer-shell protocol](https://raw.githubusercontent.com/swaywm/wlr-protocols/master/unstable/wlr-layer-shell-unstable-v1.xml)

Create a `VkSurfaceKHR` with `vkCreateWaylandSurfaceKHR` using `umber_vulkan_instance` and pass
it to `umber_window_target` with `transparent = true` and `vsync = false`. Supply
`make_surface` with a context that can recreate the Vulkan surface on the same live Wayland
display and surface. Use `clear = 0x00000000` for transparent pixels, leave the opaque region
unset for translucent content, and check `umber_vulkan_window_alpha` for premultiplied alpha
support. Pass configured or chosen dimensions in target pixels and update them with
`umber_target_resize` on later configures.

Request `wl_surface_frame` and install its listener before calling `umber_draw`. When
`umber_vulkan_window_presented(target)` is nonzero, leave the frame's attach, damage and commit to
`vkQueuePresentKHR` and dispatch Wayland for the callback. A zero-area surface, a present
rejected as out of date, or a window acquire or in-flight frame slot wait that exceeds
`acquire_timeout_ns` (default 100 ms when left zero; pass `UINT64_MAX` to wait without bound)
returns 1 from `umber_draw` and 0 from `umber_vulkan_window_presented`. A timeout also sets
`UMBER_RECORD_BUSY` alongside `UMBER_RECORD_SKIPPED` and makes `umber_vulkan_window_busy(target)`
return nonzero without marking the surface or backend lost, letting the host re-check stop,
hidden, or newer frame state before retrying.
When `umber_vulkan_window_presented` returns 0, destroy the callback proxy with `wl_callback_destroy` and clear the
outstanding callback pointer. Keep the frame pending after a skip and arrange a retry when the
surface can draw again. Request a fresh callback before that draw. Handle a return of 0 from
`umber_draw` through `umber_error`. [Vulkan Wayland WSI specification](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)

On hide, stop scheduling frames, release the outstanding callback, and close the target before
destroying the layer role and `wl_surface`. The core and backend can stay open for the next
surface; a process that tears down the renderer closes the core before the backend. For fast
repeated cold opens, create an application cache directory under
`${XDG_CACHE_HOME:-$HOME/.cache}` and pass it as `pipeline_cache_dir` on every open.

### Background targets

A caller that draws and reads back work of its own between its frames, a quality gate's steps for
one, draws it into a background target, so no frame shown ever waits for it. A backend runs frames
on two lanes. The front lane draws windows and offscreen targets; the background lane draws
background targets, with command buffers, fences, descriptor sets, instance buffers and lens
textures of its own, and in the Vulkan backend on a queue of its own where the drawing family gives
two, at the lower priority (`umber_background_apart` says whether it has one, and
`umber_vulkan_describe` says `background=own`, else `shared`).

- A frame waits only for an earlier frame of its own lane, and only when every slot of that lane
  holds one unfinished: the frames-in-flight backpressure of a ring that is drawing faster than
  the GPU. A front frame never waits for a background one, whatever the background lane holds.
- On the GPU, a background frame runs after the front frames submitted before it, so it reads the
  images they took up. A front frame runs after a background one only where it draws an image that
  background frame took up and has not finished.
- A background frame draws no text and takes up only the images it draws; the atlas's changes,
  the text's counts and the images' bytes stay for the next front frame, and `umber_finish` with
  no record never names it.
- With `background=shared`, the lanes keep their own slots but share the queue: a front frame
  still never waits on a background frame's fence, but the GPU may run the front work submitted
  after a background frame only once that frame has run, and a front frame waiting for its own
  earlier frames then waits behind it. A submitted frame cannot be taken back off the queue, so
  no schedule makes that safe while frames are drawn: a caller that keeps its frames on time draws
  nothing into a background target where `umber_background_apart` gives 0.

## The record

`umber_draw` fills a `umber_record` and `umber_finish` waits for the frame that record was drawn
with and adds its GPU times, whatever frames were drawn after it, as long as its lane's ring still
holds its timestamps; finishing a record again leaves the same times in it.
`umber_poll_record(umber, record)` performs a strictly non-blocking completion check for a single
record without waiting on GPU fences: it returns `UMBER_POLL_PENDING` while in flight,
`UMBER_POLL_COMPLETE` once finished (populating GPU timing fields and element pass credits, and
marking the record settled so a subsequent poll is idempotent and returns `UMBER_POLL_EXPIRED`),
`UMBER_POLL_EXPIRED` when the record belongs to another core, was skipped, forgotten, already settled,
or evicted from the ring, and `UMBER_POLL_ERROR` on invalid arguments or backend/device error.
A non-NULL `record`
passed to a visible `umber_draw` stays tracked for `umber_finish(umber, NULL)` (preserving retries
for deferred timestamps or repeated failure checks) until `umber_forget_record(umber, record)`
detaches it or a subsequent visible `umber_draw` replaces it. It always holds CPU spans (intake, batching, upload, recording, submit, presenting), the
frame's whole GPU time (`UMBER_RECORD_GPU_TIMED` in `flags` when backend timestamps arrived,
`UMBER_RECORD_SKIPPED` when the backend skipped drawing, `UMBER_RECORD_BUSY` when that skip
came from a bounded window acquire or slot wait timing out, `UMBER_RECORD_STALE` when a target
stale check fired before acquire, and `UMBER_RECORD_OUT_OF_DATE` when a submitted frame's window
present returned `VK_ERROR_OUT_OF_DATE_KHR` so retryable non-busy present skips are distinct from
hard draw errors and busy skips) and counts (instances, draws, pipeline and
descriptor binds, pass breaks, lenses drawn and drawn as their fallbacks, bytes uploaded by kind,
atlas hits, misses and evictions, runs shaped and kept, glyphs drawn, texts whose last pixel lies
past their box's right edge by more than half a pixel, texts measured since the frame before with
the runs measuring shaped and found kept, those measured before a `umber_prepare` among them, device
memory, and what the backend recovered from since it opened). `umber_recording` asks for more:
per-kind instance and clipped quad pixel counts (`kind_instances`/`kind_pixels`, `UMBER_RECORD_KINDS`),
GPU timestamps per pass (`upload`, each `main` stretch, each lens backdrop's `lens-down`,
`lens-blur-x` and `lens-blur-y` passes, `readback` or `present`, `UMBER_RECORD_PASSES`), and a row per element (`UMBER_RECORD_ELEMENTS`): its commands,
instances, glyphs, the pixels its quads cover within their clips (a glyph its clip cuts counted by
the part it leaves), the GPU time of passes of its own, the CPU time
taking its commands in, counted from the first of a run of its commands to the next element's,
and its box, the boxes of its commands each cut to its clip, together. When a frame exceeds
`UMBER_MAX_ELEMENTS` during command intake or pass GPU attribution, `UMBER_RECORD_ELEMENTS_OVERFLOW`
is set in `flags` and `umber_overflow_elements(umber, record, &ids, &count)` reports the distinct
non-zero element IDs dropped for that lane's latest submitted draw and its finish (returning 1 when
complete, or 0 if allocation failed or the record is no longer current). With the rows comes one for
each lens command, as many as 64, which `UMBER_RECORD_LENSES` asks for without the element rows:
its element, its command, its box, its backdrop's region where one was planned, and its outcome,
`glass` or why its fallbacks drew in its place (`no-backdrops`, `too-many`, `past-budget`,
`backdrop-after`, `unnamed`, `unseen`). An overlay's commands and instances, and its
CPU time, are counted apart from the frame's ([Overlays](#overlays)).
`umber_record_json` writes it as one line of JSON: an element row as `[element, commands, instances,
glyphs, pixels, gpu_ns, cpu_ns, x, y, w, h]`, a lens row as `[element, command, outcome, x, y, w, h,
region x, y, w, h]`.

## Overlays

`umber_overlay(umber, draw, data)` has `draw` draw over every frame drawn into a window or
offscreen target from then on, in the same frame, after the frame's commands, with umber's own
commands: fills, gradients, borders, arcs, shadows, text and images, given through the sink it is
handed (`umber_overlay_command`, `umber_overlay_clip`, `umber_overlay_text`). A lens or punch an
overlay gives draws nothing, and its commands have no element rows. The callback runs after intake
of the frame's own commands and before the passes are planned. A full glyph atlas or a change in
glass capability can require a fresh plan. When intake reaches the overlay again, the callback
receives the rebuilt record under the same frame number. The submitted plan uses the commands
from its own callback.

The overlay's instances join the frame's last draw. Draws, pass breaks and GPU passes are the same
as for the frame alone. Background targets and `umber_prepare` omit the overlay. The record
counts its commands and instances separately in `overlay_commands` and `overlay_instances`.
The frame's `instances` counts its own commands' instances. `overlay_ns` includes the final
callback, intake of its commands, and polling earlier frames' GPU times for the view, in which
a driver may block. The intake span includes work on discarded plans. Overlay text is shaped,
placed, and counted with the frame's text.

An overlay reads the frame through its view. The frame's own commands and lenses are there, and the
frame's record as far as it is made: its counts, element rows and lens rows, so every box an overlay
draws is this frame's. A frame's GPU times exist only once the GPU has run it, after the frame is
submitted and presented, so the view's `finished` is the record of the newest frame whose GPU times
have come, an earlier one, and the overlay labels the frame it names. The alternative, waiting for
the frame's GPU work before drawing over it, would hold every frame until the GPU was idle: it would
serialise the CPU and the GPU and draw the overlay a frame later all the same, measuring a renderer
other than the one it shows. umber keeps a copy of each of the last four frames' records while an
overlay is set and fills their GPU times as each finishes: asking the backend without waiting (the
`finished` op) as a frame starts and again before it draws, or as `umber_finish` finishes the frame.
A frame drawn into a lane whose every slot holds an unfinished frame waits for the oldest and takes
its slot, its timestamps with it; with the ring full, umber waits for the oldest kept frame first,
a wait the drawing would make all the same and which the new frame's present span holds, so a
caller that never waits for its frames still has their times. `finished` is NULL until one has
finished, after the overlay is set. The WebGPU backend tracks each submitted frame's completion
independently of optional `timestamp-query` support (via timestamp readback when enabled, and via
`queue.onSubmittedWorkDone()` when timestamps are unavailable, leaving GPU times at 0), expiring
frames evicted past its retained completion window.

With no overlay set, umber keeps nothing for one and a frame costs, draws and records exactly what it
does were there no overlays: the overlay's fields stay 0.

The inspector (`extensions/inspector/`, its own `DEVELOPMENT.md`) is an overlay extension: each
element's box and tag, a heat map of each element's cost with its legend in milliseconds, each lens's
region and outcome, the finished frame's totals, and recoveries and fallbacks.

## The backend contract

The core needs no GPU. Each backend accepts one live core and retains its frame numbering
across core attachments. Close the core before closing its backend. Image dimensions must fit
the backend's two-dimensional texture limit and the RGBA byte count must fit in `size_t`.

The core hands a backend a plan (`src/backend.h`): the instance stream, the ops
(draw a range of instances; take a lens's backdrop), the clear colour and the atlas rectangle that
changed since it last went up; the backend says whether it drew the plan or skipped it for want of
area, and only a frame drawn takes the atlas's changes as uploaded. A backend gives a frame's GPU
times as `umber_finish` asks, waiting for the frame, and may give them without waiting where the
frame has finished (`finished`), which an overlay's finished record comes from. Textures are numbered slots: 0 the atlas, 1 to 2048 images, then each lens of the frame.
A backend that takes no lens backdrops says so (`no_lenses`), and the core plans every lens of its
frames as the lens's fallbacks, with no backdrop to take and no lens instance, each counted among the
record's `lens_fallbacks`.
A backend uploads, records the passes, presents and reads its timestamps. Vulkan is the first;
WebGPU, from WebAssembly, is the second ([The WebGPU backend](#the-webgpu-backend)), and draws the same plan with the same shaders
compiled to WGSL. The shapes shader indexes an unbounded texture array, which WGSL in browsers does
not offer (`binding_array` is native-only), so its WGSL, compiled with `-DUMBER_WGSL`, binds a page of
16 textures per draw (group 1) and takes the slot each binding holds from the draw's uniform block,
which stands for the push constants browsers lack too (group 0, binding 2): an instance reads its
texture from the page's binding holding its slot, a lens's blurred texture as an image's. A backend
splits a plan's draw wherever its instances read more textures than a page holds; the instances
still draw in order. The lens passes' WGSL takes its constants from a uniform block in the same
place (group 0, binding 2) and its source as a texture and a sampler (bindings 0 and 1).

## The Vulkan backend

Vulkan forwards every caller-supplied instance extension to the loader. A CPU physical device
uses compatibility rendering by default, omitting the lens pipelines, push descriptors and
per-lens textures. Set `umber_vulkan_options.cpu_lenses` to opt into glass on any selected CPU
device, including one selected by recovery. `umber_vulkan_options.cpu` requires a CPU device.

A backend draws on the device the instance offers that it wants most: one offering Vulkan 1.3 before
any that does not, and among those a discrete GPU, then an integrated, a virtual, then a CPU one, the
first listed of equals, so an integrated GPU is never passed over for llvmpipe; with
`umber_vulkan_options.cpu`, on a device that runs on the CPU (`VK_PHYSICAL_DEVICE_TYPE_CPU`, as
llvmpipe is) and on no other, so its frames depend on no GPU, the open failing where none is offered.
With `cpu_retry`, a device that does not open, or whose queue cannot present to a window target asked
for, gives way to one on the CPU (see [Recovery](#recovery)).
`umber_vulkan_describe` names the device, and the driver as it names itself with its version in its
own words on Vulkan 1.2 and later (`VkPhysicalDeviceDriverProperties`).

The primary Vulkan 1.3 path uses dynamic rendering, synchronization2, a bindless texture array
with update-after-bind, and push descriptors for lens passes. The backend requests up to Vulkan
1.3 from the loader and selects each operation from the effective API version, device extensions,
features and descriptor limits. `umber_vulkan_options.compat_flags` can force any subset of the
four Vulkan 1.1 compatibility paths (`UMBER_VULKAN_COMPAT_RENDERPASS`,
`UMBER_VULKAN_COMPAT_LEGACY_SYNC`, `UMBER_VULKAN_COMPAT_PAGED_TEXTURES`,
`UMBER_VULKAN_COMPAT_LENS_SETS`, or `UMBER_VULKAN_COMPAT_VK11` for all four) on capable devices
for direct parity checks and profiling; `0` selects the automatic best path. Vulkan 1.1 requires shader draw parameters and timeline semaphores
(`VK_KHR_timeline_semaphore`). Host query reset uses `VK_EXT_host_query_reset` when available on
1.1, with command-buffer query reset as the fallback.

* Classic render passes use a framebuffer per target or lens scratch image. The framebuffer follows
  its image through resize, retirement and device recovery.
* Legacy synchronization uses pipeline barriers, timestamps and queue submissions with timeline
  values for the same frame dependencies.
* Every `VkPipelineLayout` paired with an entry point in a shared multi-entrypoint shape SPIR-V
  module (`umber_shapes_spv`, `umber_shapes_bindless11_spv`, `umber_shapes_paged_spv`) declares all
  descriptor sets present in that module's global declarations (sets 0..1 on bindless, sets 0..2 on
  paged, staying within Vulkan 1.1's guaranteed 4-set minimum), including the material set on
  non-material shape and lens layouts without extra descriptor binds on non-material draws.
* Without bindless indexing, untextured draws (`flat`, `solid`, `punch`) statically reference no
  texture bindings; `lens` draws bind their single backdrop texture in set 1 with no page switch;
  and `textured` draws bind a shared 16-image set 1 page (placing the glyph atlas in slot 0 whenever
  present so glyphs sample it directly) pre-filled across consecutive textured draws in the stretch
  and reused across intervening untextured draws, with 80-byte push constants mapping image slots to
  the current page. A seventeenth distinct texture starts another draw in the same order. Shape and
  glass shading come from the same Slang entry points on both paths.
* Each in-flight slot recycles a descriptor pool after its submission fence signals. Paged draws
  allocate a set per page or per lens run. Lens passes allocate a set per source image when push
  descriptors are unavailable.
* After a backdrop take breaks the main pass, the resumed `VK_ATTACHMENT_LOAD_OP_LOAD` pass scopes
  its `renderArea` and scissor to the clamped pixel bounding box of the upcoming draw stretch
  (keeping the full viewport) and skips opening an empty `LOAD` pass when no visible instances
  follow.
* On both bindless and paged Vulkan paths, set 0 binding 2 carries a decoupled 32-byte
  `CompactInstance` storage buffer alongside the canonical 160-byte `Instance` buffer at binding 0,
  so switching between full and compact pipelines requires zero descriptor-set rebinds and each
  buffer maintains its own per-slot content fingerprint for zero-byte warm-slot upload reuse.
  Contiguous spans of unturned, integer-aligned, sharp-cornered solid rectangles (with tightened
  exact pixel quads) and monochrome atlas glyphs (exact 1:1 whole-pixel clipped or unclipped, plus
  unclipped fractional/minified glyphs) are promoted when a span spans the whole op, reaches at
  least 8 instances, or covers at least 65,536 px² of rectangle area, avoiding pipeline switches on
  short runs interleaved with complex primitives. Promoted spans route to `compact_rect_opaque`
  (`REPLACE` blend, zero fragment SSBO loads or SDF math), `compact_glyph` (constant-index atlas
  sampling with zero fragment SSBO loads), or `compact_fast` (unified single-draw `OVER` rect and
  glyph pipeline on bindless, and `OVER` compact rect pipeline on paged), splitting opaque rect runs
  out to `REPLACE` inside mixed compact spans when they reach at least 64 instances or 262,144 px².

The front ring holds up to three frames in flight and the background ring holds two. A frame takes a slot of its lane's ring whose
frame has finished where one has, so it waits for an earlier frame only when every slot it may take
holds one unfinished, never for one that finished after another. Each lane signals a timeline with
its frames' serials, which the other lane's frames wait on where they must. Images' pixels are
staged in pages of host memory, 4 MiB or one upload where that is more, a stretch an upload one after
another; a page starts again once its uploads have finished, and four are kept, so allocating and
freeing host memory, either of which can stall a frame, happens only as the most staged at once grows.
Each target holds an offscreen RGBA8 image (blended in the target's own values, as an sRGB-unaware
2D renderer does) for backdrop sampling, captures, and non-RGBA8 swapchains. On a window target
whose swapchain format is `VK_FORMAT_R8G8B8A8_UNORM` with `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT`, a
frame with no backdrop takes and no capture renders directly into the acquired swapchain image and
transitions it straight to `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`, bypassing the offscreen image and
fullscreen blit; frames with lenses, captures, or other swapchain formats render into the offscreen
image and blit to the swapchain image or copy out for readback. A window target's swapchain is its own: the format asked for, else RGBA8, the target's
own, then BGRA8; composite alpha premultiplied where the surface offers it and the window is
transparent, else opaque (`umber_vulkan_window_alpha` says whether the surface offers it), since
post-multiplied alpha composites straight colour and the target holds premultiplied; present mode
FIFO with vsync or else mailbox, immediate, FIFO. Each swapchain image owns a present wait semaphore which can be
reused when that image is acquired again. With surface and swapchain maintenance
(`present_fences=on` in `umber_vulkan_describe`), each present takes a fence. A retired swapchain
and its semaphores are deferred and reclaimed non-blockingly once their submissions and present
fences finish (and bounded fence waits without `vkDeviceWaitIdle` if immediate reclamation is forced
on OOM). A present rejected before its wait is enqueued retires the unused fence and marks the
swapchain stale. Without maintenance (`present_fences=off`), swapchain rebuilds always defer
retirement of used swapchains and guard reclamation behind a bounded wait on in-flight front-lane
slot fences (using the target's `acquire_timeout_ns` during draw acquisition or the teardown fence
budget on forced retirement); if a slot fence remains stalled past that bound, reclamation skips
`vkDeviceWaitIdle`, leaves retired handles alive to avoid use-after-free, and reports a busy skip
until fences settle or the target closes. An out-of-date present queues the
synchronization operations, marks the swapchain stale, and sets `UMBER_RECORD_OUT_OF_DATE`. The submitted frame's glyph uploads and
capture copy still run. A zero-area swapchain skips submission and leaves pending glyph uploads and
capture requests for the next draw.
`umber_vulkan_capture_presented` reads back the swapchain image as the blit left it, in the
swapchain's byte order, for a four-byte RGBA or BGRA swapchain alone. A lost device's fences count as
signalled, as nothing it was given runs any more, so what was let go on it goes without waiting. A
surface lost while its swapchain is made, an image acquired or one presented, where the window
target was given no `make_surface`, marks that target alone (`umber_vulkan_surface_lost`), its error
saying the surface was lost: its frames fail from then on, and the caller closes it and makes a
window target on a new surface with the same backend. The texture array has a copy
for each slot of either ring, and a texture changed is written into a slot's copy only once that
slot's earlier work has finished; a retired texture goes once both lanes' frames drawn while it was
held have finished. An image given again before the frame that draws it replaces the
upload waiting for it, so a frame shows the pixels given last. With validation on, the Khronos layer runs with synchronization
validation (`VK_EXT_validation_features`), and its errors and warnings are counted.

### Loading Vulkan

umber links no Vulkan library: a process that has no Vulkan loader runs all the same, and
`umber_vulkan_open` fails saying so (`no Vulkan loader: ...`). The loader is found at the first open
and serves the process: the one whose `vkGetInstanceProcAddr` the caller gives in
`umber_vulkan_options.get_instance_proc_addr`, as a host does with the loader its windows' surfaces
are made through, else `libvulkan.so.1`, loaded with `dlopen` and made global, which
`umber_vulkan_load` does ahead of an open, so a library that loads it by that name afterwards shares
it. A later open that names another loader fails. Every entry point comes through the loader's
`vkGetInstanceProcAddr`: those that need no instance with none, the rest through the first instance
that gives them, which gives the loader's trampolines, serving every instance and device; the
surface's are given only by an instance that enabled `VK_KHR_surface`, so they are sought again at
each instance until one does. An entry point the process defines ahead of the loader is taken in its
place, which is how a check stands in for some of them (`tests/interpose.h`): it defines
`vkX`, links with `-rdynamic` and reaches the loader's own through `dlsym(RTLD_NEXT, ...)`.

### Recovery

umber recovers from whatever it can behind its API, and the caller rebuilds nothing: a frame drawn
across a recovery draws, and the caller learns of the recovery only through the record, which
counts each kind since the backend opened (`recovered_devices`, `recovered_memory`,
`recovered_surfaces`, `recovered_cpu`). umber carries no second renderer. Where it cannot recover it
fails with the reason, and whether to draw some other way is the calling application's choice,
made outside umber's core: a backend of the application's own through the backend contract, say.

- **A lost device**, found by any call, the pipeline maker's on its own thread included, and **a
  device whose pipelines cannot be made**: the backend waits for the device to idle, lets go
  everything made on it, and opens a device again, of the same kind, else on the CPU where
  `cpu_retry` asks, with its pipelines made through the same cache. Recovery during a draw
  checks the pipelines required by that frame on each candidate device. Every target is made
  again on it at its size, a window's swapchain on the same surface. Each image goes up again from the pixels
  the backend keeps of every image it was given, as a frame first draws it, and the glyph atlas
  whole with the next frame that draws text; lens textures are made again as frames need them. The
  frame that met the loss is drawn again on the new device. When glass capability changes, the
  core rebuilds the live plan under the same frame number. The overlay callback reads the rebuilt
  record. The frame record includes cache work from both plans and counts glyph placements in the
  submitted plan.
  Preparation warms lens slots only on devices that support glass. A capture lost with its device
  is drawn again before `umber_target_read` answers (`umber_target_done` never triggers recovery or
  replay and returns `0` while the device is lost or replay is pending). A capture is lost if it draws an image given again or
  dropped since it was kept, if it draws glyphs and an atlas tile was evicted or its text state
  replaced or closed, if the target's size or presented swapchain format or readability changed,
  or if its lens backdrops are unavailable on the recovered device. A lost capture fails readback
  and the target reports no captured frame. A replay uses the capture mode
  and commands of the original frame and preserves requests armed for the next draw. The Vulkan
  backend borrows atlas pixels only while recording uploads from the attached core. If no device
  opens, or the recovered device cannot present to a window target's surface, the backend is lost
  for good (`umber_backend_lost`): every frame fails
  at once, its error giving the loss and why no device opened.
- **Out of memory**, host or device, from an allocation, image, buffer, first-use pipeline,
  or submission: the backend waits for the device to idle and frees what it can make again, then tries
  the call once more. A pooled image looks for a reclaimed cell before it attempts an
  individual allocation. A pipeline that still cannot be made enters device recovery.
  The backend frees each image whose pixels it keeps that the frame being made neither
  draws nor carries up (it goes up again with the next frame that draws it), the staging pages no
  upload holds, what was let go and is waiting for its frames, and the lens textures of every slot
  but the frame's own. What is being made as the call runs out is never freed under it: the image
  or buffer itself, an image's upload with its staging, the lens textures being fitted; so an image
  given between frames (`umber_image`) goes up or fails as a frame's call does. A frame allocates
  everything it can before a window's image is acquired, so most failures leave no image acquired.
  Where the call still fails, the frame fails with the call and its result, nothing it made left
  held, and the next frame draws as if it had not been tried: a frame that fails once its window
  image is acquired, its submission refused even after freeing, gives the image back unpresented,
  its acquisition's semaphore waited on (or replaced, the swapchain made again, where even that wait
  cannot be submitted), and puts back the layouts it recorded and the uploads it carried; what it
  was asked to keep is not read. An
  open that runs out of memory is tried once more. Glyphs live in one atlas, all of which a frame
  may name, so the atlas is never freed.
- **A GPU that does not open, or cannot present to a window**: with `cpu_retry`, the backend opens
  a CPU device in its place, reports the switch on standard error, and renders according to
  `cpu_lenses`. `umber_vulkan_retried` gives the reason. Without a device on the CPU,
  the open or the window target fails with both reasons.
- **A lost surface**: where the window target was given `make_surface`, the swapchain on the lost
  surface and the surface go once the device is idle and their presents have signalled, the maker
  gives a surface for the same window, the swapchain is made on it, and the frame is drawn there.
  Where the maker gives none, or the device cannot present to it, the target is marked as above.

A frame is drawn again at most once for a loss or a surface, and a device opened again that is lost
before it submits a frame is not opened once more, the backend then lost for good, so a fault that
comes back at once ends in a failed frame, not a loop. Recovery leaves nothing behind: everything made on a device is
destroyed with it.

### Failures

Every allocation and every list Vulkan, FreeType or HarfBuzz gives is checked before its contents
are read. Opening (`umber_vulkan_open`, `umber_open`) fails with the reason in the caller's buffer,
FreeType not starting among them; a frame that cannot be made, for want of host memory for its
instances, passes or uploads, for a face FreeType could not open or size, a run HarfBuzz could not
shape, a glyph FreeType could not load or render, or for any Vulkan call that does not succeed, fails
with the reason in `umber_error`, FreeType's error with it. A Vulkan call's reason is the first
failure that call met, never one an earlier call left, except a lost device's, which stays until the
device is opened again or the backend is lost for good. The first text failure stays: every frame
drawn after a text that could not be measured fails with it, since the text was laid out as far as
it was measured. Where an image or buffer let go cannot be kept until the frames that use it have
finished, for want of memory to keep it in, it goes once the device is idle; presentation let go
likewise once its presents have signalled. A failed frame leaves the backend able to draw the next;
a backend lost for good (`umber_backend_lost`) draws none, and either way the failed frame was not
drawn.

### Start-up

`umber_vulkan_open` makes the instance and device and starts the shapes pipeline on a worker
while the caller makes its targets, faces and images. The first frame waits for the worker.
A frame that uses punch blending creates the punch pipeline on first use. A frame with a
backdrop pass creates the lens downsample and blur pipelines on first use. These pipelines
share the device's pipeline cache. Frame slots allocate instance buffers when first used.
The glyph atlas is cleared on its first upload, with a single transition back to the
shader-readable layout after the clear and copy.

A driver can compile shaders when it first runs them. `umber_prepare` draws the frame it
readies out of sight, so it can exercise this first use before a frame is shown. Mesa's
shader cache holds llvmpipe's compiled code between processes. A loaded Vulkan pipeline
cache on llvmpipe can contain only the cache header.

`umber_vulkan_options.pipeline_cache_dir` names the directory the cache is kept in; umber names no
path of its own and makes no directory. Each `(vendor, device, pipelineCacheUUID)` uses at most two
files there, so each device and driver keeps its own cache and a driver update with a new UUID uses
new files:

- Base file: `umber-pipelines-VENDOR-DEVICE-UUID`, published once when absent after pipelines
  compile and a frame submits (or at graceful teardown if no frame was submitted).
- Glass file: `umber-pipelines-VENDOR-DEVICE-UUID-glass`, published once only after the backend's
  glass lens pipelines (`down` and `blur`, plus the paged `lens` shape pipeline on paged paths)
  have compiled and are not already covered by the base file for the active pipeline configuration
  (dynamic rendering vs render pass, bindless vs paged textures, bindless Vulkan 1.1 vs 1.2 shader,
  push vs allocated lens descriptors, and lens availability). Compiling non-glass optional pipelines
  (such as `punch` or `lit_border`) after the base file exists never consumes `-glass`. If the base
  file already covers the active configuration's glass pipelines, only the base file is written.

Each file holds umber's header (a magic line, the vendor and device ids, the driver's version, the
cache's UUID, a 32-bit compiled-pipeline and configuration bitmask, the data's size and FNV-1a
hash), then the driver's data. Unknown bits in the bitmask, or a nonzero bitmask with no pipeline
bits set, are rejected as `corrupt`. When the bitmask is nonzero, the FNV-1a hash covers both the
little-endian 32-bit bitmask and the driver payload; legacy files with a zero bitmask hash the
driver payload alone and are treated as having unknown glass coverage. At open, umber takes a non-blocking shared `flock` on the cache directory (`LOCK_SH | LOCK_NB`): a
busy lock (`EWOULDBLOCK`) or transient lock/directory-open error skips startup inspection and leaves
`pipeline_cache=absent` with publication retryable, while an explicitly unsupported advisory lock
(`EOPNOTSUPP`, `ENOTSUP`, `ENOSYS`, `EINVAL`) reads unlocked and treats a zero-byte or recognizable
truncated umber entry as provisional without warning, disabling caching, or discarding a separately
valid base (completed foreign, stale, or corrupt entries remain immediate non-destructive refusals).
umber inspects `-glass` first and falls back to the base file when `-glass` is absent (or
provisional while unlocked), using `O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC` and verifying
`S_ISREG` so symlinks (including dangling symlinks), FIFOs, directories, and an empty `-glass` file
observed under a held shared lock are refused cleanly as `foreign` without blocking or falling back
to base. When `-glass` is a recognizable interrupted umber publication (carrying umber's header and
truncated before its declared size) under a held lock, `-glass` is diagnosed as `corrupt` and sealed
against writes, while an independently validated base file is still inspected and retained as the
`VkPipelineCache` seed. When `-glass` is valid (`loaded`) but carries configuration bits from
another pipeline configuration, umber also inspects the base file and prefers a valid base file
whose configuration matches the active backend while still keeping the `-glass` tier sealed.
Transient read resource failures (such as payload allocation failure or
`EMFILE`/`ENFILE`/`ENOMEM`/`EIO`) skip loading without classifying the file as `corrupt` or
`foreign`. `umber_vulkan_describe` reports what lay there at open (`pipeline_cache=`):

| Found | Meaning | Read | Written |
| --- | --- | --- | --- |
| `none` | no directory given | no | no |
| `absent` | neither file present, an unlocked open saw a provisional incomplete entry, or an open-time lock/read busy or transient failure skipped loading when a file may already exist | no | base once into place, then `-glass` once if glass pipelines later compile; existing files stay untouched and cache writes remain retryable |
| `loaded` | umber's header, this device and driver, valid bitmask, the data whole, its Vulkan header a version-one header of exactly 32 bytes agreeing (including preferring a configuration-matching base cache when a cross-configuration `-glass` file exists) | yes | no when `-glass` already exists (even if a matching base payload was preferred) or when the active configuration's glass pipelines are covered by base; `-glass` once if loaded from base with `-glass` absent (or provisional while unlocked) and uncovered glass pipelines compile |
| `stale` | umber's header, another driver version of the same UUID | no | no |
| `corrupt` | umber's header, the file short or long, unknown bitmask bits, its hash or its Vulkan header wrong | no (except an independently validated base retained alongside a recognizable interrupted `-glass` file) | no |
| `foreign` | a file not umber's, a non-regular entry (symlink, FIFO, directory), or one that cannot be read (outside transient read failures) | no | no |

When an inspected file is refused as `stale`, `corrupt` or `foreign` (whether `-glass` or base), it
is left untouched, nothing is written in its place, and umber names that file once on standard error
for a person to remove; refusing an occupied `-glass` entry seals `-glass` against further writes
without clearing a validated base payload already retained by the backend. An open-time transient
read failure or busy lock likewise leaves any existing file untouched without warning or disabling
cache publication. Publication writes the whole file and
syncs it into an unnamed file in the cache directory
(`O_TMPFILE`), then links it into place with `linkat` (`AT_EMPTY_PATH`, falling back to
`/proc/self/fd` only on capability or unsupported-mode errors, never masking transient I/O errors
and treating `/proc/self/fd` `ENOENT` as transient while the cache directory remains accessible),
which fails with `EEXIST` where anything has come to lie there meanwhile; an unnamed file vanishes
as its descriptor closes. When `O_TMPFILE` or `linkat` is denied by filesystem support or security
policy (such as SELinux denying `link` on Android application data directories, or a filesystem
lacking `O_TMPFILE` or rejecting `linkat` with `EINVAL`), publication falls back non-destructively
to pre-assembling the complete header-and-payload image in memory, taking a non-blocking advisory
exclusive `flock` on the cache directory when supported (deferring retry on `EWOULDBLOCK`, leaving
transient lock or directory-open errors retryable without performing an unlocked write, and
proceeding unlocked only when advisory locks are explicitly unsupported), opening the destination
exclusively with `openat(..., O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)`, writing
and syncing it once, and remembering the fallback for subsequent writes to that cache path;
allocation failure before `openat` leaves no file on disk and stays retryable, while a write failure
leaves any partial file untouched without unlinking so checksum verification rejects it. If `write`
completes on the exclusively created inode and `fsync` fails, the backend retains that inode's
`(st_dev, st_ino)` identity, does not settle or adopt the entry as durably published, and leaves
retry armed. On `EEXIST` (from either `linkat` or `openat`), the losing backend takes a matching
non-blocking shared `flock` on the cache directory (deferring retry on `EWOULDBLOCK`, leaving
transient lock/open errors retryable, and proceeding unlocked only when advisory locks are
explicitly unsupported) and inspects the existing on-disk entry rather than treating its own export
as the winner: if the backend owns a pending writeback-failed fallback entry for that path and the
reopened regular file (`O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC`) matches both the created
descriptor's `(st_dev, st_ino)` and the current pathname's `lstat` identity and validates cleanly,
the backend requires a successful `fsync` on that inode before clearing the pending sync failure and
adopting the entry (remaining unsettled and retryable if `fsync` fails again, and falling back to
ordinary read-only winner reconciliation without syncing an unowned file when identity cannot be
proved or for any pre-existing cache). Otherwise, a valid base file supplies its actual coverage
mask and payload (skipping `-glass` if the winner already covers glass for the active configuration,
or publishing `-glass` immediately when the loser has glass and the winner lacks it), a valid
`-glass` file seals the glass tier and supplies its payload (keeping a retained matching base seed
when the `-glass` winner belongs to another configuration), transient read resource failures
preserve any retained seed and leave retry armed without disabling caching, an empty or partially
written umber entry seen on non-teardown `EEXIST` stays retryable (for a bounded number of frames
and again on teardown) so a concurrent writer can finish before reconciliation, and any foreign,
corrupt or stale entry (including an incomplete file still present at teardown) stops caching
non-destructively while retaining any independently validated base seed when `-glass` is refused.
umber's cache code holds no call that removes, moves or truncates a path, so nothing at the place is
ever lost, and the files of drivers no longer installed stay for a person to remove. After a
publication succeeds (or an `EEXIST` loser adopts a valid on-disk file, after a successful `fsync`
when settling its own fallback inode), the backend retains that payload in memory so same-device
recovery seeds `VkPipelineCache` from it. Permanent directory inability (such as a read-only or
missing directory) is reported once on standard error and disables further attempts for that device;
transient write, sync, link or resource failures skip steady-state per-frame retries while leaving
publication armed for teardown or the next newly compiled pipeline.

### Uploaded image memory

Uploaded RGBA images share device-local blocks with other optimal-tiled uploads of the same
memory type and size class. Each block has up to 64 reusable cells and holds at most 4 MiB.
A cell's power-of-two stride covers the image's size and alignment. Images that need a
dedicated allocation, exceed the largest cell (1 MiB), or cannot obtain a block use an
individual allocation. Render targets, staging buffers and the glyph atlas have separate
allocations.

Dropping or replacing an image releases its cell once both queues have finished any work
that can reference it. Empty blocks return their memory to the device. Device teardown
releases live and retired images, including on recovery from device loss. The
`memory_allocated` record counts full live allocations, including the unused cells in a
partially occupied block.

## The WebGPU backend

umber reaches the browser as a WebAssembly module of its own: the core, FreeType, HarfBuzz and
`src/webgpu.c`, built as [Building for the web](#building-for-the-web) says. WebGPU is reached from
JavaScript alone, so the backend is in two halves: `src/webgpu.c` plans each frame for WebGPU's
bindings, and `web/umber-webgpu.mjs` holds the device and does the GPU work, given to the module as
the functions it imports as `umber_webgpu`. A page makes the device (`umberDevice`, which asks for
`timestamp-query` where the adapter offers it) and the pipelines (`UmberWebGPU.create`, which compiles
`shaders/wgsl/shapes.wgsl` and, where it is given, `shaders/wgsl/lens.wgsl`, and waits for them),
instantiates the module with `imports()`, `bind`s it, and then opens the backend with
`umber_webgpu_open`. The open backend owns what it makes on the device: the atlas, a blank texture,
its instance and uniform buffers and their bindings, its images' textures, its lenses' and its
targets', their readbacks, its timing queries and the buffers its frames'
timestamps are read back through, and a listener for the device's errors. `umber_backend_close`
destroys every one of them, those still being read back too, and removes the listener, and leaves
the device, the caller's, as it was; a map that ends after its backend closed changes nothing. A
module's JavaScript side serves one open backend at a time and opens again once it has closed. `web/wasi.mjs` gives the module the WASI it
needs: files from memory, by absolute path, read-only, its output a line at a time, the clocks and
random bytes.

umber is a module of its own rather than C linked into an application's module, and reaches WebGPU
through imports of its own rather than Emscripten's `webgpu.h`:

- A frame crosses into umber's module once, as a copy of its commands and strings: a 1280x800 frame
  of 292 commands and their strings, 24 KB, copies from one module's memory into another's in 0.3 µs
  in Chrome 157. A text measured from another module through JavaScript costs 365–395 ns warm,
  against 300 ns from within umber's module and 810–970 ns for a canvas's `measureText`.
- Linked in, umber would bring WebGPU's imports and WebAssembly's exception handling, on which
  FreeType's `longjmp` rests, into the application's module, which every host of that module would
  then have to give: WAMR, for one, runs exception handling only in its interpreter, not in the
  modules it compiles ahead of time, and has no WebGPU.
- The module, the core, FreeType, HarfBuzz and the backend, is 1.57 MB after `wasm-opt -Oz`,
  442 KB with Brotli.
- It is built with wasi-sdk, as GHC's WebAssembly toolchain builds, and needs no Emscripten: the
  backend's WebGPU calls are the few its plans need, made from JavaScript of its own, and nothing
  in C waits for the GPU. Emscripten's `webgpu.h` would serve too, through its callbacks and events,
  which return without blocking; only a call that blocks until WebGPU answers, as a timed
  `wgpuInstanceWaitAny` does, needs Asyncify or JSPI there.

A frame crosses once: the module hands JavaScript one record of the frame, the plan's instances,
its steps in order, each a draw or a lens backdrop, each draw's and each backdrop pass's uniform
block, and the atlas's changed rectangle, all read from the module's memory where they lie. A draw
holds a page of 16 textures (see [The backend contract](#the-backend-contract)): the module splits
each of the plan's draws where its instances read a 17th texture, and gives each draw the slots its
page holds; JavaScript writes the instances, the uniform blocks and the atlas's rectangle, encodes
a render pass cleared to the plan's colour, binds a page's textures per draw, takes each backdrop
between render passes, and submits. Pipelines are those of the Vulkan backend: one shader,
premultiplied over what lies beneath, a punch through a blend of its own, and the lens's averaging
down and blur into RGBA16F. Targets are RGBA8 textures; a background target shares the one queue
(`umber_background_apart` gives 0). A canvas shows a target of its own: `UmberWebGPU`'s `canvas()`
configures the canvas's context on the device, RGBA8 and copied into, and gives a number for
`umber_webgpu_canvas_target`, whose frames are drawn into the target's texture and copied onto the
canvas's current texture, as much as both hold, in the frame's own submission, as the Vulkan backend
blits its target to a swapchain image; the browser shows it once the page's task ends. The page sizes
the canvas and resizes the target with it, and a frame captured from it is the frame it presented. Resizing a target makes its texture again and keeps the frame it captured, whether its pixels
have come back or not, at the size it was drawn at, until a frame captured later or the target's
closing supersedes it. An image given or let go replaces or destroys its texture at once, as WebGPU
keeps a texture destroyed until the work submitted with it has finished.

A page cannot block, so nothing waits for the GPU. A captured frame's pixels and a frame's
timestamps are mapped back as the browser delivers them; `settle()` resolves once every one asked
for has come. `umber_target_done` says whether the captured frame's pixels have come;
`umber_target_read` gives them once they have and fails before, saying so; `umber_finish` fills the
GPU times that have come and waits for none; `umber_target_ready` always gives 1. `umber_prepare` draws its frame out of sight into a target of
its own, as on Vulkan, which makes each lens's textures at its size, uploads the frame's glyphs and
images, and runs each pipeline it draws with, a driver's first-use compiling included; WebGPU keeps a
lens's textures once, so its `prepare` op has nothing left to make, and the first frame shown draws
as a later one does.

What can be known as a call is made fails the call, with its reason, which `umber_webgpu_error`
gives (a target made or resized among them): a target or image past the device's
`maxTextureDimension2D`, a frame's instances, uniforms or readback past its buffer sizes.
WebGPU says the rest only later: a call's validation, memory running out, a readback's or
timestamps' map refused, the device lost. Each call's errors are caught by error scopes around it,
the device's uncaptured errors by the listener, and the maps' refusals as they come; the first
reason is held until the backend closes, a lost device's own reason before it. From then on
`settle()` rejects with that reason, and every frame drawn, `umber_finish` and `umber_target_read`
fail with it; a readback that failed ends (`umber_target_done` gives 1), its read fails with its own
reason, and its buffer goes. Every reason is kept in `errors`, in order. A page that sets
`onFailure` hears the held reason as it is first held, a lost device's too, whether or not it draws
meanwhile, so an idle page learns of a loss without drawing a frame.

### Lenses on WebGPU

Lenses draw as glass as they do on Vulkan, from the same Slang compiled to WGSL
(`shaders/wgsl/lens.wgsl`), which the page gives `UmberWebGPU.create` beside the shapes shader. At
a backdrop the frame's render pass ends; the target's pixels in the lens's region are averaged down
into the lens's RGBA16F texture, blurred across into a second and along back into the first, each a
render pass of one triangle; and a render pass over the target begins again, loading what it holds.
The lens instance reads the first texture as the slot its lens number gives from the lens base,
through its draw's page. The draws, pipeline binds, bindings and pass breaks the record counts are
those the Vulkan backend counts for the same plan. Where WebGPU gives the frame another shape:

- **Push constants** are uniform blocks: each backdrop's passes (three, or four when downsampling
  separably) take theirs after the draws' in the frame's one uniform buffer, at 256 bytes apart,
  bound at a dynamic offset.
- **Push descriptors** are bind groups: each lens pass binds its source, the sampler and its uniform
  block in a bind group made as the frame is encoded.
- **A lens's textures are kept once**, not for each frame in flight. WebGPU's one queue runs a
  frame's passes after the last frame's, and orders every texture's uses as they were submitted,
  so a lens's texture written by a frame is never read by an earlier one; the Vulkan backend keeps
  a copy for each slot of its rings, whose frames may overlap. A lens's textures are made again
  only at another size, and go with the backend.
- **The target is sampled between render passes.** A WebGPU texture is a render attachment or
  read within one render pass, never both, and WebGPU tracks its use itself, so the target is read
  by the averaging down in a pass of its own, where Vulkan moves the image's layout between
  rendering and sampling in one command buffer.
- **Texture pages:** a lens's texture takes a binding of its draw's page like an image's, so a
  draw holding many lenses and images splits sooner.

The backend declines all lenses (`no_lenses`) where the page gave no lens shader, or where the
device cannot make the lens shader module, an `RGBA16F` render/sampled texture, or the `down_main`
pipeline within its validation error scope at `create`; `umber_webgpu_describe` then reports
`lenses=fallback`. When `down_main` succeeds, `blur_main` is compiled in a separate validation
error scope: if only `blur_main` fails, the backend keeps `down_main`, sets `no_blur` without
setting `no_lenses`, reports `lenses=clear` in `umber_webgpu_describe`, and lets copy-only clear
`UMBER_MATERIAL` placements render glass while blurred placements and `UMBER_LENS` fall back with
`UMBER_LENS_NO_BACKDROPS`. In either declined mode, `umber_webgpu_declined` gives the reason
(WebGPU's own where it gave one), and `lenses=glass` indicates both `down_main` and `blur_main`
are active.

Where the adapter offers `timestamp-query`, each frame's passes write timestamps: each stretch of
drawing and each lens sub-pass (`lens-down`, `lens-blur-x`, `lens-blur-y`) at its start and end.
The record's GPU time runs from the first to the last; with `UMBER_RECORD_PASSES` its passes are
`main` and the lens sub-passes in turn, as the Vulkan backend names them, each lasting until the
next begins, a lens's counted to its element. Browsers quantise these times (Chrome to 100 µs unless its
WebGPU developer features are on). Where the adapter withholds the feature, `umber_webgpu_describe`
says `timestamps=none` and the record's GPU time stays 0.

## Building

A program using umber links FreeType, HarfBuzz, libm and threads (`make libs` prints them), and
needs the Vulkan headers to build; it links no Vulkan library. A program linking the sanitized
library links the sanitizers' runtimes too (`make sanitized-libs` prints them with the rest); the
text, Vulkan interposition and Wayland lifecycle tests run against it. The Wayland check needs the client and server
development libraries (`wayland-client` and `wayland-server`), Mesa lavapipe with swapchain
maintenance, and the Khronos validation layer. It runs against a private shared-memory
compositor, checking real Vulkan Wayland swapchain presentation, resize, premultiplied pixels,
validation diagnostics and file-descriptor balance on both full-featured Vulkan and an interposed
Vulkan 1.1 device without maintenance. Offscreen tests compare shape, glyph and lens pixels against
the bindless reference on the same driver with a tolerance of one 8-bit channel unit. Across
GPUs, fixed-function blend rounding can accumulate where translucent edges overlap. It reports first-present latency on fresh
processes after seeding the pipeline and Mesa shader caches. That latency depends on the driver
and machine. Set `VK_DRIVER_FILES` (or `VK_ICD_FILENAMES`) to select a lavapipe manifest. System
discovery prefers the host architecture's manifest and skips drivers marked for the other word
size. The compositor fixture implements the buffer and frame-callback requests used by Vulkan WSI.

```sh
make OUT=build                       # build/libumber.a
make OUT=build sanitized             # build/sanitized/libumber.a, under AddressSanitizer and UndefinedBehaviorSanitizer
shaders/generate.sh          # after editing a shader
shaders/generate.sh --check  # the committed outputs match the sources
```

Set `UMBER_TEST_COLOUR_FONT` to a Noto Color Emoji font file when running `make check` to
exercise native Vulkan colour rendering, fractional bitmap-strike scaling and packing, and a
colour glyph entering the atlas after monochrome glyphs fill the shared index.

The shaders compile with one Slang release, which `shaders/pinned-slangc` pins by version and by
the SHA-256 of its Linux x86_64 archive. It keeps the compiler in the directory `UMBER_TOOLS` names,
by default `${XDG_CACHE_HOME:-$HOME/.cache}/umber`, as an entry named by the release and the
digest, fetching the archive on first use or taking it from `SLANG_ARCHIVE`. It unpacks the archive
into a fresh directory beside `UMBER_TOOLS`, taken by its canonical path (links followed, `.`, `..`
and a trailing `/` resolved) so that the fresh directory is never inside it, and renames that
directory into place whole unless another run put the entry there first.

`pinned-slangc` removes and replaces nothing, anywhere. It runs no command that deletes a path; its
redirections are no-clobber (`set -C`); a download is written to a new file only; and each rename
is `renameat2` with `RENAME_NOREPLACE`, which neither replaces its target nor copies across
filesystems. A completed run leaves the entry, and the archive where it downloaded one, and nothing
else; where another run put the entry in place first, its own fresh directory stays, and it prints
that path. A run that stops after making its fresh directory leaves it, prints its path and says
that a person may remove it. A project can share the directory among its checkouts: an entry once in
place is never changed, and one that does not match the pin stops the run with what to remove.
A `UMBER_TOOLS`, `TMPDIR` or archive path holding a newline or another control character is refused, as is a `UMBER_TOOLS` that is not the
directory its canonical path names. The committed SPIR-V and WGSL are what that release writes, so `generate.sh` refuses any
other version of `slangc`, including one that `SLANGC` names or the system has installed. Moving to
another release means changing the pin and committing the outputs it writes.

## Building for the web

umber builds for WebAssembly as C for `wasm32-wasi`, with the compiler, C library and C++ library of
wasi-sdk 29, the release GHC's WebAssembly toolchain uses. `web/build.sh OUT` compiles FreeType 2.15.0
(with libpng 1.6.59 and zlib 1.4) and HarfBuzz 15.1.0 from their released sources and umber's core, each into a static library in OUT,
and writes the flags a program compiles with into `OUT/flags`:

```sh
cc=$(web/build.sh OUT)
"$cc" -mexec-model=reactor $(cat OUT/flags) program.c OUT/libumber.a OUT/libharfbuzz.a OUT/libfreetype.a \
  -lc++ -lc++abi -lsetjmp -o program.wasm
```

FreeType is configured as text is drawn natively: light hinting through its autofitter, which reads
HarfBuzz's coverage, the TrueType, CFF and SFNT drivers and the smooth rasteriser alone, error
strings, PNG-coded colour glyphs through libpng and zlib, built from their pinned sources into
FreeType's library, so a colour emoji face of PNG strikes draws as it does natively, and no
compressed fonts (WOFF, gzip, bzip2, Brotli). Its rasteriser leaves a glyph too large for its pool by
`longjmp`, which WebAssembly gives through its exception handling, so the module runs only where
exception handling is offered, as every current browser and Node offer it. Placed text is the
native build's: the same glyphs, at the same positions, with the same coverage, for the same faces,
sizes and weights. Every source is compiled with its directory mapped to its release's name
(`harfbuzz/`, `freetype/`, `umber/`, OUT as `build/`), so a module carries no path of the machine
that built it, as HarfBuzz's assertions would otherwise name theirs. FreeType's and HarfBuzz's
libraries are named by the pins and the flags they are made with, the mappings among them, and are
kept in `UMBER_WEB_LIBS` (OUT by default), each written whole under a name of its own before it is
named, so checkouts can share them and a build after the first compiles umber's sources alone.

`web/pinned NAME` pins each by version and the SHA-256 of its archive, as `pinned-slangc` pins Slang,
and keeps it in `UMBER_TOOLS` the same way: an entry named by the release and the digest, unpacked
into a fresh directory beside `UMBER_TOOLS` and renamed into place whole, nothing removed or replaced
anywhere; `UMBER_ARCHIVE` names an archive to take instead of downloading it.

| NAME | What | Release |
| --- | --- | --- |
| `wasi-sdk` | the compiler, `bin/clang` | wasi-sdk 29.0, Linux x86_64 |
| `freetype` | FreeType's sources | 2.15.0 |
| `harfbuzz` | HarfBuzz's sources | 15.1.0 |
| `zlib` | zlib's sources, which libpng inflates with | 1.4 |
| `libpng` | libpng's sources, through which FreeType reads PNG-coded glyphs | 1.6.59 |
| `browser` | Chrome for Testing's headless shell, `chrome-headless-shell` | 157.0.8103.78, Linux x86_64 |

## Versioning and style rules

umber is versioned with PVP (`MAJOR.MINOR.PATCH.TWEAK`, recorded in `VERSION`, `UMBER_VERSION` in
`include/umber.h`, and `CHANGELOG.md`). It is a source-level C11 API and promises no stable ABI yet.

Code style and hygiene rules enforced by `scripts/check-style.py`, `.clang-format` and the build:

- **Public headers** (`include/*.h`, `extensions/inspector/inspector.h`): concise 1–2 line caller
  contracts at each declaration (ownership, lifetime, units, failure state); longer design notes live
  here in `DEVELOPMENT.md`.
- **Comments**: no separator banners (`----`, `====`, `****`); comment blocks in `.c`, `.mjs` and
  `.slang` are at most 3 lines unless prefixed with `platform:` or `driver:` for a non-obvious
  specification or driver fact.
- **C11 hygiene**: strict `-Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla -Werror`
  (plus `-Wcomma -Wenum-float-conversion` under Clang), no writable function-local `static`
  variables, functions kept at or below 100 lines, and no path-deleting or truncating calls in
  `src/*.c`.
- **Cross-language layout**: `src/webgpu.c` `_Static_assert`s and `web/umber-webgpu.mjs` `LAYOUT`
  offsets are checked for agreement by `scripts/check-style.py`.
