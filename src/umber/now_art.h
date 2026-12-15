#ifndef MUZAITEN_NOW_ART_H
#define MUZAITEN_NOW_ART_H

#include "glasswave.h"
#include "ui.h"

typedef struct mzt_now_art mzt_now_art;

/* Own on the UI thread. The associated UI must outlive the visible interval. */
mzt_now_art *mzt_now_art_create(void);
void mzt_now_art_set_visible(mzt_now_art *art, mzt_ui *ui, bool visible);
void mzt_now_art_destroy(mzt_now_art *art);

/* Read after mzt_ui_sync_live_ipc. Slot zero identifies the active occurrence.
 * The host must also exclude outstanding mutations before submitting a move. */
const mzt_track *mzt_now_art_track(const mzt_now_art *art, const mzt_ipc_state *st, int slot);
bool mzt_now_art_can_move(const mzt_now_art *art, const mzt_ui *ui, const mzt_ipc_state *st);

/* Fill the image fields of a fresh snapshot and report a change in the published
 * revisions. Pixels remain borrowed until the next update, hide or destruction. */
bool mzt_now_art_update(mzt_now_art *art, mzt_ui *ui, mzt_ipc *ipc, gw_frame *frame);

#endif
