#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "test_umber_dialog_frame line %d: %s\n", __LINE__, #expr);      \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static mzt_renderer *g_renderer;
static mzt_access *g_access;
static mzt_ui *g_ui;
static mzt_ipc *g_ipc;

static bool boxes_overlap(const gishur_box *a, const gishur_box *b) {
    const float ix0 = a->x > b->x ? a->x : b->x;
    const float iy0 = a->y > b->y ? a->y : b->y;
    const float ix1 = (a->x + a->width) < (b->x + b->width) ? (a->x + a->width) : (b->x + b->width);
    const float iy1 = (a->y + a->height) < (b->y + b->height) ? (a->y + a->height) : (b->y + b->height);
    return (ix1 - ix0) > 0.5f && (iy1 - iy0) > 0.5f;
}

static bool frame_has_em_dash(const umber_frame *frame) {
    static const char em[3] = {'\xE2', '\x80', '\x94'};
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < 3U) {
            continue;
        }
        for (size_t j = 0U; j + 3U <= cmd->length; ++j) {
            if (memcmp(cmd->text + j, em, 3U) == 0) {
                return true;
            }
        }
    }
    return false;
}

static const ush_access_tree *build_and_verify_access(int w, int h, umber_frame *out_frame) {
    umber_frame local;
    umber_frame *fp = out_frame != NULL ? out_frame : &local;
    const mzt_ipc_state *st = mzt_ipc_get_state(g_ipc);
    CHECK(mzt_ui_build_frame(g_ui, w, h, st, g_renderer, fp));
    CHECK(!frame_has_em_dash(fp));
    const ush_access_tree *tree = mzt_access_build(g_access, g_ui, st, w, h, true);
    CHECK(tree != NULL && tree->count > 2U);
    CHECK((tree->nodes[1].flags & USH_ACCESS_MODAL) != 0U);
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        CHECK(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        CHECK(n->x + n->width <= tree->width && n->y + n->height <= tree->height);
        CHECK(n->name != NULL && n->name[0] != '\0');
        for (size_t j = i + 1U; j < tree->count; ++j) {
            CHECK(strcmp(n->id, tree->nodes[j].id) != 0);
        }
    }
    mzt_ui_post_draw_scrub(g_ui);
    return tree;
}

static void check_dialog_frame_invariants(mzt_dialog_id id, int w, int h) {
    mzt_dialogs_open(g_ui, id, g_ipc, NULL);
    (void)build_and_verify_access(w, h, NULL);

    const gishur_box cr = g_ui->dlg.card_rect;
    const gishur_box br = g_ui->dlg.body_rect;
    CHECK(cr.x >= -0.5f && cr.y >= -0.5f);
    CHECK(cr.x + cr.width <= (float)w + 0.5f && cr.y + cr.height <= (float)h + 0.5f);
    CHECK(fabsf(br.x - (cr.x + 14.0f)) < 0.5f);
    CHECK(fabsf(br.y - (cr.y + 46.0f)) < 0.5f);
    CHECK(fabsf(br.width - (cr.width - 28.0f)) < 0.5f);
    CHECK(br.height >= 60.0f);
    CHECK(br.y + br.height <= cr.y + cr.height - 44.0f + 0.5f);

    bool found_header_close = false;
    bool found_footer_close = false;
    gishur_box hdr_close_rect = {0};
    const float ftr_top = cr.y + cr.height - 44.0f;

    for (int i = 0; i < g_ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h1 = &g_ui->dlg.hits[i];
        const gishur_box r = h1->rect;
        CHECK(r.x >= cr.x - 1.0f && r.y >= cr.y - 1.0f);
        CHECK(r.x + r.width <= cr.x + cr.width + 1.0f);
        CHECK(r.y + r.height <= cr.y + cr.height + 1.0f);
        if (h1->kind == MZT_DHIT_CLOSE && r.y + r.height <= br.y) {
            found_header_close = true;
            hdr_close_rect = r;
        }
        if (h1->kind == MZT_DHIT_CLOSE && r.y >= ftr_top - 1.0f) {
            found_footer_close = true;
        }
        for (int j = i + 1; j < g_ui->dlg.hit_count; ++j) {
            const mzt_dlg_hit *h2 = &g_ui->dlg.hits[j];
            if (h1->rect.y >= ftr_top - 1.0f || h2->rect.y >= ftr_top - 1.0f ||
                h1->rect.y + h1->rect.height <= br.y || h2->rect.y + h2->rect.height <= br.y) {
                CHECK(!boxes_overlap(&h1->rect, &h2->rect));
            }
        }
    }
    CHECK(found_header_close);
    CHECK(found_footer_close);

    /* Clicking header close affordance closes the dialog cleanly. */
    CHECK(mzt_dialogs_handle_pointer_down(
        g_ui,
        hdr_close_rect.x + hdr_close_rect.width * 0.5f,
        hdr_close_rect.y + hdr_close_rect.height * 0.5f,
        g_ipc,
        NULL));
    CHECK(g_ui->dlg.active == MZT_DLG_NONE);
}

