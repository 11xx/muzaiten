#include "ipc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "Visualizer IPC line %d failed %s\n", __LINE__, #condition);                               \
            abort();                                                                                                   \
        }                                                                                                              \
    } while (0)

static mzt_json *command(int peer, const char *expected) {
    char line[2048];
    size_t len = 0;
    do {
        CHECK(len < sizeof line && recv(peer, line + len, 1, MSG_DONTWAIT) == 1);
    } while (line[len++] != '\n');
    mzt_json *request = mzt_json_parse(line, len);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), expected));
    return request;
}

static void quiet(int peer) {
    char byte;
    CHECK(recv(peer, &byte, 1, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

static int start(mzt_ipc *ipc, bool supported) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    int peer = pair[1];
    const char *names[] = {"hello", "subscribe", "status", "queue", "diagnostic-status"};
    const char *fields[] = {
        supported ? "\"protocol_version\":2,\"multiplexed_requests\":true,\"v2_capabilities\":[\"playback-spectrum\"]"
                  : "\"protocol_version\":2,\"multiplexed_requests\":true",
        "\"subscribed\":true",
        "\"generation\":\"gen\",\"incarnation\":3,\"current_occurrence_id\":\"one\",\"play_instance_id\":\"live\","
        "\"play_instance_state\":\"audible\",\"playback\":{\"state\":\"Playing\"}",
        "\"tracks\":[]",
        "\"ipc\":{}",
    };
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i) {
        mzt_json *request = command(peer, names[i]);
        unsigned long long id = mzt_json_u64(mzt_json_get(request, "request_id"), 0);
        CHECK(id && dprintf(peer, "{\"request_id\":%llu,\"ok\":true,%s}\n", id, fields[i]) > 0);
        mzt_json_free(request);
    }
    CHECK(mzt_ipc_poll(ipc, 0) && mzt_ipc_wait_ready(ipc, 0));
    return peer;
}

static void frame(mzt_ipc *ipc, int peer, const char *id, unsigned sequence, const char *first) {
    CHECK(dprintf(peer,
                  "{\"request_id\":\"%s\",\"ok\":true,\"available\":true,\"occurrence_id\":\"one\","
                  "\"play_instance_id\":\"live\",\"sequence\":%u,\"level\":0,\"peak\":0,"
                  "\"bands\":[%s,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]}\n",
                  id, sequence, first) > 0);
    CHECK(!mzt_ipc_poll(ipc, 0));
}

static void take_id(int peer, char id[32]) {
    mzt_json *request = command(peer, "playback-spectrum");
    const mzt_json *args = mzt_json_get(request, "args");
    CHECK(!strcmp(mzt_json_str(mzt_json_get(args, "occurrence_id"), ""), "one"));
    CHECK(!strcmp(mzt_json_str(mzt_json_get(args, "play_instance_id"), ""), "live"));
    CHECK(!strcmp(mzt_json_str(mzt_json_get(request, "store_generation"), ""), "gen"));
    CHECK(mzt_json_u64(mzt_json_get(request, "incarnation"), 0) == 3);
    CHECK(mzt_json_u64(mzt_json_get(request, "not_after_ms"), 0) > 0);
    const char *value = mzt_json_str(mzt_json_get(request, "request_id"), "");
    CHECK(value[0] && strlen(value) < 32);
    memcpy(id, value, strlen(value) + 1);
    mzt_json_free(request);
}

static unsigned long long command_id(int peer, const char *name) {
    mzt_json *request = command(peer, name);
    unsigned long long id = mzt_json_u64(mzt_json_get(request, "request_id"), 0);
    mzt_json_free(request);
    CHECK(id);
    return id;
}

static void queue_guard(mzt_ipc *ipc, int peer) {
    CHECK(!mzt_ipc_queue_mutation_pending(ipc));
    CHECK(mzt_ipc_queue_append_path(ipc, "/fixture/track.wav"));
    CHECK(mzt_ipc_queue_mutation_pending(ipc));
    unsigned long long id = command_id(peer, "queue-append");
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true}\n", id) > 0);
    CHECK(mzt_ipc_poll(ipc, 0) && mzt_ipc_queue_mutation_pending(ipc));
    id = command_id(peer, "queue");
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true,\"tracks\":[]}\n", id) > 0);
    CHECK(mzt_ipc_poll(ipc, 0) && !mzt_ipc_queue_mutation_pending(ipc));
    CHECK(mzt_ipc_next(ipc) && mzt_ipc_queue_mutation_pending(ipc));
    id = command_id(peer, "next");
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true}\n", id) > 0);
    CHECK(mzt_ipc_poll(ipc, 0) && !mzt_ipc_queue_mutation_pending(ipc));
}

/* Fail just the first allocation for a preference read on a live connection.
 * Jump forward to verify retry timing without a sleep. */
