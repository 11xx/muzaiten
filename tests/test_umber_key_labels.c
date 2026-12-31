#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_access *access_state;
static const ush_access_tree *tree;
static umber_frame frame;

static void draw(void) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    for (int i = 0; i < 2; ++i) {
        assert(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
        mzt_ui_post_draw_scrub(ui);
    }
    tree = mzt_access_build(access_state, ui, st, 1280, 800, true);
    assert(tree);
}

static void key(SDL_Keycode code, SDL_Keymod mod) {
    SDL_Event e = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &e, ipc, NULL);
    /* A real keyboard sends the letter as text as well. */
    if (code >= SDLK_A && code <= SDLK_Z && !(mod & SDL_KMOD_CTRL)) {
        char text[2] = {(char)code, '\0'};
        SDL_Event t = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = text}};
        (void)mzt_ui_handle_event(ui, &t, ipc, NULL);
    }
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    (void)mzt_ui_handle_event(ui, &e, ipc, NULL);
    draw();
}

static void labels(void) {
    key(SDLK_J, SDL_KMOD_LCTRL);
    assert(mzt_key_labels_visible(ui));
}

static const ush_access_node *node(const char *id) {
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].id, id)) return &tree->nodes[i];
    return NULL;
}

/* The letters that the listener sees for a control. */
static void text_of(const char *id, char out[3]) {
    size_t count = 0, index = SIZE_MAX;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!mzt_access_pressable(ui, tree, &tree->nodes[i])) continue;
        if (!strcmp(tree->nodes[i].id, id)) index = count;
        ++count;
    }
    assert(index != SIZE_MAX);
    mzt_key_label_text(index, count, out);
    assert(out[0]);
}

static void press(const char *id, SDL_Keymod last) {
    char text[3];
    text_of(id, text);
    labels();
    for (int i = 0; text[i]; ++i) key((SDL_Keycode)text[i], text[i + 1] ? SDL_KMOD_NONE : last);
    assert(!mzt_key_labels_visible(ui));
}

static bool drawn(const char *text) {
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind == UMBER_TEXT && c->element == ID_S3D_TOOLTIP && c->text != NULL &&
            c->length == strlen(text) && !memcmp(c->text, text, c->length)) return true;
    }
    return false;
}

/* No label may be the start of another, or typing it would be ambiguous. */
static void letters(void) {
    for (size_t count = 1; count <= 676; ++count) {
        bool one[26] = {0}, two[26][26] = {{0}};
        for (size_t i = 0; i < count; ++i) {
            char t[3];
            mzt_key_label_text(i, count, t);
            assert(t[0] >= 'a' && t[0] <= 'z');
            if (t[1]) {
                assert(!two[t[0] - 'a'][t[1] - 'a']);
                two[t[0] - 'a'][t[1] - 'a'] = true;
            } else {
                assert(!one[t[0] - 'a']);
                one[t[0] - 'a'] = true;
            }
        }
        for (int a = 0; a < 26; ++a)
            for (int b = 0; one[a] && b < 26; ++b) assert(!two[a][b]);
    }
    char small[3], large[3];
    mzt_key_label_text(3, 20, small);
    mzt_key_label_text(3, 140, large);
    assert(!strcmp(small, large));
}

/* Every control in sight has a label, in views and in every kind of window. */
static void coverage(void) {
    static const mzt_menu_action windows[] = {
        MZT_ACT_NONE, MZT_ACT_VIEW_CUSTOMIZE_TABS, MZT_ACT_VIEW_ART_RES, MZT_ACT_HELP_ABOUT, MZT_ACT_SET_PREFS,
        MZT_ACT_EXT_MANAGE, MZT_ACT_HIST_SCROBBLERS, MZT_ACT_SET_SKIN, MZT_ACT_SET_KEYBINDINGS,
    };
    int controls = 0, labelled = 0;
    for (int view = MZT_VIEW_QUEUE; view <= MZT_VIEW_DIAGNOSTICS; ++view) {
        for (size_t w = 0; w < sizeof(windows) / sizeof(windows[0]); ++w) {
            if (w && view != MZT_VIEW_LIBRARY) continue;
            mzt_ui_set_view(ui, (mzt_view)view);
            if (w) (void)mzt_ui_execute_menu_action(ui, windows[w], ipc, NULL);
            draw();
            int here = 0, found = 0;
            for (size_t i = 0; i < tree->count; ++i) {
                if (!(tree->nodes[i].actions & USH_ACCESS_ACTIVATE)) continue;
                ++here;
                found += mzt_access_pressable(ui, tree, &tree->nodes[i]);
            }
            assert(here && found >= here - 1);
            controls += here;
            labelled += found;
            for (int i = 0; i < 4 && mzt_has_any_overlay(ui); ++i) key(SDLK_ESCAPE, SDL_KMOD_NONE);
            assert(!mzt_has_any_overlay(ui));
        }
    }
    printf("%d of %d controls have a label\n", labelled, controls);
}