static void check_live_footer(mzt_dialog_id id) {
    mzt_dialogs_open(g_ui, id, g_ipc, NULL);
    (void)build_and_verify_access(1280, 800, NULL);
    const float top = g_ui->dlg.card_rect.y + g_ui->dlg.card_rect.height - 44.0f;
    int count = 0;
    for (int i = 0; i < g_ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &g_ui->dlg.hits[i];
        if (h->rect.y < top - 1.0f) continue;
        CHECK(strcmp(h->label, "Cancel") && strcmp(h->label, "OK") &&
              strcmp(h->label, "Apply") && strcmp(h->label, "Save"));
        if (h->control == MZT_DHIT_CLOSE && !strcmp(h->label, "Close")) ++count;
    }
    CHECK(count == 1);
    mzt_dialogs_close(g_ui, NULL);
}

static void check_footer_pair_alignment(mzt_dialog_id id, const char *cancel_lbl, const char *primary_lbl) {
    mzt_dialogs_open(g_ui, id, g_ipc, NULL);
    (void)build_and_verify_access(1280, 800, NULL);

    const float ftr_top = g_ui->dlg.card_rect.y + g_ui->dlg.card_rect.height - 44.0f;
    bool found_cancel = false;
    bool found_primary = false;
    gishur_box cancel_box = {0};
    gishur_box primary_box = {0};
    for (int i = 0; i < g_ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &g_ui->dlg.hits[i];
        if (h->rect.y < ftr_top - 1.0f) {
            continue;
        }
        if (h->control == MZT_DHIT_CLOSE && strcmp(h->label, cancel_lbl) == 0) {
            found_cancel = true;
            cancel_box = h->rect;
        } else if (h->control == MZT_DHIT_BTN && strcmp(h->label, primary_lbl) == 0) {
            found_primary = true;
            primary_box = h->rect;
        }
    }
    if (!found_cancel || !found_primary) {
        for (int i = 0; i < g_ui->dlg.hit_count; ++i)
            if (g_ui->dlg.hits[i].rect.y > ftr_top) fprintf(stderr, "footer %s\n", g_ui->dlg.hits[i].label);
    }
    CHECK(found_cancel && found_primary);
    CHECK(cancel_box.x + cancel_box.width <= primary_box.x - 1.0f);
    CHECK(fabsf(cancel_box.y - primary_box.y) < 1.0f);
    mzt_dialogs_close(g_ui, NULL);
}

