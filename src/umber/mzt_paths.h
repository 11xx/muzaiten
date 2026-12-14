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

/* Computes IpcSocket::serverPath(state_dir): $XDG_RUNTIME_DIR/muzaiten-<sha1[0..8]>.sock. */
bool mzt_paths_socket_for_state_dir(const char *state_dir, char *out, size_t out_cap);

/* Creates path and missing parent directories (mode applies to created dirs). */
bool mzt_paths_mkdir_p(const char *path, mode_t mode);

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
