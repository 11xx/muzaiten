/* Without a player nothing is saved. A change made then must be refused and
 * must not appear in the desktop. Only the demo keeps changes by itself. */
#include "ipc.h"
#include "json.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

int main(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(st->conn == MZT_CONN_DISCONNECTED);
    uint64_t seen = st->notice_seq;
    CHECK(!mzt_ipc_playlist_create(ipc, "Example list", ""));
    CHECK(st->playlist_count == 0U);
    CHECK(st->notice_seq == seen + 1U && st->notice_is_error);
    CHECK(!mzt_ipc_snapshot_save_as(ipc, "Example queue"));
    CHECK(st->snapshot_count == 0U);
    CHECK(!mzt_ipc_rate_track(ipc, "/music/example.flac", 80, false));
    CHECK(!mzt_ipc_rate_album(ipc, "Example artist", "Example album", "", 80, false));
    CHECK(!mzt_ipc_prefer_track(ipc, "/music/example.flac", "like"));
    CHECK(!mzt_ipc_start_radio(ipc, "/music/example.flac"));
    CHECK(!st->radio_active);
    CHECK(!mzt_ipc_radio_config_set(ipc, 90, 30, 5, "seed", true));
    CHECK(st->radio_cfg.exploration != 90);
    CHECK(!mzt_ipc_recovery_folder_set(ipc, "/tmp/example"));
    CHECK(st->recovery_folder[0] == '\0');
    CHECK(!mzt_ipc_shuffle(ipc, "library"));
    CHECK(strcmp(st->shuffle_mode, "library") != 0);
    CHECK(!mzt_ipc_fetch_queue_playlist_diff(ipc, false));
    CHECK(!st->diff_loaded && st->diff_added_count == 0);

    mzt_ipc_load_demo_fixture(ipc);
    size_t playlists = st->playlist_count;
    CHECK(mzt_ipc_playlist_create(ipc, "Example list", ""));
    CHECK(st->playlist_count == playlists + 1U);
    CHECK(mzt_ipc_shuffle(ipc, "library"));
    CHECK(strcmp(st->shuffle_mode, "library") == 0);

    mzt_ipc_destroy(ipc);
    return 0;
}
