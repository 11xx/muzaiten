#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                            \
    do {                                                                                       \
        if (!(expr)) {                                                                         \
            fprintf(stderr, "audio dialog test line %d: %s\n", __LINE__, #expr);               \
            exit(1);                                                                           \
        }                                                                                      \
    } while (0)

typedef struct audio_fixture {
    mzt_renderer *renderer;
    mzt_ui *ui;
    mzt_ipc *ipc;
    mzt_access *access;
    const ush_access_tree *tree;
    int width;
    int height;
} audio_fixture;

static bool arena_contains(const mzt_ui *ui, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0U || ui->text_used < nlen) {
        return false;
    }
    for (size_t i = 0U; i + nlen <= ui->text_used; ++i) {
        if (memcmp(ui->text_arena + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static void assert_no_overlapping_hits(const mzt_dialog_state *d) {
    for (int i = 0; i < d->hit_count; ++i) {
        for (int j = i + 1; j < d->hit_count; ++j) {
            gishur_box a = d->hits[i].rect;
            gishur_box b = d->hits[j].rect;
            float ix0 = a.x > b.x ? a.x : b.x;
            float iy0 = a.y > b.y ? a.y : b.y;
            float ix1 = (a.x + a.width) < (b.x + b.width) ? (a.x + a.width) : (b.x + b.width);
            float iy1 = (a.y + a.height) < (b.y + b.height) ? (a.y + a.height) : (b.y + b.height);
            CHECK(!(ix1 - ix0 > 1.0f && iy1 - iy0 > 1.0f));
        }
    }
}

static void assert_access_invariants(const ush_access_tree *tree) {
    CHECK(tree != NULL && tree->count > 2U);
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        CHECK(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        CHECK(n->x + n->width <= tree->width);
        CHECK(n->y + n->height <= tree->height);
        CHECK(n->name[0] != '\0');
        if (!(n->flags & USH_ACCESS_ENABLED)) {
            CHECK(n->actions == 0U);
        }
        for (size_t j = i + 1U; j < tree->count; ++j) {
            CHECK(strcmp(n->id, tree->nodes[j].id) != 0);
        }
    }
}

static void draw_frame(audio_fixture *fx, int w, int h) {
    umber_frame frame;
    const mzt_ipc_state *st = mzt_ipc_get_state(fx->ipc);
    fx->width = w;
    fx->height = h;
    CHECK(mzt_ui_build_frame(fx->ui, w, h, st, fx->renderer, &frame));
    CHECK(mzt_renderer_draw(fx->renderer, &frame, false, true));
    CHECK(!arena_contains(fx->ui, "\xE2\x80\x94"));
    if (fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE) {
        assert_no_overlapping_hits(&fx->ui->dlg);
    }
    fx->tree = mzt_access_build(fx->access, fx->ui, st, w, h, true);
    assert_access_invariants(fx->tree);
    mzt_ui_post_draw_scrub(fx->ui);
}

static const ush_access_node *find_by_name(const ush_access_tree *tree, const char *name) {
    for (size_t i = 0U; i < tree->count; ++i) {
        if (strcmp(tree->nodes[i].name, name) == 0) {
            return &tree->nodes[i];
        }
    }
    return NULL;
}

static void activate_node(audio_fixture *fx, const char *name) {
    const ush_access_node *n = find_by_name(fx->tree, name);
    CHECK(n != NULL && (n->flags & USH_ACCESS_ENABLED));
    ush_access_request req = {
        .op = "act.activate",
        .node = n->id,
        .revision = fx->tree->revision,
    };
    const char *err = mzt_access_action(fx->ui, fx->ipc, NULL, fx->tree, &req);
    CHECK(err == NULL);
    draw_frame(fx, fx->width, fx->height);
}

static void press_key(audio_fixture *fx, const char *key_name) {
    ush_access_request req = {
        .op = "act.key",
        .key = key_name,
        .revision = fx->tree->revision,
    };
    const char *err = mzt_access_action(fx->ui, fx->ipc, NULL, fx->tree, &req);
    CHECK(err == NULL);
    draw_frame(fx, fx->width, fx->height);
}

static void test_responsive_and_themes(audio_fixture *fx) {
    static const int sizes[4][2] = {
        {1280, 800},
        {795, 640},
        {620, 640},
        {560, 420},
    };
    for (int theme = 0; theme < 2; ++theme) {
        mzt_ui_set_theme(fx->ui, theme == 0 ? MZT_THEME_LIGHT : MZT_THEME_DARK);
        mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
        for (int s = 0; s < 4; ++s) {
            draw_frame(fx, sizes[s][0], sizes[s][1]);
            const ush_access_node *sh = find_by_name(fx->tree, "Shared");
            const ush_access_node *bp = find_by_name(fx->tree, "Bit-perfect");
            CHECK(sh != NULL && bp != NULL);
            CHECK(abs(sh->y - bp->y) <= 2);
            CHECK(sh->x < bp->x);
        }
        CHECK(fx->ui->dlg.max_scroll > 1.0);
        CHECK(mzt_dialogs_handle_wheel(fx->ui, fx->ui->dlg.card_rect.x + 40.0f,
                                       fx->ui->dlg.card_rect.y + 80.0f, 120.0, true, 100.0));
        CHECK(fx->ui->dlg.scroll_y > 0.0);
        draw_frame(fx, 560, 420);
        mzt_dialogs_close(fx->ui, NULL);
    }
    mzt_ui_set_theme(fx->ui, MZT_THEME_LIGHT);
}

static void test_takeover_release_and_cancel(audio_fixture *fx) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);

    /* Shared mode: fallback is disabled on System managed output. */
    const ush_access_node *fb = find_by_name(fx->tree, "Use system output if missing");
    CHECK(fb != NULL && !(fb->flags & USH_ACCESS_ENABLED));

    /* Switch to Bit-perfect, take over immediately, and adjust drafts. */
    activate_node(fx, "Bit-perfect");
    CHECK(fx->ui->dlg.audio_exclusive);
    CHECK(find_by_name(fx->tree, "Take over") != NULL);
    activate_node(fx, "Take over");
    CHECK(!st->audio_profile.devices[2].held_by_pipewire);
    CHECK(find_by_name(fx->tree, "Release") != NULL);

    /* Enable auto-release and step delay and read-ahead. */
    activate_node(fx, "Auto-release device");
    CHECK(fx->ui->dlg.audio_auto_release);
    int sec0 = fx->ui->dlg.audio_auto_release_sec;
    activate_node(fx, "Increase auto-release delay");
    CHECK(fx->ui->dlg.audio_auto_release_sec > sec0);
    int ra0 = fx->ui->dlg.audio_read_ahead_mb;
    activate_node(fx, "Increase disk read-ahead");
    CHECK(fx->ui->dlg.audio_read_ahead_mb == ra0 + 16);

    /* Read-ahead info tooltip opens and first Escape dismisses only the tooltip. */
    activate_node(fx, "Read-ahead information");
    CHECK(fx->ui->dlg.pb_info_tooltip_open);
    press_key(fx, "Escape");
    CHECK(!fx->ui->dlg.pb_info_tooltip_open && fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);

    /* Cancel discards unsaved drafts while keeping the immediate device takeover. */
    activate_node(fx, "Cancel");
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE);
    CHECK(!st->audio_profile.exclusive_mode);
    CHECK(st->audio_profile.read_ahead_mb == ra0);
    CHECK(!st->audio_profile.devices[2].held_by_pipewire);

    /* Reopen in Shared mode: Release stays reachable while direct device is held free. */
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(find_by_name(fx->tree, "Release") != NULL);
    /* A refreshed device list can put a different card at the rendered index. */
    mzt_audio_device original = st->audio_profile.devices[2];
    snprintf(st->audio_profile.devices[2].id, sizeof(original.id), "replacement");
    activate_node(fx, "Release");
    CHECK(!st->audio_profile.devices[2].held_by_pipewire);
    CHECK(fx->ui->dlg.notice_is_error);
    st->audio_profile.devices[2] = original;
    draw_frame(fx, 1280, 800);
    activate_node(fx, "Release");
    CHECK(st->audio_profile.devices[2].held_by_pipewire);
    CHECK(find_by_name(fx->tree, "Release") == NULL);
    mzt_dialogs_close(fx->ui, NULL);
}

static void test_missing_devices_and_apply(audio_fixture *fx) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);

    /* Absent remembered direct card: no Take over or Release, identity kept on Apply. */
    snprintf(st->audio_profile.direct_device_id, sizeof(st->audio_profile.direct_device_id), "%s",
             "alsa_card.missing");
    snprintf(st->audio_profile.direct_device_label, sizeof(st->audio_profile.direct_device_label), "%s",
             "Studio DAC");
    st->audio_profile.exclusive_mode = true;
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(find_by_name(fx->tree, "Take over") == NULL);
    CHECK(find_by_name(fx->tree, "Release") == NULL);
    CHECK(find_by_name(fx->tree, "Studio DAC (unavailable)") != NULL);
    activate_node(fx, "Apply");
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE);
    CHECK(strcmp(st->audio_profile.direct_device_id, "alsa_card.missing") == 0);

    /* Absent remembered shared endpoint: kept on Apply and enables fallback toggle. */
    st->audio_profile.exclusive_mode = false;
    snprintf(st->audio_profile.shared_endpoint, sizeof(st->audio_profile.shared_endpoint), "%s", "travel_dac");
    snprintf(st->audio_profile.shared_endpoint_label, sizeof(st->audio_profile.shared_endpoint_label), "%s",
             "Travel DAC");
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(find_by_name(fx->tree, "Travel DAC (unavailable)") != NULL);
    const ush_access_node *fb = find_by_name(fx->tree, "Use system output if missing");
    CHECK(fb != NULL && (fb->flags & USH_ACCESS_ENABLED));
    activate_node(fx, "Use system output if missing");
    press_key(fx, "Enter");
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE);
    CHECK(st->audio_profile.shared_endpoint_fallback);
    CHECK(strcmp(st->audio_profile.shared_endpoint, "travel_dac") == 0);

    /* PipeWire tooling unavailable hides Take over / Release even for a present device. */
    snprintf(st->audio_profile.direct_device_id, sizeof(st->audio_profile.direct_device_id), "%s", "alsa-usb-dac");
    st->audio_profile.exclusive_mode = true;
    st->audio_profile.tooling_available = false;
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(find_by_name(fx->tree, "Take over") == NULL);
    CHECK(find_by_name(fx->tree, "Release") == NULL);

    /* Read-ahead clamps at 0 MB (Off) and disables the decrease button at the floor. */
    st->audio_profile.read_ahead_mb = 16;
    draw_frame(fx, 1280, 800);
    activate_node(fx, "Decrease disk read-ahead");
    CHECK(fx->ui->dlg.audio_read_ahead_mb == 0);
    const ush_access_node *dec = find_by_name(fx->tree, "Decrease disk read-ahead");
    CHECK(dec != NULL && !(dec->flags & USH_ACCESS_ENABLED));
    mzt_dialogs_close(fx->ui, NULL);
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char err[512] = "";
    audio_fixture fx = {0};
    fx.renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, err, sizeof(err));
    CHECK(fx.renderer != NULL);
    fx.ui = mzt_ui_create(mzt_renderer_measure_core(fx.renderer));
    fx.ipc = mzt_ipc_create();
    fx.access = mzt_access_create();
    CHECK(fx.ui != NULL && fx.ipc != NULL && fx.access != NULL);
    mzt_ipc_load_demo_fixture(fx.ipc);
    mzt_ui_set_demo_mode(fx.ui, true);
    mzt_ui_set_paths(fx.ui, &paths);
    mzt_ui_attach_renderer(fx.ui, fx.renderer);
    mzt_ui_apply_preset(fx.ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(fx.ui, MZT_VIEW_QUEUE);

    test_responsive_and_themes(&fx);
    test_takeover_release_and_cancel(&fx);
    test_missing_devices_and_apply(&fx);

    mzt_access_destroy(fx.access);
    mzt_ui_destroy(fx.ui);
    mzt_ipc_destroy(fx.ipc);
    mzt_renderer_destroy(fx.renderer);
    puts("Umber audio dialog checks passed");
    return 0;
}
