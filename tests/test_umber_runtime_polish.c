#include "desktop_control.h"
#include "ipc.h"
#include "json.h"
#include "mzt_layout_dsl.h"
#include "mzt_paths.h"
#include "renderer.h"
#include "sha1.h"
#include "sha256.h"
#include "ui_internal.h"
#include "ui_theme.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

static bool peer_drain_raw(int peer, mzt_ipc *ipc, char *out, size_t out_cap) {
    if (out != NULL && out_cap > 0U) out[0] = '\0';
    size_t used = 0U;
    for (int iter = 0; iter < 8; ++iter) {
        if (ipc != NULL) (void)mzt_ipc_poll(ipc, 0);
        struct pollfd pfd = {.fd = peer, .events = POLLIN};
        if (poll(&pfd, 1, 10) <= 0) break;
        char chunk[1024];
        ssize_t n = recv(peer, chunk, sizeof(chunk) - 1U, MSG_DONTWAIT);
        if (n <= 0) break;
        if (out != NULL && out_cap > 1U) {
            size_t avail = out_cap - 1U - used;
            size_t copy = (size_t)n < avail ? (size_t)n : avail;
            memcpy(out + used, chunk, copy);
            used += copy;
            out[used] = '\0';
        }
    }
    return used > 0U;
}

static mzt_json *peer_find_command(const char *wire, const char *command) {
    if (wire == NULL || command == NULL) return NULL;
    const char *line = wire;
    while (*line != '\0') {
        const char *nl = strchr(line, '\n');
        size_t len = nl != NULL ? (size_t)(nl - line) : strlen(line);
        if (len > 0U) {
            mzt_json *obj = mzt_json_parse(line, len);
            if (obj != NULL) {
                const char *cmd = mzt_json_str(mzt_json_get(obj, "command"), "");
                if (strcmp(cmd, command) == 0) return obj;
                mzt_json_free(obj);
            }
        }
        if (nl == NULL) break;
        line = nl + 1;
    }
    return NULL;
}

static bool peer_send_raw(int peer, const char *line) {
    size_t len = strlen(line);
    return send(peer, line, len, MSG_NOSIGNAL) == (ssize_t)len &&
           send(peer, "\n", 1U, MSG_NOSIGNAL) == 1;
}

static bool peer_send_line(int peer, mzt_ipc *ipc, const char *line) {
    if (!peer_send_raw(peer, line)) return false;
    for (int i = 0; i < 6; ++i) {
        (void)mzt_ipc_poll(ipc, 5);
    }
    return true;
}

static bool peer_reply(int peer, mzt_ipc *ipc, uint64_t req_id, const char *body) {
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "{\"request_id\":%llu,%s}", (unsigned long long)req_id, body);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    return peer_send_line(peer, ipc, buf);
}

