/* GPU-free C11 normative scalar reference for umber's principled 2D material model.
 * Depends only on umber.h and standard C11 headers; builds natively and for wasm32-wasi. */
#ifndef UMBER_MATERIAL_REF_H
#define UMBER_MATERIAL_REF_H

#include "umber.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMBER_MATERIAL_REF_VERSION "0.1.0"
#define UMBER_MATERIAL_REF_VERSION_MAJOR 0
#define UMBER_MATERIAL_REF_VERSION_MINOR 1
#define UMBER_MATERIAL_REF_VERSION_PATCH 0

typedef enum umber_ref_frost_space {
    UMBER_REF_FROST_LINEAR = 0, /* linear-light blur and shading (default) */
    UMBER_REF_FROST_EXACT = 1, /* encoded-sRGB blur and exact Liquid Glass grade order */
} umber_ref_frost_space;

typedef enum umber_ref_light_anchor {
    UMBER_REF_ANCHOR_SCREEN = 0, /* studio and rim lighting anchored to the full viewport */
    UMBER_REF_ANCHOR_ELEMENT = 1, /* studio and rim lighting anchored to the element box */
} umber_ref_light_anchor;

/* Legacy compatibility bits; 0 selects the full corrected heightfield and compositing model. */
typedef enum umber_ref_compat_flags {
    UMBER_REF_COMPAT_NONE = 0u,
    UMBER_REF_COMPAT_LEGACY_BAND = 1u << 0, /* allow rim_band > inradius without clamping */
    UMBER_REF_COMPAT_LEGACY_CORNERS = 1u << 1, /* use raw corner radii for rim depth */
    UMBER_REF_COMPAT_LEGACY_TAPER = 1u << 2, /* use per-quadrant straight-edge taper */
    UMBER_REF_COMPAT_LEGACY_FD_GRAD = 1u << 3, /* use finite-difference gradients for rim and fold */
    UMBER_REF_COMPAT_LEGACY_OVER = 1u << 4, /* use opaque-alpha OVER compositing on lenses */
    UMBER_REF_COMPAT_LEGACY_940F6864 = 0x1Fu, /* exact 940f6864 Liquid Glass parity */
} umber_ref_compat_flags;

enum {
    UMBER_REF_MAX_SOFTBOXES = 4,
};

/* Finite rectangular studio softbox evaluated by angular extent on the reflection sphere. */
typedef struct umber_ref_softbox {
    float dir[3]; /* unit direction toward softbox centre (z > 0 above surface) */
    float right[3]; /* in-plane tangent; zero auto-derives an orthonormal basis */
    float half_angle_x; /* half angular width in radians (0 < angle < pi/2) */
    float half_angle_y; /* half angular height in radians (0 < angle < pi/2) */
    float radiance[3]; /* linear RGB radiance */
} umber_ref_softbox;

/* Frame-level studio lighting rig and elevation shadow geometry parameters. */
typedef struct umber_ref_studio {
    uint32_t count; /* active softboxes in 0..UMBER_REF_MAX_SOFTBOXES */
    umber_ref_softbox boxes[UMBER_REF_MAX_SOFTBOXES];
    float ambient_zenith[3]; /* linear RGB environment at R.z = +1 */
    float ambient_horizon[3]; /* linear RGB environment at R.z = 0 */
    float ambient_nadir[3]; /* linear RGB environment at R.z = -1 */
    float shadow_dir[2]; /* screen-space shadow offset per px of elevation */
    float shadow_blur_scale; /* Gaussian blur diameter per px of elevation */
    float shadow_alpha; /* baseline shadow opacity in [0, 1] */
} umber_ref_studio;

