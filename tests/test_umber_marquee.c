/* Link the desktop objects with --wrap=SDL_GetTicksNS,--wrap=ush_host_visible_clock_ns.
 * The fixture supplies elapsed visible time, including frames with no playback events. */
#include "ui_internal.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t time_ns;
Uint64 __wrap_SDL_GetTicksNS(void) { return time_ns; }
uint64_t __wrap_ush_host_visible_clock_ns(const ush_host *host) {
    (void)host;
    return time_ns;
}

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static umber_frame frame;

static void build(uint64_t ms) {
    time_ns = ms * 1000000;
    assert(mzt_ui_build_frame(ui, 1280, 800, state, renderer, &frame));
}

static gishur_box box(uint32_t id) {
    gishur_box result;
    assert(mzt_ui_find_node_box(ui, id, &result));
    return result;
}

static const umber_command *line(uint32_t id, int index) {
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->element == id && c->text && index-- == 0) return c;
    }
    return NULL;
}

static float copies(uint32_t id, const char *text) {
    const umber_command *a = line(id, 0), *b = line(id, 1);
    assert(a && b && !line(id, 2) && a->clip && a->clip == b->clip);
    assert(a->length == strlen(text) && b->length == a->length);
    assert(!memcmp(a->text, text, a->length) && !memcmp(b->text, text, b->length));
    assert(a->x < b->x);
    return a->x;
}

static void hover(float x, float y) {
    SDL_Event move = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = x, .y = y}};
    assert(mzt_ui_handle_event(ui, &move, ipc, NULL));
}

static void appearance(bool reduced) {
    mzt_ui_set_portal_appearance(ui, &(ush_portal_appearance){
        .initial_read_done = true, .has_reduced_motion = true, .reduced_motion = reduced
    });
}

static void preferences(void) {
    mzt_legacy_view_prefs prefs;
    const char *legacy = "{\"settings\":{\"rightSidebar.view\":\"{\\\"trackInfoOverflowMode\\\":\\\"truncate\\\"}\"}}";
    assert(mzt_keybinds_migrate_legacy_json(&ui->kb, legacy, &prefs));
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, true, NULL);
    assert(ui->layout.ti_overflow_scroll);
    assert(!strcmp(ui->base_layout_sha256, "750babf19b733e76932b49f188d998d936397f76e700348aac07224d853d057b"));
    mzt_ui_apply_legacy_view_prefs(ui, &prefs);
    assert(!ui->layout.ti_overflow_scroll);
    ui->layout.queue_row_height = 31;
    mzt_ui_persist_workspace_runtime(ui);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, true, NULL);
    prefs.ti_overflow_scroll = true;
    mzt_ui_apply_legacy_view_prefs(ui, &prefs);
    assert(!ui->layout.ti_overflow_scroll && ui->layout.queue_row_height == 31);
    mzt_ui_apply_preset(ui, MZT_PRESET_QUEUE_FOCUS, true);
    assert(ui->layout.ti_overflow_scroll);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
}

