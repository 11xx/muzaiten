#include "mzt_paths.h"
#include "sha1.h"
#include "sha256.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MUZAITEN_INSTALL_LIBEXECDIR
#define MUZAITEN_INSTALL_LIBEXECDIR "/usr/local/libexec/muzaiten"
#endif

#ifndef MUZAITEN_INSTALL_LIBEXEC_REL
#define MUZAITEN_INSTALL_LIBEXEC_REL "libexec/muzaiten"
#endif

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

static bool copy_trimmed(const char *src, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return false;
    out[0] = '\0';
    if (src == NULL) return false;
    while (*src != '\0' && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0U && isspace((unsigned char)src[len - 1U])) len--;
    if (len == 0U) return false;
    if (len >= cap) len = cap - 1U;
    memcpy(out, src, len);
    out[len] = '\0';
    return true;
}

static const char *home_dir_or_empty(void) {
    const char *home = getenv("HOME");
    return (home != NULL && home[0] != '\0') ? home : "";
}

/* Lexically cleans an absolute path matching QDir::cleanPath(QDir(p).absolutePath()):
 * expands leading ~ / ~/, resolves relative paths against CWD, collapses duplicate
 * slashes, evaluates '.' and '..', and strips any trailing slash except root '/'. */
static bool normalize_abs_path(const char *raw, char *out, size_t cap) {
    char trimmed[PATH_MAX];
    if (!copy_trimmed(raw, trimmed, sizeof(trimmed))) {
        if (out != NULL && cap > 0U) out[0] = '\0';
        return false;
    }

    char expanded[PATH_MAX * 2];
    if (trimmed[0] == '~' && (trimmed[1] == '/' || trimmed[1] == '\0')) {
        const char *home = home_dir_or_empty();
        if (home[0] != '\0') {
            int n = snprintf(expanded, sizeof(expanded), "%s%s", home, trimmed + 1);
            if (n < 0 || (size_t)n >= sizeof(expanded)) return false;
        } else {
            copy_str(expanded, sizeof(expanded), trimmed);
        }
    } else if (trimmed[0] != '/') {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) == NULL) return false;
        int n = snprintf(expanded, sizeof(expanded), "%s/%s", cwd, trimmed);
        if (n < 0 || (size_t)n >= sizeof(expanded)) return false;
    } else {
        copy_str(expanded, sizeof(expanded), trimmed);
    }

    /* Split into path components and evaluate '.' and '..'. */
    const char *segs[512];
    size_t seg_lens[512];
    size_t seg_count = 0U;

    const char *p = expanded;
    while (*p != '\0') {
        while (*p == '/') p++;
        if (*p == '\0') break;
        const char *start = p;
        while (*p != '\0' && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1U && start[0] == '.') {
            continue;
        }
        if (len == 2U && start[0] == '.' && start[1] == '.') {
            if (seg_count > 0U) seg_count--;
            continue;
        }
        if (seg_count < 512U) {
            segs[seg_count] = start;
            seg_lens[seg_count] = len;
            seg_count++;
        }
    }

    if (cap < 2U) return false;
    if (seg_count == 0U) {
        out[0] = '/';
        out[1] = '\0';
        return true;
    }

    size_t pos = 0U;
    for (size_t i = 0U; i < seg_count; ++i) {
        if (pos + 1U + seg_lens[i] >= cap) return false;
        out[pos++] = '/';
        memcpy(out + pos, segs[i], seg_lens[i]);
        pos += seg_lens[i];
    }
    out[pos] = '\0';
    return true;
}

static bool join_path(const char *base, const char *sub, char *out, size_t cap) {
    if (base == NULL || base[0] == '\0' || sub == NULL || out == NULL || cap == 0U) return false;
    size_t blen = strlen(base);
    while (blen > 1U && base[blen - 1U] == '/') blen--;
    int n = snprintf(out, cap, "%.*s/%s", (int)blen, base, sub);
    return n > 0 && (size_t)n < cap;
}

