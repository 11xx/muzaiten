#include "studio_bridge.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct pin_fixture {
    mzt_paths paths;
    mzt_renderer *rnd;
    mzt_ipc *ipc;
    mzt_ui *ui;
    mzt_studio_bridge *studio;
    SDL_Window *win;
    SDL_WindowID win_id;
    char pins_dir[PATH_MAX];
    char pins_json[PATH_MAX];
} pin_fixture;

static bool file_exists(const char *path) {
    struct stat st;
    return path != NULL && path[0] != '\0' && stat(path, &st) == 0;
}

static void fixture_init(pin_fixture *fx, const char *subdir) {
    memset(fx, 0, sizeof(*fx));
    const char *state_root = getenv("MUZAITEN_STATE_ROOT");
    assert(state_root != NULL && state_root[0] != '\0');
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &fx->paths));

    int dn = snprintf(fx->pins_dir, sizeof(fx->pins_dir), "%s/%s", state_root, subdir);
    assert(dn > 0 && (size_t)dn < sizeof(fx->pins_dir));
    int jn = snprintf(fx->pins_json, sizeof(fx->pins_json), "%s/pins.json", fx->pins_dir);
    assert(jn > 0 && (size_t)jn < sizeof(fx->pins_json));

    char error[512] = "";
    fx->rnd = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &fx->paths, 0,
                                  error, sizeof(error));
    assert(fx->rnd != NULL);
    fx->ipc = mzt_ipc_create();
    assert(fx->ipc != NULL);
    mzt_ipc_load_demo_fixture(fx->ipc);

    fx->ui = mzt_ui_create(mzt_renderer_measure_core(fx->rnd));
    assert(fx->ui != NULL);
    mzt_ui_attach_renderer(fx->ui, fx->rnd);
    mzt_ui_set_demo_mode(fx->ui, true);
    mzt_ui_apply_preset(fx->ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(fx->ui, MZT_THEME_LIGHT);
    mzt_ui_set_paths(fx->ui, &fx->paths);
    mzt_ui_set_view(fx->ui, MZT_VIEW_LIBRARY);

    fx->studio = mzt_studio_bridge_create(mzt_renderer_measure_core(fx->rnd), &fx->paths, fx->pins_json, false);
    assert(fx->studio != NULL);
    mzt_renderer_set_studio_hooks(fx->rnd, fx->ui, fx->studio);

    fx->win = SDL_CreateWindow("Pin regression fixture", 16, 16, SDL_WINDOW_HIDDEN);
    assert(fx->win != NULL);
    fx->win_id = SDL_GetWindowID(fx->win);
}

static void fixture_destroy(pin_fixture *fx) {
    if (fx->win != NULL) {
        SDL_DestroyWindow(fx->win);
    }
    mzt_studio_bridge_destroy(fx->studio);
    mzt_ui_destroy(fx->ui);
    mzt_ipc_destroy(fx->ipc);
    mzt_renderer_destroy(fx->rnd);
}

static void build_frame(pin_fixture *fx, int w, int h, umber_frame *out_frame) {
    assert(mzt_ui_build_frame(fx->ui, w, h, mzt_ipc_get_state(fx->ipc), fx->rnd, out_frame));
    if (mzt_studio_bridge_has_overlay(fx->studio)) {
        mzt_studio_bridge_sync(fx->studio, fx->ui, fx->rnd, w, h);
    }
}

static bool dispatch_event(pin_fixture *fx, const umber_frame *frame, const SDL_Event *ev,
                           int w, int h, bool *out_studio_consumed) {
    bool consumed = false;
    bool redraw = mzt_studio_bridge_handle_event(fx->studio, fx->ui, fx->rnd, frame, ev,
                                                 w, h, fx->win, &consumed);
    if (out_studio_consumed != NULL) {
        *out_studio_consumed = consumed;
    }
    if (consumed) {
        return redraw;
    }
    return mzt_ui_handle_event(fx->ui, ev, fx->ipc, fx->win);
}

