#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "player dialogs line %d: %s\n", __LINE__, #expr);               \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static mzt_renderer *g_renderer;
static mzt_access *g_access;

static void send_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = key;
    ev.key.mod = mod;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void send_text(mzt_ui *ui, mzt_ipc *ipc, const char *utf8) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.text = utf8;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static bool frame_has_em_dash(const umber_frame *frame) {
    static const char em[3] = {'\xE2', '\x80', '\x94'};
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < 3U) continue;
        for (size_t j = 0U; j + 3U <= cmd->length; ++j) {
            if (memcmp(cmd->text + j, em, 3U) == 0) return true;
        }
    }
    return false;
}

static bool frame_has_text(const umber_frame *frame, const char *needle) {
    size_t nlen = strlen(needle);
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < nlen) continue;
        for (size_t j = 0U; j + nlen <= cmd->length; ++j) {
            if (memcmp(cmd->text + j, needle, nlen) == 0) return true;
        }
    }
    return false;
}

static const ush_access_tree *build_checked(mzt_ui *ui, const mzt_ipc_state *st,
                                            int width, int height, umber_frame *out_frame) {
    umber_frame local;
    umber_frame *fp = out_frame != NULL ? out_frame : &local;
    CHECK(mzt_ui_build_frame(ui, width, height, st, g_renderer, fp));
    CHECK(mzt_renderer_draw(g_renderer, fp, false, true));
    CHECK(!frame_has_em_dash(fp));
    const ush_access_tree *tree = mzt_access_build(g_access, ui, st, width, height, true);
    CHECK(tree != NULL && tree->count > 2U);
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        CHECK(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        CHECK(n->x + n->width <= width && n->y + n->height <= height);
        CHECK(*n->name != '\0');
        if (!(n->flags & USH_ACCESS_ENABLED)) CHECK(n->actions == 0U);
    }
    mzt_ui_post_draw_scrub(ui);
    return tree;
}

static const ush_access_node *find_label(const ush_access_tree *tree, const char *role, const char *label) {
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        if (role != NULL && strcmp(n->role, role) != 0) continue;
        if (strcmp(n->name, label) == 0) return n;
    }
    return NULL;
}

static void activate_label(mzt_ui *ui, mzt_ipc *ipc, const char *role, const char *label) {
    const ush_access_tree *tree = build_checked(ui, mzt_ipc_get_state(ipc), 1280, 720, NULL);
    const ush_access_node *n = find_label(tree, role, label);
    if (n == NULL) {
        fprintf(stderr, "missing accessible node role=%s label=%s\n", role ? role : "*", label);
        exit(1);
    }
    ush_access_request req = {.revision = tree->revision, .op = "act.activate", .node = n->id};
    CHECK(mzt_access_action(ui, ipc, NULL, tree, &req) == NULL);
}

static void test_stop_after_dialog(mzt_ui *ui, mzt_ipc *ipc) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(!st->stop_after_active);

    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, NULL);
    umber_frame frame;
    const ush_access_tree *tree = build_checked(ui, st, 1280, 720, &frame);
    CHECK(find_label(tree, "button", "Minutes") != NULL);
    CHECK(find_label(tree, "button", "Songs") != NULL);
    CHECK(find_label(tree, "button", "Current song") != NULL);
    CHECK(find_label(tree, "button", "Current album") != NULL);
    CHECK(find_label(tree, "button", "End of queue") != NULL);
    const ush_access_node *off_btn = find_label(tree, "button", "Off");
    CHECK(off_btn != NULL && !(off_btn->flags & USH_ACCESS_ENABLED));
    CHECK(find_label(tree, "button", "Stop after 60 minutes") != NULL);
    CHECK(find_label(tree, "entry", "Minutes") != NULL);

    /* Preset selection updates live button copy without committing. */
    activate_label(ui, ipc, "button", "30 minutes");
    CHECK(!st->stop_after_active);
    tree = build_checked(ui, st, 1280, 720, &frame);
    CHECK(find_label(tree, "button", "Stop after 30 minutes") != NULL);

    /* Switching to Songs preserves limits, presets, and consequential copy. */
    activate_label(ui, ipc, "button", "Songs");
    CHECK(!st->stop_after_active);
    tree = build_checked(ui, st, 1280, 720, &frame);
    CHECK(find_label(tree, "button", "Stop after 1 song") != NULL);
    CHECK(find_label(tree, "entry", "Songs") != NULL);

    activate_label(ui, ipc, "button", "5 songs");
    CHECK(!st->stop_after_active);
    tree = build_checked(ui, st, 1280, 720, &frame);
    CHECK(find_label(tree, "button", "Stop after 5 songs") != NULL);

    /* Invalid draft > 999 songs disables commit and rejects Enter. */
    send_key(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text(ui, ipc, "1000");
    tree = build_checked(ui, st, 1280, 720, &frame);
    const ush_access_node *bad_ok = find_label(tree, "button", "Set stop point");
    CHECK(bad_ok != NULL && !(bad_ok->flags & USH_ACCESS_ENABLED));
    send_key(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_STOP_AFTER && !st->stop_after_active);

    /* Tab cycles to Current song without pre-committing; Escape cancels. */
    send_key(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    CHECK(ui->dlg.stop_after_mode_idx == 1 && !st->stop_after_active);
    tree = build_checked(ui, st, 1280, 720, &frame);
    const ush_access_node *set_pt = find_label(tree, "button", "Set stop point");
    CHECK(set_pt != NULL && (set_pt->flags & USH_ACCESS_ENABLED));
    send_key(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_NONE && !st->stop_after_active);

    /* Dark theme commit via consequential button arms timer. */
    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, NULL);
    activate_label(ui, ipc, "button", "30 minutes");
    activate_label(ui, ipc, "button", "Stop after 30 minutes");
    CHECK(ui->dlg.active == MZT_DLG_NONE);
    CHECK(st->stop_after_active && strcasecmp(st->stop_after_mode, "minutes") == 0);
    CHECK(st->stop_after_remaining_ms == 1800000);

    /* Reopen while armed: Off is enabled, Cancel keeps armed, Clear setting disarms. */
    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, NULL);
    tree = build_checked(ui, st, 1280, 720, &frame);
    off_btn = find_label(tree, "button", "Off");
    CHECK(off_btn != NULL && (off_btn->flags & USH_ACCESS_ENABLED));
    activate_label(ui, ipc, "button", "Off");
    CHECK(st->stop_after_active);
    tree = build_checked(ui, st, 1280, 720, &frame);
    CHECK(find_label(tree, "button", "Clear setting") != NULL);
    activate_label(ui, ipc, "button", "Cancel");
    CHECK(ui->dlg.active == MZT_DLG_NONE && st->stop_after_active);

    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, NULL);
    activate_label(ui, ipc, "button", "Off");
    activate_label(ui, ipc, "button", "Clear setting");
    CHECK(ui->dlg.active == MZT_DLG_NONE && !st->stop_after_active);
}