static bool resolve_xdg_default(const char *xdg_var, const char *fallback_suffix, char *out, size_t cap) {
    char env_val[PATH_MAX];
    char base[PATH_MAX];
    if (copy_trimmed(getenv(xdg_var), env_val, sizeof(env_val))) {
        if (!normalize_abs_path(env_val, base, sizeof(base))) return false;
    } else {
        const char *home = home_dir_or_empty();
        if (home[0] == '\0') return false;
        int n = snprintf(base, sizeof(base), "%s%s", home, fallback_suffix);
        if (n <= 0 || (size_t)n >= sizeof(base)) return false;
        char cleaned[PATH_MAX];
        if (normalize_abs_path(base, cleaned, sizeof(cleaned))) {
            copy_str(base, sizeof(base), cleaned);
        }
    }
    return join_path(base, "muzaiten", out, cap);
}

static bool resolve_override(const char *cli_val, const char *env_var,
                             const char *combined_root, const char *subdir,
                             char *out, size_t cap) {
    char tmp[PATH_MAX];
    if (cli_val != NULL && copy_trimmed(cli_val, tmp, sizeof(tmp))) {
        return normalize_abs_path(tmp, out, cap);
    }
    if (env_var != NULL && copy_trimmed(getenv(env_var), tmp, sizeof(tmp))) {
        return normalize_abs_path(tmp, out, cap);
    }
    if (combined_root != NULL && combined_root[0] != '\0') {
        return join_path(combined_root, subdir, out, cap);
    }
    out[0] = '\0';
    return false;
}

static void read_ini_paths(const char *conf_path,
                           char *cfg_data, size_t data_cap,
                           char *cfg_state, size_t state_cap,
                           char *cfg_cache, size_t cache_cap) {
    if (cfg_data != NULL && data_cap > 0U) cfg_data[0] = '\0';
    if (cfg_state != NULL && state_cap > 0U) cfg_state[0] = '\0';
    if (cfg_cache != NULL && cache_cap > 0U) cfg_cache[0] = '\0';

    FILE *fp = fopen(conf_path, "r");
    if (fp == NULL) return;

    char line[PATH_MAX + 256];
    bool in_paths = false;
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        char *s = line;
        while (*s != '\0' && isspace((unsigned char)*s)) s++;
        if (*s == '\0' || *s == '#' || *s == ';') continue;

        if (*s == '[') {
            char *close = strchr(s + 1, ']');
            if (close != NULL) {
                *close = '\0';
                char sec[64];
                if (copy_trimmed(s + 1, sec, sizeof(sec))) {
                    in_paths = (strcmp(sec, "paths") == 0);
                } else {
                    in_paths = false;
                }
            }
            continue;
        }
        if (!in_paths) continue;

        char *eq = strchr(s, '=');
        if (eq == NULL) continue;
        *eq = '\0';

        char key[64];
        char val[PATH_MAX];
        if (!copy_trimmed(s, key, sizeof(key))) continue;
        if (!copy_trimmed(eq + 1, val, sizeof(val))) continue;

        /* Strip optional matching INI quotes. */
        size_t vlen = strlen(val);
        if (vlen >= 2U && ((val[0] == '"' && val[vlen - 1U] == '"') ||
                           (val[0] == '\'' && val[vlen - 1U] == '\''))) {
            memmove(val, val + 1, vlen - 2U);
            val[vlen - 2U] = '\0';
        }

        if (strcmp(key, "data") == 0 && cfg_data != NULL) {
            (void)normalize_abs_path(val, cfg_data, data_cap);
        } else if (strcmp(key, "state") == 0 && cfg_state != NULL) {
            (void)normalize_abs_path(val, cfg_state, state_cap);
        } else if (strcmp(key, "cache") == 0 && cfg_cache != NULL) {
            (void)normalize_abs_path(val, cfg_cache, cache_cap);
        }
    }
    fclose(fp);
}