static bool fail_one_buffer;
static time_t advance_clock;
void *__real_realloc(void *ptr, size_t bytes);
void *__wrap_realloc(void *ptr, size_t bytes) {
    if (fail_one_buffer) {
        fail_one_buffer = false;
        errno = ENOMEM;
        return NULL;
    }
    return __real_realloc(ptr, bytes);
}
int __real_clock_gettime(clockid_t id, struct timespec *stamp);
int __wrap_clock_gettime(clockid_t id, struct timespec *stamp) {
    int status = __real_clock_gettime(id, stamp);
    if (!status && id == CLOCK_MONOTONIC) {
        stamp->tv_sec += advance_clock;
    }
    return status;
}

static void retry_like(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    int peer = start(ipc, true);
    CHECK(mzt_ipc_ingest_json_line(
        ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
             "\"status\":{\"portable_annotations\":true,\"track\":{\"path\":\"/fixture/song.flac\","
             "\"recording_id\":\"recording_1\"},\"current_occurrence_id\":\"one\","
             "\"play_instance_id\":\"live\",\"playback\":{\"state\":\"Playing\"}}}"));
    const mzt_ipc_state *s = mzt_ipc_get_state(ipc);
    CHECK(s->portable_annotations && mzt_ipc_has_active_track(s));
    quiet(peer);
    fail_one_buffer = true;
    bool liked = false;
    CHECK(!mzt_ipc_now_preference(ipc, true, &liked));
    CHECK(!fail_one_buffer && s->conn == MZT_CONN_CONNECTED);
    CHECK(!mzt_ipc_now_preference(ipc, true, &liked));
    quiet(peer);
    ++advance_clock;
    CHECK(!mzt_ipc_now_preference(ipc, true, &liked));
    CHECK(s->workflows[MZT_WORKFLOW_NOW_PREFERENCE].pending);
    unsigned long long id = command_id(peer, "personal-annotation-inspect");
    CHECK(dprintf(peer,
                  "{\"request_id\":%llu,\"ok\":true,\"recording\":\"recording_1\","
                  "\"preference\":{\"conflict\":false,\"values\":[{\"state\":\"set\",\"value\":\"like\"}],"
                  "\"heads\":[\"one\"]}}\n",
                  id) > 0);
    (void)mzt_ipc_poll(ipc, 0);
    CHECK(mzt_ipc_now_preference(ipc, true, &liked) && liked);
    quiet(peer);
    fail_one_buffer = true;
    CHECK(!mzt_ipc_now_set_like(ipc, false) && !fail_one_buffer);
    ++advance_clock;
    CHECK(mzt_ipc_now_preference(ipc, true, &liked) && liked);
    quiet(peer);
    CHECK(!mzt_ipc_now_preference(ipc, false, NULL));
    fail_one_buffer = true;
    CHECK(!mzt_ipc_now_preference(ipc, true, &liked) && !fail_one_buffer);
    ++advance_clock;
    CHECK(!mzt_ipc_now_preference(ipc, false, NULL));
    quiet(peer);
    close(peer);
    mzt_ipc_destroy(ipc);
}

static void tiny_seek(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    int peer = start(ipc, false);
    const mzt_ipc_state *s = mzt_ipc_get_state(ipc);
    uint64_t before = s->seek_generation;
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"changed_keys\":[\"seek\"],\"status\":{\"timebase\":"
                                        "{\"position_ms\":2000,\"rate\":1,\"state\":\"playing\"}}}"));
    CHECK(s->seek_generation == before + 1);
    const char *anchor =
        "{\"type\":\"delta\",\"domain\":\"playback\",\"changed_keys\":[\"timebase\"],\"status\":{\"timebase\":"
        "{\"position_ms\":2001,\"monotonic_at_ms\":1000,\"rate\":1,\"state\":\"playing\"}}}";
    CHECK(mzt_ipc_ingest_json_line(ipc, anchor));
    CHECK(s->seek_generation == before + 2);
    CHECK(mzt_ipc_ingest_json_line(ipc, anchor));
    CHECK(s->seek_generation == before + 2);
    /* Returning to the same millisecond later changes the trajectory. */
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"changed_keys\":[\"timebase\"],\"status\":{\"timebase\":"
                                        "{\"position_ms\":2001,\"monotonic_at_ms\":1300,\"rate\":1,\"state\":\"playing\"}}}"));
    CHECK(s->seek_generation == before + 3);
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"changed_keys\":[\"timebase\"],\"status\":{\"timebase\":"
                                        "{\"position_ms\":2012,\"monotonic_at_ms\":1311,\"rate\":0,\"state\":\"paused\"}}}"));
    CHECK(s->seek_generation == before + 3);
    close(peer);
    mzt_ipc_destroy(ipc);
}