/* Shareable appearance description for a 2D material (colours in straight sRGB RGBA). */
typedef struct umber_ref_material {
    float base_colour[4];
    float metallic;
    float roughness;
    float emission[4]; /* straight sRGB RGB + linear strength in emission[3] */
    float emission_glow; /* additive outer glow blur diameter in px */
    float transmission;
    float frost; /* Gaussian blur sigma in px; 0 selects copy-only clear take */
    umber_ref_frost_space frost_space;
    float refraction; /* signed px per unit height slope (negative pulls outward) */
    float ior; /* index of refraction driving Schlick Fresnel F0 only */
    float absorption[4]; /* Beer-Lambert optical density per px in RGB (alpha unused) */
    float rim_band;
    float rim_curve;
    float edge_gain;
    float rim_scatter;
    float rim_softness; /* 2D isotropic rim reflection blur sigma in px */
    float vivid;
    float tint[4];
    umber_ref_light_anchor light_anchor;
    float rim_light_colour[4];
    float rim_light_colour2[4];
    float rim_light_width;
    float rim_light_angle; /* degrees, 0 right, 90 down */
    float rim_light_tail; /* [0, 1] */
    float studio_gain;
    float elevation; /* virtual height in px for shadows and baseline absorption thickness */
    float bulge; /* size-independent dome slope parameter */
    float fallback_colour[4]; /* straight sRGB fallback RGB; alpha ignored (forced opaque) */
    bool mitred_corners; /* mitred 45-degree cut-glass corner bevel when r_i < rim_band */
    uint32_t compat_flags; /* umber_ref_compat_flags bitmask */
    float dither; /* 1 enables screen-pixel dithering; 0 disables it */
} umber_ref_material;

/* Per-draw geometry, fold, overrides and viewport context for one material placement. */
typedef struct umber_ref_placement {
    float box[4]; /* x, y, width, height in target pixels */
    float radii[4]; /* top-left, top-right, bottom-right, bottom-left */
    float fold; /* horizontal fold row in local y coordinates */
    float waist; /* horizontal pinch depth in px (> 0 enables fold) */
    float span; /* vertical half-span of the fold in px (> 0 enables fold) */
    float opacity; /* placement opacity in [0, 1] */
    bool has_tint_override;
    float tint_override[4];
    bool has_rim_light_override;
    float rim_light_angle_override;
    float rim_light_colour_override[4];
    float rim_light_colour2_override[4];
    bool force_fallback; /* replaces transmission with fallback_colour */
    float viewport[2]; /* target width and height in pixels */
    bool turned; /* rotates geometry around turn_pivot by turn_angle degrees clockwise */
    float turn_angle;
    float turn_pivot[2];
} umber_ref_placement;

/* Filtered backdrop take produced by umber_ref_take_filter; caller frees via umber_ref_take_free. */
typedef struct umber_ref_take {
    int32_t region[4]; /* x, y, width, height in target pixels */
    int width; /* filtered texture width in texels */
    int height; /* filtered texture height in texels */
    int factor; /* power-of-two downsample factor (1..16) */
    float sigma; /* post-downsample Gaussian sigma in texels (0 when copy_only) */
    float radius; /* Gaussian tap radius in texels (0 when copy_only) */
    bool copy_only; /* true when frost == 0 skipped both blur passes */
    bool linear_light; /* true when texels hold premultiplied linear-light RGBA */
    float *rgba; /* width * height * 4 premultiplied float RGBA texels */
    int32_t rim_region[4]; /* softened rim region in target pixels (valid when has_rim) */
    int rim_width; /* softened rim texture width in texels */
    int rim_height; /* softened rim texture height in texels */
    int rim_factor; /* power-of-two downsample factor for rim blur (1..16) */
    float rim_sigma; /* post-downsample rim Gaussian sigma in texels */
    float rim_radius; /* rim Gaussian tap radius in texels */
    bool has_rim; /* true when rim_band > 0 and rim_softness > 0 */
    float *rim_rgba; /* rim_width * rim_height * 4 premultiplied float RGBA texels */
} umber_ref_take;