static void runtime_socket_base(char *out, size_t cap) {
    if (!copy_trimmed(getenv("XDG_RUNTIME_DIR"), out, cap)) {
        if (!copy_trimmed(getenv("TMPDIR"), out, cap)) {
            copy_str(out, cap, "/tmp");
        }
    }
    char cleaned[PATH_MAX];
    if (normalize_abs_path(out, cleaned, sizeof(cleaned))) {
        copy_str(out, cap, cleaned);
    } else {
        size_t rlen = strlen(out);
        while (rlen > 1U && out[rlen - 1U] == '/') out[--rlen] = '\0';
    }
}

static bool fallback_socket_path(const char *state_dir, const char *leaf, char *out, size_t out_cap) {
    char sha256_hex[65];
    mzt_sha256_hex((const uint8_t *)state_dir, strlen(state_dir), sha256_hex);
    int n = snprintf(out, out_cap, "/tmp/mzt-%llu-%.16s/%s",
                     (unsigned long long)geteuid(), sha256_hex, leaf);
    return n > 0 && (size_t)n < out_cap && (size_t)n <= MZT_MAX_UNIX_SOCKET_PATH_BYTES;
}

static bool is_private_fallback_dir(const char *parent_dir) {
    static const char prefix[] = "/tmp/mzt-";
    const size_t prefix_len = sizeof(prefix) - 1U;
    if (strncmp(parent_dir, prefix, prefix_len) != 0) return false;
    if (parent_dir[prefix_len] == '\0') return false;
    return strchr(parent_dir + prefix_len, '/') == NULL;
}

bool mzt_paths_socket_for_state_dir(const char *state_dir, char *out, size_t out_cap) {
    if (state_dir == NULL || state_dir[0] == '\0' || out == NULL || out_cap == 0U) return false;

    char runtime[PATH_MAX];
    runtime_socket_base(runtime, sizeof(runtime));

    char hex[41];
    mzt_sha1_hex((const uint8_t *)state_dir, strlen(state_dir), hex);
    char natural[PATH_MAX];
    int n = (strcmp(runtime, "/") == 0)
        ? snprintf(natural, sizeof(natural), "/muzaiten-%.8s.sock", hex)
        : snprintf(natural, sizeof(natural), "%s/muzaiten-%.8s.sock", runtime, hex);
    if (n > 0 && (size_t)n < sizeof(natural) && (size_t)n <= MZT_MAX_AUTO_SOCKET_PATH_BYTES) {
        if ((size_t)n >= out_cap) return false;
        memcpy(out, natural, (size_t)n + 1U);
        return true;
    }
    return fallback_socket_path(state_dir, "r.sock", out, out_cap);
}

bool mzt_paths_control_socket_for_state_dir(const char *state_dir, char *out, size_t out_cap) {
    if (state_dir == NULL || state_dir[0] == '\0' || out == NULL || out_cap == 0U) return false;

    char runtime[PATH_MAX];
    runtime_socket_base(runtime, sizeof(runtime));

    char hex[65];
    mzt_sha256_hex((const uint8_t *)state_dir, strlen(state_dir), hex);
    char natural[PATH_MAX];
    int n = (strcmp(runtime, "/") == 0)
        ? snprintf(natural, sizeof(natural), "/mzt-ctl-%.24s", hex)
        : snprintf(natural, sizeof(natural), "%s/mzt-ctl-%.24s", runtime, hex);
    if (n > 0 && (size_t)n < sizeof(natural) && (size_t)n <= MZT_MAX_AUTO_SOCKET_PATH_BYTES) {
        if ((size_t)n >= out_cap) return false;
        memcpy(out, natural, (size_t)n + 1U);
        return true;
    }
    return fallback_socket_path(state_dir, "c.sock", out, out_cap);
}

bool mzt_paths_validate_socket_path(const char *socket_path, char *err, size_t err_cap) {
    if (err != NULL && err_cap > 0U) err[0] = '\0';
    if (socket_path == NULL || socket_path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "IPC socket path is empty");
        return false;
    }
    size_t len = strlen(socket_path);
    size_t max_len = sizeof(((struct sockaddr_un *)0)->sun_path) - 1U;
    if (len > max_len) {
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap,
                     "IPC socket path exceeds the %zu-byte Unix socket limit (%zu bytes): %s",
                     max_len, len, socket_path);
        }
        return false;
    }
    return true;
}

