#define _GNU_SOURCE
#include "desktop_control.h"
#include "json.h"
#include "sha256.h"
#include "ui_access_actions.h"

#include <SDL3/SDL.h>
#include <umber-shell/host.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* IpcSocket::controlPath and desktopLockPath are independent of the runtime
 * owner. Keep the desktop lease across startup, hidden windows and shutdown. */
static int lease = -1, listener = -1;
static char lock_path[PATH_MAX], profile_id[65];
static struct sockaddr_un address = {.sun_family = AF_UNIX};
static struct stat bound_socket;

static bool same_file(const char *path, const struct stat *expected) {
    struct stat current;
    return lstat(path, &current) == 0 && current.st_dev == expected->st_dev &&
           current.st_ino == expected->st_ino;
}

static void release_desktop(void) {
    if (listener >= 0) {
        if (same_file(address.sun_path, &bound_socket)) unlink(address.sun_path);
        close(listener);
    }
    if (lease >= 0) {
        struct stat st;
        if (fstat(lease, &st) == 0 && same_file(lock_path, &st)) unlink(lock_path);
        close(lease);
    }
}

/* QLockFile uses exclusive creation, an advisory lock and a PID/name/host
 * record. Probe the advisory lock first on complete records so PID reuse after
 * a crash or reboot cannot leave an unheld stale lock blocking startup. A fresh
 * empty or partial record may belong to a starter between create and flock. */
static bool remove_stale_lock(const char *host) {
    int fd = open(lock_path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    bool stale = false;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_nlink == 1) {
        char record[1024] = "", owner_host[256];
        int pid;
        ssize_t n = read(fd, record, sizeof(record) - 1);
        if (n > 0 && sscanf(record, "%d\n%*[^\n]\n%255[^\n]", &pid, owner_host) == 2 && pid > 0) {
            stale = !strcmp(host, owner_host);
        } else if (n >= 0) {
            stale = difftime(time(NULL), st.st_mtime) > 30;
        }
        stale = stale && flock(fd, LOCK_EX | LOCK_NB) == 0 &&
                same_file(lock_path, &st) && unlink(lock_path) == 0;
    }
    close(fd);
    return stale;
}

static int control_socket(void) {
    return socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
}

static bool same_user(int fd) {
    struct ucred peer;
    socklen_t size = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid();
}

static bool start_listener(const char *host) {
    if (atexit(release_desktop) != 0) {
        release_desktop();
        return false;
    }
    if (flock(lease, LOCK_EX | LOCK_NB) != 0) return false;
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return false;
    exe[n] = '\0';
    const char *name = strrchr(exe, '/');
    if (dprintf(lease, "%ld\n%s\n%s\n", (long)getpid(), name ? name + 1 : exe, host) < 0) return false;

    struct stat old;
    if (lstat(address.sun_path, &old) == 0) {
        if (!S_ISSOCK(old.st_mode) || old.st_uid != geteuid()) return false;
        int probe = control_socket();
        if (probe < 0) return false;
        bool stale = connect(probe, (struct sockaddr *)&address, sizeof(address)) < 0 &&
                     errno == ECONNREFUSED;
        close(probe);
        if (!stale || !same_file(address.sun_path, &old) || unlink(address.sun_path) != 0) return false;
    }
    listener = control_socket();
    if (listener < 0) return false;
    mode_t mask = umask(0077);
    int result = bind(listener, (struct sockaddr *)&address, sizeof(address));
    umask(mask);
    return result == 0 && lstat(address.sun_path, &bound_socket) == 0 && listen(listener, 16) == 0;
}

static bool matches(const mzt_json *value, const char *expected) {
    return value && value->type == MZT_JSON_STRING && value->u.str.len == strlen(expected) &&
           !memcmp(value->u.str.ptr, expected, value->u.str.len);
}

