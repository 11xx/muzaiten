#ifndef MZT_NOW_STUDIO_H
#define MZT_NOW_STUDIO_H

#include <glasswave.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mzt_now_studio mzt_now_studio;
typedef struct mzt_now_library mzt_now_library;
typedef struct umber_studio_canvas_ops umber_studio_canvas_ops;

/* The window, view and library outlive Studio. Cancel before changing designs.
   Input coordinates come from SDL. Draw into the current frame in device pixels. */
mzt_now_studio *mzt_now_studio_create(SDL_Window *win, gw_view *v, mzt_now_library *library);
void mzt_now_studio_destroy(mzt_now_studio *s);
bool mzt_now_studio_active(const mzt_now_studio *s);
void mzt_now_studio_cancel(mzt_now_studio *s);
bool mzt_now_studio_event(mzt_now_studio *s, const SDL_Event *e);
void mzt_now_studio_sync(mzt_now_studio *s);
void mzt_now_studio_signal(mzt_now_studio *s, bool available);
void mzt_now_studio_draw(mzt_now_studio *s, const umber_studio_canvas_ops *ops);

#ifdef __cplusplus
}
#endif
#endif