static SDL_Event make_key_event(SDL_WindowID wid, Uint32 type, SDL_Keycode key, SDL_Keymod mod, bool repeat) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.key.windowID = wid;
    ev.key.key = key;
    ev.key.mod = mod;
    ev.key.down = (type == SDL_EVENT_KEY_DOWN);
    ev.key.repeat = repeat;
    return ev;
}

#if MUZAITEN_UMBER_DEV_TOOLS

static SDL_Event make_mouse_event(SDL_WindowID wid, Uint32 type, Uint8 button, float x, float y) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.button.windowID = wid;
    ev.button.button = button;
    ev.button.down = (type == SDL_EVENT_MOUSE_BUTTON_DOWN);
    ev.button.x = x;
    ev.button.y = y;
    return ev;
}

static SDL_Event make_text_event(SDL_WindowID wid, const char *text) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.windowID = wid;
    ev.text.text = text;
    return ev;
}

static bool overlay_contains_text(pin_fixture *fx, int w, int h, const char *needle) {
    uint32_t cmd_count = 0U;
    uint32_t cmd_cap = 256U;
    uint32_t clip_count = 0U;
    uint32_t clip_cap = 32U;
    size_t text_used = 0U;
    size_t text_cap = 8192U;
    umber_command *cmds = calloc(cmd_cap, sizeof(*cmds));
    int32_t *clips = calloc((size_t)clip_cap * 4U, sizeof(*clips));
    char *text = calloc(text_cap, 1U);
    assert(cmds != NULL && clips != NULL && text != NULL);

    bool ok = mzt_studio_bridge_emit_canvas_overlay(fx->studio, fx->ui, w, h,
                                                    &cmds, &cmd_count, &cmd_cap,
                                                    &clips, &clip_count, &clip_cap,
                                                    &text, &text_used, &text_cap);
    bool found = false;
    if (ok) {
        for (uint32_t i = 0U; i < cmd_count; ++i) {
            if (cmds[i].kind == UMBER_TEXT && cmds[i].text != NULL && strstr(cmds[i].text, needle) != NULL) {
                found = true;
                break;
            }
        }
    }
    free(text);
    free(clips);
    free(cmds);
    return found;
}

