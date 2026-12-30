#include "json.h"
#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <poll.h>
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
    CHECK(env->ui->dlg.art_budget_mib == 64);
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
    CHECK(env->ui->dlg.art_budget_mib == 0);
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
    CHECK(st->playback_resume.save_position == !save0);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Restore playback state on startup"));
    CHECK(st->playback_resume.restore_state == !restore0);

    const mzt_dlg_hit *inc = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Saved queue limit");
    CHECK(inc != NULL);
    click_hit(env, inc);
    CHECK(env->ui->dlg.resume_limits[0] == limit0 + 1);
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

static bool radio_peer_drain(int peer, mzt_ipc *ipc, char *out, size_t out_cap) {
    if (out != NULL && out_cap > 0U) out[0] = '\0';
    size_t used = 0U;
    for (int iter = 0; iter < 8; ++iter) {
        (void)mzt_ipc_poll(ipc, 0);
        struct pollfd pfd = {.fd = peer, .events = POLLIN};
        if (poll(&pfd, 1, 5) <= 0) break;
        char chunk[1024];
        ssize_t n = recv(peer, chunk, sizeof(chunk) - 1U, MSG_DONTWAIT);
        if (n <= 0) break;
        if (out != NULL && out_cap > 1U) {
            size_t avail = out_cap - 1U - used;
            size_t copy = (size_t)n < avail ? (size_t)n : avail;
            memcpy(out + used, chunk, copy);
            used += copy;
            out[used] = '\0';
        }
    }
    return used > 0U;
}

static mzt_json *radio_peer_find_nth(const char *wire, const char *command, int nth) {
    if (wire == NULL || command == NULL) return NULL;
    int seen = 0;
    const char *line = wire;
    while (*line != '\0') {
        const char *nl = strchr(line, '\n');
        size_t len = nl != NULL ? (size_t)(nl - line) : strlen(line);
        if (len > 0U) {
            mzt_json *obj = mzt_json_parse(line, len);
            if (obj != NULL) {
                const char *cmd = mzt_json_str(mzt_json_get(obj, "command"), "");
                if (strcmp(cmd, command) == 0) {
                    if (seen == nth) return obj;
                    seen++;
                }
                mzt_json_free(obj);
            }
        }
        if (nl == NULL) break;
        line = nl + 1;
    }
    return NULL;
}

static bool radio_peer_reply(int peer, mzt_ipc *ipc, uint64_t req_id, const char *body) {
    char buf[2048];
    int n = snprintf(buf, sizeof(buf), "{\"request_id\":%llu,%s}\n", (unsigned long long)req_id, body);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    if (send(peer, buf, (size_t)n, MSG_NOSIGNAL) != (ssize_t)n) return false;
    for (int i = 0; i < 6; ++i) {
        (void)mzt_ipc_poll(ipc, 5);
    }
    return true;
}

