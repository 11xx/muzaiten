#include "ui_internal.h"
#include "ui_access.h"
#include "ui_access_actions.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "catalogue scroll line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static mzt_ui *ui;
static mzt_ipc *client;
static const mzt_ipc_state *state;
static mzt_renderer *renderer;
static int peer;
static char wire[16384];

static char *drain(void) {
    size_t used = 0;
    for (;;) {
        (void)mzt_ipc_poll(client, 0);
        ssize_t n = recv(peer, wire + used, sizeof(wire) - used - 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        CHECK(n > 0);
        used += (size_t)n;
    }
    wire[used] = 0;
    return wire;
}

static int sent(const char *needle) {
    int id = 0;
    CHECK(strstr(drain(), needle));
    CHECK(sscanf(wire, "{\"request_id\":%d", &id) == 1 && id > 0);
    CHECK(strchr(wire, '\n') && !strchr(wire, '\n')[1]);
    return id;
}

static void reply(const char *line) {
    CHECK(write(peer, line, strlen(line)) == (ssize_t)strlen(line));
    CHECK(write(peer, "\n", 1) == 1);
    (void)mzt_ipc_poll(client, 5);
}

static void draw(int height) {
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, height, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
    mzt_ext_page_sync(ui, client);
}

static void key(SDL_Keycode code, SDL_Keymod mod) {
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true}};
    CHECK(mzt_ui_handle_event(ui, &event, client, NULL));
}

static void wheel(float x, float y, float dx, float dy) {
    SDL_Event event = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .mouse_x = x, .mouse_y = y, .x = dx, .y = dy}};
    (void)mzt_ui_handle_event(ui, &event, client, NULL);
}

static bool has_page_more_hit(void) {
    for (int i = 0; i < ui->ext_hit_count; ++i)
        if (ui->ext_hits[i].kind == MZT_EXT_HIT_PAGE_LOAD_MORE) return true;
    return false;
}

static void home(void) {
    CHECK(mzt_ipc_ext_catalogue_open(client, "example", "home"));
    sent("extension-catalogue-open");
    reply("{\"ok\":true,\"route_id\":\"R\",\"extension_id\":\"example\",\"destination\":\"home\"}");
    sent("extension-catalogue-browse");
    reply("{\"ok\":true,\"serial\":1,\"next_cursor\":\"home-2\",\"items\":[{\"title\":\"First\"}],"
          "\"presentation\":{\"components\":[{\"kind\":\"list\",\"rows\":[0]},"
          "{\"kind\":\"action\",\"text\":\"First action\",\"action_index\":3,\"action_row\":0,\"action\":\"invoke\"}]}}");
    /* Tier A: Home eagerly fetches strictly 1 automatic follow-up page once page 1 lands cleanly. */
    draw(640);
    sent("\"cursor\":\"home-2\"");
    CHECK(strstr(wire, "\"destination\":\"home\""));
    CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Loading next page..."));
    reply("{\"ok\":true,\"serial\":2,\"next_cursor\":\"home-3\",\"items\":[{\"title\":\"Second\"}],"
          "\"presentation\":{\"components\":[{\"kind\":\"list\",\"rows\":[0]},"
          "{\"kind\":\"action\",\"text\":\"Second action\",\"action_index\":7,\"action_row\":0,\"action\":\"invoke\"}]}}");
    /* After the 1 eager fetch, Tier B scroll/button rules apply (no second automatic fetch). */
    draw(600);
    CHECK(!drain()[0] && ui->last_ext_max_scroll == 0);
    CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Load next page"));
    CHECK(state->ext_item_count == 2 && state->ext_section_count == 1 && state->ext_sections[0].row_indices[1] == 1);
    CHECK(state->ext_action_count == 2 && state->ext_actions[0].serial == 2 && state->ext_actions[0].action_index == 3);
    CHECK(state->ext_actions[1].action_index == 7 && state->ext_actions[1].action_row == 1);
    wheel(2, 2, 0, -1);
    CHECK(!drain()[0]);
    gishur_box vp;
    CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
    wheel(vp.x + 100, vp.y + 20, 0, -1);
    wheel(vp.x + 100, vp.y + 20, 0, -1);
    sent("\"cursor\":\"home-3\"");
    CHECK(strstr(wire, "\"destination\":\"home\""));
    reply("{\"ok\":true,\"serial\":3,\"next_cursor\":\"home-4\",\"items\":[{\"title\":\"Third\"}]}");
    draw(600);
    sent("\"cursor\":\"home-4\"");
    reply("{\"ok\":true,\"serial\":4,\"next_cursor\":\"home-5\",\"items\":[{\"title\":\"Fourth\"}]}");
    draw(600);
    CHECK(!drain()[0] && state->ext_item_count == 4);
    CHECK(mzt_ipc_ext_catalogue_direct_action_item(client, "play_now", &state->ext_items[0], false));
    sent("\"rows\":[0]");
    CHECK(strstr(wire, "\"serial\":4"));
    reply("{\"ok\":true}");
    if (strstr(drain(), "\"command\":\"queue\"")) reply("{\"ok\":true,\"tracks\":[]}");

    /* Tier A also applies to Explore (strictly 1 eager follow-up per content_id). */
    CHECK(mzt_ipc_ext_catalogue_browse(client, "explore", NULL));
    sent("\"destination\":\"explore\"");
    reply("{\"ok\":true,\"serial\":5,\"next_cursor\":\"exp-2\",\"items\":[{\"title\":\"E1\"}]}");
    draw(640);
    sent("\"cursor\":\"exp-2\"");
    reply("{\"ok\":true,\"serial\":6,\"next_cursor\":\"exp-3\",\"items\":[{\"title\":\"E2\"}]}");
    draw(640);
    CHECK(!drain()[0] && state->ext_item_count == 2);
}