static int connect_subscribed_peer(mzt_ipc *ipc) {
    int pair[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    char wire[8192];
    CHECK(peer_drain_raw(pair[1], ipc, wire, sizeof(wire)));

    mzt_json *hello = peer_find_command(wire, "hello");
    CHECK(hello != NULL);
    uint64_t hello_id = mzt_json_u64(mzt_json_get(hello, "request_id"), 0ULL);
    mzt_json_free(hello);
    CHECK(peer_reply(pair[1], ipc, hello_id,
                     "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"effect_watermark\":1"));

    mzt_json *sub = peer_find_command(wire, "subscribe");
    if (sub == NULL) {
        CHECK(peer_drain_raw(pair[1], ipc, wire, sizeof(wire)));
        sub = peer_find_command(wire, "subscribe");
    }
    CHECK(sub != NULL);
    uint64_t sub_id = mzt_json_u64(mzt_json_get(sub, "request_id"), 0ULL);
    mzt_json_free(sub);
    CHECK(peer_reply(pair[1], ipc, sub_id,
                     "\"ok\":true,\"subscribed\":true,\"acknowledged_revision\":1"));
    (void)peer_drain_raw(pair[1], ipc, wire, sizeof(wire));
    return pair[1];
}

typedef struct stderr_capture {
    int saved_fd;
    int read_fd;
} stderr_capture;

static void capture_stderr_begin(stderr_capture *cap) {
    fflush(stderr);
    int fds[2] = {-1, -1};
    CHECK(pipe(fds) == 0);
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
    cap->saved_fd = dup(STDERR_FILENO);
    CHECK(cap->saved_fd >= 0);
    CHECK(dup2(fds[1], STDERR_FILENO) >= 0);
    close(fds[1]);
    cap->read_fd = fds[0];
}

static void capture_stderr_end(stderr_capture *cap, char *buf, size_t cap_bytes) {
    fflush(stderr);
    CHECK(dup2(cap->saved_fd, STDERR_FILENO) >= 0);
    close(cap->saved_fd);
    size_t used = 0U;
    if (buf != NULL && cap_bytes > 0U) {
        buf[0] = '\0';
        for (;;) {
            if (used + 1U >= cap_bytes) break;
            ssize_t n = read(cap->read_fd, buf + used, cap_bytes - 1U - used);
            if (n <= 0) break;
            used += (size_t)n;
        }
        buf[used] = '\0';
    }
    close(cap->read_fd);
}

typedef struct shutdown_peer_args {
    int peer_fd;
    uint64_t inflight_ack_id;
    bool fail_shutdown;
    bool saw_unexpected_second_ack;
} shutdown_peer_args;

static void *shutdown_peer_thread(void *raw) {
    shutdown_peer_args *a = (shutdown_peer_args *)raw;
    char buf[4096];
    size_t used = 0U;
    uint64_t shutdown_id = 0ULL;
    for (int iter = 0; iter < 200 && shutdown_id == 0ULL; ++iter) {
        struct pollfd pfd = {.fd = a->peer_fd, .events = POLLIN};
        if (poll(&pfd, 1, 10) <= 0) continue;
        ssize_t n = recv(a->peer_fd, buf + used, sizeof(buf) - 1U - used, MSG_DONTWAIT);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = '\0';
        mzt_json *req = peer_find_command(buf, "runtime-shutdown");
        if (req != NULL) {
            shutdown_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
            mzt_json_free(req);
        }
    }
    if (shutdown_id == 0ULL) return NULL;

    /* Reply shutting-down to the already-inflight ack before finishing runtime-shutdown. */
    if (a->inflight_ack_id > 0ULL) {
        char line[256];
        snprintf(line, sizeof(line),
                 "{\"request_id\":%llu,\"ok\":false,\"code\":\"shutting-down\","
                 "\"error\":\"Runtime is shutting down\"}",
                 (unsigned long long)a->inflight_ack_id);
        (void)peer_send_raw(a->peer_fd, line);
    }

    /* Emit a late library watermark event during shutdown; client must not send a new ack. */
    (void)peer_send_raw(a->peer_fd,
                        "{\"type\":\"delta\",\"domain\":\"library\",\"effect_watermark\":99}");

    /* Give client a brief moment to poll and check that no new ack is emitted. */
    struct pollfd pfd = {.fd = a->peer_fd, .events = POLLIN};
    if (poll(&pfd, 1, 40) > 0) {
        char extra[1024];
        ssize_t n = recv(a->peer_fd, extra, sizeof(extra) - 1U, MSG_DONTWAIT);
        if (n > 0) {
            extra[n] = '\0';
            mzt_json *late_ack = peer_find_command(extra, "ack");
            if (late_ack != NULL) {
                a->saw_unexpected_second_ack = true;
                mzt_json_free(late_ack);
            }
        }
    }

    char reply[256];
    if (a->fail_shutdown) {
        snprintf(reply, sizeof(reply),
                 "{\"request_id\":%llu,\"ok\":false,\"code\":\"busy\","
                 "\"error\":\"Drain failed\"}",
                 (unsigned long long)shutdown_id);
    } else {
        snprintf(reply, sizeof(reply),
                 "{\"request_id\":%llu,\"ok\":true,\"drained\":true,\"clean\":true}",
                 (unsigned long long)shutdown_id);
    }
    (void)peer_send_raw(a->peer_fd, reply);
    return NULL;
}

static void test_shutdown_ack_suppression(void) {
    /* 1. During normal runtime (not shutting down), an ack error MUST still log and surface. */
    {
        mzt_ipc *ipc = mzt_ipc_create();
        CHECK(ipc != NULL);
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        int peer = connect_subscribed_peer(ipc);

        CHECK(peer_send_line(peer, ipc,
                             "{\"type\":\"delta\",\"domain\":\"library\",\"effect_watermark\":5}"));
        char wire[4096];
        CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
        mzt_json *ack_req = peer_find_command(wire, "ack");
        CHECK(ack_req != NULL);
        uint64_t ack_id = mzt_json_u64(mzt_json_get(ack_req, "request_id"), 0ULL);
        mzt_json_free(ack_req);
        CHECK(ack_id > 0ULL);

        uint64_t before_seq = st->notice_seq;
        stderr_capture cap;
        capture_stderr_begin(&cap);
        CHECK(peer_reply(peer, ipc, ack_id,
                         "\"ok\":false,\"code\":\"shutting-down\","
                         "\"error\":\"Runtime is shutting down\""));
        char logged[2048];
        capture_stderr_end(&cap, logged, sizeof(logged));

        CHECK(strstr(logged, "error [ack]: Runtime is shutting down (shutting-down)") != NULL);
        CHECK(st->notice_seq > before_seq);
        CHECK(st->notice_is_error);
        CHECK(strstr(st->last_error, "shutting-down") != NULL);

        close(peer);
        mzt_ipc_destroy(ipc);
    }

    /* 2. During clean shutdown, an inflight ack receiving shutting-down MUST be suppressed. */
    {
        mzt_ipc *ipc = mzt_ipc_create();
        CHECK(ipc != NULL);
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        int peer = connect_subscribed_peer(ipc);

        CHECK(peer_send_line(peer, ipc,
                             "{\"type\":\"delta\",\"domain\":\"library\",\"effect_watermark\":7}"));
        char wire[4096];
        CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
        mzt_json *ack_req = peer_find_command(wire, "ack");
        CHECK(ack_req != NULL);
        uint64_t ack_id = mzt_json_u64(mzt_json_get(ack_req, "request_id"), 0ULL);
        mzt_json_free(ack_req);
        CHECK(ack_id > 0ULL);

        uint64_t before_seq = st->notice_seq;
        shutdown_peer_args args = {
            .peer_fd = peer,
            .inflight_ack_id = ack_id,
            .fail_shutdown = false,
            .saw_unexpected_second_ack = false,
        };
        pthread_t th;
        CHECK(pthread_create(&th, NULL, shutdown_peer_thread, &args) == 0);

        stderr_capture cap;
        capture_stderr_begin(&cap);
        bool clean = mzt_ipc_shutdown_runtime(ipc, 2000);
        char logged[2048];
        capture_stderr_end(&cap, logged, sizeof(logged));
        CHECK(pthread_join(th, NULL) == 0);

        CHECK(clean);
        CHECK(!args.saw_unexpected_second_ack);
        CHECK(strstr(logged, "error [ack]") == NULL);
        CHECK(st->notice_seq == before_seq);
        CHECK(!st->notice_is_error);
        CHECK(st->last_error[0] == '\0');

        close(peer);
        mzt_ipc_destroy(ipc);
    }

    /* 3. A real runtime-shutdown failure MUST still fail and log visibly. */
    {
        mzt_ipc *ipc = mzt_ipc_create();
        CHECK(ipc != NULL);
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        int peer = connect_subscribed_peer(ipc);

        uint64_t before_seq = st->notice_seq;
        shutdown_peer_args args = {
            .peer_fd = peer,
            .inflight_ack_id = 0ULL,
            .fail_shutdown = true,
            .saw_unexpected_second_ack = false,
        };
        pthread_t th;
        CHECK(pthread_create(&th, NULL, shutdown_peer_thread, &args) == 0);

        stderr_capture cap;
        capture_stderr_begin(&cap);
        bool clean = mzt_ipc_shutdown_runtime(ipc, 2000);
        char logged[2048];
        capture_stderr_end(&cap, logged, sizeof(logged));
        CHECK(pthread_join(th, NULL) == 0);

        CHECK(!clean);
        CHECK(strstr(logged, "error [runtime-shutdown]: Drain failed (busy)") != NULL);
        CHECK(st->notice_seq > before_seq);
        CHECK(st->notice_is_error);

        close(peer);
        mzt_ipc_destroy(ipc);
    }
}

static void test_socket_paths(void) {
    char saved_runtime[PATH_MAX] = "";
    const char *orig_runtime = getenv("XDG_RUNTIME_DIR");
    if (orig_runtime != NULL) {
        snprintf(saved_runtime, sizeof(saved_runtime), "%s", orig_runtime);
    }

    /* (a) Short paths stay byte-for-byte unchanged. */
    {
        CHECK(setenv("XDG_RUNTIME_DIR", "/tmp/mzt-short-run", 1) == 0);
        const char *state_dir = "/tmp/mzt-short-profile/state";
        char sha1_hex[41], sha256_hex[65];
        mzt_sha1_hex((const uint8_t *)state_dir, strlen(state_dir), sha1_hex);
        mzt_sha256_hex((const uint8_t *)state_dir, strlen(state_dir), sha256_hex);

        char expected_rt[PATH_MAX], expected_ctl[PATH_MAX];
        snprintf(expected_rt, sizeof(expected_rt), "/tmp/mzt-short-run/muzaiten-%.8s.sock", sha1_hex);
        snprintf(expected_ctl, sizeof(expected_ctl), "/tmp/mzt-short-run/mzt-ctl-%.24s", sha256_hex);

        char got_rt[PATH_MAX], got_ctl[PATH_MAX];
        CHECK(mzt_paths_socket_for_state_dir(state_dir, got_rt, sizeof(got_rt)));
        CHECK(mzt_paths_control_socket_for_state_dir(state_dir, got_ctl, sizeof(got_ctl)));
        CHECK(strcmp(got_rt, expected_rt) == 0);
        CHECK(strcmp(got_ctl, expected_ctl) == 0);
    }

    /* (b) Long profile/runtime root >= 115 bytes falls back identically to C++
     *     and acquires a real desktop control socket in a private 0700 dir. */
    {
        char tmpl[] = "/tmp/mzt-long-root-XXXXXX";
        char *base = mkdtemp(tmpl);
        CHECK(base != NULL);
        char long_run[PATH_MAX], long_state[PATH_MAX];
        snprintf(long_run, sizeof(long_run),
                 "%s/very-long-profile-runtime-segment-0123456789abcdef/"
                 "very-long-profile-runtime-segment-0123456789abcdef",
                 base);
        snprintf(long_state, sizeof(long_state),
                 "%s/very-long-profile-runtime-segment-0123456789abcdef/profile/state",
                 base);
        CHECK(mzt_paths_mkdir_p(long_run, 0700));
        CHECK(mzt_paths_mkdir_p(long_state, 0700));
        CHECK(setenv("XDG_RUNTIME_DIR", long_run, 1) == 0);

        char sha256_hex[65];
        mzt_sha256_hex((const uint8_t *)long_state, strlen(long_state), sha256_hex);
        char expected_dir[128], expected_rt[256], expected_ctl[256];
        snprintf(expected_dir, sizeof(expected_dir), "/tmp/mzt-%llu-%.16s",
                 (unsigned long long)geteuid(), sha256_hex);
        snprintf(expected_rt, sizeof(expected_rt), "%s/r.sock", expected_dir);
        snprintf(expected_ctl, sizeof(expected_ctl), "%s/c.sock", expected_dir);

        char got_rt[PATH_MAX], got_ctl[PATH_MAX];
        CHECK(mzt_paths_socket_for_state_dir(long_state, got_rt, sizeof(got_rt)));
        CHECK(mzt_paths_control_socket_for_state_dir(long_state, got_ctl, sizeof(got_ctl)));
        CHECK(strcmp(got_rt, expected_rt) == 0);
        CHECK(strcmp(got_ctl, expected_ctl) == 0);
        CHECK(strlen(got_rt) <= MZT_MAX_AUTO_SOCKET_PATH_BYTES);
        CHECK(strlen(got_ctl) <= MZT_MAX_AUTO_SOCKET_PATH_BYTES);

        char err[256] = "";
        CHECK(mzt_paths_ensure_socket_dir(got_rt, err, sizeof(err)));
        struct stat st;
        CHECK(lstat(expected_dir, &st) == 0);
        CHECK(S_ISDIR(st.st_mode));
        CHECK(st.st_uid == geteuid());
        CHECK((st.st_mode & 0777) == 0700);

        /* Acquire desktop control socket in a child so atexit cleans up cleanly. */
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            mzt_paths paths;
            memset(&paths, 0, sizeof(paths));
            snprintf(paths.state_dir, sizeof(paths.state_dir), "%s", long_state);
            mzt_desktop_result res = mzt_desktop_acquire(&paths);
            if (res != MZT_DESKTOP_OWNER) _exit(2);
            struct stat sock_st;
            if (lstat(expected_ctl, &sock_st) != 0 || !S_ISSOCK(sock_st.st_mode)) _exit(3);
            exit(0);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

        (void)unlink(expected_rt);
        (void)unlink(expected_ctl);
        (void)rmdir(expected_dir);
    }

    /* (b2) Symlink at the private fallback directory is refused cleanly. */
    {
        const char *fake_state = "/tmp/mzt-symlink-refusal-state-dir";
        char sha256_hex[65];
        mzt_sha256_hex((const uint8_t *)fake_state, strlen(fake_state), sha256_hex);
        char fallback_dir[128], sock_path[256];
        snprintf(fallback_dir, sizeof(fallback_dir), "/tmp/mzt-%llu-%.16s",
                 (unsigned long long)geteuid(), sha256_hex);
        snprintf(sock_path, sizeof(sock_path), "%s/r.sock", fallback_dir);
        (void)unlink(fallback_dir);
        CHECK(symlink("/tmp", fallback_dir) == 0);

        char err[256] = "";
        CHECK(!mzt_paths_ensure_socket_dir(sock_path, err, sizeof(err)));
        CHECK(err[0] != '\0');
        CHECK(unlink(fallback_dir) == 0);
    }

    /* (c) Overlong explicit socket override returns an actionable error without crashing. */
    {
        char overlong[160];
        memset(overlong, 'x', sizeof(overlong));
        memcpy(overlong, "/tmp/", 5U);
        memcpy(overlong + 125U, ".sock", 6U);
        CHECK(strlen(overlong) > MZT_MAX_UNIX_SOCKET_PATH_BYTES);

        char err[256] = "";
        CHECK(!mzt_paths_validate_socket_path(overlong, err, sizeof(err)));
        CHECK(strstr(err, "107") != NULL);

        mzt_ipc *ipc = mzt_ipc_create();
        CHECK(ipc != NULL);
        CHECK(!mzt_ipc_connect(ipc, overlong));
        CHECK(strstr(mzt_ipc_get_state(ipc)->last_error, "107") != NULL);
        mzt_ipc_destroy(ipc);
    }

    if (orig_runtime != NULL) {
        (void)setenv("XDG_RUNTIME_DIR", saved_runtime, 1);
    } else {
        (void)unsetenv("XDG_RUNTIME_DIR");
    }
}

static void check_neutral_gray(uint32_t rgba) {
    uint8_t r = (uint8_t)(rgba & 0xFFU);
    uint8_t g = (uint8_t)((rgba >> 8) & 0xFFU);
    uint8_t b = (uint8_t)((rgba >> 16) & 0xFFU);
    CHECK(r == g && g == b);
}

static void test_dark_theme_and_timebase(void) {
    /* Pins #1 & #2: dark theme chrome surfaces are neutral charcoal anchored on #242424. */
    const mzt_theme *dark = mzt_theme_get(MZT_THEME_DARK);
    CHECK(dark != NULL && dark->is_dark);
    CHECK(dark->window_base == MZT_RGBA(36, 36, 36, 255));
    CHECK(dark->window_base == dark->surface_content);
    check_neutral_gray(dark->window_base);
    check_neutral_gray(dark->chrome_elev);
    check_neutral_gray(dark->status_bg);
    check_neutral_gray(dark->table_header_bg);
    check_neutral_gray(dark->recessed_dark);
    check_neutral_gray(dark->surface_mid);
    check_neutral_gray(dark->popup_bg);
    check_neutral_gray(dark->btn_normal);
    check_neutral_gray(dark->btn_hover);
    check_neutral_gray(dark->btn_border);
    check_neutral_gray(dark->input_bg);
    check_neutral_gray(dark->border_subtle);

    /* Pin #19: mzt_ipc_interpolated_elapsed_sec uses tb_monotonic_at_ms without receive jitter,
     * and clamps sub-30ms backward snaps during steady forward playback. */
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    st->is_playing = true;
    st->has_timebase = true;
    st->tb_position_ms = 10000;
    st->tb_duration_ms = 180000;
    st->tb_rate = 1.0;
    st->tb_monotonic_at_ms = 50000;
    st->tb_received_local_ms = 50045.0; /* 45ms IPC receive jitter */
    snprintf(st->tb_state, sizeof(st->tb_state), "playing");
    double el = mzt_ipc_interpolated_elapsed_sec(st, 50100.0);
    CHECK(fabs(el - 10.100) < 0.001);

    /* Fallback to tb_received_local_ms when tb_monotonic_at_ms is absent (0). */
    st->tb_monotonic_at_ms = 0;
    double el_fb = mzt_ipc_interpolated_elapsed_sec(st, 50100.0);
    CHECK(fabs(el_fb - 10.055) < 0.001);

    /* Sub-30ms backward snap on live playback delta is clamped to non-decreasing. */
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    int64_t now_mono = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    char msg1[512], msg2[512], msg3[512];
    snprintf(msg1, sizeof(msg1),
             "{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{"
             "\"play_instance_id\":\"pi-1\",\"playback\":{\"state\":\"Playing\"},"
             "\"track\":{\"path\":\"/music/a.flac\"},"
             "\"timebase\":{\"position_ms\":20000,\"duration_ms\":180000,\"rate\":1.0,"
             "\"monotonic_at_ms\":%lld,\"state\":\"playing\"}}}",
             (long long)(now_mono - 200));
    CHECK(mzt_ipc_ingest_json_line(ipc, msg1));
    CHECK(st->tb_position_ms == 20000);

    /* 100ms later: old timebase predicts 20100ms, new report says 20085ms (-15ms jitter) -> clamped to 20100. */
    snprintf(msg2, sizeof(msg2),
             "{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{"
             "\"play_instance_id\":\"pi-1\",\"playback\":{\"state\":\"Playing\"},"
             "\"track\":{\"path\":\"/music/a.flac\"},"
             "\"timebase\":{\"position_ms\":20085,\"duration_ms\":180000,\"rate\":1.0,"
             "\"monotonic_at_ms\":%lld,\"state\":\"playing\"}}}",
             (long long)(now_mono - 100));
    CHECK(mzt_ipc_ingest_json_line(ipc, msg2));
    CHECK(st->tb_position_ms == 20100);

    /* Explicit user seek backward (even by 15ms) is NOT clamped. */
    snprintf(msg3, sizeof(msg3),
             "{\"type\":\"delta\",\"domain\":\"playback\",\"changed_keys\":[\"seek\"],\"status\":{"
             "\"play_instance_id\":\"pi-1\",\"playback\":{\"state\":\"Playing\"},"
             "\"track\":{\"path\":\"/music/a.flac\"},"
             "\"timebase\":{\"position_ms\":20085,\"duration_ms\":180000,\"rate\":1.0,"
             "\"monotonic_at_ms\":%lld,\"state\":\"playing\"}}}",
             (long long)(now_mono - 100));
    CHECK(mzt_ipc_ingest_json_line(ipc, msg3));
    CHECK(st->tb_position_ms == 20085);

    mzt_ipc_destroy(ipc);
}

static void test_skin_path_traversal_rejection(void) {
    CHECK(mzt_paths_is_safe_name("classic"));
    CHECK(mzt_paths_is_safe_name("warm-dark_2"));
    const char *bad_names[] = {
        "", ".", "..", "../evil", "../../outside", "/etc/passwd",
        "sub/dir", "sub\\dir", ".hidden", "foo..bar", "bad\nname",
    };
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char out[PATH_MAX];
    for (size_t i = 0U; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i) {
        if (bad_names[i][0] != '\0') {
            CHECK(!mzt_paths_is_safe_name(bad_names[i]));
            mzt_paths_skin_file(&paths, bad_names[i], out, sizeof(out));
            CHECK(out[0] == '\0');
            mzt_paths_named_layout_file(&paths, bad_names[i], out, sizeof(out));
            CHECK(out[0] == '\0');
        }
    }

    mzt_layout_config cfg;
    char err[256] = "";
    const char *bad_dsl_rel =
        "layout version=1 preset=classic theme=dark skin=../evil default-view=library status-bar=yes art-resolution=512\n";
    CHECK(!mzt_layout_dsl_parse(&cfg, bad_dsl_rel, strlen(bad_dsl_rel), "<test>", err, sizeof(err)));
    const char *bad_dsl_abs =
        "layout version=1 preset=classic theme=dark skin=/etc/passwd default-view=library status-bar=yes art-resolution=512\n";
    CHECK(!mzt_layout_dsl_parse(&cfg, bad_dsl_abs, strlen(bad_dsl_abs), "<test>", err, sizeof(err)));

    mzt_layout_apply_preset(&cfg, MZT_PRESET_CLASSIC);
    const char *bad_json = "{\"preset\":\"classic\",\"skin\":\"../evil\"}";
    CHECK(mzt_layout_parse_json(&cfg, bad_json, strlen(bad_json)));
    CHECK(strcmp(cfg.skin_name, "classic") == 0);

    const char *bad_json_abs = "{\"preset\":\"classic\",\"skin\":\"/etc/passwd\"}";
    CHECK(mzt_layout_parse_json(&cfg, bad_json_abs, strlen(bad_json_abs)));
    CHECK(strcmp(cfg.skin_name, "classic") == 0);

    /* UI load/save skin paths reject traversal names and never write outside <config>/skins. */
    char rerr[512] = "";
    mzt_renderer *rnd = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, rerr, sizeof(rerr));
    CHECK(rnd != NULL);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    CHECK(ui != NULL);
    mzt_ui_set_paths(ui, &paths);
    CHECK(!mzt_ui_load_skin_name(ui, "../evil", err, sizeof(err)));
    CHECK(strcmp(ui->layout.skin_name, "classic") == 0);
    snprintf(ui->layout.skin_name, sizeof(ui->layout.skin_name), "../evil");
    CHECK(!mzt_ui_save_skin_to_config(ui, err, sizeof(err)));
    snprintf(ui->layout.skin_name, sizeof(ui->layout.skin_name), "/etc/passwd");
    CHECK(!mzt_ui_save_skin_to_config(ui, err, sizeof(err)));
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(rnd);
}

