#include "ui_access.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "test_umber_live_view line %d: %s\n", __LINE__, #expr);         \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

typedef struct live_view_env {
    mzt_renderer *renderer;
    mzt_ui *ui;
    mzt_ipc *ipc;
    mzt_access *access;
} live_view_env;

static bool frame_has_text(const umber_frame *frame, const char *needle) {
    size_t nlen = strlen(needle);
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < nlen) {
            continue;
        }
        for (size_t j = 0U; j + nlen <= cmd->length; ++j) {
            if (memcmp(cmd->text + j, needle, nlen) == 0) {
                return true;
            }
        }
    }
    return false;
}

static bool frame_has_em_dash(const umber_frame *frame) {
    return frame_has_text(frame, "\xE2\x80\x94");
}

static const ush_access_tree *render_and_audit(live_view_env *env, int w, int h, umber_frame *out_frame) {
    umber_frame local = {0};
    umber_frame *fp = out_frame != NULL ? out_frame : &local;
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    CHECK(mzt_ui_build_frame(env->ui, w, h, st, env->renderer, fp));
    CHECK(!frame_has_em_dash(fp));

    const ush_access_tree *tree = mzt_access_build(env->access, env->ui, st, w, h, true);
    CHECK(tree != NULL && tree->count > 0U);
    for (size_t i = 0U; i < tree->count; ++i) {
        for (size_t j = i + 1U; j < tree->count; ++j) {
            CHECK(strcmp(tree->nodes[i].id, tree->nodes[j].id) != 0);
        }
    }

    const mzt_dialog_state *d = &env->ui->dlg;
    for (int i = 0; i < d->hit_count; ++i) {
        const mzt_dlg_hit *hit = &d->hits[i];
        CHECK(hit->rect.x >= d->card_rect.x - 0.5f);
        CHECK(hit->rect.x + hit->rect.width <= d->card_rect.x + d->card_rect.width + 0.5f);
        CHECK(hit->rect.y >= d->card_rect.y - 0.5f);
        CHECK(hit->rect.y + hit->rect.height <= d->card_rect.y + d->card_rect.height + 0.5f);
    }
    mzt_ui_post_draw_scrub(env->ui);
    return tree;
}

static const mzt_dlg_hit *find_hit(const mzt_dialog_state *d, mzt_dlg_hit_kind kind, const char *label) {
    for (int i = 0; i < d->hit_count; ++i) {
        if (d->hits[i].kind == kind && strcmp(d->hits[i].label, label) == 0) {
            return &d->hits[i];
        }
    }
    return NULL;
}

static void click_hit(live_view_env *env, const mzt_dlg_hit *hit) {
    CHECK(hit != NULL && hit->kind != MZT_DHIT_NONE);
    CHECK(mzt_dialogs_handle_pointer_down(
        env->ui, hit->rect.x + hit->rect.width * 0.5f, hit->rect.y + hit->rect.height * 0.5f, env->ipc, NULL));
}

static void block_workspace_writes(live_view_env *env, const mzt_paths *saved_paths) {
    char ws_file[PATH_MAX] = "";
    mzt_paths_workspace_state_file(saved_paths, ws_file, sizeof(ws_file));
    CHECK(snprintf(env->ui->paths.state_dir, sizeof(env->ui->paths.state_dir), "%s/blocked", ws_file) > 0);
}

static void test_panel_order_immediate(live_view_env *env) {
    mzt_layout_config before = env->ui->layout;
    mzt_dialogs_open(env->ui, MZT_DLG_PANEL_ORDER, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Changes apply immediately."));
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Close") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "OK") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Cancel") == NULL);

    (void)render_and_audit(env, 420, 340, &frame);
    (void)render_and_audit(env, 1280, 720, &frame);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Move down"));
    CHECK(env->ui->dlg.active == MZT_DLG_PANEL_ORDER);
    CHECK(env->ui->layout.panel_order[0] == MZT_LP_ALBUMS && env->ui->layout.panel_order[1] == MZT_LP_ARTISTS);
    CHECK(env->ui->dlg.panel_order_draft[0] == MZT_LP_ALBUMS && env->ui->dlg.panel_selected_idx == 1);

    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Albums"));
    CHECK(env->ui->dlg.active == MZT_DLG_PANEL_ORDER);
    CHECK(!env->ui->layout.show_album_grid && !env->ui->dlg.panel_vis_draft[1]);
    CHECK(env->ui->dlg.panel_selected_idx == 1);

    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_SPACE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(!env->ui->layout.show_artist_sidebar && !env->ui->dlg.panel_vis_draft[0]);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_UP, SDL_KMOD_ALT, env->ipc, NULL));
    CHECK(env->ui->layout.panel_order[0] == MZT_LP_ARTISTS && env->ui->dlg.panel_selected_idx == 0);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_DOWN, SDL_KMOD_ALT, env->ipc, NULL));
    CHECK(env->ui->layout.panel_order[0] == MZT_LP_ALBUMS && env->ui->dlg.panel_selected_idx == 1);

    mzt_layout_config loaded = {0};
    mzt_workspace_load_result wres = {0};
    char err[128] = "";
    CHECK(mzt_workspace_load(&env->ui->paths, env->ui->layout_path, MZT_PRESET_CLASSIC,
                             &loaded, &wres, err, sizeof(err)));
    CHECK(wres.applied_workspace_state);
    CHECK(loaded.panel_order[0] == MZT_LP_ALBUMS && !loaded.show_album_grid && !loaded.show_artist_sidebar);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Close"));
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);
    mzt_dialogs_open(env->ui, MZT_DLG_PANEL_ORDER, env->ipc, NULL);
    CHECK(env->ui->dlg.panel_order_draft[0] == MZT_LP_ALBUMS);
    CHECK(!env->ui->dlg.panel_vis_draft[0] && !env->ui->dlg.panel_vis_draft[1]);

    mzt_dialogs_close(env->ui, NULL);
    env->ui->layout = before;
    (void)mzt_ui_persist_workspace_runtime(env->ui);
}

