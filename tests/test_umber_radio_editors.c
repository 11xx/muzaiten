#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "test_umber_radio_editors line %d: %s\n", __LINE__, #expr);     \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

typedef struct radio_test_env {
    mzt_renderer *renderer;
    mzt_ui *ui;
    mzt_ipc *ipc;
    mzt_access *access;
} radio_test_env;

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

static const ush_access_tree *render_and_audit(radio_test_env *env, int w, int h, umber_frame *out_frame) {
    umber_frame local = {0};
    umber_frame *fp = out_frame != NULL ? out_frame : &local;
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    CHECK(mzt_ui_build_frame(env->ui, w, h, st, env->renderer, fp));
    CHECK(!frame_has_em_dash(fp));

    const ush_access_tree *tree = mzt_access_build(env->access, env->ui, st, w, h, true);
    CHECK(tree != NULL && tree->count > 0U);
    for (size_t i = 0U; i < tree->count; ++i) {
        for (size_t j = i + 1U; j < tree->count; ++j) {
            if (strcmp(tree->nodes[i].id, tree->nodes[j].id) == 0) {
                fprintf(stderr, "duplicate a11y node id: %s\n", tree->nodes[i].id);
                exit(1);
            }
        }
    }

    const mzt_dialog_state *d = &env->ui->dlg;
    for (int i = 0; i < d->hit_count; ++i) {
        const mzt_dlg_hit *hit = &d->hits[i];
        CHECK(hit->rect.x >= d->card_rect.x - 0.5f);
        CHECK(hit->rect.x + hit->rect.width <= d->card_rect.x + d->card_rect.width + 0.5f);
    }
    mzt_ui_post_draw_scrub(env->ui);
    return tree;
}

static void click_hit(radio_test_env *env, const mzt_dlg_hit *hit) {
    CHECK(hit != NULL && hit->kind != MZT_DHIT_NONE);
    CHECK(mzt_dialogs_handle_pointer_down(
        env->ui, hit->rect.x + hit->rect.width * 0.5f, hit->rect.y + hit->rect.height * 0.5f, env->ipc, NULL));
}

static const mzt_dlg_hit *find_hit(const mzt_dialog_state *d, mzt_dlg_hit_kind kind, const char *label) {
    for (int i = 0; i < d->hit_count; ++i) {
        if (d->hits[i].kind == kind && strcmp(d->hits[i].label, label) == 0) {
            return &d->hits[i];
        }
    }
    return NULL;
}

static void test_artwork_cache(radio_test_env *env) {
    mzt_dialogs_open(env->ui, MZT_DLG_ARTWORK_CACHE, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Cache usage"));
    CHECK(frame_has_text(&frame, "Storage budget"));
    CHECK(frame_has_text(&frame, "Recommended"));

    env->ui->dlg.art_budget_mib = 0;
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Use Auto") == NULL);
    const mzt_dlg_hit *inc = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Cache budget");
    CHECK(inc != NULL);
    click_hit(env, inc);
    CHECK(env->ui->dlg.art_budget_mib == 64 && env->ui->dlg.art_budget_dirty);

    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Below the recommendation."));
    const mzt_dlg_hit *use_auto = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Use Auto");
    CHECK(use_auto != NULL);
    click_hit(env, use_auto);
    CHECK(env->ui->dlg.art_budget_mib == 0);

    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);
}

static void test_playback_resume(radio_test_env *env) {
    mzt_dialogs_open(env->ui, MZT_DLG_PLAYBACK_RESUME, env->ipc, NULL);
    env->ui->dlg.resume_unlimited[0] = false;
    env->ui->dlg.resume_unlimited[1] = false;
    env->ui->dlg.resume_limits[0] = 15;
    env->ui->dlg.resume_limits[1] = 15;

    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Resume"));
    CHECK(frame_has_text(&frame, "Saved queues"));

    int toggle_count = 0;
    float max_btn_x = -1.0f;
    const char *rightmost = "";
    for (int i = 0; i < env->ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &env->ui->dlg.hits[i];
        if (h->kind == MZT_DHIT_TOGGLE) {
            toggle_count++;
        } else if (h->kind == MZT_DHIT_BTN &&
                   h->rect.y >= env->ui->dlg.body_rect.y + env->ui->dlg.body_rect.height &&
                   h->rect.x > max_btn_x) {
            max_btn_x = h->rect.x;
            rightmost = h->label;
        }
    }
    CHECK(toggle_count == 4);
    CHECK(strcmp(rightmost, "OK") == 0);

    const mzt_dlg_hit *inc = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit");
    CHECK(inc != NULL);
    click_hit(env, inc);
    CHECK(env->ui->dlg.resume_limits[0] == 16 && env->ui->dlg.resume_draft_dirty);

    const mzt_dlg_hit *unlim = find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Unlimited saved queues");
    CHECK(unlim != NULL);
    click_hit(env, unlim);
    CHECK(env->ui->dlg.resume_unlimited[0]);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit") == NULL);

    mzt_dialogs_close(env->ui, NULL);
}

