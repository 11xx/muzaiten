#include "tray.h"
#include "p6/p6_utf8.h"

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

/* Player text can end inside a character, and the bus refuses malformed text
 * together with every other property. Append the whole characters that fit. */
static void append_text(char *out, size_t cap, const char *text) {
    size_t used = strlen(out), len = strlen(text), next;
    uint32_t cp;
    for (size_t i = 0; i < len; i = next) {
        if (!p6_utf8_decode_next(text, len, i, &cp, &next)) {
            next = i + 1;
            continue;
        }
        if (next - i >= cap - used) break;
        memcpy(out + used, text + i, next - i);
        used += next - i;
    }
    out[used] = '\0';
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
        if (artist && artist[0]) {
            append_text(detail, sizeof(detail), artist);
            append_text(detail, sizeof(detail), " - ");
        }
        append_text(detail, sizeof(detail), title);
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
            if (volume_delta && event.scroll_delta != 0) *volume_delta += event.scroll_delta > 0 ? 5 : -5;
            break;
        case USH_TRAY_EVENT_NONE: break;
        }
    }
    return MZT_TRAY_ACT_NONE;
}
