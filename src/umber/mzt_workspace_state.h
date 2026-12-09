#ifndef MUZAITEN_MZT_WORKSPACE_STATE_H
#define MUZAITEN_MZT_WORKSPACE_STATE_H

#include "layout_config.h"
#include "mzt_paths.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

/* Ephemeral runtime session state stored strictly under <state>/umber/session.state. */
typedef struct mzt_session_state {
    int window_w;
    int window_h;
    mzt_view active_view;
    bool library_explorer;
    char explorer_expanded_album[128];
    char selected_facet[128];
    char selected_album[128];
    int selected_playlist;
    bool files_freeroam;
    char files_current_path[PATH_MAX];
    char search_query[256];
    double queue_scroll_y;
    double library_scroll_y;
    double search_scroll_y;
    double facet_scroll_y;
} mzt_session_state;

typedef struct mzt_workspace_load_result {
    bool loaded_base_from_disk;
    bool applied_workspace_state;
    bool base_hash_changed; /* True when user hand-edited .layout and it overrode workspace.state */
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
 * 3. Reads <state>/umber/workspace.state:
 *    - If stored base_layout_sha256 MATCHES current base SHA-256 -> applies live workspace deltas.
 *    - If stored base_layout_sha256 CHANGED -> edited base .layout wins immediately, stale
 *      workspace.state is cleared, and out_res->notice is set to "Reloaded layout from config".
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

#endif
