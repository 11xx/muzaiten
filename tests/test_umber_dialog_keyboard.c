#include "ui_access.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "test_umber_dialog_keyboard line %d: %s\n", __LINE__, #expr);   \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

enum { MAX_STOPS = 512, WIDTH = 1280, HEIGHT = 800 };

typedef struct names {
    char id[MAX_STOPS][160];
    int count;
} names;

static mzt_renderer *g_renderer;
static mzt_access *g_access;
static mzt_ui *g_ui;
static mzt_ipc *g_ipc;

static const ush_access_tree *frame(int w, int h) {
    umber_frame out;
    const mzt_ipc_state *st = mzt_ipc_get_state(g_ipc);
    CHECK(mzt_ui_build_frame(g_ui, w, h, st, g_renderer, &out));
    const ush_access_tree *tree = mzt_access_build(g_access, g_ui, st, w, h, true);
    CHECK(tree != NULL);
    mzt_ui_post_draw_scrub(g_ui);
    return tree;
}

static bool add_name(names *set, const char *id) {
    for (int i = 0; i < set->count; ++i)
        if (strcmp(set->id[i], id) == 0) return false;
    CHECK(set->count < MAX_STOPS);
    snprintf(set->id[set->count++], sizeof(set->id[0]), "%s", id);
    return true;
}

static bool has_name(const names *set, const char *id) {
    for (int i = 0; i < set->count; ++i)
        if (strcmp(set->id[i], id) == 0) return true;
    return false;
}

static void key(SDL_Keycode code, SDL_Keymod mod) {
    CHECK(mzt_dialogs_handle_key(g_ui, code, mod, g_ipc, NULL));
}

static const ush_access_node *focused(const ush_access_tree *tree) {
    for (size_t i = 0U; i < tree->count; ++i)
        if (tree->nodes[i].flags & USH_ACCESS_FOCUSED) return &tree->nodes[i];
    return NULL;
}

/* Every enabled control the pointer can use. Rows of one list count once. */
static void collect_controls(const ush_access_tree *tree, names *out) {
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        if (!(n->flags & USH_ACCESS_ENABLED) || strncmp(n->id, "dialog/", 7U) != 0) continue;
        if (strcmp(n->role, "dialog") == 0 || strcmp(n->role, "label") == 0) continue;
        if (strcmp(n->role, "row") == 0 || strcmp(n->role, "tab") == 0) continue;
        (void)add_name(out, n->id);
    }
}

static bool is_header_close(const char *id) {
    /* Escape does the same, so this one is not a stop of its own. */
    int dialog;
    char tail[16];
    return sscanf(id, "dialog/button[%d,0,1,%15s", &dialog, tail) == 2 && strcmp(tail, "0]") == 0;
}

/* Tab visits everything the pointer can use, scrolling the body as needed. */
static void check_reach(mzt_dialog_id id, int w, int h) {
    static names controls, stops;
    controls.count = stops.count = 0;
    mzt_dialogs_open(g_ui, id, g_ipc, NULL);
    (void)frame(w, h);
    const ush_access_tree *tree = frame(w, h);
    collect_controls(tree, &controls);
    for (int i = 0; i < 160; ++i) {
        key(SDLK_TAB, SDL_KMOD_NONE);
        CHECK(g_ui->dlg.active == id);
        tree = frame(w, h);
        collect_controls(tree, &controls);
        const ush_access_node *n = focused(tree);
        CHECK(n != NULL);
        (void)add_name(&stops, n->id);
    }
    int missing = 0;
    for (int i = 0; i < controls.count; ++i) {
        if (has_name(&stops, controls.id[i]) || is_header_close(controls.id[i])) continue;
        fprintf(stderr, "%s at %dx%d: no keyboard focus for %s\n", mzt_dialog_title(id), w, h, controls.id[i]);
        ++missing;
    }
    CHECK(missing == 0);

    /* Shift+Tab undoes a Tab. */
    char before[160];
    snprintf(before, sizeof(before), "%s", focused(tree)->id);
    key(SDLK_TAB, SDL_KMOD_NONE);
    (void)frame(w, h);
    key(SDLK_TAB, SDL_KMOD_SHIFT);
    CHECK(strcmp(focused(frame(w, h))->id, before) == 0);
    mzt_dialogs_close(g_ui, NULL);
}

static const ush_access_node *tab_to(const char *role, const char *name) {
    for (int i = 0; i < 160; ++i) {
        key(SDLK_TAB, SDL_KMOD_NONE);
        const ush_access_node *n = focused(frame(WIDTH, HEIGHT));
        CHECK(n != NULL);
        if (strcmp(n->role, role) == 0 && (name == NULL || strcmp(n->name, name) == 0)) return n;
    }
    fprintf(stderr, "no stop for %s %s\n", role, name ? name : "");
    exit(1);
}

