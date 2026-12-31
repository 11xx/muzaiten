#include "tray.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>

typedef struct reply {
    bool done;
    char error[128];
    char detail[1024];
} reply;

static int on_tooltip(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)error;
    reply *r = data;
    r->done = true;
    if (sd_bus_message_is_method_error(m, NULL)) {
        snprintf(r->error, sizeof(r->error), "%s", sd_bus_message_get_error(m)->name);
        return 0;
    }
    const char *icon, *title, *detail;
    assert(sd_bus_message_enter_container(m, 'v', "(sa(iiay)ss)") > 0);
    assert(sd_bus_message_enter_container(m, 'r', "sa(iiay)ss") > 0);
    assert(sd_bus_message_read(m, "s", &icon) > 0 && sd_bus_message_skip(m, "a(iiay)") >= 0);
    assert(sd_bus_message_read(m, "ss", &title, &detail) > 0);
    snprintf(r->detail, sizeof(r->detail), "%s", detail);
    return 0;
}

static int on_properties(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)error;
    reply *r = data;
    r->done = true;
    if (sd_bus_message_is_method_error(m, NULL))
        snprintf(r->error, sizeof(r->error), "%s", sd_bus_message_get_error(m)->name);
    return 0;
}

static void wait_reply(sd_bus *host, mzt_tray *tray, reply *r) {
    for (int i = 0; i < 500 && !r->done; ++i) {
        int delta;
        (void)mzt_tray_poll(tray, &delta);
        while (sd_bus_process(host, NULL) > 0) {}
        SDL_Delay(5);
    }
    assert(r->done);
}

/* Tray hosts read one property after a change, or all of them together. One
 * malformed text fails either call, and the second also carries the icon. */
static reply tooltip(sd_bus *host, mzt_tray *tray, const char *item) {
    static const char path[] = "/StatusNotifierItem", props[] = "org.freedesktop.DBus.Properties",
                      face[] = "org.kde.StatusNotifierItem";
    reply all = {0}, r = {0};
    assert(sd_bus_call_method_async(host, NULL, item, path, props, "GetAll", on_properties, &all, "s", face) >= 0);
    wait_reply(host, tray, &all);
    if (*all.error) fprintf(stderr, "GetAll: %s\n", all.error);
    assert(sd_bus_call_method_async(host, NULL, item, path, props, "Get", on_tooltip, &r, "ss", face, "ToolTip") >= 0);
    wait_reply(host, tray, &r);
    if (*r.error) fprintf(stderr, "Get ToolTip: %s\n", r.error);
    assert(!*all.error && !*r.error);
    return r;
}

int main(void) {
    sd_bus *host = NULL;
    assert(sd_bus_open_user(&host) >= 0);
    mzt_tray tray = mzt_tray_create(NULL, true, true);
    assert(tray.item);

    /* The tray is the only other client of this private bus. */
    const char *self;
    char **names = NULL, item[64] = "";
    assert(sd_bus_get_unique_name(host, &self) >= 0 && sd_bus_list_names(host, &names, NULL) >= 0);
    for (char **n = names; *n; ++n) {
        if (**n == ':' && strcmp(*n, self)) {
            assert(!*item);
            snprintf(item, sizeof(item), "%s", *n);
        }
        free(*n);
    }
    free(names);
    assert(*item);

    mzt_tray_update(&tray, true, false, true, "Aoi", "Umi");
    reply r = tooltip(host, &tray, item);
    assert(!strcmp(r.detail, "Aoi - Umi"));

    /* Player state keeps names in fixed fields, so a long one can end inside a
     * character. 254 ASCII bytes leave room for one byte of U+6D77. */
    char title[256], whole[256];
    memset(title, 'a', sizeof(title));
    memcpy(whole, title, sizeof(whole));
    title[254] = '\xE6';
    title[255] = whole[254] = '\0';
    mzt_tray_update(&tray, true, false, true, "Aoi\xE6", title);
    r = tooltip(host, &tray, item);
    assert(!strncmp(r.detail, "Aoi - ", 6) && !strcmp(r.detail + 6, whole));

    mzt_tray_update(&tray, true, false, false, "Aoi", "Umi");
    r = tooltip(host, &tray, item);
    assert(!strcmp(r.detail, "Aoi - Umi"));

    ush_tray_close(tray.item);
    sd_bus_flush_close_unref(host);
    return 0;
}
