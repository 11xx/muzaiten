#ifndef MUZAITEN_NOW_ACCESS_H
#define MUZAITEN_NOW_ACCESS_H

#include "glasswave.h"
#include "now_picker.h"
#include <umber-shell/access.h>

typedef struct mzt_now_access mzt_now_access;
typedef bool (*mzt_now_send_key)(void *context, const SDL_Event *event);

mzt_now_access *mzt_now_access_create(void);
void mzt_now_access_destroy(mzt_now_access *access);

/* UI thread only. The completed layout, selection, frame and key receiver remain
 * available until withdrawal or the next build. Tab updates selection synchronously.
 * The last key of an action may close the window. No image data is accessed. */
const ush_access_tree *mzt_now_access_build(mzt_now_access *access, const gw_layout *layout, const gw_input *input,
                                            const gw_frame *frame, mzt_now_send_key send, void *context);

/* Only the completed modal surface is reachable. The picker remains alive until
 * withdrawal or the next build. Closing it invalidates its published actions. */
const ush_access_tree *mzt_now_access_build_picker(mzt_now_access *access, mzt_now_picker *picker);
bool mzt_now_access_picker_stale(const mzt_now_access *access);
void mzt_now_access_withdraw(mzt_now_access *access);

/* A rejected activation can still leave keyboard focus on the requested control. */
const char *mzt_now_access_action(mzt_now_access *access, const ush_access_tree *published,
                                  const ush_access_request *request, bool *redraw);

#endif
