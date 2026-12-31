#include "ui_access_actions.h"
#include "ui_access.h"
#include "ui_internal.h"
#include "ui_files.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static const ush_access_node *by_id(const ush_access_tree *tree, const char *id) {
    if (!id) return NULL;
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].id, id)) return &tree->nodes[i];
    return NULL;
}

static bool contains(const ush_access_node *node, double x, double y) {
    return x >= node->x && y >= node->y && x - node->x < node->width && y - node->y < node->height;
}

/* Nodes follow paint order. Walk from the frontmost leaf toward the window
 * for points, and only through the leaf's own ancestors for scrolling. */
static const ush_access_node *at_point(const ush_access_tree *tree, double x, double y) {
    for (size_t i = tree->count; i > 0; --i)
        if (contains(&tree->nodes[i - 1], x, y)) return &tree->nodes[i - 1];
    return NULL;
}

static bool enabled(const ush_access_node *node) {
    return node && (node->flags & (USH_ACCESS_ENABLED | USH_ACCESS_PROTECTED)) == USH_ACCESS_ENABLED;
}

static bool inside(const ush_access_tree *tree, const ush_access_node *node, const ush_access_node *owner) {
    for (; node; node = by_id(tree, node->parent_id))
        if (node == owner) return true;
    return false;
}

static void key_pair(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, ipc, win);
    event.type = SDL_EVENT_KEY_UP;
    event.key.down = false;
    (void)mzt_ui_handle_event(ui, &event, ipc, win);
}

static const char *send_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, const char *key, bool protected) {
    static const struct { const char *name; SDL_Keycode key; } keys[] = {
        {"Escape", SDLK_ESCAPE}, {"Backspace", SDLK_BACKSPACE}, {"Tab", SDLK_TAB},
        {"Enter", SDLK_RETURN}, {"Space", SDLK_SPACE}, {"Delete", SDLK_DELETE},
        {"Left", SDLK_LEFT}, {"Right", SDLK_RIGHT}, {"Up", SDLK_UP}, {"Down", SDLK_DOWN},
        {"Home", SDLK_HOME}, {"End", SDLK_END}, {"a", SDLK_A}, {"c", SDLK_C},
        {"x", SDLK_X}, {"v", SDLK_V}, {"Menu", SDLK_APPLICATION}, {"F10", SDLK_F10},
        {"PageUp", SDLK_PAGEUP}, {"PageDown", SDLK_PAGEDOWN}
    };
    if (!key) return "missing";
    SDL_Keymod mod = SDL_KMOD_NONE;
    for (;;) {
        if (!strncmp(key, "Shift+", 6)) { mod |= SDL_KMOD_SHIFT; key += 6; }
        else if (!strncmp(key, "Control+", 8)) { mod |= SDL_KMOD_CTRL; key += 8; }
        else break;
    }
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        if (strcmp(key, keys[i].name)) continue;
        if (protected && keys[i].key != SDLK_ESCAPE && keys[i].key != SDLK_TAB) return "inactive";
        key_pair(ui, ipc, win, keys[i].key, mod);
        return NULL;
    }
    return "bad-argument";
}

static void button(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, float x, float y,
                   Uint8 which, bool down, Uint8 clicks) {
    SDL_Event event = {.button = {.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP,
        .button = which, .down = down, .clicks = clicks, .x = x, .y = y}};
    (void)mzt_ui_handle_event(ui, &event, ipc, win);
}

static void click(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, float x, float y, Uint8 which, Uint8 clicks) {
    button(ui, ipc, win, x, y, which, true, clicks);
    button(ui, ipc, win, x, y, which, false, clicks);
}

static const char *pointer(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, const ush_access_request *r,
                           float x, float y) {
    const char *action = r->action ? r->action : "click";
    Uint8 which = r->secondary ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
    if (!strcmp(action, "click")) {
        if (r->clicks < 0 || r->clicks > 3) return "bad-argument";
        uint64_t owner = mzt_sync_overlays(ui, win);
        for (Uint8 i = 1; i <= (r->clicks ? r->clicks : 1); ++i) {
            click(ui, ipc, win, x, y, which, i);
            /* A new dialog must be drawn before receiving another press. */
            if (owner != mzt_sync_overlays(ui, win)) break;
        }
    } else if (!strcmp(action, "secondary") || !strcmp(action, "long-press")) {
        click(ui, ipc, win, x, y, SDL_BUTTON_RIGHT, 1);
    } else if (!strcmp(action, "down") || !strcmp(action, "up")) {
        button(ui, ipc, win, x, y, which, !strcmp(action, "down"), 1);
    } else if (!strcmp(action, "move")) {
        SDL_Event event = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = x, .y = y}};
        (void)mzt_ui_handle_event(ui, &event, ipc, win);
    } else if (!strcmp(action, "drag")) {
        if (r->moves < 1 || r->moves > 200 || !isfinite(r->dx) || !isfinite(r->dy) ||
            fabs(r->dx) > INT_MAX || fabs(r->dy) > INT_MAX) return "bad-argument";
        button(ui, ipc, win, x, y, which, true, 1);
        SDL_Event event = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .state = SDL_BUTTON_MASK(which)}};
        for (int i = 1; i <= r->moves; ++i) {
            event.motion.x = x + (float)(r->dx * i / r->moves);
            event.motion.y = y + (float)(r->dy * i / r->moves);
            (void)mzt_ui_handle_event(ui, &event, ipc, win);
        }
        if (r->lose_focus) {
            SDL_Event lost = {.type = SDL_EVENT_WINDOW_FOCUS_LOST};
            mzt_ui_cancel_interaction(ui, win);
            (void)mzt_ui_handle_event(ui, &lost, ipc, win);
        }
        button(ui, ipc, win, event.motion.x, event.motion.y, which, false, 1);
    } else return "bad-argument";
    return NULL;
}

