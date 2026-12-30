/* The panel an empty library shows: what to do next, and the buttons that do it. */
#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static SDL_EnumerationResult SDLCALL welcome_first_entry(void *found, const char *dir, const char *name) {
    (void)dir;
    if (name[0] == '.') return SDL_ENUM_CONTINUE;
    *(bool *)found = true;
    return SDL_ENUM_SUCCESS;
}

/* The desktop's own Music folder, when it exists and holds something. An unset
 * folder resolves to the home directory, which is never a library to suggest. */
static void welcome_find_music(mzt_welcome *w) {
    w->music_checked = true;
    const char *music = SDL_GetUserFolder(SDL_FOLDER_MUSIC);
    const char *home = SDL_GetUserFolder(SDL_FOLDER_HOME);
    size_t len = music ? strlen(music) : 0U;
    while (len > 1U && music[len - 1U] == '/') --len;
    if (len < 2U || len >= sizeof(w->music_dir)) return;
    size_t home_len = home ? strlen(home) : 0U;
    while (home_len > 1U && home[home_len - 1U] == '/') --home_len;
    if (len == home_len && !strncmp(music, home, len)) return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%.*s", (int)len, music);
    bool found = false;
    if (!SDL_EnumerateDirectory(path, welcome_first_entry, &found) || !found) return;
    memcpy(w->music_dir, path, len + 1U);
    bool inside_home = home_len > 1U && !strncmp(path, home, home_len) && path[home_len] == '/';
    snprintf(w->music_label, sizeof(w->music_label), "Use %s%s", inside_home ? "~" : "",
             path + (inside_home ? home_len : 0U));
}

bool mzt_welcome_wanted(const mzt_ui *ui, const mzt_ipc_state *st) {
    return ui->view == MZT_VIEW_LIBRARY && ui->link_notice == NULL && st != NULL &&
           st->conn == MZT_CONN_CONNECTED && st->hello_done && st->last_error[0] == '\0' &&
           st->lib_artists_loaded && st->lib_albums_loaded && st->lib_tracks_loaded &&
           st->lib_artist_total == 0 && st->lib_album_total == 0 && st->lib_track_total == 0 &&
           st->lib_album_count == 0U && st->lib_track_count == 0U &&
           ui->live_lib_facet_sent[0] == '\0' && ui->live_lib_album_sent[0] == '\0' &&
           mzt_str_or_empty(ui->live_lib_artist_filter_sent)[0] == '\0' &&
           mzt_str_or_empty(ui->live_lib_album_filter_sent)[0] == '\0' &&
           mzt_str_or_empty(ui->live_lib_track_filter_sent)[0] == '\0';
}

void mzt_welcome_sync(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_welcome *w = &ui->welcome;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_welcome_wanted(ui, st)) return;
    if (!w->music_checked) welcome_find_music(w);
    bool ask_roots = false;
    if (w->connection != st->connection_generation) {
        w->connection = st->connection_generation;
        w->searched = w->searching = false;
        w->scans = st->scan_starts;
        ask_roots = true;
    }
    /* A small folder can be scanned between two frames, so count requests too. */
    if (st->scan_running || w->scans != st->scan_starts) {
        w->scans = st->scan_starts;
        w->searching = true;
    }
    if (w->searching && !st->scan_running && !st->lib_artists_loading && !st->lib_albums_loading &&
        !st->lib_tracks_loading && ui->live_seen_lib_rev == st->library_push_rev) {
        w->searching = false;
        w->searched = ask_roots = true;
    }
    if (ask_roots) (void)mzt_ipc_library_roots_list(ipc);
}

static void welcome_button(mzt_welcome *w, mzt_welcome_action action, const char *label) {
    mzt_welcome_button *b = &w->buttons[w->button_count++];
    *b = (mzt_welcome_button){.action = action, .label = label};
}

