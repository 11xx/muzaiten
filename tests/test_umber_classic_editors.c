#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "test_umber_classic_editors:%d: failed: %s\n", __LINE__, #cond); \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static int peer = -1;
static mzt_ipc *ipc;
static mzt_ui *ui;
static const mzt_ipc_state *state;
static mzt_renderer *renderer;
static mzt_access *accessibility;

static bool frame_has_text(const umber_frame *frame, const char *needle) {
    size_t nlen = strlen(needle);
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < nlen) {
            continue;
        }
        for (size_t off = 0U; off + nlen <= cmd->length; ++off) {
            if (memcmp(cmd->text + off, needle, nlen) == 0) {
                return true;
            }
        }
    }
    return false;
}

static void assert_dialog_geometry_clean(const umber_frame *frame, bool check_body_clips) {
    CHECK(!frame_has_text(frame, "\xE2\x80\x94"));
    const gishur_box cr = ui->dlg.card_rect;
    const gishur_box br = ui->dlg.body_rect;
    CHECK(ui->dlg.hit_count > 0);
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        const gishur_box a = ui->dlg.hits[i].rect;
        CHECK(a.x >= cr.x - 1.0f);
        CHECK(a.y >= cr.y - 1.0f);
        CHECK(a.x + a.width <= cr.x + cr.width + 1.0f);
        CHECK(a.y + a.height <= cr.y + cr.height + 1.0f);
        for (int j = i + 1; j < ui->dlg.hit_count; ++j) {
            const gishur_box b = ui->dlg.hits[j].rect;
            bool overlap = a.x < b.x + b.width - 0.5f && a.x + a.width > b.x + 0.5f &&
                           a.y < b.y + b.height - 0.5f && a.y + a.height > b.y + 0.5f;
            CHECK(!overlap);
        }
    }
    if (!check_body_clips) {
        return;
    }
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->clip == 0U || cmd->clip > frame->clip_count) {
            continue;
        }
        const int32_t *cl = &frame->clips[(size_t)(cmd->clip - 1U) * 4U];
        float cx0 = (float)cl[0];
        float cy0 = (float)cl[1];
        float cx1 = (float)(cl[0] + cl[2]);
        float cy1 = (float)(cl[1] + cl[3]);
        if (cx0 >= cr.x - 1.0f && cx1 <= cr.x + cr.width + 1.0f &&
            cy0 >= cr.y - 1.0f && cy1 <= cr.y + cr.height + 1.0f) {
            if (cy0 >= cr.y + cr.height - 44.0f && cy1 <= cr.y + cr.height) continue;
            if (cy1 <= br.y && cy0 < cr.y + 40.0f) continue;
            if (cy0 < br.y - 1.5f || cy1 > br.y + br.height + 1.5f)
                fprintf(stderr,"area %.0f..%.0f text %.*s in %.0f..%.0f\n", cy0,cy1,(int)cmd->length,cmd->text,br.y,br.y+br.height);
            CHECK(cy0 >= br.y - 1.5f);
            CHECK(cy1 <= br.y + br.height + 1.5f);
        }
    }
}

static void build_and_check(int w, int h, umber_frame *out_frame, bool check_body_clips) {
    CHECK(mzt_ui_build_frame(ui, w, h, state, renderer, out_frame));
    assert_dialog_geometry_clean(out_frame, check_body_clips);
    const ush_access_tree *tree = mzt_access_build(accessibility, ui, state, w, h, true);
    CHECK(tree != NULL && tree->count > 2U && (tree->nodes[1].flags & USH_ACCESS_MODAL));
}

static void click_hit(mzt_dlg_hit_kind kind, const char *label) {
    for (int i = ui->dlg.hit_count - 1; i >= 0; --i) {
        const mzt_dlg_hit *h = &ui->dlg.hits[i];
        if (h->kind != kind || strcmp(h->label, label) != 0) {
            continue;
        }
        SDL_Event ev = {
            .button = {
                .type = SDL_EVENT_MOUSE_BUTTON_DOWN,
                .button = SDL_BUTTON_LEFT,
                .clicks = 1,
                .x = h->rect.x + h->rect.width * 0.5f,
                .y = h->rect.y + h->rect.height * 0.5f,
            },
        };
        CHECK(mzt_ui_handle_event(ui, &ev, ipc, NULL));
        return;
    }
    fprintf(stderr, "Missing editor action %s (%d) in dialog %d\n",label,kind,ui->dlg.active);
    CHECK(0);
}