/* Reads all output of a command and ends it when it takes too long. */
static char *read_process(SDL_Process *process, Uint64 limit_ms, size_t *size, int *code) {
    SDL_IOStream *output = SDL_GetProcessOutput(process);
    Uint64 until = SDL_GetTicks() + limit_ms;
    char *reply = NULL;
    size_t used = 0, capacity = 0;
    bool finished = false;
    while (output) {
        if (used + 1 >= capacity) {
            capacity = capacity ? capacity * 2 : 4096;
            char *grown = SDL_realloc(reply, capacity);
            if (!grown) break;
            reply = grown;
        }
        size_t count = SDL_ReadIO(output, reply + used, capacity - used - 1);
        used += count;
        if (count) continue;
        SDL_IOStatus status = SDL_GetIOStatus(output);
        if (status == SDL_IO_STATUS_EOF) finished = true;
        if (status != SDL_IO_STATUS_NOT_READY || SDL_GetTicks() >= until) break;
        SDL_Delay(5);
    }
    while (finished && !SDL_WaitProcess(process, false, code)) {
        if (SDL_GetTicks() >= until) finished = false;
        else SDL_Delay(5);
    }
    if (!finished) {
        SDL_KillProcess(process, true);
        SDL_WaitProcess(process, true, NULL);
        SDL_free(reply);
        return NULL;
    }
    reply[used] = 0;
    *size = used;
    return reply;
}

/* The CLI owns selection and lineage validation. For a selected pointer, ask
 * its read-only status command to fence the live generation, without opening
 * stores here or invoking runtime start. */
static bool selected_generation(const mzt_paths *paths, const char *profile, char generation[96]) {
    char cli[PATH_MAX];
    const char *base = SDL_GetBasePath();
    if (!base || snprintf(cli, sizeof(cli), "%smuzaiten", base) >= (int)sizeof(cli) ||
        access(cli, X_OK) != 0) strcpy(cli, "muzaiten");
    const char *args[] = {cli, "runtime", "status", "--json", "--data-dir", paths->data_dir,
        "--state-dir", paths->state_dir, "--config-dir", paths->config_dir, "--cache-dir", paths->cache_dir,
        paths->root[0] ? "--state-root" : NULL, paths->root, NULL};
    SDL_Process *process = SDL_CreateProcess(args, true);
    if (!process) return false;
    int code = -1;
    size_t size = 0;
    /* The same wait as for the owner's answer in request_raise. */
    char *reply = read_process(process, 15000, &size, &code);
    SDL_DestroyProcess(process);
    mzt_json *doc = reply ? mzt_json_parse(reply, size) : NULL;
    const char *id = mzt_json_str(mzt_json_get(doc, "generation"), "");
    /* Without a runtime the command fails but still names the selection. */
    bool running = code == 0 && mzt_json_bool(mzt_json_get(doc, "ok"), false);
    bool ok = (running || !mzt_json_bool(mzt_json_get(doc, "running"), true)) &&
              matches(mzt_json_get(doc, "profile"), profile) && *id && strlen(id) < 96;
    if (ok) strcpy(generation, id);
    mzt_json_free(doc);
    SDL_free(reply);
    return ok;
}

static bool expected_generation(const mzt_paths *paths, const char *profile, char generation[96]) {
    const char *id = getenv("MUZAITEN_STORE_GENERATION");
    if (!id || !*id) {
        if (paths->root[0]) return true;
        char pointer[PATH_MAX];
        int n = snprintf(pointer, sizeof(pointer), "%s/generations/selected.cbor", paths->data_dir);
        if (n < 0 || (size_t)n >= sizeof(pointer)) return false;
        struct stat st;
        if (lstat(pointer, &st) != 0) return errno == ENOENT;
        id = "selected";
    }
    if (!strcmp(id, "legacy")) return true;
    if (!strcmp(id, "selected") || !strcmp(id, "core")) return selected_generation(paths, profile, generation);
    if (strncmp(id, "localgen_", 9) || strlen(id) >= 96) return false;
    strcpy(generation, id);
    return true;
}

typedef enum { RAISE_REFUSED, RAISE_OK, RAISE_OWNER_LEFT } raise_result;

