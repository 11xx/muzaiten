#ifndef GW_PRESENTATION_H
#define GW_PRESENTATION_H
#include "gw_program.h"
#include <ushpar/evaluation.h>
typedef struct gw_evaluation {
    const gw_program *p;
    const usp_values *v;
} gw_evaluation;
bool gw_values(const gw_program *p, const gw_layout *l, const gw_frame *f, const gw_input *in, double clock,
               bool reduced, const usp_palette *palette, usp_values *out, usp_error *error);
bool gw_update_values(const gw_program *p, const gw_layout *l, const gw_frame *f, const gw_input *in, double clock,
                      bool reduced, const usp_palette *palette, usp_evaluation *evaluation, const double *parameters,
                      usp_error *error);
void gw_arrange(gw_layout *l, gw_evaluation e);
void gw_uniform_frame(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                      bool reduced, double clock, const gw_viscous *wave, gw_evaluation e, const gw_material *legacy);
float gw_scalar(gw_evaluation e, const char *site, const char *prop, float fallback);
#endif