/* Analytic heightfield, gradient, rim taper and dome Jacobian diagnostic at one pixel centre. */
typedef struct umber_ref_height_sample {
    float sdf; /* signed distance to the true shape outline (< 0 inside) */
    float coverage; /* antialiased shape coverage in [0, 1] */
    float s_rim; /* inward depth from the optical guide outline */
    float rim_k; /* rim ramp in [0, k_cap] (0 outside the rim) */
    float h_rim; /* rim bevel height in px */
    float grad_rim[2]; /* rim height gradient without edge_gain (for normals) */
    float disp_rim[2]; /* rim height gradient with edge_gain (for refraction) */
    float smear_dir[2]; /* inward rim scatter vector in px */
    float h_dome; /* dome height in px */
    float grad_dome[2]; /* dome height gradient */
    float height; /* total surface height h_rim + h_dome */
    float grad_normal[2]; /* total normal gradient grad_rim + grad_dome */
    float grad_disp[2]; /* total displacement gradient disp_rim + grad_dome */
    float edge_taper; /* evaluated rim displacement taper in [0.55, 1] */
    float dome_jacobian; /* centre transverse Jacobian 1 - 4 * refraction * bulge / rho0 */
} umber_ref_height_sample;

/* Returns a neutral default material (opaque white dielectric, linear light, dither enabled). */
umber_ref_material umber_ref_default_material(void);

/* Returns a default multi-softbox studio rig and shadow geometry configuration. */
umber_ref_studio umber_ref_default_studio(void);

/* Converts an umber_lens and box into reference material and placement structs.
 * When EXACT_940F6864 is true, enables exact sRGB and legacy geometry/compositing flags. */
void umber_ref_liquid_glass_preset(const umber_lens *lens, const float box[4], const float radii[4], float viewport_w,
                                   float viewport_h, bool exact_940f6864, umber_ref_material *out_mat,
                                   umber_ref_placement *out_place);

/* Computes the closed-form conservative backdrop sample margin in pixels past the placement box. */
float umber_ref_take_margin(const umber_ref_material *mat, const umber_ref_placement *place);

/* Captures and filters the backdrop region from premultiplied RGBA8 TARGET into OUT_TAKE.
 * Returns 1 on success, 0 on invalid arguments or allocation failure (leaving OUT_TAKE zeroed). */
int umber_ref_take_filter(const uint8_t *target_rgba, int target_w, int target_h, const umber_ref_material *mat,
                          const umber_ref_placement *place, bool reduced_blur, umber_ref_take *out_take);

/* Releases heap storage owned by TAKE and zeroes the struct. Safe on NULL or zeroed takes. */
void umber_ref_take_free(umber_ref_take *take);

/* Evaluates the analytic 2.5D heightfield and gradients at screen pixel centre (PX, PY). */
umber_ref_height_sample umber_ref_eval_height(const umber_ref_material *mat, const umber_ref_placement *place, float px,
                                              float py);

/* Evaluates finite angular studio radiance in linear RGB for gradient G at screen position (PX, PY). */
void umber_ref_eval_studio(const umber_ref_material *mat, const umber_ref_studio *studio,
                           const umber_ref_placement *place, const float grad[2], float px, float py, float out_rgb[3]);

/* Evaluates one material surface pixel at centre (PX, PY) into premultiplied sRGB RGBA OUT_SRC
 * (before coverage weighting) and coverage weight OUT_COVER (both in [0, 1]). */
void umber_ref_eval_pixel(const umber_ref_material *mat, const umber_ref_studio *studio,
                          const umber_ref_placement *place, const umber_ref_take *take, float px, float py,
                          float out_src[4], float *out_cover);

/* Composites shadow, optional outer glow, material surface and rim light into premultiplied RGBA8 DST.
 * If BACKDROP_RGBA is NULL, DST before shadow emission is used for transmissive backdrop capture.
 * Returns 1 on success, 0 on invalid arguments or allocation failure. */
int umber_ref_composite_rgba8(uint8_t *dst_rgba, int width, int height, const uint8_t *backdrop_rgba,
                              const umber_ref_material *mat, const umber_ref_studio *studio,
                              const umber_ref_placement *place, bool reduced_blur);

#ifdef __cplusplus
}
#endif

#endif
