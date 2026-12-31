#ifndef MUZAITEN_TRAY_H
#define MUZAITEN_TRAY_H

#include "ipc.h"

#include <SDL3/SDL.h>
#include <umber-shell/plat.h>

#define MZT_DESKTOP_ID "org.11xx.muzaiten"
#define MZT_DESKTOP_NAME "muzaiten"

typedef enum mzt_tray_action {
    MZT_TRAY_ACT_NONE = 0,
    MZT_TRAY_ACT_SHOW,
    MZT_TRAY_ACT_HIDE,
    MZT_TRAY_ACT_PLAY_PAUSE,
    MZT_TRAY_ACT_NEXT,
    MZT_TRAY_ACT_PREV,
    MZT_TRAY_ACT_STOP,
    MZT_TRAY_ACT_QUIT,
    MZT_TRAY_ACT_DETACH_QUIT,
} mzt_tray_action;

typedef struct mzt_tray {
    ush_tray *item;
    bool owns_runtime;
    bool showing;
    double volume, volume_until_ms; /* Where the last scroll asked the volume to go. */
    bool status_set;
    bool status_active;
    bool tooltip_set;
    bool asked_shown;
    Uint64 asked_until;
    char last_heading[64];
    char last_detail[512];
} mzt_tray;

/* Set the main window icon even when the tray is disabled. */
mzt_tray mzt_tray_create(SDL_Window *window, bool enabled, bool owns_runtime);
void mzt_tray_update(mzt_tray *tray, bool showing, bool always_visible, bool playing,
                     const char *artist, const char *title);
void mzt_tray_set_owner(mzt_tray *tray, bool owns_runtime);
/* Whether a tray shows the icon. May wait two seconds for a slow tray. */
bool mzt_tray_shown(mzt_tray *tray);
/* The volume that DELTA percent asks for. Quick steps add up before the player has answered. */
double mzt_tray_volume(mzt_tray *tray, double reported, int delta, double now_ms);
/* Sends a scroll to the player when its volume is the one in use. */
void mzt_tray_scroll(mzt_tray *tray, mzt_ipc *ipc, int delta, double now_ms);
mzt_tray_action mzt_tray_poll(mzt_tray *tray, int *volume_delta);

#endif