static p6_text_input *editor(mzt_ui *ui, const char *id, int *filter) {
    *filter = -1;
    if (!strcmp(id, "search/query") && ui->view == MZT_VIEW_SEARCH) return &ui->search_input;
    if (!strcmp(id, "extensions/query") && ui->view == MZT_VIEW_EXTENSIONS) return &ui->ext_search_input;
    if (!strcmp(id, "frame/find") && ui->psb_open) return &ui->psb_input;
    if (!strcmp(id, "modal/prompt") && ui->active_modal == MZT_MODAL_TEXT_PROMPT) return &ui->modal_text_input;
    if (!strcmp(id, "modal/playlist-search") && ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST) return &ui->add_pl_search_input;
    if (ui->view == MZT_VIEW_LIBRARY) {
        if (!strcmp(id, "library/artist-filter")) { *filter = 0; return &ui->filter_artists_input; }
        if (!strcmp(id, "library/album-filter")) { *filter = 1; return &ui->filter_albums_input; }
        if (!strcmp(id, "library/track-filter")) { *filter = 2; return &ui->filter_tracks_input; }
    }
    if (ui->active_sheet == MZT_SHEET_AUTH && ui->ext_mgr_prefs_open &&
        ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
        char name[96];
        snprintf(name, sizeof(name), "extensions-manager/control[%d,%d,%d]",
                 (int)MZT_MGR_HIT_PREF_TEXT, ui->ext_mgr_selected, ui->ext_mgr_prefs_focus_field);
        if (!strcmp(id, name)) return &ui->ext_prefs_input;
    }
    if (ui->dlg.active != MZT_DLG_NONE) {
        for (int i = 0; i < 3; ++i) {
            char name[64];
            snprintf(name, sizeof(name), "dialog/entry[%d,%d]", (int)ui->dlg.active, i);
            if (!strcmp(id, name)) return &ui->dlg.inputs[i];
        }
    }
    return NULL;
}

static bool password_focused(const mzt_ui *ui) {
    return (ui->active_sheet == MZT_SHEET_AUTH && ui->auth_password.focused) || mzt_dialogs_has_password_focus(ui);
}

static bool focus_entry(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, const char *id, bool set_focus) {
    if (!strcmp(id, "settings/find") && mzt_settings_hosted(ui)) {
        if (set_focus) (void)mzt_settings_activate(ui, MZT_SETTINGS_FIND, ipc, win);
        return ui->hub.searching;
    }
    if (!strcmp(id, "files/path") || !strcmp(id, "files/filter"))
        return mzt_files_focus_text(ui, win, !strcmp(id, "files/path"), set_focus);
    if (!strcmp(id, "history/threshold-percent") || !strcmp(id, "history/threshold-seconds")) {
        mzt_scrob_thresh_field field = !strcmp(id, "history/threshold-percent")
            ? MZT_THRESH_PERCENT : MZT_THRESH_SECONDS;
        mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
        if (pane == NULL || mzt_ui_active_history_subtab(ui) != 1) return false;
        if (set_focus && (pane->thresh_field != field || !pane->thresh_input.focused)) {
            (void)mzt_ui_begin_scrob_threshold_edit(ui, ipc, win, field);
        }
        return pane->thresh_field == field && pane->thresh_input.focused;
    }
    if (ui->active_sheet == MZT_SHEET_AUTH && ui->ext_mgr_prefs_open) {
        int kind = -1, ext_idx = -1, field_idx = -1;
        char extra = '\0';
        if (sscanf(id, "extensions-manager/control[%d,%d,%d]%c", &kind, &ext_idx, &field_idx, &extra) == 3 &&
            kind == (int)MZT_MGR_HIT_PREF_TEXT && ext_idx == ui->ext_mgr_selected &&
            field_idx >= 0 && field_idx < ui->ext_mgr_prefs_field_count) {
            if (set_focus && (ui->ext_mgr_prefs_focus_field != field_idx || !ui->ext_prefs_input.focused)) {
                (void)mzt_ext_mgr_prefs_focus_field(ui, ipc, win, field_idx);
            }
            return ui->ext_mgr_prefs_focus_field == field_idx && ui->ext_prefs_input.focused;
        }
    }
    int filter;
    p6_text_input *input = editor(ui, id, &filter);
    if (!input) return false;
    if (set_focus && mzt_active_text_input(ui, NULL, NULL) != input) {
        ui->player_focus = 0;
        mzt_blur_all_text_inputs(ui);
        if (filter >= 0) ui->lib_active_filter_panel = ui->lib_last_panel = filter;
        p6_text_input_set_focused(input, true, (uint64_t)mzt_now_ms());
        mzt_sync_text_input_mode(ui, win);
    }
    return mzt_active_text_input(ui, NULL, NULL) == input;
}