static void test_track_properties_dialog(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);

    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    mzt_dialogs_open(ui, MZT_DLG_TRACK_PROPERTIES, ipc, NULL);
    CHECK(st->properties_details.loaded);

    umber_frame frame;
    const ush_access_tree *tree = build_checked(ui, st, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Format"));
    CHECK(frame_has_text(&frame, "Bit depth"));
    CHECK(frame_has_text(&frame, "Sample rate"));
    CHECK(frame_has_text(&frame, "Length"));
    CHECK(find_label(tree, "slider", "Rating") != NULL);
    CHECK(find_label(tree, "button", "Clear rating") != NULL);
    CHECK(find_label(tree, "button", "Copy file path") != NULL);
    CHECK(find_label(tree, "button", "Close") != NULL);

    /* Copy path action stays open and reports notice. */
    activate_label(ui, ipc, "button", "Copy file path");
    CHECK(ui->dlg.active == MZT_DLG_TRACK_PROPERTIES);
    CHECK(ui->dlg.notice[0] != '\0');

    /* Scroll to flags and verify live toggles preserve actions. */
    if (ui->dlg.max_scroll > 0.0) {
        ui->dlg.scroll_y = ui->dlg.max_scroll;
    }
    const bool prev_nr = st->properties_details.never_radio;
    activate_label(ui, ipc, "checkbox", "Never play on radio");
    CHECK(st->properties_details.never_radio != prev_nr);

    const bool prev_fav = st->properties_details.favorite;
    activate_label(ui, ipc, "checkbox", "Favorite track");
    CHECK(st->properties_details.favorite != prev_fav);

    /* Long-content tags scroll cleanly in dark theme. */
    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    mzt_tag_kv extra_tags[32];
    for (int i = 0; i < 32; ++i) {
        snprintf(extra_tags[i].key, sizeof(extra_tags[i].key), "TAG_%02d", i);
        snprintf(extra_tags[i].value, sizeof(extra_tags[i].value), "Metadata value %02d", i);
    }
    mzt_tag_kv *saved_tags = st->properties_details.tags;
    size_t saved_count = st->properties_details.tag_count;
    st->properties_details.tags = extra_tags;
    st->properties_details.tag_count = 32U;

    ui->dlg.scroll_y = 0.0;
    (void)build_checked(ui, st, 1280, 640, &frame);
    CHECK(ui->dlg.max_scroll > 200.0);
    ui->dlg.scroll_y = ui->dlg.max_scroll;
    (void)build_checked(ui, st, 1280, 640, &frame);
    CHECK(frame_has_text(&frame, "TAG_31"));

    st->properties_details.tags = saved_tags;
    st->properties_details.tag_count = saved_count;
    activate_label(ui, ipc, "button", "Close");
    CHECK(ui->dlg.active == MZT_DLG_NONE);
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char err[512] = "";
    g_renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, err, sizeof(err));
    CHECK(g_renderer != NULL);
    g_access = mzt_access_create();
    CHECK(g_access != NULL);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(g_renderer));
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ui != NULL && ipc != NULL);
    mzt_ipc_load_demo_fixture(ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, g_renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

    test_stop_after_dialog(ui, ipc);
    test_track_properties_dialog(ui, ipc);

    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_access_destroy(g_access);
    mzt_renderer_destroy(g_renderer);
    puts("Umber player dialogs passed");
    return 0;
}