static void test_settings_sheet_pins(void) {
    pin_fixture fx;
    fixture_init(&fx, "pins-settings");

    mzt_ui_set_sheet(fx.ui, MZT_SHEET_SETTINGS, fx.win);
    assert(mzt_settings_activate(fx.ui, MZT_SETTINGS_FIND, NULL, fx.win));
    assert(fx.ui->active_sheet == MZT_SHEET_SETTINGS);
    assert(fx.ui->hub.searching);
    assert(SDL_TextInputActive(fx.win));
    assert(mzt_ui_overlay_active(fx.ui));
    assert(!mzt_ui_surface_is_sensitive(fx.ui));

    umber_frame uf = {0};
    build_frame(&fx, 1280, 720, &uf);

    SDL_Event f9 = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_F9, SDL_KMOD_NONE, false);
    bool consumed = false;
    assert(dispatch_event(&fx, &uf, &f9, 1280, 720, &consumed));
    assert(consumed);
    assert(mzt_studio_bridge_pins_visible(fx.studio));
    assert(umber_studio_pins_armed(mzt_studio_bridge_pins(fx.studio)) != 0);
    assert(!SDL_TextInputActive(fx.win));
    assert(!file_exists(fx.pins_json));

    gishur_box dark_btn = {0};
    for (int i = 0; i < fx.ui->hub.count; i++)
        if (!strcmp(fx.ui->hub.hits[i].label, "Dark")) dark_btn = fx.ui->hub.hits[i].box;
    assert(dark_btn.width > 0);
    float cx = dark_btn.x + dark_btn.width * 0.5f;
    float cy = dark_btn.y + dark_btn.height * 0.5f;

    SDL_Event down = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_BUTTON_LEFT, cx, cy);
    SDL_Event up = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_UP, SDL_BUTTON_LEFT, cx, cy);
    assert(dispatch_event(&fx, &uf, &down, 1280, 720, &consumed) && consumed);
    (void)dispatch_event(&fx, &uf, &up, 1280, 720, &consumed);
    assert(consumed);
    assert(mzt_ui_get_theme(fx.ui) == MZT_THEME_LIGHT);
    assert(fx.ui->active_sheet == MZT_SHEET_SETTINGS);
    assert(SDL_TextInputActive(fx.win));

    umber_studio_pins *pins = mzt_studio_bridge_pins(fx.studio);
    assert(umber_studio_pins_count(pins) == 1);
    assert(umber_studio_pins_open_index(pins) == 0);
    const umber_studio_pin *p0 = umber_studio_pins_get(pins, 0);
    assert(p0 != NULL);
    assert(strcmp(p0->view, "settings.appearance") == 0);
    uint64_t dark_id = p0->node_id;
    assert(dark_id != 0);
    assert(strcmp(p0->node_label, "settings.Dark") == 0);

    assert(mzt_studio_bridge_process_pending_shot(fx.studio, fx.ui, fx.rnd, &uf));
    assert(file_exists(fx.pins_json));
    assert(file_exists(p0->shot_umbf));

    SDL_Event tab = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_TAB, SDL_KMOD_NONE, false);
    (void)dispatch_event(&fx, &uf, &tab, 1280, 720, &consumed);
    assert(consumed);
    assert(fx.ui->hub.searching);

    SDL_Event note = make_text_event(fx.win_id, "Dark theme chip spacing");
    assert(dispatch_event(&fx, &uf, &note, 1280, 720, &consumed) && consumed);
    SDL_Event enter = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_RETURN, SDL_KMOD_NONE, false);
    assert(dispatch_event(&fx, &uf, &enter, 1280, 720, &consumed) && consumed);
    assert(umber_studio_pins_open_index(pins) == -1);
    assert(strcmp(umber_studio_pins_get(pins, 0)->text, "Dark theme chip spacing") == 0);

    build_frame(&fx, 1440, 900, &uf);
    gishur_box dark_resized = {0};
    assert(mzt_ui_pin_find_box(fx.ui, dark_id, &dark_resized));
    const umber_studio_pin *after = umber_studio_pins_get(pins, 0);
    assert(after->resolved != 0);
    assert(after->resolved_x >= dark_resized.x && after->resolved_x <= dark_resized.x + dark_resized.width);
    assert(after->resolved_y >= dark_resized.y && after->resolved_y <= dark_resized.y + dark_resized.height);

    SDL_Event esc = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_ESCAPE, SDL_KMOD_NONE, false);
    assert(dispatch_event(&fx, &uf, &esc, 1440, 900, &consumed) && consumed);
    assert(!mzt_studio_bridge_pins_visible(fx.studio));
    assert(fx.ui->active_sheet == MZT_SHEET_SETTINGS);
    assert(fx.ui->hub.searching);
    assert(SDL_TextInputActive(fx.win));

    mzt_ui_set_sheet(fx.ui, MZT_SHEET_NONE, fx.win);
    build_frame(&fx, 1440, 900, &uf);
    mzt_studio_bridge_resolve_pins(fx.studio, fx.ui, 1440, 900);
    assert(umber_studio_pins_get(pins, 0)->resolved == 0);

    mzt_ui_set_sheet(fx.ui, MZT_SHEET_SETTINGS, fx.win);
    build_frame(&fx, 1440, 900, &uf);
    mzt_studio_bridge_resolve_pins(fx.studio, fx.ui, 1440, 900);
    assert(umber_studio_pins_get(pins, 0)->resolved != 0);

    mzt_ui_post_draw_scrub(fx.ui);
    fixture_destroy(&fx);
}

