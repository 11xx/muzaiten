#pragma once

#include "mzt_paths.h"
#include <tuning.h>
#include <umber/studio.h>

typedef struct mzt_now_studio mzt_now_studio;

/* The window and view outlive the editor. Each style keeps its own material and history. */
mzt_now_studio *mzt_now_studio_create(SDL_Window *win, gw_view *v, const mzt_paths *paths);
void mzt_now_studio_destroy(mzt_now_studio *s);
bool mzt_now_studio_active(const mzt_now_studio *s);
void mzt_now_studio_cancel(mzt_now_studio *s);
bool mzt_now_studio_event(mzt_now_studio *s, const SDL_Event *e);
void mzt_now_studio_sync(mzt_now_studio *s);
void mzt_now_studio_signal(mzt_now_studio *s, bool available);
void mzt_now_studio_draw(mzt_now_studio *s, const umber_studio_canvas_ops *ops);
