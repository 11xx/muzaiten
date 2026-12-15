#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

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

static const mzt_dlg_hit *find_footer_close(const mzt_dialog_state *d, const char *label) {
    for (int i = 0; i < d->hit_count; ++i) {
        const mzt_dlg_hit *h = &d->hits[i];
        if (h->kind == MZT_DHIT_CLOSE && h->index == 0 && strcmp(h->label, label) == 0) {
            return h;
        }
    }
    return NULL;
}

static void test_artwork_cache(radio_test_env *env) {
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    mzt_dialogs_open(env->ui, MZT_DLG_ARTWORK_CACHE, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Cache usage"));
    CHECK(frame_has_text(&frame, "Storage budget"));
    CHECK(frame_has_text(&frame, "Recommended"));
    CHECK(frame_has_text(&frame, "Applies immediately"));
    CHECK(!frame_has_text(&frame, "Saved on OK"));
    CHECK(!frame_has_text(&frame, "Unsaved, click OK"));
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "OK") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Cancel") == NULL);
    CHECK(find_footer_close(&env->ui->dlg, "Close") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Clear Cache") != NULL);
    (void)render_and_audit(env, 420, 340, &frame);
    (void)render_and_audit(env, 1280, 720, &frame);

    CHECK(env->ui->dlg.art_budget_mib == 0);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Use Auto") == NULL);
    const mzt_dlg_hit *inc = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Cache budget");
    CHECK(inc != NULL);
    click_hit(env, inc);
    CHECK(env->ui->dlg.active == MZT_DLG_ARTWORK_CACHE);
    CHECK(env->ui->dlg.art_budget_mib == 64 && !env->ui->dlg.art_budget_dirty);
    CHECK(st->artwork_cache.user_budget_bytes == 64LL * 1024LL * 1024LL);

    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Below the recommendation."));
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);

    mzt_dialogs_open(env->ui, MZT_DLG_ARTWORK_CACHE, env->ipc, NULL);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.art_budget_mib == 64);
    const mzt_dlg_hit *use_auto = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Use Auto");
    CHECK(use_auto != NULL);
    click_hit(env, use_auto);
    CHECK(env->ui->dlg.active == MZT_DLG_ARTWORK_CACHE);
    CHECK(env->ui->dlg.art_budget_mib == 0 && !env->ui->dlg.art_budget_dirty);
    CHECK(st->artwork_cache.user_budget_bytes == 0LL);

    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *close_btn = find_footer_close(&env->ui->dlg, "Close");
    CHECK(close_btn != NULL);
    click_hit(env, close_btn);
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);
    CHECK(st->artwork_cache.entry_count > 0);
}

