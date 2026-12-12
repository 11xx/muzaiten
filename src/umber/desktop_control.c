#define _GNU_SOURCE
#include "desktop_control.h"
#include "json.h"
#include "sha256.h"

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
static char lock_path[PATH_MAX];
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
 * record. A stale pathname can only be removed while holding its own inode.
 * A partial record may belong to a starter between create and flock. */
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
            stale = !strcmp(host, owner_host) && kill(pid, 0) < 0 && errno == ESRCH;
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
    char *reply = SDL_ReadProcess(process, &size, &code);
    SDL_DestroyProcess(process);
    mzt_json *doc = reply && code == 0 ? mzt_json_parse(reply, size) : NULL;
    const char *id = mzt_json_str(mzt_json_get(doc, "generation"), "");
    bool ok = mzt_json_bool(mzt_json_get(doc, "ok"), false) &&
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
    if (!strcmp(id, "selected")) return selected_generation(paths, profile, generation);
    if (strncmp(id, "localgen_", 9) || strlen(id) >= 96) return false;
    strcpy(generation, id);
    return true;
}

static bool request_raise(int fd, const char *generation) {
    char quoted[600], line[1024];
    if (!same_user(fd) || !mzt_json_quote(generation, quoted, sizeof(quoted))) return false;
    int n = snprintf(line, sizeof(line),
        "{\"command\":\"raise\",\"args\":{\"store_generation\":%s}}\n", quoted);
    if (n < 0 || (size_t)n >= sizeof(line) || send(fd, line, (size_t)n, MSG_NOSIGNAL) != n) return false;

    /* The owner binds before creating its renderer and attaching its runtime. */
    Uint64 until = SDL_GetTicks() + 15000;
    size_t used = 0;
    while (used < sizeof(line)) {
        Uint64 now = SDL_GetTicks();
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (now >= until || poll(&pfd, 1, (int)(until - now)) <= 0) break;
        ssize_t count = recv(fd, line + used, sizeof(line) - used, 0);
        if (count <= 0) break;
        used += (size_t)count;
        char *end = memchr(line, '\n', used);
        if (!end) continue;
        mzt_json *reply = mzt_json_parse(line, (size_t)(end - line));
        bool ok = mzt_json_bool(mzt_json_get(reply, "ok"), false) &&
            matches(mzt_json_get(mzt_json_get(reply, "status"), "generation"), generation);
        mzt_json_free(reply);
        return ok;
    }
    return false;
}

static bool raise_owner(const mzt_paths *paths, const char *profile) {
    const char *refuse = getenv("MUZAITEN_REFUSE_SECOND_INSTANCE");
    if (refuse && !strcmp(refuse, "1")) return false;
    char generation[96] = "";
    if (!expected_generation(paths, profile, generation)) return false;
    /* Bridge the small interval between exclusive creation and listen. */
    for (int i = 0; i < 40; i++) {
        int fd = control_socket();
        if (fd < 0) return false;
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0) {
            bool ok = request_raise(fd, generation);
            close(fd);
            return ok;
        }
        int error = errno;
        close(fd);
        if (error != ENOENT && error != ECONNREFUSED && error != EAGAIN) return false;
        SDL_Delay(25);
    }
    return false;
}