bool mzt_paths_ensure_socket_dir(const char *socket_path, char *err, size_t err_cap) {
    if (!mzt_paths_validate_socket_path(socket_path, err, err_cap)) {
        return false;
    }
    const char *slash = strrchr(socket_path, '/');
    if (slash == NULL || slash == socket_path) {
        return true;
    }
    size_t dir_len = (size_t)(slash - socket_path);
    char parent_dir[PATH_MAX];
    if (dir_len >= sizeof(parent_dir)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "Socket parent directory path too long");
        return false;
    }
    memcpy(parent_dir, socket_path, dir_len);
    parent_dir[dir_len] = '\0';
    if (!is_private_fallback_dir(parent_dir)) {
        return true;
    }

    if (mkdir(parent_dir, 0700) != 0 && errno != EEXIST) {
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "Could not create private socket directory %s: %s",
                     parent_dir, strerror(errno));
        }
        return false;
    }
    int fd = open(parent_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "Refusing unsafe or unavailable private socket directory %s: %s",
                     parent_dir, strerror(errno));
        }
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int saved = errno;
        close(fd);
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "Could not inspect private socket directory %s: %s",
                     parent_dir, strerror(saved));
        }
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "Refusing private socket directory not owned by current user: %s",
                     parent_dir);
        }
        return false;
    }
    if ((st.st_mode & 0777) != 0700) {
        if (fchmod(fd, 0700) != 0 || fstat(fd, &st) != 0 || (st.st_mode & 0077) != 0) {
            close(fd);
            if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "Refusing private socket directory with non-private permissions: %s",
                         parent_dir);
            }
            return false;
        }
    }
    close(fd);
    return true;
}

