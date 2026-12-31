#ifndef MUZAITEN_UI_ACCESS_H
#define MUZAITEN_UI_ACCESS_H

#include "ui.h"
#include <umber-shell/access.h>
#include <umber.h>

typedef struct mzt_access mzt_access;

mzt_access *mzt_access_create(void);
void mzt_access_destroy(mzt_access *access);

/* UI thread only, after a completed frame. All strings and nodes belong to
 * access until its next build or destruction. NULL invalidates the snapshot. */
const ush_access_tree *mzt_access_build(mzt_access *access, mzt_ui *ui,
                                       const mzt_ipc_state *state, int width, int height, bool at_rest);

/* Let the next build describe every text that this frame draws. The frame and
 * its text must still be alive then. Protected surfaces are left out. */
void mzt_access_use_frame(mzt_access *access, const umber_frame *frame);

uint64_t mzt_access_player_id(const char *id);
/* The current main table's global row, or -1 if the entity is absent. */
int mzt_access_table_row(const mzt_ui *ui, const char *id);

#endif
