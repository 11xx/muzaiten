#include "ipc.h"
#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef enum req_kind {
    REQ_HELLO = 1,
    REQ_SUBSCRIBE,
    REQ_STATUS,
    REQ_QUEUE,
    REQ_SEARCH,
    REQ_SEARCH_V2,
    REQ_DIAG,
    REQ_SYNC,
    REQ_ACK,
    REQ_ACTION,
    REQ_UNDO_REDO,
    REQ_REPEAT,
    REQ_SHUFFLE,
    REQ_LIB_ARTISTS,
    REQ_LIB_ALBUMS,
    REQ_LIB_TRACKS,
    REQ_TRACK_DETAILS,
    REQ_ARTWORK_LOCAL,
    REQ_ARTWORK_CURRENT,
    REQ_ARTWORK_EXT,
    REQ_PLAYLISTS_LIST,
    REQ_QUEUE_SNAPSHOTS,
    REQ_PLAYLIST_TRACKS,
    REQ_SNAPSHOT_TRACKS,
    REQ_PLAYLIST_MUTATE,
    REQ_FILES_ROOTS,
    REQ_FILES_LIST,
    REQ_HISTORY_LIST,
    REQ_HISTORY_STATS,
    REQ_SCROBBLERS_STATUS,
    REQ_RADIO_STATUS,
    REQ_EXTENSIONS_LIST,
    REQ_EXT_CAT_OPEN,
    REQ_EXT_CAT_BROWSE,
    REQ_EXT_CAT_DETAIL,
    REQ_EXT_ACCOUNTS,
    REQ_RUNTIME_SHUTDOWN,
} req_kind;

typedef struct pending_req {
    req_kind kind;
    int req_offset;
    int req_limit;
    int64_t aux_id;
    char aux_key[384];
    char aux_str[128];
} pending_req;

enum {
    PENDING_CAP = 512,
    READER_Q_CAP = 64,
    MAX_ART_INFLIGHT = 4,
};

typedef struct queued_reader_req {
    char *line;
    req_kind kind;
    int req_offset;
    int req_limit;
    int64_t aux_id;
    char aux_key[384];
    char aux_str[128];
} queued_reader_req;

struct mzt_ipc {
    int fd;
    mzt_ipc_state st;
    uint64_t next_command_id;

    char *rx_buf;
    size_t rx_len;
    size_t rx_cap;

    char *tx_buf;
    size_t tx_len;
    size_t tx_off;
    size_t tx_cap;

    pending_req pending[PENDING_CAP];
    size_t pending_head;
    size_t pending_count;
    int art_inflight;

    /* 1-in-flight serializer for LibraryReader-backed runtime IPC v2 queries. */
    queued_reader_req reader_q[READER_Q_CAP];
    size_t reader_q_head;
    size_t reader_q_count;
    bool reader_inflight;

    bool queue_refresh_needed;
    bool queue_slice_inflight;
    int queue_slice_req_offset;
    int queue_slice_req_limit;
    uint64_t queue_slice_req_rev;
    int last_slice_offset;
    int last_slice_limit;
    bool last_slice_around_current;

    pid_t spawned_runtime_pid;
    bool shutdown_reply_done;

    /* Demo mode local undo stack snapshot (single-level toggle for offline smoke). */
    int demo_undo_index;
    bool demo_has_undo;
    bool demo_has_redo;
};

static pid_t g_spawned_runtime_pid = 0;

static double ipc_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1U;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {
    }
}

bool mzt_ipc_resolve_socket_paths(const char *explicit_socket, const mzt_paths *paths,
                                  char *out_path, size_t out_cap) {
    if (out_path == NULL || out_cap == 0U) return false;
    out_path[0] = '\0';
    if (explicit_socket != NULL && explicit_socket[0] != '\0') {
        copy_str(out_path, out_cap, explicit_socket);
        return true;
    }
    if (paths != NULL && paths->runtime_socket[0] != '\0') {
        copy_str(out_path, out_cap, paths->runtime_socket);
        return true;
    }
    mzt_paths resolved;
    if (!mzt_paths_resolve(NULL, &resolved)) return false;
    copy_str(out_path, out_cap, resolved.runtime_socket);
    return out_path[0] != '\0';
}

bool mzt_ipc_resolve_socket(const char *explicit_socket, const char *explicit_state_root,
                            char *out_path, size_t out_cap) {
    if (out_path == NULL || out_cap == 0U) return false;
    out_path[0] = '\0';
    if (explicit_socket != NULL && explicit_socket[0] != '\0') {
        copy_str(out_path, out_cap, explicit_socket);
        return true;
    }
    mzt_paths_cli cli;
    memset(&cli, 0, sizeof(cli));
    cli.state_root = explicit_state_root;
    mzt_paths resolved;
    if (!mzt_paths_resolve(&cli, &resolved)) return false;
    copy_str(out_path, out_cap, resolved.runtime_socket);
    return out_path[0] != '\0';
}

typedef enum runtime_probe_status {
    PROBE_DOWN = 0,
    PROBE_STARTING,
    PROBE_READY,
} runtime_probe_status;

static runtime_probe_status probe_runtime_info(const char *sock_path, int timeout_ms) {
    if (sock_path == NULL || sock_path[0] == '\0') return PROBE_DOWN;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return PROBE_DOWN;
    copy_str(addr.sun_path, sizeof(addr.sun_path), sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return PROBE_DOWN;

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    int cr = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (cr != 0 && errno != EINPROGRESS) {
        close(fd);
        return PROBE_DOWN;
    }
    if (cr != 0) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
        if (poll(&pfd, 1, timeout_ms) <= 0) {
            close(fd);
            return PROBE_DOWN;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return PROBE_DOWN;
        }
    }

    static const char req[] = "{\"command\":\"runtime-info\",\"args\":{}}\n";
    size_t sent = 0U;
    size_t rlen = sizeof(req) - 1U;
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (sent < rlen) {
        ssize_t n = write(fd, req + sent, rlen - sent);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int rem = (int)(deadline - ipc_now_ms());
            if (rem <= 0) {
                close(fd);
                return PROBE_DOWN;
            }
            struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
            if (poll(&pfd, 1, rem) <= 0) {
                close(fd);
                return PROBE_DOWN;
            }
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            close(fd);
            return PROBE_DOWN;
        }
    }

    char buf[4096];
    size_t got = 0U;
    for (;;) {
        char *nl = (char *)memchr(buf, '\n', got);
        if (nl != NULL) {
            size_t line_len = (size_t)(nl - buf);
            close(fd);
            mzt_json *doc = mzt_json_parse(buf, line_len);
            if (doc == NULL) return PROBE_DOWN;
            bool ok = mzt_json_bool(mzt_json_get(doc, "ok"), false);
            bool complete = mzt_json_bool(mzt_json_get(doc, "startup_complete"), false);
            mzt_json_free(doc);
            if (ok && complete) return PROBE_READY;
            if (ok) return PROBE_STARTING;
            return PROBE_DOWN;
        }
        if (got >= sizeof(buf) - 1U) {
            close(fd);
            return PROBE_DOWN;
        }
        int rem = (int)(deadline - ipc_now_ms());
        if (rem <= 0) {
            close(fd);
            return PROBE_DOWN;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, rem) <= 0) {
            close(fd);
            return PROBE_DOWN;
        }
        ssize_t n = read(fd, buf + got, sizeof(buf) - 1U - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            close(fd);
            return PROBE_DOWN;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            continue;
        } else {
            close(fd);
            return PROBE_DOWN;
        }
    }
}

static bool spawn_runtime_detached(const char *bin_path, const mzt_paths_cli *cli,
                                   pid_t *out_grand_pid, char *err, size_t err_cap) {
    if (out_grand_pid != NULL) *out_grand_pid = 0;
    char *argv[20];
    int argc = 0;
    argv[argc++] = (char *)bin_path;
    if (cli != NULL) {
        if (cli->state_root != NULL && cli->state_root[0] != '\0') {
            argv[argc++] = "--state-root";
            argv[argc++] = (char *)cli->state_root;
        }
        if (cli->data_dir != NULL && cli->data_dir[0] != '\0') {
            argv[argc++] = "--data-dir";
            argv[argc++] = (char *)cli->data_dir;
        }
        if (cli->state_dir != NULL && cli->state_dir[0] != '\0') {
            argv[argc++] = "--state-dir";
            argv[argc++] = (char *)cli->state_dir;
        }
        if (cli->cache_dir != NULL && cli->cache_dir[0] != '\0') {
            argv[argc++] = "--cache-dir";
            argv[argc++] = (char *)cli->cache_dir;
        }
        if (cli->config_dir != NULL && cli->config_dir[0] != '\0') {
            argv[argc++] = "--config-dir";
            argv[argc++] = (char *)cli->config_dir;
        }
        if (cli->dev_state) {
            argv[argc++] = "--dev-state";
        }
    }
    argv[argc] = NULL;

    int pid_pipe[2] = {-1, -1};
    bool has_pipe = (pipe(pid_pipe) == 0);
    if (has_pipe) {
        (void)fcntl(pid_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pid_pipe[1], F_SETFD, FD_CLOEXEC);
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (has_pipe) {
            close(pid_pipe[0]);
            close(pid_pipe[1]);
        }
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "fork() failed while starting muzaiten-runtime: %s", strerror(errno));
        }
        return false;
    }
    if (pid == 0) {
        /* Double-fork so the runtime daemon is reparented cleanly without leaving zombies. */
        if (has_pipe) close(pid_pipe[0]);
        (void)setsid();
        pid_t grand = fork();
        if (grand < 0) {
            if (has_pipe) close(pid_pipe[1]);
            _exit(127);
        }
        if (grand > 0) {
            if (has_pipe) {
                ssize_t wr = write(pid_pipe[1], &grand, sizeof(grand));
                (void)wr;
                close(pid_pipe[1]);
            }
            _exit(0);
        }
        if (has_pipe) close(pid_pipe[1]);

        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            (void)dup2(null_fd, STDIN_FILENO);
            (void)dup2(null_fd, STDOUT_FILENO);
            (void)dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO) close(null_fd);
        }
        execv(bin_path, argv);
        _exit(127);
    }

    if (has_pipe) close(pid_pipe[1]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (has_pipe) {
        pid_t grand = 0;
        ssize_t rd = read(pid_pipe[0], &grand, sizeof(grand));
        close(pid_pipe[0]);
        if (rd == (ssize_t)sizeof(grand) && grand > 0 && out_grand_pid != NULL) {
            *out_grand_pid = grand;
        }
    }
    return true;
}

bool mzt_ipc_ensure_runtime(const mzt_paths *paths, const mzt_paths_cli *cli,
                            int timeout_ms, char *err, size_t err_cap) {
    if (paths == NULL || paths->runtime_socket[0] == '\0') {
        if (err != NULL && err_cap > 0U) copy_str(err, err_cap, "missing runtime socket path");
        return false;
    }
    if (timeout_ms <= 0) timeout_ms = 10000;

    runtime_probe_status st = probe_runtime_info(paths->runtime_socket, 250);
    if (st == PROBE_READY) return true;

    if (st == PROBE_DOWN) {
        char bin_path[PATH_MAX];
        if (!mzt_paths_find_runtime_binary(bin_path, sizeof(bin_path))) {
            if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "could not locate muzaiten-runtime executable");
            }
            return false;
        }
        pid_t grand_pid = 0;
        if (!spawn_runtime_detached(bin_path, cli, &grand_pid, err, err_cap)) {
            return false;
        }
        g_spawned_runtime_pid = grand_pid;
    }

    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (ipc_now_ms() < deadline) {
        sleep_ms(25);
        st = probe_runtime_info(paths->runtime_socket, 250);
        if (st == PROBE_READY) return true;
    }

    if (err != NULL && err_cap > 0U) {
        snprintf(err, err_cap, "timed out waiting %d ms for muzaiten-runtime on %s",
                 timeout_ms, paths->runtime_socket);
    }
    return false;
}

static bool send_json_line(mzt_ipc *c, const char *line, req_kind kind, int req_offset, int req_limit);

bool mzt_ipc_owns_runtime(const mzt_ipc *c) {
    if (c == NULL || c->st.conn == MZT_CONN_DEMO) return false;
    return (c->spawned_runtime_pid > 0) || (g_spawned_runtime_pid > 0);
}

int mzt_ipc_fd(const mzt_ipc *c) {
    return c != NULL ? c->fd : -1;
}

bool mzt_ipc_shutdown_runtime(mzt_ipc *c, int timeout_ms) {
    if (c == NULL || c->st.conn == MZT_CONN_DEMO) return false;
    if (timeout_ms <= 0) timeout_ms = 3000;
    pid_t rpid = c->spawned_runtime_pid > 0 ? c->spawned_runtime_pid : g_spawned_runtime_pid;

    c->shutdown_reply_done = false;
    bool sent = false;
    if (c->fd >= 0) {
        sent = send_json_line(c, "{\"command\":\"runtime-shutdown\",\"args\":{\"wait\":true}}",
                              REQ_RUNTIME_SHUTDOWN, 0, 0);
    }
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (sent && c->fd >= 0 && !c->shutdown_reply_done) {
        double rem = deadline - ipc_now_ms();
        if (rem <= 0.0) break;
        int step = rem > 25.0 ? 25 : (int)rem;
        if (step < 1) step = 1;
        mzt_ipc_poll(c, step);
    }
    bool clean_ok = c->shutdown_reply_done || (sent && c->fd < 0);
    if (!clean_ok && rpid > 0 && kill(rpid, 0) == 0) {
        (void)kill(rpid, SIGTERM);
    }
    c->spawned_runtime_pid = 0;
    g_spawned_runtime_pid = 0;
    return clean_ok;
}

static bool push_pending_full(mzt_ipc *c, req_kind kind, int offset, int limit,
                              int64_t aux_id, const char *aux_key, const char *aux_str) {
    if (c->pending_count >= PENDING_CAP) return false;
    size_t idx = (c->pending_head + c->pending_count) % PENDING_CAP;
    pending_req *pr = &c->pending[idx];
    memset(pr, 0, sizeof(*pr));
    pr->kind = kind;
    pr->req_offset = offset;
    pr->req_limit = limit;
    pr->aux_id = aux_id;
    copy_str(pr->aux_key, sizeof(pr->aux_key), aux_key);
    copy_str(pr->aux_str, sizeof(pr->aux_str), aux_str);
    c->pending_count++;
    return true;
}

static bool pop_pending(mzt_ipc *c, pending_req *out) {
    if (c->pending_count == 0U) return false;
    *out = c->pending[c->pending_head];
    c->pending_head = (c->pending_head + 1U) % PENDING_CAP;
    c->pending_count--;
    return true;
}

static bool flush_tx(mzt_ipc *c) {
    if (c->fd < 0) return false;
    while (c->tx_off < c->tx_len) {
        ssize_t n = write(c->fd, c->tx_buf + c->tx_off, c->tx_len - c->tx_off);
        if (n > 0) {
            c->tx_off += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC write error: %s", strerror(errno));
            c->st.conn = MZT_CONN_ERROR;
            c->queue_slice_inflight = false;
            c->st.lib_artists_loading = false;
            c->st.lib_albums_loading = false;
            c->st.lib_tracks_loading = false;
            close(c->fd);
            c->fd = -1;
            return false;
        }
    }
    if (c->tx_off == c->tx_len) {
        c->tx_off = 0U;
        c->tx_len = 0U;
    } else if (c->tx_off > 4096U) {
        memmove(c->tx_buf, c->tx_buf + c->tx_off, c->tx_len - c->tx_off);
        c->tx_len -= c->tx_off;
        c->tx_off = 0U;
    }
    return true;
}

static bool is_reader_req(req_kind kind) {
    switch (kind) {
    case REQ_LIB_ARTISTS:
    case REQ_LIB_ALBUMS:
    case REQ_LIB_TRACKS:
    case REQ_TRACK_DETAILS:
    case REQ_PLAYLISTS_LIST:
    case REQ_PLAYLIST_TRACKS:
    case REQ_SNAPSHOT_TRACKS:
    case REQ_PLAYLIST_MUTATE:
    case REQ_FILES_LIST:
    case REQ_HISTORY_LIST:
    case REQ_HISTORY_STATS:
    case REQ_SCROBBLERS_STATUS:
        return true;
    default:
        return false;
    }
}

static void clear_reader_queue(mzt_ipc *c) {
    while (c->reader_q_count > 0U) {
        free(c->reader_q[c->reader_q_head].line);
        c->reader_q[c->reader_q_head].line = NULL;
        c->reader_q_head = (c->reader_q_head + 1U) % READER_Q_CAP;
        c->reader_q_count--;
    }
    c->reader_q_head = 0U;
    c->reader_inflight = false;
}

static bool send_json_line_now(mzt_ipc *c, const char *line, req_kind kind, int req_offset,
                               int req_limit, int64_t aux_id, const char *aux_key,
                               const char *aux_str) {
    if (c->fd < 0) return false;
    size_t len = strlen(line);
    size_t need = c->tx_len + len + 1U;
    if (need > c->tx_cap) {
        size_t ncap = c->tx_cap == 0U ? 4096U : c->tx_cap * 2U;
        while (ncap < need) ncap *= 2U;
        char *nb = (char *)realloc(c->tx_buf, ncap);
        if (nb == NULL) return false;
        c->tx_buf = nb;
        c->tx_cap = ncap;
    }
    if (!push_pending_full(c, kind, req_offset, req_limit, aux_id, aux_key, aux_str)) {
        return false;
    }
    memcpy(c->tx_buf + c->tx_len, line, len);
    c->tx_len += len;
    c->tx_buf[c->tx_len++] = '\n';
    return flush_tx(c);
}

static void pump_reader_queue(mzt_ipc *c) {
    if (c->fd < 0 || c->reader_inflight || c->reader_q_count == 0U) return;
    queued_reader_req item = c->reader_q[c->reader_q_head];
    c->reader_q[c->reader_q_head].line = NULL;
    c->reader_q_head = (c->reader_q_head + 1U) % READER_Q_CAP;
    c->reader_q_count--;
    c->reader_inflight = true;
    if (!send_json_line_now(c, item.line, item.kind, item.req_offset, item.req_limit,
                            item.aux_id, item.aux_key, item.aux_str)) {
        c->reader_inflight = false;
    }
    free(item.line);
}

static bool send_json_line_full(mzt_ipc *c, const char *line, req_kind kind, int req_offset,
                                int req_limit, int64_t aux_id, const char *aux_key,
                                const char *aux_str) {
    if (c->fd < 0) return false;
    if (is_reader_req(kind)) {
        if (c->reader_inflight) {
            if (c->reader_q_count >= READER_Q_CAP) return false;
            size_t len = strlen(line);
            char *dup = (char *)malloc(len + 1U);
            if (dup == NULL) return false;
            memcpy(dup, line, len + 1U);
            size_t idx = (c->reader_q_head + c->reader_q_count) % READER_Q_CAP;
            queued_reader_req *qr = &c->reader_q[idx];
            memset(qr, 0, sizeof(*qr));
            qr->line = dup;
            qr->kind = kind;
            qr->req_offset = req_offset;
            qr->req_limit = req_limit;
            qr->aux_id = aux_id;
            copy_str(qr->aux_key, sizeof(qr->aux_key), aux_key);
            copy_str(qr->aux_str, sizeof(qr->aux_str), aux_str);
            c->reader_q_count++;
            return true;
        }
        c->reader_inflight = true;
        if (!send_json_line_now(c, line, kind, req_offset, req_limit, aux_id, aux_key, aux_str)) {
            c->reader_inflight = false;
            return false;
        }
        return true;
    }
    return send_json_line_now(c, line, kind, req_offset, req_limit, aux_id, aux_key, aux_str);
}

static bool send_json_line(mzt_ipc *c, const char *line, req_kind kind, int req_offset, int req_limit) {
    return send_json_line_full(c, line, kind, req_offset, req_limit, 0, NULL, NULL);
}