bool mzt_paths_resolve(const mzt_paths_cli *cli, mzt_paths *out) {
    if (out == NULL) return false;
    memset(out, 0, sizeof(*out));

    /* Tier 3 & 4: Combined root (--state-root > MUZAITEN_STATE_ROOT > --dev-state / MUZAITEN_DEV_STATE). */
    char tmp[PATH_MAX];
    if (cli != NULL && cli->state_root != NULL && copy_trimmed(cli->state_root, tmp, sizeof(tmp))) {
        (void)normalize_abs_path(tmp, out->root, sizeof(out->root));
    } else if (copy_trimmed(getenv("MUZAITEN_STATE_ROOT"), tmp, sizeof(tmp))) {
        (void)normalize_abs_path(tmp, out->root, sizeof(out->root));
    } else if ((cli != NULL && cli->dev_state) || getenv("MUZAITEN_DEV_STATE") != NULL) {
        (void)normalize_abs_path("dev-state", out->root, sizeof(out->root));
    }

    /* Tier 6: XDG defaults. */
    char def_data[PATH_MAX] = "";
    char def_state[PATH_MAX] = "";
    char def_cache[PATH_MAX] = "";
    char def_config[PATH_MAX] = "";
    (void)resolve_xdg_default("XDG_DATA_HOME", "/.local/share", def_data, sizeof(def_data));
    (void)resolve_xdg_default("XDG_STATE_HOME", "/.local/state", def_state, sizeof(def_state));
    (void)resolve_xdg_default("XDG_CACHE_HOME", "/.cache", def_cache, sizeof(def_cache));
    (void)resolve_xdg_default("XDG_CONFIG_HOME", "/.config", def_config, sizeof(def_config));

    /* Tier 1..4 overrides. */
    out->config_dir_overridden = resolve_override(cli != NULL ? cli->config_dir : NULL, "MUZAITEN_CONFIG_DIR",
                                                  out->root, "config", out->config_dir, sizeof(out->config_dir));
    if (out->config_dir[0] == '\0') {
        copy_str(out->config_dir, sizeof(out->config_dir), def_config);
    }

    (void)resolve_override(cli != NULL ? cli->data_dir : NULL, "MUZAITEN_DATA_DIR",
                           out->root, "data", out->data_dir, sizeof(out->data_dir));
    out->state_dir_overridden = resolve_override(cli != NULL ? cli->state_dir : NULL, "MUZAITEN_STATE_DIR",
                                                 out->root, "state", out->state_dir, sizeof(out->state_dir));
    (void)resolve_override(cli != NULL ? cli->cache_dir : NULL, "MUZAITEN_CACHE_DIR",
                           out->root, "cache", out->cache_dir, sizeof(out->cache_dir));

    /* Tier 5: [paths] section in <config>/muzaiten.conf for any still-unset category. */
    if ((out->data_dir[0] == '\0' || out->state_dir[0] == '\0' || out->cache_dir[0] == '\0') &&
        out->config_dir[0] != '\0') {
        char conf_path[PATH_MAX];
        if (join_path(out->config_dir, "muzaiten.conf", conf_path, sizeof(conf_path)) &&
            access(conf_path, R_OK) == 0) {
            char cfg_data[PATH_MAX];
            char cfg_state[PATH_MAX];
            char cfg_cache[PATH_MAX];
            read_ini_paths(conf_path, cfg_data, sizeof(cfg_data),
                           cfg_state, sizeof(cfg_state),
                           cfg_cache, sizeof(cfg_cache));
            if (out->data_dir[0] == '\0' && cfg_data[0] != '\0') {
                copy_str(out->data_dir, sizeof(out->data_dir), cfg_data);
            }
            if (out->state_dir[0] == '\0' && cfg_state[0] != '\0') {
                copy_str(out->state_dir, sizeof(out->state_dir), cfg_state);
            }
            if (out->cache_dir[0] == '\0' && cfg_cache[0] != '\0') {
                copy_str(out->cache_dir, sizeof(out->cache_dir), cfg_cache);
            }
        }
    }

    /* Fall back to XDG defaults for any still-empty category. */
    if (out->data_dir[0] == '\0') copy_str(out->data_dir, sizeof(out->data_dir), def_data);
    if (out->state_dir[0] == '\0') copy_str(out->state_dir, sizeof(out->state_dir), def_state);
    if (out->cache_dir[0] == '\0') copy_str(out->cache_dir, sizeof(out->cache_dir), def_cache);

    if (out->state_dir[0] != '\0') {
        (void)mzt_paths_socket_for_state_dir(out->state_dir, out->runtime_socket, sizeof(out->runtime_socket));
    }
    return out->state_dir[0] != '\0';
}

bool mzt_paths_mkdir_p(const char *path, mode_t mode) {
    if (path == NULL || path[0] == '\0') return false;
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return false;
    memcpy(tmp, path, len + 1U);
    while (len > 1U && tmp[len - 1U] == '/') tmp[--len] = '\0';

    for (size_t i = 1U; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

void mzt_paths_vk_cache_dir(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL && p->cache_dir[0] != '\0') {
        (void)join_path(p->cache_dir, "umber/vk-cache", out, cap);
    } else {
        copy_str(out, cap, "/tmp/muzaiten-umber-vk-cache");
    }
}

void mzt_paths_layout_file(const mzt_paths *p, char *out, size_t cap) {
    mzt_paths_named_layout_file(p, "classic", out, cap);
}

void mzt_paths_keybindings_file(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL) {
        if ((p->config_dir_overridden || p->root[0] != '\0') && p->config_dir[0] != '\0') {
            (void)join_path(p->config_dir, "keybindings.dsl", out, cap);
            return;
        }
        if (p->state_dir_overridden && p->state_dir[0] != '\0') {
            (void)join_path(p->state_dir, "umber/keybindings.dsl", out, cap);
            return;
        }
        if (p->config_dir[0] != '\0') {
            (void)join_path(p->config_dir, "keybindings.dsl", out, cap);
            return;
        }
        if (p->state_dir[0] != '\0') {
            (void)join_path(p->state_dir, "umber/keybindings.dsl", out, cap);
            return;
        }
    }
    copy_str(out, cap, "keybindings.dsl");
}

