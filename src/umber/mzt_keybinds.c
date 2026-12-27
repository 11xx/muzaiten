#include "mzt_keybinds.h"
#include "json.h"
#include "mzt_paths.h"

#include <umber-shell/dsl.h>
#include <umber-shell/plat.h>

#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void kb_copy(char *dst, size_t cap, const char *src) {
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

static bool is_shifted_symbol(SDL_Keycode key) {
    /* Punctuation whose shifted glyph is reported directly by keyboard layouts. */
    return (key >= SDLK_EXCLAIM && key <= SDLK_SLASH) ||
           (key >= SDLK_COLON && key <= SDLK_AT) ||
           (key >= SDLK_LEFTBRACKET && key <= SDLK_GRAVE) ||
           (key >= SDLK_LEFTBRACE && key <= SDLK_TILDE);
}

SDL_Keymod mzt_kb_norm_mod(SDL_Keycode key, SDL_Keymod mod) {
    SDL_Keymod m = SDL_KMOD_NONE;
    if ((mod & SDL_KMOD_CTRL) != 0) m = (SDL_Keymod)(m | SDL_KMOD_CTRL);
    if ((mod & SDL_KMOD_ALT) != 0) m = (SDL_Keymod)(m | SDL_KMOD_ALT);
    if ((mod & SDL_KMOD_SHIFT) != 0) m = (SDL_Keymod)(m | SDL_KMOD_SHIFT);
    if ((mod & SDL_KMOD_GUI) != 0) m = (SDL_Keymod)(m | SDL_KMOD_GUI);
    if ((m & SDL_KMOD_SHIFT) != 0 && is_shifted_symbol(key)) {
        m = (SDL_Keymod)(m & ~SDL_KMOD_SHIFT);
    }
    return m;
}

static mzt_key_seq make_seq1(SDL_Keycode k, SDL_Keymod m) {
    mzt_key_seq s;
    memset(&s, 0, sizeof(s));
    s.count = 1U;
    s.key[0] = k;
    s.mod[0] = mzt_kb_norm_mod(k, m);
    return s;
}

static mzt_key_seq make_seq2(SDL_Keycode k0, SDL_Keymod m0, SDL_Keycode k1, SDL_Keymod m1) {
    mzt_key_seq s;
    memset(&s, 0, sizeof(s));
    s.count = 2U;
    s.key[0] = k0;
    s.mod[0] = mzt_kb_norm_mod(k0, m0);
    s.key[1] = k1;
    s.mod[1] = mzt_kb_norm_mod(k1, m1);
    return s;
}

bool mzt_kb_seq_equals(const mzt_key_seq *a, const mzt_key_seq *b) {
    if (a == NULL || b == NULL) return false;
    if (a->count != b->count) return false;
    for (uint8_t i = 0U; i < a->count && i < 2U; ++i) {
        if (a->key[i] != b->key[i]) return false;
        if (mzt_kb_norm_mod(a->key[i], a->mod[i]) != mzt_kb_norm_mod(b->key[i], b->mod[i])) {
            return false;
        }
    }
    return true;
}

/* ==================== Scope & Action Catalogs (Qt-HEAD parity) ==================== */

static const mzt_kb_action_def NAV_ACTIONS[] = {
    {"open_queue",      "Queue (again reveals playing track)", "Views"},
    {"open_library",    "Library (toggles panels and music explorer)", "Views"},
    {"open_playlists",  "Playlists", "Views"},
    {"open_search",     "Search (again refreshes)", "Views"},
    {"open_files",      "Files (toggles the last library folder and the last other folder)", "Views"},
    {"open_history",    "Listening history", "Views"},
    {"open_now_playing","Now Playing", "Views"},
    {"open_extensions", "Active extension catalogue", "Extensions"},
    {"locate_playing",  "Find playing track at source", "Find elsewhere"},
    {"locate_selected", "Find highlighted track at source", "Find elsewhere"},
};

static const mzt_kb_action_def QUEUE_ACTIONS[] = {
    {"move_down",        "Move down", "Navigation"},
    {"move_up",          "Move up", "Navigation"},
    {"page_down",        "Page down", "Navigation"},
    {"page_up",          "Page up", "Navigation"},
    {"jump_playing",     "Jump to the playing track", "Navigation"},
    {"play_selected",    "Play selected", "Playback"},
    {"move_item_down",   "Move item down", "Editing the queue"},
    {"move_item_up",     "Move item up", "Editing the queue"},
    {"move_item_top",    "Move selection to top", "Editing the queue"},
    {"move_item_bottom", "Move selection to bottom", "Editing the queue"},
    {"promote_play_next","Move selection after playing", "Editing the queue"},
    {"cut_selected",     "Cut selected tracks", "Editing the queue"},
    {"copy_selected",    "Copy selected tracks", "Editing the queue"},
    {"paste_tracks",     "Paste tracks", "Editing the queue"},
    {"deduplicate_queue","Remove duplicates", "Editing the queue"},
    {"undo_edit",        "Undo queue edit", "Editing the queue"},
    {"redo_edit",        "Redo queue edit", "Editing the queue"},
    {"remove_selected",  "Remove selected", "Editing the queue"},
    {"clear_queue",      "Clear the queue", "Editing the queue"},
    {"clear_play_next",  "Clear play-next priority", "Editing the queue"},
    {"add_to_playlist",  "Add to playlist", "Editing the queue"},
    {"search",           "Search the queue", "Search"},
    {"search_next",      "Next match", "Search"},
    {"search_previous",  "Previous match", "Search"},
    {"escape",           "Close search", "Search"},
    {"find_library",     "Find highlighted track at source", "Find elsewhere"},
    {"find_file",        "Browse in Muzaiten Files", "Find elsewhere"},
};

static const mzt_kb_action_def LIBRARY_ACTIONS[] = {
    {"move_down",       "Move down", "Navigation"},
    {"move_up",         "Move up", "Navigation"},
    {"page_down",       "Page down", "Navigation"},
    {"page_up",         "Page up", "Navigation"},
    {"focus_previous",  "Previous panel", "Panels"},
    {"focus_next",      "Next panel", "Panels"},
    {"focus_queue",     "Go to the queue", "Panels"},
    {"focus_tracks",    "Go to tracks", "Panels"},
    {"activate",        "Open or narrow to the selection", "Panels"},
    {"play_now",        "Play now", "Playback and queue"},
    {"add_to_queue",    "Add to queue", "Playback and queue"},
    {"play_next",       "Play next", "Playback and queue"},
    {"add_to_playlist", "Add to playlist", "Playback and queue"},
    {"move_item_down",  "Move queue item down", "Playback and queue"},
    {"move_item_up",    "Move queue item up", "Playback and queue"},
    {"mark",            "Mark", "Marking"},
    {"mark_all",        "Mark all", "Marking"},
    {"unmark",          "Unmark", "Marking"},
    {"unmark_all",      "Unmark all", "Marking"},
    {"search",          "Search this panel", "Search"},
    {"search_next",     "Next match", "Search"},
    {"search_previous", "Previous match", "Search"},
    {"escape",          "Close search or clear narrowing", "Search"},
    {"find_file",       "Browse in Muzaiten Files", "Find elsewhere"},
};

static const mzt_kb_action_def EXPLORER_ACTIONS[] = {
    {"move_down",        "Move down", "Navigation"},
    {"move_up",          "Move up", "Navigation"},
    {"page_down",        "Page down", "Navigation"},
    {"page_up",          "Page up", "Navigation"},
    {"scroll_to_top",    "Go to the top", "Navigation"},
    {"scroll_to_bottom", "Go to the bottom", "Navigation"},
    {"navigate_in",      "Open directory", "Directories"},
    {"navigate_up",      "Parent directory", "Directories"},
    {"escape",           "Leave directory", "Directories"},
    {"go_home",          "Home directory", "Directories"},
    {"go_to_start",      "Starting directory", "Directories"},
    {"play_selected",    "Play selected", "Playback and queue"},
    {"add_to_queue",     "Add to queue", "Playback and queue"},
    {"play_next",        "Play next", "Playback and queue"},
    {"add_to_playlist",  "Add to playlist", "Playback and queue"},
    {"import_directory", "Import directory", "Library"},
    {"find_file",        "Search this panel", "Search"},
    {"search_next",      "Next match", "Search"},
    {"search_previous",  "Previous match", "Search"},
    {"show_in_file_manager", "Show in File Manager", "Files"},
};

static const mzt_kb_ref_row SEARCH_REF_ROWS[] = {
    {"Down / Ctrl+N", "Move down"},
    {"Up / Ctrl+P",   "Move up"},
    {"PageDown / PageUp", "Page results"},
    {"Home / End",    "First / last result"},
    {"Return",        "Add selected results to queue"},
    {"Alt+Return",    "Play selected results now"},
    {"Tab",           "Toggle result mark, move down"},
    {"Ctrl+Space",    "Toggle result mark"},
    {"Ctrl+A",        "Select all results"},
    {"a",             "Add selection to playlist... (browse mode)"},
    {"Ctrl+F",        "Toggle fuzzy mode"},
    {"F5",            "Refresh search index"},
    {"/",             "Return to search box (browse mode)"},
    {"Ctrl+S",        "Semantic search (describe the music)"},
    {"Esc / Ctrl+G",  "Clear search, then leave input"},
    {"Ctrl+Wheel",    "Adjust result row height"},
};

static const mzt_kb_ref_row PLAYLISTS_REF_ROWS[] = {
    {NULL,            "Playlists pane"},
    {"j / n",         "Move down"},
    {"k / p",         "Move up"},
    {"Shift+J / Shift+K / Shift+N / Shift+P", "Extend selection down / up"},
    {"Ctrl+A",        "Select all visible playlists and saved queues"},
    {"l / Right",     "Focus items pane"},
    {"z",             "Fold/unfold saved-queue group"},
    {"Return",        "Play playlist (replace queue)"},
    {"Space",         "Add playlist to queue"},
    {"a / Insert",    "New playlist"},
    {"r / F2",        "Rename playlist"},
    {"Ctrl+D / Delete", "Delete selection (playlists / saved queues)"},
    {"Ctrl+Z",        "Undo last item change"},
    {"Ctrl+Shift+Z",  "Redo last item change"},
    {NULL,            "Items pane"},
    {"j / n",         "Move down"},
    {"k / p",         "Move up"},
    {"h / Left",      "Back to playlists pane"},
    {"Shift+N / Shift+P / Shift+J / Shift+K", "Move item down / up (reorder)"},
    {"< / >",         "Move selected items to top / bottom"},
    {"Ctrl+W / Alt+W / y", "Cut / copy / paste tracks"},
    {"Ctrl+U",        "Remove duplicate tracks"},
    {"e",             "Edit match..."},
    {"c",             "Edit comment..."},
    {"Return",        "Play item (replace queue)"},
    {"Space",         "Add selected items to queue"},
    {"a",             "Add selection to another playlist..."},
    {"Ctrl+D / Delete", "Remove selected items"},
    {"Ctrl+Z",        "Undo last edit"},
    {"Ctrl+Shift+Z",  "Redo last edit"},
    {"s",             "Playlist items: newest, oldest, saved order"},
    {"i",             "Track properties"},
    {"/",             "Search panel"},
    {"Ctrl+Wheel",    "Adjust row height"},
};

