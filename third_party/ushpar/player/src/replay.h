#ifndef GW_REPLAY_H
#define GW_REPLAY_H

#include "gw_program.h"
#include <ushpar/edit.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GW_REPLAY_MAX_PIXELS = 32 * 1024 * 1024 };

typedef struct gw_replay gw_replay;

/* Capture the last completed clean scene for a resolved target. The borrowed editor
   supplies the active source. Create-only siblings of base are .ush, .replay.json
   and .replay. Visible album tiles and label pixels are private screenshot data. */
bool gw_replay_save(const char *base, const gw_view *view, const usp_editor *editor, const gw_target *target, float u,
                    float v, usp_error *error);

/* A .replay owns its source and all rendering inputs. Queries borrow until close.
   The optional error receives a diagnostic on failure. Close accepts NULL. */
gw_replay *gw_replay_open(const char *path, usp_error *error);
void gw_replay_close(gw_replay *replay);
int gw_replay_width(const gw_replay *replay);
int gw_replay_height(const gw_replay *replay);
bool gw_replay_vulkan(const gw_replay *replay);
const char *gw_replay_source(const gw_replay *replay, size_t *length);

/* Pixel identity requires the same renderer, shaders, adapter and driver.
   Use the lossless UMBF or JPEG XL sibling for cross-device comparisons. */

/* A null GPU selects software. A dedicated offscreen GPU adopts the saved scale.
   A null patch reuses all frozen uniforms. A same-style program replaces optical
   settings under the captured signals. Output is width * height * 4 RGBA8 bytes. */
bool gw_replay_render(const gw_replay *replay, gw_gpu *gpu, const gw_program *patch, uint8_t *rgba, usp_error *error);

#ifdef __cplusplus
}
#endif

#endif