static int radio_peer_connect(mzt_ipc *ipc) {
    int pair[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    char wire[4096];
    CHECK(radio_peer_drain(pair[1], ipc, wire, sizeof(wire)));
    mzt_json *hello = radio_peer_find_nth(wire, "hello", 0);
    CHECK(hello != NULL);
    uint64_t hello_id = mzt_json_u64(mzt_json_get(hello, "request_id"), 0ULL);
    mzt_json_free(hello);
    CHECK(hello_id > 0ULL);
    CHECK(radio_peer_reply(pair[1], ipc, hello_id,
        "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"v2_capabilities\":[\"radio\"]"));
    (void)radio_peer_drain(pair[1], ipc, wire, sizeof(wire));
    return pair[1];
}

static void click_combo_row(radio_test_env *env, const mzt_dlg_hit *combo_hit, int row) {
    click_hit(env, combo_hit);
    CHECK(env->ui->dlg.combo.open && row >= 0 && row < env->ui->dlg.combo.count);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    const gishur_box *r = &env->ui->dlg.combo.rect;
    CHECK(mzt_dialogs_handle_pointer_down(
        env->ui, r->x + r->width * 0.5f, r->y + 4.0f + ((float)row + 0.5f) * 26.0f, env->ipc, NULL));
    CHECK(!env->ui->dlg.combo.open);
}

static void test_radio_custom(radio_test_env *env) {
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    mzt_dialogs_open(env->ui, MZT_DLG_RADIO_CUSTOM, env->ipc, NULL);
    umber_frame frame = {0};
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(frame_has_text(&frame, "Profile & session"));
    CHECK(frame_has_text(&frame, "Session tuning"));
    CHECK(frame_has_text(&frame, "Shuffle mix"));
    CHECK(frame_has_text(&frame, "Track scoring weights"));
    CHECK(frame_has_text(&frame, "Session decay"));
    CHECK(frame_has_text(&frame, "Browse import..."));
    CHECK(!frame_has_text(&frame, "Saved on Apply"));
    CHECK(!frame_has_text(&frame, "Unsaved, click Apply"));
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Apply") == NULL);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_CLOSE, "Close") != NULL);
    CHECK(env->ui->dlg.max_scroll > 0.0);

    env->ui->dlg.scroll_y = 220.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *inc_expl = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Exploration");
    CHECK(inc_expl != NULL);
    int expl_before = env->ui->dlg.radio_exploration;
    click_hit(env, inc_expl);
    CHECK(env->ui->dlg.active == MZT_DLG_RADIO_CUSTOM);
    CHECK(env->ui->dlg.radio_exploration == expl_before + 5);
    CHECK(st->radio_cfg.exploration == expl_before + 5);

    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Batch size"));
    CHECK(env->ui->dlg.radio_batch_size == 21 && st->radio_cfg.batch_size == 21);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Refill threshold"));
    CHECK(env->ui->dlg.radio_refill_threshold == 6 && st->radio_cfg.refill_threshold == 6);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_TOGGLE, "Adventurous picks"));
    CHECK(env->ui->dlg.radio_adventurous && st->radio_cfg.adventurous);
    const mzt_dlg_hit *anchor_cmb = find_hit(&env->ui->dlg, MZT_DHIT_COMBO, "Stay near the start");
    CHECK(anchor_cmb != NULL);
    click_combo_row(env, anchor_cmb, 1);
    CHECK(env->ui->dlg.radio_anchor_idx == 1 && strcmp(st->radio_cfg.anchor_mode, "drift") == 0);

    env->ui->dlg.scroll_y = 460.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    int lib_before = env->ui->dlg.library_shuffle_percent;
    int rad_before = env->ui->dlg.radio_shuffle_percent;
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Library shuffle"));
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Decrease Radio shuffle"));
    CHECK(env->ui->dlg.active == MZT_DLG_RADIO_CUSTOM);
    CHECK(env->ui->dlg.library_shuffle_percent == lib_before + 5 && st->library_shuffle_percent == lib_before + 5);
    CHECK(env->ui->dlg.radio_shuffle_percent == rad_before - 5 && st->radio_shuffle_percent == rad_before - 5);

    mzt_dialogs_close(env->ui, NULL);
    mzt_dialogs_open(env->ui, MZT_DLG_RADIO_CUSTOM, env->ipc, NULL);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.radio_exploration == expl_before + 5);
    CHECK(env->ui->dlg.radio_batch_size == 21 && env->ui->dlg.radio_refill_threshold == 6);
    CHECK(env->ui->dlg.radio_anchor_idx == 1 && env->ui->dlg.radio_adventurous);
    CHECK(env->ui->dlg.library_shuffle_percent == lib_before + 5);
    CHECK(env->ui->dlg.radio_shuffle_percent == rad_before - 5);

    const mzt_dlg_hit *prof_cmb = find_hit(&env->ui->dlg, MZT_DHIT_COMBO, "Balanced");
    CHECK(prof_cmb != NULL);
    click_combo_row(env, prof_cmb, 1);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(strcmp(st->radio_cfg.active_profile, "Discovery") == 0);
    CHECK(env->ui->dlg.radio_exploration == 75 && env->ui->dlg.radio_batch_size == 25);
    const mzt_dlg_hit *disc_cmb = find_hit(&env->ui->dlg, MZT_DHIT_COMBO, "Discovery");
    CHECK(disc_cmb != NULL);
    click_combo_row(env, disc_cmb, 0);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(strcmp(st->radio_cfg.active_profile, "Balanced") == 0);

    const mzt_dlg_hit *reset = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Reset to Default");
    CHECK(reset != NULL);
    click_hit(env, reset);
    CHECK(env->ui->dlg.active == MZT_DLG_RADIO_CUSTOM);
    CHECK(env->ui->dlg.radio_exploration == 40 && st->radio_cfg.exploration == 40);
    CHECK(env->ui->dlg.radio_batch_size == 20 && st->radio_cfg.batch_size == 20);
    CHECK(env->ui->dlg.radio_refill_threshold == 5 && st->radio_cfg.refill_threshold == 5);
    CHECK(env->ui->dlg.radio_anchor_idx == 0 && strcmp(st->radio_cfg.anchor_mode, "seed") == 0);
    CHECK(!env->ui->dlg.radio_adventurous && !st->radio_cfg.adventurous);
    CHECK(mzt_ipc_shuffle_percent(env->ipc, lib_before, rad_before));

    (void)render_and_audit(env, 680, 520, &frame);
    (void)render_and_audit(env, 480, 420, &frame);
    mzt_dialogs_close(env->ui, NULL);
}