static void send_key(SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev = {
        .key = {
            .type = SDL_EVENT_KEY_DOWN,
            .key = key,
            .mod = mod,
            .down = true,
        },
    };
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void push_json(const char *line) {
    CHECK(dprintf(peer, "%s\n", line) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static uint64_t drain_command(const char *wanted, char *wire_out, size_t wire_cap) {
    (void)mzt_ipc_poll(ipc, 0);
    if (wire_out != NULL && wire_cap > 0U) {
        wire_out[0] = '\0';
    }
    uint64_t found_id = 0U;
    size_t used = 0U;
    for (;;) {
        char line[8192];
        size_t n = 0U;
        ssize_t got = recv(peer, line, 1, MSG_DONTWAIT);
        if (got != 1) {
            break;
        }
        n = 1U;
        while (line[n - 1U] != '\n') {
            CHECK(n < sizeof(line) - 1U);
            CHECK(recv(peer, line + n, 1, MSG_DONTWAIT) == 1);
            n++;
        }
        line[n] = '\0';
        if (wire_out != NULL && used + n < wire_cap) {
            memcpy(wire_out + used, line, n + 1U);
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

static void reply_id(uint64_t req_id, const char *body) {
    CHECK(req_id != 0U);
    CHECK(dprintf(peer, "{\"ok\":true,\"request_id\":%llu,%s}\n",
                  (unsigned long long)req_id, body) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static void test_source_dirs_editor(void) {
    umber_frame frame;
    mzt_dialogs_open(ui, MZT_DLG_SOURCE_DIRS, ipc, NULL);
    uint64_t list_id = drain_command("library-roots-list", NULL, 0U);
    reply_id(list_id,
             "\"roots\":["
             "{\"id\":1,\"name\":\"Main\",\"path\":\"/music\",\"scan_enabled\":true,\"library_enabled\":true},"
             "{\"id\":2,\"name\":\"Live\",\"path\":\"/music/live\",\"scan_enabled\":true,\"library_enabled\":true}"
             "]");
    push_json("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"scan_progress\"],"
              "\"active_jobs\":{\"scan_running\":false,\"scan_fill_paused\":true,"
              "\"scan_pending_fill_count\":42,\"scan_settling\":false}}");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Covered on rescan"));
    CHECK(frame_has_text(&frame, "Metadata fill paused (42 tracks remaining)"));
    CHECK(frame_has_text(&frame, "Resume Fill"));
    CHECK(frame_has_text(&frame, "Discard Pending"));

    /* Narrow Settings-body width and Dark theme must stay overlap-free. */
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_DARK);
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_LIGHT);

    /* Excluded directories tab pins header and input while scrolling. */
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TAB, "Excluded directories (11)");
    CHECK(ui->dlg.src_tab == 1);
    (void)drain_command(NULL, NULL, 0U);
    build_and_check(1280, 800, &frame, true);
    CHECK(ui->dlg.max_scroll > 0.0);
    gishur_box in0 = {0};
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        if (ui->dlg.hits[i].kind == MZT_DHIT_TEXT_INPUT && ui->dlg.hits[i].index == 1) {
            in0 = ui->dlg.hits[i].rect;
        }
    }
    ui->dlg.scroll_y = 60.0;
    build_and_check(1280, 800, &frame, true);
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        if (ui->dlg.hits[i].kind == MZT_DHIT_TEXT_INPUT && ui->dlg.hits[i].index == 1) {
            CHECK(fabsf(ui->dlg.hits[i].rect.y - in0.y) < 0.5f);
        }
    }
    push_json("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"scan_progress\"],"
              "\"active_jobs\":{\"scan_running\":false,\"scan_fill_paused\":false,"
              "\"scan_pending_fill_count\":0,\"scan_settling\":false}}");
    mzt_dialogs_close(ui, NULL);
}

static void ranking_click_indexed_hit(mzt_dlg_hit_kind kind, const char *label, int index) {
    for (int i = ui->dlg.hit_count - 1; i >= 0; --i) {
        const mzt_dlg_hit *h = &ui->dlg.hits[i];
        if (h->kind != kind || h->index != index || strcmp(h->label, label) != 0) {
            continue;
        }
        SDL_Event ev = {
            .button = {
                .type = SDL_EVENT_MOUSE_BUTTON_DOWN,
                .button = SDL_BUTTON_LEFT,
                .clicks = 1,
                .x = h->rect.x + h->rect.width * 0.5f,
                .y = h->rect.y + h->rect.height * 0.5f,
            },
        };
        CHECK(mzt_ui_handle_event(ui, &ev, ipc, NULL));
        return;
    }
    fprintf(stderr, "Missing ranking hit %s (%d, idx=%d)\n", label, kind, index);
    CHECK(0);
}

static void ranking_send_text(const char *text) {
    SDL_Event ev = {
        .text = {
            .type = SDL_EVENT_TEXT_INPUT,
            .text = text,
        },
    };
    CHECK(mzt_ui_handle_event(ui, &ev, ipc, NULL));
}

static void ranking_reply_error(uint64_t req_id, const char *error) {
    CHECK(req_id != 0U);
    CHECK(dprintf(peer, "{\"ok\":false,\"request_id\":%llu,\"error\":\"%s\"}\n",
                  (unsigned long long)req_id, error) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static void test_ranking_dir_and_validation(void) {
    umber_frame frame;
    char wire[8192];

    /* Typed directory edits: no intermediate write, Escape reverts without closing, Enter and blur commit. */
    click_hit(MZT_DHIT_BTN, "Edit");
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    build_and_check(1280, 800, &frame, true);
    ranking_send_text("/tmp");
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_RANKING && ui->dlg.rank_selected_idx == -1);
    CHECK(strcmp(ui->dlg.ranking_draft.rules[1].param, "/music/preferred") == 0);
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Edit");
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Edit");
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[0], " /music/flac "));
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    uint64_t set3 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set3 != 0U && strstr(wire, "\"param\":\"/music/flac\"") != NULL);
    reply_id(set3,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":false,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/flac\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Preferred directory: /music/flac"));

    click_hit(MZT_DHIT_BTN, "Edit");
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[0], "/music/vinyl"));
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TEXT_INPUT, "Glob pattern");
    uint64_t set_blur = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set_blur != 0U && strstr(wire, "\"param\":\"/music/vinyl\"") != NULL);
    reply_id(set_blur,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":false,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/vinyl\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Preferred directory: /music/vinyl"));

    /* Whole-draft validation blocks sending while any preferredDirectory path is empty. */
    click_hit(MZT_DHIT_COMBO, "Relevance");
    send_key(SDLK_DOWN, SDL_KMOD_NONE);
    send_key(SDLK_DOWN, SDL_KMOD_NONE);
    CHECK(!strcmp(ui->dlg.combo.labels[ui->dlg.combo.hover_idx], "Preferred directory"));
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Add criterion");
    CHECK(ui->dlg.ranking_draft.rule_count == 3U);
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TOGGLE, "Relevance");
    CHECK(ui->dlg.ranking_draft.rules[0].enabled);
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Enter a directory path for Preferred directory."));

    ranking_click_indexed_hit(MZT_DHIT_BTN, "Remove", 2);
    CHECK(ui->dlg.ranking_draft.rule_count == 2U);
    uint64_t set4 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set4 != 0U && strstr(wire, "\"enabled\":true") != NULL);
    reply_id(set4,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/vinyl\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
}