static void search(void) {
    CHECK(mzt_ipc_ext_catalogue_search(client, "old", NULL));
    int old = sent("\"query\":\"old\"");
    CHECK(mzt_ipc_ext_catalogue_search(client, "needle", NULL));
    int current = sent("\"query\":\"needle\"");
    char msg[512];
    snprintf(msg, sizeof(msg), "{\"ok\":true,\"request_id\":%d,\"serial\":5,\"next_cursor\":\"p2\","
             "\"items\":[{\"title\":\"Matched\"}]}", current);
    reply(msg);
    snprintf(msg, sizeof(msg), "{\"ok\":true,\"request_id\":%d,\"serial\":4,\"items\":[]}", old);
    reply(msg);
    draw(640);
    CHECK(state->ext_item_count == 1 && state->ext_page_serial == 5);
    CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Load next page"));
    key(SDLK_END, SDL_KMOD_NONE);
    sent("\"cursor\":\"p2\"");
    CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Loading next page..."));
    CHECK(strstr(wire, "extension-catalogue-search") && strstr(wire, "\"query\":\"needle\""));
    reply("{\"ok\":false,\"error\":\"Try again\",\"code\":\"timeout\"}");
    draw(640);
    key(SDLK_DOWN, SDL_KMOD_NONE);
    CHECK(!drain()[0] && state->ext_page_serial == 5 && state->ext_detail_load_failed);
    CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Retry"));
    mzt_access *accessibility = mzt_access_create();
    const ush_access_tree *tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
    CHECK(tree);
    const ush_access_node *retry = NULL;
    for (size_t i = 0; i < tree->count; ++i) {
        const ush_access_node *node = &tree->nodes[i];
        if (!strncmp(node->id, "extensions/control", 18) && !strcmp(node->name, "Retry")) retry = node;
    }
    CHECK(retry && (retry->actions & USH_ACCESS_ACTIVATE));
    CHECK(!mzt_access_action(ui, client, NULL, tree, &(ush_access_request){
        .op = "act.activate", .node = retry->id, .revision = tree->revision}));
    mzt_access_destroy(accessibility);
    sent("\"cursor\":\"p2\"");
    reply("{\"ok\":true,\"serial\":6,\"items\":[{\"title\":\"Another\"}],\"next_cursor\":\"p3\"}");
    draw(640);
    CHECK(!drain()[0] && state->ext_item_count == 2 && state->ext_items[0].item_serial == 6);
    key(SDLK_END, SDL_KMOD_NONE);
    sent("\"cursor\":\"p3\"");
    reply("{\"ok\":true,\"serial\":7,\"items\":[],\"next_cursor\":\"p4\"}");
    draw(640);
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(!drain()[0] && state->ext_has_more && state->ext_detail_load_failed);
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    sent("\"cursor\":\"p4\"");
    reply("{\"ok\":true,\"serial\":8,\"items\":[{}],\"next_cursor\":\"p4\"}");
    draw(640);
    CHECK(state->ext_page_serial == 7 && state->ext_item_count == 2 && state->ext_detail_load_failed);
    CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Refresh"));
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(!drain()[0]);
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    sent("\"query\":\"needle\"");
    CHECK(!strstr(wire, "cursor"));
    reply("{\"ok\":true,\"serial\":9,\"items\":[{}]}");
    draw(640);
    CHECK(!state->ext_cursor_expired && state->ext_item_count == 1 && !drain()[0]);
}