static void test_radio_wire_tuning_and_shuffle(radio_test_env *env, int peer) {
    char wire[8192];
    umber_frame frame = {0};
    env->ui->dlg.scroll_y = 220.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *inc_expl = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Exploration");
    CHECK(inc_expl != NULL);
    click_hit(env, inc_expl);
    click_hit(env, inc_expl);
    CHECK(env->ui->dlg.radio_exploration == 50);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *cfg0 = radio_peer_find_nth(wire, "radio-config-set", 0);
    mzt_json *cfg1 = radio_peer_find_nth(wire, "radio-config-set", 1);
    CHECK(cfg0 != NULL && cfg1 != NULL);
    CHECK(mzt_json_i64(mzt_json_get(mzt_json_get(cfg0, "args"), "exploration"), 0) == 45);
    CHECK(mzt_json_bool(mzt_json_get(mzt_json_get(cfg0, "args"), "persist"), false));
    CHECK(mzt_json_i64(mzt_json_get(mzt_json_get(cfg1, "args"), "exploration"), 0) == 50);
    uint64_t cfg0_id = mzt_json_u64(mzt_json_get(cfg0, "request_id"), 0ULL);
    uint64_t cfg1_id = mzt_json_u64(mzt_json_get(cfg1, "request_id"), 0ULL);
    mzt_json_free(cfg0);
    mzt_json_free(cfg1);
    CHECK(radio_peer_reply(peer, env->ipc, cfg0_id,
        "\"ok\":true,\"exploration\":45,\"batch_size\":20,\"refill_threshold\":5,\"anchor_mode\":\"seed\",\"adventurous\":false"));
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.radio_exploration == 50);
    CHECK(radio_peer_reply(peer, env->ipc, cfg1_id,
        "\"ok\":true,\"exploration\":50,\"batch_size\":20,\"refill_threshold\":5,\"anchor_mode\":\"seed\",\"adventurous\":false"));
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.radio_exploration == 50 && !env->ui->dlg.radio_tuning_pending);
    (void)radio_peer_drain(peer, env->ipc, wire, sizeof(wire));

    env->ui->dlg.scroll_y = 460.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *inc_lib = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Library shuffle");
    CHECK(inc_lib != NULL);
    click_hit(env, inc_lib);
    click_hit(env, inc_lib);
    CHECK(env->ui->dlg.library_shuffle_percent == 30);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *sh0 = radio_peer_find_nth(wire, "shuffle-percent", 0);
    mzt_json *sh1 = radio_peer_find_nth(wire, "shuffle-percent", 1);
    CHECK(sh0 != NULL && sh1 != NULL);
    CHECK(mzt_json_i64(mzt_json_get(mzt_json_get(sh0, "args"), "library_percent"), 0) == 25);
    CHECK(mzt_json_i64(mzt_json_get(mzt_json_get(sh1, "args"), "library_percent"), 0) == 30);
    uint64_t sh0_id = mzt_json_u64(mzt_json_get(sh0, "request_id"), 0ULL);
    uint64_t sh1_id = mzt_json_u64(mzt_json_get(sh1, "request_id"), 0ULL);
    mzt_json_free(sh0);
    mzt_json_free(sh1);
    CHECK(radio_peer_reply(peer, env->ipc, sh0_id,
        "\"ok\":true,\"status\":{\"library_shuffle_percent\":25,\"radio_shuffle_percent\":80}"));
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.library_shuffle_percent == 30);
    CHECK(radio_peer_reply(peer, env->ipc, sh1_id,
        "\"ok\":true,\"status\":{\"library_shuffle_percent\":30,\"radio_shuffle_percent\":80}"));
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.library_shuffle_percent == 30 && !env->ui->dlg.shuffle_write_pending);
}

