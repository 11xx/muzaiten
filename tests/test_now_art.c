#include "now_art.h"
#include "ui_internal.h"

#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr)) {                                                                                                 \
            fprintf(stderr, "now art %d: %s\n", __LINE__, #expr);                                                      \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static int peer;
static mzt_ipc *ipc;

static void push(const char *line) {
    CHECK(write(peer, line, strlen(line)) == (ssize_t)strlen(line));
    CHECK(write(peer, "\n", 1) == 1);
    (void)mzt_ipc_poll(ipc, 0);
}

static mzt_json *command(const char *name) {
    char wire[65536];
    (void)mzt_ipc_poll(ipc, 0);
    ssize_t n = recv(peer, wire, sizeof(wire) - 1, MSG_DONTWAIT);
    if (n <= 0) {
        return NULL;
    }
    wire[n] = 0;
    mzt_json *found = NULL;
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        CHECK(doc);
        if (!strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), name)) {
            CHECK(!found);
            found = doc;
        } else {
            mzt_json_free(doc);
        }
    }
    return found;
}

static void page(int offset, const char *tracks) {
    mzt_json *request = command("queue");
    uint64_t id = mzt_json_u64(mzt_json_get(request, "request_id"), 0);
    CHECK(id);
    char line[2048];
    snprintf(line, sizeof(line),
             "{\"request_id\":%llu,\"ok\":true,\"revision\":1,\"offset\":%d,\"total\":2000,\"tracks\":[%s]}",
             (unsigned long long)id, offset, tracks);
    push(line);
    mzt_json_free(request);
}

static void ready(const mzt_json *item, const char *path) {
    char quoted[1024], line[2048];
    CHECK(mzt_json_quote(path, quoted, sizeof(quoted)));
    snprintf(line, sizeof(line),
             "{\"type\":\"artwork-ready\",\"items\":[{\"key\":\"%s\",\"status\":\"ready\","
             "\"content_id\":\"same\",\"tier\":512,\"path\":%s}]}",
             mzt_json_str(mzt_json_get(item, "key"), ""), quoted);
    push(line);
}

