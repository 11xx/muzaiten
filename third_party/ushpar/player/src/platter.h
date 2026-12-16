#ifndef GW_PLATTER_H
#define GW_PLATTER_H

#include <ushpar/gesture.h>

#include "glasswave.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One zero-initialized instance per Groove view. Use the same monotonic seconds
 * clock for events and draws. Angles increase clockwise in radians. */
typedef struct gw_platter {
    usp_gesture gesture;
    usp_spring needle;
    double rpm, gearing, friction;
    double angle, velocity, drive, stamp, raw;
    bool started, held, touch;
    uint64_t pointer;
    SDL_TouchID device;
    char occurrence[sizeof(((gw_track *)0)->id)];
    double last_x, last_y, moved;
} gw_platter;

typedef struct gw_platter_sample {
    double angle, velocity, lift, elapsed;
    bool active, preview;
} gw_platter_sample;

void gw_platter_tune(gw_platter *p, double rpm, double gearing, double friction);
bool gw_platter_captured(const gw_platter *p);
bool gw_platter_needs_frame(const gw_platter *p);

/* Offer events before ordinary controls while those controls have no press.
 * False lets the ordinary handler process the event, including focus loss. */
bool gw_platter_event(gw_platter *p, const gw_layout *l, const gw_frame *f, const SDL_Event *e, float sx, float sy,
                      double now, bool reduced, gw_intent *out);

/* Pass NULL during display. Poll with a non-null output each live tick to
 * collect a completed coast after revalidating its target. */
gw_platter_sample gw_platter_step(gw_platter *p, const gw_layout *l, const gw_frame *f, double now, bool reduced,
                                  gw_intent *out);

#ifdef __cplusplus
}
#endif

#endif
