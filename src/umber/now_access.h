#ifndef MUZAITEN_NOW_ACCESS_H
#define MUZAITEN_NOW_ACCESS_H

#include "glasswave.h"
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

/* A rejected activation can still leave keyboard focus on the requested control. */
const char *mzt_now_access_action(mzt_now_access *access, const ush_access_tree *published,
                                  const ush_access_request *request, bool *redraw);

#endif