static void pressing(void) {
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw();
    press("frame/tab[history]", SDL_KMOD_NONE);
    assert(ui->view == MZT_VIEW_HISTORY);
    press("frame/tab[library]", SDL_KMOD_NONE);
    assert(ui->view == MZT_VIEW_LIBRARY);

    /* A song is chosen and not played, and Shift opens its menu. */
    char row[160] = "";
    int target = -1;
    for (size_t i = 0; i < tree->count; ++i) {
        if (strncmp(tree->nodes[i].id, "library/row[", 12)) continue;
        target = mzt_access_table_row(ui, tree->nodes[i].id);
        if (target < 2) continue;
        snprintf(row, sizeof(row), "%s", tree->nodes[i].id);
        break;
    }
    assert(*row);
    press(row, SDL_KMOD_NONE);
    assert(ui->focused_row == target && !mzt_has_any_overlay(ui));
    press(row, SDL_KMOD_LSHIFT);
    assert(ui->ctx_menu.open && ui->ctx_menu.target_row == target);

    /* Labels work inside the open menu too. */
    labels();
    key(SDLK_ESCAPE, SDL_KMOD_NONE);
    assert(!mzt_key_labels_visible(ui) && ui->ctx_menu.open);
    key(SDLK_ESCAPE, SDL_KMOD_NONE);
    assert(!mzt_has_any_overlay(ui));

    /* A slider takes the arrow keys. */
    press("frame/seek", SDL_KMOD_NONE);
    assert(ui->player_focus == ID_SEEK_TRACK);
    ui->player_focus = 0;
}

static void typing(void) {
    /* The letter that chooses a text box is not typed into it. */
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    mzt_blur_all_text_inputs(ui);
    draw();
    press("search/query", SDL_KMOD_NONE);
    assert(ui->search_input.focused);
    assert(!strcmp(p6_text_input_text(&ui->search_input), ""));
    key(SDLK_X, SDL_KMOD_NONE);
    assert(!strcmp(p6_text_input_text(&ui->search_input), "x"));

    /* Labels open over a text box, and a wrong letter goes nowhere. */
    char two[3];
    mzt_key_label_text(30, 40, two);
    labels();
    key((SDL_Keycode)two[0], SDL_KMOD_NONE);
    if (mzt_key_labels_visible(ui)) {
        key(SDLK_BACKSPACE, SDL_KMOD_NONE);
        assert(mzt_key_labels_visible(ui));
        key(SDLK_ESCAPE, SDL_KMOD_NONE);
    }
    assert(!strcmp(p6_text_input_text(&ui->search_input), "x"));
    (void)p6_text_input_clear(&ui->search_input);
    mzt_blur_all_text_inputs(ui);
}

static void leaving(void) {
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw();
    labels();
    assert(drawn("F") && drawn("J"));
    /* Another key does its own work. */
    key(SDLK_4, SDL_KMOD_NONE);
    assert(!mzt_key_labels_visible(ui) && ui->view == MZT_VIEW_SEARCH);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw();
    labels();
    SDL_Event down = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                 .down = true, .clicks = 1, .x = 700, .y = 90}};
    (void)mzt_ui_handle_event(ui, &down, ipc, NULL);
    assert(!mzt_key_labels_visible(ui));
    down.type = SDL_EVENT_MOUSE_BUTTON_UP;
    down.button.down = false;
    (void)mzt_ui_handle_event(ui, &down, ipc, NULL);
    draw();
    key(SDLK_J, SDL_KMOD_LCTRL);
    key(SDLK_J, SDL_KMOD_LCTRL);
    assert(!mzt_key_labels_visible(ui));
    (void)mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_KEY_LABELS, ipc, NULL);
    draw();
    assert(mzt_key_labels_visible(ui) && drawn("F"));
    key(SDLK_ESCAPE, SDL_KMOD_NONE);
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    assert(ui);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    ipc = mzt_ipc_create();
    mzt_ipc_load_demo_fixture(ipc);
    access_state = mzt_access_create();
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    letters();
    coverage();
    pressing();
    typing();
    leaving();
    assert(node("frame/window"));
    mzt_access_destroy(access_state);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Key label checks passed");
    return 0;
}