static void automatic(void) {
    const uint32_t title = ID_RS_INFO_ROW_BASE, file = title + 5;
    memset(state->current_title, 'W', 25);
    state->current_title[25] = 0;
    strcpy(state->current_path, "/music/a-long-directory-or-service-attribution/very-long-filename-of-a-classical-movement-456.flac");
    build(0);
    const gishur_box t = box(title), path = box(file);
    const float width = mzt_measure_text_w(ui, state->current_title, STYLE_BODY_BOLD);
    assert(width > t.width && copies(title, state->current_title) == t.x);
    assert(line(title, 1)->x - t.x == width + 24);
    const int32_t *clip = &frame.clips[(line(title, 0)->clip - 1) * 4];
    assert(clip[0] == t.x && clip[2] == t.width);
    assert(copies(file, state->current_path) == path.x);
    assert(!mzt_ui_is_animating(ui) && mzt_marquee_wait_ms(ui, 5000) == 3000);
    time_ns = 2999000000;
    assert(!mzt_ui_tick(ui, 2999) && mzt_marquee_wait_ms(ui, 250) == 1);
    time_ns = 3000000000;
    assert(mzt_ui_tick(ui, 3000));
    build(3500);
    assert(mzt_ui_is_animating(ui));
    assert(fabsf(copies(title, state->current_title) - t.x + 17) <= 1);
    assert(copies(file, state->current_path) < path.x);
    assert(ui->rs_info_link_boxes[5].x == path.x && ui->rs_info_link_boxes[5].width == path.width);
    assert(!line(ID_PB_TITLE, 1));
    assert(mzt_renderer_draw(renderer, &frame, false, true));
    build(3500);
    assert(fabsf(copies(title, state->current_title) - t.x + 17) <= 1);
    build(7000);
    assert(copies(title, state->current_title) < t.x - 120);
    strcpy(state->current_occurrence_id, "replacement");
    build(7000);
    assert(copies(title, state->current_title) == t.x && copies(file, state->current_path) == path.x);
    build(11000);
    assert(copies(title, state->current_title) < t.x);
    memset(state->current_title, '1', 60);
    state->current_title[60] = 0;
    build(11000);
    float first = mzt_measure_text_w(ui, state->current_title, STYLE_BODY_BOLD);
    build(15000);
    assert(copies(title, state->current_title) < t.x);
    state->current_title[0] = '2';
    assert(first == mzt_measure_text_w(ui, state->current_title, STYLE_BODY_BOLD));
    build(15000);
    assert(copies(title, state->current_title) == t.x && copies(file, state->current_path) < path.x);
    appearance(true);
    build(15500);
    assert(!line(title, 1) && !line(file, 1) && !mzt_ui_is_animating(ui) && !ui->marquees.deadline_ns);
    assert(strstr(line(file, 0)->text, "456.flac"));
    appearance(false);
    build(16000);
    assert(copies(title, state->current_title) == t.x && mzt_marquee_wait_ms(ui, 5000) == 3000);
    ui->layout.ti_overflow_scroll = false;
    hover(path.x + 3, path.y + 4);
    ui->hover_deadline_ms = mzt_now_ms() - 1;
    build(20000);
    assert(ui->hover_visible && ui->hover_text && !strcmp(ui->hover_text, state->current_path));
    assert(!line(file, 1) && !line(title, 1) && !ui->marquees.deadline_ns);
    strcpy(state->current_path, "muzaiten-ext:fixture/locator");
    build(21000);
    assert(!strcmp(line(file, 0)->text, "Extension stream") && !ui->rs_info_link_valid[5]);
    state->active_details.loaded = true;
    strcpy(state->active_details.source_attribution, "  Fixture service  ");
    strcpy(state->current_artist, "   ");
    build(21500);
    assert(!strcmp(line(file, 0)->text, "Fixture service") && !line(title + 1, 0));
    assert(box(file).y < path.y);
    state->active_details.loaded = false;
}

static void boundaries(void) {
    const uint32_t title = ID_RS_INFO_ROW_BASE;
    ui->layout.ti_overflow_scroll = true;
    strcpy(state->current_title, "日本語 🎵 العربية étude WWWWWWWWWWWWWWWWWWWWWWWWWWWW");
    const float width = mzt_measure_text_w(ui, state->current_title, STYLE_BODY_BOLD);
    ui->layout.right_sidebar_width = width + 16;
    build(70000);
    assert(box(title).width == width && !line(title, 1));
    ui->layout.right_sidebar_width--;
    build(71000);
    assert(box(title).width == width - 1);
    assert(copies(title, state->current_title) == box(title).x);
    build(74800);
    assert(copies(title, state->current_title) < box(title).x - 24);
    ui->layout.right_sidebar_width = 220;
    memset(state->current_artist, 'W', 50);
    state->current_artist[50] = 0;
    strcpy(state->current_album, state->current_artist);
    memset(state->current_date, 'W', 30);
    state->current_date[30] = 0;
    memset(state->current_codec, 'W', 30);
    state->current_codec[30] = 0;
    strcpy(state->current_path, "/music/very-long-file-name-that-does-not-fit.flac");
    build(76000);
    for (int i = 0; i < 6; ++i) {
        assert(line(title + i, 1) && line(title + i, 0)->x == box(title + i).x);
    }
    build(80000);
    assert(ui->marquees.count == 6);
    for (int i = 0; i < 6; ++i) assert(line(title + i, 0)->x < box(title + i).x);
    ui->layout.ti_field_order[0] = 5;
    ui->layout.ti_field_order[5] = 0;
    build(80100);
    assert(box(title + 5).y < box(title).y);
    assert(copies(title, state->current_title) < box(title).x);
    ui->layout.show_right_track_info = false;
    build(80200);
    assert(!line(title, 0) && !ui->marquees.count && !ui->marquees.deadline_ns);
    ui->layout.show_right_track_info = true;
    build(90200);
    assert(copies(title, state->current_title) == box(title).x);
    const uint64_t lap_ms = 3000 + (uint64_t)(width + 24) * 30;
    build(90200 + lap_ms + 500);
    assert(copies(title, state->current_title) == box(title).x);
    build(90200 + lap_ms + 4000);
    assert(copies(title, state->current_title) < box(title).x);
    build(90200 + lap_ms * 40);
    for (int i = 0; i < 6; ++i) assert(!line(title + i, 1));
    assert(!mzt_ui_is_animating(ui) && !ui->marquees.deadline_ns);
    strcpy(state->current_occurrence_id, "after a rest");
    build(90200 + lap_ms * 40 + 100);
    build(90200 + lap_ms * 40 + 4000);
    assert(mzt_ui_is_animating(ui) && copies(title, state->current_title) < box(title).x);
}

