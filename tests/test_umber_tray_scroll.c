#include "tray.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "tray scroll:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static int on_reply(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)error;
    CHECK(!sd_bus_message_is_method_error(m, NULL));
    *(bool *)data = true;
    return 0;
}

static int scroll(sd_bus *host, mzt_tray *tray, const char *item, int delta, const char *direction) {
    bool done = false;
    int total = 0;
    CHECK(sd_bus_call_method_async(host, NULL, item, "/StatusNotifierItem", "org.kde.StatusNotifierItem", "Scroll",
                                   on_reply, &done, "is", delta, direction) >= 0);
    for (int i = 0; i < 500 && !done; ++i) {
        int step;
        (void)mzt_tray_poll(tray, &step);
        total += step;
        while (sd_bus_process(host, NULL) > 0) {}
        SDL_Delay(5);
    }
    CHECK(done);
    return total;
}

int main(void) {
    sd_bus *host = NULL;
    CHECK(sd_bus_open_user(&host) >= 0);
    mzt_tray tray = mzt_tray_create(NULL, true, true);
    CHECK(tray.item);

    /* The tray is the only other client of this private bus. */
    const char *self;
    char **names = NULL, item[64] = "";
    CHECK(sd_bus_get_unique_name(host, &self) >= 0 && sd_bus_list_names(host, &names, NULL) >= 0);
    for (char **n = names; *n; ++n) {
        if (**n == ':' && strcmp(*n, self)) snprintf(item, sizeof(item), "%s", *n);
        free(*n);
    }
    free(names);
    CHECK(*item);

    CHECK(scroll(host, &tray, item, 120, "vertical") == 5);
    CHECK(scroll(host, &tray, item, -120, "vertical") == -5);
    /* A touchpad sends both directions. */
    CHECK(scroll(host, &tray, item, 120, "horizontal") == 0);

    /* Three quick steps while the player still reports the old volume. */
    CHECK(mzt_tray_volume(&tray, 50, 5, 1000) == 55);
    CHECK(mzt_tray_volume(&tray, 50, 5, 1050) == 60);
    CHECK(mzt_tray_volume(&tray, 55, 5, 1100) == 65);
    /* Later the player's own volume counts again. */
    CHECK(mzt_tray_volume(&tray, 20, -5, 3000) == 15);
    CHECK(mzt_tray_volume(&tray, 15, -30, 3010) == 0);
    CHECK(mzt_tray_volume(&tray, 99, 5, 9000) == 100);

    /* An exclusive output has no player volume, and the window hides its control. */
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc);
    mzt_ipc_load_demo_fixture(ipc);
    mzt_ipc_state *state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    state->volume_percent = 50;
    state->audio_profile.shared_software_volume = true;
    state->audio_profile.exclusive_mode = false;
    mzt_tray_scroll(&tray, ipc, 5, 20000);
    CHECK(state->volume_percent == 55);
    state->audio_profile.exclusive_mode = true;
    mzt_tray_scroll(&tray, ipc, 5, 30000);
    CHECK(state->volume_percent == 55);
    mzt_ipc_destroy(ipc);

    ush_tray_close(tray.item);
    sd_bus_flush_close_unref(host);
    return 0;
}