static const char *semantic(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, const ush_access_node *node,
                            const ush_access_node *hit, bool activate, float x, float y) {
    if (node->actions & USH_ACCESS_TEXT)
        return focus_entry(ui, ipc, win, node->id, true) ? NULL : "inactive";
    uint64_t player = mzt_access_player_id(node->id);
    if (player) {
        gishur_box box;
        if (mzt_has_any_overlay(ui) || !mzt_player_control_box(ui, mzt_ipc_get_state(ipc), player, &box))
            return "inactive";
        mzt_blur_all_text_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        ui->player_focus = player;
        ush_focus_modality_on_key(&ui->marquees.focus);
        if (activate) key_pair(ui, ipc, win, SDLK_RETURN, SDL_KMOD_NONE);
        return NULL;
    }
    if (!strncmp(node->id, "frame/tab[", 10)) {
        if (!activate || mzt_has_any_overlay(ui)) return "inactive";
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            char name[64];
            snprintf(name, sizeof(name), "frame/tab[%s]", mzt_view_name((mzt_view)i));
            if (strcmp(node->id, name)) continue;
            mzt_ui_activate_tab(ui, mzt_ipc_get_state(ipc), win, (mzt_view)i);
            return NULL;
        }
        return "inactive";
    }
    if (ui->view <= MZT_VIEW_FILES && strstr(node->id, "/row[") && !mzt_has_any_overlay(ui)) {
        int row = mzt_access_table_row(ui, node->id);
        return row >= 0 && mzt_ui_target_row(ui, ipc, win, row, activate) ? NULL : "inactive";
    }
    /* Pointer-owned controls keep their own validation and confirmation paths.
     * A covered midpoint must never redirect a semantic action to another control. */
    if (hit != node) return "inactive";
    /* One click selects these rows, and a second one opens or plays them. */
    bool double_click = activate && (strstr(node->id, "/queue-row[") || strstr(node->id, "/drawer-row[") ||
                                     strstr(node->id, "files/tile[") || strstr(node->id, "files/file[") ||
                                     strstr(node->id, "files/column-file["));
    if (activate && ui->view == MZT_VIEW_EXTENSIONS && !strcmp(node->role, "row") &&
        !strncmp(node->id, "extensions/item-", 16)) {
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        const mzt_ext_hit *row = mzt_ext_hit_at(ui, x, y);
        if (!row || !st || ui->ext_item_keys_rev != st->ext_items_rev) return "inactive";
        double_click = mzt_catalogue_saved_row(st, (size_t)row->index);
    }
    click(ui, ipc, win, x, y, SDL_BUTTON_LEFT, double_click ? 2 : 1);
    return NULL;
}

bool mzt_access_pressable(const mzt_ui *ui, const ush_access_tree *tree, const ush_access_node *node) {
    if (!enabled(node) || (!(node->actions & USH_ACCESS_ACTIVATE) &&
                           !((node->actions & USH_ACCESS_FOCUS) && !strcmp(node->role, "slider")))) return false;
    const double x = node->x + node->width / 2.0, y = node->y + node->height / 2.0;
    if (x >= tree->width || y >= tree->height) return false;
    for (size_t i = tree->count; i > 0; --i) {
        if (!(tree->nodes[i - 1].flags & USH_ACCESS_MODAL)) continue;
        if (!inside(tree, node, &tree->nodes[i - 1])) return false;
        break;
    }
    return at_point(tree, x, y) == node || (node->actions & USH_ACCESS_TEXT) ||
           mzt_access_player_id(node->id) || !strncmp(node->id, "frame/tab[", 10) ||
           (ui->view <= MZT_VIEW_FILES && mzt_access_table_row(ui, node->id) >= 0);
}