static void test_audio_analysis(radio_test_env *env) {
    mzt_dialogs_open(env->ui, MZT_DLG_AUDIO_ANALYSIS, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Analysis status"));
    CHECK(frame_has_text(&frame, "Run profile"));
    CHECK(frame_has_text(&frame, "Semantic features"));

    const mzt_dlg_hit *balanced = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Balanced");
    const mzt_dlg_hit *turbo = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Turbo");
    CHECK(balanced != NULL && turbo != NULL);
    click_hit(env, balanced);
    CHECK(env->ui->dlg.analysis_power == 1);
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Turbo"));
    CHECK(env->ui->dlg.analysis_power == 2);

    (void)render_and_audit(env, 680, 520, &frame);
    mzt_dialogs_close(env->ui, NULL);
}

static void test_radio_custom(radio_test_env *env) {
    mzt_dialogs_open(env->ui, MZT_DLG_RADIO_CUSTOM, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Profile & session"));
    CHECK(frame_has_text(&frame, "Session tuning"));
    CHECK(frame_has_text(&frame, "Shuffle mix"));
    CHECK(frame_has_text(&frame, "Track scoring weights"));
    CHECK(frame_has_text(&frame, "Session decay"));
    CHECK(frame_has_text(&frame, "Browse import..."));
    CHECK(env->ui->dlg.max_scroll > 0.0);

    env->ui->dlg.scroll_y = 220.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *inc_expl = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Exploration");
    CHECK(inc_expl != NULL);
    int expl_before = env->ui->dlg.radio_exploration;
    click_hit(env, inc_expl);
    CHECK(env->ui->dlg.radio_exploration == expl_before + 5 && env->ui->dlg.radio_draft_dirty);

    const mzt_dlg_hit *reset = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset to Default");
    CHECK(reset != NULL);
    click_hit(env, reset);
    CHECK(env->ui->dlg.radio_exploration == 40 && env->ui->dlg.radio_batch_size == 20);
    CHECK(env->ui->dlg.radio_refill_threshold == 5 && !env->ui->dlg.radio_adventurous);

    mzt_dialogs_close(env->ui, NULL);
}

static void test_track_info(radio_test_env *env) {
    mzt_layout_config before = env->ui->layout;
    mzt_dialogs_open(env->ui, MZT_DLG_TRACK_INFO_CFG, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Layout & overflow"));
    CHECK(frame_has_text(&frame, "Immediate"));
    CHECK(!frame_has_text(&frame, "Saved on OK"));
    CHECK(frame_has_text(&frame, "Track fields"));
    CHECK(frame_has_text(&frame, "Technical metadata"));
    CHECK(frame_has_text(&frame, "Changes apply immediately."));
    CHECK(env->ui->dlg.max_scroll > 0.0);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Close") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "OK") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Cancel") == NULL);

    (void)render_and_audit(env, 420, 340, &frame);
    (void)render_and_audit(env, 1280, 720, &frame);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Right"));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG);
    CHECK(strcmp(env->ui->layout.ti_align, "right") == 0);
    CHECK(strcmp(env->ui->dlg.ti_align_draft, "right") == 0);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Justify"));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG);
    CHECK(env->ui->layout.ti_line_justify && env->ui->dlg.ti_line_justify);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Center") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Line spacing") == NULL);

    mzt_layout_config loaded = {0};
    mzt_workspace_load_result wres = {0};
    char err[128] = "";
    CHECK(mzt_workspace_load(&env->ui->paths, env->ui->layout_path, MZT_PRESET_CLASSIC,
                             &loaded, &wres, err, sizeof(err)));
    CHECK(wres.applied_workspace_state);
    CHECK(strcmp(loaded.ti_align, "right") == 0 && loaded.ti_line_justify);

    env->ui->dlg.scroll_y = env->ui->dlg.max_scroll;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *sep_hit = NULL;
    for (int i = 0; i < env->ui->dlg.hit_count; ++i) {
        if (env->ui->dlg.hits[i].kind == MZT_DHIT_TEXT_INPUT) {
            sep_hit = &env->ui->dlg.hits[i];
            break;
        }
    }
    CHECK(sep_hit != NULL);
    click_hit(env, sep_hit);
    CHECK(env->ui->dlg.inputs[0].focused);
    CHECK(mzt_dialogs_handle_text_input(env->ui, "!", 1U));
    CHECK(strcmp(env->ui->layout.ti_separator, before.ti_separator) == 0);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && !env->ui->dlg.inputs[0].focused);
    CHECK(strcmp(p6_text_input_text(&env->ui->dlg.inputs[0]), before.ti_separator) == 0);

    click_hit(env, sep_hit);
    char too_long[140];
    memset(too_long, 'x', sizeof(too_long) - 1U);
    too_long[sizeof(too_long) - 1U] = '\0';
    (void)p6_text_input_set_text(&env->ui->dlg.inputs[0], too_long);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_RETURN, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && env->ui->dlg.notice_is_error);
    CHECK(strcmp(env->ui->layout.ti_separator, before.ti_separator) == 0);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && !env->ui->dlg.notice_is_error);

    click_hit(env, sep_hit);
    (void)p6_text_input_set_text(&env->ui->dlg.inputs[0], " / ");
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_RETURN, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && !env->ui->dlg.notice_is_error);
    CHECK(strcmp(env->ui->layout.ti_separator, " / ") == 0);

    click_hit(env, sep_hit);
    (void)p6_text_input_set_text(&env->ui->dlg.inputs[0], " | ");
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_TAB, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && !env->ui->dlg.inputs[0].focused);
    CHECK(strcmp(env->ui->layout.ti_separator, " | ") == 0);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Close"));
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);

    mzt_dialogs_open(env->ui, MZT_DLG_TRACK_INFO_CFG, env->ipc, NULL);
    CHECK(strcmp(env->ui->dlg.ti_align_draft, "right") == 0);
    CHECK(env->ui->dlg.ti_line_justify);
    CHECK(strcmp(p6_text_input_text(&env->ui->dlg.inputs[0]), " | ") == 0);

    mzt_paths saved_paths = env->ui->paths;
    char ws_file[PATH_MAX] = "";
    mzt_paths_workspace_state_file(&saved_paths, ws_file, sizeof(ws_file));
    CHECK(snprintf(env->ui->paths.state_dir, sizeof(env->ui->paths.state_dir), "%s/blocked", ws_file) > 0);
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Left"));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && env->ui->dlg.notice_is_error);
    CHECK(strcmp(env->ui->layout.ti_align, "right") == 0);
    CHECK(strcmp(env->ui->dlg.ti_align_draft, "right") == 0);
    env->ui->paths = saved_paths;

    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset"));
    CHECK(env->ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && !env->ui->dlg.notice_is_error);
    CHECK(strcmp(env->ui->layout.ti_align, "left") == 0);
    CHECK(!env->ui->layout.ti_line_justify);
    CHECK(strcmp(env->ui->layout.ti_separator, " · ") == 0);

    mzt_dialogs_close(env->ui, NULL);
    env->ui->layout = before;
    (void)mzt_ui_persist_workspace_runtime(env->ui);
}

static void run_suite(radio_test_env *env, mzt_theme_id theme_id) {
    env->ui->theme = mzt_theme_get(theme_id);
    test_artwork_cache(env);
    test_playback_resume(env);
    test_audio_analysis(env);
    test_radio_custom(env);
    test_track_info(env);
}

int main(void) {
    mzt_paths paths = {0};
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    radio_test_env env = {0};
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
    puts("test_umber_radio_editors: PASS");
    return 0;
}