static void engaged(void) {
    memset(state->current_title, 'W', 100);
    state->current_title[100] = 0;
    build(22000);
    gishur_box bar = box(ID_PB_TITLE_GRP);
    assert(!line(ID_PB_TITLE, 1));
    hover(bar.x + 8, bar.y + 4);
    build(22000);
    assert(copies(ID_PB_TITLE, state->current_title) == bar.x);
    build(24000);
    assert(copies(ID_PB_TITLE, state->current_title) < bar.x);
    ui->active_modal = MZT_MODAL_ABOUT;
    build(24100);
    assert(!line(ID_PB_TITLE, 1) && !ui->marquees.frame);
    ui->active_modal = MZT_MODAL_NONE;
    hover(1, 1);
    build(24200);
    assert(!line(ID_PB_TITLE, 1));
    SDL_Event tap = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
        .which = SDL_TOUCH_MOUSEID, .x = bar.x + 8, .y = bar.y + 6}};
    mzt_ui_handle_event(ui, &tap, ipc, NULL);
    tap.type = SDL_EVENT_MOUSE_BUTTON_UP;
    assert(mzt_ui_handle_event(ui, &tap, ipc, NULL));
    build(24500);
    assert(copies(ID_PB_TITLE, state->current_title) == bar.x);
    build(26500);
    assert(copies(ID_PB_TITLE, state->current_title) < bar.x);
    build(60000);
    assert(!line(ID_PB_TITLE, 1) && !mzt_ui_is_animating(ui) && !ui->marquees.deadline_ns);

    mzt_sel_set_single(ui, 0);
    mzt_track *row = &state->queue_items[1];
    strcpy(row->title, state->current_title);
    build(61000);
    int col = 0;
    while (col < ui->active_col_count && ui->active_cols[col].col_kind != COL_KIND_TITLE) ++col;
    assert(col < ui->active_col_count);
    uint32_t id = ID_ROW_BASE + 16 + 1 + col;
    assert(!line(id, 1));
    SDL_Event key = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_DOWN, .down = true}};
    assert(mzt_ui_handle_event(ui, &key, ipc, NULL) && ui->focused_row == 1);
    build(61000);
    float origin = copies(id, row->title);
    build(63000);
    assert(copies(id, row->title) < origin);
    strcpy(row->occurrence_id, "different-row");
    build(63000);
    assert(copies(id, row->title) == origin);
    mzt_ui_cancel_interaction(ui, NULL);
    build(64000);
    assert(!line(id, 1) && !ui->marquees.deadline_ns);
    hover(origin + 2, box(id).y + 4);
    build(65000);
    assert(copies(id, row->title) == origin);
    build(67000);
    assert(copies(id, row->title) < origin);
    SDL_Event leave = {.type = SDL_EVENT_WINDOW_MOUSE_LEAVE};
    assert(mzt_ui_handle_event(ui, &leave, ipc, NULL));
    build(67100);
    assert(!line(id, 1) && !mzt_ui_is_animating(ui));
}

static void clipped_label(mzt_view view, char *field, const char *tag) {
    mzt_ui_cancel_interaction(ui, NULL);
    mzt_ui_set_view(ui, view);
    const size_t prefix = strlen(tag);
    strcpy(field, tag);
    memset(field + prefix, 'W', 120);
    field[prefix + 120] = 0;
    state->state_version++;
    build(200000);
    const umber_command *sample = NULL;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->text && !strncmp(c->text, tag, prefix)) {
            sample = c;
            break;
        }
    }
    if (!sample) fprintf(stderr, "missing %s\n", tag);
    assert(sample && sample->length < strlen(field));
    float origin = sample->x;
    hover(origin + 1, sample->y + 4);
    build(200000);
    build(202000);
    int full = 0;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->text && !strcmp(c->text, field)) {
            assert(c->clip && (full ? c->x > origin : c->x < origin));
            ++full;
        }
    }
    if (full != 2) fprintf(stderr, "expected two copies of %s, got %d\n", tag, full);
    assert(full == 2);
}