static void send_ack_if_needed(mzt_ipc *c, uint64_t wm) {
    if (c->fd < 0 || !c->st.subscribed || wm <= c->st.acked_watermark) return;
    c->st.acked_watermark = wm;
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"command\":\"ack\",\"args\":{\"revision\":%llu}}",
             (unsigned long long)wm);
    send_json_line(c, buf, REQ_ACK, 0, 0);
}

static int parse_optional_rating(const mzt_json *obj, const char *key) {
    const mzt_json *v = mzt_json_get(obj, key);
    if (v == NULL || v->type != MZT_JSON_NUMBER) return -1;
    return (int)llround(v->u.num);
}

static void parse_track_obj(const mzt_json *obj, int fallback_idx, mzt_track *out) {
    memset(out, 0, sizeof(*out));
    out->effective_rating = -1;
    if (obj == NULL || obj->type != MZT_JSON_OBJECT) {
        out->index = fallback_idx;
        copy_str(out->title, sizeof(out->title), "Untitled");
        return;
    }
    out->index = (int)mzt_json_i64(mzt_json_get(obj, "index"), fallback_idx);
    out->track_number = (int)mzt_json_i64(mzt_json_get(obj, "track_number"), 0);
    out->disc_number = (int)mzt_json_i64(mzt_json_get(obj, "disc_number"), 0);
    copy_str(out->title, sizeof(out->title), mzt_json_str(mzt_json_get(obj, "title"), "Untitled"));
    copy_str(out->artist, sizeof(out->artist), mzt_json_str(mzt_json_get(obj, "artist"), ""));
    copy_str(out->album, sizeof(out->album), mzt_json_str(mzt_json_get(obj, "album"), ""));
    copy_str(out->album_artist, sizeof(out->album_artist),
             mzt_json_str(mzt_json_get(obj, "album_artist"), out->artist));
    copy_str(out->date, sizeof(out->date), mzt_json_str(mzt_json_get(obj, "date"), ""));
    if (out->date[0] == '\0') {
        copy_str(out->date, sizeof(out->date), mzt_json_str(mzt_json_get(obj, "original_date"), ""));
    }
    copy_str(out->codec, sizeof(out->codec), mzt_json_str(mzt_json_get(obj, "codec"), ""));
    copy_str(out->path, sizeof(out->path), mzt_json_str(mzt_json_get(obj, "path"), ""));
    copy_str(out->parent_dir, sizeof(out->parent_dir), mzt_json_str(mzt_json_get(obj, "parent_dir"), ""));
    copy_str(out->artwork_key, sizeof(out->artwork_key), mzt_json_str(mzt_json_get(obj, "artwork_key"), ""));
    copy_str(out->preference, sizeof(out->preference), mzt_json_str(mzt_json_get(obj, "preference"), ""));

    out->duration_sec = mzt_json_num(mzt_json_get(obj, "duration"), 0.0);
    if (out->duration_sec <= 0.0) {
        double ms = mzt_json_num(mzt_json_get(obj, "duration_ms"), 0.0);
        if (ms > 0.0) out->duration_sec = ms / 1000.0;
    }
    out->sample_rate_hz = (int)mzt_json_i64(mzt_json_get(obj, "sample_rate_hz"), 0);
    out->bitrate_kbps = (int)mzt_json_i64(mzt_json_get(obj, "bitrate_kbps"), 0);
    out->bit_depth = (int)mzt_json_i64(mzt_json_get(obj, "bit_depth"), 0);
    out->file_size = mzt_json_i64(mzt_json_get(obj, "file_size"), 0);

    int eff = parse_optional_rating(obj, "effective_rating");
    if (eff < 0) eff = parse_optional_rating(obj, "rating");
    out->effective_rating = eff;
    out->has_user_rating = mzt_json_bool(mzt_json_get(obj, "has_user_rating"), false);
    out->is_radio_pick = mzt_json_bool(mzt_json_get(obj, "is_radio_pick"), false);
    out->never_radio = mzt_json_bool(mzt_json_get(obj, "never_radio"), false);
    out->no_learn = mzt_json_bool(mzt_json_get(obj, "no_learn"), false);

    const char *occ = NULL;
    const mzt_json *portable = mzt_json_get(obj, "portable");
    if (portable != NULL) {
        occ = mzt_json_str(mzt_json_get(portable, "occurrence_id"), NULL);
    }
    if (occ == NULL || occ[0] == '\0') {
        occ = mzt_json_str(mzt_json_get(obj, "occurrence_id"), NULL);
    }
    if (occ == NULL || occ[0] == '\0') {
        occ = mzt_json_str(mzt_json_get(obj, "occurrence"), "");
    }
    copy_str(out->occurrence_id, sizeof(out->occurrence_id), occ);
}

static void apply_status_obj(mzt_ipc *c, const mzt_json *status_obj) {
    if (status_obj == NULL || status_obj->type != MZT_JSON_OBJECT) return;
    mzt_ipc_state *s = &c->st;

    const char *gen = mzt_json_str(mzt_json_get(status_obj, "generation"), NULL);
    if (gen != NULL && gen[0] != '\0') copy_str(s->store_generation, sizeof(s->store_generation), gen);

    if (mzt_json_get(status_obj, "queue_revision") != NULL) {
        uint64_t qr = mzt_json_u64(mzt_json_get(status_obj, "queue_revision"), s->queue_revision);
        if (qr != s->queue_revision && s->initial_queue_done) {
            c->queue_refresh_needed = true;
        }
        s->queue_revision = qr;
    }
    if (mzt_json_get(status_obj, "effect_watermark") != NULL) {
        s->effect_watermark = mzt_json_u64(mzt_json_get(status_obj, "effect_watermark"), s->effect_watermark);
    }
    if (mzt_json_get(status_obj, "incarnation") != NULL) {
        s->incarnation = mzt_json_u64(mzt_json_get(status_obj, "incarnation"), s->incarnation);
    }
    const char *pi = mzt_json_str(mzt_json_get(status_obj, "play_instance_id"), NULL);
    if (pi != NULL) copy_str(s->play_instance_id, sizeof(s->play_instance_id), pi);
    const char *pis = mzt_json_str(mzt_json_get(status_obj, "play_instance_state"), NULL);
    if (pis != NULL) copy_str(s->play_instance_state, sizeof(s->play_instance_state), pis);

    const mzt_json *pb = mzt_json_get(status_obj, "playback");
    if (pb != NULL && pb->type == MZT_JSON_OBJECT) {
        const char *st_name = mzt_json_str(mzt_json_get(pb, "state"), "Stopped");
        copy_str(s->playback_state, sizeof(s->playback_state), st_name);
        s->is_playing = (strcasecmp(st_name, "playing") == 0);
        s->duration_sec = mzt_json_num(mzt_json_get(pb, "duration"), s->duration_sec);
        s->elapsed_sec = mzt_json_num(mzt_json_get(pb, "elapsed"), s->elapsed_sec);
        s->volume_percent = mzt_json_num(mzt_json_get(pb, "volume"), s->volume_percent);
        copy_str(s->repeat_mode, sizeof(s->repeat_mode),
                 s->repeat_ipc_unsupported ? s->repeat_mode : mzt_json_str(mzt_json_get(pb, "repeat"), "off"));
        copy_str(s->shuffle_mode, sizeof(s->shuffle_mode),
                 s->shuffle_ipc_unsupported ? s->shuffle_mode : mzt_json_str(mzt_json_get(pb, "shuffle"), "off"));
    }

    const mzt_json *tb = mzt_json_get(status_obj, "timebase");
    if (tb != NULL && tb->type == MZT_JSON_OBJECT) {
        s->has_timebase = true;
        s->tb_position_ms = mzt_json_i64(mzt_json_get(tb, "position_ms"), (int64_t)(s->elapsed_sec * 1000.0));
        s->tb_duration_ms = mzt_json_i64(mzt_json_get(tb, "duration_ms"), (int64_t)(s->duration_sec * 1000.0));
        s->tb_rate = mzt_json_num(mzt_json_get(tb, "rate"), 1.0);
        s->tb_monotonic_at_ms = mzt_json_i64(mzt_json_get(tb, "monotonic_at_ms"), 0);
        s->tb_received_local_ms = ipc_now_ms();
        const char *tb_st = mzt_json_str(mzt_json_get(tb, "state"), "stopped");
        copy_str(s->tb_state, sizeof(s->tb_state), tb_st);
        if (s->tb_duration_ms > 0) {
            s->duration_sec = (double)s->tb_duration_ms / 1000.0;
        }
        s->elapsed_sec = (double)s->tb_position_ms / 1000.0;
    }

    const char *radio_s = mzt_json_str(mzt_json_get(status_obj, "radio"), NULL);
    if (radio_s != NULL) {
        s->radio_active = (strcasecmp(radio_s, "active") == 0);
    }

    const mzt_json *sa = mzt_json_get(status_obj, "stop_after");
    if (sa != NULL && sa->type == MZT_JSON_OBJECT) {
        s->stop_after_active = mzt_json_bool(mzt_json_get(sa, "active"), false);
        copy_str(s->stop_after_kind, sizeof(s->stop_after_kind),
                 mzt_json_str(mzt_json_get(sa, "kind"), "none"));
        s->stop_after_remaining_ms = mzt_json_i64(mzt_json_get(sa, "remaining_ms"), 0);
        s->stop_after_remaining_tracks = (int)mzt_json_i64(mzt_json_get(sa, "remaining_tracks"), 0);
    }

    const mzt_json *qs = mzt_json_get(status_obj, "queue_source");
    if (qs != NULL && qs->type == MZT_JSON_OBJECT) {
        s->queue_live_mirror = mzt_json_bool(mzt_json_get(qs, "live_mirror"), false);
        copy_str(s->queue_source_name, sizeof(s->queue_source_name),
                 mzt_json_str(mzt_json_get(qs, "name"), ""));
        if (mzt_json_get(qs, "autoplay") != NULL) {
            s->queue_autoplay = mzt_json_bool(mzt_json_get(qs, "autoplay"), s->queue_autoplay);
            s->queue_autoplay_known = true;
        }
    }
    if (mzt_json_get(status_obj, "queue_autoplay") != NULL) {
        s->queue_autoplay = mzt_json_bool(mzt_json_get(status_obj, "queue_autoplay"), s->queue_autoplay);
        s->queue_autoplay_known = true;
    } else if (mzt_json_get(status_obj, "autoplay") != NULL) {
        s->queue_autoplay = mzt_json_bool(mzt_json_get(status_obj, "autoplay"), s->queue_autoplay);
        s->queue_autoplay_known = true;
    } else if (pb != NULL && mzt_json_get(pb, "autoplay") != NULL) {
        s->queue_autoplay = mzt_json_bool(mzt_json_get(pb, "autoplay"), s->queue_autoplay);
        s->queue_autoplay_known = true;
    }

    const char *ak = mzt_json_str(mzt_json_get(status_obj, "artwork_key"), NULL);
    if (ak != NULL) {
        if (strcmp(ak, s->current_artwork_key) != 0) {
            copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), ak);
            s->current_artwork_path[0] = '\0';
        }
    }
    const char *ap = mzt_json_str(mzt_json_get(status_obj, "artwork_path"), NULL);
    if (ap != NULL && ap[0] != '\0') {
        copy_str(s->current_artwork_path, sizeof(s->current_artwork_path), ap);
    }

    const mzt_json *tr = mzt_json_get(status_obj, "track");
    if (tr != NULL && tr->type == MZT_JSON_OBJECT) {
        copy_str(s->current_title, sizeof(s->current_title), mzt_json_str(mzt_json_get(tr, "title"), ""));
        copy_str(s->current_artist, sizeof(s->current_artist), mzt_json_str(mzt_json_get(tr, "artist"), ""));
        copy_str(s->current_album, sizeof(s->current_album), mzt_json_str(mzt_json_get(tr, "album"), ""));
        const char *tp = mzt_json_str(mzt_json_get(tr, "path"), NULL);
        if (tp != NULL) copy_str(s->current_path, sizeof(s->current_path), tp);
        const char *td = mzt_json_str(mzt_json_get(tr, "date"), NULL);
        if (td != NULL) copy_str(s->current_date, sizeof(s->current_date), td);
        const char *tc = mzt_json_str(mzt_json_get(tr, "codec"), NULL);
        if (tc != NULL) copy_str(s->current_codec, sizeof(s->current_codec), tc);
        if (mzt_json_get(tr, "sample_rate_hz") != NULL) {
            s->current_sample_rate_hz = (int)mzt_json_i64(mzt_json_get(tr, "sample_rate_hz"), s->current_sample_rate_hz);
        }
        if (mzt_json_get(tr, "bitrate_kbps") != NULL) {
            s->current_bitrate_kbps = (int)mzt_json_i64(mzt_json_get(tr, "bitrate_kbps"), s->current_bitrate_kbps);
        }
        if (mzt_json_get(tr, "bit_depth") != NULL) {
            s->current_bit_depth = (int)mzt_json_i64(mzt_json_get(tr, "bit_depth"), s->current_bit_depth);
        }
        if (mzt_json_get(tr, "effective_rating") != NULL) {
            s->current_rating = parse_optional_rating(tr, "effective_rating");
        } else if (mzt_json_get(tr, "rating") != NULL) {
            s->current_rating = parse_optional_rating(tr, "rating");
        }
        const char *pref = mzt_json_str(mzt_json_get(tr, "preference"), NULL);
        if (pref != NULL) copy_str(s->current_preference, sizeof(s->current_preference), pref);
    }

    const mzt_json *portable = mzt_json_get(status_obj, "portable");
    if (portable != NULL && portable->type == MZT_JSON_OBJECT) {
        const char *occ = mzt_json_str(mzt_json_get(portable, "occurrence_id"), NULL);
        if (occ != NULL && occ[0] != '\0') {
            copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), occ);
        }
    }

    const mzt_json *out = mzt_json_get(status_obj, "output");
    if (out != NULL && out->type == MZT_JSON_OBJECT) {
        copy_str(s->output_route, sizeof(s->output_route), mzt_json_str(mzt_json_get(out, "route"), ""));
        copy_str(s->output_transport, sizeof(s->output_transport), mzt_json_str(mzt_json_get(out, "transport"), ""));
    }
}

double mzt_ipc_interpolated_elapsed_sec(const mzt_ipc_state *st, double now_ms) {
    if (st == NULL) return 0.0;
    if (!st->has_timebase) return st->elapsed_sec;

    double pos_ms = (double)st->tb_position_ms;
    if (st->is_playing && strcasecmp(st->tb_state, "playing") == 0) {
        double dt_ms = now_ms - st->tb_received_local_ms;
        if (dt_ms < 0.0) dt_ms = 0.0;
        if (dt_ms > 600000.0) dt_ms = 600000.0;
        double rate = st->tb_rate > 0.0 ? st->tb_rate : 1.0;
        pos_ms += dt_ms * rate;
    }
    if (pos_ms < 0.0) pos_ms = 0.0;
    double dur_ms = st->tb_duration_ms > 0 ? (double)st->tb_duration_ms : st->duration_sec * 1000.0;
    if (dur_ms > 0.0 && pos_ms > dur_ms) pos_ms = dur_ms;
    return pos_ms / 1000.0;
}

static void apply_queue_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *tracks = mzt_json_get(msg, "tracks");
    if (tracks == NULL || tracks->type != MZT_JSON_ARRAY) return;

    if (mzt_json_get(msg, "index") != NULL) {
        s->current_index = (int)mzt_json_i64(mzt_json_get(msg, "index"), s->current_index);
    }
    if (mzt_json_get(msg, "revision") != NULL) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->queue_revision);
    } else if (mzt_json_get(msg, "queue_revision") != NULL) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
    }

    size_t count = mzt_json_len(tracks);
    if (count > s->queue_cap) {
        size_t ncap = count < 64U ? 64U : count;
        mzt_track *nt = (mzt_track *)realloc(s->queue_items, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->queue_items = nt;
        s->queue_cap = ncap;
    }

    const mzt_json *j_off = mzt_json_get(msg, "offset");
    const mzt_json *j_tot = mzt_json_get(msg, "total");
    if (j_tot == NULL) j_tot = mzt_json_get(msg, "total_count");
    if (j_tot == NULL) j_tot = mzt_json_get(msg, "queue_size");
    const mzt_json *j_sliced = mzt_json_get(msg, "sliced");

    int slice_off = 0;
    int total = (int)count;
    bool sliced = false;
    if ((j_sliced != NULL && mzt_json_bool(j_sliced, false)) ||
        (j_tot != NULL && j_tot->type == MZT_JSON_NUMBER) ||
        (j_off != NULL && j_off->type == MZT_JSON_NUMBER)) {
        slice_off = (int)mzt_json_i64(j_off, 0);
        if (slice_off < 0) slice_off = 0;
        total = (int)mzt_json_i64(j_tot, (int64_t)(slice_off + (int)count));
        if (total < slice_off + (int)count) total = slice_off + (int)count;
        sliced = true;
    }

    s->server_sliced_queue = sliced;
    s->queue_slice_offset = slice_off;
    s->queue_total = total;
    s->queue_count = count;

    for (size_t i = 0; i < count; ++i) {
        parse_track_obj(mzt_json_at(tracks, i), slice_off + (int)i, &s->queue_items[i]);
        if (s->queue_items[i].index == s->current_index && s->queue_items[i].occurrence_id[0] != '\0') {
            copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), s->queue_items[i].occurrence_id);
        }
    }
    s->initial_queue_done = true;
}

static int parse_span_array(const mzt_json *arr, mzt_span *dst, int cap) {
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) return 0;
    size_t n = mzt_json_len(arr);
    int out_n = 0;
    for (size_t i = 0; i < n && out_n < cap; ++i) {
        const mzt_json *pair = mzt_json_at(arr, i);
        if (pair == NULL || pair->type != MZT_JSON_ARRAY || mzt_json_len(pair) < 2U) continue;
        int64_t a = mzt_json_i64(mzt_json_at(pair, 0U), -1);
        int64_t b = mzt_json_i64(mzt_json_at(pair, 1U), -1);
        if (a < 0 || b <= a || b > 65535) continue;
        dst[out_n].start = (uint16_t)a;
        dst[out_n].end = (uint16_t)b;
        out_n++;
    }
    return out_n;
}

static void apply_search_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->search_pending = false;
    const mzt_json *results = mzt_json_get(msg, "results");
    if (results == NULL || results->type != MZT_JSON_ARRAY) {
        s->search_count = 0U;
        s->search_hit_count = 0U;
        return;
    }
    size_t count = mzt_json_len(results);
    if (count > s->search_cap) {
        size_t ncap = count < 32U ? 32U : count;
        mzt_track *nt = (mzt_track *)realloc(s->search_items, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->search_items = nt;
        s->search_cap = ncap;
    }
    s->search_count = count;
    for (size_t i = 0; i < count; ++i) {
        parse_track_obj(mzt_json_at(results, i), (int)i, &s->search_items[i]);
    }
}