static void send_shortcut(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev = {0};
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = key;
    ev.key.mod = mod;
    ev.key.down = true;
    (void)mzt_ui_handle_event(ui, &ev, ipc, win);
}

static void test_sheet_toggle_shortcuts(void) {
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char rerr[512] = "";
    mzt_renderer *rnd = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, rerr, sizeof(rerr));
    CHECK(rnd != NULL);
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    mzt_ipc_load_demo_fixture(ipc);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    CHECK(ui != NULL);
    mzt_ui_attach_renderer(ui, rnd);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    umber_frame uf = {0};
    mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &uf);

    CHECK(ui->active_sheet == MZT_SHEET_NONE);
    /* Ctrl+, opens Settings, pressing Ctrl+, again closes Settings. */
    send_shortcut(ui, ipc, NULL, SDLK_COMMA, SDL_KMOD_LCTRL);
    CHECK(ui->active_sheet == MZT_SHEET_SETTINGS && mzt_settings_hosted(ui));
    mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &uf);
    send_shortcut(ui, ipc, NULL, SDLK_COMMA, SDL_KMOD_LCTRL);
    CHECK(ui->active_sheet == MZT_SHEET_NONE && !mzt_settings_hosted(ui));

    /* Ctrl+Shift+A opens Extension Manager, pressing Ctrl+Shift+A again closes it. */
    send_shortcut(ui, ipc, NULL, SDLK_A, (SDL_Keymod)(SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT));
    CHECK(ui->active_sheet == MZT_SHEET_AUTH);
    mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &uf);
    send_shortcut(ui, ipc, NULL, SDLK_A, (SDL_Keymod)(SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT));
    CHECK(ui->active_sheet == MZT_SHEET_NONE);

    /* Direct switching: Settings -> Extension Manager -> Settings -> Closed. */
    send_shortcut(ui, ipc, NULL, SDLK_COMMA, SDL_KMOD_LCTRL);
    CHECK(ui->active_sheet == MZT_SHEET_SETTINGS);
    send_shortcut(ui, ipc, NULL, SDLK_A, (SDL_Keymod)(SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT));
    CHECK(ui->active_sheet == MZT_SHEET_AUTH);
    send_shortcut(ui, ipc, NULL, SDLK_COMMA, SDL_KMOD_LCTRL);
    CHECK(ui->active_sheet == MZT_SHEET_SETTINGS);
    send_shortcut(ui, ipc, NULL, SDLK_COMMA, SDL_KMOD_LCTRL);
    CHECK(ui->active_sheet == MZT_SHEET_NONE);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(rnd);
}