static void test_ranking_excludes_and_recovery(void) {
    umber_frame frame;
    char wire[8192];

    /* Explicit Add/Remove for typed exclusion patterns; Escape reverts text, blank input rejected without IPC. */
    click_hit(MZT_DHIT_TEXT_INPUT, "Glob pattern");
    ranking_send_text("*temp*");
    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_RANKING && !ui->dlg.inputs[1].focused && ui->dlg.inputs[1].len == 0U);
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);

    click_hit(MZT_DHIT_TEXT_INPUT, "Glob pattern");
    ranking_send_text("*bootleg*");
    click_hit(MZT_DHIT_BTN, "Path");
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->dlg.ranking_draft.exclude_count == 2U);
    uint64_t set5 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set5 != 0U && strstr(wire, "\"weights\"") == NULL);
    CHECK(strstr(wire, "\"glob\":\"*bootleg*\",\"scope\":\"any\"") != NULL);
    reply_id(set5,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/vinyl\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":["
             "{\"glob\":\"*/draft/*\",\"scope\":\"path\"},"
             "{\"glob\":\"*bootleg*\",\"scope\":\"any\"}"
             "]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Any field: *bootleg*"));

    click_hit(MZT_DHIT_BTN, "Add exclusion");
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Enter a glob pattern to exclude."));

    click_hit(MZT_DHIT_BTN, "Remove");
    CHECK(ui->dlg.ranking_draft.exclude_count == 1U);
    uint64_t set6 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set6 != 0U && strstr(wire, "*bootleg*") == NULL);
    reply_id(set6,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/vinyl\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);

    /* Failure visibility preserves draft and exposes Retry without clobbering. */
    click_hit(MZT_DHIT_TOGGLE, "Relevance");
    uint64_t set7 = drain_command("ranking-config-set", wire, sizeof(wire));
    ranking_reply_error(set7, "Disk full");
    build_and_check(1280, 800, &frame, true);
    CHECK(ui->dlg.ranking_save_failed && ui->dlg.ranking_draft_dirty);
    CHECK(!ui->dlg.ranking_draft.rules[0].enabled);
    CHECK(frame_has_text(&frame, "Disk full"));
    CHECK(frame_has_text(&frame, "Retry"));
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_DARK);
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_LIGHT);

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Retry");
    uint64_t set8 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set8 != 0U && strstr(wire, "\"enabled\":false") != NULL);
    reply_id(set8,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":false,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/vinyl\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(!ui->dlg.ranking_save_failed && !ui->dlg.ranking_draft_dirty);
    CHECK(!frame_has_text(&frame, "Retry"));
}

