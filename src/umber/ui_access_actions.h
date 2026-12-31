#ifndef MUZAITEN_UI_ACCESS_ACTIONS_H
#define MUZAITEN_UI_ACCESS_ACTIONS_H

#include "ui.h"
#include <umber-shell/access.h>

/* Dispatch on the UI thread against the last drawn frame. A non-NULL result
 * is a static protocol error name. Rebuild the frame before the next call. */
const char *mzt_access_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *window,
                              const ush_access_tree *tree, const ush_access_request *request);

/* Whether the control can be pressed, or a slider focused, right now: enabled,
 * inside the front window and not covered by another control. */
bool mzt_access_pressable(const mzt_ui *ui, const ush_access_tree *tree, const ush_access_node *node);

/* Input owners shared by semantic and native controls. */
void mzt_ui_activate_tab(mzt_ui *ui, const mzt_ipc_state *state, SDL_Window *window, mzt_view target);
bool mzt_ui_target_row(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *window, int row, bool activate);

#endif