static void apply_search_v2_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->search_pending = false;
    s->search_query_id = mzt_json_u64(mzt_json_get(msg, "query_id"), s->search_query_id);
    copy_str(s->search_index_state, sizeof(s->search_index_state),
             mzt_json_str(mzt_json_get(msg, "index_state"), "ready"));
    s->search_indexed_tracks = (int)mzt_json_i64(mzt_json_get(msg, "indexed_tracks"), 0);
    s->search_total_matches = (int)mzt_json_i64(mzt_json_get(msg, "total_matches"), 0);

    const mzt_json *timing = mzt_json_get(msg, "timing_us");
    if (timing != NULL && timing->type == MZT_JSON_OBJECT) {
        s->search_parse_us = mzt_json_i64(mzt_json_get(timing, "parse_us"), 0);
        s->search_match_us = mzt_json_i64(mzt_json_get(timing, "match_us"), 0);
        s->search_spans_us = mzt_json_i64(mzt_json_get(timing, "spans_us"), 0);
        s->search_total_us = mzt_json_i64(mzt_json_get(timing, "total_us"), 0);
        s->search_narrowing_hit = mzt_json_bool(mzt_json_get(timing, "narrowing_cache_hit"), false);
    }

    const mzt_json *results = mzt_json_get(msg, "results");
    if (results == NULL || results->type != MZT_JSON_ARRAY) {
        s->search_hit_count = 0U;
        s->search_count = 0U;
        return;
    }

    size_t count = mzt_json_len(results);
    if (count > s->search_hit_cap) {
        size_t ncap = count < 64U ? 64U : count;
        mzt_search_hit *nh = (mzt_search_hit *)realloc(s->search_hits, ncap * sizeof(*nh));
        if (nh == NULL) return;
        s->search_hits = nh;
        s->search_hit_cap = ncap;
    }
    if (count > s->search_cap) {
        size_t ncap = count < 64U ? 64U : count;
        mzt_track *nt = (mzt_track *)realloc(s->search_items, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->search_items = nt;
        s->search_cap = ncap;
    }

    s->search_hit_count = count;
    s->search_count = count;
    for (size_t i = 0; i < count; ++i) {
        const mzt_json *item = mzt_json_at(results, i);
        mzt_search_hit *hit = &s->search_hits[i];
        memset(hit, 0, sizeof(*hit));
        hit->score = mzt_json_num(mzt_json_get(item, "score"), 0.0);
        const mzt_json *tr = mzt_json_get(item, "track");
        parse_track_obj(tr != NULL ? tr : item, (int)i, &hit->track);
        const mzt_json *spans = mzt_json_get(item, "spans");
        if (spans != NULL && spans->type == MZT_JSON_OBJECT) {
            hit->title_span_count = parse_span_array(mzt_json_get(spans, "title"),
                                                     hit->title_spans, MZT_MAX_FIELD_SPANS);
            hit->artist_span_count = parse_span_array(mzt_json_get(spans, "artist"),
                                                      hit->artist_spans, MZT_MAX_FIELD_SPANS);
            hit->album_span_count = parse_span_array(mzt_json_get(spans, "album"),
                                                     hit->album_spans, MZT_MAX_FIELD_SPANS);
            hit->path_span_count = parse_span_array(mzt_json_get(spans, "path"),
                                                    hit->path_spans, MZT_MAX_FIELD_SPANS);
        }
        s->search_items[i] = hit->track;
    }
}

static void apply_lib_artists_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->lib_artists_loading = false;
    s->lib_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->lib_revision);
    s->lib_artist_total = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    const mzt_json *arr = mzt_json_get(msg, "artists");
    bool append = (pr != NULL && pr->req_offset > 0);
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        if (!append) s->lib_artist_count = 0U;
        s->lib_artists_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->lib_artist_count) {
            s->lib_artists_loaded = true;
            return;
        }
        base = s->lib_artist_count;
    }
    size_t need = base + n;
    if (need > s->lib_artist_cap) {
        size_t ncap = need < 64U ? 64U : need;
        mzt_lib_artist *na = (mzt_lib_artist *)realloc(s->lib_artists, ncap * sizeof(*na));
        if (na == NULL) return;
        s->lib_artists = na;
        s->lib_artist_cap = ncap;
    }
    s->lib_artist_count = need;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_lib_artist *dst = &s->lib_artists[base + i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(it, "name"), ""));
        copy_str(dst->selection_key, sizeof(dst->selection_key),
                 mzt_json_str(mzt_json_get(it, "selection_key"), dst->name));
        copy_str(dst->sort_name, sizeof(dst->sort_name),
                 mzt_json_str(mzt_json_get(it, "sort_name"), dst->name));
        dst->album_count = (int)mzt_json_i64(mzt_json_get(it, "album_count"), 0);
    }
    s->lib_artists_loaded = true;
}

static void apply_lib_albums_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->lib_albums_loading = false;
    s->lib_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->lib_revision);
    s->lib_album_total = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    const mzt_json *arr = mzt_json_get(msg, "albums");
    bool append = (pr != NULL && pr->req_offset > 0);
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        if (!append) s->lib_album_count = 0U;
        s->lib_albums_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->lib_album_count) {
            s->lib_albums_loaded = true;
            return;
        }
        base = s->lib_album_count;
    }
    size_t need = base + n;
    if (need > s->lib_album_cap) {
        size_t ncap = need < 64U ? 64U : need;
        mzt_lib_album *na = (mzt_lib_album *)realloc(s->lib_albums, ncap * sizeof(*na));
        if (na == NULL) return;
        s->lib_albums = na;
        s->lib_album_cap = ncap;
    }
    s->lib_album_count = need;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_lib_album *dst = &s->lib_albums[base + i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        copy_str(dst->title, sizeof(dst->title), mzt_json_str(mzt_json_get(it, "title"), ""));
        copy_str(dst->selection_key, sizeof(dst->selection_key),
                 mzt_json_str(mzt_json_get(it, "selection_key"), dst->title));
        copy_str(dst->album_artist, sizeof(dst->album_artist),
                 mzt_json_str(mzt_json_get(it, "album_artist"), ""));
        copy_str(dst->date, sizeof(dst->date), mzt_json_str(mzt_json_get(it, "date"), ""));
        copy_str(dst->original_date, sizeof(dst->original_date),
                 mzt_json_str(mzt_json_get(it, "original_date"), ""));
        copy_str(dst->representative_dir, sizeof(dst->representative_dir),
                 mzt_json_str(mzt_json_get(it, "representative_dir"), ""));
        copy_str(dst->representative_path, sizeof(dst->representative_path),
                 mzt_json_str(mzt_json_get(it, "representative_path"), ""));
        copy_str(dst->artwork_token, sizeof(dst->artwork_token),
                 mzt_json_str(mzt_json_get(it, "artwork_token"), ""));
        dst->track_count = (int)mzt_json_i64(mzt_json_get(it, "track_count"), 0);
        dst->effective_rating = parse_optional_rating(it, "effective_rating");
        dst->average_rating = parse_optional_rating(it, "average_rating");
        dst->has_user_rating = mzt_json_bool(mzt_json_get(it, "has_user_rating"), false);
    }
    s->lib_albums_loaded = true;
}

static void apply_lib_tracks_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->lib_tracks_loading = false;
    s->lib_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->lib_revision);
    s->lib_track_total = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    const mzt_json *arr = mzt_json_get(msg, "tracks");
    bool append = (pr != NULL && pr->req_offset > 0);
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        if (!append) s->lib_track_count = 0U;
        s->lib_tracks_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->lib_track_count) {
            s->lib_tracks_loaded = true;
            return;
        }
        base = s->lib_track_count;
    }
    size_t need = base + n;
    if (need > s->lib_track_cap) {
        size_t ncap = need < 128U ? 128U : need;
        mzt_track *nt = (mzt_track *)realloc(s->lib_tracks, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->lib_tracks = nt;
        s->lib_track_cap = ncap;
    }
    s->lib_track_count = need;
    for (size_t i = 0; i < n; ++i) {
        parse_track_obj(mzt_json_at(arr, i), (int)(base + i), &s->lib_tracks[base + i]);
    }
    s->lib_tracks_loaded = true;
}

static void apply_track_details_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_track_details *d = &c->st.track_details;
    memset(d, 0, sizeof(*d));
    d->file_rating = -1;
    d->effective_rating = -1;
    if (!mzt_json_bool(mzt_json_get(msg, "found"), false)) return;

    d->loaded = true;
    const mzt_json *tr = mzt_json_get(msg, "track");
    parse_track_obj(tr, 0, &d->track);
    copy_str(d->path, sizeof(d->path), d->track.path);

    const mzt_json *audio = mzt_json_get(msg, "audio");
    if (audio != NULL && audio->type == MZT_JSON_OBJECT) {
        const char *codec = mzt_json_str(mzt_json_get(audio, "codec"), NULL);
        if (codec != NULL && codec[0] != '\0') copy_str(d->track.codec, sizeof(d->track.codec), codec);
        d->track.sample_rate_hz = (int)mzt_json_i64(mzt_json_get(audio, "sample_rate_hz"), d->track.sample_rate_hz);
        d->track.bitrate_kbps = (int)mzt_json_i64(mzt_json_get(audio, "bitrate_kbps"), d->track.bitrate_kbps);
        d->track.bit_depth = (int)mzt_json_i64(mzt_json_get(audio, "bit_depth"), d->track.bit_depth);
        d->channels = (int)mzt_json_i64(mzt_json_get(audio, "channels"), 0);
        d->file_size = mzt_json_i64(mzt_json_get(audio, "file_size"), d->track.file_size);
        double dur_ms = mzt_json_num(mzt_json_get(audio, "duration_ms"), 0.0);
        if (dur_ms > 0.0) d->track.duration_sec = dur_ms / 1000.0;
    }

    const mzt_json *genres = mzt_json_get(msg, "genres");
    if (genres != NULL && genres->type == MZT_JSON_ARRAY) {
        size_t ng = mzt_json_len(genres);
        size_t pos = 0U;
        for (size_t i = 0; i < ng && pos + 3U < sizeof(d->genres); ++i) {
            const char *g = mzt_json_str(mzt_json_at(genres, i), "");
            if (g[0] == '\0') continue;
            int w = snprintf(d->genres + pos, sizeof(d->genres) - pos, "%s%s", pos > 0U ? ", " : "", g);
            if (w > 0) pos += (size_t)w;
        }
    }

    const mzt_json *rating = mzt_json_get(msg, "rating");
    if (rating != NULL && rating->type == MZT_JSON_OBJECT) {
        d->file_rating = parse_optional_rating(rating, "file_rating");
        d->effective_rating = parse_optional_rating(rating, "effective_rating");
        d->has_user_rating = mzt_json_bool(mzt_json_get(rating, "has_user_rating"), false);
    }
    copy_str(d->preference, sizeof(d->preference), mzt_json_str(mzt_json_get(msg, "preference"), ""));
    const mzt_json *flags = mzt_json_get(msg, "flags");
    if (flags != NULL && flags->type == MZT_JSON_OBJECT) {
        d->never_radio = mzt_json_bool(mzt_json_get(flags, "never_radio"), false);
        d->no_learn = mzt_json_bool(mzt_json_get(flags, "no_learn"), false);
    }
}

static mzt_art_entry *art_cache_find_or_alloc(mzt_ipc_state *s, const char *req_key) {
    if (req_key == NULL || req_key[0] == '\0') return NULL;
    int free_idx = -1;
    int lru_idx = 0;
    uint64_t lru_stamp = UINT64_MAX;
    for (int i = 0; i < MZT_ART_CACHE_CAP; ++i) {
        if (s->art_cache[i].occupied && strcmp(s->art_cache[i].req_key, req_key) == 0) {
            s->art_cache[i].stamp = ++s->art_clock;
            return &s->art_cache[i];
        }
        if (!s->art_cache[i].occupied && free_idx < 0) free_idx = i;
        if (s->art_cache[i].occupied && !s->art_cache[i].pending && s->art_cache[i].stamp < lru_stamp) {
            lru_stamp = s->art_cache[i].stamp;
            lru_idx = i;
        }
    }
    int slot = free_idx >= 0 ? free_idx : lru_idx;
    mzt_art_entry *e = &s->art_cache[slot];
    memset(e, 0, sizeof(*e));
    e->occupied = true;
    e->stamp = ++s->art_clock;
    copy_str(e->req_key, sizeof(e->req_key), req_key);
    return e;
}

static void apply_artwork_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg, bool ok) {
    if (c->art_inflight > 0) c->art_inflight--;
    mzt_ipc_state *s = &c->st;
    bool hit = ok && mzt_json_bool(mzt_json_get(msg, "hit"), false);
    const char *rkey = ok ? mzt_json_str(mzt_json_get(msg, "key"), "") : "";
    const char *rpath = ok ? mzt_json_str(mzt_json_get(msg, "path"), "") : "";
    int rw = ok ? (int)mzt_json_i64(mzt_json_get(msg, "width"), 0) : 0;
    int rh = ok ? (int)mzt_json_i64(mzt_json_get(msg, "height"), 0) : 0;

    if (pr->kind == REQ_ARTWORK_CURRENT) {
        if (rkey[0] != '\0') copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), rkey);
        if (hit && rpath[0] != '\0') {
            copy_str(s->current_artwork_path, sizeof(s->current_artwork_path), rpath);
        }
    }

    if (pr->aux_key[0] != '\0') {
        mzt_art_entry *e = art_cache_find_or_alloc(s, pr->aux_key);
        if (e != NULL) {
            e->pending = false;
            e->resolved = true;
            e->hit = hit && rpath[0] != '\0';
            e->width = rw;
            e->height = rh;
            copy_str(e->resolved_key, sizeof(e->resolved_key), rkey);
            copy_str(e->png_path, sizeof(e->png_path), hit ? rpath : "");
            e->stamp = ++s->art_clock;
        }
    }
}

static void apply_playlists_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *arr = mzt_json_get(msg, "playlists");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        s->playlist_count = 0U;
        s->playlists_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (n > s->playlist_cap) {
        size_t ncap = n < 32U ? 32U : n;
        mzt_playlist_info *np = (mzt_playlist_info *)realloc(s->playlists, ncap * sizeof(*np));
        if (np == NULL) return;
        s->playlists = np;
        s->playlist_cap = ncap;
    }
    s->playlist_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_playlist_info *dst = &s->playlists[i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        copy_str(dst->core_id, sizeof(dst->core_id), mzt_json_str(mzt_json_get(it, "core_id"), ""));
        copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(it, "name"), "Untitled"));
        copy_str(dst->comment, sizeof(dst->comment), mzt_json_str(mzt_json_get(it, "comment"), ""));
        dst->track_count = (int)mzt_json_i64(mzt_json_get(it, "track_count"), 0);
        dst->total_duration_ms = mzt_json_i64(mzt_json_get(it, "total_duration_ms"), 0);
        dst->updated_at = mzt_json_i64(mzt_json_get(it, "updated_at"), 0);
        dst->is_core = mzt_json_bool(mzt_json_get(it, "is_core"), dst->core_id[0] != '\0');
    }
    s->playlists_loaded = true;
}

static void apply_snapshots_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *arr = mzt_json_get(msg, "snapshots");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        s->snapshot_count = 0U;
        s->snapshots_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (n > s->snapshot_cap) {
        size_t ncap = n < 32U ? 32U : n;
        mzt_snapshot_info *ns = (mzt_snapshot_info *)realloc(s->snapshots, ncap * sizeof(*ns));
        if (ns == NULL) return;
        s->snapshots = ns;
        s->snapshot_cap = ncap;
    }
    s->snapshot_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_snapshot_info *dst = &s->snapshots[i];
        memset(dst, 0, sizeof(*dst));
        copy_str(dst->key, sizeof(dst->key), mzt_json_str(mzt_json_get(it, "key"), ""));
        copy_str(dst->kind, sizeof(dst->kind), mzt_json_str(mzt_json_get(it, "kind"), "saved"));
        copy_str(dst->source_name, sizeof(dst->source_name),
                 mzt_json_str(mzt_json_get(it, "source_name"), ""));
        dst->saved_at = mzt_json_i64(mzt_json_get(it, "saved_at"), 0);
        dst->track_count = (int)mzt_json_i64(mzt_json_get(it, "track_count"), 0);

        const char *raw_name = mzt_json_str(mzt_json_get(it, "name"), "");
        if (raw_name[0] != '\0') {
            copy_str(dst->name, sizeof(dst->name), raw_name);
        } else if (dst->source_name[0] != '\0') {
            copy_str(dst->name, sizeof(dst->name), dst->source_name);
        } else if (dst->saved_at > 0) {
            time_t tsec = (time_t)(dst->saved_at > 1000000000000LL ? dst->saved_at / 1000LL : dst->saved_at);
            struct tm tmv;
            if (localtime_r(&tsec, &tmv) != NULL) {
                char tbuf[48];
                if (strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tmv) > 0U) {
                    const char *prefix = (strcasecmp(dst->kind, "auto") == 0) ? "Auto-saved" : "Saved queue";
                    snprintf(dst->name, sizeof(dst->name), "%s (%s)", prefix, tbuf);
                } else {
                    copy_str(dst->name, sizeof(dst->name), "Saved queue");
                }
            } else {
                copy_str(dst->name, sizeof(dst->name), "Saved queue");
            }
        } else {
            copy_str(dst->name, sizeof(dst->name), "Saved queue");
        }
    }
    s->snapshots_loaded = true;
}

static void apply_snapshot_tracks_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->loaded_snapshot_key, sizeof(s->loaded_snapshot_key), pr->aux_str);
    const mzt_json *arr = mzt_json_get(msg, "tracks");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        arr = mzt_json_get(msg, "items");
    }
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        s->snapshot_track_count = 0U;
        s->snapshot_tracks_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (n > s->snapshot_track_cap) {
        size_t ncap = n < 64U ? 64U : n;
        mzt_track *nt = (mzt_track *)realloc(s->snapshot_tracks, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->snapshot_tracks = nt;
        s->snapshot_track_cap = ncap;
    }
    s->snapshot_track_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        const mzt_json *sub = (it != NULL && it->type == MZT_JSON_OBJECT) ? mzt_json_get(it, "track") : NULL;
        parse_track_obj(sub != NULL ? sub : it, (int)i, &s->snapshot_tracks[i]);
    }
    s->snapshot_tracks_loaded = true;
}

static void apply_playlist_tracks_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->loaded_playlist_id = pr->aux_id;
    copy_str(s->loaded_playlist_core_id, sizeof(s->loaded_playlist_core_id), pr->aux_str);
    const mzt_json *arr = mzt_json_get(msg, "items");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        s->playlist_track_count = 0U;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (n > s->playlist_track_cap) {
        size_t ncap = n < 64U ? 64U : n;
        mzt_playlist_track *nt = (mzt_playlist_track *)realloc(s->playlist_tracks, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->playlist_tracks = nt;
        s->playlist_track_cap = ncap;
    }
    s->playlist_track_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_playlist_track *dst = &s->playlist_tracks[i];
        memset(dst, 0, sizeof(*dst));
        dst->item_id = mzt_json_i64(mzt_json_get(it, "item_id"), 0);
        copy_str(dst->occurrence_id, sizeof(dst->occurrence_id),
                 mzt_json_str(mzt_json_get(it, "occurrence_id"), ""));
        dst->ordinal = (int)mzt_json_i64(mzt_json_get(it, "ordinal"), (int64_t)i);
        copy_str(dst->status, sizeof(dst->status), mzt_json_str(mzt_json_get(it, "status"), "ok"));
        parse_track_obj(mzt_json_get(it, "track"), (int)i, &dst->track);
    }
}

static void apply_files_roots_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->files_home_dir, sizeof(s->files_home_dir), mzt_json_str(mzt_json_get(msg, "home_dir"), ""));
    s->files_root_count = 0U;
    const mzt_json *roots = mzt_json_get(msg, "library_roots");
    if (roots != NULL && roots->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(roots);
        for (size_t i = 0; i < n && s->files_root_count < 16U; ++i) {
            const mzt_json *r = mzt_json_at(roots, i);
            const char *p = mzt_json_str(mzt_json_get(r, "path"), "");
            if (p[0] != '\0') {
                copy_str(s->files_roots[s->files_root_count++], PATH_MAX, p);
            }
        }
    }
    s->files_roots_loaded = true;
}

