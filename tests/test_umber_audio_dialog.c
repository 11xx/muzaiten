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

static const ush_access_node *find_footer_close(const audio_fixture *fx) {
    const ush_access_node *last = NULL;
    for (size_t i = 0U; i < fx->tree->count; ++i) {
        if (strcmp(fx->tree->nodes[i].name, "Close") == 0) {
            last = &fx->tree->nodes[i];
        }
    }
    if (last != NULL && (float)last->y > fx->ui->dlg.card_rect.y + 80.0f) {
        return last;
    }
    return NULL;
}

static void activate_id(audio_fixture *fx, const char *id) {
    ush_access_request req = {
        .op = "act.activate",
        .node = id,
        .revision = fx->tree->revision,
    };
    const char *err = mzt_access_action(fx->ui, fx->ipc, NULL, fx->tree, &req);
    CHECK(err == NULL);
    draw_frame(fx, fx->width, fx->height);
}

static void activate_node(audio_fixture *fx, const char *name) {
    const ush_access_node *n = find_by_name(fx->tree, name);
    CHECK(n != NULL && (n->flags & USH_ACCESS_ENABLED));
    activate_id(fx, n->id);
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

static void open_combo(audio_fixture *fx, const char *current_label) {
    activate_node(fx, current_label);
    CHECK(fx->ui->dlg.combo.open);
}

static void pick_open_combo_row(audio_fixture *fx, const char *item_label) {
    const mzt_dlg_combo_popup *cb = &fx->ui->dlg.combo;
    CHECK(cb->open);
    int row = -1;
    for (int i = 0; i < cb->count; ++i) {
        if (strcmp(cb->labels[i], item_label) == 0) {
            row = i;
            break;
        }
    }
    CHECK(row >= 0);
    float px = cb->rect.x + 12.0f;
    float py = cb->rect.y + 4.0f + (float)row * 26.0f + 13.0f - (float)cb->scroll_y;
    CHECK(mzt_dialogs_handle_pointer_down(fx->ui, px, py, fx->ipc, NULL));
    CHECK(!fx->ui->dlg.combo.open);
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
            CHECK(find_footer_close(fx) != NULL);
            CHECK(find_by_name(fx->tree, "Apply") == NULL);
            CHECK(find_by_name(fx->tree, "Cancel") == NULL);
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

static void test_live_shared_controls(audio_fixture *fx) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);

    /* Shared mode: fallback is disabled on System managed output, and no-op clicks skip IPC. */
    const ush_access_node *fb = find_by_name(fx->tree, "Use system output if missing");
    CHECK(fb != NULL && !(fb->flags & USH_ACCESS_ENABLED));
    uint64_t ver0 = st->state_version;
    activate_node(fx, "Shared");
    CHECK(st->state_version == ver0);
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);

    /* Transport selection applies immediately; picking the same transport again is a no-op. */
    open_combo(fx, "Auto");
    pick_open_combo_row(fx, "PipeWire");
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    CHECK(strcmp(st->audio_profile.shared_sink, "pipewire") == 0);
    CHECK(st->state_version == ver0 + 1U);
    uint64_t ver_pw = st->state_version;
    open_combo(fx, "PipeWire");
    pick_open_combo_row(fx, "PipeWire");
    CHECK(st->state_version == ver_pw);

    /* Output selection validates device identity when the list shifts behind an open combo. */
    open_combo(fx, "System managed");
    mzt_audio_device orig_ep = st->audio_profile.devices[1];
    snprintf(st->audio_profile.devices[1].id, sizeof(orig_ep.id), "replacement");
    pick_open_combo_row(fx, "FiiO K5 Pro");
    CHECK(fx->ui->dlg.notice_is_error);
    CHECK(st->audio_profile.shared_endpoint[0] == '\0');
    CHECK(st->state_version == ver_pw);
    st->audio_profile.devices[1] = orig_ep;
    draw_frame(fx, 1280, 800);

    /* Valid named endpoint applies immediately and unlocks fallback toggle. */
    open_combo(fx, "System managed");
    pick_open_combo_row(fx, "FiiO K5 Pro");
    CHECK(strcmp(st->audio_profile.shared_endpoint, "fiio-shared") == 0);
    CHECK(!fx->ui->dlg.notice_is_error);
    uint64_t ver_ep = st->state_version;
    open_combo(fx, "FiiO K5 Pro");
    pick_open_combo_row(fx, "FiiO K5 Pro");
    CHECK(st->state_version == ver_ep);

    /* Shared checkboxes apply live without closing. */
    bool sw0 = st->audio_profile.shared_software_volume;
    activate_node(fx, "Muzaiten controls volume");
    CHECK(st->audio_profile.shared_software_volume == !sw0);
    activate_node(fx, "Allow resampling");
    CHECK(st->audio_profile.shared_allow_resample);
    activate_node(fx, "Release output device on pause");
    CHECK(st->audio_profile.shared_release_sink_on_pause);
    activate_node(fx, "Use system output if missing");
    CHECK(st->audio_profile.shared_endpoint_fallback);
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);

    /* ALSA transport disables endpoint routing while preserving the remembered endpoint. */
    open_combo(fx, "PipeWire");
    pick_open_combo_row(fx, "ALSA");
    CHECK(strcmp(st->audio_profile.shared_sink, "alsa") == 0);
    CHECK(strcmp(st->audio_profile.shared_endpoint, "fiio-shared") == 0);
    fb = find_by_name(fx->tree, "Use system output if missing");
    CHECK(fb != NULL && !(fb->flags & USH_ACCESS_ENABLED));
    open_combo(fx, "ALSA");
    pick_open_combo_row(fx, "Auto");
    open_combo(fx, "FiiO K5 Pro");
    pick_open_combo_row(fx, "System managed");
    CHECK(st->audio_profile.shared_endpoint[0] == '\0');
    mzt_dialogs_close(fx->ui, NULL);
}