static const mzt_kb_ref_row GLOBAL_REF_ROWS[] = {
    {NULL, "Current view outside text editors"},
    {"R", "Cycle repeat"},
    {"S", "Cycle shuffle"},
    {"[", "Previous track"},
    {"]", "Next track"},
    {"F5", "Scan library sources"},
    {"Ctrl+,", "Open preferences"},
    {"Ctrl+Shift+A", "Manage extensions"},
    {"Ctrl+Shift+T", "Toggle light / dark theme"},
};

const mzt_kb_ref_row *mzt_kb_search_reference(int *out_count) {
    if (out_count != NULL) *out_count = (int)(sizeof(SEARCH_REF_ROWS) / sizeof(SEARCH_REF_ROWS[0]));
    return SEARCH_REF_ROWS;
}

const mzt_kb_ref_row *mzt_kb_playlists_reference(int *out_count) {
    if (out_count != NULL) *out_count = (int)(sizeof(PLAYLISTS_REF_ROWS) / sizeof(PLAYLISTS_REF_ROWS[0]));
    return PLAYLISTS_REF_ROWS;
}

const mzt_kb_ref_row *mzt_kb_global_reference(int *out_count) {
    if (out_count != NULL) *out_count = (int)(sizeof(GLOBAL_REF_ROWS) / sizeof(GLOBAL_REF_ROWS[0]));
    return GLOBAL_REF_ROWS;
}

const char *mzt_kb_scope_id(mzt_kb_scope scope) {
    switch (scope) {
    case MZT_KB_SCOPE_NAVIGATION: return "navigation";
    case MZT_KB_SCOPE_QUEUE:      return "queue";
    case MZT_KB_SCOPE_LIBRARY:    return "library";
    case MZT_KB_SCOPE_EXPLORER:   return "explorer";
    default:                      return "navigation";
    }
}

const char *mzt_kb_scope_label(mzt_kb_scope scope) {
    switch (scope) {
    case MZT_KB_SCOPE_NAVIGATION: return "Navigation";
    case MZT_KB_SCOPE_QUEUE:      return "Queue";
    case MZT_KB_SCOPE_LIBRARY:    return "Library";
    case MZT_KB_SCOPE_EXPLORER:   return "File explorer";
    default:                      return "Navigation";
    }
}

bool mzt_kb_scope_from_id(const char *id, mzt_kb_scope *out) {
    if (id == NULL) return false;
    if (strcasecmp(id, "navigation") == 0) {
        if (out != NULL) *out = MZT_KB_SCOPE_NAVIGATION;
        return true;
    }
    if (strcasecmp(id, "queue") == 0) {
        if (out != NULL) *out = MZT_KB_SCOPE_QUEUE;
        return true;
    }
    if (strcasecmp(id, "library") == 0) {
        if (out != NULL) *out = MZT_KB_SCOPE_LIBRARY;
        return true;
    }
    if (strcasecmp(id, "explorer") == 0 || strcasecmp(id, "file_explorer") == 0) {
        if (out != NULL) *out = MZT_KB_SCOPE_EXPLORER;
        return true;
    }
    return false;
}

const mzt_kb_action_def *mzt_kb_scope_actions(mzt_kb_scope scope, int *out_count) {
    switch (scope) {
    case MZT_KB_SCOPE_NAVIGATION:
        if (out_count != NULL) *out_count = (int)(sizeof(NAV_ACTIONS) / sizeof(NAV_ACTIONS[0]));
        return NAV_ACTIONS;
    case MZT_KB_SCOPE_QUEUE:
        if (out_count != NULL) *out_count = (int)(sizeof(QUEUE_ACTIONS) / sizeof(QUEUE_ACTIONS[0]));
        return QUEUE_ACTIONS;
    case MZT_KB_SCOPE_LIBRARY:
        if (out_count != NULL) *out_count = (int)(sizeof(LIBRARY_ACTIONS) / sizeof(LIBRARY_ACTIONS[0]));
        return LIBRARY_ACTIONS;
    case MZT_KB_SCOPE_EXPLORER:
        if (out_count != NULL) *out_count = (int)(sizeof(EXPLORER_ACTIONS) / sizeof(EXPLORER_ACTIONS[0]));
        return EXPLORER_ACTIONS;
    default:
        if (out_count != NULL) *out_count = 0;
        return NULL;
    }
}

static bool scope_has_action(mzt_kb_scope scope, const char *action_id) {
    if (action_id == NULL || action_id[0] == '\0') return false;
    int n = 0;
    const mzt_kb_action_def *defs = mzt_kb_scope_actions(scope, &n);
    for (int i = 0; i < n; ++i) {
        if (strcmp(defs[i].id, action_id) == 0) return true;
    }
    if (scope == MZT_KB_SCOPE_NAVIGATION && strncmp(action_id, "ext:", 4U) == 0 && action_id[4] != '\0') {
        return true;
    }
    return false;
}

const char *mzt_kb_scope_default_profile(mzt_kb_scope scope) {
    switch (scope) {
    case MZT_KB_SCOPE_NAVIGATION: return "default";
    case MZT_KB_SCOPE_QUEUE:      return "dired_hjkl";
    case MZT_KB_SCOPE_LIBRARY:    return "dired_hjkl";
    case MZT_KB_SCOPE_EXPLORER:   return "vim";
    default:                      return "default";
    }
}

int mzt_kb_scope_profiles(mzt_kb_scope scope, const char **out_names, const char **out_labels, int max_n) {
    if (max_n <= 0) return 0;
    if (scope == MZT_KB_SCOPE_EXPLORER) {
        static const char *const names[3] = {"vim", "dired", "dired_hjkl"};
        static const char *const labels[3] = {
            "Vim-style (j/k/h/l)",
            "Emacs/Dired-style",
            "Dired-style + hjkl arrows",
        };
        int cnt = max_n < 3 ? max_n : 3;
        for (int i = 0; i < cnt; ++i) {
            if (out_names != NULL) out_names[i] = names[i];
            if (out_labels != NULL) out_labels[i] = labels[i];
        }
        return cnt;
    }
    if (scope == MZT_KB_SCOPE_QUEUE || scope == MZT_KB_SCOPE_LIBRARY) {
        if (out_names != NULL) out_names[0] = "dired_hjkl";
        if (out_labels != NULL) out_labels[0] = "Dired-style + hjkl arrows";
        return 1;
    }
    if (out_names != NULL) out_names[0] = "default";
    if (out_labels != NULL) out_labels[0] = "Default";
    return 1;
}

const char *mzt_lib_panel_id_str(mzt_lib_panel_id id) {
    switch (id) {
    case MZT_LP_ARTISTS: return "artists";
    case MZT_LP_ALBUMS:  return "albums";
    case MZT_LP_TRACKS:  return "tracks";
    case MZT_LP_QUEUE:   return "queue";
    default:             return "artists";
    }
}

const char *mzt_lib_panel_label(mzt_lib_panel_id id) {
    switch (id) {
    case MZT_LP_ARTISTS: return "Artists";
    case MZT_LP_ALBUMS:  return "Albums";
    case MZT_LP_TRACKS:  return "Tracks";
    case MZT_LP_QUEUE:   return "Queue";
    default:             return "Artists";
    }
}

bool mzt_lib_panel_from_str(const char *s, mzt_lib_panel_id *out) {
    if (s == NULL) return false;
    if (strcasecmp(s, "artists") == 0) { if (out) *out = MZT_LP_ARTISTS; return true; }
    if (strcasecmp(s, "albums") == 0)  { if (out) *out = MZT_LP_ALBUMS;  return true; }
    if (strcasecmp(s, "tracks") == 0)  { if (out) *out = MZT_LP_TRACKS;  return true; }
    if (strcasecmp(s, "queue") == 0)   { if (out) *out = MZT_LP_QUEUE;   return true; }
    return false;
}

/* ==================== Preset Bindings per Scope ==================== */

static int add_key(mzt_key_seq *out, int count, int max_out, mzt_key_seq seq) {
    if (count >= max_out || seq.count == 0U) return count;
    for (int i = 0; i < count; ++i) {
        if (mzt_kb_seq_equals(&out[i], &seq)) return count;
    }
    out[count++] = seq;
    return count;
}