static void welcome_content(mzt_ui *ui, const mzt_ipc_state *st, const char **title, const char **text) {
    mzt_welcome *w = &ui->welcome;
    w->button_count = 0;
    if (st->scan_running || w->searching) {
        *title = "Reading your music";
        *text = st->scan_running && st->scan_text[0] ? st->scan_text : "Songs appear here as they are found.";
        return;
    }
    size_t roots = st->lib_roots_loaded ? st->lib_root_count : 0U;
    if (roots > 0U || w->searched) {
        *title = "No songs found";
        *text = roots == 1U ? mzt_arena_printf(ui, "There is no playable music in %s.", st->lib_roots[0].path)
              : roots ? mzt_arena_printf(ui, "There is no playable music in your %zu library folders.", roots)
                      : "There is no playable music in that folder.";
        welcome_button(w, MZT_WELCOME_CHOOSE, "Choose another folder...");
        if (roots) {
            welcome_button(w, MZT_WELCOME_RESCAN, "Scan again");
            welcome_button(w, MZT_WELCOME_SOURCES, "Library folders...");
        } else {
            welcome_button(w, MZT_WELCOME_FILES, "Play from Files");
        }
        return;
    }
    *title = "Add your music";
    *text = "Choose the folder with your songs. They stay in place.";
    if (w->music_dir[0]) welcome_button(w, MZT_WELCOME_MUSIC_DIR, w->music_label);
    welcome_button(w, MZT_WELCOME_CHOOSE, w->music_dir[0] ? "Choose another folder..." : "Choose folder...");
    welcome_button(w, MZT_WELCOME_FILES, "Play from Files");
}

void mzt_welcome_emit(mzt_ui *ui, const mzt_ipc_state *st, const gishur_box *area, bool allow_hover) {
    mzt_welcome *w = &ui->welcome;
    const mzt_theme *th = ui->theme;
    const char *title = "", *text = "";
    welcome_content(ui, st, &title, &text);
    if (w->focus >= w->button_count) w->focus = 0;
    snprintf(w->title, sizeof(w->title), "%s", title);
    snprintf(w->text, sizeof(w->text), "%s", text);
    w->box = *area;
    w->visible = true;
    uint16_t clip = mzt_push_clip(ui, area);
    mzt_emit_fill(ui, ID_CENTER_PANE, area, 0.0f, th->surface_content, clip);

    float width = fminf(area->width - 32.0f, 420.0f);
    if (width < 80.0f) return;
    const float button_h = 32.0f, gap = 8.0f;
    float content = 28.0f + 8.0f + 36.0f + 20.0f + (float)w->button_count * (button_h + gap);
    float x = floorf(area->x + (area->width - width) * 0.5f);
    float y = floorf(area->y + fmaxf(12.0f, (area->height - content) * 0.42f));
    gishur_box line = {x, y, width, 28.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_CENTER_PANE, &line, title, STYLE_TITLE, th->text_primary, true, false, clip);

    size_t len = strlen(text), first = len, second = len;
    line = (gishur_box){x, y + 36.0f, width, 18.0f, gishur_attach_idx_invalid(), 0U};
    if (mzt_wrap_two_lines(ui, text, len, width, STYLE_BODY, &first, &second) && second < len) {
        mzt_emit_text(ui, ID_CENTER_PANE, &line, mzt_arena_printf(ui, "%.*s", (int)first, text),
                      STYLE_BODY, th->text_secondary, true, false, clip);
        line.y += 18.0f;
        text += second;
    }
    mzt_emit_text(ui, ID_CENTER_PANE, &line, mzt_arena_ellipsize(ui, text, width, STYLE_BODY),
                  STYLE_BODY, th->text_secondary, true, false, clip);
    y += 36.0f + 36.0f + 20.0f;

    if (st->scan_running && st->scan_progress > 0.0) {
        float done = (float)fmin(st->scan_progress, 1.0) * width;
        mzt_emit_fill_xywh(ui, ID_CENTER_PANE, x, y, width, 6.0f, 3.0f, th->btn_normal, clip);
        mzt_emit_fill_xywh(ui, ID_CENTER_PANE, x, y, done, 6.0f, 3.0f, th->accent, clip);
    }
    for (int i = 0; i < w->button_count; ++i, y += button_h + gap) {
        mzt_welcome_button *b = &w->buttons[i];
        b->box = (gishur_box){x, y, width, button_h, gishur_attach_idx_invalid(), 0U};
        bool hover = mzt_hover_hit(ui, &b->box, allow_hover);
        mzt_emit_kv_button(ui, ID_CENTER_PANE, &b->box, mzt_arena_ellipsize(ui, b->label, width - 24.0f, STYLE_SMALL_BOLD),
                           i == 0, false, hover, clip);
        if (i == w->focus && !ui->player_focus) {
            gishur_box ring = {b->box.x - 3.0f, b->box.y - 3.0f, b->box.width + 6.0f, b->box.height + 6.0f,
                               gishur_attach_idx_invalid(), 0U};
            mzt_emit_border(ui, ID_CENTER_PANE, &ring, 8.0f, 2.0f, th->accent, clip);
        }
    }
}