static void apply_files_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->files_mode, sizeof(s->files_mode), mzt_json_str(mzt_json_get(msg, "mode"), "library"));
    copy_str(s->files_directory, sizeof(s->files_directory),
             mzt_json_str(mzt_json_get(msg, "directory"), ""));
    copy_str(s->files_parent_directory, sizeof(s->files_parent_directory),
             mzt_json_str(mzt_json_get(msg, "parent_directory"), ""));

    const mzt_json *dirs = mzt_json_get(msg, "directories");
    if (dirs != NULL && dirs->type == MZT_JSON_ARRAY) {
        size_t nd = mzt_json_len(dirs);
        if (nd > s->files_dir_cap) {
            size_t ncap = nd < 32U ? 32U : nd;
            mzt_ipc_file_dir *arr = (mzt_ipc_file_dir *)realloc(s->files_dirs, ncap * sizeof(*arr));
            if (arr != NULL) {
                s->files_dirs = arr;
                s->files_dir_cap = ncap;
            }
        }
        if (s->files_dirs != NULL) {
            size_t lim = nd < s->files_dir_cap ? nd : s->files_dir_cap;
            s->files_dir_count = lim;
            for (size_t i = 0; i < lim; ++i) {
                const mzt_json *d = mzt_json_at(dirs, i);
                copy_str(s->files_dirs[i].name, sizeof(s->files_dirs[i].name),
                         mzt_json_str(mzt_json_get(d, "name"), ""));
                copy_str(s->files_dirs[i].path, sizeof(s->files_dirs[i].path),
                         mzt_json_str(mzt_json_get(d, "path"), ""));
            }
        }
    } else {
        s->files_dir_count = 0U;
    }

    const mzt_json *tracks = mzt_json_get(msg, "tracks");
    if (tracks != NULL && tracks->type == MZT_JSON_ARRAY) {
        size_t nt = mzt_json_len(tracks);
        if (nt > s->files_track_cap) {
            size_t ncap = nt < 64U ? 64U : nt;
            mzt_track *arr = (mzt_track *)realloc(s->files_tracks, ncap * sizeof(*arr));
            if (arr != NULL) {
                s->files_tracks = arr;
                s->files_track_cap = ncap;
            }
        }
        if (s->files_tracks != NULL) {
            size_t lim = nt < s->files_track_cap ? nt : s->files_track_cap;
            s->files_track_count = lim;
            for (size_t i = 0; i < lim; ++i) {
                parse_track_obj(mzt_json_at(tracks, i), (int)i, &s->files_tracks[i]);
            }
        }
    } else {
        s->files_track_count = 0U;
    }
    s->files_loaded = true;
}

static void apply_history_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->history_total_listens = (int)mzt_json_i64(mzt_json_get(msg, "total_listens"), 0);
    const mzt_json *rows = mzt_json_get(msg, "rows");
    if (rows == NULL || rows->type != MZT_JSON_ARRAY) {
        s->history_count = 0U;
        s->history_loaded = true;
        return;
    }
    size_t n = mzt_json_len(rows);
    if (n > s->history_cap) {
        size_t ncap = n < 64U ? 64U : n;
        mzt_history_row *nr = (mzt_history_row *)realloc(s->history_rows, ncap * sizeof(*nr));
        if (nr == NULL) return;
        s->history_rows = nr;
        s->history_cap = ncap;
    }
    s->history_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(rows, i);
        mzt_history_row *dst = &s->history_rows[i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        dst->listened_at_secs = mzt_json_i64(mzt_json_get(it, "listened_at_secs"), 0);
        dst->time_known = mzt_json_bool(mzt_json_get(it, "time_known"), true);
        dst->locally_recorded = mzt_json_bool(mzt_json_get(it, "locally_recorded"), true);
        parse_track_obj(mzt_json_get(it, "track"), (int)i, &dst->track);

        const mzt_json *dels = mzt_json_get(it, "deliveries");
        if (dels != NULL && dels->type == MZT_JSON_ARRAY) {
            size_t nd = mzt_json_len(dels);
            int sent_cnt = 0;
            int pend_cnt = 0;
            for (size_t j = 0; j < nd; ++j) {
                const mzt_json *dl = mzt_json_at(dels, j);
                if (mzt_json_bool(mzt_json_get(dl, "sent"), false)) {
                    dst->any_sent = true;
                    sent_cnt++;
                } else {
                    dst->any_pending = true;
                    pend_cnt++;
                }
            }
            if (sent_cnt > 0 && pend_cnt == 0) {
                snprintf(dst->dest_summary, sizeof(dst->dest_summary), "Sent (%d)", sent_cnt);
            } else if (pend_cnt > 0) {
                snprintf(dst->dest_summary, sizeof(dst->dest_summary), "Queued (%d)", pend_cnt);
            } else {
                copy_str(dst->dest_summary, sizeof(dst->dest_summary), "Local");
            }
        } else {
            copy_str(dst->dest_summary, sizeof(dst->dest_summary), "Local");
        }
    }
    s->history_loaded = true;
}

static void apply_scrobblers_status_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->scrobblers_offline = mzt_json_bool(mzt_json_get(msg, "offline"), false);
    const mzt_json *dests = mzt_json_get(msg, "destinations");
    s->scrobbler_count = 0U;
    if (dests != NULL && dests->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(dests);
        for (size_t i = 0; i < n && s->scrobbler_count < 16U; ++i) {
            const mzt_json *d = mzt_json_at(dests, i);
            mzt_scrobbler_dest *dst = &s->scrobblers[s->scrobbler_count++];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(d, "id"), ""));
            copy_str(dst->type, sizeof(dst->type), mzt_json_str(mzt_json_get(d, "type"), ""));
            copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(d, "name"), ""));
            copy_str(dst->api_root, sizeof(dst->api_root), mzt_json_str(mzt_json_get(d, "api_root"), ""));
            dst->enabled = mzt_json_bool(mzt_json_get(d, "enabled"), false);
            dst->reserved = mzt_json_bool(mzt_json_get(d, "reserved"), false);
            dst->pending = (int)mzt_json_i64(mzt_json_get(d, "pending"), 0);
            dst->sent = (int)mzt_json_i64(mzt_json_get(d, "sent"), 0);
        }
    }
    s->scrobblers_loaded = true;
}

static void apply_radio_status_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->radio_active = mzt_json_bool(mzt_json_get(msg, "active"), false);
    s->radio_loading = mzt_json_bool(mzt_json_get(msg, "loading"), false);
    copy_str(s->radio_kind, sizeof(s->radio_kind), mzt_json_str(mzt_json_get(msg, "kind"), ""));
}

static void apply_extensions_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *exts = mzt_json_get(msg, "extensions");
    s->extension_count = 0U;
    if (exts != NULL && exts->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(exts);
        for (size_t i = 0; i < n && s->extension_count < 16U; ++i) {
            const mzt_json *e = mzt_json_at(exts, i);
            mzt_ext_info *dst = &s->extensions[s->extension_count++];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(e, "id"), ""));
            copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(e, "name"), dst->id));
            copy_str(dst->state, sizeof(dst->state), mzt_json_str(mzt_json_get(e, "state"), ""));
            copy_str(dst->message, sizeof(dst->message), mzt_json_str(mzt_json_get(e, "message"), ""));
            copy_str(dst->account_label, sizeof(dst->account_label),
                     mzt_json_str(mzt_json_get(e, "account_label"), ""));
            copy_str(dst->account_handle, sizeof(dst->account_handle),
                     mzt_json_str(mzt_json_get(e, "account_handle"), ""));
            dst->connected = (strcasecmp(dst->state, "ready") == 0 ||
                              strcasecmp(dst->state, "connected") == 0 ||
                              strcasecmp(dst->state, "running") == 0);
            const mzt_json *conns = mzt_json_get(e, "connections");
            if (conns != NULL && conns->type == MZT_JSON_ARRAY) {
                for (size_t j = 0; j < mzt_json_len(conns); ++j) {
                    if (mzt_json_bool(mzt_json_get(mzt_json_at(conns, j), "connected"), false)) {
                        dst->connected = true;
                        break;
                    }
                }
            }
            const mzt_json *caps = mzt_json_get(e, "capabilities");
            if (caps != NULL && caps->type == MZT_JSON_ARRAY) {
                for (size_t j = 0; j < mzt_json_len(caps); ++j) {
                    const char *cap = mzt_json_str(mzt_json_at(caps, j), "");
                    if (strstr(cap, "catalogue") != NULL || strstr(cap, "browse") != NULL ||
                        strstr(cap, "search") != NULL) {
                        dst->has_catalogue = true;
                    }
                }
            } else {
                dst->has_catalogue = true;
            }
            const mzt_json *dests = mzt_json_get(e, "destinations");
            if (dests != NULL && dests->type == MZT_JSON_ARRAY) {
                size_t nd = mzt_json_len(dests);
                for (size_t j = 0; j < nd && dst->destination_count < 16; ++j) {
                    const mzt_json *dj = mzt_json_at(dests, j);
                    const char *did = NULL;
                    const char *dlbl = NULL;
                    if (dj != NULL && dj->type == MZT_JSON_OBJECT) {
                        did = mzt_json_str(mzt_json_get(dj, "id"), "");
                        dlbl = mzt_json_str(mzt_json_get(dj, "label"), did);
                    } else if (dj != NULL && dj->type == MZT_JSON_STRING) {
                        did = mzt_json_str(dj, "");
                        dlbl = did;
                    }
                    if (did != NULL && did[0] != '\0') {
                        mzt_ext_dest *ed = &dst->destinations[dst->destination_count++];
                        copy_str(ed->id, sizeof(ed->id), did);
                        copy_str(ed->label, sizeof(ed->label),
                                 (dlbl != NULL && dlbl[0] != '\0') ? dlbl : did);
                    }
                }
            }
        }
    }
    s->extensions_loaded = true;
}

static void collect_ext_components(mzt_ipc_state *s, const mzt_json *comps,
                                   const char *inherited_heading, int depth) {
    if (s == NULL || comps == NULL || comps->type != MZT_JSON_ARRAY || depth > 8) return;
    char cur_heading[128];
    copy_str(cur_heading, sizeof(cur_heading), inherited_heading != NULL ? inherited_heading : "");

    size_t nc = mzt_json_len(comps);
    for (size_t i = 0; i < nc && s->ext_section_count < MZT_MAX_EXT_SECTIONS; ++i) {
        const mzt_json *cp = mzt_json_at(comps, i);
        if (cp == NULL || cp->type != MZT_JSON_OBJECT) continue;

        const char *kind = mzt_json_str(mzt_json_get(cp, "kind"), "");
        const char *title = mzt_json_str(mzt_json_get(cp, "title"), "");
        const char *text = mzt_json_str(mzt_json_get(cp, "text"), "");
        const char *label = (title[0] != '\0') ? title : text;
        const mzt_json *rows = mzt_json_get(cp, "rows");
        const mzt_json *children = mzt_json_get(cp, "children");
        bool has_rows = (rows != NULL && rows->type == MZT_JSON_ARRAY && mzt_json_len(rows) > 0U);
        bool has_children = (children != NULL && children->type == MZT_JSON_ARRAY && mzt_json_len(children) > 0U);

        if (!has_rows && !has_children && label[0] != '\0' &&
            (strcasecmp(kind, "heading") == 0 || strcasecmp(kind, "header") == 0 ||
             strcasecmp(kind, "text") == 0 || strcasecmp(kind, "section_header") == 0)) {
            copy_str(cur_heading, sizeof(cur_heading), label);
            continue;
        }

        if (has_rows) {
            mzt_ext_section *sec = &s->ext_sections[s->ext_section_count++];
            memset(sec, 0, sizeof(*sec));
            const char *sec_title = (label[0] != '\0') ? label
                                  : (cur_heading[0] != '\0' ? cur_heading : "Results");
            copy_str(sec->title, sizeof(sec->title), sec_title);
            sec->is_list = (strstr(kind, "list") != NULL || strstr(kind, "table") != NULL ||
                            strstr(kind, "tracks") != NULL);
            size_t nr = mzt_json_len(rows);
            for (size_t j = 0; j < nr && sec->row_count < MZT_MAX_EXT_SEC_ROWS; ++j) {
                int ridx = (int)mzt_json_i64(mzt_json_at(rows, j), -1);
                if (ridx >= 0 && (size_t)ridx < s->ext_item_count) {
                    sec->row_indices[sec->row_count++] = ridx;
                }
            }
        }

        if (has_children) {
            const char *next_heading = (label[0] != '\0') ? label : cur_heading;
            collect_ext_components(s, children, next_heading, depth + 1);
        }
    }
}

static void apply_ext_catalogue_page(mzt_ipc *c, const mzt_json *msg, bool is_detail) {
    mzt_ipc_state *s = &c->st;
    s->ext_loading = false;
    s->ext_error[0] = '\0';
    s->ext_route_closed_err = false;
    s->ext_in_detail = is_detail;
    copy_str(s->ext_next_cursor, sizeof(s->ext_next_cursor),
             mzt_json_str(mzt_json_get(msg, "next_cursor"), ""));
    s->ext_total_count = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);

    const mzt_json *sess = mzt_json_get(msg, "session");
    if (sess != NULL && sess->type == MZT_JSON_OBJECT) {
        const char *cid = mzt_json_str(mzt_json_get(sess, "connection_id"), "");
        if (cid[0] != '\0') copy_str(s->ext_connection_id, sizeof(s->ext_connection_id), cid);
    }

    if (is_detail) {
        const char *dtitle = NULL;
        const mzt_json *ditem = mzt_json_get(msg, "item");
        if (ditem != NULL && ditem->type == MZT_JSON_OBJECT) {
            dtitle = mzt_json_str(mzt_json_get(ditem, "title"), NULL);
            if (dtitle == NULL || dtitle[0] == '\0') {
                dtitle = mzt_json_str(mzt_json_get(ditem, "name"), NULL);
            }
        }
        if (dtitle == NULL || dtitle[0] == '\0') {
            dtitle = mzt_json_str(mzt_json_get(msg, "title"), "Details");
        }
        copy_str(s->ext_detail_title, sizeof(s->ext_detail_title), dtitle);
    }

    const mzt_json *items = mzt_json_get(msg, "items");
    if (items == NULL || items->type != MZT_JSON_ARRAY) {
        items = mzt_json_get(msg, "tracks");
    }
    if (items == NULL || items->type != MZT_JSON_ARRAY) {
        s->ext_item_count = 0U;
        s->ext_section_count = 0U;
        return;
    }

    size_t n = mzt_json_len(items);
    if (n > s->ext_item_cap) {
        size_t ncap = n < 64U ? 64U : n;
        mzt_ext_item *ni = (mzt_ext_item *)realloc(s->ext_items, ncap * sizeof(*ni));
        if (ni == NULL) return;
        s->ext_items = ni;
        s->ext_item_cap = ncap;
    }
    s->ext_item_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(items, i);
        mzt_ext_item *dst = &s->ext_items[i];
        memset(dst, 0, sizeof(*dst));
        dst->row_index = (int)i;
        copy_str(dst->kind, sizeof(dst->kind), mzt_json_str(mzt_json_get(it, "kind"), "track"));
        const char *title = mzt_json_str(mzt_json_get(it, "title"), NULL);
        if (title == NULL || title[0] == '\0') title = mzt_json_str(mzt_json_get(it, "name"), "Untitled");
        copy_str(dst->title, sizeof(dst->title), title);
        copy_str(dst->artist, sizeof(dst->artist), mzt_json_str(mzt_json_get(it, "artist"), ""));
        if (dst->artist[0] == '\0') {
            copy_str(dst->artist, sizeof(dst->artist), mzt_json_str(mzt_json_get(it, "subtitle"), ""));
        }
        copy_str(dst->album, sizeof(dst->album), mzt_json_str(mzt_json_get(it, "album"), ""));
        if (dst->album[0] == '\0') {
            const mzt_json *rel = mzt_json_get(it, "release");
            if (rel != NULL && rel->type == MZT_JSON_OBJECT) {
                const char *rt = mzt_json_str(mzt_json_get(rel, "title"), "");
                if (rt[0] == '\0') rt = mzt_json_str(mzt_json_get(rel, "name"), "");
                copy_str(dst->album, sizeof(dst->album), rt);
            }
        }
        copy_str(dst->released, sizeof(dst->released), mzt_json_str(mzt_json_get(it, "released"), ""));
        double dms = mzt_json_num(mzt_json_get(it, "duration_ms"), 0.0);
        dst->duration_sec = dms > 0.0 ? dms / 1000.0 : mzt_json_num(mzt_json_get(it, "duration"), 0.0);

        const mzt_json *j_play = mzt_json_get(it, "playable");
        if (j_play != NULL && j_play->type == MZT_JSON_STRING) {
            const char *pstr = mzt_json_str(j_play, "");
            dst->playable = (strcasecmp(pstr, "playable") == 0);
        } else if (j_play != NULL && j_play->type == MZT_JSON_BOOL) {
            dst->playable = mzt_json_bool(j_play, false);
        } else {
            dst->playable = false;
        }

        const mzt_json *src = mzt_json_get(it, "source");
        if (src != NULL && src->type == MZT_JSON_OBJECT) {
            copy_str(dst->service, sizeof(dst->service), mzt_json_str(mzt_json_get(src, "service"), ""));
            copy_str(dst->item_type, sizeof(dst->item_type), mzt_json_str(mzt_json_get(src, "item"), ""));
            copy_str(dst->key, sizeof(dst->key), mzt_json_str(mzt_json_get(src, "key"), ""));
        }
        const mzt_json *art = mzt_json_get(it, "artwork");
        if (art != NULL && art->type == MZT_JSON_OBJECT) {
            copy_str(dst->artwork_ref, sizeof(dst->artwork_ref), mzt_json_str(mzt_json_get(art, "ref"), ""));
            copy_str(dst->artwork_sha256, sizeof(dst->artwork_sha256),
                     mzt_json_str(mzt_json_get(art, "sha256"), ""));
        }
    }

    s->ext_section_count = 0U;
    const mzt_json *pres = mzt_json_get(msg, "presentation");
    if (pres != NULL && pres->type == MZT_JSON_OBJECT) {
        const mzt_json *comps = mzt_json_get(pres, "components");
        if (comps != NULL && comps->type == MZT_JSON_ARRAY) {
            collect_ext_components(s, comps, is_detail ? s->ext_detail_title : "", 0);
        }
    }
    if (s->ext_section_count == 0U && s->ext_item_count > 0U) {
        mzt_ext_section *sec = &s->ext_sections[0];
        memset(sec, 0, sizeof(*sec));
        copy_str(sec->title, sizeof(sec->title), is_detail ? s->ext_detail_title : "Items");
        sec->is_list = is_detail;
        for (size_t i = 0; i < s->ext_item_count && sec->row_count < MZT_MAX_EXT_SEC_ROWS; ++i) {
            sec->row_indices[sec->row_count++] = (int)i;
        }
        s->ext_section_count = 1U;
    }
}

static void apply_ext_accounts_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->ext_account_count = 0U;
    const mzt_json *accs = mzt_json_get(msg, "accounts");
    if (accs == NULL || accs->type != MZT_JSON_ARRAY) return;
    size_t n = mzt_json_len(accs);
    for (size_t i = 0; i < n && s->ext_account_count < 16U; ++i) {
        const mzt_json *a = mzt_json_at(accs, i);
        mzt_ext_account *dst = &s->ext_accounts[s->ext_account_count++];
        memset(dst, 0, sizeof(*dst));
        copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(a, "id"), ""));
        copy_str(dst->label, sizeof(dst->label), mzt_json_str(mzt_json_get(a, "label"), ""));
        copy_str(dst->handle, sizeof(dst->handle), mzt_json_str(mzt_json_get(a, "handle"), ""));
        dst->active = mzt_json_bool(mzt_json_get(a, "active"), false);
    }
}