static void test_radio_wire_weights_and_decay(radio_test_env *env, int peer, const char *profiles_v2) {
    char wire[8192];
    umber_frame frame = {0};
    env->ui->dlg.scroll_y = 620.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *nov_row = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Novelty");
    CHECK(nov_row != NULL);
    click_hit(env, nov_row);
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(env->ui->dlg.workflow_row == 0 && env->ui->dlg.inputs[2].focused);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Set weight") == NULL);
    CHECK(mzt_dialogs_handle_text_input(env->ui, "9", 1U));
    CHECK(!radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_RADIO_CUSTOM && env->ui->dlg.workflow_row == -1);
    CHECK(!env->ui->dlg.inputs[2].focused);
    CHECK(!radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));

    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Novelty"));
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_RETURN, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.workflow_row == -1);
    CHECK(!radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));

    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Novelty"));
    (void)p6_text_input_set_text(&env->ui->dlg.inputs[2], "99");
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_RETURN, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.notice_is_error && env->ui->dlg.inputs[2].focused);
    CHECK(!radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));

    (void)p6_text_input_set_text(&env->ui->dlg.inputs[2], "3.25");
    CHECK(mzt_dialogs_handle_pointer_down(
        env->ui, env->ui->dlg.card_rect.x + 4.0f, env->ui->dlg.card_rect.y + 4.0f, env->ipc, NULL));
    CHECK(env->ui->dlg.workflow_row == -1 && !env->ui->dlg.inputs[2].focused);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *wcmd = radio_peer_find_nth(wire, "radio-profile-edit", 0);
    CHECK(wcmd != NULL);
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_get(wcmd, "args"), "expected_profile"), ""), "Default") == 0);
    double wv = mzt_json_num(mzt_json_get(mzt_json_get(mzt_json_get(wcmd, "args"), "weights"), "novelty"), 0.0);
    CHECK(wv > 3.24 && wv < 3.26);
    uint64_t wcmd_id = mzt_json_u64(mzt_json_get(wcmd, "request_id"), 0ULL);
    mzt_json_free(wcmd);
    CHECK(radio_peer_reply(peer, env->ipc, wcmd_id, profiles_v2));
    (void)mzt_dialogs_tick(env->ui, 0.0);
    (void)radio_peer_drain(peer, env->ipc, wire, sizeof(wire));

    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *inc_nov = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Novelty");
    CHECK(inc_nov != NULL);
    click_hit(env, inc_nov);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *wstep = radio_peer_find_nth(wire, "radio-profile-edit", 0);
    CHECK(wstep != NULL);
    double sv = mzt_json_num(mzt_json_get(mzt_json_get(mzt_json_get(wstep, "args"), "weights"), "novelty"), 0.0);
    CHECK(sv > 3.29 && sv < 3.31);
    uint64_t wstep_id = mzt_json_u64(mzt_json_get(wstep, "request_id"), 0ULL);
    mzt_json_free(wstep);
    CHECK(radio_peer_reply(peer, env->ipc, wstep_id, profiles_v2));
    (void)mzt_dialogs_tick(env->ui, 0.0);
    (void)radio_peer_drain(peer, env->ipc, wire, sizeof(wire));

    env->ui->dlg.scroll_y = env->ui->dlg.max_scroll;
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Linear"));
    CHECK(!radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Exponential"));
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *dcmd = radio_peer_find_nth(wire, "radio-profile-edit", 0);
    CHECK(dcmd != NULL);
    uint64_t dcmd_id = mzt_json_u64(mzt_json_get(dcmd, "request_id"), 0ULL);
    mzt_json_free(dcmd);
    CHECK(radio_peer_reply(peer, env->ipc, dcmd_id, profiles_v2));
    (void)mzt_dialogs_tick(env->ui, 0.0);
    (void)radio_peer_drain(peer, env->ipc, wire, sizeof(wire));
}

