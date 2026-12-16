#ifndef USP_PLAYER_CONTRACT_H
#define USP_PLAYER_CONTRACT_H

#include <ushpar/program.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum gw_style { GW_GLASS, GW_SLEEVE, GW_GROOVE, GW_AURORA, GW_STYLES } gw_style;
typedef usp_program gw_program;

int gw_signal_index(const char *name);
const char *gw_style_id(gw_style style);
gw_style gw_program_style(const gw_program *program);
const char *gw_choice(const gw_program *program, int param, int value);

/* Renderer-independent player surface contract for authoring tools.
   gw_signals returns a static signal descriptor table. The count may be NULL.
   gw_validate rejects programs that violate player surface rules and writes a
   short diagnostic to error when non-NULL. */
const usp_signal *gw_signals(size_t *count);
bool gw_validate(const usp_program *program, void *context, usp_error *error);

#ifdef __cplusplus
}
#endif

#endif