static void apply_diag_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    if (mzt_json_get(msg, "effect_watermark") != NULL) {
        s->effect_watermark = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
    }
    if (mzt_json_get(msg, "queue_revision") != NULL) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
    }
    if (mzt_json_get(msg, "incarnation") != NULL) {
        s->incarnation = mzt_json_u64(mzt_json_get(msg, "incarnation"), s->incarnation);
    }
    const char *gen = mzt_json_str(mzt_json_get(msg, "generation"), NULL);
    if (gen != NULL && gen[0] != '\0') copy_str(s->store_generation, sizeof(s->store_generation), gen);

    apply_status_obj(c, mzt_json_get(msg, "status"));

    const mzt_json *ipc = mzt_json_get(msg, "ipc");
    if (ipc != NULL && ipc->type == MZT_JSON_OBJECT) {
        s->diag_connected_clients = (int)mzt_json_i64(mzt_json_get(ipc, "connected_clients"), 0);
        s->diag_subscribed_clients = (int)mzt_json_i64(mzt_json_get(ipc, "subscribed_clients"), 0);
        s->diag_slow_clients = (int)mzt_json_i64(mzt_json_get(ipc, "slow_clients"), 0);
        s->diag_dropped_deltas = mzt_json_u64(mzt_json_get(ipc, "total_dropped_deltas"), 0);
        s->diag_rebase_transitions = mzt_json_u64(mzt_json_get(ipc, "total_rebase_transitions"), 0);

        const mzt_json *clients = mzt_json_get(ipc, "clients");
        size_t n = mzt_json_len(clients);
        if (n > 32U) n = 32U;
        s->diag_client_count = n;
        for (size_t i = 0; i < n; ++i) {
            const mzt_json *ci = mzt_json_at(clients, i);
            mzt_diag_client *dst = &s->diag_clients[i];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->client_id, sizeof(dst->client_id), mzt_json_str(mzt_json_get(ci, "client_id"), "?"));
            copy_str(dst->actor_id, sizeof(dst->actor_id), mzt_json_str(mzt_json_get(ci, "actor_id"), ""));
            copy_str(dst->tier, sizeof(dst->tier), mzt_json_str(mzt_json_get(ci, "tier"), "semantic"));
            dst->subscribed = mzt_json_bool(mzt_json_get(ci, "subscribed"), false);
            dst->rebase_required = mzt_json_bool(mzt_json_get(ci, "rebase_required"), false);
            dst->ack_revision = mzt_json_u64(mzt_json_get(ci, "acknowledged_revision"), 0);
            dst->outbound_bytes = mzt_json_u64(mzt_json_get(ci, "outbound_queued_bytes"), 0);
            dst->peak_outbound_bytes = mzt_json_u64(mzt_json_get(ci, "peak_outbound_bytes"), 0);
            dst->dropped_deltas = mzt_json_u64(mzt_json_get(ci, "dropped_deltas"), 0);
        }
    }

    const mzt_json *dedup = mzt_json_get(msg, "dedup_cache");
    if (dedup != NULL && dedup->type == MZT_JSON_OBJECT) {
        s->diag_dedup_entries = mzt_json_u64(mzt_json_get(dedup, "total_entries"), 0);
        s->diag_dedup_bytes = mzt_json_u64(mzt_json_get(dedup, "total_bytes"), 0);
    }
}

static bool handle_message(mzt_ipc *c, const mzt_json *msg) {
    if (msg == NULL || msg->type != MZT_JSON_OBJECT) return false;
    mzt_ipc_state *s = &c->st;

    const mzt_json *j_ok = mzt_json_get(msg, "ok");
    if (j_ok == NULL) {
        /* Pushed async event */
        s->events_received++;
        const char *type = mzt_json_str(mzt_json_get(msg, "type"), "");
        const char *domain = mzt_json_str(mzt_json_get(msg, "domain"), "");

        if (strcmp(type, "delta") == 0) {
            uint64_t wm = mzt_json_u64(mzt_json_get(msg, "effect_watermark"),
                                       mzt_json_u64(mzt_json_get(msg, "revision"), s->effect_watermark));
            if (wm > s->effect_watermark) s->effect_watermark = wm;
            uint64_t qr = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
            if (mzt_json_get(msg, "queue_size") != NULL) {
                s->queue_total = (int)mzt_json_i64(mzt_json_get(msg, "queue_size"), s->queue_total);
            }
            if (mzt_json_get(msg, "queue_index") != NULL) {
                s->current_index = (int)mzt_json_i64(mzt_json_get(msg, "queue_index"), s->current_index);
            }
            const char *occ = mzt_json_str(mzt_json_get(msg, "current_occurrence_id"), NULL);
            if (occ != NULL && occ[0] != '\0') {
                copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), occ);
            }
            apply_status_obj(c, mzt_json_get(msg, "status"));
            if (qr != s->queue_revision || strcmp(domain, "queue") == 0) {
                s->queue_revision = qr;
                c->queue_refresh_needed = true;
            }
            if (strcmp(domain, "library") == 0) {
                s->library_push_rev++;
            } else if (strcmp(domain, "search") == 0) {
                s->search_push_rev++;
                const char *ist = mzt_json_str(mzt_json_get(msg, "index_state"), NULL);
                if (ist != NULL) copy_str(s->search_index_state, sizeof(s->search_index_state), ist);
                if (mzt_json_get(msg, "indexed_tracks") != NULL) {
                    s->search_indexed_tracks = (int)mzt_json_i64(mzt_json_get(msg, "indexed_tracks"),
                                                                 s->search_indexed_tracks);
                }
            } else if (strcmp(domain, "artwork") == 0) {
                s->artwork_push_rev++;
                const char *ak = mzt_json_str(mzt_json_get(msg, "artwork_key"), NULL);
                if (ak != NULL) {
                    copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), ak);
                    s->current_artwork_path[0] = '\0';
                }
            } else if (strcmp(domain, "playlists") == 0) {
                s->playlists_push_rev++;
            } else if (strcmp(domain, "scrobble") == 0) {
                s->scrobble_push_rev++;
                if (mzt_json_get(msg, "offline") != NULL) {
                    s->scrobblers_offline = mzt_json_bool(mzt_json_get(msg, "offline"), s->scrobblers_offline);
                }
            } else if (strcmp(domain, "extensions") == 0) {
                s->extensions_push_rev++;
            } else if (strcmp(domain, "radio") == 0) {
                s->radio_push_rev++;
                if (mzt_json_get(msg, "active") != NULL) {
                    s->radio_active = mzt_json_bool(mzt_json_get(msg, "active"), s->radio_active);
                }
                if (mzt_json_get(msg, "loading") != NULL) {
                    s->radio_loading = mzt_json_bool(mzt_json_get(msg, "loading"), s->radio_loading);
                }
            }

            snprintf(s->last_event, sizeof(s->last_event), "delta:%s wm=%llu qrev=%llu",
                     domain, (unsigned long long)s->effect_watermark, (unsigned long long)s->queue_revision);
            send_ack_if_needed(c, s->effect_watermark);
            s->state_version++;
            return true;
        }
        if (strcmp(type, "milestone") == 0) {
            const char *stage = mzt_json_str(mzt_json_get(msg, "stage"), "event");
            uint64_t wm = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
            if (wm > s->effect_watermark) s->effect_watermark = wm;
            snprintf(s->last_event, sizeof(s->last_event), "milestone:%s wm=%llu",
                     stage, (unsigned long long)wm);
            send_ack_if_needed(c, wm);
            s->state_version++;
            return true;
        }
        if (strcmp(type, "rebase-required") == 0) {
            snprintf(s->last_event, sizeof(s->last_event), "rebase-required -> sync");
            send_json_line(c, "{\"command\":\"sync\",\"args\":{}}", REQ_SYNC, 0, 0);
            s->state_version++;
            return true;
        }
        snprintf(s->last_event, sizeof(s->last_event), "event:%s/%s", domain, type);
        s->state_version++;
        return true;
    }

    /* Synchronous reply matching FIFO pending queue */
    s->replies_received++;
    pending_req pr;
    memset(&pr, 0, sizeof(pr));
    pr.kind = REQ_ACTION;
    pr.req_limit = 64;
    pop_pending(c, &pr);
    if (is_reader_req(pr.kind)) {
        c->reader_inflight = false;
    }

    bool ok = mzt_json_bool(j_ok, false);
    if (pr.kind == REQ_QUEUE) {
        c->queue_slice_inflight = false;
    }
    if (pr.kind == REQ_RUNTIME_SHUTDOWN) {
        c->shutdown_reply_done = true;
    }
    if (!ok) {
        const char *err = mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected");
        const char *code = mzt_json_str(mzt_json_get(msg, "code"), "");
        if (pr.kind == REQ_LIB_ARTISTS) {
            s->lib_artists_loading = false;
            s->lib_artists_loaded = true;
        } else if (pr.kind == REQ_LIB_ALBUMS) {
            s->lib_albums_loading = false;
            s->lib_albums_loaded = true;
        } else if (pr.kind == REQ_LIB_TRACKS) {
            s->lib_tracks_loading = false;
            s->lib_tracks_loaded = true;
        } else if (pr.kind == REQ_SNAPSHOT_TRACKS) {
            s->snapshot_track_count = 0U;
            s->snapshot_tracks_loaded = true;
        }
        if (pr.kind == REQ_ARTWORK_LOCAL || pr.kind == REQ_ARTWORK_CURRENT || pr.kind == REQ_ARTWORK_EXT) {
            apply_artwork_reply(c, &pr, msg, false);
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_EXT_CAT_OPEN || pr.kind == REQ_EXT_CAT_BROWSE || pr.kind == REQ_EXT_CAT_DETAIL) {
            s->ext_loading = false;
            copy_str(s->ext_error, sizeof(s->ext_error), err);
            bool route_closed = mzt_json_bool(mzt_json_get(msg, "route_closed"), false);
            bool fatal_code = (strcmp(code, "capability_denied") == 0 ||
                               strcmp(code, "capability-denied") == 0 ||
                               strcmp(code, "extension_unavailable") == 0 ||
                               strcmp(code, "extension-unavailable") == 0 ||
                               strcmp(code, "route_invalidated") == 0 ||
                               strcmp(code, "route-invalidated") == 0 ||
                               strcmp(code, "stale_connection") == 0 ||
                               strcmp(code, "stale-connection") == 0 ||
                               strcmp(code, "not_found") == 0 ||
                               strcmp(code, "not-found") == 0);
            if (route_closed || fatal_code || pr.kind == REQ_EXT_CAT_OPEN) {
                s->ext_route_open = false;
                s->ext_route_id[0] = '\0';
                s->ext_route_closed_err = true;
            }
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_REPEAT) {
            s->repeat_ipc_unsupported = true;
            snprintf(s->last_event, sizeof(s->last_event), "repeat: local fallback (%s)", err);
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_SHUFFLE) {
            s->shuffle_ipc_unsupported = true;
            snprintf(s->last_event, sizeof(s->last_event), "shuffle: local fallback (%s)", err);
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_SEARCH || pr.kind == REQ_SEARCH_V2) {
            s->search_pending = false;
        }
        if (code[0] != '\0') {
            snprintf(s->last_error, sizeof(s->last_error), "%s (%s)", err, code);
        } else {
            copy_str(s->last_error, sizeof(s->last_error), err);
        }
        s->state_version++;
        return true;
    }

    s->last_error[0] = '\0';

    if (mzt_json_get(msg, "effect_watermark") != NULL) {
        uint64_t wm = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
        if (wm > s->effect_watermark) s->effect_watermark = wm;
    }
    if (mzt_json_get(msg, "queue_revision") != NULL) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
    } else if (mzt_json_get(msg, "revision") != NULL && (pr.kind == REQ_QUEUE || pr.kind == REQ_UNDO_REDO)) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->queue_revision);
    }
    if (mzt_json_get(msg, "undo_depth") != NULL) {
        s->undo_depth = (int)mzt_json_i64(mzt_json_get(msg, "undo_depth"), s->undo_depth);
    }
    if (mzt_json_get(msg, "redo_depth") != NULL) {
        s->redo_depth = (int)mzt_json_i64(mzt_json_get(msg, "redo_depth"), s->redo_depth);
    }

    switch (pr.kind) {
    case REQ_HELLO: {
        s->hello_done = true;
        s->protocol_version = (int)mzt_json_i64(mzt_json_get(msg, "protocol_version"), 1);
        copy_str(s->access_tier, sizeof(s->access_tier), mzt_json_str(mzt_json_get(msg, "tier"), "admin"));
        const char *gen = mzt_json_str(mzt_json_get(msg, "generation"), "");
        if (gen[0] != '\0') copy_str(s->store_generation, sizeof(s->store_generation), gen);
        s->incarnation = mzt_json_u64(mzt_json_get(msg, "incarnation"), s->incarnation);
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
        s->effect_watermark = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
        break;
    }
    case REQ_SUBSCRIBE:
        s->subscribed = mzt_json_bool(mzt_json_get(msg, "subscribed"), true);
        s->acked_watermark = mzt_json_u64(mzt_json_get(msg, "acknowledged_revision"), s->effect_watermark);
        break;
    case REQ_STATUS:
        apply_status_obj(c, msg);
        s->initial_status_done = true;
        break;
    case REQ_QUEUE:
        apply_queue_reply(c, msg);
        break;
    case REQ_SEARCH:
        apply_search_reply(c, msg);
        break;
    case REQ_SEARCH_V2:
        apply_search_v2_reply(c, msg);
        break;
    case REQ_DIAG:
        apply_diag_reply(c, msg);
        break;
    case REQ_SYNC:
        apply_status_obj(c, mzt_json_get(msg, "status"));
        apply_queue_reply(c, msg);
        s->acked_watermark = s->effect_watermark;
        break;
    case REQ_UNDO_REDO:
        apply_status_obj(c, mzt_json_get(msg, "status"));
        c->queue_refresh_needed = true;
        snprintf(s->last_event, sizeof(s->last_event), "undo/redo:%s qrev=%llu",
                 mzt_json_str(mzt_json_get(msg, "undo_status"), "ok"),
                 (unsigned long long)s->queue_revision);
        break;
    case REQ_ACTION:
        if (mzt_json_get(msg, "status") != NULL) {
            apply_status_obj(c, mzt_json_get(msg, "status"));
        } else {
            apply_status_obj(c, msg);
        }
        break;
    case REQ_REPEAT:
        s->repeat_ipc_unsupported = false;
        apply_status_obj(c, mzt_json_get(msg, "status") != NULL ? mzt_json_get(msg, "status") : msg);
        break;
    case REQ_SHUFFLE:
        s->shuffle_ipc_unsupported = false;
        apply_status_obj(c, mzt_json_get(msg, "status") != NULL ? mzt_json_get(msg, "status") : msg);
        break;
    case REQ_LIB_ARTISTS:
        apply_lib_artists_reply(c, &pr, msg);
        break;
    case REQ_LIB_ALBUMS:
        apply_lib_albums_reply(c, &pr, msg);
        break;
    case REQ_LIB_TRACKS:
        apply_lib_tracks_reply(c, &pr, msg);
        break;
    case REQ_TRACK_DETAILS:
        apply_track_details_reply(c, msg);
        break;
    case REQ_ARTWORK_LOCAL:
    case REQ_ARTWORK_CURRENT:
    case REQ_ARTWORK_EXT:
        apply_artwork_reply(c, &pr, msg, true);
        break;
    case REQ_PLAYLISTS_LIST:
        apply_playlists_list_reply(c, msg);
        break;
    case REQ_QUEUE_SNAPSHOTS:
        apply_snapshots_list_reply(c, msg);
        break;
    case REQ_PLAYLIST_TRACKS:
        apply_playlist_tracks_reply(c, &pr, msg);
        break;
    case REQ_SNAPSHOT_TRACKS:
        apply_snapshot_tracks_reply(c, &pr, msg);
        break;
    case REQ_PLAYLIST_MUTATE:
        s->playlists_push_rev++;
        break;
    case REQ_FILES_ROOTS:
        apply_files_roots_reply(c, msg);
        break;
    case REQ_FILES_LIST:
        apply_files_list_reply(c, msg);
        break;
    case REQ_HISTORY_LIST:
        apply_history_list_reply(c, msg);
        break;
    case REQ_HISTORY_STATS:
        s->history_total_listens = (int)mzt_json_i64(mzt_json_get(msg, "total_listens"), s->history_total_listens);
        break;
    case REQ_SCROBBLERS_STATUS:
        apply_scrobblers_status_reply(c, msg);
        break;
    case REQ_RADIO_STATUS:
        apply_radio_status_reply(c, msg);
        break;
    case REQ_EXTENSIONS_LIST:
        apply_extensions_list_reply(c, msg);
        break;
    case REQ_EXT_CAT_OPEN: {
        const char *rid = mzt_json_str(mzt_json_get(msg, "route_id"), "");
        const char *eid = mzt_json_str(mzt_json_get(msg, "extension_id"), pr.aux_str);
        const char *dst = mzt_json_str(mzt_json_get(msg, "destination"), "home");
        const char *cid = mzt_json_str(mzt_json_get(msg, "connection_id"), "");
        if (cid[0] == '\0') {
            const mzt_json *sess = mzt_json_get(msg, "session");
            if (sess != NULL && sess->type == MZT_JSON_OBJECT) {
                cid = mzt_json_str(mzt_json_get(sess, "connection_id"), "");
            }
        }
        if (cid[0] != '\0') copy_str(s->ext_connection_id, sizeof(s->ext_connection_id), cid);
        if (rid[0] != '\0') {
            copy_str(s->ext_route_id, sizeof(s->ext_route_id), rid);
            copy_str(s->ext_active_id, sizeof(s->ext_active_id), eid);
            copy_str(s->ext_destination, sizeof(s->ext_destination), dst);
            s->ext_route_open = true;
            s->ext_route_closed_err = false;
            mzt_ipc_ext_catalogue_browse(c, dst, NULL);
        } else {
            s->ext_loading = false;
        }
        break;
    }
    case REQ_EXT_CAT_BROWSE:
        apply_ext_catalogue_page(c, msg, false);
        break;
    case REQ_EXT_CAT_DETAIL:
        apply_ext_catalogue_page(c, msg, true);
        break;
    case REQ_EXT_ACCOUNTS:
        apply_ext_accounts_reply(c, msg);
        break;
    case REQ_RUNTIME_SHUTDOWN:
    case REQ_ACK:
        break;
    }

    s->state_version++;
    return true;
}

mzt_ipc *mzt_ipc_create(void) {
    mzt_ipc *c = (mzt_ipc *)calloc(1U, sizeof(*c));
    if (c == NULL) return NULL;
    c->fd = -1;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        c->next_command_id = ((uint64_t)ts.tv_sec * 1000000ULL) + ((uint64_t)ts.tv_nsec / 1000ULL);
    }
    c->st.conn = MZT_CONN_DISCONNECTED;
    c->st.current_index = -1;
    c->st.current_rating = -1;
    c->st.volume_percent = 80.0;
    c->st.tb_rate = 1.0;
    copy_str(c->st.playback_state, sizeof(c->st.playback_state), "Stopped");
    c->last_slice_offset = 0;
    c->last_slice_limit = 512;
    c->last_slice_around_current = true;
    copy_str(c->st.repeat_mode, sizeof(c->st.repeat_mode), "off");
    copy_str(c->st.shuffle_mode, sizeof(c->st.shuffle_mode), "off");
    copy_str(c->st.files_mode, sizeof(c->st.files_mode), "library");
    copy_str(c->st.ext_destination, sizeof(c->st.ext_destination), "home");
    return c;
}

void mzt_ipc_destroy(mzt_ipc *c) {
    if (c == NULL) return;
    clear_reader_queue(c);
    if (c->fd >= 0) close(c->fd);
    free(c->rx_buf);
    free(c->tx_buf);
    free(c->st.queue_items);
    free(c->st.lib_artists);
    free(c->st.lib_albums);
    free(c->st.lib_tracks);
    free(c->st.search_items);
    free(c->st.search_hits);
    free(c->st.playlists);
    free(c->st.snapshots);
    free(c->st.playlist_tracks);
    free(c->st.snapshot_tracks);
    free(c->st.files_dirs);
    free(c->st.files_tracks);
    free(c->st.history_rows);
    free(c->st.ext_items);
    free(c);
}