static void test_radio_wire_profiles_and_errors(radio_test_env *env, int peer) {
    char wire[8192];
    umber_frame frame = {0};
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);

    env->ui->dlg.scroll_y = 620.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Novelty"));
    (void)p6_text_input_set_text(&env->ui->dlg.inputs[2], "4.75");
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Undo"));
    CHECK(env->ui->dlg.workflow_row == -1 && !env->ui->dlg.inputs[2].focused);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *ucmd = radio_peer_find_nth(wire, "radio-profile-undo", 0);
    mzt_json *stale_edit = radio_peer_find_nth(wire, "radio-profile-edit", 0);
    CHECK(ucmd != NULL && stale_edit == NULL);
    mzt_json_free(ucmd);

    env->ui->dlg.scroll_y = 0.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    const mzt_dlg_hit *del_btn = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Delete...");
    CHECK(del_btn != NULL);
    click_hit(env, del_btn);
    CHECK(env->ui->dlg.radio_delete_pending);
    CHECK(!radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Confirm delete") != NULL);
    CHECK(mzt_dialogs_handle_key(env->ui, SDLK_ESCAPE, SDL_KMOD_NONE, env->ipc, NULL));
    CHECK(env->ui->dlg.active == MZT_DLG_RADIO_CUSTOM && !env->ui->dlg.radio_delete_pending);

    const mzt_dlg_hit *create_btn = find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Create");
    CHECK(create_btn != NULL);
    click_hit(env, create_btn);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *ccmd = radio_peer_find_nth(wire, "radio-profile-edit", 0);
    CHECK(ccmd != NULL);
    uint64_t ccmd_id = mzt_json_u64(mzt_json_get(ccmd, "request_id"), 0ULL);
    mzt_json_free(ccmd);
    CHECK(radio_peer_reply(peer, env->ipc, ccmd_id,
        "\"ok\":false,\"error\":\"Enter a profile name from 1 to 200 characters\",\"code\":\"invalid-request\""));
    (void)mzt_dialogs_tick(env->ui, 0.0);
    CHECK(env->ui->dlg.notice_is_error && strstr(env->ui->dlg.notice, "Enter a profile name") != NULL);

    env->ui->dlg.scroll_y = 220.0;
    (void)render_and_audit(env, 1280, 720, &frame);
    click_hit(env, find_hit(&env->ui->dlg, MZT_DHIT_BTN, "Increase Exploration"));
    CHECK(env->ui->dlg.radio_exploration == 55);
    CHECK(radio_peer_drain(peer, env->ipc, wire, sizeof(wire)));
    mzt_json *fail_cfg = radio_peer_find_nth(wire, "radio-config-set", 0);
    CHECK(fail_cfg != NULL);
    uint64_t fail_id = mzt_json_u64(mzt_json_get(fail_cfg, "request_id"), 0ULL);
    mzt_json_free(fail_cfg);
    CHECK(radio_peer_reply(peer, env->ipc, fail_id, "\"ok\":false,\"error\":\"Disk full\""));
    (void)render_and_audit(env, 1280, 720, &frame);
    CHECK(st->dialog_notice_is_error && env->ui->dlg.notice_is_error && env->ui->dlg.radio_exploration == 50);
}