static void detail(const char *kind) {
    CHECK(mzt_ipc_ext_catalogue_detail(client, "service", "playlist", "P", "playlist"));
    sent("\"refresh\":true");
    char msg[32768];
    int n = snprintf(msg, sizeof(msg), "{\"ok\":true,\"serial\":10,\"collection_kind\":\"%s\","
        "\"ordering\":\"manual\",\"item\":{\"kind\":\"playlist\",\"title\":\"Playlist\","
        "\"source\":{\"item\":\"playlist\",\"key\":\"P\",\"service\":\"service\"}},"
        "\"next_cursor\":\"more\",\"items\":[", kind);
    for (int i = 0; i < 150; i++) {
        n += snprintf(msg + n, sizeof(msg) - (size_t)n,
            "%s{\"title\":\"Title %03d\",\"kind\":\"track\",\"occurrence_key\":\"row-%d\","
            "\"added_at_ms\":1234,\"source\":{\"item\":\"track\",\"key\":\"duplicate\"}}", i ? "," : "", i, i);
        CHECK(n > 0 && (size_t)n + 4 < sizeof(msg));
    }
    strcpy(msg + n, "]}");
    reply(msg);
    ui->ext_scroll_y = 0;
    ui->ext_sort_col = MZT_CK_TITLE;
    draw(640);
    CHECK(state->ext_item_count == 150 && ui->last_ext_max_scroll > 0 && !drain()[0]);
    CHECK(!strcmp(state->ext_items[149].occurrence_key, "row-149") && state->ext_items[0].added_at_ms == 1234);
    CHECK(!strcmp(state->ext_ordering, "manual"));
    if (!strcmp(kind, "finite")) {
        /* Tier C healthy finite detail hides clickable Load more button and uses wider 1.75-viewport lead. */
        CHECK(!has_page_more_hit());
        ui->ext_scroll_y = ui->last_ext_max_scroll - ui->ext_last_vp_h * 1.4;
        draw(640);
        CHECK(!drain()[0]);
        gishur_box vp;
        CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
        wheel(vp.x + 100, vp.y + 40, 0, -1);
        sent("\"cursor\":\"more\"");
        CHECK(!strstr(wire, "refresh") && strstr(wire, "\"key\":\"P\""));
        /* While loading finite detail, passive text renders with zero clickable page-more hit. */
        draw(640);
        CHECK(!has_page_more_hit());
        double y = ui->ext_scroll_y;
        reply("{\"ok\":true,\"serial\":11,\"collection_kind\":\"finite\",\"total_count\":null,"
              "\"items\":[{\"title\":\"AAA\",\"occurrence_key\":\"row-150\",\"kind\":\"track\","
              "\"section_header\":\"Recommended \\u00b7 Example Service\"}]}");
        draw(640);
        CHECK(!drain()[0] && !state->ext_has_more && state->ext_item_count == 151);
        CHECK(state->ext_items[150].row_index == 150 && state->ext_items[0].item_serial == 11);
        CHECK(!strcmp(state->ext_items[150].section_header, "Recommended \xC2\xB7 Example Service"));
        CHECK(ui->ext_scroll_y >= y);
        return;
    }
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(!drain()[0]);
    CHECK(!strcmp(mzt_ext_page_label(state, NULL),
                  !strcmp(kind, "generated") ? "Add recommended tracks" : "Load more tracks"));
    CHECK(has_page_more_hit());
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    sent("\"cursor\":\"more\"");
    CHECK(!strstr(wire, "refresh") && strstr(wire, "\"key\":\"P\""));
    if (!strcmp(kind, "generated")) CHECK(!strcmp(mzt_ext_page_label(state, NULL), "Adding recommended tracks..."));
    double y = ui->ext_scroll_y;
    CHECK(mzt_ext_sel_focus(ui) == 149);
    reply("{\"ok\":true,\"serial\":11,\"collection_kind\":\"finite\",\"total_count\":null,"
          "\"items\":[{\"title\":\"AAA\",\"occurrence_key\":\"row-150\",\"kind\":\"track\"}]}");
    draw(640);
    CHECK(!drain()[0] && !state->ext_has_more && state->ext_item_count == 151);
    CHECK(state->ext_items[150].row_index == 150 && state->ext_items[0].item_serial == 11);
    CHECK(mzt_ext_sel_focus(ui) == 149 && mzt_ext_sel_contains(ui, 149) && ui->ext_scroll_y >= y);
}