static void test_dialog_and_modal_pins(void) {
    pin_fixture fx;
    fixture_init(&fx, "pins-dialogs");

    mzt_dialogs_open(fx.ui, MZT_DLG_PANEL_ORDER, fx.ipc, fx.win);
    assert(fx.ui->dlg.active == MZT_DLG_PANEL_ORDER);
    assert(!mzt_ui_surface_is_sensitive(fx.ui));
    int orig_order0 = fx.ui->dlg.panel_order_draft[0];

    umber_frame uf = {0};
    build_frame(&fx, 1280, 720, &uf);

    gishur_box move_down = {0};
    bool found_btn = false;
    for (int i = 0; i < fx.ui->dlg.hit_count; ++i) {
        if (strcmp(fx.ui->dlg.hits[i].label, "Move down") == 0) {
            move_down = fx.ui->dlg.hits[i].rect;
            found_btn = true;
            break;
        }
    }
    assert(found_btn);

    bool consumed = false;
    SDL_Event f9 = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_F9, SDL_KMOD_NONE, false);
    assert(dispatch_event(&fx, &uf, &f9, 1280, 720, &consumed) && consumed);

    float cx = move_down.x + move_down.width * 0.5f;
    float cy = move_down.y + move_down.height * 0.5f;
    SDL_Event down = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_BUTTON_LEFT, cx, cy);
    SDL_Event up = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_UP, SDL_BUTTON_LEFT, cx, cy);
    assert(dispatch_event(&fx, &uf, &down, 1280, 720, &consumed) && consumed);
    (void)dispatch_event(&fx, &uf, &up, 1280, 720, &consumed);
    assert(consumed);
    assert(fx.ui->dlg.active == MZT_DLG_PANEL_ORDER);
    assert(fx.ui->dlg.panel_order_draft[0] == orig_order0);

    umber_studio_pins *pins = mzt_studio_bridge_pins(fx.studio);
    assert(umber_studio_pins_count(pins) == 1);
    const umber_studio_pin *p0 = umber_studio_pins_get(pins, 0);
    assert(strcmp(p0->view, "dialog.panel-order") == 0);
    assert(strcmp(p0->node_label, "dialog.panel-order.Move down") == 0);

    build_frame(&fx, 1440, 900, &uf);
    assert(umber_studio_pins_get(pins, 0)->resolved != 0);

    SDL_Event esc = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_ESCAPE, SDL_KMOD_NONE, false);
    assert(dispatch_event(&fx, &uf, &esc, 1440, 900, &consumed) && consumed);
    assert(umber_studio_pins_open_index(pins) == -1);
    assert(fx.ui->dlg.active == MZT_DLG_PANEL_ORDER);

    assert(dispatch_event(&fx, &uf, &esc, 1440, 900, &consumed) && consumed);
    assert(!mzt_studio_bridge_pins_visible(fx.studio));
    assert(fx.ui->dlg.active == MZT_DLG_PANEL_ORDER);

    assert(dispatch_event(&fx, &uf, &esc, 1440, 900, &consumed) && !consumed);
    assert(fx.ui->dlg.active == MZT_DLG_NONE);

    /* Classic modal with focused text input preserves input ownership and restores text input. */
    fx.ui->active_modal = MZT_MODAL_TEXT_PROMPT;
    (void)p6_text_input_set_text(&fx.ui->modal_text_input, "My Playlist");
    p6_text_input_set_focused(&fx.ui->modal_text_input, true, 0ULL);
    mzt_ui_sync_text_input(fx.ui, fx.win);
    assert(SDL_TextInputActive(fx.win));
    build_frame(&fx, 1280, 720, &uf);
    assert(fx.ui->popup_modal_rect.visible);

    assert(dispatch_event(&fx, &uf, &f9, 1280, 720, &consumed) && consumed);
    float mx = fx.ui->popup_modal_rect.x + fx.ui->popup_modal_rect.w * 0.5f;
    float my = fx.ui->popup_modal_rect.y + fx.ui->popup_modal_rect.h * 0.5f;
    SDL_Event mdown = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_BUTTON_LEFT, mx, my);
    SDL_Event mup = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_UP, SDL_BUTTON_LEFT, mx, my);
    assert(dispatch_event(&fx, &uf, &mdown, 1280, 720, &consumed) && consumed);
    (void)dispatch_event(&fx, &uf, &mup, 1280, 720, &consumed);
    assert(consumed);
    assert(fx.ui->active_modal == MZT_MODAL_TEXT_PROMPT);
    const umber_studio_pin *mp = umber_studio_pins_get(pins, umber_studio_pins_count(pins) - 1);
    assert(strcmp(mp->view, "modal.text-prompt") == 0);
    assert(strcmp(mp->node_label, "modal.text-prompt.card") == 0);

    SDL_Event mnote = make_text_event(fx.win_id, "Prompt width tight");
    assert(dispatch_event(&fx, &uf, &mnote, 1280, 720, &consumed) && consumed);
    assert(strcmp(p6_text_input_text(&fx.ui->modal_text_input), "My Playlist") == 0);
    assert(dispatch_event(&fx, &uf, &f9, 1280, 720, &consumed) && consumed);
    assert(!mzt_studio_bridge_pins_visible(fx.studio));
    assert(fx.ui->active_modal == MZT_MODAL_TEXT_PROMPT);
    assert(fx.ui->modal_text_input.focused);
    assert(SDL_TextInputActive(fx.win));

    mzt_ui_post_draw_scrub(fx.ui);
    fixture_destroy(&fx);
}