static raise_result request_raise(int fd, const char *generation) {
    char quoted[600], line[1024];
    if (!same_user(fd) || !mzt_json_quote(generation, quoted, sizeof(quoted))) return RAISE_REFUSED;
    int n = snprintf(line, sizeof(line),
        "{\"command\":\"raise\",\"args\":{\"store_generation\":%s}}\n", quoted);
    if (n < 0 || (size_t)n >= sizeof(line)) return RAISE_REFUSED;
    if (send(fd, line, (size_t)n, MSG_NOSIGNAL) != n) return RAISE_OWNER_LEFT;

    /* The owner binds before creating its renderer and attaching its runtime. */
    Uint64 until = SDL_GetTicks() + 15000;
    size_t used = 0;
    while (used < sizeof(line)) {
        Uint64 now = SDL_GetTicks();
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (now >= until || poll(&pfd, 1, (int)(until - now)) <= 0) break;
        ssize_t count = recv(fd, line + used, sizeof(line) - used, 0);
        if (count <= 0) return used ? RAISE_REFUSED : RAISE_OWNER_LEFT;
        used += (size_t)count;
        char *end = memchr(line, '\n', used);
        if (!end) continue;
        mzt_json *reply = mzt_json_parse(line, (size_t)(end - line));
        bool ok = mzt_json_bool(mzt_json_get(reply, "ok"), false) &&
            matches(mzt_json_get(mzt_json_get(reply, "status"), "generation"), generation);
        mzt_json_free(reply);
        return ok ? RAISE_OK : RAISE_REFUSED;
    }
    return RAISE_REFUSED;
}

static raise_result raise_owner(const mzt_paths *paths, const char *profile) {
    const char *refuse = getenv("MUZAITEN_REFUSE_SECOND_INSTANCE");
    if (refuse && !strcmp(refuse, "1")) return RAISE_REFUSED;
    char generation[96] = "";
    if (!expected_generation(paths, profile, generation)) return RAISE_REFUSED;
    /* Bridge the small interval between exclusive creation and listen. */
    for (int i = 0; i < 40; i++) {
        int fd = control_socket();
        if (fd < 0) return RAISE_REFUSED;
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0) {
            raise_result result = request_raise(fd, generation);
            close(fd);
            return result;
        }
        int error = errno;
        close(fd);
        if (error != ENOENT && error != ECONNREFUSED && error != EAGAIN) return RAISE_REFUSED;
        if (access(lock_path, F_OK) != 0 && errno == ENOENT) return RAISE_OWNER_LEFT;
        SDL_Delay(25);
    }
    return RAISE_REFUSED;
}

mzt_desktop_result mzt_desktop_acquire(const mzt_paths *paths) {
    char host[256];
    char ctl_path[PATH_MAX];
    char socket_err[256] = "";
    mzt_sha256_hex((const uint8_t *)paths->state_dir, strlen(paths->state_dir), profile_id);
    int len = snprintf(lock_path, sizeof(lock_path), "%s/desktop.lock", paths->state_dir);
    if (mzt_paths_control_socket_for_state_dir(paths->state_dir, ctl_path, sizeof(ctl_path)) &&
        mzt_paths_ensure_socket_dir(ctl_path, socket_err, sizeof(socket_err)) &&
        strlen(ctl_path) < sizeof(address.sun_path) &&
        len > 0 && (size_t)len < sizeof(lock_path) &&
        mzt_paths_mkdir_p(paths->state_dir, 0700) && gethostname(host, sizeof(host)) == 0) {
        memcpy(address.sun_path, ctl_path, strlen(ctl_path) + 1U);
        const int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
        raise_result raised = RAISE_OWNER_LEFT;
        /* An owner which exits instead of answering leaves the profile free. */
        for (int attempt = 0; attempt < 3 && lease < 0 && raised == RAISE_OWNER_LEFT; ++attempt) {
            lease = open(lock_path, flags, 0600);
            if (lease < 0 && errno == EEXIST) {
                if (remove_stale_lock(host)) lease = open(lock_path, flags, 0600);
                else errno = EEXIST;
            }
            if (lease >= 0 || errno != EEXIST) break;
            raised = raise_owner(paths, profile_id);
            errno = EEXIST;
        }
        if (lease >= 0) {
            if (start_listener(host)) return MZT_DESKTOP_OWNER;
        } else if (errno == EEXIST) {
            if (raised == RAISE_OK) {
                fprintf(stderr, "muzaiten is already running against this state root; raised its window instead.\n");
                return MZT_DESKTOP_RAISED;
            }
            fprintf(stderr, "Another desktop owns this profile. Activation was refused or unavailable.\n");
            return MZT_DESKTOP_REFUSED;
        }
    }
    if (socket_err[0] != '\0') {
        fprintf(stderr, "muzaiten-umber: %s\n", socket_err);
    } else {
        fprintf(stderr, "muzaiten-umber: cannot acquire this profile's desktop control socket.\n");
    }
    return MZT_DESKTOP_REFUSED;
}