static void test_radio_custom_wire(radio_test_env *env) {
    mzt_ipc *saved_ipc = env->ipc;
    mzt_ipc *wire_ipc = mzt_ipc_create();
    CHECK(wire_ipc != NULL);
    int peer = radio_peer_connect(wire_ipc);
    env->ipc = wire_ipc;

    mzt_dialogs_open(env->ui, MZT_DLG_RADIO_CUSTOM, wire_ipc, NULL);
    char wire[8192];
    CHECK(radio_peer_drain(peer, wire_ipc, wire, sizeof(wire)));
    mzt_json *list_cmd = radio_peer_find_nth(wire, "radio-profiles-list", 0);
    CHECK(list_cmd != NULL);
    uint64_t list_id = mzt_json_u64(mzt_json_get(list_cmd, "request_id"), 0ULL);
    mzt_json_free(list_cmd);
    const char *profiles_v1 =
        "\"ok\":true,\"active_profile\":\"Default\",\"exploration\":40,\"batch_size\":20,"
        "\"refill_threshold\":5,\"anchor_mode\":\"seed\",\"adventurous\":false,"
        "\"can_undo\":true,\"can_redo\":false,"
        "\"profiles\":["
            "{\"name\":\"Default\",\"active\":true,\"exploration\":40,\"batch_size\":20,"
            "\"refill_threshold\":5,\"anchor_mode\":\"seed\",\"adventurous\":false,"
            "\"weights\":{\"novelty\":2.3},\"session_decay\":{\"start_after\":6,\"curve\":\"linear\","
            "\"novelty_floor\":0.1,\"rating_floor\":0.2}},"
            "{\"name\":\"Focus\",\"active\":false,\"exploration\":20,\"batch_size\":15,"
            "\"refill_threshold\":4,\"anchor_mode\":\"artist\",\"adventurous\":false,"
            "\"weights\":{\"novelty\":1.0},\"session_decay\":{\"start_after\":5,\"curve\":\"linear\","
            "\"novelty_floor\":0.1,\"rating_floor\":0.2}}"
        "],"
        "\"weight_specs\":[{\"key\":\"novelty\",\"label\":\"Novelty\",\"minimum\":0,\"maximum\":8}]";
    CHECK(radio_peer_reply(peer, wire_ipc, list_id, profiles_v1));
    mzt_json *status_cmd = radio_peer_find_nth(wire, "radio-status", 0);
    if (status_cmd != NULL) {
        uint64_t sid = mzt_json_u64(mzt_json_get(status_cmd, "request_id"), 0ULL);
        mzt_json_free(status_cmd);
        CHECK(radio_peer_reply(peer, wire_ipc, sid,
            "\"ok\":true,\"exploration\":40,\"batch_size\":20,\"refill_threshold\":5,"
            "\"anchor_mode\":\"seed\",\"adventurous\":false"));
    }

    const char *profiles_v2 =
        "\"ok\":true,\"active_profile\":\"Default\",\"can_undo\":true,\"can_redo\":false,"
        "\"profiles\":["
            "{\"name\":\"Default\",\"active\":true,\"weights\":{\"novelty\":3.25},"
            "\"session_decay\":{\"start_after\":6,\"curve\":\"linear\",\"novelty_floor\":0.1,\"rating_floor\":0.2}},"
            "{\"name\":\"Focus\",\"active\":false,\"weights\":{\"novelty\":1.0},"
            "\"session_decay\":{\"start_after\":5,\"curve\":\"linear\",\"novelty_floor\":0.1,\"rating_floor\":0.2}}"
        "],"
        "\"weight_specs\":[{\"key\":\"novelty\",\"label\":\"Novelty\",\"minimum\":0,\"maximum\":8}]";
    test_radio_wire_tuning_and_shuffle(env, peer);
    test_radio_wire_weights_and_decay(env, peer, profiles_v2);
    test_radio_wire_profiles_and_errors(env, peer);

    mzt_dialogs_close(env->ui, NULL);
    close(peer);
    mzt_ipc_destroy(wire_ipc);
    env->ipc = saved_ipc;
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

static void test_preferences_wire_audio(radio_test_env *env, int peer) {
    const mzt_ipc_state *st = mzt_ipc_get_state(env->ipc);
    mzt_dialog_state *d = &env->ui->dlg;
    char wire[8192];
    mzt_dialogs_open(env->ui, MZT_DLG_PLAYBACK_PROFILE, env->ipc, NULL);
    uint64_t initial = wire_drain(peer, env->ipc, "audio-profile-status", wire, sizeof(wire));
    (void)render_and_audit(env, 1280, 720, NULL);
    CHECK(find_hit(d, MZT_DHIT_BTN, "Increase disk read-ahead") == NULL);
    wire_reply_ok(peer, env->ipc, initial,
                  "\"read_ahead_mb\":0,\"tooling_available\":true,"
                  "\"devices\":[{\"kind\":\"direct\",\"id\":\"unrelated\",\"held_by_pipewire\":false}]");
    (void)render_and_audit(env, 1280, 720, NULL);
    CHECK(find_hit(d, MZT_DHIT_BTN, "Release") == NULL);
    click_hit(env, find_hit(d, MZT_DHIT_BTN, "Increase disk read-ahead"));
    uint64_t one = wire_drain(peer, env->ipc, "audio-profile-set", wire, sizeof(wire));
    CHECK(strstr(wire, "\"read_ahead_mb\":16") && !strstr(wire, "audio-device-takeover"));
    (void)render_and_audit(env, 1280, 720, NULL);
    click_hit(env, find_hit(d, MZT_DHIT_BTN, "Increase disk read-ahead"));
    uint64_t two = wire_drain(peer, env->ipc, "audio-profile-set", wire, sizeof(wire));
    CHECK(strstr(wire, "\"read_ahead_mb\":32") && !strstr(wire, "audio-device-takeover"));
    wire_reply_ok(peer, env->ipc, two, "\"read_ahead_mb\":32");
    wire_reply_ok(peer, env->ipc, one, "\"read_ahead_mb\":16");
    (void)render_and_audit(env, 1280, 720, NULL);
    CHECK(d->audio_read_ahead_mb == 32 && st->audio_profile.read_ahead_mb == 32);
    click_hit(env, find_hit(d, MZT_DHIT_BTN, "Increase disk read-ahead"));
    uint64_t bad = wire_drain(peer, env->ipc, "audio-profile-set", wire, sizeof(wire));
    wire_reply_err(peer, env->ipc, bad, "Audio profile rejected");
    CHECK(!st->audio_profile.loaded);
    uint64_t refresh = wire_drain(peer, env->ipc, "audio-profile-status", wire, sizeof(wire));
    wire_reply_ok(peer, env->ipc, refresh, "\"read_ahead_mb\":32");
    (void)render_and_audit(env, 1280, 720, NULL);
    CHECK(d->audio_read_ahead_mb == 32 && st->audio_profile.loaded);
    CHECK(d->active == MZT_DLG_PLAYBACK_PROFILE);
    mzt_dialogs_close(env->ui, NULL);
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

    env->ui->dlg.scroll_y = env->ui->dlg.max_scroll;
    (void)render_and_audit(env, 1280, 720, &frame);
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

    test_preferences_wire_audio(&env, pair[1]);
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
    env.ui->theme = mzt_theme_get(MZT_THEME_LIGHT);
    test_radio_custom_wire(&env);

    mzt_access_destroy(env.access);
    mzt_ui_destroy(env.ui);
    mzt_ipc_destroy(env.ipc);
    mzt_renderer_destroy(env.renderer);
    puts("test_umber_radio_editors: PASS");
    return 0;
}
