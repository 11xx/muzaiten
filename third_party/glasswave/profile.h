#ifndef GW_PROFILE_H
#define GW_PROFILE_H
#include "scene.h"
#include "viscous.h"
void gw_uniforms_build(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                       bool reduced, double clock, const gw_viscous *spring);
#endif
