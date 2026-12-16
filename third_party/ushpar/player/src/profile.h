#ifndef GW_PROFILE_H
#define GW_PROFILE_H
#include "scene.h"
#include "tuning.h"
#include "viscous.h"

#ifdef __cplusplus
extern "C" {
#endif

void gw_uniforms_build(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                       bool reduced, double clock, const gw_viscous *spring);
void gw_uniforms_tuned(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                       bool reduced, double clock, const gw_viscous *spring, const gw_material *m);

#ifdef __cplusplus
}
#endif
#endif