static void test_panel_order_failure_and_override(live_view_env *env) {
    mzt_layout_config before = env->ui->layout;
    mzt_keybinds kb_before = env->ui->kb;
    static const char k_override_dsl[] = "[library]\nfocus-order artists albums tracks queue\n";
    CHECK(mzt_keybinds_parse_dsl(&env->ui->kb, k_override_dsl, strlen(k_override_dsl), NULL, 0U));
    CHECK(mzt_kb_has_explicit_focus_order(&env->ui->kb));

    mzt_dialogs_open(env->ui, MZT_DLG_PANEL_ORDER, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Overridden by Keybindings focus-order"));
    CHECK(!frame_has_text(&frame, "OK keeps that override"));

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Move down"));
    CHECK(env->ui->layout.panel_order[0] == MZT_LP_ALBUMS && env->ui->dlg.panel_selected_idx == 1);

    mzt_paths saved_paths = env->ui->paths;
    block_workspace_writes(env, &saved_paths);
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Move up"));
    CHECK(env->ui->dlg.active == MZT_DLG_PANEL_ORDER && env->ui->dlg.notice_is_error);
    CHECK(env->ui->layout.panel_order[0] == MZT_LP_ALBUMS && env->ui->dlg.panel_selected_idx == 1);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Could not save panel order."));

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset"));
    CHECK(env->ui->dlg.notice_is_error && env->ui->layout.panel_order[0] == MZT_LP_ALBUMS);
    env->ui->paths = saved_paths;

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset"));
    CHECK(env->ui->dlg.active == MZT_DLG_PANEL_ORDER && !env->ui->dlg.notice_is_error);
    CHECK(env->ui->layout.panel_order[0] == MZT_LP_ARTISTS && env->ui->layout.show_album_grid);
    CHECK(mzt_kb_has_explicit_focus_order(&env->ui->kb));

    mzt_dialogs_close(env->ui, NULL);
    env->ui->kb = kb_before;
    env->ui->layout = before;
    (void)mzt_ui_persist_workspace_runtime(env->ui);
}

static void test_column_options_immediate(live_view_env *env) {
    mzt_layout_config before = env->ui->layout;
    mzt_dialogs_open(env->ui, MZT_DLG_COLUMN_OPTIONS, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Changes apply immediately."));
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset defaults") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Close") != NULL);

    (void)render_and_audit(env, 340, 340, &frame);
    (void)render_and_audit(env, 1280, 720, &frame);

    int cover_idx = mzt_col_table_find_kind(&env->ui->layout.track_cols, MZT_CK_COVER);
    CHECK(cover_idx >= 0);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Inline Art inside Title"));
    CHECK(env->ui->layout.tracks_art_mode == MZT_ART_BOTH);
    CHECK(env->ui->layout.track_cols.cols[cover_idx].visible);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Separate Art column"));
    CHECK(env->ui->layout.tracks_art_mode == MZT_ART_INLINE);
    CHECK(!env->ui->layout.track_cols.cols[cover_idx].visible);

    mzt_paths saved_paths = env->ui->paths;
    block_workspace_writes(env, &saved_paths);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Separate Art column"));
    CHECK(env->ui->dlg.active == MZT_DLG_COLUMN_OPTIONS && env->ui->dlg.notice_is_error);
    CHECK(env->ui->layout.tracks_art_mode == MZT_ART_INLINE);
    CHECK(!env->ui->layout.track_cols.cols[cover_idx].visible);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Could not save column options."));
    env->ui->paths = saved_paths;

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset defaults"));
    CHECK(env->ui->dlg.active == MZT_DLG_COLUMN_OPTIONS && !env->ui->dlg.notice_is_error);
    CHECK(env->ui->layout.tracks_art_mode == MZT_ART_SEPARATE);
    cover_idx = mzt_col_table_find_kind(&env->ui->layout.track_cols, MZT_CK_COVER);
    CHECK(cover_idx >= 0 && env->ui->layout.track_cols.cols[cover_idx].visible);

    mzt_dialogs_close(env->ui, NULL);
    env->ui->layout = before;
    (void)mzt_ui_persist_workspace_runtime(env->ui);
}

static void run_suite(live_view_env *env, mzt_theme_id theme_id) {
    env->ui->theme = mzt_theme_get(theme_id);
    test_panel_order_immediate(env);
    test_panel_order_failure_and_override(env);
    test_column_options_immediate(env);
}

int main(void) {
    mzt_paths paths = {0};
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    live_view_env env = {0};
    env.renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(env.renderer != NULL);
    env.ui = mzt_ui_create(mzt_renderer_measure_core(env.renderer));
    env.ipc = mzt_ipc_create();
    env.access = mzt_access_create();
    CHECK(env.ui != NULL && env.ipc != NULL && env.access != NULL);

    mzt_ipc_load_demo_fixture(env.ipc);
    mzt_ui_set_demo_mode(env.ui, true);
    mzt_ui_set_paths(env.ui, &paths);
    mzt_ui_attach_renderer(env.ui, env.renderer);
    mzt_ui_apply_preset(env.ui, MZT_PRESET_CLASSIC, true);

    run_suite(&env, MZT_THEME_LIGHT);
    run_suite(&env, MZT_THEME_DARK);

    mzt_access_destroy(env.access);
    mzt_ui_destroy(env.ui);
    mzt_ipc_destroy(env.ipc);
    mzt_renderer_destroy(env.renderer);
    puts("test_umber_live_view: PASS");
    return 0;
}