static void check_direct_device_combo(audio_fixture *fx, uint64_t expected_ver) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);
    open_combo(fx, "FiiO K5 Pro (hw:0)");
    pick_open_combo_row(fx, "FiiO K5 Pro (hw:0) [PipeWire]");
    CHECK(st->state_version == expected_ver);
    CHECK(st->audio_profile.device_cap >= 4U && st->audio_profile.device_count == 3U);

    mzt_audio_device second = {0};
    snprintf(second.id, sizeof(second.id), "alsa-second-dac");
    snprintf(second.hw_path, sizeof(second.hw_path), "hw:1");
    snprintf(second.name, sizeof(second.name), "Second DAC");
    snprintf(second.backend, sizeof(second.backend), "direct");
    second.is_direct = true;
    second.held_by_pipewire = true;
    st->audio_profile.devices[3] = second;
    st->audio_profile.device_count = 4U;
    draw_frame(fx, 1280, 800);

    open_combo(fx, "FiiO K5 Pro (hw:0)");
    snprintf(st->audio_profile.devices[3].id, sizeof(second.id), "replacement-direct");
    pick_open_combo_row(fx, "Second DAC (hw:1) [PipeWire]");
    CHECK(fx->ui->dlg.notice_is_error && st->state_version == expected_ver);
    CHECK(strcmp(st->audio_profile.direct_device_id, "alsa-usb-dac") == 0);

    st->audio_profile.devices[3] = second;
    draw_frame(fx, 1280, 800);
    open_combo(fx, "FiiO K5 Pro (hw:0)");
    pick_open_combo_row(fx, "Second DAC (hw:1) [PipeWire]");
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    CHECK(strcmp(st->audio_profile.direct_device_id, "alsa-second-dac") == 0);

    open_combo(fx, "Second DAC (hw:1)");
    pick_open_combo_row(fx, "FiiO K5 Pro (hw:0) [PipeWire]");
    CHECK(strcmp(st->audio_profile.direct_device_id, "alsa-usb-dac") == 0);
    st->audio_profile.device_count = 3U;
    draw_frame(fx, 1280, 800);
}