typedef struct {
    int fd;
    Uint64 until;
    char line[1024];
    size_t used;
    const char *phase;
    bool navigating;
    bool waiting_instance;
    bool raised; /* Shown without a runtime. Reply once the store is known. */
    char raise_generation[96];
    mzt_view target;
    uint64_t connection;
} client;

static int quit_fds[16];
static size_t quit_fd_count = 0U;
static int submitted_view = -1;

static const char *boolean(bool value) {
    return value ? "true" : "false";
}

static void reply(int fd, const char *line) {
    (void)send(fd, line, strlen(line), MSG_NOSIGNAL);
}

static const char WRONG_GENERATION[] =
    "{\"ok\":false,\"code\":\"wrong-generation\",\"error\":\"Store generation mismatch\"}\n";

static void reject(int fd, const char *reason) {
    char line[256];
    snprintf(line, sizeof(line), "{\"ok\":false,\"error\":\"%s\"}\n", reason);
    reply(fd, line);
}

void mzt_desktop_finish(int exit_code) {
    if (quit_fd_count == 0U) return;
    char line[128];
    snprintf(line, sizeof(line), "{\"ok\":true,\"pid\":%ld,\"exit_code\":%d}\n", (long)getpid(), exit_code);
    for (size_t i = 0U; i < quit_fd_count; ++i) {
        if (quit_fds[i] >= 0) {
            reply(quit_fds[i], line);
            close(quit_fds[i]);
            quit_fds[i] = -1;
        }
    }
    quit_fd_count = 0U;
}

static void instance(int fd, const mzt_desktop_state *d) {
    const mzt_ipc_state *st = mzt_ipc_get_state(d->ipc);
    bool owned = mzt_ipc_owns_runtime(d->ipc);
    const char *sink = getenv("MUZAITEN_AUDIO_SINK");
    bool silent = (sink && !strcmp(sink, "fakesink")) || getenv("MUZAITEN_DEMO_SILENT_AUDIO");
    static const char *const links[] = {"ready", "reconnecting", "detached", "restarting", "stopped", "failed"};
    const char *link = links[mzt_ipc_link(d->ipc)];
    char path[768], version[256], line[1536];
    if (!mzt_json_quote(st->socket_path, path, sizeof(path)) ||
        !mzt_json_quote(MUZAITEN_VERSION, version, sizeof(version))) {
        reject(fd, "Desktop identity unavailable");
        return;
    }
    /* The desktop environment only describes audio for its own child. */
    snprintf(line, sizeof(line),
        "{\"ok\":true,\"pid\":%ld,\"profile\":\"%s\",\"version\":%s,\"startup_complete\":%s,"
        "\"null_sink\":%s,\"tray_icon\":%s,\"remote_runtime\":%s,\"owns_runtime\":%s,\"runtime_state\":\"%s\",\"runtime_socket\":%s}\n",
        (long)getpid(), profile_id, version, boolean(d->timings->ipc_ready_ms > 0),
        owned ? boolean(silent) : "null", boolean(d->tray_icon), boolean(!owned), boolean(owned), link, path);
    reply(fd, line);
}

typedef struct {
    const char *name;
    double timestamp;
} phase;

static int compare_phase(const void *left, const void *right) {
    const phase *a = left, *b = right;
    return (a->timestamp > b->timestamp) - (a->timestamp < b->timestamp);
}