static void test_playback_resume(radio_test_env *env) {
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    mzt_dialogs_open(env->ui, MZT_DLG_PLAYBACK_RESUME, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Resume"));
    CHECK(frame_has_text(&frame, "Saved queues"));
    CHECK(frame_has_text(&frame, "Applies immediately"));
    CHECK(!frame_has_text(&frame, "Saved on OK"));
    CHECK(!frame_has_text(&frame, "Unsaved, click OK"));
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "OK") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Cancel") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Resume now") != NULL);
    (void)render_and_audit(env, 420, 340, &frame);
    (void)render_and_audit(env, 1280, 720, &frame);

    int toggle_count = 0;
    float max_btn_x = -1.0f;
    const char *rightmost = "";
    for (int i = 0; i < env->ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &env->ui->dlg.hits[i];
        if (h->kind == MZT_DHIT_TOGGLE) {
            toggle_count++;
        } else if ((h->kind == MZT_DHIT_BTN || h->kind == MZT_DHIT_CLOSE) &&
                   h->rect.y >= env->ui->dlg.body_rect.y + env->ui->dlg.body_rect.height &&
                   h->rect.x > max_btn_x) {
            max_btn_x = h->rect.x;
            rightmost = h->label;
        }
    }
    CHECK(toggle_count == 4);
    CHECK(strcmp(rightmost, "Close") == 0);

    const bool save0 = st->playback_resume.save_position;
    const bool restore0 = st->playback_resume.restore_state;
    const int limit0 = env->ui->dlg.resume_limits[0];
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Save current track position"));
    CHECK(env->ui->dlg.active == MZT_DLG_PLAYBACK_RESUME);
    CHECK(st->playback_resume.save_position == !save0 && !env->ui->dlg.resume_draft_dirty);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Restore playback state on startup"));
    CHECK(st->playback_resume.restore_state == !restore0 && !env->ui->dlg.resume_draft_dirty);

    const mzt_dlg_hit *inc = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit");
    CHECK(inc != NULL);
    click_hit(env, inc);
    CHECK(env->ui->dlg.resume_limits[0] == limit0 + 1 && !env->ui->dlg.resume_draft_dirty);
    CHECK(st->playback_resume.queue_limits[0] == limit0 + 1);

    const mzt_dlg_hit *unlim = find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Unlimited saved queues");
    CHECK(unlim != NULL);
    click_hit(env, unlim);
    CHECK(env->ui->dlg.resume_unlimited[0] && st->playback_resume.queue_unlimited[0]);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit") == NULL);

    mzt_dialogs_close(env->ui, NULL);
    mzt_dialogs_open(env->ui, MZT_DLG_PLAYBACK_RESUME, env->ipc, NULL);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.resume_save_pos == !save0);
    CHECK(env->ui->dlg.resume_restore_startup == !restore0);
    CHECK(env->ui->dlg.resume_unlimited[0]);
    CHECK(env->ui->dlg.resume_limits[0] == limit0 + 1);
    CHECK(st->playback_resume.available);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Save current track position"));
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Restore playback state on startup"));
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Unlimited saved queues"));
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Decrease Saved queue limit"));
    CHECK(st->playback_resume.queue_limits[0] == limit0 && !st->playback_resume.queue_unlimited[0]);

    mzt_dialogs_close(env->ui, NULL);
}

static void test_audio_analysis(radio_test_env *env) {
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    mzt_dialogs_open(env->ui, MZT_DLG_AUDIO_ANALYSIS, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Analysis status"));
    CHECK(frame_has_text(&frame, "Run profile"));
    CHECK(frame_has_text(&frame, "Applies to next run"));
    CHECK(frame_has_text(&frame, "Semantic features"));
    CHECK(frame_has_text(&frame, "Applies immediately"));
    CHECK(find_footer_close(&env->ui->dlg, "Close") != NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "OK") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Cancel") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Start Analysis") != NULL);

    const mzt_dlg_hit *balanced = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Balanced");
    const mzt_dlg_hit *turbo = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Turbo");
    CHECK(balanced != NULL && turbo != NULL);
    click_hit(env, balanced);
    CHECK(env->ui->dlg.analysis_power == 1 && !st->analysis_status.running);
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Turbo"));
    CHECK(env->ui->dlg.analysis_power == 2 && !st->analysis_status.running);

    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);
    mzt_dialogs_open(env->ui, MZT_DLG_AUDIO_ANALYSIS, env->ipc, NULL);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.analysis_power == 2);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Background"));
    CHECK(env->ui->dlg.analysis_power == 0);

    (void)render_and_audit(env, 680, 520, &frame);
    (void)render_and_audit(env, 420, 340, &frame);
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