static void test_ranking_editor(void) {
    umber_frame frame;
    char wire[8192];
    mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, NULL);
    uint64_t get_id = drain_command("ranking-config-get", NULL, 0U);
    reply_id(get_id,
             "\"rules\":["
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/preferred\",\"enabled\":true,\"dir\":\"desc\"},"
             "{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Ranking order"));
    CHECK(frame_has_text(&frame, "Preferred directory: /music/preferred"));
    CHECK(frame_has_text(&frame, "Path: */draft/*"));
    CHECK(frame_has_text(&frame, "Close"));
    CHECK(!frame_has_text(&frame, "Save"));
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_DARK);
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_LIGHT);

    /* Immediate live reorder persists without Save or closing; rapid edit coalesces behind writer delay. */
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Down");
    CHECK(ui->dlg.active == MZT_DLG_RANKING);
    CHECK(strcmp(ui->dlg.ranking_draft.rules[1].kind, "preferredDirectory") == 0);
    uint64_t set1 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set1 != 0U && strstr(wire, "\"weights\"") == NULL);
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Saving..."));

    click_hit(MZT_DHIT_TOGGLE, "Relevance");
    CHECK(!ui->dlg.ranking_draft.rules[0].enabled);
    CHECK(drain_command("ranking-config-set", wire, sizeof(wire)) == 0U);
    reply_id(set1,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/preferred\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(!ui->dlg.ranking_draft.rules[0].enabled);
    uint64_t set2 = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(set2 != 0U && strstr(wire, "\"enabled\":false") != NULL);
    CHECK(frame_has_text(&frame, "Saving..."));
    reply_id(set2,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":false,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/preferred\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(!ui->dlg.ranking_save_pending && !ui->dlg.ranking_draft_dirty);
    CHECK(frame_has_text(&frame, "Ranking settings saved."));

    test_ranking_dir_and_validation();
    test_ranking_excludes_and_recovery();

    /* Close and reopen reflects persisted state cleanly. */
    mzt_dialogs_close(ui, NULL);
    mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, NULL);
    uint64_t get2 = drain_command("ranking-config-get", NULL, 0U);
    reply_id(get2,
             "\"rules\":["
             "{\"kind\":\"relevance\",\"enabled\":false,\"dir\":\"desc\"},"
             "{\"kind\":\"preferredDirectory\",\"param\":\"/music/vinyl\",\"enabled\":true,\"dir\":\"desc\"}"
             "],"
             "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Preferred directory: /music/vinyl"));
    CHECK(!ui->dlg.ranking_draft.rules[0].enabled && ui->dlg.ranking_draft.exclude_count == 1U);

    /* Closing the editor hands off a change queued behind a delayed reply. */
    click_hit(MZT_DHIT_TOGGLE, "Relevance");
    uint64_t first = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(first && strstr(wire, "\"enabled\":true"));
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TOGGLE, "Relevance");
    CHECK(!drain_command("ranking-config-set", wire, sizeof(wire)));
    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    uint64_t last = drain_command("ranking-config-set", wire, sizeof(wire));
    CHECK(last && last != first && strstr(wire, "\"enabled\":false"));
    reply_id(last, "\"rules\":[{\"kind\":\"relevance\",\"enabled\":false,\"dir\":\"desc\"}]");
    reply_id(first, "\"rules\":[{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"}]");
    CHECK(!state->ranking_saving && state->ranking.rule_count && !state->ranking.rules[0].enabled);
}