static void test_keybind_capture_and_remove_mouse_up(void) {
    pin_fixture fx;
    fixture_init(&fx, "pins-ownership");

    /* Keybindings dialog: F9 works normally when idle, yields during shortcut capture. */
    mzt_dialogs_open(fx.ui, MZT_DLG_KEYBINDINGS, fx.ipc, fx.win);
    umber_frame uf = {0};
    build_frame(&fx, 1280, 720, &uf);

    bool consumed = false;
    SDL_Event f9_dn = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_F9, SDL_KMOD_NONE, false);
    SDL_Event f9_up = make_key_event(fx.win_id, SDL_EVENT_KEY_UP, SDLK_F9, SDL_KMOD_NONE, false);
    assert(dispatch_event(&fx, &uf, &f9_dn, 1280, 720, &consumed) && consumed);
    assert(mzt_studio_bridge_pins_visible(fx.studio));
    assert(dispatch_event(&fx, &uf, &f9_dn, 1280, 720, &consumed) && consumed);
    assert(!mzt_studio_bridge_pins_visible(fx.studio));

    fx.ui->dlg.kb_capturing = true;
    fx.ui->dlg.rebinding_idx = 0;
    (void)dispatch_event(&fx, &uf, &f9_dn, 1280, 720, &consumed);
    assert(!consumed);
    assert(!mzt_studio_bridge_pins_visible(fx.studio));
    (void)dispatch_event(&fx, &uf, &f9_up, 1280, 720, &consumed);
    assert(!consumed);
    mzt_dialogs_close(fx.ui, fx.win);

    /* Remove button click swallows BOTH LMB down and LMB up so clicks never leak. */
    build_frame(&fx, 1280, 720, &uf);
    gishur_box play_box = {0};
    assert(mzt_ui_find_node_box(fx.ui, ID_BTN_PLAY, &play_box));
    assert(mzt_studio_bridge_drop_pin_at(fx.studio, fx.ui,
                                         play_box.x + play_box.width * 0.5f,
                                         play_box.y + play_box.height * 0.5f,
                                         1280, 720) == 0);
    mzt_studio_bridge_arm_pin_mode(fx.studio, false);
    mzt_studio_bridge_sync(fx.studio, fx.ui, fx.rnd, 1280, 720);
    assert(mzt_renderer_draw(fx.rnd, &uf, false, true));

    umber_studio_pin_card_view cv = {0};
    assert(umber_studio_pins_card_view(mzt_studio_bridge_pins(fx.studio), &cv) != 0);
    float rx = cv.remove_box.x + cv.remove_box.w * 0.5f;
    float ry = cv.remove_box.y + cv.remove_box.h * 0.5f;
    SDL_Event rdown = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_BUTTON_LEFT, rx, ry);
    SDL_Event rup = make_mouse_event(fx.win_id, SDL_EVENT_MOUSE_BUTTON_UP, SDL_BUTTON_LEFT, rx, ry);
    assert(dispatch_event(&fx, &uf, &rdown, 1280, 720, &consumed) && consumed);
    assert(umber_studio_pins_count(mzt_studio_bridge_pins(fx.studio)) == 0);
    (void)dispatch_event(&fx, &uf, &rup, 1280, 720, &consumed);
    assert(consumed);

    /* Window hidden disarms pins and stops text input with zero writes. */
    mzt_studio_bridge_arm_pin_mode(fx.studio, true);
    assert(mzt_studio_bridge_pins_visible(fx.studio));
    mzt_studio_bridge_on_window_hidden(fx.studio, fx.ui, fx.win);
    assert(!mzt_studio_bridge_pins_visible(fx.studio));
    assert(umber_studio_pins_armed(mzt_studio_bridge_pins(fx.studio)) == 0);
    assert(!SDL_TextInputActive(fx.win));

    mzt_ui_post_draw_scrub(fx.ui);
    fixture_destroy(&fx);
}

