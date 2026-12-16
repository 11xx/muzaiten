#ifndef MZT_NOW_PINS_H
#define MZT_NOW_PINS_H

#include "studio_bridge.h"

#if MUZAITEN_UMBER_DEV_TOOLS
#include "now_library.h"
#include <tuning.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mzt_now_pins mzt_now_pins;

/* Bridge, fullscreen window, view and library are borrowed until destroy. */
mzt_now_pins *mzt_now_pins_create(mzt_studio_bridge *bridge, SDL_Window *win, gw_view *v, const mzt_paths *paths,
                                  mzt_now_library *library);
void mzt_now_pins_destroy(mzt_now_pins *p);
bool mzt_now_pins_active(const mzt_now_pins *p);
void mzt_now_pins_cancel(mzt_now_pins *p);
bool mzt_now_pins_event(mzt_now_pins *p, const SDL_Event *e);
void mzt_now_pins_draw(mzt_now_pins *p, const umber_studio_canvas_ops *ops);

#ifdef __cplusplus
}
#endif
#endif
#endif