mzt_desktop_result mzt_desktop_acquire(const mzt_paths *paths) {
    char profile[65], host[256];
    mzt_sha256_hex((const uint8_t *)paths->state_dir, strlen(paths->state_dir), profile);
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !*dir) dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    int n = snprintf(address.sun_path, sizeof(address.sun_path), "%s/mzt-ctl-%.24s", dir, profile);
    int len = snprintf(lock_path, sizeof(lock_path), "%s/desktop.lock", paths->state_dir);
    if (n > 0 && (size_t)n < sizeof(address.sun_path) && len > 0 && (size_t)len < sizeof(lock_path) &&
        mzt_paths_mkdir_p(paths->state_dir, 0700) && gethostname(host, sizeof(host)) == 0) {
        const int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
        lease = open(lock_path, flags, 0600);
        if (lease < 0 && errno == EEXIST) {
            if (remove_stale_lock(host)) lease = open(lock_path, flags, 0600);
            else errno = EEXIST;
        }
        if (lease >= 0) {
            if (start_listener(host)) return MZT_DESKTOP_OWNER;
        } else if (errno == EEXIST) {
            if (raise_owner(paths, profile)) {
                fprintf(stderr, "muzaiten is already running against this state root; raised its window instead.\n");
                return MZT_DESKTOP_RAISED;
            }
            fprintf(stderr, "Another desktop owns this profile. Activation was refused or unavailable.\n");
            return MZT_DESKTOP_REFUSED;
        }
    }
    fprintf(stderr, "muzaiten-umber: cannot acquire this profile's desktop control socket.\n");
    return MZT_DESKTOP_REFUSED;
}

static bool handle_request(int fd, const mzt_json *request, SDL_Window *window, const char *generation) {
    const mzt_json *args = mzt_json_get(request, "args");
    const mzt_json *id = mzt_json_get(args, "store_generation");
    const mzt_json *outer = mzt_json_get(request, "store_generation");
    const char *response = "{\"ok\":false,\"error\":\"Unsupported desktop command\"}\n";
    char status[768], quoted[600];
    bool raised = false;
    /* Accept only the launcher's single-command shape. Do not interpret tiered
     * or multiplexed requests as an unqualified raise. */
    if (matches(mzt_json_get(request, "command"), "raise") &&
        mzt_json_len(request) == 1U + (args != NULL) + (outer != NULL) &&
        (!args || (args->type == MZT_JSON_OBJECT && mzt_json_len(args) == (id != NULL)))) {
        if ((id && !matches(id, generation)) || (outer && !matches(outer, generation)) ||
            (!id && !outer && *generation)) {
            response = "{\"ok\":false,\"code\":\"wrong-generation\",\"error\":\"Store generation mismatch\"}\n";
        } else if (mzt_json_quote(generation, quoted, sizeof(quoted)) && ush_desktop_show_raise(window)) {
            snprintf(status, sizeof(status), "{\"ok\":true,\"status\":{\"generation\":%s}}\n", quoted);
            response = status;
            raised = true;
        } else {
            response = "{\"ok\":false,\"error\":\"Window activation failed\"}\n";
            /* A compositor may deny focus after accepting the show. */
            raised = window && !(SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN);
        }
    }
    (void)send(fd, response, strlen(response), MSG_NOSIGNAL);
    return raised;
}

bool mzt_desktop_dispatch(SDL_Window *window, const char *generation) {
    if (listener < 0) return false;
    /* One line per connection. Bound work per frame and expire partial lines
     * without letting a slow sender block the UI or another launcher. */
    static struct {
        int fd;
        Uint64 until;
        char line[1024];
        size_t used;
    } clients[16];
    bool raised = false, accepting = true;
    Uint64 now = SDL_GetTicks();
    for (size_t i = 0; i < sizeof(clients) / sizeof(clients[0]); i++) {
        if (!clients[i].until) {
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
            clients[i].fd = fd;
            clients[i].until = now + 2000;
            clients[i].used = 0;
        }
        int fd = clients[i].fd;
        char *line = clients[i].line;
        ssize_t n = recv(fd, line + clients[i].used, sizeof(clients[i].line) - clients[i].used, 0);
        if (n > 0) clients[i].used += (size_t)n;
        char *end = memchr(line, '\n', clients[i].used);
        if (end && now < clients[i].until) {
            mzt_json *request = mzt_json_parse(line, (size_t)(end - line));
            raised |= handle_request(fd, request, window, generation);
            mzt_json_free(request);
        } else if (now < clients[i].until && clients[i].used < sizeof(clients[i].line) &&
                   (n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR)))) {
            continue;
        }
        close(fd);
        clients[i].until = 0;
    }
    return raised;
}