static void assert_sensitive_refusal(pin_fixture *fx, const char *secret_sample, bool expect_text_active) {
    assert(mzt_ui_surface_is_sensitive(fx->ui));
    umber_frame uf = {0};
    build_frame(fx, 1280, 720, &uf);

    bool consumed = false;
    SDL_Event f9 = make_key_event(fx->win_id, SDL_EVENT_KEY_DOWN, SDLK_F9, SDL_KMOD_NONE, false);
    assert(dispatch_event(fx, &uf, &f9, 1280, 720, &consumed) && consumed);
    assert(!mzt_studio_bridge_pins_visible(fx->studio));
    assert(umber_studio_pins_armed(mzt_studio_bridge_pins(fx->studio)) == 0);
    assert(mzt_studio_bridge_pin_refusal_active(fx->studio, (uint64_t)mzt_now_ms()));
    assert(mzt_studio_bridge_has_overlay(fx->studio));
    assert(overlay_contains_text(fx, 1280, 720, "Spatial pins unavailable"));
    if (secret_sample != NULL && secret_sample[0] != '\0') {
        assert(!overlay_contains_text(fx, 1280, 720, secret_sample));
    }
    if (expect_text_active) {
        assert(SDL_TextInputActive(fx->win));
    }
    assert(mzt_studio_bridge_drop_pin_at(fx->studio, fx->ui, 640.0f, 360.0f, 1280, 720) == -1);
    assert(!file_exists(fx->pins_json));
    mzt_ui_post_draw_scrub(fx->ui);
}

