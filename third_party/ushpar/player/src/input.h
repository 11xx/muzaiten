#ifndef GW_INPUT_H
#define GW_INPUT_H

#include "glasswave.h"

typedef struct gw_slider_positions {
    float progress, volume;
} gw_slider_positions;

/* Physical control index before availability checks or touch padding, or -1. */
int gw_input_pick(const gw_layout *layout, gw_slider_positions sliders, float x, float y);

/* Hit test the displayed slider positions while checking actions against live host state. */
bool gw_input_event_at(gw_input *input, const gw_layout *layout, const gw_frame *frame, gw_slider_positions sliders,
                       const SDL_Event *e, float sx, float sy, gw_intent *out);

#endif