static void test_live_bitperfect_takeover_and_close(audio_fixture *fx) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);

    /* Switching to Bit-perfect applies immediately without closing or auto-taking over. */
    uint64_t ver0 = st->state_version;
    activate_node(fx, "Bit-perfect");
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    CHECK(fx->ui->dlg.audio_exclusive && st->audio_profile.exclusive_mode);
    CHECK(st->audio_profile.devices[2].held_by_pipewire);
    CHECK(st->state_version == ver0 + 1U);
    activate_node(fx, "Bit-perfect");
    CHECK(st->state_version == ver0 + 1U);
    check_direct_device_combo(fx, ver0 + 1U);

    /* Take over stays explicit. */
    CHECK(find_by_name(fx->tree, "Take over") != NULL);
    activate_node(fx, "Take over");
    CHECK(!st->audio_profile.devices[2].held_by_pipewire);
    CHECK(find_by_name(fx->tree, "Release") != NULL);

    /* Auto-release toggle, delay stepper, and read-ahead stepper apply immediately without close. */
    activate_node(fx, "Auto-release device");
    CHECK(fx->ui->dlg.audio_auto_release && st->audio_profile.auto_release_exclusive);
    int sec0 = st->audio_profile.auto_release_timeout_sec;
    activate_node(fx, "Increase auto-release delay");
    CHECK(fx->ui->dlg.audio_auto_release_sec > sec0);
    CHECK(st->audio_profile.auto_release_timeout_sec == fx->ui->dlg.audio_auto_release_sec);
    int ra0 = st->audio_profile.read_ahead_mb;
    activate_node(fx, "Increase disk read-ahead");
    CHECK(fx->ui->dlg.audio_read_ahead_mb == ra0 + 16);
    CHECK(st->audio_profile.read_ahead_mb == ra0 + 16);
    CHECK(!fx->ui->dlg.audio_draft_dirty);

    /* Info tooltip and Enter have no IPC side effects; first Escape dismisses only tooltip. */
    uint64_t ver_pre_tip = st->state_version;
    activate_node(fx, "Read-ahead information");
    CHECK(fx->ui->dlg.pb_info_tooltip_open && st->state_version == ver_pre_tip);
    press_key(fx, "Escape");
    CHECK(!fx->ui->dlg.pb_info_tooltip_open && fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    press_key(fx, "Enter");
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE && st->state_version == ver_pre_tip);

    /* Close does not duplicate apply, and reopening shows persisted live state. */
    const ush_access_node *close_btn = find_footer_close(fx);
    CHECK(close_btn != NULL);
    activate_id(fx, close_btn->id);
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE);
    CHECK(st->state_version == ver_pre_tip);

    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(fx->ui->dlg.audio_exclusive);
    CHECK(fx->ui->dlg.audio_auto_release);
    CHECK(fx->ui->dlg.audio_auto_release_sec == st->audio_profile.auto_release_timeout_sec);
    CHECK(fx->ui->dlg.audio_read_ahead_mb == ra0 + 16);

    /* Switch back to Shared: Release stays reachable and validates device identity. */
    activate_node(fx, "Shared");
    CHECK(!st->audio_profile.exclusive_mode);
    CHECK(find_by_name(fx->tree, "Release") != NULL);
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