static void wire_push(int peer, mzt_ipc *ipc, const char *line) {
    CHECK(dprintf(peer, "%s\n", line) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static uint64_t wire_drain(int peer, mzt_ipc *ipc, const char *wanted, char *out, size_t cap) {
    (void)mzt_ipc_poll(ipc, 0);
    if (out != NULL && cap > 0U) {
        out[0] = '\0';
    }
    uint64_t found_id = 0U;
    size_t used = 0U;
    for (;;) {
        char line[8192];
        ssize_t got = recv(peer, line, 1, MSG_DONTWAIT);
        if (got != 1) {
            break;
        }
        size_t n = 1U;
        while (line[n - 1U] != '\n') {
            CHECK(n < sizeof(line) - 1U);
            CHECK(recv(peer, line + n, 1, MSG_DONTWAIT) == 1);
            n++;
        }
        line[n] = '\0';
        if (out != NULL && used + n < cap) {
            memcpy(out + used, line, n + 1U);
            used += n;
        }
        mzt_json *req = mzt_json_parse(line, n);
        CHECK(req != NULL);
        const char *cmd = mzt_json_str(mzt_json_get(req, "command"), "");
        if (wanted != NULL && strcmp(cmd, wanted) == 0) {
            found_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0U);
        }
        mzt_json_free(req);
    }
    return found_id;
}

static void wire_reply_ok(int peer, mzt_ipc *ipc, uint64_t req_id, const char *body) {
    CHECK(req_id != 0U);
    CHECK(dprintf(peer, "{\"ok\":true,\"request_id\":%llu,%s}\n", (unsigned long long)req_id, body) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static void wire_reply_err(int peer, mzt_ipc *ipc, uint64_t req_id, const char *error) {
    CHECK(req_id != 0U);
    CHECK(dprintf(peer, "{\"ok\":false,\"request_id\":%llu,\"error\":\"%s\"}\n",
                  (unsigned long long)req_id, error) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static void test_preferences_wire_artwork(radio_test_env *env, int peer) {
    umber_frame frame = {0};
    char wire[8192];
    mzt_dialogs_open(env->ui, MZT_DLG_ARTWORK_CACHE, env->ipc, NULL);
    uint64_t st0 = wire_drain(peer, env->ipc, "artwork-cache-status", wire, sizeof(wire));
    wire_reply_ok(peer, env->ipc, st0,
                  "\"persistent\":true,\"entry_count\":12,\"disk_bytes\":10485760,"
                  "\"user_budget_bytes\":536870912,\"recommended_budget_bytes\":536870912");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.art_budget_mib == 512);

    mzt_dialogs_open(env->ui, MZT_DLG_ARTWORK_CACHE, env->ipc, NULL);
    uint64_t stale_st = wire_drain(peer, env->ipc, "artwork-cache-status", wire, sizeof(wire));
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Cache budget"));
    uint64_t mut_id = wire_drain(peer, env->ipc, "artwork-cache-set-budget", wire, sizeof(wire));
    CHECK(mut_id != 0U && strstr(wire, "\"budget_bytes\":603979776") != NULL);
    CHECK(env->ui->dlg.active == MZT_DLG_ARTWORK_CACHE && env->ui->dlg.art_budget_mib == 576);

    wire_reply_ok(peer, env->ipc, stale_st,
                  "\"persistent\":true,\"entry_count\":12,\"disk_bytes\":10485760,"
                  "\"user_budget_bytes\":536870912,\"recommended_budget_bytes\":536870912");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.art_budget_mib == 576);

    wire_reply_err(peer, env->ipc, mut_id, "Cache budget write failed");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.art_budget_mib == 512);
    CHECK(frame_has_text(&frame, "Cache budget write failed"));
    uint64_t heal_st = wire_drain(peer, env->ipc, "artwork-cache-status", wire, sizeof(wire));
    wire_reply_ok(peer, env->ipc, heal_st,
                  "\"persistent\":true,\"entry_count\":12,\"disk_bytes\":10485760,"
                  "\"user_budget_bytes\":536870912,\"recommended_budget_bytes\":536870912");

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Clear Cache"));
    uint64_t clr_id = wire_drain(peer, env->ipc, "artwork-cache-clear", wire, sizeof(wire));
    CHECK(clr_id != 0U && env->ui->dlg.active == MZT_DLG_ARTWORK_CACHE);
    wire_reply_ok(peer, env->ipc, clr_id, "\"disk_bytes\":0,\"entry_count\":0");
    (void)wire_drain(peer, env->ipc, NULL, NULL, 0U);
    mzt_dialogs_close(env->ui, NULL);
}

static void test_preferences_wire_resume(radio_test_env *env, int peer) {
    umber_frame frame = {0};
    char wire[8192];
    mzt_dialogs_open(env->ui, MZT_DLG_PLAYBACK_RESUME, env->ipc, NULL);
    uint64_t st0 = wire_drain(peer, env->ipc, "playback-resume-status", wire, sizeof(wire));
    wire_reply_ok(peer, env->ipc, st0,
                  "\"available\":true,\"title\":\"Track A\",\"save_position\":true,\"restore_state\":true,"
                  "\"saved_queue_unlimited\":false,\"radio_saved_queue_unlimited\":false,"
                  "\"saved_queue_limit\":15,\"radio_saved_queue_limit\":15");
    (void)render_and_audit(env, 1280, 720, &frame);

    mzt_dialogs_open(env->ui, MZT_DLG_PLAYBACK_RESUME, env->ipc, NULL);
    uint64_t stale_st = wire_drain(peer, env->ipc, "playback-resume-status", wire, sizeof(wire));
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit"));
    uint64_t op1 = wire_drain(peer, env->ipc, "playback-resume-apply", wire, sizeof(wire));
    CHECK(op1 != 0U && strstr(wire, "\"saved_queue_limit\":16") != NULL);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit"));
    uint64_t op2 = wire_drain(peer, env->ipc, "playback-resume-apply", wire, sizeof(wire));
    CHECK(op2 != 0U && strstr(wire, "\"saved_queue_limit\":17") != NULL);

    wire_reply_ok(peer, env->ipc, stale_st,
                  "\"available\":true,\"save_position\":true,\"restore_state\":true,"
                  "\"saved_queue_unlimited\":false,\"radio_saved_queue_unlimited\":false,"
                  "\"saved_queue_limit\":15,\"radio_saved_queue_limit\":15");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.resume_limits[0] == 17);

    wire_reply_ok(peer, env->ipc, op1,
                  "\"action\":\"settings\",\"save_position\":true,\"restore_state\":true,"
                  "\"saved_queue_unlimited\":false,\"radio_saved_queue_unlimited\":false,"
                  "\"saved_queue_limit\":16,\"radio_saved_queue_limit\":15");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.resume_limits[0] == 17);

    wire_reply_err(peer, env->ipc, op2, "Resume settings rejected");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.resume_limits[0] == 16);
    CHECK(frame_has_text(&frame, "Resume settings rejected"));

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Resume now"));
    uint64_t res_id = wire_drain(peer, env->ipc, "playback-resume-apply", wire, sizeof(wire));
    CHECK(res_id != 0U && strstr(wire, "\"action\":\"resume\"") != NULL);
    CHECK(env->ui->dlg.active == MZT_DLG_NONE);
    wire_reply_ok(peer, env->ipc, res_id, "\"action\":\"resume\",\"available\":false");
}