static void test_sensitive_surfaces_refused(void) {
    pin_fixture fx;
    fixture_init(&fx, "pins-sensitive");

    /* 1. MZT_SHEET_AUTH with active password input & revealed secret */
    mzt_ui_apply_sheet_demo_state(fx.ui, MZT_SHEET_AUTH, fx.ipc);
    p6_password_set_reveal(&fx.ui->auth_password, true);
    mzt_ui_sync_text_input(fx.ui, fx.win);
    assert(SDL_TextInputActive(fx.win));
    assert_sensitive_refusal(&fx, "demo-service-token-masked", true);
    mzt_ui_set_sheet(fx.ui, MZT_SHEET_NONE, fx.win);

    /* Leaving sensitive surface clears refusal banner cleanly on sync. */
    umber_frame uf = {0};
    build_frame(&fx, 1280, 720, &uf);
    assert(!mzt_studio_bridge_pin_refusal_active(fx.studio, (uint64_t)mzt_now_ms()));

    /* 2. MZT_DLG_SCROBBLE_CREDS */
    mzt_dialogs_open(fx.ui, MZT_DLG_SCROBBLE_CREDS, fx.ipc, fx.win);
    assert(p6_password_insert_utf8(&fx.ui->dlg.scrob_token_pw, "scrob-secret-999", 16U) == P6_OK);
    p6_password_set_focused(&fx.ui->dlg.scrob_token_pw, true);
    mzt_ui_sync_text_input(fx.ui, fx.win);
    assert_sensitive_refusal(&fx, "scrob-secret-999", true);
    mzt_dialogs_close(fx.ui, fx.win);

    /* 3. MZT_DLG_MPD_CONFIG */
    mzt_dialogs_open(fx.ui, MZT_DLG_MPD_CONFIG, fx.ipc, fx.win);
    assert(p6_password_insert_utf8(&fx.ui->dlg.scrob_token_pw, "mpd-pass-777", 12U) == P6_OK);
    p6_password_set_focused(&fx.ui->dlg.scrob_token_pw, true);
    mzt_ui_sync_text_input(fx.ui, fx.win);
    assert_sensitive_refusal(&fx, "mpd-pass-777", true);
    mzt_dialogs_close(fx.ui, fx.win);

    /* 4. MZT_DLG_EXTENSION_WORKFLOW copy credentials (workflow == 2) */
    mzt_dialogs_open_extension_workflow(fx.ui, "example.service", 2, fx.ipc, fx.win);
    assert_sensitive_refusal(&fx, NULL, false);
    mzt_dialogs_close(fx.ui, fx.win);

    /* 5. Pending pin shot queued on Library must be cancelled if sensitive surface opens before capture. */
    build_frame(&fx, 1280, 720, &uf);
    assert(mzt_studio_bridge_drop_pin_at(fx.studio, fx.ui, 120.0f, 50.0f, 1280, 720) == 0);
    assert(umber_studio_pins_pending_shot(mzt_studio_bridge_pins(fx.studio)) == 0);
    const umber_studio_pin *pending_pin = umber_studio_pins_get(mzt_studio_bridge_pins(fx.studio), 0);
    char shot_jxl[UMBER_STUDIO_PIN_PATH_MAX];
    char shot_umbf[UMBER_STUDIO_PIN_PATH_MAX];
    (void)snprintf(shot_jxl, sizeof(shot_jxl), "%s", pending_pin->shot_png);
    (void)snprintf(shot_umbf, sizeof(shot_umbf), "%s", pending_pin->shot_umbf);

    mzt_ui_apply_sheet_demo_state(fx.ui, MZT_SHEET_AUTH, fx.ipc);
    assert(mzt_ui_build_frame(fx.ui, 1280, 720, mzt_ipc_get_state(fx.ipc), fx.rnd, &uf));
    assert(!mzt_studio_bridge_process_pending_shot(fx.studio, fx.ui, fx.rnd, &uf));
    assert(umber_studio_pins_pending_shot(mzt_studio_bridge_pins(fx.studio)) == -1);
    assert(mzt_studio_bridge_pin_refusal_active(fx.studio, (uint64_t)mzt_now_ms()));
    assert(!file_exists(shot_jxl));
    assert(!file_exists(shot_umbf));
    assert(!file_exists(fx.pins_json));

    /* Refusal banner expires via mzt_studio_bridge_tick. */
    uint64_t future_ms = (uint64_t)mzt_now_ms() + 10000ULL;
    assert(mzt_studio_bridge_tick(fx.studio, future_ms));
    assert(!mzt_studio_bridge_pin_refusal_active(fx.studio, future_ms));

    /* Clear dirty flag so destroy does not write uncaptured test pin. */
    (void)umber_studio_pins_remove(mzt_studio_bridge_pins(fx.studio), 0);
    mzt_ui_set_sheet(fx.ui, MZT_SHEET_NONE, fx.win);
    mzt_ui_post_draw_scrub(fx.ui);
    fixture_destroy(&fx);
}

#else

static void test_devtools_off_inert(void) {
    pin_fixture fx;
    fixture_init(&fx, "pins-disabled");
    assert(!mzt_studio_bridge_is_enabled());

    mzt_ui_set_sheet(fx.ui, MZT_SHEET_SETTINGS, fx.win);
    umber_frame uf = {0};
    build_frame(&fx, 1280, 720, &uf);

    bool consumed = false;
    SDL_Event f9 = make_key_event(fx.win_id, SDL_EVENT_KEY_DOWN, SDLK_F9, SDL_KMOD_NONE, false);
    (void)dispatch_event(&fx, &uf, &f9, 1280, 720, &consumed);
    assert(!consumed);
    assert(!mzt_studio_bridge_has_overlay(fx.studio));
    assert(!mzt_studio_bridge_pin_refusal_active(fx.studio, (uint64_t)mzt_now_ms()));
    assert(!file_exists(fx.pins_json));

    fixture_destroy(&fx);
}

#endif

int main(void) {
#if MUZAITEN_UMBER_DEV_TOOLS
    test_settings_sheet_pins();
    test_dialog_and_modal_pins();
    test_keybind_capture_and_remove_mouse_up();
    test_sensitive_surfaces_refused();
#else
    test_devtools_off_inert();
#endif
    puts("test_umber_pins: PASS");
    return 0;
}
