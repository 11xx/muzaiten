#ifndef MUZAITEN_TRAY_H
#define MUZAITEN_TRAY_H

#include <stdbool.h>

typedef struct mzt_tray mzt_tray;

typedef enum mzt_tray_action {
    MZT_TRAY_ACT_NONE = 0,
    MZT_TRAY_ACT_SHOW_TOGGLE,
    MZT_TRAY_ACT_SHOW,
    MZT_TRAY_ACT_HIDE,
    MZT_TRAY_ACT_PLAY_PAUSE,
    MZT_TRAY_ACT_NEXT,
    MZT_TRAY_ACT_PREV,
    MZT_TRAY_ACT_STOP,
    MZT_TRAY_ACT_QUIT,
    MZT_TRAY_ACT_DETACH_QUIT,
} mzt_tray_action;

/* Creates a StatusNotifierItem + DBusMenu tray host on the user D-Bus session.
 * Returns NULL when enabled is false or on allocation failure; when D-Bus or a
 * StatusNotifierHost is unavailable, returns an inactive handle whose
 * mzt_tray_is_available() is false and mzt_tray_fd() is -1. */
mzt_tray *mzt_tray_create(bool enabled, bool window_visible, bool owns_runtime);

/* Releases D-Bus slots, closes the private session bus connection, and frees T. */
void mzt_tray_destroy(mzt_tray *t);

/* Returns true iff connected to the session bus, org.kde.StatusNotifierWatcher
 * has an active owner, and IsStatusNotifierHostRegistered is true. */
bool mzt_tray_is_available(const mzt_tray *t);

/* Returns the pollable D-Bus file descriptor, or -1 if unavailable. */
int mzt_tray_fd(const mzt_tray *t);

/* Updates tray tooltip, status, and Show/Hide menu item label, emitting D-Bus
 * change signals only when values actually change. */
void mzt_tray_update(mzt_tray *t, bool window_visible, bool playing,
                     const char *artist, const char *title);

/* Pumps pending D-Bus traffic without blocking, writes accumulated scroll
 * volume delta (in +/-5 steps) into *out_volume_delta when non-NULL, and
 * returns the next queued user action (or MZT_TRAY_ACT_NONE). */
mzt_tray_action mzt_tray_poll(mzt_tray *t, int *out_volume_delta);

#endif