static void test_preferences_wire_analysis(radio_test_env *env, int peer) {
    umber_frame frame = {0};
    char wire[8192];
    mzt_dialogs_open(env->ui, MZT_DLG_AUDIO_ANALYSIS, env->ipc, NULL);
    uint64_t sem0 = wire_drain(peer, env->ipc, "analysis-semantic-config", wire, sizeof(wire));
    CHECK(sem0 != 0U && strstr(wire, "semantic-provider-status") == NULL);
    wire_reply_ok(peer, env->ipc, sem0, "\"enabled\":false,\"provider_path\":\"/usr/bin/prov-a\"");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.analysis_semantic_loaded && !env->ui->dlg.analysis_semantic_enabled);
    CHECK(strcmp(p6_text_input_text(&env->ui->dlg.inputs[0]), "/usr/bin/prov-a") == 0);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Generate semantic/audio-similarity features"));
    uint64_t tog_id = wire_drain(peer, env->ipc, "analysis-semantic-config", wire, sizeof(wire));
    CHECK(tog_id != 0U && strstr(wire, "\"enabled\":true") != NULL);
    CHECK(env->ui->dlg.active == MZT_DLG_AUDIO_ANALYSIS);
    wire_reply_ok(peer, env->ipc, tog_id, "\"enabled\":true,\"provider_path\":\"/usr/bin/prov-a\"");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.analysis_semantic_enabled);

    const mzt_dlg_hit *inp = find_hit(&env->ui->dlg, MZT_DHIT_TEXT_INPUT, "Semantic provider executable path");
    CHECK(inp != NULL);
    click_hit(env, inp);
    CHECK(mzt_dialogs_handle_text_input(env->ui, "-edit", 5U));
    CHECK(wire_drain(peer, env->ipc, "analysis-semantic-config", wire, sizeof(wire)) == 0U);
    CHECK(mzt_dialogs_handle_pointer_down(env->ui, env->ui->dlg.card_rect.x + 2.0f,
                                          env->ui->dlg.card_rect.y + 2.0f, env->ipc, NULL));
    CHECK(!env->ui->dlg.inputs[0].focused);
    CHECK(wire_drain(peer, env->ipc, "analysis-semantic-config", wire, sizeof(wire)) == 0U);
    click_hit(env, inp);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_AUDIO_ANALYSIS);
    CHECK(strcmp(p6_text_input_text(&env->ui->dlg.inputs[0]), "/usr/bin/prov-a") == 0);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Set provider"));
    CHECK(wire_drain(peer, env->ipc, "analysis-semantic-config", wire, sizeof(wire)) == 0U);

    (void)p6_text_input_set_text(&env->ui->dlg.inputs[0], "/missing-provider");
    env->ui->dlg.analysis_provider_dirty = true;
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Set provider"));
    uint64_t bad_id = wire_drain(peer, env->ipc, "analysis-semantic-config", wire, sizeof(wire));
    CHECK(bad_id != 0U && strstr(wire, "semantic-provider-status") == NULL);
    wire_reply_err(peer, env->ipc, bad_id, "Choose an executable semantic provider");
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.analysis_semantic_enabled);
    CHECK(strcmp(env->ui->dlg.analysis_provider_path, "/usr/bin/prov-a") == 0);
    CHECK(frame_has_text(&frame, "Choose an executable semantic provider"));

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Check provider"));
    uint64_t chk_id = wire_drain(peer, env->ipc, "semantic-provider-status", wire, sizeof(wire));
    CHECK(chk_id != 0U);
    wire_reply_ok(peer, env->ipc, chk_id, "\"provider\":{\"available\":true}");
    mzt_dialogs_close(env->ui, NULL);
}