int main(void) {
    struct timespec stamp;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &stamp) == 0);
    double now = (double)stamp.tv_sec * 1000 + (double)stamp.tv_nsec / 1000000;
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *s = mzt_ipc_get_state(ipc);
    int peer = start(ipc, false);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now, true));
    quiet(peer);
    close(peer);
    CHECK(mzt_ipc_poll(ipc, 0));

    peer = start(ipc, true);
    char id[32];
    CHECK(!mzt_ipc_visualizer_tick(ipc, now, false));
    quiet(peer);
    uint64_t version = s->state_version;
    CHECK(!mzt_ipc_visualizer_tick(ipc, now, true));
    take_id(peer, id);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 40, true));
    quiet(peer);
    CHECK(mzt_ipc_drain(ipc, 0) && !mzt_ipc_queue_mutation_pending(ipc));
    frame(ipc, peer, id, 1, "0.5");
    CHECK(mzt_ipc_visualizer_tick(ipc, now + 41, true));
    CHECK(s->visualizer_available && s->visualizer_bands[0] == 0.5f && s->visualizer_sequence == 1);
    CHECK(s->state_version == version && !s->startup_reply_invalid);
    take_id(peer, id);
    frame(ipc, peer, id, 2, "0");
    CHECK(mzt_ipc_visualizer_tick(ipc, now + 74, true));
    CHECK(s->visualizer_available && s->visualizer_bands[0] == 0);
    quiet(peer);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 75, true));
    take_id(peer, id);
    frame(ipc, peer, id, 2, "1");
    CHECK(mzt_ipc_visualizer_tick(ipc, now + 300, true));
    CHECK(!s->visualizer_available && !s->visualizer_sequence);
    take_id(peer, id);
    frame(ipc, peer, id, 3, "1.1");
    CHECK(!s->visualizer_available);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 410, true));
    take_id(peer, id);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 420, false));
    frame(ipc, peer, id, 4, "1");
    CHECK(!s->visualizer_available);
    quiet(peer);

    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 450, true));
    take_id(peer, id);
    CHECK(mzt_ipc_seek_ms(ipc, 2000));
    mzt_json *seek = command(peer, "seek");
    frame(ipc, peer, id, 5, "1");
    CHECK(!s->visualizer_available && !mzt_ipc_drain(ipc, 0));
    unsigned long long seek_id = mzt_json_u64(mzt_json_get(seek, "request_id"), 0);
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true}\n", seek_id) > 0);
    mzt_json_free(seek);
    CHECK(mzt_ipc_poll(ipc, 0) && mzt_ipc_drain(ipc, 0));

    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 490, true));
    take_id(peer, id);
    CHECK(dprintf(peer, "{\"request_id\":\"%s\",\"ok\":false,\"error\":\"unsupported\"}\n", id) > 0);
    CHECK(!mzt_ipc_poll(ipc, 0) && !s->last_error[0] && !s->notice_seq);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 530, true));
    quiet(peer);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 1500, true));
    take_id(peer, id);
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"changed_keys\":[\"timebase\"]}"));
    frame(ipc, peer, id, 6, "1");
    CHECK(!s->visualizer_available);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 1540, true));
    take_id(peer, id);
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"status\":{\"generation\":\"other\"}}"));
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"status\":{\"generation\":\"gen\"}}"));
    frame(ipc, peer, id, 6, "1");
    CHECK(!s->visualizer_available);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 1580, true));
    take_id(peer, id);
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"status\":{\"current_occurrence_id\":\"two\"}}"));
    frame(ipc, peer, id, 6, "1");
    CHECK(!s->visualizer_available);
    CHECK(mzt_ipc_ingest_json_line(ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
                                        "\"status\":{\"playback\":{\"state\":\"Paused\"}}}"));
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 1600, true));
    quiet(peer);
    close(peer);
    CHECK(mzt_ipc_poll(ipc, 0));
    peer = start(ipc, true);
    queue_guard(ipc, peer);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 1700, true));
    take_id(peer, id);
    frame(ipc, peer, id, 7, "1");
    CHECK(s->visualizer_available);
    CHECK(mzt_ipc_visualizer_tick(ipc, now + 1740, true));
    take_id(peer, id);
    CHECK(dprintf(peer, "{\"request_id\":\"%s\",\"ok\":false,\"code\":\"command-expired\"}\n", id) > 0);
    CHECK(!mzt_ipc_poll(ipc, 0) && !s->visualizer_available);
    CHECK(mzt_ipc_visualizer_tick(ipc, now + 1800, true));
    quiet(peer);
    CHECK(!mzt_ipc_visualizer_tick(ipc, now + 1840, true));
    take_id(peer, id);
    frame(ipc, peer, id, 8, "0.4");
    CHECK(s->visualizer_available && s->visualizer_sequence == 8);
    CHECK(mzt_ipc_visualizer_tick(ipc, now + 1880, true));
    take_id(peer, id);
    close(peer);
    CHECK(mzt_ipc_poll(ipc, 0));
    CHECK(!s->visualizer_available && !s->visualizer_sequence && !s->visualizer_bands[0]);
    peer = start(ipc, true);
    (void)mzt_ipc_visualizer_tick(ipc, now + 1920, true);
    take_id(peer, id);
    frame(ipc, peer, id, 1, "0.35");
    CHECK(s->visualizer_available && s->visualizer_sequence == 1 && s->visualizer_bands[0] == 0.35f);
    close(peer);
    mzt_ipc_destroy(ipc);
    tiny_seek();
    retry_like();
    return 0;
}
