/* Every command the desktop can run from the workspace, by name: the views, the
 * menu bar, the settings pages and what extensions add. The command finder lists
 * them, so a command added to a menu is found without another registration. */
#include "ui_internal.h"

#include <string.h>

/* The best place a word has in a text: at its start, at a word's start, inside a word. */
static int word_place(const char *text, const char *word) {
    int best = -1;
    for (const char *at = text; (at = SDL_strcasestr(at, word)) != NULL; ++at) {
        if (at == text) return 0;
        if (!SDL_isalnum((unsigned char)at[-1])) return 1;
        best = 2;
    }
    return best;
}

/* Better matches have lower ranks. Every word of the query has to match. */
static int command_rank(const mzt_command *c, const char *query) {
    int rank = 0;
    for (const char *q = query; *q;) {
        while (*q == ' ') ++q;
        size_t n = strcspn(q, " ");
        if (n == 0U) break;
        char word[64];
        if (n >= sizeof(word)) return -1;
        memcpy(word, q, n);
        word[n] = '\0';
        q += n;
        const int label = word_place(c->label, word);
        const int group = word_place(c->group, word);
        const int other = c->keywords ? word_place(c->keywords, word) : -1;
        if (label >= 0) rank += label;
        else if (group == 0 || group == 1) rank += 3;
        else if (other == 0 || other == 1) rank += 4;
        else return -1;
    }
    return rank * 2 + (c->enabled ? 0 : 1);
}

static void command_add(mzt_command_list *list, mzt_command c, const char *query) {
    c.rank = command_rank(&c, query);
    if (c.rank < 0) return;
    if (list->count == MZT_COMMAND_MAX) return;
    int at = list->count++;
    /* Equal ranks keep their menu order. */
    for (; at > 0 && list->rows[at - 1].rank > c.rank; --at) list->rows[at] = list->rows[at - 1];
    list->rows[at] = c;
}

/* The menu bar lists these four twice. The other entry is the one to find. */
static bool command_repeats(mzt_menu_action action) {
    return action == MZT_ACT_RADIO_GENRE_CURATION || action == MZT_ACT_SET_ARTWORK_CACHE ||
           action == MZT_ACT_SET_CHECKPOINTS || action == MZT_ACT_SET_LEGACY_ADOPTION;
}

void mzt_commands_find(mzt_ui *ui, const mzt_ipc_state *st, const char *query, mzt_command_list *list) {
    static const char *const nav[MZT_NAV_TAB_COUNT] = {
        [MZT_VIEW_QUEUE] = "open_queue", [MZT_VIEW_LIBRARY] = "open_library",
        [MZT_VIEW_PLAYLISTS] = "open_playlists", [MZT_VIEW_SEARCH] = "open_search",
        [MZT_VIEW_FILES] = "open_files", [MZT_VIEW_HISTORY] = "open_history",
        [MZT_VIEW_EXTENSIONS] = "open_extensions",
    };
    list->count = 0;
    while (*query == ' ') ++query;
    for (int v = 0; v < MZT_NAV_TAB_COUNT; ++v)
        command_add(list, (mzt_command){.kind = MZT_COMMAND_VIEW, .index = v, .group = "Go to", .enabled = true,
                    .label = mzt_view_label((mzt_view)v), .keywords = "show open view tab",
                    .keys = mzt_command_view_keys(ui, nav[v])}, query);
    for (int m = 0; m < 10; ++m) {
        const mzt_menu_def *menu = mzt_visible_menu_def(m, st);
        for (int i = 0; menu && i < menu->count; ++i) {
            const mzt_menu_entry *e = &menu->entries[i];
            /* A submenu opens beside its menu row, so its parent cannot run alone. */
            if (e->is_sep || e->has_submenu || !e->label || e->action_id == MZT_ACT_HELP_COMMANDS ||
                command_repeats(e->action_id)) continue;
            command_add(list, (mzt_command){.kind = MZT_COMMAND_MENU, .action = e->action_id,
                        .group = MZT_MENU_ITEMS[m], .label = e->label, .keys = mzt_command_menu_keys(ui, st, e),
                        .enabled = mzt_menu_action_enabled(ui, st, e->action_id),
                        .checked = e->is_check && mzt_menu_entry_checked(ui, e->action_id)}, query);
        }
    }
    for (int i = 0; i < MZT_SETTINGS_PAGES; ++i) {
        const char *words = NULL, *name = mzt_settings_page_name(i, &words);
        if (name) command_add(list, (mzt_command){.kind = MZT_COMMAND_SETTINGS, .index = i, .group = "Settings page",
                              .label = name, .keywords = words, .enabled = true}, query);
    }
    mzt_build_top_extension_items(ui, st);
    for (size_t i = 0; i < ui->top_extension_count; ++i)
        command_add(list, (mzt_command){.kind = MZT_COMMAND_EXTENSION, .index = (int)i, .group = "Extensions",
                    .label = ui->top_extension_items[i].label, .enabled = true}, query);
}

void mzt_command_run(mzt_ui *ui, const mzt_command *c, mzt_ipc *ipc, SDL_Window *win) {
    if (!c->enabled) return;
    switch (c->kind) {
    case MZT_COMMAND_VIEW:
        if ((int)ui->view == c->index) break;
        mzt_ui_set_view(ui, (mzt_view)c->index);
        mzt_sel_clear(ui);
        break;
    case MZT_COMMAND_MENU:
        (void)mzt_ui_execute_menu_action(ui, c->action, ipc, win);
        break;
    case MZT_COMMAND_SETTINGS:
        mzt_settings_open(ui, win);
        (void)mzt_settings_activate(ui, c->index, ipc, win);
        break;
    case MZT_COMMAND_EXTENSION:
        mzt_choose_top_extension(ui, ipc, win, (size_t)c->index);
        break;
    }
}
