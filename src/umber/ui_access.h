#ifndef MUZAITEN_UI_ACCESS_H
#define MUZAITEN_UI_ACCESS_H

#include "ui.h"
#include <umber-shell/access.h>

typedef struct mzt_access mzt_access;

mzt_access *mzt_access_create(void);
void mzt_access_destroy(mzt_access *access);

/* UI thread only, after a completed frame. All strings and nodes belong to
 * access until its next build or destruction. NULL invalidates the snapshot. */
const ush_access_tree *mzt_access_build(mzt_access *access, mzt_ui *ui,
                                       const mzt_ipc_state *state, int width, int height, bool at_rest);

uint64_t mzt_access_player_id(const char *id);
/* The current main table's global row, or -1 if the entity is absent. */
int mzt_access_table_row(const mzt_ui *ui, const char *id);

#endif
