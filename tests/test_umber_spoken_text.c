#include "ui_access.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_access *plain_state, *spoken_state;
static const ush_access_tree *plain, *spoken;
static umber_frame frame;

static void draw(void) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    for (int i = 0; i < 2; ++i) {
        mzt_ui_post_draw_scrub(ui);
        assert(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
    }
    plain = mzt_access_build(plain_state, ui, st, 1280, 800, true);
    mzt_access_use_frame(spoken_state, &frame);
    spoken = mzt_access_build(spoken_state, ui, st, 1280, 800, true);
    assert(plain && spoken);
}

static const ush_access_node *named(const char *role, const char *name) {
    for (size_t i = 0; i < spoken->count; ++i)
        if ((!role || !strcmp(spoken->nodes[i].role, role)) && !strcmp(spoken->nodes[i].name, name)) return &spoken->nodes[i];
    return NULL;
}

static const char *at_point(const ush_access_tree *tree, double x, double y) {
    for (size_t i = tree->count; i > 0; --i) {
        const ush_access_node *n = &tree->nodes[i - 1];
        if (x >= n->x && y >= n->y && x < n->x + n->width && y < n->y + n->height) return n->id;
    }
    return "";
}

/* A label never takes a point from a control. A panel that scrolls has its labels inside. */
static void controls_keep_their_points(void) {
    for (size_t i = 0; i < plain->count; ++i) {
        const ush_access_node *n = &plain->nodes[i];
        if (!n->actions) continue;
        const double x = n->x + n->width / 2.0, y = n->y + n->height / 2.0;
        const char *before = at_point(plain, x, y);
        for (size_t j = 0; j < plain->count; ++j)
            if (!strcmp(plain->nodes[j].id, before) && (plain->nodes[j].actions & ~(uint32_t)USH_ACCESS_SCROLL))
                assert(!strcmp(before, at_point(spoken, x, y)));
    }
}

static void count_texts(int *drawn, int *before, int *after) {
    const uint64_t owner = mzt_visible_overlay(ui);
    const ush_access_node *front = owner ? &spoken->nodes[1] : &spoken->nodes[0];
    uint32_t from = 0;
    for (uint32_t i = 0; owner && i < frame.count; ++i)
        if (frame.commands[i].kind != UMBER_TEXT && frame.commands[i].w >= 1270 && frame.commands[i].h >= 790) from = i;
    for (uint32_t i = from; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind != UMBER_TEXT || c->length < 2 || c->length > 400) continue;
        if (c->x < (float)front->x || c->y < (float)front->y || c->x > (float)(front->x + front->width) ||
            c->y + c->h / 2 > (float)(front->y + front->height)) continue;
        char text[401];
        memcpy(text, c->text, c->length);
        text[c->length] = '\0';
        size_t n = strlen(text);
        if (n > 3 && (!strcmp(text + n - 3, "...") || !strcmp(text + n - 3, "\xE2\x80\xA6"))) text[n -= 3] = '\0';
        while (n && text[n - 1] == ' ') text[--n] = '\0';
        if (n < 2) continue;
        const ush_access_tree *trees[] = {plain, spoken};
        int *found[] = {before, after};
        for (int t = 0; t < 2; ++t) {
            for (size_t j = 0; j < trees[t]->count; ++j) {
                const ush_access_node *o = &trees[t]->nodes[j];
                if (!strstr(o->name, text) && !strstr(o->value, text) && !strstr(o->description, text)) continue;
                ++*found[t];
                break;
            }
        }
        ++*drawn;
    }
}

/* Nearly every text on the screen can be heard, in each view and dialog. */
static void coverage(void) {
    int drawn = 0, before = 0, after = 0;
    for (int view = MZT_VIEW_QUEUE; view <= MZT_VIEW_DIAGNOSTICS; ++view) {
        mzt_ui_set_view(ui, (mzt_view)view);
        draw();
        count_texts(&drawn, &before, &after);
        controls_keep_their_points();
    }
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    for (int id = MZT_DLG_NONE + 1; id < MZT_DLG_COUNT; ++id) {
        mzt_dialogs_open(ui, (mzt_dialog_id)id, ipc, NULL);
        draw();
        if (ui->dlg.active != MZT_DLG_NONE && !mzt_ui_surface_is_sensitive(ui)) {
            count_texts(&drawn, &before, &after);
            controls_keep_their_points();
        }
        mzt_dialogs_close(ui, NULL);
    }
    printf("%d drawn texts, %d described by controls, %d heard\n", drawn, before, after);
    assert(drawn > 1000 && after * 100 >= drawn * 95);
}

static void rows_and_values(void) {
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw();
    const ush_access_node *row = named("row", "Freddie Freeloader");
    assert(row && strstr(row->description, "Miles Davis") && strstr(row->description, "Kind of Blue"));
    assert(strstr(row->description, "4.5 stars"));
    const ush_access_node *mute = named("button", "Mute");
    assert(mute && strstr(mute->description, "%"));
}

static void messages(void) {
    mzt_ui_set_notice_ex(ui, "Could not save the rating.", true, false, 0);
    draw();
    const ush_access_node *message = named(NULL, "Could not save the rating.");
    assert(message && !strcmp(message->parent_id, "frame/window") && !message->actions);
    mzt_ui_set_notice(ui, NULL);
    draw();
    assert(!named(NULL, "Could not save the rating."));
}

/* Without a frame the tree is what it was, and windows with secrets stay closed. */
static void limits(void) {
    draw();
    size_t labels = 0;
    for (size_t i = 0; i < plain->count; ++i) labels += strstr(plain->nodes[i].id, "/text[") != NULL;
    assert(!labels && spoken->count > plain->count);
    mzt_dialogs_open(ui, MZT_DLG_SCROBBLE_CREDS, ipc, NULL);
    draw();
    assert(mzt_ui_surface_is_sensitive(ui) && spoken->count == plain->count);
    for (size_t i = 0; i < plain->count; ++i)
        assert(!strcmp(plain->nodes[i].description, spoken->nodes[i].description));
    mzt_dialogs_close(ui, NULL);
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
    plain_state = mzt_access_create();
    spoken_state = mzt_access_create();
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    coverage();
    rows_and_values();
    messages();
    limits();
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw();
    for (int spoken_text = 0; spoken_text < 2; ++spoken_text) {
        double start = mzt_now_ms();
        for (int i = 0; i < 200; ++i) {
            if (spoken_text) mzt_access_use_frame(spoken_state, &frame);
            (void)mzt_access_build(spoken_state, ui, mzt_ipc_get_state(ipc), 1280, 800, true);
        }
        printf("%s: %.3f ms for each frame\n", spoken_text ? "with drawn text" : "controls only", (mzt_now_ms() - start) / 200);
    }
    mzt_access_destroy(plain_state);
    mzt_access_destroy(spoken_state);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Spoken text checks passed");
    return 0;
}