static void test_preferences_wire_suite(mzt_renderer *renderer, mzt_access *access, const mzt_paths *paths) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    radio_test_env env = {
        .renderer = renderer,
        .ui = mzt_ui_create(mzt_renderer_measure_core(renderer)),
        .ipc = mzt_ipc_create(),
        .access = access,
    };
    CHECK(env.ui != NULL && env.ipc != NULL);
    CHECK(mzt_ipc_attach_socket(env.ipc, pair[0]));
    (void)wire_drain(pair[1], env.ipc, NULL, NULL, 0U);
    wire_push(pair[1], env.ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    wire_push(pair[1], env.ipc, "{\"ok\":true,\"subscribed\":true}");
    wire_push(pair[1], env.ipc, "{\"ok\":true}");
    wire_push(pair[1], env.ipc, "{\"ok\":true,\"tracks\":[]}");
    wire_push(pair[1], env.ipc, "{\"ok\":true}");
    mzt_ui_set_paths(env.ui, paths);
    mzt_ui_attach_renderer(env.ui, renderer);
    mzt_ui_apply_preset(env.ui, MZT_PRESET_CLASSIC, true);
    env.ui->theme = mzt_theme_get(MZT_THEME_LIGHT);

    test_preferences_wire_artwork(&env, pair[1]);
    test_preferences_wire_resume(&env, pair[1]);
    test_preferences_wire_analysis(&env, pair[1]);

    mzt_ipc_destroy(env.ipc);
    close(pair[1]);
    mzt_ui_destroy(env.ui);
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
    test_preferences_wire_suite(env.renderer, env.access, &paths);

    mzt_access_destroy(env.access);
    mzt_ui_destroy(env.ui);
    mzt_ipc_destroy(env.ipc);
    mzt_renderer_destroy(env.renderer);
    puts("test_umber_radio_editors: PASS");
    return 0;
}
