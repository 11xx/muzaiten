#ifndef MUZAITEN_MZT_KEYBINDS_H
#define MUZAITEN_MZT_KEYBINDS_H

#include "layout_config.h"

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum mzt_kb_scope {
    MZT_KB_SCOPE_NAVIGATION = 0,
    MZT_KB_SCOPE_QUEUE,
    MZT_KB_SCOPE_LIBRARY,
    MZT_KB_SCOPE_EXPLORER,
    MZT_KB_SCOPE_COUNT
} mzt_kb_scope;

typedef enum mzt_lib_panel_id {
    MZT_LP_ARTISTS = 0,
    MZT_LP_ALBUMS,
    MZT_LP_TRACKS,
    MZT_LP_QUEUE,
    MZT_LP_COUNT
} mzt_lib_panel_id;

enum {
    MZT_KB_MAX_KEYS_PER_ACTION = 6,
    MZT_KB_MAX_ACTIONS_PER_SCOPE = 36,
};

typedef struct mzt_key_seq {
    uint8_t count; /* 0 = empty, 1 = single key, 2 = two-stroke chord (e.g. g, g) */
    SDL_Keycode key[2];
    SDL_Keymod mod[2];
} mzt_key_seq;

typedef struct mzt_kb_action_def {
    const char *id;
    const char *label;
    const char *group;
} mzt_kb_action_def;

typedef struct mzt_kb_override {
    char action_id[48];
    bool active; /* true when action is overridden (including explicitly unbound when key_count == 0) */
    mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
    int key_count;
} mzt_kb_override;

typedef struct mzt_kb_scope_state {
    char profile[32];
    mzt_kb_override overrides[MZT_KB_MAX_ACTIONS_PER_SCOPE];
    int override_count;
} mzt_kb_scope_state;

typedef struct mzt_keybinds {
    mzt_kb_scope_state scopes[MZT_KB_SCOPE_COUNT];

    /* Library focus-order (non-empty unique subset of MZT_LP_ARTISTS..MZT_LP_QUEUE).
     * When focus_order_explicit is false, Library panel traversal follows
     * layout.panel_order automatically (skipping hidden panes). When true,
     * focus_order wins even if its order equals the default sequence. */
    mzt_lib_panel_id focus_order[MZT_LP_COUNT];
    int focus_order_count;

    /* File explorer key hint bar visibility (default false matching Qt) */
    bool explorer_show_hints;

    /* Pending 2-stroke chord state (e.g. 'g' waiting for second 'g') */
    bool chord_pending;
    bool focus_order_explicit;
    mzt_kb_scope chord_scope;
    SDL_Keycode chord_key;
    SDL_Keymod chord_mod;
    double chord_started_ms;
} mzt_keybinds;

typedef struct mzt_kb_ref_row {
    const char *key;   /* NULL or "" marks a group heading row */
    const char *desc;
} mzt_kb_ref_row;

typedef struct mzt_kb_match_result {
    const char *action_id; /* NULL if no match or waiting on chord prefix */
    bool chord_started;    /* true when key matched prefix of a 2-stroke chord */
    bool consumed;         /* includes retired preset keys and chord prefixes */
} mzt_kb_match_result;

/* Optional migrated view preferences extracted from Qt state.sqlite settings JSON. */
typedef struct mzt_legacy_view_prefs {
    bool has_ti_overflow_scroll;
    bool ti_overflow_scroll;
    bool has_artists_group_by;
    char artists_group_by[32];
    bool has_artists_show_counts;
    bool artists_show_counts;
    bool has_artists_row_height;
    int artists_row_height;

    bool has_albums_sort;
    char albums_sort[24];
    bool has_albums_sort_desc;
    bool albums_sort_desc;
    bool has_albums_reverse_groups;
    bool albums_reverse_groups;
    bool has_albums_text_align;
    char albums_text_align[16];
    bool has_albums_art_size;
    int albums_art_size;

    bool has_files_start_dir;
    char files_start_dir[512];
    bool has_files_sort_field;
    char files_sort_field[24];
    bool has_files_sort_desc;
    bool files_sort_desc;
    bool has_files_sort_reverse_groups;
    bool files_sort_reverse_groups;

    bool has_compact_menu;
    bool compact_menu;
    bool has_show_tab_bar;
    bool show_tab_bar;
    bool has_autoplay;
    bool autoplay;
} mzt_legacy_view_prefs;

/* Initialization & defaults */
void mzt_keybinds_init_defaults(mzt_keybinds *kb);
void mzt_keybinds_reset_scope(mzt_keybinds *kb, mzt_kb_scope scope);
void mzt_keybinds_reset_focus_order(mzt_keybinds *kb);

/* Scope & action metadata */
const char *mzt_kb_scope_id(mzt_kb_scope scope);
const char *mzt_kb_scope_label(mzt_kb_scope scope);
bool mzt_kb_scope_from_id(const char *id, mzt_kb_scope *out);
const mzt_kb_action_def *mzt_kb_scope_actions(mzt_kb_scope scope, int *out_count);
const char *mzt_kb_scope_default_profile(mzt_kb_scope scope);
int mzt_kb_scope_profiles(mzt_kb_scope scope, const char **out_names, const char **out_labels, int max_n);
const char *mzt_lib_panel_id_str(mzt_lib_panel_id id);
const char *mzt_lib_panel_label(mzt_lib_panel_id id);
bool mzt_lib_panel_from_str(const char *s, mzt_lib_panel_id *out);

