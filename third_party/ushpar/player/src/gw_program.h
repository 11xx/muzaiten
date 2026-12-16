#ifndef GW_PROGRAM_H
#define GW_PROGRAM_H
#include "profile.h"
#include <ushpar/player_contract.h>
#include <ushpar/palette.h>

#ifdef __cplusplus
extern "C" {
#endif

const gw_program *gw_builtin(gw_style style);
bool gw_comparing(const gw_view *v);
bool gw_compare(gw_view *v, const gw_program *before);
void gw_compare_area(gw_view *v, gw_box area);
void gw_layout_program(gw_layout *l, const gw_frame *f, int w, int h, gw_style style, bool reduced,
                       const gw_program *p);
void gw_profile_program(gw_uniforms *out, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                        bool reduced, double clock, const gw_viscous *wave, const gw_program *p);
/* Validate against the most recent viewport, transport and live adjustments,
 * without changing the active presentation. */
bool gw_preflight(const gw_view *v, const gw_program *p, usp_error *error);
/* Programs are copied on acceptance. A null program restores the built-in design. */
bool gw_activate(gw_view *v, const gw_program *p, usp_error *error);
/* Map viewer-owned control values into a validated candidate. */
void gw_preserve_parameters(const gw_view *v, const gw_program *p, double out[USP_PARAMS]);
bool gw_adjust(gw_view *view, const char *site, double value);
bool gw_apply_captured_optics(gw_uniforms *u, const gw_program *p, const usp_expr_value *signal_values,
                              const double *params, usp_error *err);
const gw_program *gw_active(const gw_view *v);
double gw_time(const gw_view *v);
/* Opt in to about ten scene seconds of wave poses and spectrum inputs.
 * Disable on hide to release storage. A null view or allocation failure returns false. */
bool gw_motion_history(gw_view *v, bool enabled);
/* Freeze scene time and hold the preceding recorded pose, clamped to the available
 * range. The host transport stays live. Unfreeze resumes with fresh motion. */
void gw_set_time(gw_view *v, double seconds);
void gw_freeze(gw_view *v, bool freeze);
bool gw_frozen(const gw_view *v);
const char *gw_target_site(const gw_target *target);
/* Return the last evaluated properties for inspection. */
const usp_error *gw_fault(const gw_view *v);
const usp_values *gw_evaluated(const gw_view *v);
void gw_quality(gw_view *v, float scale);
float gw_current_scale(const gw_view *v);
void gw_timing(gw_view *v, double refresh_hz, bool active);
bool gw_site_target(const gw_view *v, const char *site, gw_target *out);
bool gw_apply_optics(gw_uniforms *u, const gw_program *p, const usp_expr_value *signal_values, usp_error *err);
/* Sample viewer adjustments from the layout. An id mismatch keeps the
 * document default so reordering sites cannot retarget a live knob. */
bool gw_profile_adjusted(gw_uniforms *out, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                         bool reduced, double clock, const gw_viscous *wave, const gw_program *p,
                         const usp_palette *palette);
void gw_profile_palette(gw_uniforms *out, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                        bool reduced, double clock, const gw_viscous *wave, const gw_program *p,
                        const usp_palette *palette);

#ifdef __cplusplus
}
#endif
#endif
