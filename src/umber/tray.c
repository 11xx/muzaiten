#include "tray.h"
#include "ui_internal.h"

#include <png.h>
#include <stdio.h>
#include <string.h>

static SDL_Surface *desktop_icon(void) {
    static const unsigned char png[] = {
#include "muzaiten_icon.inc"
    };
    png_image image = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&image, png, sizeof(png))) return NULL;
    image.format = PNG_FORMAT_ARGB;
    SDL_Surface *icon = SDL_CreateSurface((int)image.width, (int)image.height, SDL_PIXELFORMAT_ARGB32);
    if (icon && !png_image_finish_read(&image, NULL, icon->pixels, icon->pitch, NULL)) {
        SDL_DestroySurface(icon);
        icon = NULL;
    }
    png_image_free(&image);
    return icon;
}

static void set_menu(mzt_tray *tray, bool showing) {
    const ush_tray_menu_item items[] = {
        {showing ? MZT_TRAY_ACT_HIDE : MZT_TRAY_ACT_SHOW,
         showing ? "Hide muzaiten" : "Show muzaiten", false, true, true},
        {MZT_TRAY_ACT_PLAY_PAUSE, "Play / pause", false, true, true},
        {MZT_TRAY_ACT_NEXT, "Next", false, true, true},
        {MZT_TRAY_ACT_PREV, "Previous", false, true, true},
        {MZT_TRAY_ACT_STOP, "Stop", false, true, true},
        {.id = MZT_TRAY_ACT_DETACH_QUIT + 1, .is_separator = true, .visible = true},
        {MZT_TRAY_ACT_QUIT, "Quit", false, true, true},
        {MZT_TRAY_ACT_DETACH_QUIT, "Detach and Quit", false, true, true},
    };
    size_t count = SDL_arraysize(items) - (tray->owns_runtime ? 1U : 0U);
    if (ush_tray_set_menu(tray->item, items, count) == USH_OK) tray->showing = showing;
}

mzt_tray mzt_tray_create(SDL_Window *window, bool enabled, bool owns_runtime) {
    mzt_tray tray = {.owns_runtime = owns_runtime};
    SDL_Surface *icon = desktop_icon();
    if (window && icon) (void)SDL_SetWindowIcon(window, icon);
    if (enabled) {
        ush_tray_config cfg = {
            .app_id = MZT_DESKTOP_ID, .title = MZT_DESKTOP_NAME, .icon_name = MZT_DESKTOP_ID,
        };
        if (icon && icon->pitch == icon->w * 4) {
            cfg.icon_argb = icon->pixels;
            cfg.icon_width = icon->w;
            cfg.icon_height = icon->h;
        }
        if (ush_tray_open(&cfg, &tray.item) == USH_OK) set_menu(&tray, true);
    }
    SDL_DestroySurface(icon);
    return tray;
}

void mzt_tray_set_owner(mzt_tray *tray, bool owns_runtime) {
    if (tray->owns_runtime == owns_runtime) return;
    tray->owns_runtime = owns_runtime;
    if (tray->item) set_menu(tray, tray->showing);
}

void mzt_tray_update(mzt_tray *tray, bool showing, bool always_visible, bool playing,
                     const char *artist, const char *title) {
    if (!tray || !tray->item) return;
    if (tray->showing != showing) set_menu(tray, showing);
    bool active = !(showing && !always_visible);
    if (!tray->status_set || tray->status_active != active) {
        if (ush_tray_set_status(tray->item, active ? "Active" : "Passive") == USH_OK) {
            tray->status_set = true;
            tray->status_active = active;
        }
    }
    const char *heading = MZT_DESKTOP_NAME;
    char detail[512] = "";
    if (title && title[0]) {
        heading = playing ? "muzaiten (Playing)" : "muzaiten (Paused)";
        if (artist && artist[0]) snprintf(detail, sizeof(detail), "%s - %s", artist, title);
        else snprintf(detail, sizeof(detail), "%s", title);
    }
    if (!tray->tooltip_set || strcmp(tray->last_heading, heading) != 0 ||
        strcmp(tray->last_detail, detail) != 0) {
        if (ush_tray_set_tooltip(tray->item, heading, detail) == USH_OK) {
            tray->tooltip_set = true;
            snprintf(tray->last_heading, sizeof(tray->last_heading), "%s", heading);
            snprintf(tray->last_detail, sizeof(tray->last_detail), "%s", detail);
        }
    }
}

double mzt_tray_volume(mzt_tray *tray, double reported, int delta, double now_ms) {
    double from = now_ms < tray->volume_until_ms ? tray->volume : reported;
    tray->volume = SDL_clamp(from + (double)delta, 0.0, 100.0);
    tray->volume_until_ms = now_ms + 500.0;
    return tray->volume;
}

void mzt_tray_scroll(mzt_tray *tray, mzt_ipc *ipc, int delta, double now_ms) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (delta == 0 || !mzt_ui_shows_player_volume(st)) return;
    (void)mzt_ipc_volume(ipc, mzt_tray_volume(tray, st->volume_percent, delta, now_ms));
}

mzt_tray_action mzt_tray_poll(mzt_tray *tray, int *volume_delta) {
    if (volume_delta) *volume_delta = 0;
    if (!tray || !tray->item) return MZT_TRAY_ACT_NONE;
    ush_tray_event event;
    for (int i = 0; i < 32 && ush_tray_poll(tray->item, &event); ++i) {
        switch (event.kind) {
        case USH_TRAY_EVENT_ACTIVATE: return MZT_TRAY_ACT_SHOW;
        case USH_TRAY_EVENT_SECONDARY_ACTIVATE: return MZT_TRAY_ACT_PLAY_PAUSE;
        case USH_TRAY_EVENT_MENU_CLICK:
            if (event.menu_item_id >= MZT_TRAY_ACT_SHOW && event.menu_item_id <= MZT_TRAY_ACT_QUIT)
                return (mzt_tray_action)event.menu_item_id;
            if (!tray->owns_runtime && event.menu_item_id == MZT_TRAY_ACT_DETACH_QUIT)
                return MZT_TRAY_ACT_DETACH_QUIT;
            break;
        case USH_TRAY_EVENT_SCROLL:
            if (volume_delta && !event.scroll_horizontal && event.scroll_delta != 0)
                *volume_delta += event.scroll_delta > 0 ? 5 : -5;
            break;
        case USH_TRAY_EVENT_NONE: break;
        }
    }
    return MZT_TRAY_ACT_NONE;
}