bool mzt_paths_is_safe_name(const char *name) {
    if (name == NULL || name[0] == '\0' || name[0] == '.') return false;
    size_t len = 0U;
    for (const char *s = name; *s != '\0'; ++s) {
        unsigned char c = (unsigned char)*s;
        if (len >= 63U || c < 0x20U || c == 0x7fU || c == '/' || c == '\\') return false;
        if (c == '.' && s[1] == '.') return false;
        ++len;
    }
    return len > 0U;
}

void mzt_paths_named_layout_file(const mzt_paths *p, const char *name, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    const char *n = (name != NULL && name[0] != '\0') ? name : "classic";
    if (!mzt_paths_is_safe_name(n)) return;
    char sub[128];
    int sn = snprintf(sub, sizeof(sub), "layouts/%s.layout", n);
    if (sn <= 0 || (size_t)sn >= sizeof(sub)) return;
    if (p != NULL && p->config_dir[0] != '\0') {
        if (!join_path(p->config_dir, sub, out, cap)) out[0] = '\0';
    } else {
        int on = snprintf(out, cap, "%s.layout", n);
        if (on <= 0 || (size_t)on >= cap) out[0] = '\0';
    }
}

void mzt_paths_skin_file(const mzt_paths *p, const char *name, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    const char *n = (name != NULL && name[0] != '\0') ? name : "classic";
    if (!mzt_paths_is_safe_name(n)) return;
    char sub[128];
    int sn = snprintf(sub, sizeof(sub), "skins/%s.skin", n);
    if (sn <= 0 || (size_t)sn >= sizeof(sub)) return;
    if (p != NULL && p->config_dir[0] != '\0') {
        if (!join_path(p->config_dir, sub, out, cap)) out[0] = '\0';
    } else {
        int on = snprintf(out, cap, "%s.skin", n);
        if (on <= 0 || (size_t)on >= cap) out[0] = '\0';
    }
}

void mzt_paths_state_dir_umber(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL && p->state_dir[0] != '\0') {
        (void)join_path(p->state_dir, "umber", out, cap);
    } else {
        copy_str(out, cap, ".");
    }
}

void mzt_paths_workspace_state_file(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL && p->state_dir[0] != '\0') {
        (void)join_path(p->state_dir, "umber/workspace.state", out, cap);
    } else {
        copy_str(out, cap, "workspace.state");
    }
}

void mzt_paths_session_state_file(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL && p->state_dir[0] != '\0') {
        (void)join_path(p->state_dir, "umber/session.state", out, cap);
    } else {
        copy_str(out, cap, "session.state");
    }
}

void mzt_paths_pins_file(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL && p->state_dir[0] != '\0') {
        (void)join_path(p->state_dir, "umber/pins.json", out, cap);
    } else {
        copy_str(out, cap, "pins.json");
    }
}

void mzt_paths_studio_capture_file(const mzt_paths *p, unsigned seq, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    char sub[64];
    snprintf(sub, sizeof(sub), "umber/studio-capture-%03u.umbf", seq);
    if (p != NULL && p->cache_dir[0] != '\0') {
        (void)join_path(p->cache_dir, sub, out, cap);
    } else {
        snprintf(out, cap, "studio-capture-%03u.umbf", seq);
    }
}

void mzt_paths_smoke_layout_file(const mzt_paths *p, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (p != NULL && p->cache_dir[0] != '\0') {
        (void)join_path(p->cache_dir, "umber/smoke-layout-roundtrip.layout", out, cap);
    } else {
        copy_str(out, cap, "smoke-layout-roundtrip.layout");
    }
}