const char *mzt_access_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                              const ush_access_tree *tree, const ush_access_request *r) {
    if (!ui || !ipc || !tree || !tree->nodes || !tree->count) return "unavailable";
    if (!r || !r->op) return "malformed";
    if (r->revision != tree->revision || (tree->screen && strcmp(tree->screen, mzt_view_name(ui->view))))
        return "unavailable";

    const ush_access_node *modal = NULL, *focused = NULL;
    for (size_t i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].flags & USH_ACCESS_MODAL) modal = &tree->nodes[i];
        if (tree->nodes[i].flags & USH_ACCESS_FOCUSED) focused = &tree->nodes[i];
    }
    if ((modal != NULL) != mzt_has_any_overlay(ui)) return "unavailable";
    const ush_access_node *node = by_id(tree, r->node);
    if (r->node && !node) return "unknown-node";
    if (node && (!enabled(node) || (modal && !inside(tree, node, modal)))) return "inactive";

    bool restricted = (focused && !enabled(focused)) || password_focused(ui);
    if (!strcmp(r->op, "act.key")) return send_key(ui, ipc, win, r->key, restricted);
    bool is_pointer = !strcmp(r->op, "act.pointer");
    bool is_text = !strcmp(r->op, "act.text");
    bool is_focus = !strcmp(r->op, "act.focus");
    bool is_scroll = !strcmp(r->op, "act.scroll");
    if (!is_pointer && !is_text && !is_focus && !is_scroll && strcmp(r->op, "act.activate")) return "unknown-op";
    if (is_pointer && r->action && !strcmp(r->action, "leave")) {
        SDL_Event leave = {.type = SDL_EVENT_WINDOW_MOUSE_LEAVE};
        (void)mzt_ui_handle_event(ui, &leave, ipc, win);
        return NULL;
    }
    if (is_text && !node) {
        if (!focused || restricted) return "inactive";
        node = focused;
    }
    if (!node && (is_focus || !r->has_point)) return "missing";
    if (node && (node->width <= 0 || node->height <= 0)) return "unplaced";
    double x = node ? node->x + node->width / 2.0 : r->x;
    double y = node ? node->y + node->height / 2.0 : r->y;
    if (!isfinite(x) || !isfinite(y)) return "bad-argument";
    if (x < 0 || y < 0 || x >= tree->width || y >= tree->height) return "inactive";
    const ush_access_node *hit = at_point(tree, x, y);
    if (!node) node = hit;
    if (!enabled(node) || (modal && !inside(tree, node, modal))) return "inactive";
    float mx = (float)x, my = (float)y;
    if (is_scroll) {
        if (r->dx != 0) return "unsupported";
        if (!isfinite(r->dy) || fabs(r->dy) > INT_MAX) return "bad-argument";
        while (node && !(node->actions & USH_ACCESS_SCROLL)) node = by_id(tree, node->parent_id);
        if (!enabled(node) || !inside(tree, hit, node)) return "inactive";
        if (r->dy == 0) return NULL;
        /* Feed exact pixel deltas to the same wheel owner. Precision requests
         * immediate motion, while wheel notches respect reduced motion. */
        float wheel = (float)(-r->dy / mzt_wheel_delta_px(1, !r->physical));
        return mzt_ui_handle_wheel(ui, mx, my, wheel, false, !r->physical, ipc) ? NULL : "inactive";
    }
    if (is_focus) {
        if (!(node->actions & USH_ACCESS_FOCUS)) return "inactive";
        return semantic(ui, ipc, win, node, hit, false, mx, my);
    }
    if ((is_pointer || r->physical) && (!enabled(hit) || (modal && !inside(tree, hit, modal)))) return "inactive";
    if (is_pointer) return pointer(ui, ipc, win, r, mx, my);
    if (is_text) {
        if (!r->text) return "missing";
        if (!(node->actions & USH_ACCESS_TEXT) || !(node->flags & USH_ACCESS_EDITABLE)) return "inactive";
        if (r->physical && r->node) {
            if (hit != node) return "inactive";
            click(ui, ipc, win, mx, my, SDL_BUTTON_LEFT, 1);
        }
        if (!focus_entry(ui, ipc, win, node->id, !r->physical && r->node) ||
            password_focused(ui)) return "inactive";
        if (!*r->text) return NULL;
        SDL_Event event = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = r->text}};
        return mzt_ui_handle_event(ui, &event, ipc, win) ? NULL : "inactive";
    }
    if (!(node->actions & USH_ACCESS_ACTIVATE)) return "inactive";
    if (r->physical) {
        click(ui, ipc, win, mx, my, SDL_BUTTON_LEFT, 1);
        return NULL;
    }
    return semantic(ui, ipc, win, node, hit, true, mx, my);
}
