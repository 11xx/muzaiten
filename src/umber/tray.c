#include "tray.h"
#include "p6/p6_utf8.h"
#include "ui_internal.h"

#include <png.h>
#include <stdio.h>
#include <string.h>
#if MUZAITEN_HAVE_SDBUS
#include <systemd/sd-bus.h>
#include <unistd.h>
#endif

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

#if MUZAITEN_HAVE_SDBUS
/* Microseconds left, or 0 when the time is up. */
static uint64_t time_left(Uint64 end) {
    const Uint64 now = SDL_GetTicks();
    return now < end ? (end - now) * 1000U : 0U;
}

static sd_bus_message *ask(sd_bus *bus, Uint64 end, const char *to, const char *path, const char *face,
                           const char *method, const char *a, const char *b) {
    sd_bus_message *call = NULL, *reply = NULL;
    const uint64_t limit = time_left(end);
    /* A limit of 0 would mean the default of 25 seconds. */
    if (limit && sd_bus_message_new_method_call(bus, &call, to, path, face, method) >= 0 &&
        sd_bus_message_append(call, b ? "ss" : "s", a, b) >= 0)
        (void)sd_bus_call(bus, call, limit, NULL, &reply);
    sd_bus_message_unref(call);
    return reply;
}

static bool is_own_item(sd_bus *bus, Uint64 end, const char *item) {
    char name[256];
    uint32_t pid = 0;
    snprintf(name, sizeof(name), "%.*s", (int)strcspn(item, "/"), item);
    sd_bus_message *reply = ask(bus, end, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                "GetConnectionUnixProcessID", name, NULL);
    const bool own = reply && sd_bus_message_read(reply, "u", &pid) > 0 && pid == (uint32_t)getpid();
    sd_bus_message_unref(reply);
    return own;
}

/* A tray shows icons, and its list has the one of this process. */
static bool ask_shown(void) {
    static const char watcher[] = "org.kde.StatusNotifierWatcher", path[] = "/StatusNotifierWatcher",
                      props[] = "org.freedesktop.DBus.Properties";
    const Uint64 end = SDL_GetTicks() + 2000;
    sd_bus *bus = NULL;
    int owned = 0, host = 0;
    bool own = false;
    if (sd_bus_open_user(&bus) < 0) return false;
    /* Asking the watcher itself could start one. */
    sd_bus_message *reply = ask(bus, end, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                "NameHasOwner", watcher, NULL);
    if (reply) (void)sd_bus_message_read(reply, "b", &owned);
    sd_bus_message_unref(reply);
    reply = owned ? ask(bus, end, watcher, path, props, "Get", watcher, "IsStatusNotifierHostRegistered") : NULL;
    if (reply) (void)sd_bus_message_read(reply, "v", "b", &host);
    sd_bus_message_unref(reply);
    reply = host ? ask(bus, end, watcher, path, props, "Get", watcher, "RegisteredStatusNotifierItems") : NULL;
    const char *item = NULL;
    if (reply && sd_bus_message_enter_container(reply, 'v', "as") > 0 &&
        sd_bus_message_enter_container(reply, 'a', "s") > 0)
        while (!own && sd_bus_message_read(reply, "s", &item) > 0) own = is_own_item(bus, end, item);
    else own = host && time_left(end); /* It answered, but keeps no list. */
    sd_bus_message_unref(reply);
    sd_bus_flush_close_unref(bus);
    return own;
}
#else
static bool ask_shown(void) { return false; }
#endif

bool mzt_tray_shown(mzt_tray *tray) {
    if (!tray || !tray->item) return false;
    if (ush_tray_is_available(tray->item)) return true;
    /* The tray item stops waiting after a quarter of a second and never asks
     * again, so a tray that was busy at the start counts as missing. Ask it
     * here, and again now and then, because the item does not tell when such
     * a tray goes away. */
    if (SDL_GetTicks() >= tray->asked_until) {
        tray->asked_shown = ask_shown();
        tray->asked_until = SDL_GetTicks() + (tray->asked_shown ? 5000 : 1000);
    }
    return tray->asked_shown;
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