static int preset_keys_for_action(mzt_kb_scope scope, const char *profile,
                                  const char *action_id, mzt_key_seq *out, int max_out) {
    if (action_id == NULL || out == NULL || max_out <= 0) return 0;
    const char *prof = (profile != NULL && profile[0] != '\0') ? profile : mzt_kb_scope_default_profile(scope);
    int n = 0;

    if (scope == MZT_KB_SCOPE_NAVIGATION) {
        if (strcmp(action_id, "open_queue") == 0)     n = add_key(out, n, max_out, make_seq1(SDLK_1, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_library") == 0)   n = add_key(out, n, max_out, make_seq1(SDLK_2, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_playlists") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_3, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_search") == 0)    n = add_key(out, n, max_out, make_seq1(SDLK_4, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_files") == 0)     n = add_key(out, n, max_out, make_seq1(SDLK_5, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_history") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_6, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_now_playing") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_F11, SDL_KMOD_NONE));
        else if (strcmp(action_id, "open_extensions") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_7, SDL_KMOD_NONE));
        else if (strcmp(action_id, "locate_playing") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_O, SDL_KMOD_NONE));
        else if (strcmp(action_id, "locate_selected") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_O, SDL_KMOD_CTRL));
        return n;
    }

    if (scope == MZT_KB_SCOPE_QUEUE) {
        if (strcmp(action_id, "move_down") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_J, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_DOWN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "move_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_K, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_UP, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "move_item_down") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "move_item_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "move_item_top") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_LESS, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "move_item_bottom") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_GREATER, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "promote_play_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_M, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "cut_selected") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_W, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "copy_selected") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_W, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "paste_tracks") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_Y, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_V, (SDL_Keymod)(SDL_KMOD_CTRL | SDL_KMOD_SHIFT)));
        } else if (strcmp(action_id, "deduplicate_queue") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_D, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "undo_edit") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_U, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_Z, SDL_KMOD_CTRL));
            n = add_key(out, n, max_out, make_seq1(SDLK_SLASH, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "redo_edit") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_R, SDL_KMOD_CTRL));
            n = add_key(out, n, max_out, make_seq1(SDLK_Z, (SDL_Keymod)(SDL_KMOD_CTRL | SDL_KMOD_SHIFT)));
        } else if (strcmp(action_id, "page_down") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_PAGEDOWN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_V, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "page_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_PAGEUP, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_V, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "play_selected") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_RETURN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_KP_ENTER, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_SPACE, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "remove_selected") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_D, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_DELETE, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_BACKSPACE, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "clear_queue") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_C, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "clear_play_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_X, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "find_library") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_L, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "add_to_playlist") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_A, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "search") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_SLASH, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_S, SDL_KMOD_CTRL));
            n = add_key(out, n, max_out, make_seq1(SDLK_F, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "search_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "search_previous") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "escape") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_ESCAPE, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_G, SDL_KMOD_CTRL));
        }
        return n;
    }

    if (scope == MZT_KB_SCOPE_LIBRARY) {
        if (strcmp(action_id, "move_down") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_J, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_DOWN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "move_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_K, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_UP, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "move_item_down") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "move_item_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "page_down") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_PAGEDOWN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_V, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "page_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_PAGEUP, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_V, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "focus_previous") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_H, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "focus_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_L, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "focus_queue") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_Q, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "search") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_SLASH, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_S, SDL_KMOD_CTRL));
            n = add_key(out, n, max_out, make_seq1(SDLK_F, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "search_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "search_previous") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "play_now") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_RETURN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_KP_ENTER, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_RETURN, SDL_KMOD_ALT));
            n = add_key(out, n, max_out, make_seq1(SDLK_KP_ENTER, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "add_to_playlist") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_A, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "add_to_queue") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_SPACE, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "play_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_SPACE, SDL_KMOD_ALT));
        } else if (strcmp(action_id, "mark") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_M, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "mark_all") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_M, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "unmark") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_U, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "unmark_all") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_U, SDL_KMOD_SHIFT));
        } else if (strcmp(action_id, "escape") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_ESCAPE, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_G, SDL_KMOD_CTRL));
        }
        return n;
    }

    if (scope == MZT_KB_SCOPE_EXPLORER) {
        bool is_dired = (strcmp(prof, "dired") == 0);
        bool is_dired_hjkl = (strcmp(prof, "dired_hjkl") == 0);
        bool is_vim = (!is_dired && !is_dired_hjkl);

        if (is_vim) {
            if (strcmp(action_id, "move_down") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_J, SDL_KMOD_NONE));
            else if (strcmp(action_id, "move_up") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_K, SDL_KMOD_NONE));
            else if (strcmp(action_id, "navigate_up") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_H, SDL_KMOD_NONE));
            else if (strcmp(action_id, "navigate_in") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_L, SDL_KMOD_NONE));
            else if (strcmp(action_id, "scroll_to_top") == 0) n = add_key(out, n, max_out, make_seq2(SDLK_G, SDL_KMOD_NONE, SDLK_G, SDL_KMOD_NONE));
            else if (strcmp(action_id, "scroll_to_bottom") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_G, SDL_KMOD_SHIFT));
            else if (strcmp(action_id, "play_selected") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_SPACE, SDL_KMOD_NONE));
            else if (strcmp(action_id, "add_to_playlist") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_A, SDL_KMOD_NONE));
            else if (strcmp(action_id, "add_to_queue") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_Q, SDL_KMOD_NONE));
            else if (strcmp(action_id, "play_next") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_NONE));
            else if (strcmp(action_id, "import_directory") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_I, SDL_KMOD_NONE));
            else if (strcmp(action_id, "go_to_start") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_B, SDL_KMOD_NONE));
            else if (strcmp(action_id, "go_home") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_TILDE, SDL_KMOD_NONE));
            else if (strcmp(action_id, "search_next") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_CTRL));
            } else if (strcmp(action_id, "search_previous") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_SHIFT));
                n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_CTRL));
            } else if (strcmp(action_id, "escape") == 0) n = add_key(out, n, max_out, make_seq1(SDLK_ESCAPE, SDL_KMOD_NONE));
        } else if (is_dired) {
            if (strcmp(action_id, "move_down") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_CTRL));
            } else if (strcmp(action_id, "move_up") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_CTRL));
            } else if (strcmp(action_id, "play_selected") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_SPACE, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "add_to_queue") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_S, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "add_to_playlist") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_A, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "play_next") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_EXCLAIM, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "import_directory") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_I, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "go_to_start") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_B, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "go_home") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_TILDE, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "escape") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_Q, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_ESCAPE, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "scroll_to_top") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_HOME, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "scroll_to_bottom") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_END, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "page_down") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_V, SDL_KMOD_CTRL));
            } else if (strcmp(action_id, "page_up") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_V, SDL_KMOD_ALT));
            }
        } else {
            /* dired_hjkl */
            if (strcmp(action_id, "move_down") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_J, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "move_up") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_K, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "navigate_up") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_H, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "navigate_in") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_L, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "play_selected") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_SPACE, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "add_to_queue") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_S, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "add_to_playlist") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_A, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "play_next") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_EXCLAIM, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "import_directory") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_I, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "go_to_start") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_B, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "go_home") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_TILDE, SDL_KMOD_NONE));
            } else if (strcmp(action_id, "escape") == 0) {
                n = add_key(out, n, max_out, make_seq1(SDLK_Q, SDL_KMOD_NONE));
                n = add_key(out, n, max_out, make_seq1(SDLK_ESCAPE, SDL_KMOD_NONE));
            }
        }
        /* Explorer aliases participate in conflict resolution and removal. */
        if (strcmp(action_id, "navigate_up") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_LEFT, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_BACKSPACE, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "navigate_in") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_RIGHT, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "play_selected") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_RETURN, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_KP_ENTER, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "find_file") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_SLASH, SDL_KMOD_NONE));
            n = add_key(out, n, max_out, make_seq1(SDLK_S, SDL_KMOD_CTRL));
            n = add_key(out, n, max_out, make_seq1(SDLK_F, SDL_KMOD_CTRL));
        } else if (strcmp(action_id, "search_next") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_N, SDL_KMOD_ALT));
            n = add_key(out, n, max_out, make_seq1(SDLK_F3, SDL_KMOD_NONE));
        } else if (strcmp(action_id, "search_previous") == 0) {
            n = add_key(out, n, max_out, make_seq1(SDLK_P, SDL_KMOD_ALT));
            n = add_key(out, n, max_out, make_seq1(SDLK_F3, SDL_KMOD_SHIFT));
        }
        return n;
    }

    return 0;
}

/* ==================== Init / Reset / Overrides ==================== */

void mzt_keybinds_reset_focus_order(mzt_keybinds *kb) {
    if (kb == NULL) return;
    kb->focus_order[0] = MZT_LP_ARTISTS;
    kb->focus_order[1] = MZT_LP_ALBUMS;
    kb->focus_order[2] = MZT_LP_TRACKS;
    kb->focus_order[3] = MZT_LP_QUEUE;
    kb->focus_order_count = 4;
    kb->focus_order_explicit = false;
}

void mzt_keybinds_reset_scope(mzt_keybinds *kb, mzt_kb_scope scope) {
    if (kb == NULL || (int)scope < 0 || scope >= MZT_KB_SCOPE_COUNT) return;
    mzt_kb_scope_state *sc = &kb->scopes[scope];
    memset(sc, 0, sizeof(*sc));
    kb_copy(sc->profile, sizeof(sc->profile), mzt_kb_scope_default_profile(scope));
    if (scope == MZT_KB_SCOPE_LIBRARY) {
        mzt_keybinds_reset_focus_order(kb);
    }
    if (scope == MZT_KB_SCOPE_EXPLORER) {
        kb->explorer_show_hints = false;
    }
    mzt_kb_cancel_chord(kb);
}

void mzt_keybinds_init_defaults(mzt_keybinds *kb) {
    if (kb == NULL) return;
    memset(kb, 0, sizeof(*kb));
    for (int s = 0; s < MZT_KB_SCOPE_COUNT; ++s) {
        mzt_keybinds_reset_scope(kb, (mzt_kb_scope)s);
    }
}

static mzt_kb_override *find_override_mut(mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id) {
    if (kb == NULL || (int)scope < 0 || scope >= MZT_KB_SCOPE_COUNT || action_id == NULL) return NULL;
    mzt_kb_scope_state *sc = &kb->scopes[scope];
    for (int i = 0; i < sc->override_count; ++i) {
        if (strcmp(sc->overrides[i].action_id, action_id) == 0) {
            return &sc->overrides[i];
        }
    }
    return NULL;
}

static const mzt_kb_override *find_override_const(const mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id) {
    if (kb == NULL || (int)scope < 0 || scope >= MZT_KB_SCOPE_COUNT || action_id == NULL) return NULL;
    const mzt_kb_scope_state *sc = &kb->scopes[scope];
    for (int i = 0; i < sc->override_count; ++i) {
        if (strcmp(sc->overrides[i].action_id, action_id) == 0) {
            return &sc->overrides[i];
        }
    }
    return NULL;
}

int mzt_kb_effective_keys(const mzt_keybinds *kb, mzt_kb_scope scope,
                          const char *action_id, mzt_key_seq *out, int max_out) {
    if (kb == NULL || out == NULL || max_out <= 0 || action_id == NULL) return 0;
    const mzt_kb_override *ov = find_override_const(kb, scope, action_id);
    if (ov != NULL && ov->active) {
        int cnt = ov->key_count < max_out ? ov->key_count : max_out;
        for (int i = 0; i < cnt; ++i) out[i] = ov->keys[i];
        return cnt;
    }
    return preset_keys_for_action(scope, kb->scopes[scope].profile, action_id, out, max_out);
}

bool mzt_kb_action_is_customized(const mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id) {
    const mzt_kb_override *ov = find_override_const(kb, scope, action_id);
    return (ov != NULL && ov->active);
}

void mzt_kb_set_profile(mzt_keybinds *kb, mzt_kb_scope scope, const char *profile_name) {
    if (kb == NULL || (int)scope < 0 || scope >= MZT_KB_SCOPE_COUNT) return;
    const char *valid = mzt_kb_scope_default_profile(scope);
    if (profile_name != NULL && profile_name[0] != '\0') {
        const char *names[4];
        int pn = mzt_kb_scope_profiles(scope, names, NULL, 4);
        for (int i = 0; i < pn; ++i) {
            if (strcasecmp(names[i], profile_name) == 0) {
                valid = names[i];
                break;
            }
        }
    }
    kb_copy(kb->scopes[scope].profile, sizeof(kb->scopes[scope].profile), valid);
    mzt_kb_cancel_chord(kb);
}