static void check_scrobbler_confirm_safety(void) {
    mzt_dialogs_confirm(g_ui, MZT_CONFIRM_REMOVE_SCROBBLER, NULL, g_ipc, NULL);
    CHECK(g_ui->dlg.active == MZT_DLG_CONFIRM_ACTION);
    CHECK(!g_ui->dlg.confirm_remove_selected);
    (void)build_and_verify_access(1280, 800, NULL);

    /* Remove must remain the final hit entry, to the right of Cancel. */
    CHECK(g_ui->dlg.hit_count >= 3);
    const mzt_dlg_hit *last = &g_ui->dlg.hits[g_ui->dlg.hit_count - 1];
    CHECK(last->control == MZT_DHIT_BTN && strcmp(last->label, "Remove") == 0);

    /* Pressing Enter immediately cancels safely without removing. */
    CHECK(mzt_dialogs_handle_key(g_ui, SDLK_RETURN, SDL_KMOD_NONE, g_ipc, NULL));
    CHECK(g_ui->dlg.active == MZT_DLG_NONE);

    /* Tab moves default confirmation selection to Remove. */
    mzt_dialogs_confirm(g_ui, MZT_CONFIRM_REMOVE_SCROBBLER, NULL, g_ipc, NULL);
    CHECK(!g_ui->dlg.confirm_remove_selected);
    CHECK(mzt_dialogs_handle_key(g_ui, SDLK_TAB, SDL_KMOD_NONE, g_ipc, NULL));
    CHECK(g_ui->dlg.confirm_remove_selected);
    (void)build_and_verify_access(1280, 800, NULL);
    mzt_dialogs_close(g_ui, NULL);
}