static void test_checkpoint_restore_editor(void) {
    umber_frame frame;
    char wire[8192];
    mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, NULL);
    uint64_t list_id = drain_command("checkpoints-list", NULL, 0U);
    reply_id(list_id,
             "\"recovery_folder\":\"/tests/recovery\","
             "\"recovery_status\":{\"newer\":true,\"cancelled\":true},"
             "\"checkpoints\":["
             "{\"id\":\"pt-1\",\"label\":\"Retained point\",\"path\":\"/tests/recovery\","
             "\"kind\":\"retained\",\"segment_count\":4,\"lineage\":{\"installation\":\"fixture-lineage\"}},"
             "{\"id\":\"pt-2\",\"label\":\"Prefix point\",\"path\":\"/tests/recovery\","
             "\"kind\":\"prefix\",\"segment_count\":2,\"lineage\":{\"installation\":\"prefix-lineage\"}}"
             "]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Newer work is unprotected"));
    CHECK(frame_has_text(&frame, "fixture-lineage"));
    CHECK(frame_has_text(&frame, "Destination directory"));
    CHECK(frame_has_text(&frame, "Verified"));
    build_and_check(640, 520, &frame, true);

    /* A copy ends while the page is open. The list of points stays, without another search. */
    push_json("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"recovery_folder\"],"
              "\"recovery_status\":{\"error\":\"The last copy did not finish.\"}}");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "The last copy did not finish."));
    CHECK(!frame_has_text(&frame, "Newer work is unprotected"));
    CHECK(frame_has_text(&frame, "fixture-lineage"));
    push_json("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"recovery_folder\"],"
              "\"recovery_status\":{\"current\":true}}");
    build_and_check(1280, 800, &frame, true);
    CHECK(!frame_has_text(&frame, "The last copy did not finish."));
    CHECK(drain_command("checkpoints-list", NULL, 0U) == 0U);

    /* Prefix checkpoint requires explicit confirmation before restore. */
    ui->dlg.ckpt_selected_idx = 1;
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[1], "/tests/out"));
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Restore only the verified prefix"));
    bool restore_disabled = false;
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        if (ui->dlg.hits[i].control == MZT_DHIT_BTN && strcmp(ui->dlg.hits[i].label, "Restore selected") == 0) {
            restore_disabled = ui->dlg.hits[i].kind == MZT_DHIT_NONE;
        }
    }
    CHECK(restore_disabled);
    click_hit(MZT_DHIT_TOGGLE, "Restore only the verified prefix");
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Restore selected");
    CHECK(drain_command("checkpoint-restore", wire, sizeof(wire)) != 0U);
    CHECK(strstr(wire, "\"destination\":\"/tests/out\"") != NULL);
    mzt_dialogs_close(ui, NULL);
}