void mzt_kb_set_action_override(mzt_keybinds *kb, mzt_kb_scope scope,
                                const char *action_id, const mzt_key_seq *keys, int count) {
    if (kb == NULL || (int)scope < 0 || scope >= MZT_KB_SCOPE_COUNT || !scope_has_action(scope, action_id)) {
        return;
    }
    if (count < 0) count = 0;
    if (count > MZT_KB_MAX_KEYS_PER_ACTION) count = MZT_KB_MAX_KEYS_PER_ACTION;

    /* Remove conflicting bindings from other actions in the same scope if keys are assigned. */
    if (count > 0 && keys != NULL) {
        int an = 0;
        const mzt_kb_action_def *defs = mzt_kb_scope_actions(scope, &an);
        for (int ai = 0; ai < an; ++ai) {
            if (strcmp(defs[ai].id, action_id) == 0) continue;
            mzt_key_seq other_keys[MZT_KB_MAX_KEYS_PER_ACTION];
            int on = mzt_kb_effective_keys(kb, scope, defs[ai].id, other_keys, MZT_KB_MAX_KEYS_PER_ACTION);
            bool conflict = false;
            mzt_key_seq kept[MZT_KB_MAX_KEYS_PER_ACTION];
            int kn = 0;
            for (int oi = 0; oi < on; ++oi) {
                bool clash = false;
                for (int ki = 0; ki < count; ++ki) {
                    if (mzt_kb_seq_equals(&other_keys[oi], &keys[ki])) {
                        clash = true;
                        conflict = true;
                        break;
                    }
                }
                if (!clash && kn < MZT_KB_MAX_KEYS_PER_ACTION) kept[kn++] = other_keys[oi];
            }
            if (conflict) {
                mzt_kb_override *oov = find_override_mut(kb, scope, defs[ai].id);
                if (oov == NULL && kb->scopes[scope].override_count < MZT_KB_MAX_ACTIONS_PER_SCOPE) {
                    oov = &kb->scopes[scope].overrides[kb->scopes[scope].override_count++];
                    memset(oov, 0, sizeof(*oov));
                    kb_copy(oov->action_id, sizeof(oov->action_id), defs[ai].id);
                }
                if (oov != NULL) {
                    oov->active = true;
                    oov->key_count = kn;
                    for (int k = 0; k < kn; ++k) oov->keys[k] = kept[k];
                }
            }
        }
    }

    mzt_kb_override *ov = find_override_mut(kb, scope, action_id);
    if (ov == NULL) {
        if (kb->scopes[scope].override_count >= MZT_KB_MAX_ACTIONS_PER_SCOPE) return;
        ov = &kb->scopes[scope].overrides[kb->scopes[scope].override_count++];
        memset(ov, 0, sizeof(*ov));
        kb_copy(ov->action_id, sizeof(ov->action_id), action_id);
    }
    ov->active = true;
    ov->key_count = 0;
    for (int i = 0; i < count && keys != NULL; ++i) {
        if (keys[i].count == 0U) continue;
        ov->key_count = add_key(ov->keys, ov->key_count, MZT_KB_MAX_KEYS_PER_ACTION, keys[i]);
    }
}

void mzt_kb_add_action_key(mzt_keybinds *kb, mzt_kb_scope scope,
                           const char *action_id, const mzt_key_seq *seq) {
    if (kb == NULL || seq == NULL || seq->count == 0U) return;
    mzt_key_seq cur[MZT_KB_MAX_KEYS_PER_ACTION];
    int n = mzt_kb_effective_keys(kb, scope, action_id, cur, MZT_KB_MAX_KEYS_PER_ACTION);
    n = add_key(cur, n, MZT_KB_MAX_KEYS_PER_ACTION, *seq);
    mzt_kb_set_action_override(kb, scope, action_id, cur, n);
}

void mzt_kb_unbind_action(mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id) {
    mzt_kb_set_action_override(kb, scope, action_id, NULL, 0);
}

void mzt_kb_clear_action_override(mzt_keybinds *kb, mzt_kb_scope scope, const char *action_id) {
    mzt_kb_override *ov = find_override_mut(kb, scope, action_id);
    if (ov != NULL) {
        ov->active = false;
        ov->key_count = 0;
    }
}

/* ==================== Focus Order Helpers ==================== */

bool mzt_kb_has_explicit_focus_order(const mzt_keybinds *kb) {
    return kb != NULL && kb->focus_order_explicit && kb->focus_order_count > 0;
}

void mzt_kb_set_focus_order(mzt_keybinds *kb, const mzt_lib_panel_id *order, int count) {
    if (kb == NULL || order == NULL || count <= 0) return;
    mzt_lib_panel_id clean[MZT_LP_COUNT];
    int n = 0;
    for (int i = 0; i < count && n < MZT_LP_COUNT; ++i) {
        mzt_lib_panel_id id = order[i];
        if ((int)id < 0 || id >= MZT_LP_COUNT) continue;
        bool dup = false;
        for (int j = 0; j < n; ++j) {
            if (clean[j] == id) { dup = true; break; }
        }
        if (!dup) clean[n++] = id;
    }
    if (n <= 0) return;
    for (int i = 0; i < n; ++i) kb->focus_order[i] = clean[i];
    kb->focus_order_count = n;
    kb->focus_order_explicit = true;
}

bool mzt_kb_focus_order_contains(const mzt_keybinds *kb, mzt_lib_panel_id id) {
    if (kb == NULL) return false;
    for (int i = 0; i < kb->focus_order_count; ++i) {
        if (kb->focus_order[i] == id) return true;
    }
    return false;
}

void mzt_kb_focus_order_toggle(mzt_keybinds *kb, mzt_lib_panel_id id) {
    if (kb == NULL || (int)id < 0 || id >= MZT_LP_COUNT) return;
    int pos = -1;
    for (int i = 0; i < kb->focus_order_count; ++i) {
        if (kb->focus_order[i] == id) { pos = i; break; }
    }
    if (pos >= 0) {
        /* Always keep at least 1 panel in focus order. */
        if (kb->focus_order_count <= 1) return;
        for (int i = pos; i + 1 < kb->focus_order_count; ++i) {
            kb->focus_order[i] = kb->focus_order[i + 1];
        }
        kb->focus_order_count--;
        kb->focus_order_explicit = true;
    } else if (kb->focus_order_count < MZT_LP_COUNT) {
        kb->focus_order[kb->focus_order_count++] = id;
        kb->focus_order_explicit = true;
    }
}

void mzt_kb_focus_order_move(mzt_keybinds *kb, mzt_lib_panel_id id, int delta) {
    if (kb == NULL || delta == 0) return;
    int pos = -1;
    for (int i = 0; i < kb->focus_order_count; ++i) {
        if (kb->focus_order[i] == id) { pos = i; break; }
    }
    if (pos < 0) return;
    int np = pos + delta;
    if (np < 0 || np >= kb->focus_order_count) return;
    mzt_lib_panel_id tmp = kb->focus_order[pos];
    kb->focus_order[pos] = kb->focus_order[np];
    kb->focus_order[np] = tmp;
    kb->focus_order_explicit = true;
}

mzt_lib_panel_id mzt_kb_focus_order_step(const mzt_keybinds *kb, mzt_lib_panel_id current, int delta) {
    if (kb == NULL || kb->focus_order_count <= 0) return current;
    int pos = -1;
    for (int i = 0; i < kb->focus_order_count; ++i) {
        if (kb->focus_order[i] == current) { pos = i; break; }
    }
    if (pos < 0) {
        return (delta >= 0) ? kb->focus_order[0] : kb->focus_order[kb->focus_order_count - 1];
    }
    int n = kb->focus_order_count;
    int np = ((pos + delta) % n + n) % n;
    return kb->focus_order[np];
}

int mzt_kb_effective_focus_order(const mzt_keybinds *kb, const mzt_layout_config *layout,
                                 mzt_lib_panel_id out[MZT_LP_COUNT]) {
    if (out == NULL) return 0;
    if (mzt_kb_has_explicit_focus_order(kb)) {
        int n = 0;
        for (int i = 0; i < kb->focus_order_count && n < MZT_LP_COUNT; ++i) {
            mzt_lib_panel_id id = kb->focus_order[i];
            if ((int)id < 0 || id >= MZT_LP_COUNT) continue;
            bool dup = false;
            for (int j = 0; j < n; ++j) {
                if (out[j] == id) { dup = true; break; }
            }
            if (!dup) out[n++] = id;
        }
        if (n > 0) return n;
    }
    int n = 0;
    if (layout != NULL) {
        for (int i = 0; i < MZT_LP_COUNT; ++i) {
            int raw = layout->panel_order[i];
            if (raw < 0 || raw >= MZT_LP_COUNT) continue;
            mzt_lib_panel_id id = (mzt_lib_panel_id)raw;
            bool dup = false;
            for (int j = 0; j < n; ++j) {
                if (out[j] == id) { dup = true; break; }
            }
            if (!dup) out[n++] = id;
        }
    }
    for (int i = 0; i < MZT_LP_COUNT && n < MZT_LP_COUNT; ++i) {
        mzt_lib_panel_id id = (mzt_lib_panel_id)i;
        bool dup = false;
        for (int j = 0; j < n; ++j) {
            if (out[j] == id) { dup = true; break; }
        }
        if (!dup) out[n++] = id;
    }
    return n;
}

mzt_lib_panel_id mzt_kb_effective_focus_order_step(const mzt_keybinds *kb,
                                                   const mzt_layout_config *layout,
                                                   const bool visible[MZT_LP_COUNT],
                                                   mzt_lib_panel_id current, int delta) {
    mzt_lib_panel_id eff[MZT_LP_COUNT];
    int n = mzt_kb_effective_focus_order(kb, layout, eff);
    if (n <= 0) return current;
    int dir = (delta >= 0) ? +1 : -1;
    int pos = -1;
    for (int i = 0; i < n; ++i) {
        if (eff[i] == current) { pos = i; break; }
    }
    if (pos < 0) {
        for (int step = 0; step < n; ++step) {
            int idx = (dir > 0) ? step : (n - 1 - step);
            if (visible == NULL || visible[eff[idx]]) return eff[idx];
        }
        return current;
    }
    for (int step = 1; step <= n; ++step) {
        int idx = ((pos + dir * step) % n + n) % n;
        if (visible == NULL || visible[eff[idx]]) return eff[idx];
    }
    return current;
}

void mzt_kb_format_focus_order_list(const mzt_lib_panel_id *order, int count, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (order == NULL || count <= 0) return;
    size_t pos = 0U;
    int lim = count < MZT_LP_COUNT ? count : MZT_LP_COUNT;
    for (int i = 0; i < lim; ++i) {
        const char *lbl = mzt_lib_panel_label(order[i]);
        int w = snprintf(out + pos, cap - pos, "%s%s", i > 0 ? ", " : "", lbl);
        if (w <= 0) break;
        if (pos + (size_t)w >= cap) {
            out[cap - 1U] = '\0';
            break;
        }
        pos += (size_t)w;
    }
}

/* ==================== Key Parsing & Formatting (Qt PortableText + SDL3) ==================== */