static void startup(client *c, const mzt_render_timings *t, const mzt_json *wait) {
    phase phases[] = {
        {"main", t->exec_start_ms}, {"sdl_ready", t->sdl_ready_ms},
        {"renderer_ready", t->renderer_ready_ms}, {"first_frame", t->first_frame_ms},
        {"runtime_ready", t->ipc_ready_ms}, {"first_meaningful_frame", t->first_meaningful_frame_ms},
    };
    /* The first draw can precede or follow attachment. Missing timestamps
     * remain absent. Only the measured desktop clock is represented. */
    qsort(phases, SDL_arraysize(phases), sizeof(phase), compare_phase);
    char line[1024] = "{\"ok\":true,\"phases\":[";
    size_t used = strlen(line);
    bool comma = false, found = !wait && !c->phase;
    for (size_t i = 0; i < SDL_arraysize(phases); i++) {
        phase p = phases[i];
        if (matches(wait, p.name) || (c->phase && !strcmp(c->phase, p.name))) {
            if (!p.timestamp) {
                c->phase = p.name;
                return;
            }
            found = true;
        }
        if (!p.timestamp) continue;
        int n = snprintf(line + used, sizeof(line) - used,
            "%s{\"phase\":\"%s\",\"ms\":%.3f,\"ok\":true}", comma ? "," : "", p.name, p.timestamp - t->exec_start_ms);
        if (n < 0 || (size_t)n + 4 >= sizeof(line) - used) {
            c->phase = NULL;
            reject(c->fd, "Desktop timing unavailable");
            return;
        }
        used += (size_t)n;
        comma = true;
    }
    c->phase = NULL;
    if (!found) {
        reject(c->fd, "Unsupported Umber startup phase");
        return;
    }
    strcpy(line + used, "]}\n");
    reply(c->fd, line);
}

void mzt_desktop_frame(mzt_view view, bool meaningful) {
    submitted_view = meaningful ? (int)view : -1;
}