static void liked(void) {
    CHECK(mzt_ipc_ext_catalogue_browse(client, "liked", NULL));
    sent("\"destination\":\"liked\"");
    reply("{\"ok\":true,\"serial\":12,\"items\":[{}],\"next_cursor\":\"liked-2\"}");
    draw(640);
    /* Tier B (Liked Songs): no eager auto-fetch on page 1; label is "Load next page". */
    CHECK(!drain()[0] && !strcmp(mzt_ext_page_label(state, NULL), "Load next page"));
    key(SDLK_PAGEDOWN, SDL_KMOD_NONE);
    sent("\"cursor\":\"liked-2\"");
    key(SDLK_UP, SDL_KMOD_NONE);
    reply("{\"ok\":true,\"serial\":13,\"items\":[{}],\"next_cursor\":\"liked-3\"}");
    draw(640);
    CHECK(!drain()[0] && state->ext_item_count == 2);
    key(SDLK_PAGEDOWN, SDL_KMOD_NONE);
    sent("\"cursor\":\"liked-3\"");
    reply("{\"ok\":true,\"serial\":14,\"items\":[{}],\"next_cursor\":\"liked-4\"}");
    draw(620);
    CHECK(!drain()[0] && state->ext_item_count == 3);
}

static void shelves(void) {
    CHECK(mzt_ipc_ext_catalogue_browse(client, "home", NULL));
    sent("\"destination\":\"home\"");
    reply("{\"ok\":true,\"serial\":15,\"items\":[{\"title\":\"A\"},{\"title\":\"B\"}],"
          "\"next_cursor\":\"page\", \"presentation\":{\"components\":["
          "{\"kind\":\"grid\",\"title\":\"Albums\",\"rows\":[0],\"next_cursor\":\"shelf\"},"
          "{\"kind\":\"grid\",\"title\":\"Artists\",\"rows\":[1]}]}}");
    draw(640);
    /* Tier A eager follow-up for Home page 1. */
    sent("\"cursor\":\"page\"");
    reply("{\"ok\":true,\"serial\":15,\"items\":[],\"next_cursor\":\"page-2\"}");
    draw(640);
    CHECK(!drain()[0] && ui->ext_carousel_count >= 1);
    const gishur_box box = ui->ext_carousels[0].rect;
    wheel(box.x + 8, box.y + 10, -1, 0);
    CHECK(!drain()[0]);
    mzt_ext_sel_set_single(ui, 0, 2);
    key(SDLK_RIGHT, SDL_KMOD_NONE);
    sent("\"cursor\":\"shelf\"");
    reply("{\"ok\":true,\"serial\":16,\"items\":[{\"title\":\"C\"}],\"next_cursor\":\"shelf-2\"}");
    draw(640);
    sent("\"cursor\":\"shelf-2\"");
    reply("{\"ok\":true,\"serial\":17,\"items\":[{\"title\":\"D\"}]}");
    draw(640);
    CHECK(state->ext_sections[0].row_count == 3 && state->ext_sections[0].row_indices[2] == 3);
    CHECK(state->ext_sections[1].row_count == 1 && !strcmp(state->ext_next_cursor, "page-2"));
    wheel(box.x + 8, box.y + 10, 1, 0);
    CHECK(!drain()[0]);
}