bool mzt_ipc_connect(mzt_ipc *c, const char *socket_path) {
    if (c == NULL || socket_path == NULL || socket_path[0] == '\0') return false;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    copy_str(c->st.socket_path, sizeof(c->st.socket_path), socket_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(c->st.last_error, sizeof(c->st.last_error), "socket(): %s", strerror(errno));
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(socket_path) >= sizeof(addr.sun_path)) {
        snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC socket path too long");
        close(fd);
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }
    copy_str(addr.sun_path, sizeof(addr.sun_path), socket_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        snprintf(c->st.last_error, sizeof(c->st.last_error), "connect(%s): %s", socket_path, strerror(errno));
        close(fd);
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    c->fd = fd;
    c->st.conn = MZT_CONN_CONNECTED;
    c->st.last_error[0] = '\0';
    if (g_spawned_runtime_pid > 0) c->spawned_runtime_pid = g_spawned_runtime_pid;
    clear_reader_queue(c);
    c->pending_head = 0U;
    c->pending_count = 0U;
    c->art_inflight = 0;
    c->queue_slice_inflight = false;
    c->st.lib_artists_loading = false;
    c->st.lib_albums_loading = false;
    c->st.lib_tracks_loading = false;
    c->rx_len = 0U;
    c->tx_len = 0U;
    c->tx_off = 0U;

    /* Handshake + v2 11-domain subscription + initial snapshot (pipelined over AF_UNIX). */
    send_json_line(c,
        "{\"command\":\"hello\",\"args\":{\"client_id\":\"" MZT_CLIENT_ID
        "\",\"actor_id\":\"" MZT_CLIENT_ID "\",\"access_tier\":\"admin\"}}",
        REQ_HELLO, 0, 0);
    send_json_line(c,
        "{\"command\":\"subscribe\",\"args\":{\"domains\":["
        "\"queue\",\"playback\",\"milestones\",\"prompts\","
        "\"library\",\"search\",\"artwork\",\"playlists\","
        "\"scrobble\",\"extensions\",\"radio\"]}}",
        REQ_SUBSCRIBE, 0, 0);
    mzt_ipc_fetch_status(c);
    mzt_ipc_fetch_queue(c, 0, 512, true);
    mzt_ipc_fetch_diagnostics(c);
    c->st.state_version++;
    return true;
}

void mzt_ipc_load_demo_fixture(mzt_ipc *c) {
    if (c == NULL) return;
    static const struct {
        const char *title;
        const char *artist;
        const char *album;
        double dur;
    } fixture[] = {
        {"So What", "Miles Davis", "Kind of Blue", 562.0},
        {"Freddie Freeloader", "Miles Davis", "Kind of Blue", 589.0},
        {"Blue in Green", "Miles Davis", "Kind of Blue", 337.0},
        {"All Blues", "Miles Davis", "Kind of Blue", 693.0},
        {"Flamenco Sketches", "Miles Davis", "Kind of Blue", 566.0},
        {"Naima", "John Coltrane", "Giant Steps", 261.0},
        {"Giant Steps", "John Coltrane", "Giant Steps", 283.0},
        {"Cousin Mary", "John Coltrane", "Giant Steps", 345.0},
        {"Countdown", "John Coltrane", "Giant Steps", 141.0},
        {"Take Five", "Dave Brubeck Quartet", "Time Out", 324.0},
        {"Blue Rondo a la Turk", "Dave Brubeck Quartet", "Time Out", 404.0},
        {"Strange Meadow Lark", "Dave Brubeck Quartet", "Time Out", 442.0},
        {"Autumn Leaves", "Cannonball Adderley", "Somethin' Else", 659.0},
        {"Love for Sale", "Cannonball Adderley", "Somethin' Else", 422.0},
        {"Maiden Voyage", "Herbie Hancock", "Maiden Voyage", 473.0},
        {"Dolphin Dance", "Herbie Hancock", "Maiden Voyage", 556.0},
        {"Waltz for Debby", "Bill Evans Trio", "Waltz for Debby", 418.0},
        {"My Foolish Heart", "Bill Evans Trio", "Waltz for Debby", 296.0},
        {"Moanin'", "Art Blakey & The Jazz Messengers", "Moanin'", 575.0},
        {"Along Came Betty", "Art Blakey & The Jazz Messengers", "Moanin'", 371.0},
        {"Stolen Moments", "Oliver Nelson", "The Blues and the Abstract Truth", 527.0},
        {"Hoe-Down", "Oliver Nelson", "The Blues and the Abstract Truth", 281.0},
        {"In a Sentimental Mood", "Duke Ellington & John Coltrane", "Duke Ellington & John Coltrane", 256.0},
        {"Take the Coltrane", "Duke Ellington & John Coltrane", "Duke Ellington & John Coltrane", 284.0},
    };
    const size_t n = sizeof(fixture) / sizeof(fixture[0]);
    mzt_ipc_state *s = &c->st;
    s->conn = MZT_CONN_DEMO;
    s->protocol_version = 2;
    copy_str(s->socket_path, sizeof(s->socket_path), "demo://fixture");
    copy_str(s->store_generation, sizeof(s->store_generation), "demo-gen-01a");
    copy_str(s->access_tier, sizeof(s->access_tier), "admin");
    s->hello_done = true;
    s->subscribed = true;
    s->initial_status_done = true;
    s->initial_queue_done = true;
    s->server_sliced_queue = true;
    s->incarnation = 1U;
    s->queue_revision = 42U;
    s->effect_watermark = 108U;
    s->acked_watermark = 108U;
    copy_str(s->playback_state, sizeof(s->playback_state), "Playing");
    s->is_playing = true;
    s->current_index = 2;
    s->elapsed_sec = 118.4;
    s->duration_sec = fixture[2].dur;
    s->has_timebase = false;
    s->volume_percent = 78.0;
    copy_str(s->repeat_mode, sizeof(s->repeat_mode), "off");
    copy_str(s->shuffle_mode, sizeof(s->shuffle_mode), "off");
    copy_str(s->output_route, sizeof(s->output_route), "system");
    copy_str(s->output_transport, sizeof(s->output_transport), "pipewire");
    copy_str(s->play_instance_id, sizeof(s->play_instance_id), "pi-demo-0003");
    copy_str(s->play_instance_state, sizeof(s->play_instance_state), "audible");

    free(s->queue_items);
    s->queue_items = (mzt_track *)calloc(n, sizeof(mzt_track));
    s->queue_cap = n;
    s->queue_count = n;
    s->queue_slice_offset = 0;
    s->queue_total = (int)n;
    for (size_t i = 0; i < n; ++i) {
        s->queue_items[i].index = (int)i;
        s->queue_items[i].effective_rating = -1;
        copy_str(s->queue_items[i].title, sizeof(s->queue_items[i].title), fixture[i].title);
        copy_str(s->queue_items[i].artist, sizeof(s->queue_items[i].artist), fixture[i].artist);
        copy_str(s->queue_items[i].album, sizeof(s->queue_items[i].album), fixture[i].album);
        copy_str(s->queue_items[i].album_artist, sizeof(s->queue_items[i].album_artist), fixture[i].artist);
        snprintf(s->queue_items[i].path, sizeof(s->queue_items[i].path), "/music/%02zu.flac", i + 1U);
        snprintf(s->queue_items[i].occurrence_id, sizeof(s->queue_items[i].occurrence_id), "occ-demo-%04zu", i + 1U);
        s->queue_items[i].duration_sec = fixture[i].dur;
    }
    copy_str(s->current_title, sizeof(s->current_title), s->queue_items[2].title);
    copy_str(s->current_artist, sizeof(s->current_artist), s->queue_items[2].artist);
    copy_str(s->current_album, sizeof(s->current_album), s->queue_items[2].album);
    copy_str(s->current_path, sizeof(s->current_path), s->queue_items[2].path);
    copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), s->queue_items[2].occurrence_id);

    s->diag_connected_clients = 2;
    s->diag_subscribed_clients = 2;
    s->diag_slow_clients = 0;
    s->diag_dropped_deltas = 0;
    s->diag_rebase_transitions = 0;
    s->diag_dedup_entries = 14;
    s->diag_dedup_bytes = 6420;
    s->diag_client_count = 2U;
    copy_str(s->diag_clients[0].client_id, sizeof(s->diag_clients[0].client_id), MZT_CLIENT_ID);
    copy_str(s->diag_clients[0].actor_id, sizeof(s->diag_clients[0].actor_id), MZT_CLIENT_ID);
    copy_str(s->diag_clients[0].tier, sizeof(s->diag_clients[0].tier), "admin");
    s->diag_clients[0].subscribed = true;
    s->diag_clients[0].ack_revision = 108U;
    s->diag_clients[0].peak_outbound_bytes = 4280U;
    copy_str(s->diag_clients[1].client_id, sizeof(s->diag_clients[1].client_id), "muzaiten-ctl");
    copy_str(s->diag_clients[1].actor_id, sizeof(s->diag_clients[1].actor_id), "cli-operator");
    copy_str(s->diag_clients[1].tier, sizeof(s->diag_clients[1].tier), "semantic");
    s->diag_clients[1].subscribed = true;
    s->diag_clients[1].ack_revision = 108U;
    s->diag_clients[1].peak_outbound_bytes = 1240U;
    s->state_version++;
}

bool mzt_ipc_poll(mzt_ipc *c, int timeout_ms) {
    if (c == NULL || c->fd < 0) return false;
    bool changed = false;

    flush_tx(c);
    if (c->fd < 0) return true;

    struct pollfd pfd;
    pfd.fd = c->fd;
    pfd.events = POLLIN | ((c->tx_off < c->tx_len) ? POLLOUT : 0);
    pfd.revents = 0;

    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) return changed;

    if (pr > 0) {
        if ((pfd.revents & POLLOUT) != 0) {
            flush_tx(c);
            if (c->fd < 0) return true;
        }

        if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
            for (;;) {
                if (c->rx_len + 16384U > c->rx_cap) {
                    size_t ncap = c->rx_cap == 0U ? 32768U : c->rx_cap * 2U;
                    char *nb = (char *)realloc(c->rx_buf, ncap);
                    if (nb == NULL) break;
                    c->rx_buf = nb;
                    c->rx_cap = ncap;
                }
                ssize_t n = read(c->fd, c->rx_buf + c->rx_len, c->rx_cap - c->rx_len);
                if (n > 0) {
                    c->rx_len += (size_t)n;
                } else if (n == 0) {
                    snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC server closed connection");
                    c->st.conn = MZT_CONN_DISCONNECTED;
                    c->queue_slice_inflight = false;
                    c->st.lib_artists_loading = false;
                    c->st.lib_albums_loading = false;
                    c->st.lib_tracks_loading = false;
                    close(c->fd);
                    c->fd = -1;
                    changed = true;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC read error: %s", strerror(errno));
                    c->st.conn = MZT_CONN_ERROR;
                    c->queue_slice_inflight = false;
                    c->st.lib_artists_loading = false;
                    c->st.lib_albums_loading = false;
                    c->st.lib_tracks_loading = false;
                    close(c->fd);
                    c->fd = -1;
                    changed = true;
                    break;
                }
            }

            size_t consumed = 0U;
            while (consumed < c->rx_len) {
                char *nl = (char *)memchr(c->rx_buf + consumed, '\n', c->rx_len - consumed);
                if (nl == NULL) break;
                size_t line_len = (size_t)(nl - (c->rx_buf + consumed));
                if (line_len > 0U) {
                    mzt_json *doc = mzt_json_parse(c->rx_buf + consumed, line_len);
                    if (doc != NULL) {
                        if (handle_message(c, doc)) changed = true;
                        mzt_json_free(doc);
                    }
                }
                consumed += line_len + 1U;
            }
            if (consumed > 0U) {
                memmove(c->rx_buf, c->rx_buf + consumed, c->rx_len - consumed);
                c->rx_len -= consumed;
            }
        }
    }

    pump_reader_queue(c);
    if (c->queue_refresh_needed && c->fd >= 0 && c->pending_count < 8U) {
        c->queue_refresh_needed = false;
        if (c->st.queue_total > 0 && c->st.queue_total <= 512) {
            mzt_ipc_fetch_queue(c, 0, 512, false);
        } else {
            mzt_ipc_fetch_queue(c, c->last_slice_offset, c->last_slice_limit, c->last_slice_around_current);
        }
    }
    flush_tx(c);
    return changed;
}

bool mzt_ipc_wait_ready(mzt_ipc *c, int timeout_ms) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (c->fd >= 0) {
        if (c->st.hello_done && c->st.initial_status_done && c->st.initial_queue_done) {
            return true;
        }
        double rem = deadline - ipc_now_ms();
        if (rem <= 0.0) break;
        int step = rem > 25.0 ? 25 : (int)rem;
        if (step < 1) step = 1;
        mzt_ipc_poll(c, step);
    }
    return c->st.hello_done && c->st.initial_status_done && c->st.initial_queue_done;
}

bool mzt_ipc_drain(mzt_ipc *c, int timeout_ms) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (c->fd >= 0) {
        pump_reader_queue(c);
        if (c->pending_count == 0U && c->reader_q_count == 0U && !c->queue_refresh_needed) {
            return true;
        }
        double rem = deadline - ipc_now_ms();
        if (rem <= 0.0) break;
        int step = rem > 20.0 ? 20 : (int)rem;
        if (step < 1) step = 1;
        mzt_ipc_poll(c, step);
    }
    return c->pending_count == 0U && c->reader_q_count == 0U && !c->queue_refresh_needed;
}

const mzt_ipc_state *mzt_ipc_get_state(const mzt_ipc *c) {
    return c != NULL ? &c->st : NULL;
}

bool mzt_ipc_fetch_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    return send_json_line(c, "{\"command\":\"status\",\"args\":{}}", REQ_STATUS, 0, 0);
}

bool mzt_ipc_fetch_queue(mzt_ipc *c, int offset, int limit, bool around_current) {
    if (c == NULL) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 256;
    c->last_slice_offset = offset;
    c->last_slice_limit = limit;
    c->last_slice_around_current = around_current;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.state_version++;
        return true;
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"queue\",\"args\":{\"offset\":%d,\"limit\":%d,\"around_current\":%s}}",
             offset, limit, around_current ? "true" : "false");
    if (!send_json_line(c, buf, REQ_QUEUE, offset, limit)) return false;
    c->queue_slice_inflight = true;
    c->queue_slice_req_offset = offset;
    c->queue_slice_req_limit = limit;
    c->queue_slice_req_rev = c->st.queue_revision;
    return true;
}

bool mzt_ipc_queue_window(mzt_ipc *c, int first_visible, int vis_count) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.initial_queue_done) return false;
    int total = c->st.queue_total;
    if (total <= 0) return false;
    if (first_visible < 0) first_visible = 0;
    if (first_visible >= total) first_visible = total - 1;
    if (vis_count < 1) vis_count = 1;
    int end_vis = first_visible + vis_count;
    if (end_vis > total) end_vis = total;

    int have_lo = c->st.queue_slice_offset;
    int have_hi = c->st.queue_slice_offset + (int)c->st.queue_count;

    if (total <= 512) {
        if (have_lo == 0 && have_hi >= total) return false;
        if (c->queue_slice_inflight && c->queue_slice_req_rev == c->st.queue_revision &&
            c->queue_slice_req_offset == 0 && c->queue_slice_req_limit >= total) {
            return false;
        }
        return mzt_ipc_fetch_queue(c, 0, 512, false);
    }

    int margin = 64;
    int need_lo = first_visible - margin;
    if (need_lo < 0) need_lo = 0;
    int need_hi = end_vis + margin;
    if (need_hi > total) need_hi = total;

    if (have_lo <= need_lo && have_hi >= need_hi) return false;

    if (c->queue_slice_inflight && c->queue_slice_req_rev == c->st.queue_revision) {
        int req_lo = c->queue_slice_req_offset;
        int req_hi = req_lo + c->queue_slice_req_limit;
        if (req_lo <= first_visible && req_hi >= end_vis) {
            return false;
        }
    }

    int limit = vis_count * 4;
    if (limit < 256) limit = 256;
    if (limit > 1024) limit = 1024;
    int pad = (limit - vis_count) / 2;
    if (pad < margin) pad = margin;
    int off = first_visible - pad;
    if (off + limit > total) off = total - limit;
    if (off < 0) off = 0;
    return mzt_ipc_fetch_queue(c, off, limit, false);
}

bool mzt_ipc_fetch_diagnostics(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    return send_json_line(c, "{\"command\":\"diagnostic-status\",\"args\":{}}", REQ_DIAG, 0, 0);
}

static bool str_contains_icase(const char *hay, const char *needle) {
    if (needle == NULL || needle[0] == '\0') return true;
    if (hay == NULL) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; ++p) {
        size_t i = 0U;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool mzt_ipc_search(mzt_ipc *c, const char *query, int limit) {
    if (c == NULL || query == NULL) return false;
    if (c->st.conn == MZT_CONN_CONNECTED && c->st.protocol_version >= 2) {
        return mzt_ipc_search_v2(c, query, c->st.search_fuzzy, 0, limit);
    }
    copy_str(c->st.search_query, sizeof(c->st.search_query), query);
    if (limit <= 0) limit = 100;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->queue_count > s->search_cap) {
            mzt_track *nt = (mzt_track *)realloc(s->search_items, s->queue_count * sizeof(*nt));
            if (nt != NULL) {
                s->search_items = nt;
                s->search_cap = s->queue_count;
            }
        }
        s->search_count = 0U;
        for (size_t i = 0; i < s->queue_count && s->search_count < s->search_cap; ++i) {
            const mzt_track *t = &s->queue_items[i];
            if (str_contains_icase(t->title, query) ||
                str_contains_icase(t->artist, query) ||
                str_contains_icase(t->album, query)) {
                s->search_items[s->search_count++] = *t;
            }
        }
        s->search_pending = false;
        s->state_version++;
        return true;
    }

    const char *trim = query;
    while (*trim == ' ' || *trim == '\t') trim++;
    if (*trim == '\0') {
        c->st.search_count = 0U;
        c->st.search_hit_count = 0U;
        c->st.search_total_matches = 0;
        c->st.search_pending = false;
        c->st.state_version++;
        return true;
    }

    char q_quoted[768];
    if (mzt_json_quote(trim, q_quoted, sizeof(q_quoted)) == 0U) return false;
    char buf[1024];
    snprintf(buf, sizeof(buf), "{\"command\":\"search\",\"args\":{\"query\":%s,\"limit\":%d}}",
             q_quoted, limit);
    c->st.search_pending = true;
    c->st.state_version++;
    return send_json_line(c, buf, REQ_SEARCH, 0, limit);
}

bool mzt_ipc_search_v2(mzt_ipc *c, const char *query, bool fuzzy, int offset, int limit) {
    if (c == NULL || query == NULL) return false;
    copy_str(c->st.search_query, sizeof(c->st.search_query), query);
    c->st.search_fuzzy = fuzzy;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 100;
    if (c->st.conn == MZT_CONN_DEMO) {
        return mzt_ipc_search(c, query, limit);
    }

    const char *trim = query;
    while (*trim == ' ' || *trim == '\t') trim++;
    if (*trim == '\0') {
        c->st.search_hit_count = 0U;
        c->st.search_count = 0U;
        c->st.search_total_matches = 0;
        c->st.search_pending = false;
        c->st.state_version++;
        return true;
    }

    char q_quoted[768];
    if (mzt_json_quote(trim, q_quoted, sizeof(q_quoted)) == 0U) return false;
    char buf[1200];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"search-query\",\"args\":{\"query\":%s,\"fuzzy\":%s,"
             "\"offset\":%d,\"limit\":%d,\"include_spans\":true}}",
             q_quoted, fuzzy ? "true" : "false", offset, limit);
    c->st.search_pending = true;
    c->st.state_version++;
    return send_json_line(c, buf, REQ_SEARCH_V2, offset, limit);
}

static bool send_simple_action(mzt_ipc *c, const char *cmd, const char *args_json, req_kind kind) {
    uint64_t cid = ++c->next_command_id;
    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
                     "{\"command\":\"%s\",\"actor_id\":\"" MZT_CLIENT_ID
                     "\",\"command_id\":%llu,\"args\":%s}",
                     cmd, (unsigned long long)cid, args_json);
    if (n < 0 || (size_t)n >= sizeof(buf)) return false;
    return send_json_line(c, buf, kind, 0, 0);
}

