#ifndef MUZAITEN_MZT_WORKSPACE_STATE_H
#define MUZAITEN_MZT_WORKSPACE_STATE_H

#include "layout_config.h"
#include "mzt_paths.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Geometry of the restored window and the current window mode. */
typedef struct mzt_window_state {
    int w;
    int h;
    bool has_pos;
    int x;
    int y;
    bool maximized;
    bool fullscreen;
    bool tray_explained;
} mzt_window_state;

/* Ephemeral runtime state under <state>/umber/session.state. */
typedef struct mzt_session_state {
    mzt_window_state window;
    mzt_view active_view;
    bool has_active_view;
    bool library_explorer;
    bool has_library_explorer;
    char explorer_expanded_album[128];
    char explorer_expanded_album_key[256];
    char selected_facet[192];
    char selected_album[128];
    char selected_album_key[256];
    int selected_playlist;
    int64_t selected_playlist_id;
    char selected_playlist_core_id[128];
    char selected_playlist_name[192];
    bool selected_is_snapshot;
    char selected_snapshot_key[128];
    bool files_freeroam;
    bool has_files_freeroam;
    char files_current_path[PATH_MAX];
    char files_lib_path[PATH_MAX];
    char files_freeroam_path[PATH_MAX];
    bool has_files_lib_path;
    bool has_files_freeroam_path;
    char search_query[256];
    int track_sort_col;
    bool track_sort_desc;
    bool files_show_unsupported;
    int lib_focus_panel;
    int analysis_power;
    bool saved_queue_group_open[3];
    char ext_sec_collapsed[4096]; /* One '0' or '1' per shelf, omitting trailing unfolded shelves. */
    double queue_scroll_y;
    double library_scroll_y;
    double search_scroll_y;
    double facet_scroll_y;
    double album_scroll_y;
    double rs_queue_scroll_y;
    double playlist_sidebar_scroll_y;
    double files_scroll_y;
    double ext_scroll_y;
    double history_scroll_y[2];
} mzt_session_state;

/* Folders remembered by the Files explorer, as absolute paths. */
typedef struct mzt_files_folders {
    char **pinned;
    int pinned_count;
    char **recent;
    int recent_count;
    char **expanded;
    int expanded_count;
} mzt_files_folders;

typedef struct mzt_workspace_load_result {
    bool loaded_base_from_disk;
    bool applied_workspace_state;
    bool base_hash_changed; /* True when user hand-edited .layout and it overrode workspace.state */
    bool workspace_locked;  /* True when workspace.state still holds another layout and must not be written */
    char base_layout_path[PATH_MAX];
    char base_layout_sha256[65];
    char notice[160];
} mzt_workspace_load_result;

/* Computes the current base layout's SHA-256 hash: file bytes if base_path exists,
 * otherwise SHA-256 of the canonical built-in preset text. */
void mzt_workspace_compute_base_hash(const char *base_path, mzt_preset fallback_preset,
                                     char out_sha256[65], bool *out_from_disk);

/* Hash-aware workspace load:
 * 1. Loads base_path (.layout DSL or legacy JSON) if present, else fallback_preset.
 * 2. Computes current base SHA-256.
 * 3. If <state>/umber/workspace.state belongs to another layout file or preset, parks it as
 *    workspace.state.<hash> and takes back the one parked for this base, if any.
 * 4. Reads <state>/umber/workspace.state:
 *    - If stored base_layout_sha256 MATCHES current base SHA-256 -> applies live workspace deltas.
 *    - If stored base_layout_sha256 CHANGED -> edited base .layout wins immediately, stale
 *      workspace.state is cleared, and out_res->notice is set to "Reloaded layout from config".
 *    - If the base .layout is refused -> err holds the reason, and the last workspace.state of
 *      that layout is applied and left alone.
 * NEVER writes to <config>/! */
bool mzt_workspace_load(const mzt_paths *paths, const char *base_layout_path,
                        mzt_preset fallback_preset, mzt_layout_config *out_cfg,
                        mzt_workspace_load_result *out_res, char *err, size_t err_cap);

/* Saves live workspace adjustments (splitters, columns, densities, tab order, toggles)
 * ONLY to <state>/umber/workspace.state tagged with base_layout_path + base_layout_sha256.
 * NEVER writes to <config>/! */
bool mzt_workspace_save_runtime(const mzt_paths *paths, const char *base_layout_path,
                                const char *base_layout_sha256,
                                const mzt_layout_config *cfg,
                                char *err, size_t err_cap);

/* Explicit user action ("Save Layout to Config..."): atomically writes canonical .layout DSL
 * to config_layout_path, computes its new SHA-256 into out_new_sha256, and updates workspace.state. */
bool mzt_workspace_save_to_config(const mzt_paths *paths, const char *config_layout_path,
                                  const mzt_layout_config *cfg,
                                  char out_new_sha256[65],
                                  char *err, size_t err_cap);

/* Explicit user action ("Reset Layout to Base"): removes <state>/umber/workspace.state
 * without touching session.state or <config>/, and reloads base_layout_path / preset. */
bool mzt_workspace_reset_to_base(const mzt_paths *paths, const char *base_layout_path,
                                 mzt_preset fallback_preset, mzt_layout_config *out_cfg,
                                 char out_base_sha256[65],
                                 char *err, size_t err_cap);

/* Ephemeral session.state load/save (strictly under <state>/umber/session.state). */
bool mzt_session_load(const mzt_paths *paths, mzt_session_state *out);
bool mzt_session_save(const mzt_paths *paths, const mzt_session_state *st);

/* Explorer folders under <state>/umber/files.state, one escaped path per line.
 * Loading replaces *out, which the caller frees. */
bool mzt_files_folders_load(const mzt_paths *paths, mzt_files_folders *out);
bool mzt_files_folders_save(const mzt_paths *paths, const mzt_files_folders *folders);
void mzt_files_folders_free(mzt_files_folders *folders);

#endif