static void welcome_run(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, mzt_welcome_action action) {
    switch (action) {
    case MZT_WELCOME_MUSIC_DIR:
        if (!mzt_ipc_library_scan_start_root(ipc, ui->welcome.music_dir, 0, false))
            mzt_ui_set_notice(ui, "Could not request the library scan.");
        break;
    case MZT_WELCOME_CHOOSE:
        mzt_ui_execute_menu_action(ui, MZT_ACT_LIB_OPEN_DIR, ipc, win);
        break;
    case MZT_WELCOME_RESCAN:
        if (!mzt_ipc_library_scan_start_root(ipc, NULL, 0, false))
            mzt_ui_set_notice(ui, "Could not request the library scan.");
        break;
    case MZT_WELCOME_SOURCES:
        mzt_ui_execute_menu_action(ui, MZT_ACT_LIB_SOURCE_DIRS, ipc, win);
        break;
    case MZT_WELCOME_FILES:
        mzt_ui_set_view(ui, MZT_VIEW_FILES);
        break;
    }
}

bool mzt_welcome_click(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, float x, float y) {
    mzt_welcome *w = &ui->welcome;
    if (!w->visible || ui->view != MZT_VIEW_LIBRARY || !mzt_point_in_box(x, y, &w->box)) return false;
    for (int i = 0; i < w->button_count; ++i) {
        if (!mzt_point_in_box(x, y, &w->buttons[i].box)) continue;
        w->focus = i;
        welcome_run(ui, ipc, win, w->buttons[i].action);
        break;
    }
    return true;
}

bool mzt_welcome_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, SDL_Keycode key, SDL_Keymod mods, bool repeat) {
    mzt_welcome *w = &ui->welcome;
    if (!w->visible || ui->view != MZT_VIEW_LIBRARY || w->button_count == 0) return false;
    bool back = key == SDLK_UP || (key == SDLK_TAB && mods == SDL_KMOD_SHIFT);
    bool on = key == SDLK_DOWN || (key == SDLK_TAB && mods == SDL_KMOD_NONE);
    if (key != SDLK_TAB && mods != SDL_KMOD_NONE) return false;
    if (back || on) {
        int next = w->focus + (on ? 1 : -1);
        bool inside = next >= 0 && next < w->button_count;
        if (inside) w->focus = next;
        /* Tab leaves the panel at either end. Arrows stay in it. */
        return inside || key != SDLK_TAB;
    }
    /* Space keeps pausing a song that was started from Files. */
    bool press = key == SDLK_RETURN || key == SDLK_KP_ENTER ||
                 (key == SDLK_SPACE && !mzt_ipc_has_active_track(mzt_ipc_get_state(ipc)));
    if (!press) return false;
    if (!repeat) welcome_run(ui, ipc, win, w->buttons[w->focus].action);
    return true;
}
