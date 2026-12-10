# Material Reference

A standalone, GPU-free C11 scalar reference (`libumber_material_ref.a`) implementing umber's
principled 2D surface material model, ideal backdrop take and filter, analytic 2.5D heightfield,
finite angular studio lighting, positional rim light, elevation shadows, and alpha-preserving
compositing. It depends only on `include/umber.h` and standard C11 headers (`<math.h>`,
`<stdbool.h>`, `<stddef.h>`, `<stdint.h>`, `<stdlib.h>`, `<string.h>`), requiring no Vulkan,
WebGPU, FreeType, or HarfBuzz libraries, and builds both natively and for `wasm32-wasi`.

## Public contract

`extensions/material_ref/material_ref.h` exposes `UMBER_MATERIAL_REF_VERSION` and separates
shareable surface appearance (`umber_ref_material`), frame-level lighting (`umber_ref_studio` and
`umber_ref_softbox`), and per-draw placement geometry (`umber_ref_placement`).
`umber_ref_liquid_glass_preset` maps an `umber_lens` descriptor and box geometry onto reference
structs in either physically accurate linear mode or exact Liquid Glass compatibility mode.

## Backdrop take and filtering

`umber_ref_take_filter` captures and filters the conservative backdrop rectangle around a
transmissive placement:

- **Conservative margin (`umber_ref_take_margin`):** combines the rim displacement, scatter, and
  softness bound (`1.70 * |refraction| + 1.35 * max(rim_scatter, 0)` on tight smooth corners or
  `|refraction| + max(rim_scatter, 0)` on wide/mitred corners, plus `3.5 * max(rim_softness, 0)`,
  when `rim_band > 0`) with the closed-form dome
  slope bound `(8 / (3 * sqrt(3))) * |bulge|`, plus `2 * rho0 * alpha * (16 / (3 * sqrt(3))) *
  |bulge| / span` when horizontally folded, where `rho0 = min(half_w, half_h)`,
  `w_r = clamp(waist / rho0, 0, 1)`, and `alpha = w_r * (2 - w_r)`.
- **Downsampling and blur:** selects the largest power-of-two factor `f` in `1..16` with
  `f <= frost / 2.5`, applies the tent downsample kernel and separable Gaussian blur across and
  along matching `shaders/lens.slang` (`3.5 * sigma` full or `2.0 * sigma` reduced), and preserves
  premultiplied RGBA throughout. When `rim_band > 0` and `rim_softness > 0`, it also filters a
  dedicated 2D isotropic rim backdrop (`has_rim = true`, `rim_rgba`) at effective sigma
  `hypot(frost, rim_softness)` and blends it into the rim read with weight
  `smoothstep(0, 1, 2 * rim_k) * clamp(2 * rim_softness, 0, 1)` while preserving `refraction` and
  `rim_scatter`.
- **Colour space:** `UMBER_REF_FROST_LINEAR` (default) decodes premultiplied sRGB target pixels
  into premultiplied linear light before filtering; `UMBER_REF_FROST_EXACT` filters encoded sRGB
  directly.
- **Clear glass (`frost == 0`):** performs a 1:1 copy-only take (`copy_only = true`, `factor = 1`,
  `sigma = 0`, `radius = 0`) and skips both Gaussian passes.

## Heightfield and optical geometry

`umber_ref_eval_height` evaluates the analytic 2.5D heightfield and gradients in the placement's
local frame (unturning around `turn_pivot` when `turned` is set):

- **Rim bevel:** caps the effective band to `band_eff = min(rim_band, rho0)` and raises optical
  guide corner radii to `r_i' = min(max(r_i, band_eff), rho0)` while keeping antialiased shape
  coverage on the true corner radii `r_i`. With `k = clamp(1 - s_rim / band_eff, 0, 1)` and
  `c = clamp(rim_curve, 0, 1)`, the bevel slope is `w(k) = lerp(k^2, k^3, c)` and the bevel
  height is `h_rim(s_rim) = band_eff * [(1 - c)(1 - k^3)/3 + c(1 - k^4)/4]` for `s_rim >= 0`
  (holding unit slope chamfer `h_rim = s_rim` where `s_rim < 0` on sharp corners).
- **Analytic gradients and whole-side edge gain:** unfolded shapes use analytic `rounded_box`
  gradients, and folded shapes use the analytic implicit gradient of `d_box + waist * b(t)` with
  continuous exact row-wise Euclidean exterior distance across the folded silhouette
  (`LEGACY_FD_GRAD` selects legacy finite differences). `edge_gain` tapers rim displacement smoothly
  over all four straight sides between their corner tangency intervals weighted by the squared side
  normal, leaving specular normals untapered.
- **Folded squared-distance dome:** with `u0 = dist(p, spine)^2 / rho0^2` measured to the box's
  long-axis centre segment and fold profile `b(t) = (1 - t^2)^2` for `|t| < 1`,
  `u = u0 + alpha * b(t)` and `h_dome = bulge * rho0 * max(1 - u, 0)^2`. The gradient is C1
  continuous across the spine and vanishes cleanly at the pinched boundary.
- **Signed refraction and Jacobian diagnostic:** backdrop sample displacement is
  `q = p + refraction * grad_disp` (rotated back into screen space when turned). Positive
  `refraction` with positive `bulge` magnifies inward; Liquid Glass's outward rim corresponds to
  `refraction = -reach`. `dome_jacobian` reports `1 - 4 * refraction * bulge / rho0`, which stays
  positive inside the non-inverting magnification regime.

## Shading, studio lighting, and compositing

- **Finite angular studio lights (`umber_ref_eval_studio`):** evaluates rectangular softboxes
  against `R = (-2g, 1 - |g|^2) / (1 + |g|^2)` via four oriented edge planes and angular roughness
  softness, with a continuous zenith/horizon/nadir ambient environment on miss and zero division
  by `R.z`. Supports screen-anchored (default) and element-anchored framing.
- **Surface terms:** combines `ior`-driven Schlick Fresnel reflectivity (`F0`), `metallic`
  conductor blending tinted by `base_colour`, Beer–Lambert `absorption` over non-negative optical
  thickness `max(elevation, 0) + max(height, 0)`, milky `tint` layering, Rec.709 `vivid` grade,
  unlit `emission` with optional additive analytic `erf` outer glow, and screen-pixel
  interleaved-gradient dithering.
- **Lowering order (`umber_ref_composite_rgba8`):** captures the backdrop before shadow emission,
  composites elevation shadow, additive emission glow, material surface, and positional rim light
  (matching `UMBER_BORDER_SPECULAR` stops, angle, width, and tail).
- **Alpha preservation and fallback:** active transmissive panes (`transmission > 0` without
  fallback or `LEGACY_OVER`) composite with coverage-weighted destination-alpha preservation
  (`out = c * S_premul + (1 - c) * D_premul`), matching standard premultiplied OVER on opaque
  targets while preserving destination alpha on transparent and punched targets. Non-transmissive
  surfaces (including partial-alpha `base_colour`) and opaque fallbacks composite with standard
  premultiplied OVER. Setting `force_fallback` substitutes opaque `fallback_colour` (forcing
  alpha to `1`) for transmission while retaining shadow, absorption, specular, and rim light.
- **Compatibility flags (`umber_ref_compat_flags`):** individual legacy flags isolate wide-band
  unclamped rim, raw corner radii, per-quadrant edge taper, finite-difference unfolded gradients,
  and opaque-alpha OVER compositing; `UMBER_REF_COMPAT_LEGACY_940F6864` enables all five for
  exact regression matching against the frozen baseline corpus.