static bool visible(const mzt_desktop_state *d) {
    return d->window && !(SDL_GetWindowFlags(d->window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
}

static bool overlay(const mzt_desktop_state *d) {
    return d->studio_overlay || mzt_ui_overlay_active(d->ui);
}

static bool view_ready(const mzt_desktop_state *d) {
    return visible(d) && !overlay(d) && submitted_view == (int)mzt_ui_get_view(d->ui);
}

static void ui_state(int fd, const mzt_desktop_state *d) {
    const char *name = mzt_view_name(mzt_ui_get_view(d->ui));
    char line[384];
    snprintf(line, sizeof(line),
        "{\"ok\":true,\"section\":\"%s\",\"window_visible\":%s,\"overlay_active\":%s,"
        "\"views\":[{\"target\":\"%s\",\"ready\":%s}]}\n",
        name, boolean(visible(d)), boolean(overlay(d)), name, boolean(view_ready(d)));
    reply(fd, line);
}

static void navigation_result(client *c, const mzt_desktop_state *d, bool wait) {
    if (overlay(d) || !visible(d) || c->target != mzt_ui_get_view(d->ui)) {
        c->navigating = false;
        reject(c->fd, "Navigation interrupted");
        return;
    }
    bool ready = view_ready(d);
    c->navigating = wait && !ready;
    if (c->navigating) return;
    char line[128];
    snprintf(line, sizeof(line), "{\"ok\":true,\"target\":\"%s\",\"ready\":%s}\n",
             mzt_view_name(c->target), boolean(ready));
    reply(c->fd, line);
}

static mzt_desktop_action navigate(client *c, const mzt_desktop_state *d, const mzt_json *target, bool wait) {
    int tab = 0;
    while (tab < MZT_NAV_TAB_COUNT && !matches(target, mzt_view_name((mzt_view)tab))) ++tab;
    if (tab == MZT_NAV_TAB_COUNT) {
        reject(c->fd, "Unsupported Umber navigation target");
        return MZT_DESKTOP_IDLE;
    }
    c->target = (mzt_view)tab;
    if (!visible(d) || overlay(d) || d->input_busy || SDL_GetMouseState(NULL, NULL) ||
        mzt_ui_has_focused_text_input(d->ui) || !mzt_ui_get_layout(d->ui)->tab_visible[c->target]) {
        reject(c->fd, "Desktop navigation unavailable");
        return MZT_DESKTOP_IDLE;
    }
    /* Activating the current Library tab toggles its mode. Navigation is
     * idempotent and never sends a second activation to the selected tab. */
    if (mzt_ui_get_view(d->ui) != c->target) {
        mzt_ui_activate_tab(d->ui, mzt_ipc_get_state(d->ipc), d->window, c->target);
        submitted_view = -1;
    }
    navigation_result(c, d, wait);
    return MZT_DESKTOP_REDRAW;
}

static bool linked(const mzt_desktop_state *d) {
    const mzt_ipc_state *st = mzt_ipc_get_state(d->ipc);
    return st->conn == MZT_CONN_CONNECTED && st->hello_done;
}

static void raise_result_reply(client *c, const mzt_desktop_state *d) {
    const mzt_link_state link = mzt_ipc_link(d->ipc);
    if (!linked(d) && (link == MZT_LINK_RECONNECTING || link == MZT_LINK_RESTARTING ||
                       mzt_ipc_get_state(d->ipc)->conn == MZT_CONN_CONNECTED)) return;
    c->raised = false;
    if (linked(d) && strcmp(mzt_ipc_get_state(d->ipc)->store_generation, c->raise_generation) != 0) {
        reply(c->fd, WRONG_GENERATION);
        return;
    }
    char line[768], quoted[600];
    if (!mzt_json_quote(c->raise_generation, quoted, sizeof(quoted))) return;
    snprintf(line, sizeof(line), "{\"ok\":true,\"status\":{\"generation\":%s}}\n", quoted);
    reply(c->fd, line);
}

static mzt_desktop_action handle_request(client *c, const mzt_json *request, const mzt_desktop_state *d) {
    const mzt_json *command = mzt_json_get(request, "command");
    const mzt_json *args = mzt_json_get(request, "args");
    const mzt_json *id = mzt_json_get(args, "store_generation");
    const mzt_json *outer = mzt_json_get(request, "store_generation");
    const mzt_json *wait = mzt_json_get(args, "wait");
    const mzt_json *target = mzt_json_get(args, "target");
    const mzt_ipc_state *st = mzt_ipc_get_state(d->ipc);
    /* Without a runtime no store is shown to protect. A raise is checked once
     * the next runtime names its store. */
    const char *generation = linked(d) ? st->store_generation : mzt_json_str(id ? id : outer, "");
    int fd = c->fd;
    bool raising = matches(command, "raise");
    bool timing = matches(command, "startup");
    bool navigation = matches(command, "navigate");
    bool quitting = matches(command, "quit");
    bool identity = matches(command, "instance");
    double timeout = mzt_json_num(mzt_json_get(args, "timeout_ms"), -1);
    /* Count every key, including duplicates. Only raise accepts a launcher
     * envelope. All other commands require the CLI's bounded deadline. */
    bool valid = raising && !mzt_json_get(args, "timeout_ms")
        ? mzt_json_len(request) == 1U + (args != NULL) + (outer != NULL) &&
          (!args || (args->type == MZT_JSON_OBJECT && mzt_json_len(args) == (id != NULL)))
        : (raising || timing || navigation || quitting || identity || matches(command, "ui-state")) &&
          mzt_json_len(request) == 2 && args && args->type == MZT_JSON_OBJECT &&
          timeout > 0 && timeout <= 3600000 && timeout == (int)timeout &&
          navigation == (target != NULL) &&
          (!wait || (timing ? wait->type == MZT_JSON_STRING :
                     (navigation || quitting || identity) && mzt_json_bool(wait, false))) &&
          mzt_json_len(args) == 1U + (id != NULL) + (target != NULL) + (wait != NULL);
    if (!valid) {
        reject(fd, "Unsupported desktop command or arguments");
        return MZT_DESKTOP_IDLE;
    }
    if ((id && !matches(id, generation)) || (outer && !matches(outer, generation)) ||
        (!id && !outer && *generation)) {
        reply(fd, WRONG_GENERATION);
        return MZT_DESKTOP_IDLE;
    }
    if (raising && !linked(d) && strlen(generation) < sizeof(c->raise_generation)) {
        if (!ush_desktop_show_raise(d->window) && !visible(d)) {
            reject(fd, "Window activation failed");
            return MZT_DESKTOP_IDLE;
        }
        strcpy(c->raise_generation, generation);
        c->raised = true;
        c->until = SDL_GetTicks() + 14000; /* Below the launcher's own deadline. */
        return MZT_DESKTOP_SHOW;
    }
    if (raising) {
        char line[768], quoted[600];
        if (mzt_json_quote(generation, quoted, sizeof(quoted)) && ush_desktop_show_raise(d->window)) {
            snprintf(line, sizeof(line), "{\"ok\":true,\"status\":{\"generation\":%s}}\n", quoted);
            reply(fd, line);
            return MZT_DESKTOP_SHOW;
        }
        reject(fd, "Window activation failed");
        /* A compositor may deny focus after accepting the show. */
        return visible(d) ? MZT_DESKTOP_SHOW : MZT_DESKTOP_IDLE;
    }
    c->connection = st->connection_generation;
    c->until = SDL_GetTicks() + (Uint64)timeout;
    if (quitting) {
        if (wait) {
            if (quit_fd_count < SDL_arraysize(quit_fds)) {
                quit_fds[quit_fd_count++] = fd;
                c->fd = -1;
            } else {
                reject(fd, "Too many concurrent quit waiters");
            }
        } else {
            char line[128];
            snprintf(line, sizeof(line), "{\"ok\":true,\"requested\":true,\"pid\":%ld}\n", (long)getpid());
            reply(fd, line);
        }
        return MZT_DESKTOP_QUIT;
    }
    if (navigation) return navigate(c, d, target, wait != NULL);
    if (identity) {
        if (wait && d->timings->ipc_ready_ms <= 0.0) {
            c->waiting_instance = true;
        } else {
            instance(fd, d);
        }
    } else if (timing) startup(c, d->timings, wait);
    else ui_state(fd, d);
    return MZT_DESKTOP_IDLE;
}

/* A CLI deadline may expire while the connection is queued before handshake.
 * Never act on a disconnected caller or accept another request on its fd. */
static bool waiting(int fd) {
    char byte;
    ssize_t n;
    do {
        n = recv(fd, &byte, 1, MSG_PEEK);
    } while (n < 0 && errno == EINTR);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

mzt_desktop_action mzt_desktop_dispatch(const mzt_desktop_state *d) {
    if (listener < 0) return MZT_DESKTOP_IDLE;
    static client clients[16];
    bool accepting = true;
    mzt_desktop_action result = MZT_DESKTOP_IDLE;
    Uint64 now = SDL_GetTicks();
    for (size_t i = 0; i < SDL_arraysize(clients); i++) {
        client *c = &clients[i];
        if (!c->until) {
            if (!accepting) continue;
            int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                accepting = false;
                continue;
            }
            if (!same_user(fd)) {
                close(fd);
                continue;
            }
            *c = (client){.fd = fd, .until = now + 2000};
        }
        mzt_desktop_action action = MZT_DESKTOP_IDLE;
        if (now >= c->until) {
            reject(c->fd, "Desktop request timed out");
        } else if (c->raised) {
            if (waiting(c->fd)) raise_result_reply(c, d);
            else c->raised = false;
            if (c->raised) continue;
        } else if (c->phase || c->navigating || c->waiting_instance) {
            if (waiting(c->fd) && c->connection == mzt_ipc_get_state(d->ipc)->connection_generation) {
                if (c->phase) startup(c, d->timings, NULL);
                else if (c->navigating) navigation_result(c, d, true);
                else if (d->timings->ipc_ready_ms > 0.0) {
                    instance(c->fd, d);
                    c->waiting_instance = false;
                }
                if (c->phase || c->navigating || c->waiting_instance) continue;
            } else {
                reject(c->fd, "The runtime changed during the request");
            }
        } else {
            ssize_t n = recv(c->fd, c->line + c->used, sizeof(c->line) - c->used, 0);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n > 0) {
                c->used += (size_t)n;
                char *end = memchr(c->line, '\n', c->used);
                if (!end && c->used < sizeof(c->line)) continue;
                /* Object keys are C strings. Reject escaped NULs before parsing. */
                if (end == c->line + c->used - 1 && waiting(c->fd) &&
                    !memmem(c->line, c->used, "\\u0000", 6)) {
                    mzt_json *request = mzt_json_parse(c->line, c->used - 1);
                    action = handle_request(c, request, d);
                    mzt_json_free(request);
                } else {
                    reject(c->fd, "Invalid desktop request");
                }
                if (c->phase || c->navigating || c->waiting_instance || c->raised) {
                    if (action == MZT_DESKTOP_QUIT) return action;
                    if (action != MZT_DESKTOP_IDLE &&
                        (result == MZT_DESKTOP_IDLE || action == MZT_DESKTOP_SHOW)) {
                        result = action;
                    }
                    continue;
                }
            }
        }
        if (c->fd >= 0) close(c->fd);
        c->until = 0;
        if (action == MZT_DESKTOP_QUIT) return action;
        if (action != MZT_DESKTOP_IDLE &&
            (result == MZT_DESKTOP_IDLE || action == MZT_DESKTOP_SHOW)) {
            result = action;
        }
    }
    return result;
}