static void album_scrollbar(void) {
    CHECK(mzt_ipc_ext_catalogue_detail(client, "service", "album", "A", "album"));
    sent("\"refresh\":true");
    reply("{\"ok\":true,\"serial\":18,\"collection_kind\":\"finite\",\"next_cursor\":\"album-2\","
          "\"item\":{\"kind\":\"album\",\"title\":\"Album\"},"
          "\"items\":[{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}]}");
    ui->ext_scroll_y = 0;
    draw(640);
    mzt_sb_rect thumb;
    const mzt_overlay_scrollbar *bar = &ui->ext_sb;
    CHECK(mzt_overlay_sb_handle_rect(bar->last_vp, 0, bar->last_max_scroll, bar->last_page_h, &thumb));
    float x = thumb.x + thumb.w * 0.5f, y = thumb.y + thumb.h * 0.5f;
    SDL_Event down = {.button = {.type=SDL_EVENT_MOUSE_BUTTON_DOWN, .button=SDL_BUTTON_LEFT, .x=x, .y=y}};
    CHECK(mzt_ui_handle_event(ui, &down, client, NULL) && bar->dragging);
    CHECK(!drain()[0]);
    SDL_Event motion = {.motion = {.type=SDL_EVENT_MOUSE_MOTION, .state=SDL_BUTTON_LMASK,
                                  .x=x, .y=y+640, .yrel=640}};
    CHECK(mzt_ui_handle_event(ui, &motion, client, NULL));
    sent("\"cursor\":\"album-2\"");
    CHECK(strstr(wire, "\"key\":\"A\"") && strstr(wire, "\"kind\":\"album\""));
    SDL_Event up = {.button = {.type=SDL_EVENT_MOUSE_BUTTON_UP, .button=SDL_BUTTON_LEFT, .x=x, .y=y+640}};
    (void)mzt_ui_handle_event(ui, &up, client, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    reply("{\"ok\":true,\"serial\":19,\"collection_kind\":\"finite\",\"next_cursor\":\"album-3\",\"items\":[{}]}");
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    draw(640);
    CHECK(!drain()[0] && state->ext_item_count == 25 && state->ext_has_more);
    key(SDLK_END, SDL_KMOD_NONE);
    sent("\"cursor\":\"album-3\"");
    reply("{\"ok\":false,\"error\":\"Expired\",\"code\":\"stale_cursor\"}");
    draw(640);
    CHECK(state->ext_cursor_expired && state->ext_item_count == 25);
    /* Expired cursor on finite detail exposes clickable Refresh recovery button. */
    CHECK(has_page_more_hit() && !strcmp(mzt_ext_page_label(state, NULL), "Refresh"));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    sent("\"refresh\":true");
    CHECK(!strstr(wire, "cursor") && strstr(wire, "\"key\":\"A\""));
    reply("{\"ok\":true,\"serial\":20,\"items\":[]}");
    draw(640);
    CHECK(!state->ext_cursor_expired && !state->ext_has_more && !drain()[0]);
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    client = mzt_ipc_create();
    CHECK(ui && client);
    state = mzt_ipc_get_state(client);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[1];
    CHECK(mzt_ipc_attach_socket(client, pair[0]));
    CHECK(strstr(drain(), "hello"));
    reply("{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    reply("{\"ok\":true,\"subscribed\":true}");
    reply("{\"ok\":true}");
    reply("{\"ok\":true,\"tracks\":[]}");
    reply("{\"ok\":true}");
    home();
    search();
    detail("finite");
    detail("generated");
    detail("unknown");
    liked();
    shelves();
    album_scrollbar();
    close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(client);
    mzt_renderer_destroy(renderer);
    puts("Umber catalogue scrolling passed");
    return 0;
}