static void workspaces(void) {
    mzt_ipc_load_bench_fixture(ipc);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
    ui->layout.ti_overflow_scroll = false;
    clipped_label(MZT_VIEW_LIBRARY, state->lib_albums[0].title, "Sleeve");
    clipped_label(MZT_VIEW_LIBRARY, state->lib_artists[0].name, "Facet");
    clipped_label(MZT_VIEW_PLAYLISTS, state->playlists[0].name, "Rotation");
    clipped_label(MZT_VIEW_SEARCH, state->search_hits[0].track.title, "Search result");
    clipped_label(MZT_VIEW_EXTENSIONS, state->ext_items[0].title, "Shelf item");
}

/* The sidebar count and subtitle share the name's element. */
static float playlist_label(uint32_t id, const char *text, bool engaged) {
    const umber_command *first = NULL;
    int count = 0;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->element != id || !c->text || c->text[0] != text[0]) continue;
        if (!first) first = c;
        if (engaged) {
            assert(c->clip && c->clip == first->clip);
            assert(c->length == strlen(text) && !memcmp(c->text, text, c->length));
            if (count) assert(c->x > first->x);
        } else {
            assert(c->length < strlen(text));
        }
        ++count;
    }
    assert(first && count == (engaged ? 2 : 1));
    return first->x;
}

static void playlist_keyboard(void) {
    mzt_ui_cancel_interaction(ui, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_select_playlist(ui, state, 0, NULL);
    mzt_playlist_info *pl = &state->playlists[1];
    mzt_track *track = &state->playlist_tracks[0].track;
    memset(pl->name, 'W', 100);
    pl->name[100] = 0;
    memset(track->title, 'M', 100);
    track->title[100] = 0;
    strcpy(state->loaded_playlist_core_id, pl->core_id);
    state->state_version++;
    build(210000);
    assert(!ui->playlist_items_focused && ui->pl_sb_focus_row == 0);

    const SDL_Keycode keys[] = {SDLK_J, SDLK_L, SDLK_H};
    const uint32_t sidebar = ID_PL_SB_ROW_BASE + 1;
    float sidebar_x = 0, item_x = 0;
    for (int step = 0; step < 3; ++step) {
        SDL_Event key = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = keys[step], .down = true}};
        assert(mzt_ui_handle_event(ui, &key, ipc, NULL));
        const bool items = keys[step] == SDLK_L;
        const uint64_t start = 211000 + 3000 * step;
        build(start);
        assert(ui->selected_playlist == 1 && ui->pl_sb_focus_row == 1);
        assert(ui->playlist_items_focused == items);
        if (step > 0) assert(ui->focused_row == 0);
        int col = 0;
        while (col < ui->active_col_count && ui->active_cols[col].col_kind != COL_KIND_TITLE) ++col;
        assert(col < ui->active_col_count);
        const uint32_t item = ID_ROW_BASE + 1 + col;
        const float name_start = playlist_label(sidebar, pl->name, !items);
        const float title_start = playlist_label(item, track->title, items);
        if (step == 0) {
            sidebar_x = name_start;
            item_x = title_start;
        } else {
            assert(name_start == sidebar_x && title_start == item_x);
        }
        build(start + 2000);
        const float name_x = playlist_label(sidebar, pl->name, !items);
        const float title_x = playlist_label(item, track->title, items);
        assert(items ? name_x == sidebar_x : name_x < sidebar_x);
        assert(items ? title_x < item_x : title_x == item_x);
    }
}

int main(int argc, char **argv) {
    assert(argc == 2 && getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    bool vk = strcmp(argv[1], "vulkan") == 0;
    renderer = mzt_renderer_create(vk ? MZT_BACKEND_VULKAN : MZT_BACKEND_CPU,
                                   1280, 800, true, false, NULL, &paths, 0, why, sizeof(why));
    assert(renderer && mzt_renderer_is_vulkan_active(renderer) == vk);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    ipc = mzt_ipc_create();
    mzt_ipc_load_demo_fixture(ipc);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    state->is_playing = false;
    strcpy(state->playback_state, "Paused");
    preferences();
    automatic();
    engaged();
    boundaries();
    workspaces();
    playlist_keyboard();
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    printf("%s marquee checks passed\n", argv[1]);
}