static void check_combo_and_escape(void) {
    mzt_dialogs_open(g_ui, MZT_DLG_PLAYBACK_PROFILE, g_ipc, NULL);
    (void)build_and_verify_access(1280, 800, NULL);

    gishur_box combo = {0};
    bool found = false;
    for (int i = 0; i < g_ui->dlg.hit_count; ++i) {
        if (g_ui->dlg.hits[i].kind == MZT_DHIT_COMBO) {
            combo = g_ui->dlg.hits[i].rect;
            found = true;
            break;
        }
    }
    CHECK(found);
    CHECK(mzt_dialogs_handle_pointer_down(
        g_ui, combo.x + 8.0f, combo.y + 8.0f, g_ipc, NULL));
    CHECK(g_ui->dlg.combo.open);
    (void)build_and_verify_access(1280, 800, NULL);
    CHECK(g_ui->dlg.combo.rect.width > 80.0f && g_ui->dlg.combo.rect.height > 26.0f);
    CHECK(g_ui->dlg.combo.rect.x >= 0.0f && g_ui->dlg.combo.rect.y >= 0.0f);
    CHECK(g_ui->dlg.combo.rect.x + g_ui->dlg.combo.rect.width <= 1280.0f);
    CHECK(g_ui->dlg.combo.rect.y + g_ui->dlg.combo.rect.height <= 800.0f);

    /* First Escape dismisses combo only; second Escape dismisses dialog. */
    CHECK(mzt_dialogs_handle_key(g_ui, SDLK_ESCAPE, SDL_KMOD_NONE, g_ipc, NULL));
    CHECK(!g_ui->dlg.combo.open && g_ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    CHECK(mzt_dialogs_handle_key(g_ui, SDLK_ESCAPE, SDL_KMOD_NONE, g_ipc, NULL));
    CHECK(g_ui->dlg.active == MZT_DLG_NONE);
}

static void check_text_prompt_chrome(int w, int h) {
    g_ui->active_modal = MZT_MODAL_TEXT_PROMPT;
    snprintf(g_ui->prompt_title, sizeof(g_ui->prompt_title), "Save Queue As");
    snprintf(g_ui->prompt_label, sizeof(g_ui->prompt_label), "Playlist name");
    snprintf(g_ui->prompt_placeholder, sizeof(g_ui->prompt_placeholder), "Enter playlist name");
    snprintf(g_ui->prompt_ok_label, sizeof(g_ui->prompt_ok_label), "Save");
    p6_text_input_set_focused(&g_ui->modal_text_input, true, 1ULL);

    (void)build_and_verify_access(w, h, NULL);
    CHECK(g_ui->popup_modal_rect.visible);
    CHECK(g_ui->popup_prompt_input_rect.visible);
    CHECK(g_ui->popup_prompt_cancel_rect.visible);
    CHECK(g_ui->popup_prompt_ok_rect.visible);

    const gishur_box card = {
        g_ui->popup_modal_rect.x, g_ui->popup_modal_rect.y,
        g_ui->popup_modal_rect.w, g_ui->popup_modal_rect.h,
        gishur_attach_idx_invalid(), 0U,
    };
    const gishur_box inp = {
        g_ui->popup_prompt_input_rect.x, g_ui->popup_prompt_input_rect.y,
        g_ui->popup_prompt_input_rect.w, g_ui->popup_prompt_input_rect.h,
        gishur_attach_idx_invalid(), 0U,
    };
    const gishur_box cnb = {
        g_ui->popup_prompt_cancel_rect.x, g_ui->popup_prompt_cancel_rect.y,
        g_ui->popup_prompt_cancel_rect.w, g_ui->popup_prompt_cancel_rect.h,
        gishur_attach_idx_invalid(), 0U,
    };
    const gishur_box okb = {
        g_ui->popup_prompt_ok_rect.x, g_ui->popup_prompt_ok_rect.y,
        g_ui->popup_prompt_ok_rect.w, g_ui->popup_prompt_ok_rect.h,
        gishur_attach_idx_invalid(), 0U,
    };
    CHECK(card.x >= 0.0f && card.y >= 0.0f);
    CHECK(card.x + card.width <= (float)w + 0.5f && card.y + card.height <= (float)h + 0.5f);
    CHECK(!boxes_overlap(&inp, &cnb) && !boxes_overlap(&inp, &okb) && !boxes_overlap(&cnb, &okb));
    CHECK(cnb.x + cnb.width <= okb.x - 1.0f);

    g_ui->active_modal = MZT_MODAL_NONE;
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths = {0};
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    g_renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(g_renderer != NULL);
    g_ui = mzt_ui_create(mzt_renderer_measure_core(g_renderer));
    CHECK(g_ui != NULL);
    mzt_ui_set_demo_mode(g_ui, true);
    mzt_ui_set_paths(g_ui, &paths);
    mzt_ui_attach_renderer(g_ui, g_renderer);
    g_ipc = mzt_ipc_create();
    CHECK(g_ipc != NULL);
    mzt_ipc_load_demo_fixture(g_ipc);
    g_access = mzt_access_create();
    CHECK(g_access != NULL);
    mzt_ui_apply_preset(g_ui, MZT_PRESET_CLASSIC, true);

    static const mzt_theme_id THEMES[2] = {MZT_THEME_LIGHT, MZT_THEME_DARK};
    for (size_t ti = 0U; ti < 2U; ++ti) {
        mzt_ui_set_theme(g_ui, THEMES[ti]);
        for (int id = MZT_DLG_SOURCE_DIRS; id < MZT_DLG_COUNT; ++id) {
            check_dialog_frame_invariants((mzt_dialog_id)id, 1280, 800);
            check_dialog_frame_invariants((mzt_dialog_id)id, 420, 340);
        }
        check_footer_pair_alignment(MZT_DLG_PLAYBACK_PROFILE, "Cancel", "Apply");
        check_footer_pair_alignment(MZT_DLG_STOP_AFTER, "Cancel", "Stop after 60 minutes");
        check_footer_pair_alignment(MZT_DLG_PANEL_ORDER, "Cancel", "OK");
        check_footer_pair_alignment(MZT_DLG_ARTWORK_CACHE, "Cancel", "OK");
        check_footer_pair_alignment(MZT_DLG_KEYBINDINGS, "Cancel", "Save");
        check_live_footer(MZT_DLG_PLAYLIST_METADATA);
        check_footer_pair_alignment(MZT_DLG_TRACK_INFO_CFG, "Cancel", "OK");
        check_footer_pair_alignment(MZT_DLG_RANKING, "Cancel", "Save");
        check_footer_pair_alignment(MZT_DLG_RADIO_CUSTOM, "Close", "Apply");
        check_footer_pair_alignment(MZT_DLG_PLAYLIST_IMPORT, "Cancel", "Import");
        check_scrobbler_confirm_safety();
        check_combo_and_escape();
        check_text_prompt_chrome(1280, 800);
        check_text_prompt_chrome(320, 260);
    }

    mzt_access_destroy(g_access);
    mzt_ui_destroy(g_ui);
    mzt_ipc_destroy(g_ipc);
    mzt_renderer_destroy(g_renderer);
    puts("test_umber_dialog_frame: PASS");
    return 0;
}