static void demo_select_index(mzt_ipc *c, int idx) {
    mzt_ipc_state *s = &c->st;
    if (s->queue_count == 0U) return;
    if (idx < 0) idx = 0;
    if ((size_t)idx >= s->queue_count) idx = (int)s->queue_count - 1;
    s->current_index = idx;
    const mzt_track *t = &s->queue_items[idx];
    copy_str(s->current_title, sizeof(s->current_title), t->title);
    copy_str(s->current_artist, sizeof(s->current_artist), t->artist);
    copy_str(s->current_album, sizeof(s->current_album), t->album);
    copy_str(s->current_path, sizeof(s->current_path), t->path);
    copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), t->occurrence_id);
    s->duration_sec = t->duration_sec;
    s->elapsed_sec = 0.0;
    s->is_playing = true;
    copy_str(s->playback_state, sizeof(s->playback_state), "Playing");
    s->effect_watermark++;
    s->state_version++;
}

bool mzt_ipc_play_pause(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.is_playing = !c->st.is_playing;
        copy_str(c->st.playback_state, sizeof(c->st.playback_state), c->st.is_playing ? "Playing" : "Paused");
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "play-pause", "{}", REQ_ACTION);
}

bool mzt_ipc_next(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.queue_count > 0U) {
            demo_select_index(c, (c->st.current_index + 1) % (int)c->st.queue_count);
        }
        return true;
    }
    return send_simple_action(c, "next", "{}", REQ_ACTION);
}

bool mzt_ipc_prev(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.queue_count > 0U) {
            int next_idx = c->st.current_index - 1;
            if (next_idx < 0) next_idx = (int)c->st.queue_count - 1;
            demo_select_index(c, next_idx);
        }
        return true;
    }
    return send_simple_action(c, "prev", "{}", REQ_ACTION);
}

bool mzt_ipc_seek_ms(mzt_ipc *c, int64_t ms) {
    if (c == NULL) return false;
    if (ms < 0) ms = 0;
    if (c->st.conn == MZT_CONN_DEMO) {
        double sec = (double)ms / 1000.0;
        if (sec > c->st.duration_sec) sec = c->st.duration_sec;
        c->st.elapsed_sec = sec;
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char args[64];
    snprintf(args, sizeof(args), "{\"ms\":%lld}", (long long)ms);
    return send_simple_action(c, "seek", args, REQ_ACTION);
}

bool mzt_ipc_volume(mzt_ipc *c, double percent) {
    if (c == NULL) return false;
    if (percent < 0.0) percent = 0.0;
    if (percent > 100.0) percent = 100.0;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.volume_percent = percent;
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char args[64];
    snprintf(args, sizeof(args), "{\"percent\":%.1f}", percent);
    return send_simple_action(c, "volume", args, REQ_ACTION);
}

bool mzt_ipc_repeat(mzt_ipc *c, const char *mode) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    copy_str(c->st.repeat_mode, sizeof(c->st.repeat_mode), mode);
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char qmode[64];
    if (mzt_json_quote(mode, qmode, sizeof(qmode)) == 0U) return false;
    char args[96];
    snprintf(args, sizeof(args), "{\"mode\":%s}", qmode);
    c->st.state_version++;
    return send_simple_action(c, "repeat", args, REQ_REPEAT);
}

bool mzt_ipc_shuffle(mzt_ipc *c, const char *mode) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    copy_str(c->st.shuffle_mode, sizeof(c->st.shuffle_mode), mode);
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char qmode[64];
    if (mzt_json_quote(mode, qmode, sizeof(qmode)) == 0U) return false;
    char args[96];
    snprintf(args, sizeof(args), "{\"mode\":%s}", qmode);
    c->st.state_version++;
    return send_simple_action(c, "shuffle", args, REQ_SHUFFLE);
}

void mzt_ipc_set_queue_slice_prefs(mzt_ipc *c, int limit, bool around_current) {
    if (c == NULL) return;
    if (limit < 20) limit = 20;
    if (limit > 500) limit = 500;
    c->last_slice_limit = limit;
    c->last_slice_around_current = around_current;
}

bool mzt_ipc_queue_jump(mzt_ipc *c, const char *occurrence_id, int fallback_index) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->demo_undo_index = c->st.current_index;
        c->demo_has_undo = true;
        c->demo_has_redo = false;
        if (occurrence_id != NULL && occurrence_id[0] != '\0') {
            for (size_t i = 0; i < c->st.queue_count; ++i) {
                if (strcmp(c->st.queue_items[i].occurrence_id, occurrence_id) == 0) {
                    demo_select_index(c, (int)i);
                    return true;
                }
            }
        }
        demo_select_index(c, fallback_index);
        return true;
    }

    char args[384];
    if (occurrence_id != NULL && occurrence_id[0] != '\0') {
        char occ_q[256];
        if (mzt_json_quote(occurrence_id, occ_q, sizeof(occ_q)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"occurrence\":%s}", occ_q);
    } else {
        snprintf(args, sizeof(args), "{\"index\":%d}", fallback_index);
    }
    return send_simple_action(c, "queue-jump", args, REQ_ACTION);
}

bool mzt_ipc_queue_undo(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->demo_has_undo) {
            int cur = c->st.current_index;
            demo_select_index(c, c->demo_undo_index);
            c->demo_undo_index = cur;
            c->demo_has_undo = false;
            c->demo_has_redo = true;
        }
        return true;
    }
    return send_simple_action(c, "queue-undo", "{}", REQ_UNDO_REDO);
}

bool mzt_ipc_queue_redo(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->demo_has_redo) {
            int cur = c->st.current_index;
            demo_select_index(c, c->demo_undo_index);
            c->demo_undo_index = cur;
            c->demo_has_redo = false;
            c->demo_has_undo = true;
        }
        return true;
    }
    return send_simple_action(c, "queue-redo", "{}", REQ_UNDO_REDO);
}

bool mzt_ipc_queue_clear(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.queue_count = 0U;
        c->st.queue_total = 0;
        c->st.current_index = -1;
        c->st.is_playing = false;
        copy_str(c->st.playback_state, sizeof(c->st.playback_state), "Stopped");
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "queue-clear", "{}", REQ_UNDO_REDO);
}

bool mzt_ipc_queue_append_path(mzt_ipc *c, const char *path) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char qpath[1024];
    if (mzt_json_quote(path, qpath, sizeof(qpath)) == 0U) return false;
    char args[1200];
    snprintf(args, sizeof(args), "{\"paths\":[%s]}", qpath);
    return send_simple_action(c, "queue-append", args, REQ_UNDO_REDO);
}

bool mzt_ipc_queue_play_next_path(mzt_ipc *c, const char *path) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char qpath[1024];
    if (mzt_json_quote(path, qpath, sizeof(qpath)) == 0U) return false;
    char args[1200];
    snprintf(args, sizeof(args), "{\"paths\":[%s]}", qpath);
    return send_simple_action(c, "queue-play-next", args, REQ_UNDO_REDO);
}

bool mzt_ipc_queue_remove(mzt_ipc *c, const char *occurrence_id, int fallback_row) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char args[384];
    if (occurrence_id != NULL && occurrence_id[0] != '\0') {
        char qocc[256];
        if (mzt_json_quote(occurrence_id, qocc, sizeof(qocc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"occurrences\":[%s]}", qocc);
    } else if (fallback_row >= 0) {
        snprintf(args, sizeof(args), "{\"rows\":[%d]}", fallback_row);
    } else {
        return false;
    }
    return send_simple_action(c, "queue-remove", args, REQ_UNDO_REDO);
}

bool mzt_ipc_play_file(mzt_ipc *c, const char *path) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char qpath[1024];
    if (mzt_json_quote(path, qpath, sizeof(qpath)) == 0U) return false;
    char args[1200];
    snprintf(args, sizeof(args), "{\"path\":%s}", qpath);
    return send_simple_action(c, "play-file", args, REQ_ACTION);
}

bool mzt_ipc_stop_after_set(mzt_ipc *c, const char *kind, int value) {
    if (c == NULL || kind == NULL || kind[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.stop_after_active = (strcmp(kind, "none") != 0);
        copy_str(c->st.stop_after_kind, sizeof(c->st.stop_after_kind), kind);
        c->st.state_version++;
        return true;
    }
    char qk[64];
    if (mzt_json_quote(kind, qk, sizeof(qk)) == 0U) return false;
    char args[160];
    snprintf(args, sizeof(args), "{\"kind\":%s,\"value\":%d}", qk, value);
    return send_simple_action(c, "stop-after-set", args, REQ_ACTION);
}

bool mzt_ipc_set_autoplay(mzt_ipc *c, bool enabled) {
    if (c == NULL) return false;
    c->st.queue_autoplay = enabled;
    c->st.queue_autoplay_known = true;
    c->st.state_version++;
    if (c->st.conn != MZT_CONN_CONNECTED) return true;
    char args[64];
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return send_simple_action(c, "queue-set-autoplay", args, REQ_ACTION);
}

bool mzt_ipc_set_live_mirror(mzt_ipc *c, bool enabled) {
    if (c == NULL) return false;
    c->st.queue_live_mirror = enabled;
    c->st.state_version++;
    if (c->st.conn != MZT_CONN_CONNECTED) return true;
    char args[64];
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return send_simple_action(c, "queue-set-live-mirror", args, REQ_ACTION);
}

bool mzt_ipc_fetch_library_artists(mzt_ipc *c, const char *group_mode, const char *filter,
                                   const char *sort, const char *dir, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char qg[64], qf[512], qs[64], qd[32];
    if (mzt_json_quote(group_mode != NULL && group_mode[0] != '\0' ? group_mode : "album_artist",
                       qg, sizeof(qg)) == 0U) return false;
    if (mzt_json_quote(filter != NULL ? filter : "", qf, sizeof(qf)) == 0U) return false;
    if (mzt_json_quote(sort != NULL && sort[0] != '\0' ? sort : "name", qs, sizeof(qs)) == 0U) return false;
    if (mzt_json_quote(dir != NULL && dir[0] != '\0' ? dir : "asc", qd, sizeof(qd)) == 0U) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 250;
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"library-artists\",\"args\":{\"group_mode\":%s,\"filter\":%s,"
             "\"sort\":%s,\"dir\":%s,\"offset\":%d,\"limit\":%d}}",
             qg, qf, qs, qd, offset, limit);
    if (!send_json_line(c, buf, REQ_LIB_ARTISTS, offset, limit)) return false;
    c->st.lib_artists_loading = true;
    return true;
}

bool mzt_ipc_fetch_library_albums(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *filter, const char *sort, const char *dir,
                                  int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char qg[64], qa[512], qf[512], qs[64], qd[32];
    if (mzt_json_quote(group_mode != NULL && group_mode[0] != '\0' ? group_mode : "album_artist",
                       qg, sizeof(qg)) == 0U) return false;
    if (mzt_json_quote(artist != NULL ? artist : "", qa, sizeof(qa)) == 0U) return false;
    if (mzt_json_quote(filter != NULL ? filter : "", qf, sizeof(qf)) == 0U) return false;
    if (mzt_json_quote(sort != NULL && sort[0] != '\0' ? sort : "title", qs, sizeof(qs)) == 0U) return false;
    if (mzt_json_quote(dir != NULL && dir[0] != '\0' ? dir : "asc", qd, sizeof(qd)) == 0U) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 256;
    char buf[1600];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"library-albums\",\"args\":{\"group_mode\":%s,\"artist\":%s,"
             "\"filter\":%s,\"sort\":%s,\"dir\":%s,\"offset\":%d,\"limit\":%d}}",
             qg, qa, qf, qs, qd, offset, limit);
    if (!send_json_line(c, buf, REQ_LIB_ALBUMS, offset, limit)) return false;
    c->st.lib_albums_loading = true;
    return true;
}

bool mzt_ipc_fetch_library_tracks(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *album, const char *filter, const char *sort,
                                  const char *dir, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char qg[64], qa[512], qal[512], qf[512], qs[64], qd[32];
    if (mzt_json_quote(group_mode != NULL && group_mode[0] != '\0' ? group_mode : "album_artist",
                       qg, sizeof(qg)) == 0U) return false;
    if (mzt_json_quote(artist != NULL ? artist : "", qa, sizeof(qa)) == 0U) return false;
    if (mzt_json_quote(filter != NULL ? filter : "", qf, sizeof(qf)) == 0U) return false;
    if (mzt_json_quote(sort != NULL && sort[0] != '\0' ? sort : "album_track", qs, sizeof(qs)) == 0U) return false;
    if (mzt_json_quote(dir != NULL && dir[0] != '\0' ? dir : "asc", qd, sizeof(qd)) == 0U) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 512;

    char albums_json[560];
    if (album != NULL && album[0] != '\0') {
        if (mzt_json_quote(album, qal, sizeof(qal)) == 0U) return false;
        snprintf(albums_json, sizeof(albums_json), "[%s]", qal);
    } else {
        copy_str(albums_json, sizeof(albums_json), "[]");
    }

    char buf[2400];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"library-tracks\",\"args\":{\"group_mode\":%s,\"artist\":%s,"
             "\"albums\":%s,\"filter\":%s,\"sort\":%s,\"dir\":%s,\"offset\":%d,\"limit\":%d}}",
             qg, qa, albums_json, qf, qs, qd, offset, limit);
    if (!send_json_line(c, buf, REQ_LIB_TRACKS, offset, limit)) return false;
    c->st.lib_tracks_loading = true;
    return true;
}

bool mzt_ipc_fetch_track_details(mzt_ipc *c, const char *path) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || path == NULL || path[0] == '\0') return false;
    char qp[1024];
    if (mzt_json_quote(path, qp, sizeof(qp)) == 0U) return false;
    char buf[1200];
    snprintf(buf, sizeof(buf), "{\"command\":\"library-track-details\",\"args\":{\"path\":%s}}", qp);
    return send_json_line(c, buf, REQ_TRACK_DETAILS, 0, 0);
}

const char *mzt_ipc_artwork_lookup(const mzt_ipc_state *st, const char *req_key,
                                   bool *out_pending, bool *out_resolved) {
    if (out_pending != NULL) *out_pending = false;
    if (out_resolved != NULL) *out_resolved = false;
    if (st == NULL || req_key == NULL || req_key[0] == '\0') return NULL;
    for (int i = 0; i < MZT_ART_CACHE_CAP; ++i) {
        const mzt_art_entry *e = &st->art_cache[i];
        if (e->occupied && strcmp(e->req_key, req_key) == 0) {
            if (out_pending != NULL) *out_pending = e->pending;
            if (out_resolved != NULL) *out_resolved = e->resolved;
            if (e->resolved && e->hit && e->png_path[0] != '\0') return e->png_path;
            return NULL;
        }
    }
    return NULL;
}

bool mzt_ipc_artwork_resolve_local(mzt_ipc *c, const char *req_key,
                                   const char *directory, const char *path, int size) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || req_key == NULL || req_key[0] == '\0') return false;
    if ((directory == NULL || directory[0] == '\0') && (path == NULL || path[0] == '\0')) return false;
    if (c->art_inflight >= MAX_ART_INFLIGHT) return false;

    bool pend = false;
    bool res = false;
    (void)mzt_ipc_artwork_lookup(&c->st, req_key, &pend, &res);
    if (pend || res) return false;

    if (size <= 0) size = 256;
    char qdir[1024], qpath[1024];
    if (mzt_json_quote(directory != NULL ? directory : "", qdir, sizeof(qdir)) == 0U) return false;
    if (mzt_json_quote(path != NULL ? path : "", qpath, sizeof(qpath)) == 0U) return false;

    char buf[2400];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"artwork-resolve\",\"args\":{\"source\":\"local\","
             "\"directory\":%s,\"path\":%s,\"size\":%d,\"delivery\":\"path\"}}",
             qdir, qpath, size);
    if (!send_json_line_full(c, buf, REQ_ARTWORK_LOCAL, 0, 0, 0, req_key, NULL)) return false;

    mzt_art_entry *e = art_cache_find_or_alloc(&c->st, req_key);
    if (e != NULL) {
        e->pending = true;
        e->resolved = false;
        e->hit = false;
    }
    c->art_inflight++;
    return true;
}

bool mzt_ipc_artwork_resolve_current(mzt_ipc *c, int size) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (c->art_inflight >= MAX_ART_INFLIGHT) return false;
    if (size <= 0) size = 256;
    const char *ckey = c->st.current_artwork_key[0] != '\0' ? c->st.current_artwork_key : "__current__";
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"artwork-resolve\",\"args\":{\"source\":\"current\","
             "\"size\":%d,\"delivery\":\"path\"}}",
             size);
    if (!send_json_line_full(c, buf, REQ_ARTWORK_CURRENT, 0, 0, 0, ckey, NULL)) return false;
    c->art_inflight++;
    return true;
}

bool mzt_ipc_artwork_resolve_extension(mzt_ipc *c, const char *req_key,
                                       const char *extension_id, const char *connection_id,
                                       const char *artwork_ref, const char *sha256, int size) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || req_key == NULL || req_key[0] == '\0' ||
        extension_id == NULL || extension_id[0] == '\0' ||
        artwork_ref == NULL || artwork_ref[0] == '\0') {
        return false;
    }
    if (c->art_inflight >= MAX_ART_INFLIGHT) return false;

    bool pend = false;
    bool res = false;
    (void)mzt_ipc_artwork_lookup(&c->st, req_key, &pend, &res);
    if (pend || res) return false;

    if (size <= 0) size = 256;
    char qext[256], qconn[256], qref[512], qsha[256];
    if (mzt_json_quote(extension_id, qext, sizeof(qext)) == 0U) return false;
    if (mzt_json_quote(connection_id != NULL ? connection_id : "", qconn, sizeof(qconn)) == 0U) return false;
    if (mzt_json_quote(artwork_ref, qref, sizeof(qref)) == 0U) return false;
    if (mzt_json_quote(sha256 != NULL ? sha256 : "", qsha, sizeof(qsha)) == 0U) return false;

    char buf[1600];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"artwork-resolve\",\"args\":{\"source\":\"extension\","
             "\"extension_id\":%s,\"connection_id\":%s,\"artwork_ref\":%s,"
             "\"sha256\":%s,\"size\":%d,\"delivery\":\"path\"}}",
             qext, qconn, qref, qsha, size);
    if (!send_json_line_full(c, buf, REQ_ARTWORK_EXT, 0, 0, 0, req_key, NULL)) return false;

    mzt_art_entry *e = art_cache_find_or_alloc(&c->st, req_key);
    if (e != NULL) {
        e->pending = true;
        e->resolved = false;
        e->hit = false;
    }
    c->art_inflight++;
    return true;
}

bool mzt_ipc_fetch_playlists(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    bool a = send_json_line(c, "{\"command\":\"playlists-list\",\"args\":{}}", REQ_PLAYLISTS_LIST, 0, 0);
    bool b = send_json_line(c, "{\"command\":\"queue-snapshots-list\",\"args\":{}}", REQ_QUEUE_SNAPSHOTS, 0, 0);
    return a && b;
}

bool mzt_ipc_fetch_playlist_tracks(mzt_ipc *c, int64_t id, const char *core_id, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 500;
    char buf[512];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"playlist-tracks\",\"args\":{\"core_id\":%s,\"offset\":%d,\"limit\":%d}}",
                 qc, offset, limit);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"playlist-tracks\",\"args\":{\"id\":%lld,\"offset\":%d,\"limit\":%d}}",
                 (long long)id, offset, limit);
    }
    return send_json_line_full(c, buf, REQ_PLAYLIST_TRACKS, offset, limit, id, NULL, core_id);
}

bool mzt_ipc_playlist_play(mzt_ipc *c, int64_t id, const char *core_id, int start_index) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[384];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s,\"index\":%d}", qc, start_index);
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld,\"index\":%d}", (long long)id, start_index);
    }
    return send_simple_action(c, "playlist-play", args, REQ_ACTION);
}