static void check_use(void) {
    mzt_dialogs_open(g_ui, MZT_DLG_PLAYBACK_PROFILE, g_ipc, NULL);
    (void)frame(WIDTH, HEIGHT);
    CHECK(focused(frame(WIDTH, HEIGHT)) == NULL);

    const ush_access_node *n = tab_to("checkbox", "Allow resampling");
    const bool was = (n->flags & USH_ACCESS_CHECKED) != 0U;
    const mzt_dlg_hit *hit = NULL;
    for (int i = 0; i < g_ui->dlg.hit_count && hit == NULL; ++i)
        if (mzt_dialogs_hit_focused(&g_ui->dlg, &g_ui->dlg.hits[i])) hit = &g_ui->dlg.hits[i];
    CHECK(hit != NULL);
    const float x = hit->rect.x + hit->rect.width * 0.5f, y = hit->rect.y + hit->rect.height * 0.5f;
    key(SDLK_SPACE, SDL_KMOD_NONE);
    n = focused(frame(WIDTH, HEIGHT));
    CHECK(n != NULL && strcmp(n->name, "Allow resampling") == 0);
    CHECK(((n->flags & USH_ACCESS_CHECKED) != 0U) != was);

    /* A click hides the ring, and Tab goes on from where the click was. */
    CHECK(mzt_dialogs_handle_pointer_down(g_ui, x, y, g_ipc, NULL));
    CHECK(focused(frame(WIDTH, HEIGHT)) == NULL);
    key(SDLK_TAB, SDL_KMOD_SHIFT);
    CHECK(focused(frame(WIDTH, HEIGHT)) != NULL);
    key(SDLK_TAB, SDL_KMOD_NONE);
    CHECK(strcmp(focused(frame(WIDTH, HEIGHT))->name, "Allow resampling") == 0);

    /* A list opens with Down, and closing it returns to the control. */
    char combo[160];
    snprintf(combo, sizeof(combo), "%s", tab_to("combobox", NULL)->id);
    key(SDLK_DOWN, SDL_KMOD_NONE);
    CHECK(g_ui->dlg.combo.open);
    (void)frame(WIDTH, HEIGHT);
    key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(!g_ui->dlg.combo.open && strcmp(focused(frame(WIDTH, HEIGHT))->id, combo) == 0);

    (void)tab_to("button", "Close");
    key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(g_ui->dlg.active == MZT_DLG_NONE);

    /* Enter on Cancel must not confirm. */
    mzt_dialogs_confirm(g_ui, MZT_CONFIRM_CLEAR_QUEUE, NULL, g_ipc, NULL);
    const int queued = mzt_ipc_get_state(g_ipc)->queue_total;
    CHECK(queued > 0);
    (void)frame(WIDTH, HEIGHT);
    (void)tab_to("button", "Cancel");
    key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(g_ui->dlg.active == MZT_DLG_NONE && mzt_ipc_get_state(g_ipc)->queue_total == queued);
}

/* A choice keeps the focus on its list, and a saved field is taken up again. */
static void check_order(void) {
    mzt_ui_set_view(g_ui, MZT_VIEW_PLAYLISTS);
    CHECK(mzt_ui_execute_menu_action(g_ui, MZT_ACT_VIEW_PLAYLIST_METADATA, g_ipc, NULL));
    (void)frame(WIDTH, HEIGHT);
    key(SDLK_SPACE, SDL_KMOD_NONE);
    (void)frame(WIDTH, HEIGHT);
    key(SDLK_DOWN, SDL_KMOD_NONE);
    key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(!g_ui->dlg.combo.open && strcmp(focused(frame(WIDTH, HEIGHT))->role, "combobox") == 0);
    for (int i = 0; i < 2; ++i) {
        key(SDLK_TAB, SDL_KMOD_NONE);
        CHECK(strcmp(focused(frame(WIDTH, HEIGHT))->role, "entry") == 0 && g_ui->dlg.inputs[0].focused);
        key(SDLK_RETURN, SDL_KMOD_NONE);
        CHECK(!g_ui->dlg.inputs[0].focused && g_ui->dlg.active == MZT_DLG_PLAYLIST_METADATA);
        (void)frame(WIDTH, HEIGHT);
    }
    mzt_dialogs_close(g_ui, NULL);
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths = {0};
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    g_renderer = mzt_renderer_create(MZT_BACKEND_CPU, WIDTH, HEIGHT, true, false, NULL, &paths, 0, error, sizeof(error));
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

    for (int id = MZT_DLG_SOURCE_DIRS; id < MZT_DLG_COUNT; ++id) {
        /* Tab moves through the choices of Stop After instead of its controls. */
        if (id == MZT_DLG_STOP_AFTER) continue;
        check_reach((mzt_dialog_id)id, WIDTH, HEIGHT);
        check_reach((mzt_dialog_id)id, 420, 340);
    }
    check_use();
    check_order();

    mzt_access_destroy(g_access);
    mzt_ui_destroy(g_ui);
    mzt_ipc_destroy(g_ipc);
    mzt_renderer_destroy(g_renderer);
    puts("test_umber_dialog_keyboard: PASS");
    return 0;
}
