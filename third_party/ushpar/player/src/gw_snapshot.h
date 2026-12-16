#ifndef GW_SNAPSHOT_H
#define GW_SNAPSHOT_H
#include "gw_program.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gw_snapshot {
    const gw_uniforms *uniforms;
    const uint8_t *atlas, *labels;
    uint64_t art_revision, label_revision;
    double clock;
    SDL_GPUDevice *device;
} gw_snapshot;
bool gw_last_snapshot(const gw_view *, gw_snapshot *out);

#ifdef __cplusplus
}
#endif
#endif
