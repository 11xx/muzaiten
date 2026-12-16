#ifndef GW_CAROUSEL_H
#define GW_CAROUSEL_H

#include <ushpar/gesture.h>

#include "glasswave.h"
#include "gpu.h"

typedef struct gw_carousel_pose {
    float yaw, defocus, distance, highlight;
} gw_carousel_pose;

typedef struct gw_carousel {
    usp_spring cursor;
    gw_carousel_pose poses[GW_NEXT];
    char anchor[sizeof(((gw_track *)0)->id)];
    uint64_t epoch;
    double remainder;
    int visible;
    bool paused;
} gw_carousel;

/* Zero initialize per view. Apply to a freshly arranged layout before validating input.
 * The caller routes uncaptured wheel events here first and clears keyboard mode on consumption. */
bool gw_carousel_wheel(gw_carousel *c, const gw_layout *l, const gw_frame *f, const SDL_Event *e, float sx, float sy);
void gw_carousel_apply(gw_carousel *c, gw_layout *l, const gw_frame *f, const gw_input *input, double dt, bool reduced);
bool gw_carousel_moving(const gw_carousel *c);
void gw_carousel_uniforms(const gw_carousel *c, gw_uniforms *u);

#endif