bool mzt_ipc_playlist_enqueue(mzt_ipc *c, int64_t id, const char *core_id, bool play_next) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[384];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s,\"play_next\":%s}", qc, play_next ? "true" : "false");
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld,\"play_next\":%s}", (long long)id, play_next ? "true" : "false");
    }
    return send_simple_action(c, "playlist-enqueue", args, REQ_ACTION);
}

bool mzt_ipc_playlist_create(mzt_ipc *c, const char *name, const char *comment) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || name == NULL || name[0] == '\0') return false;
    char qn[512], qc[512];
    if (mzt_json_quote(name, qn, sizeof(qn)) == 0U) return false;
    if (mzt_json_quote(comment != NULL ? comment : "", qc, sizeof(qc)) == 0U) return false;
    char args[1200];
    snprintf(args, sizeof(args), "{\"name\":%s,\"comment\":%s}", qn, qc);
    return send_simple_action(c, "playlist-create", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_playlist_rename(mzt_ipc *c, int64_t id, const char *core_id, const char *new_name) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || new_name == NULL || new_name[0] == '\0') return false;
    char qn[512];
    if (mzt_json_quote(new_name, qn, sizeof(qn)) == 0U) return false;
    char args[900];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s,\"name\":%s}", qc, qn);
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld,\"name\":%s}", (long long)id, qn);
    }
    return send_simple_action(c, "playlist-rename", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_playlist_delete(mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[384];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s}", qc);
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld}", (long long)id);
    }
    return send_simple_action(c, "playlist-delete", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_snapshot_restore(mzt_ipc *c, const char *key, int play_index) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || key == NULL || key[0] == '\0') return false;
    char qk[384];
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    char args[512];
    if (play_index >= 0) {
        snprintf(args, sizeof(args), "{\"key\":%s,\"play_index\":%d}", qk, play_index);
    } else {
        snprintf(args, sizeof(args), "{\"key\":%s}", qk);
    }
    return send_simple_action(c, "queue-snapshot-restore", args, REQ_ACTION);
}

bool mzt_ipc_fetch_snapshot_tracks(mzt_ipc *c, const char *key, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || key == NULL || key[0] == '\0') return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 500;
    char qk[384];
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    char buf[640];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"queue-snapshot-tracks\",\"args\":{\"key\":%s,\"offset\":%d,\"limit\":%d}}",
             qk, offset, limit);
    return send_json_line_full(c, buf, REQ_SNAPSHOT_TRACKS, offset, limit, 0, NULL, key);
}

bool mzt_ipc_snapshot_save_as(mzt_ipc *c, const char *name) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || name == NULL || name[0] == '\0') return false;
    char qn[512];
    if (mzt_json_quote(name, qn, sizeof(qn)) == 0U) return false;
    char args[600];
    snprintf(args, sizeof(args), "{\"name\":%s}", qn);
    return send_simple_action(c, "queue-snapshot-save-as", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_snapshot_remove(mzt_ipc *c, const char *key) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || key == NULL || key[0] == '\0') return false;
    char qk[384];
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    char args[512];
    snprintf(args, sizeof(args), "{\"keys\":[%s]}", qk);
    return send_simple_action(c, "queue-snapshots-remove", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_fetch_files_roots(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"files-roots\",\"args\":{}}", REQ_FILES_ROOTS, 0, 0);
}

bool mzt_ipc_fetch_files_list(mzt_ipc *c, const char *mode, const char *directory,
                              int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char qm[32], qd[1024];
    if (mzt_json_quote(mode != NULL && mode[0] != '\0' ? mode : "library", qm, sizeof(qm)) == 0U) return false;
    if (mzt_json_quote(directory != NULL ? directory : "", qd, sizeof(qd)) == 0U) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 500;
    char buf[1400];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"files-list\",\"args\":{\"mode\":%s,\"directory\":%s,"
             "\"offset\":%d,\"limit\":%d}}",
             qm, qd, offset, limit);
    return send_json_line(c, buf, REQ_FILES_LIST, offset, limit);
}

bool mzt_ipc_fetch_history(mzt_ipc *c, int offset, int limit, const char *filter, const char *dest_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 200;
    char qf[512], qd[192];
    if (mzt_json_quote(filter != NULL ? filter : "", qf, sizeof(qf)) == 0U) return false;
    if (mzt_json_quote(dest_id != NULL ? dest_id : "", qd, sizeof(qd)) == 0U) return false;
    char buf[960];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"history-list\",\"args\":{\"offset\":%d,\"limit\":%d,"
             "\"filter\":%s,\"destination_id\":%s}}",
             offset, limit, qf, qd);
    return send_json_line(c, buf, REQ_HISTORY_LIST, offset, limit);
}

bool mzt_ipc_fetch_history_stats(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"history-stats\",\"args\":{}}", REQ_HISTORY_STATS, 0, 0);
}

bool mzt_ipc_fetch_scrobblers(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"scrobblers-status\",\"args\":{}}", REQ_SCROBBLERS_STATUS, 0, 0);
}

bool mzt_ipc_scrobblers_set_offline(mzt_ipc *c, bool offline) {
    if (c == NULL) return false;
    c->st.scrobblers_offline = offline;
    c->st.state_version++;
    if (c->st.conn != MZT_CONN_CONNECTED) return true;
    char args[64];
    snprintf(args, sizeof(args), "{\"offline\":%s}", offline ? "true" : "false");
    return send_simple_action(c, "scrobblers-set-offline", args, REQ_SCROBBLERS_STATUS);
}

bool mzt_ipc_rate_track(mzt_ipc *c, const char *path, int rating0to100, bool clear) {
    if (c == NULL) return false;
    if (rating0to100 < 0) rating0to100 = 0;
    if (rating0to100 > 100) rating0to100 = 100;
    if (path == NULL || path[0] == '\0' || strcmp(path, c->st.current_path) == 0) {
        c->st.current_rating = clear ? -1 : rating0to100;
        c->st.state_version++;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return true;

    char args[1200];
    if (path != NULL && path[0] != '\0') {
        char qp[1024];
        if (mzt_json_quote(path, qp, sizeof(qp)) == 0U) return false;
        if (clear) {
            snprintf(args, sizeof(args), "{\"path\":%s,\"clear\":true}", qp);
        } else {
            snprintf(args, sizeof(args), "{\"path\":%s,\"rating\":%d}", qp, rating0to100);
        }
    } else if (clear) {
        copy_str(args, sizeof(args), "{\"clear\":true}");
    } else {
        snprintf(args, sizeof(args), "{\"rating\":%d}", rating0to100);
    }
    return send_simple_action(c, "rate", args, REQ_ACTION);
}

bool mzt_ipc_prefer_track(mzt_ipc *c, const char *path, const char *preference) {
    if (c == NULL || preference == NULL || preference[0] == '\0') return false;
    if (path == NULL || path[0] == '\0' || strcmp(path, c->st.current_path) == 0) {
        copy_str(c->st.current_preference, sizeof(c->st.current_preference),
                 strcmp(preference, "clear") == 0 ? "" : preference);
        c->st.state_version++;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return true;

    char qpref[64];
    if (mzt_json_quote(preference, qpref, sizeof(qpref)) == 0U) return false;
    char args[1200];
    if (path != NULL && path[0] != '\0') {
        char qp[1024];
        if (mzt_json_quote(path, qp, sizeof(qp)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"path\":%s,\"preference\":%s}", qp, qpref);
    } else {
        snprintf(args, sizeof(args), "{\"preference\":%s}", qpref);
    }
    return send_simple_action(c, "prefer", args, REQ_ACTION);
}

bool mzt_ipc_rate_album(mzt_ipc *c, const char *album_artist, const char *album_title,
                        int rating0to100, bool clear) {
    if (c == NULL || album_artist == NULL || album_title == NULL) return false;
    if (rating0to100 < 0) rating0to100 = 0;
    if (rating0to100 > 100) rating0to100 = 100;
    if (c->st.conn != MZT_CONN_CONNECTED) return true;

    char qaa[512], qat[512];
    if (mzt_json_quote(album_artist, qaa, sizeof(qaa)) == 0U) return false;
    if (mzt_json_quote(album_title, qat, sizeof(qat)) == 0U) return false;
    char args[1200];
    if (clear) {
        snprintf(args, sizeof(args), "{\"album_artist\":%s,\"album_title\":%s,\"clear\":true}", qaa, qat);
    } else {
        snprintf(args, sizeof(args), "{\"album_artist\":%s,\"album_title\":%s,\"rating\":%d}",
                 qaa, qat, rating0to100);
    }
    return send_simple_action(c, "rate-album", args, REQ_ACTION);
}

bool mzt_ipc_radio_status(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"radio-status\",\"args\":{}}", REQ_RADIO_STATUS, 0, 0);
}

bool mzt_ipc_radio_toggle(mzt_ipc *c, const char *artist, const char *seed_path) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.radio_active = !c->st.radio_active;
        c->st.state_version++;
        return true;
    }
    char args[1400];
    if (artist != NULL && artist[0] != '\0') {
        char qa[512];
        if (mzt_json_quote(artist, qa, sizeof(qa)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"artist\":%s}", qa);
    } else if (seed_path != NULL && seed_path[0] != '\0') {
        char qp[1024];
        if (mzt_json_quote(seed_path, qp, sizeof(qp)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"seed_paths\":[%s]}", qp);
    } else {
        copy_str(args, sizeof(args), "{}");
    }
    return send_simple_action(c, "radio-toggle", args, REQ_RADIO_STATUS);
}

bool mzt_ipc_start_radio(mzt_ipc *c, const char *path) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.radio_active = true;
        c->st.state_version++;
        return true;
    }
    char args[1200];
    if (path != NULL && path[0] != '\0') {
        char qp[1024];
        if (mzt_json_quote(path, qp, sizeof(qp)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"path\":%s}", qp);
    } else {
        copy_str(args, sizeof(args), "{}");
    }
    return send_simple_action(c, "start-radio", args, REQ_ACTION);
}

bool mzt_ipc_start_artist_radio(mzt_ipc *c, const char *artist) {
    if (c == NULL || artist == NULL || artist[0] == '\0') return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.radio_active = true;
        c->st.state_version++;
        return true;
    }
    char qa[512];
    if (mzt_json_quote(artist, qa, sizeof(qa)) == 0U) return false;
    char args[600];
    snprintf(args, sizeof(args), "{\"artist\":%s}", qa);
    return send_simple_action(c, "start-artist-radio", args, REQ_ACTION);
}

bool mzt_ipc_stop_radio(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.radio_active = false;
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "stop-radio", "{}", REQ_ACTION);
}

bool mzt_ipc_stop(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.is_playing = false;
        copy_str(c->st.playback_state, sizeof(c->st.playback_state), "Stopped");
        c->st.elapsed_sec = 0.0;
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "stop", "{}", REQ_ACTION);
}

bool mzt_ipc_library_scan_start(mzt_ipc *c, bool force) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[64];
    snprintf(args, sizeof(args), "{\"force\":%s}", force ? "true" : "false");
    return send_simple_action(c, "library-scan-start", args, REQ_ACTION);
}

bool mzt_ipc_library_scan_cancel(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "library-scan-cancel", "{}", REQ_ACTION);
}

bool mzt_ipc_queue_deduplicate(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "queue-deduplicate", "{}", REQ_ACTION);
}

bool mzt_ipc_queue_collapse_play_next(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "queue-collapse-play-next", "{}", REQ_ACTION);
}

bool mzt_ipc_queue_move(mzt_ipc *c, const char *occurrence_id, int fallback_row, int destination) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (destination < 0) destination = 0;
    char args[384];
    if (occurrence_id != NULL && occurrence_id[0] != '\0') {
        char qo[256];
        if (mzt_json_quote(occurrence_id, qo, sizeof(qo)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"occurrences\":[%s],\"destination\":%d}", qo, destination);
    } else if (fallback_row >= 0) {
        snprintf(args, sizeof(args), "{\"rows\":[%d],\"destination\":%d}", fallback_row, destination);
    } else {
        return false;
    }
    return send_simple_action(c, "queue-move", args, REQ_ACTION);
}

bool mzt_ipc_track_flags_set(mzt_ipc *c, const char *path, const char *flag, bool on) {
    if (c == NULL || flag == NULL || flag[0] == '\0') return false;
    const char *p = (path != NULL && path[0] != '\0') ? path : c->st.current_path;
    if (p == NULL || p[0] == '\0') return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        if (strcmp(flag, "never_radio") == 0) c->st.track_details.never_radio = on;
        else if (strcmp(flag, "no_learn") == 0) c->st.track_details.no_learn = on;
        c->st.state_version++;
        return true;
    }
    char qp[1024], qf[64];
    if (mzt_json_quote(p, qp, sizeof(qp)) == 0U) return false;
    if (mzt_json_quote(flag, qf, sizeof(qf)) == 0U) return false;
    char args[1280];
    snprintf(args, sizeof(args), "{\"flag\":%s,\"on\":%s,\"paths\":[%s]}",
             qf, on ? "true" : "false", qp);
    return send_simple_action(c, "track-flags-set", args, REQ_ACTION);
}

bool mzt_ipc_playlist_add_item(mzt_ipc *c, int64_t id, const char *core_id, const char *path) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || path == NULL || path[0] == '\0') return false;
    char qp[1024];
    if (mzt_json_quote(path, qp, sizeof(qp)) == 0U) return false;
    char args[1400];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"id\":%lld,\"core_id\":%s,\"paths\":[%s]}",
                 (long long)id, qc, qp);
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld,\"paths\":[%s]}", (long long)id, qp);
    }
    return send_simple_action(c, "playlist-add-items", args, REQ_ACTION);
}

bool mzt_ipc_start_mix(mzt_ipc *c, const char *mode) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.radio_active = true;
        copy_str(c->st.radio_kind, sizeof(c->st.radio_kind), mode);
        c->st.state_version++;
        return true;
    }
    char qm[64];
    if (mzt_json_quote(mode, qm, sizeof(qm)) == 0U) return false;
    char args[128];
    snprintf(args, sizeof(args), "{\"mode\":%s}", qm);
    return send_simple_action(c, "start-mix", args, REQ_ACTION);
}

bool mzt_ipc_radio_set_adventurous(mzt_ipc *c, bool adventurous) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) {
        c->st.state_version++;
        return true;
    }
    char args[96];
    snprintf(args, sizeof(args), "{\"adventurous\":%s,\"persist\":false}",
             adventurous ? "true" : "false");
    return send_simple_action(c, "radio-config-set", args, REQ_ACTION);
}

bool mzt_ipc_fetch_extensions_list(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"extensions-list\",\"args\":{}}", REQ_EXTENSIONS_LIST, 0, 0);
}

bool mzt_ipc_ext_catalogue_open(mzt_ipc *c, const char *extension_id, const char *destination) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qe[256], qd[128];
    const char *dst = (destination != NULL && destination[0] != '\0') ? destination : "home";
    if (mzt_json_quote(extension_id, qe, sizeof(qe)) == 0U) return false;
    if (mzt_json_quote(dst, qd, sizeof(qd)) == 0U) return false;
    c->st.ext_loading = true;
    c->st.ext_error[0] = '\0';
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-catalogue-open\",\"args\":{\"extension_id\":%s,\"destination\":%s}}",
             qe, qd);
    return send_json_line_full(c, buf, REQ_EXT_CAT_OPEN, 0, 0, 0, NULL, extension_id);
}

bool mzt_ipc_ext_catalogue_browse(mzt_ipc *c, const char *destination, const char *cursor) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open) return false;
    char qr[256], qd[128], qc[256];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    const char *dst = (destination != NULL && destination[0] != '\0') ? destination : c->st.ext_destination;
    if (mzt_json_quote(dst, qd, sizeof(qd)) == 0U) return false;
    copy_str(c->st.ext_destination, sizeof(c->st.ext_destination), dst);
    c->st.ext_loading = true;

    char buf[800];
    if (cursor != NULL && cursor[0] != '\0') {
        if (mzt_json_quote(cursor, qc, sizeof(qc)) == 0U) return false;
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extension-catalogue-browse\",\"args\":{\"route_id\":%s,"
                 "\"destination\":%s,\"cursor\":%s}}",
                 qr, qd, qc);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extension-catalogue-browse\",\"args\":{\"route_id\":%s,"
                 "\"destination\":%s}}",
                 qr, qd);
    }
    return send_json_line(c, buf, REQ_EXT_CAT_BROWSE, 0, 0);
}

bool mzt_ipc_ext_catalogue_search(mzt_ipc *c, const char *query, const char *cursor) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        query == NULL || query[0] == '\0') {
        return false;
    }
    char qr[256], qq[512], qc[256];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    if (mzt_json_quote(query, qq, sizeof(qq)) == 0U) return false;
    c->st.ext_loading = true;

    char buf[1200];
    if (cursor != NULL && cursor[0] != '\0') {
        if (mzt_json_quote(cursor, qc, sizeof(qc)) == 0U) return false;
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extension-catalogue-search\",\"args\":{\"route_id\":%s,"
                 "\"query\":%s,\"cursor\":%s}}",
                 qr, qq, qc);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extension-catalogue-search\",\"args\":{\"route_id\":%s,\"query\":%s}}",
                 qr, qq);
    }
    return send_json_line(c, buf, REQ_EXT_CAT_BROWSE, 0, 0);
}

bool mzt_ipc_ext_catalogue_detail(mzt_ipc *c, const char *service, const char *item_type,
                                  const char *key, const char *kind) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        key == NULL || key[0] == '\0') {
        return false;
    }
    char qr[256], qs[128], qi[128], qk[384], qkd[64];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    if (mzt_json_quote(service != NULL ? service : "", qs, sizeof(qs)) == 0U) return false;
    if (mzt_json_quote(item_type != NULL ? item_type : "", qi, sizeof(qi)) == 0U) return false;
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    if (mzt_json_quote(kind != NULL ? kind : "", qkd, sizeof(qkd)) == 0U) return false;
    c->st.ext_loading = true;
    char buf[1200];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-catalogue-detail\",\"args\":{\"route_id\":%s,"
             "\"service\":%s,\"item\":%s,\"key\":%s,\"kind\":%s}}",
             qr, qs, qi, qk, qkd);
    return send_json_line(c, buf, REQ_EXT_CAT_DETAIL, 0, 0);
}

bool mzt_ipc_ext_catalogue_direct_action(mzt_ipc *c, const char *action, int row_index, bool detail) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        action == NULL || action[0] == '\0') {
        return false;
    }
    char qr[256], qa[64];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    if (mzt_json_quote(action, qa, sizeof(qa)) == 0U) return false;
    char args[512];
    snprintf(args, sizeof(args),
             "{\"route_id\":%s,\"action\":%s,\"rows\":[%d],\"detail\":%s}",
             qr, qa, row_index, detail ? "true" : "false");
    return send_simple_action(c, "extension-catalogue-direct-action", args, REQ_ACTION);
}

bool mzt_ipc_ext_accounts_list(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qe[256];
    if (mzt_json_quote(extension_id, qe, sizeof(qe)) == 0U) return false;
    char buf[384];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-accounts-list\",\"args\":{\"extension_id\":%s}}", qe);
    return send_json_line(c, buf, REQ_EXT_ACCOUNTS, 0, 0);
}

const mzt_track *mzt_ipc_queue_item_at(const mzt_ipc_state *st, int global_index) {
    if (st == NULL || global_index < 0 || st->queue_count == 0U) return NULL;
    int local = global_index - st->queue_slice_offset;
    if (local >= 0 && (size_t)local < st->queue_count && st->queue_items[local].index == global_index) {
        return &st->queue_items[local];
    }
    for (size_t i = 0; i < st->queue_count; ++i) {
        if (st->queue_items[i].index == global_index) return &st->queue_items[i];
    }
    if (local >= 0 && (size_t)local < st->queue_count) {
        return &st->queue_items[local];
    }
    return NULL;
}
