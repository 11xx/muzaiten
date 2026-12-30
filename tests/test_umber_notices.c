#include "ui_access.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "notices:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static mzt_access *access_state;
static mzt_ui *ui;
static mzt_ipc_state *state;
static const ush_access_tree *tree;

static void build(void) {
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 800, state, renderer, &frame));
    tree = mzt_access_build(access_state, ui, state, 1280, 800, true);
    CHECK(tree);
    mzt_ui_post_draw_scrub(ui);
}

static const ush_access_node *named(const char *name, const char *role) {
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].name, name) && !strcmp(tree->nodes[i].role, role)) return &tree->nodes[i];
    return NULL;
}

int main(void) {
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[256] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ipc *ipc = mzt_ipc_create();
    mzt_ipc_load_demo_fixture(ipc);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    access_state = mzt_access_create();
    CHECK(access_state);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);

    /* The floating message, and the persistent one that starts playback. */
    mzt_ui_set_notice(ui, "Could not save the playlist");
    build();
    CHECK(named("Could not save the playlist", "label"));
    mzt_ui_set_open_menu(ui, 8);
    build();
    CHECK(named("Could not save the playlist", "label"));
    CHECK(tree->nodes[1].flags & USH_ACCESS_MODAL);
    mzt_ui_set_open_menu(ui, -1);
    mzt_ui_set_notice(ui, NULL);
    ui->link_notice = "muzaiten is not running. Click here to start it.";
    build();
    const ush_access_node *start = named(ui->link_notice, "button");
    CHECK(start && (start->actions & USH_ACCESS_ACTIVATE));
    ui->link_notice = NULL;
    build();
    CHECK(!named("Could not save the playlist", "label"));

    /* The strips under the player. */
    state->conn = MZT_CONN_CONNECTED;
    snprintf(state->output_warning, sizeof(state->output_warning), "USB DAC missing: system output");
    snprintf(state->stalled_occurrence_id, sizeof(state->stalled_occurrence_id), "occurrence");
    snprintf(state->stall_message, sizeof(state->stall_message), "No data from the server");
    snprintf(state->dsd_device, sizeof(state->dsd_device), "USB DAC");
    state->dsd_prompt_id = 7;
    state->dsd_deadline_ms = (int64_t)mzt_now_ms() + 20000;
    build();
    CHECK(named("USB DAC missing: system output", "label"));
    const ush_access_node *output = named("Audio Output", "button");
    CHECK(output && (output->actions & USH_ACCESS_ACTIVATE));
    CHECK(named("Playback stalled: No data from the server", "label"));
    CHECK(named("Take over USB DAC", "label"));
    CHECK(named("Take Over", "button") && named("Decline", "button"));

    /* An answered or expired prompt leaves nothing behind. */
    state->dsd_prompt_id = 0;
    build();
    CHECK(!named("Take over USB DAC", "label"));
    CHECK(!named("Take Over", "button") && !named("Decline", "button"));

    mzt_access_destroy(access_state);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    return 0;
}