static bool parse_single_stroke(const char *raw, SDL_Keycode *out_key, SDL_Keymod *out_mod) {
    if (raw == NULL || out_key == NULL || out_mod == NULL) return false;
    while (*raw != '\0' && isspace((unsigned char)*raw)) raw++;
    size_t len = strlen(raw);
    while (len > 0U && isspace((unsigned char)raw[len - 1U])) len--;
    if (len == 0U || len >= 64U) return false;

    char buf[64];
    memcpy(buf, raw, len);
    buf[len] = '\0';

    SDL_Keymod mod = SDL_KMOD_NONE;
    char *p = buf;
    for (;;) {
        char *plus = strchr(p, '+');
        if (plus == NULL || plus == p) break;
        /* Stop if '+' is the final key itself (e.g. "Ctrl++" -> mod="Ctrl", key="+"). */
        size_t mlen = (size_t)(plus - p);
        if (mlen == 4U && strncasecmp(p, "Ctrl", 4U) == 0) {
            mod = (SDL_Keymod)(mod | SDL_KMOD_CTRL);
            p = plus + 1;
        } else if (mlen == 7U && strncasecmp(p, "Control", 7U) == 0) {
            mod = (SDL_Keymod)(mod | SDL_KMOD_CTRL);
            p = plus + 1;
        } else if (mlen == 3U && strncasecmp(p, "Alt", 3U) == 0) {
            mod = (SDL_Keymod)(mod | SDL_KMOD_ALT);
            p = plus + 1;
        } else if (mlen == 4U && strncasecmp(p, "Meta", 4U) == 0) {
            mod = (SDL_Keymod)(mod | SDL_KMOD_GUI);
            p = plus + 1;
        } else if (mlen == 5U && strncasecmp(p, "Super", 5U) == 0) {
            mod = (SDL_Keymod)(mod | SDL_KMOD_GUI);
            p = plus + 1;
        } else if (mlen == 5U && strncasecmp(p, "Shift", 5U) == 0) {
            mod = (SDL_Keymod)(mod | SDL_KMOD_SHIFT);
            p = plus + 1;
        } else {
            break;
        }
    }

    while (*p != '\0' && isspace((unsigned char)*p)) p++;
    if (*p == '\0') return false;

    SDL_Keycode key = SDLK_UNKNOWN;
    if (strlen(p) == 1U) {
        unsigned char ch = (unsigned char)p[0];
        if (ch >= 'A' && ch <= 'Z') {
            /* Qt PortableText writes uppercase single letters ("J") for unshifted Key_J,
             * and "Shift+J" when Shift is held. */
            key = (SDL_Keycode)(SDLK_A + (ch - 'A'));
        } else if (ch >= 'a' && ch <= 'z') {
            key = (SDL_Keycode)(SDLK_A + (ch - 'a'));
        } else if (ch >= '0' && ch <= '9') {
            key = (SDL_Keycode)(SDLK_0 + (ch - '0'));
        } else {
            switch (ch) {
            case '/': key = SDLK_SLASH; break;
            case '\\': key = SDLK_BACKSLASH; break;
            case '<': key = SDLK_LESS; break;
            case '>': key = SDLK_GREATER; break;
            case '!': key = SDLK_EXCLAIM; break;
            case '~': key = SDLK_TILDE; break;
            case '?': key = SDLK_QUESTION; break;
            case ',': key = SDLK_COMMA; break;
            case '.': key = SDLK_PERIOD; break;
            case '-': key = SDLK_MINUS; break;
            case '=': key = SDLK_EQUALS; break;
            case '+': key = SDLK_PLUS; break;
            case '[': key = SDLK_LEFTBRACKET; break;
            case ']': key = SDLK_RIGHTBRACKET; break;
            case ';': key = SDLK_SEMICOLON; break;
            case '\'': key = SDLK_APOSTROPHE; break;
            case '`': key = SDLK_GRAVE; break;
            default: key = (SDL_Keycode)ch; break;
            }
        }
    } else if (strcasecmp(p, "Space") == 0) key = SDLK_SPACE;
    else if (strcasecmp(p, "Return") == 0) key = SDLK_RETURN;
    else if (strcasecmp(p, "Enter") == 0) key = SDLK_KP_ENTER;
    else if (strcasecmp(p, "Esc") == 0 || strcasecmp(p, "Escape") == 0) key = SDLK_ESCAPE;
    else if (strcasecmp(p, "Tab") == 0) key = SDLK_TAB;
    else if (strcasecmp(p, "Backspace") == 0) key = SDLK_BACKSPACE;
    else if (strcasecmp(p, "Del") == 0 || strcasecmp(p, "Delete") == 0) key = SDLK_DELETE;
    else if (strcasecmp(p, "Ins") == 0 || strcasecmp(p, "Insert") == 0) key = SDLK_INSERT;
    else if (strcasecmp(p, "Home") == 0) key = SDLK_HOME;
    else if (strcasecmp(p, "End") == 0) key = SDLK_END;
    else if (strcasecmp(p, "PgUp") == 0 || strcasecmp(p, "PageUp") == 0 || strcasecmp(p, "Page Up") == 0) key = SDLK_PAGEUP;
    else if (strcasecmp(p, "PgDown") == 0 || strcasecmp(p, "PageDown") == 0 || strcasecmp(p, "Page Down") == 0) key = SDLK_PAGEDOWN;
    else if (strcasecmp(p, "Up") == 0) key = SDLK_UP;
    else if (strcasecmp(p, "Down") == 0) key = SDLK_DOWN;
    else if (strcasecmp(p, "Left") == 0) key = SDLK_LEFT;
    else if (strcasecmp(p, "Right") == 0) key = SDLK_RIGHT;
    else if ((p[0] == 'F' || p[0] == 'f') && isdigit((unsigned char)p[1])) {
        char *end = NULL;
        long fn = strtol(p + 1, &end, 10);
        if (end != NULL && *end == '\0' && fn >= 1 && fn <= 12) key = SDLK_F1 + (SDL_Keycode)(fn - 1);
    } else {
        SDL_Keycode from_sdl = SDL_GetKeyFromName(p);
        if (from_sdl != SDLK_UNKNOWN) key = from_sdl;
    }

    if (key == SDLK_UNKNOWN) return false;
    *out_key = key;
    *out_mod = mzt_kb_norm_mod(key, mod);
    return true;
}