/* Three small libraries in one folder have more points than a short list holds. */
static void test_every_checkpoint_can_be_selected(void) {
    umber_frame frame;
    char body[8192];
    size_t used = (size_t)snprintf(body, sizeof(body), "\"recovery_folder\":\"/tests/recovery\",\"checkpoints\":[");
    for (int i = 0; i < 33; ++i) {
        used += (size_t)snprintf(body + used, sizeof(body) - used, "%s{\"id\":\"pt-%d\",\"label\":\"Point %d\",\"kind\":\"current\"}",
                                 i ? "," : "", i, i);
    }
    snprintf(body + used, sizeof(body) - used, "]");
    mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, NULL);
    reply_id(drain_command("checkpoints-list", NULL, 0U), body);
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "33 points available"));
    click_hit(MZT_DHIT_COMBO, "Point 0");
    CHECK(ui->dlg.combo.open && ui->dlg.combo.count == 33);
    CHECK(strcmp(ui->dlg.combo.labels[32], "Point 32") == 0 && ui->dlg.combo.values[32] == 32);
    mzt_dialogs_close(ui, NULL);
}

static bool button_enabled(const char *label) {
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *hit = &ui->dlg.hits[i];
        if (hit->control == MZT_DHIT_BTN && strcmp(hit->label, label) == 0) return hit->kind != MZT_DHIT_NONE;
    }
    CHECK(!"the button is on the page");
    return false;
}

/* A point that verifies whole can still leave out later copies. The page counts
 * them, and restores the point once the listener agrees. */
static void test_checkpoint_restore_without_later_parts(void) {
    umber_frame frame;
    char wire[8192];
    mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, NULL);
    reply_id(drain_command("checkpoints-list", NULL, 0U),
             "\"recovery_folder\":\"/tests/recovery\",\"checkpoints\":["
             "{\"id\":\"pt-1\",\"label\":\"Kept point\",\"path\":\"/tests/recovery\",\"kind\":\"retained\","
             "\"segment_count\":2,\"omitted_segments\":1,\"omitted_through\":\"third\"},"
             "{\"id\":\"pt-2\",\"label\":\"Older point\",\"path\":\"/tests/recovery\",\"kind\":\"current\","
             "\"segment_count\":1,\"omitted_segments\":0,\"listener_known\":false}]");
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[1], "/tests/out"));
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Restore without the last part of the copies"));
    CHECK(!button_enabled("Restore selected") && button_enabled("Verify only"));
    click_hit(MZT_DHIT_TOGGLE, "Restore without the last part of the copies");
    build_and_check(1280, 800, &frame, true);
    CHECK(button_enabled("Restore selected"));

    /* Another copy ends. The point leaves out more than the listener agreed to. */
    CHECK(mzt_ipc_checkpoints_list(ipc));
    reply_id(drain_command("checkpoints-list", NULL, 0U),
             "\"recovery_folder\":\"/tests/recovery\",\"checkpoints\":["
             "{\"id\":\"pt-1\",\"label\":\"Kept point\",\"path\":\"/tests/recovery\",\"kind\":\"retained\","
             "\"segment_count\":2,\"omitted_segments\":2,\"omitted_through\":\"fourth\"},"
             "{\"id\":\"pt-2\",\"label\":\"Older point\",\"path\":\"/tests/recovery\",\"kind\":\"current\","
             "\"segment_count\":1,\"omitted_segments\":0,\"listener_known\":false}]");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Restore without the last 2 parts of the copies"));
    CHECK(!button_enabled("Restore selected"));
    click_hit(MZT_DHIT_TOGGLE, "Restore without the last 2 parts of the copies");
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Restore selected");
    CHECK(drain_command("checkpoint-restore", wire, sizeof(wire)) != 0U);
    CHECK(strstr(wire, "\"accept_prefix\":true,\"omitted_through\":\"fourth\"") != NULL);

    /* The page can verify a point that does not name its listener, and names
     * the command that restores it. */
    CHECK(!frame_has_text(&frame, "muzaiten checkpoint restore"));
    ui->dlg.ckpt_selected_idx = 1;
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "muzaiten checkpoint restore") && frame_has_text(&frame, "--listener"));
    CHECK(!button_enabled("Restore selected") && button_enabled("Verify only"));
    build_and_check(640, 520, &frame, true);
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[1], ""));
    build_and_check(1280, 800, &frame, true);
    CHECK(button_enabled("Verify selected"));
    mzt_dialogs_close(ui, NULL);
}

