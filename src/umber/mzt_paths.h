#ifndef MUZAITEN_MZT_PATHS_H
#define MUZAITEN_MZT_PATHS_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* CLI overrides matching AppPaths's 6-tier resolution precedence. */
typedef struct mzt_paths_cli {
    const char *data_dir;
    const char *state_dir;
    const char *cache_dir;
    const char *config_dir;
    const char *state_root;
    bool dev_state;
} mzt_paths_cli;

typedef struct mzt_paths {
    char root[PATH_MAX];
    char data_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char cache_dir[PATH_MAX];
    char config_dir[PATH_MAX];
    char runtime_socket[PATH_MAX];
    bool state_dir_overridden;
    bool config_dir_overridden;
} mzt_paths;

/* Resolves data, state, cache, config, and runtime AF_UNIX socket paths using
 * the exact 6-tier AppPaths precedence (CLI flags > env vars > combined root >
 * dev-state > [paths] in muzaiten.conf > XDG defaults). Does not create dirs. */
bool mzt_paths_resolve(const mzt_paths_cli *cli, mzt_paths *out);

/* Linux sockaddr_un::sun_path holds 107 path bytes plus NUL. Auto-derived
 * socket paths stay under 107 bytes, falling back to a private /tmp directory
 * computed identically to IpcSocket in C++. */
#define MZT_MAX_UNIX_SOCKET_PATH_BYTES 107U
#define MZT_MAX_AUTO_SOCKET_PATH_BYTES 106U

/* Computes IpcSocket::serverPath(state_dir): natural $XDG_RUNTIME_DIR path when
 * <= 106 bytes, otherwise /tmp/mzt-<uid>-<sha256(state_dir)[0..16]>/r.sock. */
bool mzt_paths_socket_for_state_dir(const char *state_dir, char *out, size_t out_cap);

/* Computes IpcSocket::controlPath(state_dir): natural $XDG_RUNTIME_DIR path when
 * <= 106 bytes, otherwise /tmp/mzt-<uid>-<sha256(state_dir)[0..16]>/c.sock. */
bool mzt_paths_control_socket_for_state_dir(const char *state_dir, char *out, size_t out_cap);

/* Validates that socket_path fits in sockaddr_un::sun_path (<= 107 bytes). */
bool mzt_paths_validate_socket_path(const char *socket_path, char *err, size_t err_cap);

/* Validates socket_path and creates/verifies the private 0700 fallback directory
 * (owned by geteuid(), rejecting symlinks) when socket_path uses it. */
bool mzt_paths_ensure_socket_dir(const char *socket_path, char *err, size_t err_cap);

/* Creates path and missing parent directories (mode applies to created dirs). */
bool mzt_paths_mkdir_p(const char *path, mode_t mode);

/* Validates a single-component config asset name (skin or named layout):
 * non-empty, <= 63 bytes, no leading '.', no '/', '\\', '..', or control chars. */
bool mzt_paths_is_safe_name(const char *name);

/* Sub-paths owned by the Umber desktop client under resolved XDG/profile dirs. */
void mzt_paths_vk_cache_dir(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_layout_file(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_keybindings_file(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_named_layout_file(const mzt_paths *p, const char *name, char *out, size_t cap);
void mzt_paths_skin_file(const mzt_paths *p, const char *name, char *out, size_t cap);
void mzt_paths_state_dir_umber(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_workspace_state_file(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_session_state_file(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_pins_file(const mzt_paths *p, char *out, size_t cap);
void mzt_paths_studio_capture_file(const mzt_paths *p, unsigned seq, char *out, size_t cap);
void mzt_paths_smoke_layout_file(const mzt_paths *p, char *out, size_t cap);

/* Locates an internal helper executable (env override, sibling dir, ../libexec/muzaiten,
 * ../../bin, configured install libexec dir, optional PATH fallback) without dereferencing
 * a final helper symlink. */
bool mzt_paths_find_helper_binary(const char *helper_name, const char *env_var,
                                  bool allow_path_fallback, char *out, size_t cap);

/* Locates `muzaiten-runtime` using mzt_paths_find_helper_binary. */
bool mzt_paths_find_runtime_binary(char *out, size_t cap);

#endif