bool mzt_kb_parse_seq(const char *text, mzt_key_seq *out) {
    if (text == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    while (*text != '\0' && isspace((unsigned char)*text)) text++;
    size_t len = strlen(text);
    while (len > 0U && isspace((unsigned char)text[len - 1U])) len--;
    if (len == 0U || len >= 96U) return false;

    /* Check for 2-stroke chord separated by ", " (e.g. "G, G"); avoid splitting lone ",". */
    const char *sep = (len >= 3U) ? strstr(text, ", ") : NULL;
    if (sep != NULL) {
        char s0[64], s1[64];
        size_t l0 = (size_t)(sep - text);
        size_t l1 = len - l0 - 2U;
        if (l0 == 0U || l0 >= sizeof(s0) || l1 == 0U || l1 >= sizeof(s1)) return false;
        memcpy(s0, text, l0); s0[l0] = '\0';
        memcpy(s1, sep + 2, l1); s1[l1] = '\0';
        SDL_Keycode k0 = SDLK_UNKNOWN, k1 = SDLK_UNKNOWN;
        SDL_Keymod m0 = SDL_KMOD_NONE, m1 = SDL_KMOD_NONE;
        if (!parse_single_stroke(s0, &k0, &m0) || !parse_single_stroke(s1, &k1, &m1)) {
            return false;
        }
        *out = make_seq2(k0, m0, k1, m1);
        return true;
    }

    SDL_Keycode k0 = SDLK_UNKNOWN;
    SDL_Keymod m0 = SDL_KMOD_NONE;
    if (!parse_single_stroke(text, &k0, &m0)) return false;
    *out = make_seq1(k0, m0);
    return true;
}

static void format_single_stroke(SDL_Keycode key, SDL_Keymod mod, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (key == SDLK_UNKNOWN) return;
    SDL_Keymod m = mzt_kb_norm_mod(key, mod);
    size_t pos = 0U;
    if ((m & SDL_KMOD_CTRL) != 0) pos += (size_t)snprintf(out + pos, cap - pos, "Ctrl+");
    if ((m & SDL_KMOD_ALT) != 0 && pos < cap) pos += (size_t)snprintf(out + pos, cap - pos, "Alt+");
    if ((m & SDL_KMOD_SHIFT) != 0 && pos < cap) pos += (size_t)snprintf(out + pos, cap - pos, "Shift+");
    if ((m & SDL_KMOD_GUI) != 0 && pos < cap) pos += (size_t)snprintf(out + pos, cap - pos, "Super+");

    const char *kname = NULL;
    char ch_buf[8] = {0};
    if (key >= SDLK_A && key <= SDLK_Z) {
        ch_buf[0] = (char)('A' + (key - SDLK_A));
        kname = ch_buf;
    } else if (key >= SDLK_0 && key <= SDLK_9) {
        ch_buf[0] = (char)('0' + (key - SDLK_0));
        kname = ch_buf;
    } else if (key >= SDLK_F1 && key <= SDLK_F12) {
        (void)snprintf(ch_buf, sizeof(ch_buf), "F%d", (int)(key - SDLK_F1) + 1);
        kname = ch_buf;
    } else {
        switch (key) {
        case SDLK_SPACE:    kname = "Space"; break;
        case SDLK_RETURN:   kname = "Return"; break;
        case SDLK_KP_ENTER: kname = "Enter"; break;
        case SDLK_ESCAPE:   kname = "Esc"; break;
        case SDLK_TAB:      kname = "Tab"; break;
        case SDLK_BACKSPACE:kname = "Backspace"; break;
        case SDLK_DELETE:   kname = "Del"; break;
        case SDLK_INSERT:   kname = "Ins"; break;
        case SDLK_HOME:     kname = "Home"; break;
        case SDLK_END:      kname = "End"; break;
        case SDLK_PAGEUP:   kname = "PgUp"; break;
        case SDLK_PAGEDOWN: kname = "PgDown"; break;
        case SDLK_UP:       kname = "Up"; break;
        case SDLK_DOWN:     kname = "Down"; break;
        case SDLK_LEFT:     kname = "Left"; break;
        case SDLK_RIGHT:    kname = "Right"; break;
        case SDLK_SLASH:    kname = "/"; break;
        case SDLK_BACKSLASH:kname = "\\"; break;
        case SDLK_LESS:     kname = "<"; break;
        case SDLK_GREATER:  kname = ">"; break;
        case SDLK_EXCLAIM:  kname = "!"; break;
        case SDLK_TILDE:    kname = "~"; break;
        case SDLK_COMMA:    kname = ","; break;
        case SDLK_PERIOD:   kname = "."; break;
        case SDLK_MINUS:    kname = "-"; break;
        case SDLK_EQUALS:   kname = "="; break;
        case SDLK_PLUS:     kname = "+"; break;
        case SDLK_LEFTBRACKET:  kname = "["; break;
        case SDLK_RIGHTBRACKET: kname = "]"; break;
        default:
            kname = SDL_GetKeyName(key);
            if (kname == NULL || kname[0] == '\0') kname = "Key";
            break;
        }
    }
    if (pos < cap) (void)snprintf(out + pos, cap - pos, "%s", kname);
}

void mzt_kb_format_seq(const mzt_key_seq *seq, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (seq == NULL || seq->count == 0U) {
        kb_copy(out, cap, "Unbound");
        return;
    }
    char a[48] = "";
    format_single_stroke(seq->key[0], seq->mod[0], a, sizeof(a));
    if (seq->count == 2U) {
        char b[48] = "";
        format_single_stroke(seq->key[1], seq->mod[1], b, sizeof(b));
        snprintf(out, cap, "%s, %s", a, b);
    } else {
        kb_copy(out, cap, a);
    }
}

void mzt_kb_format_action_keys(const mzt_keybinds *kb, mzt_kb_scope scope,
                               const char *action_id, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
    int n = mzt_kb_effective_keys(kb, scope, action_id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
    if (n <= 0) {
        kb_copy(out, cap, "Unassigned");
        return;
    }
    size_t pos = 0U;
    for (int i = 0; i < n && pos + 2U < cap; ++i) {
        char ks[128];
        mzt_kb_format_seq(&keys[i], ks, sizeof(ks));
        int w = snprintf(out + pos, cap - pos, "%s%s", i > 0 ? ", " : "", ks);
        if (w > 0) pos += (size_t)w;
    }
}

/* ==================== Runtime Matching with Chord Support ==================== */

void mzt_kb_cancel_chord(mzt_keybinds *kb) {
    if (kb == NULL) return;
    kb->chord_pending = false;
    kb->chord_key = SDLK_UNKNOWN;
    kb->chord_mod = SDL_KMOD_NONE;
    kb->chord_started_ms = 0.0;
}

static bool is_modifier_only_key(SDL_Keycode key) {
    return key == SDLK_LSHIFT || key == SDLK_RSHIFT ||
           key == SDLK_LCTRL || key == SDLK_RCTRL ||
           key == SDLK_LALT || key == SDLK_RALT ||
           key == SDLK_LGUI || key == SDLK_RGUI ||
           key == SDLK_CAPSLOCK || key == SDLK_MODE;
}

static const char *finish_chord(mzt_keybinds *kb, mzt_kb_scope scope, SDL_Keycode key,
                                SDL_Keymod nm, double now_ms, const mzt_kb_action_def *defs, int an) {
    /* Expire stale chord after 1200 ms or scope switch. */
    if (kb->chord_pending &&
        (kb->chord_scope != scope || (now_ms > 0.0 && kb->chord_started_ms > 0.0 &&
                                      (now_ms - kb->chord_started_ms) > 1200.0))) {
        mzt_kb_cancel_chord(kb);
    }

    /* 1. If a chord prefix is pending in this scope, check 2-stroke completion first. */
    if (kb->chord_pending && kb->chord_scope == scope) {
        mzt_key_seq want2 = make_seq2(kb->chord_key, kb->chord_mod, key, nm);
        mzt_kb_cancel_chord(kb);
        for (int i = 0; i < an; ++i) {
            mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
            int kn = mzt_kb_effective_keys(kb, scope, defs[i].id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
            for (int k = 0; k < kn; ++k) {
                if (keys[k].count == 2U && mzt_kb_seq_equals(&keys[k], &want2)) {
                    return defs[i].id;
                }
            }
        }
    }

    return NULL;
}

const char *mzt_kb_finish_navigation_chord(mzt_keybinds *kb, SDL_Keycode key, SDL_Keymod mod, double now_ms) {
    if (!kb || !kb->chord_pending || kb->chord_scope != MZT_KB_SCOPE_NAVIGATION ||
        key == SDLK_UNKNOWN || is_modifier_only_key(key)) return NULL;
    int n = 0;
    const mzt_kb_action_def *defs = mzt_kb_scope_actions(MZT_KB_SCOPE_NAVIGATION, &n);
    return finish_chord(kb, MZT_KB_SCOPE_NAVIGATION, key, mzt_kb_norm_mod(key, mod), now_ms, defs, n);
}

static mzt_kb_match_result match_actions(mzt_keybinds *kb, mzt_kb_scope scope,
                                        SDL_Keycode key, SDL_Keymod mod, double now_ms,
                                        const mzt_kb_action_def *defs, int an) {
    mzt_kb_match_result res = {NULL, false, false};
    if (kb == NULL || (int)scope < 0 || scope >= MZT_KB_SCOPE_COUNT ||
        key == SDLK_UNKNOWN || is_modifier_only_key(key)) {
        return res;
    }

    SDL_Keymod nm = mzt_kb_norm_mod(key, mod);

    res.action_id = finish_chord(kb, scope, key, nm, now_ms, defs, an);
    if (res.action_id != NULL) {
        res.consumed = true;
        return res;
    }

    /* 2. Check if key is the prefix of any 2-stroke chord in this scope. */
    for (int i = 0; i < an; ++i) {
        mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
        int kn = mzt_kb_effective_keys(kb, scope, defs[i].id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
        for (int k = 0; k < kn; ++k) {
            if (keys[k].count == 2U && keys[k].key[0] == key && keys[k].mod[0] == nm) {
                kb->chord_pending = true;
                kb->chord_scope = scope;
                kb->chord_key = key;
                kb->chord_mod = nm;
                kb->chord_started_ms = now_ms;
                res.chord_started = true;
                res.consumed = true;
                return res;
            }
        }
    }

    /* 3. Match single-stroke bindings in this scope. */
    mzt_key_seq want1 = make_seq1(key, nm);
    for (int i = 0; i < an; ++i) {
        mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
        int kn = mzt_kb_effective_keys(kb, scope, defs[i].id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
        for (int k = 0; k < kn; ++k) {
            if (keys[k].count == 1U && mzt_kb_seq_equals(&keys[k], &want1)) {
                res.action_id = defs[i].id;
                res.consumed = true;
                return res;
            }
        }
    }

    /* Only an effective binding may reuse a retired preset key. */
    for (int i = 0; i < an; ++i) {
        if (!mzt_kb_action_is_customized(kb, scope, defs[i].id)) continue;
        mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
        int kn = preset_keys_for_action(scope, kb->scopes[scope].profile, defs[i].id,
                                        keys, MZT_KB_MAX_KEYS_PER_ACTION);
        for (int k = 0; k < kn; ++k) {
            if (mzt_kb_seq_equals(&keys[k], &want1)) {
                res.consumed = true;
                return res;
            }
        }
    }
    return res;
}

mzt_kb_match_result mzt_kb_match(mzt_keybinds *kb, mzt_kb_scope scope,
                                 SDL_Keycode key, SDL_Keymod mod, double now_ms) {
    int count = 0;
    const mzt_kb_action_def *defs = mzt_kb_scope_actions(scope, &count);
    return match_actions(kb, scope, key, mod, now_ms, defs, count);
}

mzt_kb_match_result mzt_kb_match_search(mzt_keybinds *kb, mzt_kb_scope scope,
                                        SDL_Keycode key, SDL_Keymod mod, double now_ms) {
    static const mzt_kb_action_def actions[] = {
        {.id = "escape"}, {.id = "search_next"}, {.id = "search_previous"}
    };
    return match_actions(kb, scope, key, mod, now_ms, actions, sizeof(actions) / sizeof(actions[0]));
}

/* ==================== File Explorer Hint Bar Text ==================== */

void mzt_kb_explorer_hint_text(const mzt_keybinds *kb, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (kb == NULL) return;

    const mzt_kb_scope_state *sc = &kb->scopes[MZT_KB_SCOPE_EXPLORER];
    bool has_custom = false;
    for (int i = 0; i < sc->override_count; ++i) {
        if (sc->overrides[i].active) { has_custom = true; break; }
    }
    if (!has_custom) {
        if (strcmp(sc->profile, "dired") == 0) {
            kb_copy(out, cap, "n/p move  Spc play  s queue  a playlist  ! next  i import  / find  b start  ~ home  q back");
        } else if (strcmp(sc->profile, "dired_hjkl") == 0) {
            kb_copy(out, cap, "j/k/h/l  n/p move  Spc play  s queue  a playlist  ! next  i import  / find  b start  ~ home  q back");
        } else {
            kb_copy(out, cap, "j/k/h/l  gg/G top/bottom  Spc play  a playlist  q queue  p next  i import  / find  b start  ~ home  Esc back");
        }
        return;
    }

    static const struct { const char *act; const char *tag; } parts[] = {
        {"move_down", " down"},
        {"move_up", " up"},
        {"navigate_up", " parent"},
        {"navigate_in", " open"},
        {"play_selected", " play"},
        {"add_to_playlist", " playlist"},
        {"add_to_queue", " queue"},
        {"play_next", " next"},
        {"import_directory", " import"},
        {"find_file", " find"},
        {"show_in_file_manager", " show in file manager"},
        {"go_to_start", " start"},
        {"go_home", " home"},
        {"escape", " back"},
    };
    size_t pos = 0U;
    for (size_t i = 0U; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        mzt_key_seq ks[2];
        if (mzt_kb_effective_keys(kb, MZT_KB_SCOPE_EXPLORER, parts[i].act, ks, 2) <= 0) continue;
        char kbuf[32];
        mzt_kb_format_seq(&ks[0], kbuf, sizeof(kbuf));
        int w = snprintf(out + pos, cap - pos, "%s%s%s", pos > 0U ? "  " : "", kbuf, parts[i].tag);
        if (w > 0 && pos + (size_t)w < cap) pos += (size_t)w;
    }
}

/* ==================== Declarative keybindings.dsl via libush_dsl ==================== */

static ush_dsl_parse_opts keybinds_dsl_opts(void) {
    ush_dsl_parse_opts opts;
    opts.flags = USH_DSL_OPT_ALLOW_SECTIONS | USH_DSL_OPT_REJECT_EQUALS | USH_DSL_OPT_REJECT_TABS;
    opts.indent_width = 2U;
    return opts;
}

typedef struct dsl_strbuf {
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} dsl_strbuf;

static void sb_append(dsl_strbuf *b, const char *s, size_t n) {
    if (b->oom || s == NULL || n == 0U) return;
    if (b->len + n + 1U > b->cap) {
        size_t ncap = b->cap == 0U ? 1024U : b->cap * 2U;
        while (ncap < b->len + n + 1U) ncap *= 2U;
        char *nd = (char *)realloc(b->data, ncap);
        if (nd == NULL) {
            b->oom = true;
            return;
        }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void sb_printf(dsl_strbuf *b, const char *fmt, ...) {
    if (b->oom) return;
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t u = (size_t)n;
    if (u >= sizeof(tmp)) u = sizeof(tmp) - 1U;
    sb_append(b, tmp, u);
}

static void sb_append_dsl_quoted(dsl_strbuf *b, const char *s) {
    sb_append(b, "\"", 1U);
    if (s != NULL) {
        for (const char *p = s; *p != '\0'; ++p) {
            if (*p == '\\' || *p == '"') {
                sb_append(b, "\\", 1U);
            }
            sb_append(b, p, 1U);
        }
    }
    sb_append(b, "\"", 1U);
}

bool mzt_keybinds_format_dsl(const mzt_keybinds *kb, char **out_utf8, size_t *out_len) {
    if (kb == NULL || out_utf8 == NULL) return false;
    *out_utf8 = NULL;
    if (out_len != NULL) *out_len = 0U;

    dsl_strbuf raw = {0};
    for (int s = 0; s < MZT_KB_SCOPE_COUNT; ++s) {
        mzt_kb_scope scope = (mzt_kb_scope)s;
        const mzt_kb_scope_state *sc = &kb->scopes[scope];
        const char *prof = sc->profile[0] != '\0' ? sc->profile : mzt_kb_scope_default_profile(scope);
        sb_printf(&raw, "[%s]\n", mzt_kb_scope_id(scope));
        sb_printf(&raw, "profile %s\n", prof);

        if (scope == MZT_KB_SCOPE_LIBRARY && mzt_kb_has_explicit_focus_order(kb)) {
            int cnt = kb->focus_order_count;
            if (cnt > MZT_LP_COUNT) cnt = MZT_LP_COUNT;
            sb_printf(&raw, "focus-order");
            for (int i = 0; i < cnt; ++i) {
                sb_printf(&raw, " %s", mzt_lib_panel_id_str(kb->focus_order[i]));
            }
            sb_printf(&raw, "\n");
        }
        if (scope == MZT_KB_SCOPE_EXPLORER) {
            sb_printf(&raw, "show-hints %s\n", kb->explorer_show_hints ? "yes" : "no");
        }

        for (int oi = 0; oi < sc->override_count; ++oi) {
            const mzt_kb_override *ov = &sc->overrides[oi];
            if (!ov->active || ov->action_id[0] == '\0') continue;
            if (ov->key_count <= 0) {
                sb_printf(&raw, "unbind %s\n", ov->action_id);
            } else {
                sb_printf(&raw, "bind %s", ov->action_id);
                for (int ki = 0; ki < ov->key_count; ++ki) {
                    char kbuf[128];
                    mzt_kb_format_seq(&ov->keys[ki], kbuf, sizeof(kbuf));
                    sb_append(&raw, " ", 1U);
                    sb_append_dsl_quoted(&raw, kbuf);
                }
                sb_printf(&raw, "\n");
            }
        }
        sb_printf(&raw, "\n");
    }

    if (raw.oom || raw.data == NULL) {
        free(raw.data);
        return false;
    }

    /* Canonicalize through libush_dsl (ush_dsl_parse -> ush_dsl_format). */
    ush_dsl_parse_opts opts = keybinds_dsl_opts();
    ush_dsl_doc *doc = NULL;
    ush_dsl_error derr;
    memset(&derr, 0, sizeof(derr));
    ush_status pst = ush_dsl_parse(raw.data, raw.len, &opts, &doc, &derr);
    free(raw.data);
    if (pst != USH_OK || doc == NULL) {
        return false;
    }

    char *canon = NULL;
    size_t clen = 0U;
    ush_status fst = ush_dsl_format(doc, &canon, &clen);
    ush_dsl_doc_close(doc);
    if (fst != USH_OK || canon == NULL) {
        return false;
    }

    *out_utf8 = canon;
    if (out_len != NULL) *out_len = clen;
    return true;
}

bool mzt_keybinds_parse_dsl(mzt_keybinds *kb, const char *src, size_t len, char *err, size_t err_cap) {
    if (kb == NULL || src == NULL) return false;
    ush_dsl_parse_opts opts = keybinds_dsl_opts();
    ush_dsl_doc *doc = NULL;
    ush_dsl_error derr;
    memset(&derr, 0, sizeof(derr));
    ush_status st = ush_dsl_parse(src, len, &opts, &doc, &derr);
    if (st != USH_OK || doc == NULL) {
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "keybindings.dsl:%u:%u: %s",
                     derr.line, derr.column, derr.message[0] ? derr.message : "parse error");
        }
        return false;
    }

    mzt_keybinds parsed;
    mzt_keybinds_init_defaults(&parsed);

    size_t scount = ush_dsl_section_count(doc);
    for (size_t si = 0U; si < scount; ++si) {
        const ush_dsl_section *sec = ush_dsl_section_at(doc, si);
        if (sec == NULL || sec->kind != USH_DSL_SEC_NAMED || sec->name == NULL) continue;
        mzt_kb_scope scope = MZT_KB_SCOPE_NAVIGATION;
        if (!mzt_kb_scope_from_id(sec->name, &scope)) continue;

        for (uint32_t ei = 0U; ei < sec->entry_count; ++ei) {
            const ush_dsl_entry *ent = ush_dsl_entry_at(doc, sec->first_entry + ei);
            if (ent == NULL || ent->token_count == 0U || ent->tokens == NULL) continue;
            const char *kw = ent->tokens[0].text;
            if (kw == NULL) continue;

            if (strcmp(kw, "profile") == 0 && ent->token_count >= 2U) {
                mzt_kb_set_profile(&parsed, scope, ent->tokens[1].text);
            } else if (scope == MZT_KB_SCOPE_LIBRARY && strcmp(kw, "focus-order") == 0 && ent->token_count >= 2U) {
                if (ent->token_count == 2U && strcasecmp(ent->tokens[1].text, "auto") == 0) {
                    mzt_keybinds_reset_focus_order(&parsed);
                } else {
                    mzt_lib_panel_id order[MZT_LP_COUNT];
                    int ocnt = 0;
                    bool valid_order = true;
                    for (size_t ti = 1U; ti < ent->token_count; ++ti) {
                        mzt_lib_panel_id pid = MZT_LP_ARTISTS;
                        if (!mzt_lib_panel_from_str(ent->tokens[ti].text, &pid)) {
                            valid_order = false;
                            break;
                        }
                        bool dup = false;
                        for (int j = 0; j < ocnt; ++j) {
                            if (order[j] == pid) { dup = true; break; }
                        }
                        if (!dup && ocnt < MZT_LP_COUNT) order[ocnt++] = pid;
                    }
                    if (valid_order && ocnt > 0) {
                        mzt_kb_set_focus_order(&parsed, order, ocnt);
                    }
                }
            } else if (scope == MZT_KB_SCOPE_EXPLORER && strcmp(kw, "show-hints") == 0 && ent->token_count >= 2U) {
                bool bval = false;
                ush_text_view tv = {ent->tokens[1].text, ent->tokens[1].len};
                if (ush_dsl_parse_bool(tv, &bval)) {
                    parsed.explorer_show_hints = bval;
                }
            } else if (strcmp(kw, "unbind") == 0 && ent->token_count >= 2U) {
                mzt_kb_unbind_action(&parsed, scope, ent->tokens[1].text);
            } else if (strcmp(kw, "bind") == 0 && ent->token_count >= 3U) {
                const char *act = ent->tokens[1].text;
                mzt_key_seq seqs[MZT_KB_MAX_KEYS_PER_ACTION];
                int scnt = 0;
                for (size_t ti = 2U; ti < ent->token_count && scnt < MZT_KB_MAX_KEYS_PER_ACTION; ++ti) {
                    mzt_key_seq seq;
                    if (mzt_kb_parse_seq(ent->tokens[ti].text, &seq)) {
                        scnt = add_key(seqs, scnt, MZT_KB_MAX_KEYS_PER_ACTION, seq);
                    }
                }
                if (scnt > 0) {
                    mzt_kb_set_action_override(&parsed, scope, act, seqs, scnt);
                }
            }
        }
    }

    ush_dsl_doc_close(doc);
    *kb = parsed;
    return true;
}

bool mzt_keybinds_load_file(mzt_keybinds *kb, const char *path, char *err, size_t err_cap) {
    if (kb == NULL || path == NULL || path[0] == '\0') return false;
    unsigned char *buf = NULL;
    size_t len = 0U;
    if (ush_file_read_all(path, 262144U, &buf, &len) != USH_OK || buf == NULL) {
        return false;
    }
    bool ok = mzt_keybinds_parse_dsl(kb, (const char *)buf, len, err, err_cap);
    free(buf);
    return ok;
}

bool mzt_keybinds_save_file(const mzt_keybinds *kb, const char *path, char *err, size_t err_cap) {
    if (kb == NULL || path == NULL || path[0] == '\0') return false;

    /* Ensure parent directory exists before atomic write. */
    const char *sl = strrchr(path, '/');
    if (sl != NULL && sl > path) {
        char parent[PATH_MAX];
        size_t plen = (size_t)(sl - path);
        if (plen < sizeof(parent)) {
            memcpy(parent, path, plen);
            parent[plen] = '\0';
            (void)mzt_paths_mkdir_p(parent, 0700);
        }
    }

    char *dsl = NULL;
    size_t dlen = 0U;
    if (!mzt_keybinds_format_dsl(kb, &dsl, &dlen) || dsl == NULL) {
        if (err != NULL && err_cap > 0U) kb_copy(err, err_cap, "Failed to format keybindings.dsl");
        return false;
    }
    ush_status wst = ush_file_write_atomic(path, dsl, dlen);
    free(dsl);
    if (wst != USH_OK) {
        if (err != NULL && err_cap > 0U) kb_copy(err, err_cap, "Failed to write keybindings.dsl");
        return false;
    }
    return true;
}

/* ==================== One-Time Legacy state.sqlite JSON Migration ==================== */

static bool apply_legacy_overrides_json(mzt_keybinds *kb, mzt_kb_scope scope, const char *ov_json) {
    if (kb == NULL || ov_json == NULL || ov_json[0] == '\0') return false;
    mzt_json *root = mzt_json_parse(ov_json, strlen(ov_json));
    if (root == NULL || root->type != MZT_JSON_OBJECT) {
        mzt_json_free(root);
        return false;
    }
    bool any = false;
    for (size_t i = 0U; i < root->u.obj.len; ++i) {
        const char *act = root->u.obj.entries[i].key;
        const mzt_json *arr = root->u.obj.entries[i].val;
        if (act == NULL || arr == NULL || arr->type != MZT_JSON_ARRAY) continue;
        if (!scope_has_action(scope, act)) continue;

        mzt_key_seq seqs[MZT_KB_MAX_KEYS_PER_ACTION];
        int scnt = 0;
        for (size_t k = 0U; k < arr->u.arr.len && scnt < MZT_KB_MAX_KEYS_PER_ACTION; ++k) {
            const char *ks = mzt_json_str(arr->u.arr.items[k], "");
            mzt_key_seq seq;
            if (ks[0] != '\0' && mzt_kb_parse_seq(ks, &seq)) {
                scnt = add_key(seqs, scnt, MZT_KB_MAX_KEYS_PER_ACTION, seq);
            }
        }
        mzt_kb_set_action_override(kb, scope, act, seqs, scnt);
        any = true;
    }
    mzt_json_free(root);
    return any;
}

bool mzt_keybinds_migrate_legacy_json(mzt_keybinds *kb, const char *settings_json,
                                      mzt_legacy_view_prefs *out_prefs) {
    if (out_prefs != NULL) memset(out_prefs, 0, sizeof(*out_prefs));
    if (kb == NULL || settings_json == NULL || settings_json[0] == '\0') return false;

    mzt_json *root = mzt_json_parse(settings_json, strlen(settings_json));
    if (root == NULL || root->type != MZT_JSON_OBJECT) {
        mzt_json_free(root);
        return false;
    }

    const mzt_json *settings = mzt_json_get(root, "settings");
    if (settings == NULL || settings->type != MZT_JSON_OBJECT) {
        settings = root;
    }

    bool migrated_any = false;

    /* Profiles first so overrides layer cleanly on top of the selected profile. */
    const char *fe_prof = mzt_json_str(mzt_json_get(settings, "fileExplorer.keyBindingProfile"), "");
    if (fe_prof[0] != '\0') { mzt_kb_set_profile(kb, MZT_KB_SCOPE_EXPLORER, fe_prof); migrated_any = true; }
    const char *mp_prof = mzt_json_str(mzt_json_get(settings, "mainPanel.keyBindingProfile"), "");
    if (mp_prof[0] != '\0') { mzt_kb_set_profile(kb, MZT_KB_SCOPE_LIBRARY, mp_prof); migrated_any = true; }
    const char *qs_prof = mzt_json_str(mzt_json_get(settings, "queueScreen.keyBindingProfile"), "");
    if (qs_prof[0] != '\0') { mzt_kb_set_profile(kb, MZT_KB_SCOPE_QUEUE, qs_prof); migrated_any = true; }

    /* Per-scope JSON overrides */
    if (apply_legacy_overrides_json(kb, MZT_KB_SCOPE_EXPLORER,
                                    mzt_json_str(mzt_json_get(settings, "fileExplorer.keyBindingOverrides"), ""))) {
        migrated_any = true;
    }
    if (apply_legacy_overrides_json(kb, MZT_KB_SCOPE_LIBRARY,
                                    mzt_json_str(mzt_json_get(settings, "mainPanel.keyBindingOverrides"), ""))) {
        migrated_any = true;
    }
    if (apply_legacy_overrides_json(kb, MZT_KB_SCOPE_QUEUE,
                                    mzt_json_str(mzt_json_get(settings, "queueScreen.keyBindingOverrides"), ""))) {
        migrated_any = true;
    }
    if (apply_legacy_overrides_json(kb, MZT_KB_SCOPE_NAVIGATION,
                                    mzt_json_str(mzt_json_get(settings, "navigation.keyBindingOverrides"), ""))) {
        migrated_any = true;
    }

    /* Library focus order */
    const char *fo_str = mzt_json_str(mzt_json_get(settings, "mainPanel.focusOrder"), "");
    if (fo_str[0] != '\0') {
        mzt_json *fo_arr = mzt_json_parse(fo_str, strlen(fo_str));
        if (fo_arr != NULL && fo_arr->type == MZT_JSON_ARRAY && fo_arr->u.arr.len > 0U) {
            mzt_lib_panel_id order[MZT_LP_COUNT];
            int ocnt = 0;
            bool ok_ord = true;
            for (size_t i = 0U; i < fo_arr->u.arr.len; ++i) {
                mzt_lib_panel_id pid = MZT_LP_ARTISTS;
                if (!mzt_lib_panel_from_str(mzt_json_str(fo_arr->u.arr.items[i], ""), &pid)) {
                    ok_ord = false;
                    break;
                }
                bool dup = false;
                for (int j = 0; j < ocnt; ++j) if (order[j] == pid) dup = true;
                if (!dup && ocnt < MZT_LP_COUNT) order[ocnt++] = pid;
            }
            if (ok_ord && ocnt > 0) {
                mzt_kb_set_focus_order(kb, order, ocnt);
                migrated_any = true;
            }
        }
        mzt_json_free(fo_arr);
    }

    const char *fe_hints = mzt_json_str(mzt_json_get(settings, "fileExplorer.showKeyHints"), "");
    if (fe_hints[0] != '\0') {
        kb->explorer_show_hints = (strcasecmp(fe_hints, "true") == 0 || strcmp(fe_hints, "1") == 0);
        migrated_any = true;
    }

    /* Optional Qt view prefs migration */
    if (out_prefs != NULL) {
        const char *sidebar = mzt_json_str(mzt_json_get(settings, "rightSidebar.view"), "");
        if (*sidebar) {
            mzt_json *view = mzt_json_parse(sidebar, strlen(sidebar));
            const char *mode = mzt_json_str(mzt_json_get(view, "trackInfoOverflowMode"), "");
            if (strcmp(mode, "scroll") == 0 || strcmp(mode, "truncate") == 0) {
                out_prefs->has_ti_overflow_scroll = true;
                out_prefs->ti_overflow_scroll = strcmp(mode, "scroll") == 0;
                migrated_any = true;
            }
            mzt_json_free(view);
        }
        const char *as_str = mzt_json_str(mzt_json_get(settings, "artistSidebar.view"), "");
        if (as_str[0] != '\0') {
            mzt_json *asj = mzt_json_parse(as_str, strlen(as_str));
            if (asj != NULL && asj->type == MZT_JSON_OBJECT) {
                const char *gb = mzt_json_str(mzt_json_get(asj, "groupBy"), "");
                if (gb[0] != '\0') {
                    out_prefs->has_artists_group_by = true;
                    kb_copy(out_prefs->artists_group_by, sizeof(out_prefs->artists_group_by), gb);
                    migrated_any = true;
                }
                const mzt_json *sc_j = mzt_json_get(asj, "showAlbumCount");
                if (sc_j != NULL && sc_j->type == MZT_JSON_BOOL) {
                    out_prefs->has_artists_show_counts = true;
                    out_prefs->artists_show_counts = sc_j->u.b;
                    migrated_any = true;
                }
                const mzt_json *rh_j = mzt_json_get(asj, "rowHeight");
                if (rh_j != NULL && rh_j->type == MZT_JSON_NUMBER) {
                    out_prefs->has_artists_row_height = true;
                    out_prefs->artists_row_height = (int)rh_j->u.num;
                    migrated_any = true;
                }
            }
            mzt_json_free(asj);
        }

        const char *ag_str = mzt_json_str(mzt_json_get(settings, "albumGrid.view"), "");
        if (ag_str[0] != '\0') {
            mzt_json *agj = mzt_json_parse(ag_str, strlen(ag_str));
            if (agj != NULL && agj->type == MZT_JSON_OBJECT) {
                const char *sf = mzt_json_str(mzt_json_get(agj, "sortField"), "");
                if (sf[0] != '\0') {
                    out_prefs->has_albums_sort = true;
                    if (strcasecmp(sf, "trackCount") == 0) kb_copy(out_prefs->albums_sort, sizeof(out_prefs->albums_sort), "track_count");
                    else if (strcasecmp(sf, "dateAdded") == 0) kb_copy(out_prefs->albums_sort, sizeof(out_prefs->albums_sort), "added");
                    else kb_copy(out_prefs->albums_sort, sizeof(out_prefs->albums_sort), sf);
                    migrated_any = true;
                }
                const mzt_json *sd_j = mzt_json_get(agj, "sortDescending");
                if (sd_j != NULL && sd_j->type == MZT_JSON_BOOL) {
                    out_prefs->has_albums_sort_desc = true;
                    out_prefs->albums_sort_desc = sd_j->u.b;
                    migrated_any = true;
                }
                const mzt_json *rg_j = mzt_json_get(agj, "sortReverseGroups");
                if (rg_j != NULL && rg_j->type == MZT_JSON_BOOL) {
                    out_prefs->has_albums_reverse_groups = true;
                    out_prefs->albums_reverse_groups = rg_j->u.b;
                    migrated_any = true;
                }
                const char *ta = mzt_json_str(mzt_json_get(agj, "textAlignment"), "");
                if (ta[0] != '\0') {
                    out_prefs->has_albums_text_align = true;
                    kb_copy(out_prefs->albums_text_align, sizeof(out_prefs->albums_text_align), ta);
                    migrated_any = true;
                }
                const mzt_json *az_j = mzt_json_get(agj, "artSize");
                if (az_j != NULL && az_j->type == MZT_JSON_NUMBER) {
                    out_prefs->has_albums_art_size = true;
                    out_prefs->albums_art_size = (int)az_j->u.num;
                    migrated_any = true;
                }
            }
            mzt_json_free(agj);
        }

        const char *fe_start = mzt_json_str(mzt_json_get(settings, "fileExplorer.startDirectory"), "");
        if (fe_start[0] != '\0') {
            out_prefs->has_files_start_dir = true;
            kb_copy(out_prefs->files_start_dir, sizeof(out_prefs->files_start_dir), fe_start);
            migrated_any = true;
        }
        const char *fe_sort = mzt_json_str(mzt_json_get(settings, "fileExplorer.sortField"), "");
        if (fe_sort[0] != '\0') {
            out_prefs->has_files_sort_field = true;
            kb_copy(out_prefs->files_sort_field, sizeof(out_prefs->files_sort_field), fe_sort);
            migrated_any = true;
        }
        const char *fe_sdesc = mzt_json_str(mzt_json_get(settings, "fileExplorer.sortDescending"), "");
        if (fe_sdesc[0] != '\0') {
            out_prefs->has_files_sort_desc = true;
            out_prefs->files_sort_desc = (strcasecmp(fe_sdesc, "true") == 0 || strcmp(fe_sdesc, "1") == 0);
            migrated_any = true;
        }
        const char *fe_srg = mzt_json_str(mzt_json_get(settings, "fileExplorer.sortReverseGroups"), "");
        if (fe_srg[0] != '\0') {
            out_prefs->has_files_sort_reverse_groups = true;
            out_prefs->files_sort_reverse_groups = (strcasecmp(fe_srg, "true") == 0 || strcmp(fe_srg, "1") == 0);
            migrated_any = true;
        }
        const char *pb_str = mzt_json_str(mzt_json_get(settings, "playerBar.view"), "");
        if (pb_str[0] != '\0') {
            mzt_json *pbj = mzt_json_parse(pb_str, strlen(pb_str));
            const mzt_json *cm = pbj != NULL ? mzt_json_get(pbj, "compactMenu") : NULL;
            if (cm != NULL && cm->type == MZT_JSON_BOOL) {
                out_prefs->has_compact_menu = true;
                out_prefs->compact_menu = cm->u.b;
                migrated_any = true;
            }
            mzt_json_free(pbj);
        }
        const char *tab_str = mzt_json_str(mzt_json_get(settings, "ui.showTabBar"), "");
        if (tab_str[0] != '\0') {
            out_prefs->has_show_tab_bar = true;
            out_prefs->show_tab_bar = (strcasecmp(tab_str, "true") == 0 || strcmp(tab_str, "1") == 0);
            migrated_any = true;
        }
        const char *ap_str = mzt_json_str(mzt_json_get(settings, "queue.autoplay"), "");
        if (ap_str[0] != '\0') {
            out_prefs->has_autoplay = true;
            out_prefs->autoplay = (strcmp(ap_str, "1") == 0 || strcasecmp(ap_str, "true") == 0);
            migrated_any = true;
        }
    }

    mzt_json_free(root);
    return migrated_any;
}