/* Read-only reference tables matching Qt KeybindingsDialog (Search, Playlists, Global). */
const mzt_kb_ref_row *mzt_kb_search_reference(int *out_count);
const mzt_kb_ref_row *mzt_kb_playlists_reference(int *out_count);
const mzt_kb_ref_row *mzt_kb_global_reference(int *out_count);

/* Key sequence parsing, formatting & normalization (Qt PortableText + SDL3) */
SDL_Keymod mzt_kb_norm_mod(SDL_Keycode key, SDL_Keymod mod);
bool mzt_kb_seq_equals(const mzt_key_seq *a, const mzt_key_seq *b);
bool mzt_kb_parse_seq(const char *text, mzt_key_seq *out);
void mzt_kb_format_seq(const mzt_key_seq *seq, char *out, size_t cap);
void mzt_kb_format_action_keys(const mzt_keybinds *kb, mzt_kb_scope scope,
                               const char *action_id, char *out, size_t cap);

/* Effective key lookup, override mutation, and profile switching */
int mzt_kb_effective_keys(const mzt_keybinds *kb, mzt_kb_scope scope,
                          const char *action_id, mzt_key_seq *out, int max_out);
bool mzt_kb_action_is_customized(const mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id);
void mzt_kb_set_profile(mzt_keybinds *kb, mzt_kb_scope scope, const char *profile_name);
void mzt_kb_set_action_override(mzt_keybinds *kb, mzt_kb_scope scope,
                                const char *action_id, const mzt_key_seq *keys, int count);
void mzt_kb_add_action_key(mzt_keybinds *kb, mzt_kb_scope scope,
                           const char *action_id, const mzt_key_seq *seq);
void mzt_kb_unbind_action(mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id);
void mzt_kb_clear_action_override(mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id);

/* Focus order editing & precedence helpers */
bool mzt_kb_has_explicit_focus_order(const mzt_keybinds *kb);
void mzt_kb_set_focus_order(mzt_keybinds *kb, const mzt_lib_panel_id *order, int count);
bool mzt_kb_focus_order_contains(const mzt_keybinds *kb, mzt_lib_panel_id id);
void mzt_kb_focus_order_toggle(mzt_keybinds *kb, mzt_lib_panel_id id);
void mzt_kb_focus_order_move(mzt_keybinds *kb, mzt_lib_panel_id id, int delta);
mzt_lib_panel_id mzt_kb_focus_order_step(const mzt_keybinds *kb, mzt_lib_panel_id current, int delta);
int mzt_kb_effective_focus_order(const mzt_keybinds *kb, const mzt_layout_config *layout,
                                 mzt_lib_panel_id out[MZT_LP_COUNT]);
mzt_lib_panel_id mzt_kb_effective_focus_order_step(const mzt_keybinds *kb,
                                                   const mzt_layout_config *layout,
                                                   const bool visible[MZT_LP_COUNT],
                                                   mzt_lib_panel_id current, int delta);
void mzt_kb_format_focus_order_list(const mzt_lib_panel_id *order, int count, char *out, size_t cap);

/* Runtime key matching with 2-stroke chord support (e.g. 'g, g' in explorer vim profile) */
void mzt_kb_cancel_chord(mzt_keybinds *kb);
const char *mzt_kb_finish_navigation_chord(mzt_keybinds *kb, SDL_Keycode key, SDL_Keymod mod, double now_ms);
mzt_kb_match_result mzt_kb_match(mzt_keybinds *kb, mzt_kb_scope scope,
                                 SDL_Keycode key, SDL_Keymod mod, double now_ms);

mzt_kb_match_result mzt_kb_match_search(mzt_keybinds *kb, mzt_kb_scope scope,
                                        SDL_Keycode key, SDL_Keymod mod, double now_ms);

/* File explorer key hint bar text matching Qt FileExplorerKeybindings / FileExplorerView */
void mzt_kb_explorer_hint_text(const mzt_keybinds *kb, char *out, size_t cap);

/* Declarative keybindings.dsl parsing & canonical formatting via libush_dsl */
bool mzt_keybinds_parse_dsl(mzt_keybinds *kb, const char *src, size_t len, char *err, size_t err_cap);
bool mzt_keybinds_format_dsl(const mzt_keybinds *kb, char **out_utf8, size_t *out_len);
bool mzt_keybinds_load_file(mzt_keybinds *kb, const char *path, char *err, size_t err_cap);
bool mzt_keybinds_save_file(const mzt_keybinds *kb, const char *path, char *err, size_t err_cap);

/* One-time non-destructive migration from ui-legacy-settings-export JSON object */
bool mzt_keybinds_migrate_legacy_json(mzt_keybinds *kb, const char *settings_json,
                                      mzt_legacy_view_prefs *out_prefs);

#endif