static void test_missing_devices_and_bounds(audio_fixture *fx) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);

    /* Absent remembered direct card: no Take over or Release, identity kept across live edits. */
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
    uint64_t ver_miss = st->state_version;
    open_combo(fx, "Studio DAC (unavailable)");
    pick_open_combo_row(fx, "Studio DAC (unavailable)");
    CHECK(st->state_version == ver_miss);
    int ra_miss = st->audio_profile.read_ahead_mb;
    activate_node(fx, "Decrease disk read-ahead");
    CHECK(st->audio_profile.read_ahead_mb == ra_miss - 16);
    CHECK(strcmp(st->audio_profile.direct_device_id, "alsa_card.missing") == 0);
    uint64_t ver_esc = st->state_version;
    press_key(fx, "Escape");
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE && st->state_version == ver_esc);

    /* Absent remembered shared endpoint: enables fallback toggle and updates live without close. */
    st->audio_profile.exclusive_mode = false;
    st->audio_profile.shared_endpoint_fallback = false;
    snprintf(st->audio_profile.shared_endpoint, sizeof(st->audio_profile.shared_endpoint), "%s", "travel_dac");
    snprintf(st->audio_profile.shared_endpoint_label, sizeof(st->audio_profile.shared_endpoint_label), "%s",
             "Travel DAC");
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(find_by_name(fx->tree, "Travel DAC (unavailable)") != NULL);
    const ush_access_node *fb = find_by_name(fx->tree, "Use system output if missing");
    CHECK(fb != NULL && (fb->flags & USH_ACCESS_ENABLED));
    activate_node(fx, "Use system output if missing");
    CHECK(fx->ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    CHECK(st->audio_profile.shared_endpoint_fallback);
    CHECK(strcmp(st->audio_profile.shared_endpoint, "travel_dac") == 0);
    mzt_dialogs_close(fx->ui, NULL);

    /* PipeWire tooling unavailable hides Take over / Release even for a present device. */
    snprintf(st->audio_profile.direct_device_id, sizeof(st->audio_profile.direct_device_id), "%s", "alsa-usb-dac");
    st->audio_profile.exclusive_mode = true;
    st->audio_profile.tooling_available = false;
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);
    CHECK(find_by_name(fx->tree, "Take over") == NULL);
    CHECK(find_by_name(fx->tree, "Release") == NULL);

    /* Read-ahead clamps at 0 MB (Off) immediately and disables the decrease button at the floor. */
    st->audio_profile.read_ahead_mb = 16;
    draw_frame(fx, 1280, 800);
    activate_node(fx, "Decrease disk read-ahead");
    CHECK(fx->ui->dlg.audio_read_ahead_mb == 0 && st->audio_profile.read_ahead_mb == 0);
    const ush_access_node *dec = find_by_name(fx->tree, "Decrease disk read-ahead");
    CHECK(dec != NULL && !(dec->flags & USH_ACCESS_ENABLED));
    st->audio_profile.tooling_available = true;
    mzt_dialogs_close(fx->ui, NULL);
}

static void test_failure_and_stale_sync_protection(audio_fixture *fx) {
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(fx->ipc);
    st->audio_profile.exclusive_mode = false;
    st->audio_profile.shared_allow_resample = false;
    st->audio_profile.loaded = true;
    mzt_dialogs_open(fx->ui, MZT_DLG_PLAYBACK_PROFILE, fx->ipc, NULL);
    draw_frame(fx, 1280, 800);

    /* Unloaded profile blocks live writes until backend status arrives. */
    mzt_conn_state orig_conn = st->conn;
    st->conn = MZT_CONN_CONNECTED;
    st->audio_profile.loaded = false;
    uint64_t ver_unloaded = st->state_version;
    activate_node(fx, "Allow resampling");
    CHECK(!st->audio_profile.shared_allow_resample);
    CHECK(st->state_version == ver_unloaded);
    st->audio_profile.loaded = true;
    draw_frame(fx, 1280, 800);

    /* Connected send failure rolls back dialog state and surfaces an error visibly. */
    activate_node(fx, "Allow resampling");
    CHECK(!fx->ui->dlg.audio_allow_resample);
    CHECK(fx->ui->dlg.notice_is_error);
    CHECK(fx->ui->dlg.audio_sync_pending);
    draw_frame(fx, 1280, 800);
    CHECK(!fx->ui->dlg.audio_allow_resample);

    /* Backend error clears sync lock, surfaces notice, and schedules authoritative reconciliation. */
    st->audio_profile.shared_allow_resample = false;
    snprintf(st->dialog_notice, sizeof(st->dialog_notice), "%s", "Backend rejected audio profile.");
    st->dialog_notice_is_error = true;
    st->dialog_notice_rev++;
    draw_frame(fx, 1280, 800);
    CHECK(!fx->ui->dlg.audio_sync_pending);
    CHECK(fx->ui->dlg.audio_error_refresh);
    CHECK(!fx->ui->dlg.audio_allow_resample);
    (void)mzt_dialogs_tick(fx->ui, 100.0);
    CHECK(!fx->ui->dlg.audio_error_refresh);

    st->conn = orig_conn;
    st->dialog_notice[0] = '\0';
    st->dialog_notice_is_error = false;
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
    test_live_shared_controls(&fx);
    test_live_bitperfect_takeover_and_close(&fx);
    test_missing_devices_and_bounds(&fx);
    test_failure_and_stale_sync_protection(&fx);

    mzt_access_destroy(fx.access);
    mzt_ui_destroy(fx.ui);
    mzt_ipc_destroy(fx.ipc);
    mzt_renderer_destroy(fx.renderer);
    puts("Umber audio dialog checks passed");
    return 0;
}