static void test_ipc_disconnect_clears_pending(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    int peer = connect_subscribed_peer(ipc);
    CHECK(mzt_ipc_fetch_queue(ipc, 0, 64, false));
    CHECK(mzt_ipc_queue_window_inflight(ipc, 0));
    char wire[4096];
    (void)peer_drain_raw(peer, ipc, wire, sizeof(wire));
    close(peer);
    (void)mzt_ipc_poll(ipc, 50);
    mzt_conn_state cs = mzt_ipc_get_state(ipc)->conn;
    CHECK(cs == MZT_CONN_DISCONNECTED || cs == MZT_CONN_ERROR);
    CHECK(!mzt_ipc_queue_window_inflight(ipc, 0));
    CHECK(mzt_ipc_drain(ipc, 10));
    mzt_ipc_destroy(ipc);
}

static void test_playback_redraw_pacing(void) {
    /* 240 s across 600 px moves half a pixel every 200 ms. */
    CHECK(fabs(mzt_playback_redraw_ms(10.0, 240000.0, 1.0, 600.0, 16.7) - 200.0) < 0.01);
    CHECK(fabs(mzt_playback_redraw_ms(10.0, 240000.0, 2.0, 600.0, 16.7) - 100.0) < 0.01);
    /* The label turns to the next second at .5, before the bar moves. */
    CHECK(fabs(mzt_playback_redraw_ms(10.4, 240000.0, 1.0, 600.0, 16.7) - 101.0) < 0.01);
    char before[32], after[32];
    mzt_format_duration(10.4, before);
    mzt_format_duration(10.4 + mzt_playback_redraw_ms(10.4, 240000.0, 1.0, 600.0, 16.7) / 1000.0, after);
    CHECK(strcmp(before, "0:10") == 0 && strcmp(after, "0:11") == 0);
    /* Short songs stop at the display rate; long or unknown lengths wait at most 250 ms. */
    CHECK(mzt_playback_redraw_ms(1.0, 5000.0, 1.0, 600.0, 16.7) == 16.7);
    CHECK(mzt_playback_redraw_ms(1.0, 3600000.0, 1.0, 600.0, 16.7) == 250.0);
    CHECK(mzt_playback_redraw_ms(1.0, 0.0, 1.0, 0.0, 16.7) == 250.0);
}

int main(void) {
    test_shutdown_ack_suppression();
    test_socket_paths();
    test_dark_theme_and_timebase();
    test_skin_path_traversal_rejection();
    test_sheet_toggle_shortcuts();
    test_ipc_disconnect_clears_pending();
    test_playback_redraw_pacing();
    return 0;
}