static bool is_exec_regular_file(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool try_helper_candidate(const char *base_dir, const char *rel_sub,
                                 const char *helper_name, char *out, size_t cap) {
    if (base_dir == NULL || base_dir[0] == '\0' || helper_name == NULL || helper_name[0] == '\0') {
        return false;
    }
    char joined[PATH_MAX];
    if (rel_sub != NULL && rel_sub[0] != '\0') {
        char dir[PATH_MAX];
        if (!join_path(base_dir, rel_sub, dir, sizeof(dir))) return false;
        if (!join_path(dir, helper_name, joined, sizeof(joined))) return false;
    } else {
        if (!join_path(base_dir, helper_name, joined, sizeof(joined))) return false;
    }
    char cleaned[PATH_MAX];
    if (!normalize_abs_path(joined, cleaned, sizeof(cleaned))) return false;
    if (!is_exec_regular_file(cleaned)) return false;
    copy_str(out, cap, cleaned);
    return true;
}

bool mzt_paths_find_helper_binary(const char *helper_name, const char *env_var,
                                  bool allow_path_fallback, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return false;
    out[0] = '\0';
    if (helper_name == NULL || helper_name[0] == '\0' || strchr(helper_name, '/') != NULL) {
        return false;
    }

    /* 1. Explicit environment override (must contain a path separator). */
    if (env_var != NULL && env_var[0] != '\0') {
        const char *env_val = getenv(env_var);
        if (env_val != NULL && env_val[0] != '\0' && strchr(env_val, '/') != NULL) {
            char cleaned[PATH_MAX];
            if (normalize_abs_path(env_val, cleaned, sizeof(cleaned)) &&
                is_exec_regular_file(cleaned)) {
                copy_str(out, cap, cleaned);
                return true;
            }
        }
    }

    /* 2-4. Relative locations anchored at realpath(/proc/self/exe). */
    char raw_exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", raw_exe, sizeof(raw_exe) - 1U);
    if (n > 0) {
        raw_exe[n] = '\0';
        char real_exe[PATH_MAX];
        const char *self_path = realpath(raw_exe, real_exe) != NULL ? real_exe : raw_exe;
        char exe_dir[PATH_MAX];
        copy_str(exe_dir, sizeof(exe_dir), self_path);
        char *slash = strrchr(exe_dir, '/');
        if (slash != NULL) {
            if (slash == exe_dir) {
                exe_dir[1] = '\0';
            } else {
                *slash = '\0';
            }
            /* 2. Same directory (build/ tree or libexec/muzaiten/ sibling). */
            if (try_helper_candidate(exe_dir, NULL, helper_name, out, cap)) return true;
            /* 3. Sibling libexec/muzaiten relative to bin/. */
            char rel_sub[PATH_MAX];
            int rn = snprintf(rel_sub, sizeof(rel_sub), "../%s", MUZAITEN_INSTALL_LIBEXEC_REL);
            if (rn > 0 && (size_t)rn < sizeof(rel_sub) &&
                try_helper_candidate(exe_dir, rel_sub, helper_name, out, cap)) {
                return true;
            }
            if (strcmp(MUZAITEN_INSTALL_LIBEXEC_REL, "libexec/muzaiten") != 0 &&
                try_helper_candidate(exe_dir, "../libexec/muzaiten", helper_name, out, cap)) {
                return true;
            }
            /* 4. Sibling bin relative to libexec/muzaiten/. */
            if (try_helper_candidate(exe_dir, "../../bin", helper_name, out, cap)) return true;
        }
    }

    /* 5. Configured install libexec directory fallback. */
    if (MUZAITEN_INSTALL_LIBEXECDIR[0] != '\0' &&
        try_helper_candidate(MUZAITEN_INSTALL_LIBEXECDIR, NULL, helper_name, out, cap)) {
        return true;
    }

    /* 6. Optional PATH fallback. */
    if (!allow_path_fallback) return false;
    const char *path_env = getenv("PATH");
    if (path_env == NULL || path_env[0] == '\0') return false;
    const char *p = path_env;
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t len = colon != NULL ? (size_t)(colon - p) : strlen(p);
        if (len > 0U && len < PATH_MAX - 32U) {
            char dir[PATH_MAX];
            memcpy(dir, p, len);
            dir[len] = '\0';
            if (try_helper_candidate(dir, NULL, helper_name, out, cap)) {
                return true;
            }
        }
        if (colon == NULL) break;
        p = colon + 1;
    }
    return false;
}

bool mzt_paths_find_runtime_binary(char *out, size_t cap) {
    return mzt_paths_find_helper_binary("muzaiten-runtime", "MUZAITEN_RUNTIME_BINARY", true, out, cap);
}