static void test_keybindings_queue_edits(void) {
    umber_frame frame;
    char fmt[128];

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TAB, "Queue");
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "J  x");
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down"));

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Add chord");
    send_key(SDLK_G, SDL_KMOD_NONE);
    CHECK(ui->dlg.kb_capturing);
    send_key(SDLK_H, SDL_KMOD_LCTRL);
    CHECK(!ui->dlg.kb_capturing && ui->dlg.active == MZT_DLG_KEYBINDINGS);
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down", fmt, sizeof(fmt));
    CHECK(strstr(fmt, "G, Ctrl+H") != NULL);

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Add key");
    send_key(SDLK_K, SDL_KMOD_NONE);
    CHECK(ui->dlg.kb_conflict_idx >= 0);
    CHECK(!mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up"));
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Keep");
    CHECK(ui->dlg.kb_conflict_idx < 0);
    CHECK(!mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up"));

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Add key");
    send_key(SDLK_K, SDL_KMOD_NONE);
    CHECK(ui->dlg.kb_conflict_idx >= 0);
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Reassign");
    CHECK(ui->dlg.kb_conflict_idx < 0 && ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up"));
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down", fmt, sizeof(fmt));
    CHECK(strcmp(fmt, "N, Down, Ctrl+N, G, Ctrl+H, K") == 0);
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up", fmt, sizeof(fmt));
    CHECK(strcmp(fmt, "P, Up, Ctrl+P") == 0);

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Reset to preset");
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(!mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down"));
    CHECK(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up"));

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_BTN, "Restore Queue defaults");
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(!mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up"));
    CHECK(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue"));
}

static void test_keybindings_write_failure(void) {
    umber_frame frame;
    char saved_path[PATH_MAX];
    char blocker_path[PATH_MAX];
    snprintf(saved_path, sizeof(saved_path), "%s", ui->keybinds_path);
    snprintf(blocker_path, sizeof(blocker_path), "%s/kb-write-blocker", getenv("MUZAITEN_STATE_ROOT"));
    FILE *bfp = fopen(blocker_path, "wb");
    CHECK(bfp != NULL);
    CHECK(fclose(bfp) == 0);
    snprintf(ui->keybinds_path, sizeof(ui->keybinds_path), "%.3900s/keybindings.dsl", blocker_path);

    bool hints_before_fail = ui->kb.explorer_show_hints;
    click_hit(MZT_DHIT_TOGGLE, "Show keyboard hints in File explorer");
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(ui->kb.explorer_show_hints == hints_before_fail);
    CHECK(ui->dlg.notice_is_error && strstr(ui->dlg.notice, "Could not save keybindings.dsl") != NULL);
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Could not save keybindings.dsl"));

    snprintf(ui->keybinds_path, sizeof(ui->keybinds_path), "%s", saved_path);
    (void)unlink(blocker_path);
}

static void test_keybindings_editor(void) {
    umber_frame frame;
    char fmt[128];
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    build_and_check(1280, 800, &frame, true);

    /* Preserve the smoke contract for the contextual Add key button geometry and remove Save/Cancel. */
    const gishur_box br = ui->dlg.body_rect;
    bool found_add_key = false;
    bool found_close = false;
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &ui->dlg.hits[i];
        CHECK(strcmp(h->label, "Save") != 0);
        CHECK(strcmp(h->label, "Cancel") != 0);
        if (h->kind == MZT_DHIT_CLOSE && h->index == 0 && strcmp(h->label, "Close") == 0) {
            found_close = true;
        }
        if (h->kind == MZT_DHIT_BTN && strcmp(h->label, "Add key") == 0) {
            CHECK(fabsf(h->rect.width - 74.0f) < 1.0f);
            CHECK(h->rect.y >= br.y + br.height - 40.0f);
            CHECK(h->rect.y < br.y + br.height);
            found_add_key = true;
        }
    }
    CHECK(found_add_key && found_close);

    /* Horizontal scope tabs wrap cleanly on narrow viewports in light and dark themes. */
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_DARK);
    build_and_check(640, 520, &frame, true);
    ui->theme = mzt_theme_get(MZT_THEME_LIGHT);
    build_and_check(1280, 800, &frame, true);

    /* Immediate single-key capture persists while editor stays open and never triggers workspace commands. */
    click_hit(MZT_DHIT_BTN, "Add key");
    CHECK(ui->dlg.kb_capturing);
    send_key(SDLK_9, SDL_KMOD_ALT);
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(!ui->dlg.kb_capturing);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    CHECK(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue"));
    CHECK(!mzt_kb_has_explicit_focus_order(&ui->kb));
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue", fmt, sizeof(fmt));
    CHECK(strcmp(fmt, "1, Alt+9") == 0);

    test_keybindings_queue_edits();

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TAB, "Library");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Automatic (follows View > Panel order)"));

    click_hit(MZT_DHIT_TAB, "File explorer");
    build_and_check(1280, 800, &frame, true);
    bool before_hints = ui->kb.explorer_show_hints;
    click_hit(MZT_DHIT_TOGGLE, "Show keyboard hints in File explorer");
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(ui->kb.explorer_show_hints == !before_hints);

    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_COMBO, "Vim-style (j/k/h/l)");
    CHECK(ui->dlg.combo.open);
    send_key(SDLK_DOWN, SDL_KMOD_NONE);
    send_key(SDLK_DOWN, SDL_KMOD_NONE);
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(!ui->dlg.combo.open && ui->dlg.active == MZT_DLG_KEYBINDINGS);
    CHECK(strcmp(ui->kb.scopes[MZT_KB_SCOPE_EXPLORER].profile, "dired_hjkl") == 0);

    /* Close, reload from disk, and reopen to verify durability. */
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_CLOSE, "Close");
    CHECK(ui->dlg.active == MZT_DLG_NONE);
    mzt_keybinds disk_kb;
    mzt_keybinds_init_defaults(&disk_kb);
    CHECK(mzt_keybinds_load_file(&disk_kb, ui->keybinds_path, NULL, 0U));
    CHECK(mzt_kb_action_is_customized(&disk_kb, MZT_KB_SCOPE_NAVIGATION, "open_queue"));
    CHECK(strcmp(disk_kb.scopes[MZT_KB_SCOPE_EXPLORER].profile, "dired_hjkl") == 0);
    CHECK(disk_kb.explorer_show_hints == !before_hints);
    CHECK(!mzt_kb_has_explicit_focus_order(&disk_kb));

    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    build_and_check(1280, 800, &frame, true);
    click_hit(MZT_DHIT_TAB, "File explorer");
    build_and_check(1280, 800, &frame, true);
    CHECK(frame_has_text(&frame, "Dired-style + hjkl arrows"));

    test_keybindings_write_failure();

    click_hit(MZT_DHIT_TAB, "Global");
    build_and_check(640, 520, &frame, true);
    mzt_dialogs_close(ui, NULL);
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(renderer != NULL);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui != NULL);
    ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    state = mzt_ipc_get_state(ipc);

    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    (void)drain_command(NULL, NULL, 0U);
    push_json("{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    push_json("{\"ok\":true,\"subscribed\":true}");
    push_json("{\"ok\":true}");
    push_json("{\"ok\":true,\"tracks\":[]}");
    push_json("{\"ok\":true}");

    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    accessibility = mzt_access_create();
    CHECK(accessibility != NULL);

    test_source_dirs_editor();
    test_ranking_editor();
    test_checkpoint_restore_editor();
    test_checkpoint_restore_without_later_parts();
    test_every_checkpoint_can_be_selected();
    test_keybindings_editor();

    mzt_access_destroy(accessibility);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("test_umber_classic_editors: PASS");
    return 0;
}