int main(void) {
    const char *root = getenv("MUZAITEN_STATE_ROOT");
    char path[384];
    CHECK(root && *root && snprintf(path, sizeof(path), "%s/cover-XXXXXX", root) < (int)sizeof(path));
    int fd = mkstemp(path);
    CHECK(fd >= 0 && !close(fd));
    png_image image = {.version = PNG_IMAGE_VERSION, .format = PNG_FORMAT_RGBA, .width = 1024, .height = 128};
    static unsigned char data[1024 * 128 * 4];
    memset(data, 177, sizeof(data));
    CHECK(png_image_write_to_file(&image, path, 0, data, 0, NULL));
    png_image_free(&image);

    int pair[2];
    ipc = mzt_ipc_create();
    CHECK(ipc && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[1];
    CHECK(mzt_ipc_attach_smoke_socket(ipc, pair[0]));
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    push("{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    push("{\"ok\":true,\"subscribed\":true}");
    push("{\"ok\":true,\"queue_index\":900,\"current_occurrence_id\":\"a\",\"playback\":{\"state\":\"Paused\"},"
         "\"track\":{\"path\":\"/album/0\"}}");
    push("{\"ok\":true,\"revision\":1,\"total\":2000,\"tracks\":[]}");
    push("{\"ok\":true}");
    mzt_ui *ui = mzt_ui_create(NULL);
    mzt_now_art *art = mzt_now_art_create();
    CHECK(ui && art);
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    ui->layout.show_right_queue = false;
    ui->layout.show_right_album_art = false;
    mzt_ui_sync_live_ipc(ui, ipc, 1000);
    mzt_json *sync = command("artwork-sync");
    const mzt_json *items = mzt_json_get(mzt_json_get(sync, "args"), "items");
    CHECK(mzt_json_len(items) == 1 && mzt_json_i64(mzt_json_get(mzt_json_at(items, 0), "tier"), 0) == 64);
    mzt_json_free(sync);

    mzt_now_art_set_visible(art, ui, true);
    mzt_ensure_queue_slice_coverage(ui, ipc);
    page(900, "{\"occurrence_id\":\"a\",\"path\":\"/album/0\"},"
              "{\"occurrence_id\":\"b\",\"path\":\"muzaiten-ext:music/x\",\"extension_connection_id\":\"A\"},"
              "{\"occurrence_id\":\"c\",\"path\":\"muzaiten-ext:music/x\",\"extension_connection_id\":\"B\"},"
              "{\"occurrence_id\":\"d\",\"path\":\"/album/3\"},"
              "{\"occurrence_id\":\"e\",\"path\":\"/album/4\"},"
              "{\"occurrence_id\":\"f\",\"path\":\"/album/5\"}");
    mzt_ui_sync_live_ipc(ui, ipc, 1100);
    sync = command("artwork-sync");
    items = mzt_json_get(mzt_json_get(sync, "args"), "items");
    CHECK(mzt_json_len(items) == GW_TRACKS);
    gw_frame frame = {.count = GW_TRACKS, .revision = 1};
    for (int i = 0; i < GW_TRACKS; ++i) {
        const mzt_track *track = mzt_now_art_track(art, st, i);
        CHECK(track && track->index == 900 + i);
        strcpy(frame.tracks[i].id, track->occurrence_id);
        CHECK(mzt_json_i64(mzt_json_get(mzt_json_at(items, (size_t)i), "tier"), 0) == 512);
    }
    const mzt_json *extension = mzt_json_at(items, 1);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(extension, "source"), ""), "extension"));
    CHECK(!strcmp(mzt_json_str(mzt_json_get(extension, "connection_id"), ""), "A"));
    ready(mzt_json_at(items, 0), path);
    ready(extension, path);
    char pending[512], missing[384];
    snprintf(pending, sizeof(pending),
             "{\"type\":\"artwork-ready\",\"items\":[{\"key\":\"%s\","
             "\"status\":\"pending\",\"content_id\":\"same\"}]}",
             mzt_json_str(mzt_json_get(mzt_json_at(items, 2), "key"), ""));
    push(pending);
    CHECK(snprintf(missing, sizeof(missing), "%s.gone", path) < (int)sizeof(missing));
    ready(mzt_json_at(items, 4), missing);
    CHECK(mzt_ipc_artwork_lookup(st, "/album/4", NULL, NULL));
    ready(mzt_json_at(items, 5), path);
    mzt_json_free(sync);

    CHECK(mzt_ipc_queue_window(ipc, 0, 10));
    page(0, "{\"occurrence_id\":\"elsewhere\",\"path\":\"/elsewhere\"}");
    mzt_ensure_queue_slice_coverage(ui, ipc);
    CHECK(!command("queue") && mzt_now_art_can_move(art, ui, st));
    CHECK(!mzt_now_art_update(art, ui, ipc, &frame));
    for (int i = 0; i < 2000; ++i) {
        if (frame.tracks[0].rgba && frame.tracks[1].rgba && frame.tracks[5].rgba &&
            !mzt_ipc_artwork_lookup(st, "/album/4", NULL, NULL)) {
            break;
        }
        SDL_Delay(1);
        (void)mzt_now_art_update(art, ui, ipc, &frame);
    }
    CHECK(!mzt_ipc_artwork_lookup(st, "/album/4", NULL, NULL) && ui->art_sync_dirty);
    CHECK(frame.tracks[0].rgba && frame.tracks[1].rgba && frame.tracks[5].rgba);
    CHECK(frame.tracks[0].width == 512 && frame.tracks[0].height == 64 && frame.tracks[0].rgba[0] == 177);
    CHECK(frame.tracks[1].image_revision && !frame.tracks[2].rgba && frame.revision == 1);
    CHECK(!mzt_now_art_update(art, ui, ipc, &frame));
    strcpy(frame.tracks[1].id, "wrong");
    CHECK(mzt_now_art_update(art, ui, ipc, &frame) && !frame.tracks[1].rgba);
    strcpy(frame.tracks[1].id, "b");
    CHECK(mzt_ipc_queue_window(ipc, 901, 1));
    page(901, "{\"occurrence_id\":\"b\",\"path\":\"muzaiten-ext:music/x\",\"extension_connection_id\":\"C\"}");
    mzt_ensure_queue_slice_coverage(ui, ipc);
    CHECK(mzt_ipc_queue_window(ipc, 0, 1));
    page(0, "{\"occurrence_id\":\"elsewhere\",\"path\":\"/elsewhere\"}");
    const mzt_track *retained = mzt_now_art_track(art, st, 1);
    CHECK(retained && !strcmp(retained->ext_connection_id, "C"));
    CHECK(!mzt_now_art_update(art, ui, ipc, &frame) && !frame.tracks[1].rgba);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_revision\":2}");
    CHECK(!mzt_now_art_track(art, st, 5) && !mzt_now_art_can_move(art, ui, st));
    CHECK(mzt_now_art_update(art, ui, ipc, &frame) && !frame.tracks[5].rgba && frame.tracks[0].rgba);
    CHECK(mzt_ipc_artwork_handle_update(ipc, "", path, true));
    CHECK(mzt_now_art_update(art, ui, ipc, &frame) && !frame.tracks[0].rgba);

    mzt_now_art_set_visible(art, ui, false);
    CHECK(!ui->now_queue && !mzt_now_art_track(art, st, 0));
    mzt_ui_sync_live_ipc(ui, ipc, 1200);
    sync = command("artwork-sync");
    items = mzt_json_get(mzt_json_get(sync, "args"), "items");
    CHECK(mzt_json_len(items) == 1 && mzt_json_i64(mzt_json_get(mzt_json_at(items, 0), "tier"), 0) == 64);
    ready(mzt_json_at(items, 0), path);
    mzt_now_art_set_visible(art, ui, true);
    CHECK(!mzt_now_art_update(art, ui, ipc, &frame) && !frame.tracks[0].rgba);
    uint64_t generation = st->current_artwork_generation;
    push("{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"track\":{"
         "\"path\":\"/album/0\",\"release_id\":\"another\"}}}");
    ready(mzt_json_at(items, 0), path);
    CHECK(st->current_artwork_generation != generation && !*st->current_artwork_path);
    CHECK(!mzt_now_art_update(art, ui, ipc, &frame) && !frame.tracks[0].rgba && !frame.tracks[0].image_revision);
    mzt_json_free(sync);
    mzt_now_art_destroy(art);
    CHECK(!ui->now_queue);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    CHECK(!unlink(path));
    puts("Now Playing artwork passed");
    return 0;
}
