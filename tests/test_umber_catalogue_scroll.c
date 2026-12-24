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
        /* Tier C healthy finite detail hides clickable Load more button and uses wider 1.75-viewport lead to last real row. */
        CHECK(!has_page_more_hit());
        ui->ext_scroll_y = ui->last_ext_real_max_scroll - ui->ext_last_vp_h * 1.4;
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
    /* Inline tail scrolls with the track list: not visible at scroll 0, revealed after End + draw. */
    CHECK(!has_page_more_hit());
    key(SDLK_END, SDL_KMOD_NONE);
    draw(640);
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

    /* Pin #24 + #25: carousel end padding, 36x36 arrows, and hover-only 44x44 play overlay */
    {
        CHECK(mzt_ipc_ext_catalogue_browse(client, "home", NULL));
        sent("\"destination\":\"home\"");
        reply("{\"ok\":true,\"serial\":30,\"items\":["
              "{\"title\":\"C0\",\"playable\":true},"
              "{\"title\":\"C1\",\"playable\":true},"
              "{\"title\":\"C2\",\"playable\":true},"
              "{\"title\":\"C3\",\"playable\":true},"
              "{\"title\":\"C4\",\"playable\":true},"
              "{\"title\":\"C5\",\"playable\":true},"
              "{\"title\":\"C6\",\"playable\":true},"
              "{\"title\":\"C7\",\"playable\":true},"
              "{\"title\":\"C8\",\"playable\":true},"
              "{\"title\":\"C9\",\"playable\":true},"
              "{\"title\":\"Other\",\"kind\":\"artist\"}"
              "],\"presentation\":{\"components\":["
              "{\"kind\":\"grid\",\"title\":\"Deck\",\"rows\":[0,1,2,3,4,5,6,7,8,9]},"
              "{\"kind\":\"grid\",\"title\":\"Artists\",\"rows\":[10]}]}}");
        mzt_ext_sel_clear(ui);
        ui->mouse_x = 0.0f;
        ui->mouse_y = 0.0f;
        draw(640);
        CHECK(ui->ext_carousel_count >= 1);
        gishur_box car = ui->ext_carousels[0].rect;
        gishur_box c0 = {0};
        bool found_c0 = false;
        for (int i = 0; i < ui->ext_hit_count; ++i) {
            CHECK(ui->ext_hits[i].kind != MZT_EXT_HIT_CARD_PLAY);
            if (ui->ext_hits[i].kind == MZT_EXT_HIT_CARD && ui->ext_hits[i].index == 0) {
                found_c0 = true;
                c0 = ui->ext_hits[i].rect;
            }
        }
        CHECK(found_c0);
        /* Hover card 0 -> 44x44 play overlay appears and 36x36 next arrow appears */
        ui->mouse_x = c0.x + 12.0f;
        ui->mouse_y = c0.y + 12.0f;
        draw(640);
        bool found_p0 = false, found_nxt = false;
        gishur_box p0 = {0}, nxt = {0};
        for (int i = 0; i < ui->ext_hit_count; ++i) {
            if (ui->ext_hits[i].kind == MZT_EXT_HIT_CARD_PLAY && ui->ext_hits[i].index == 0) {
                found_p0 = true;
                p0 = ui->ext_hits[i].rect;
            }
            if (ui->ext_hits[i].kind == MZT_EXT_HIT_CAROUSEL_NEXT && ui->ext_hits[i].index == 0) {
                found_nxt = true;
                nxt = ui->ext_hits[i].rect;
            }
        }
        CHECK(found_p0 && p0.width == 44.0f && p0.height == 44.0f);
        CHECK(found_nxt && nxt.width == 36.0f && nxt.height == 36.0f);
        /* Scroll to end -> last card stops cleanly to the left of the right arrow footprint */
        double max_sx = ui->ext_sec_scroll[0].sb.last_max_scroll;
        CHECK(max_sx > 44.0);
        mzt_ext_sec_set_scroll_x(ui, 0, max_sx, max_sx);
        ui->mouse_x = car.x + 16.0f;
        ui->mouse_y = car.y + 16.0f;
        draw(640);
        bool found_last = false;
        gishur_box last_card = {0};
        for (int i = 0; i < ui->ext_hit_count; ++i) {
            if (ui->ext_hits[i].kind == MZT_EXT_HIT_CARD && ui->ext_hits[i].index == 9) {
                found_last = true;
                last_card = ui->ext_hits[i].rect;
            }
        }
        CHECK(found_last && last_card.x + last_card.width <= nxt.x - 3.5f);
    }

    /* Pin #12, #14, #15, #16: row visual polish and tooltip hygiene in Queue view */
    {
        const mzt_theme *dark = mzt_theme_get(MZT_THEME_DARK);
        const mzt_theme *light = mzt_theme_get(MZT_THEME_LIGHT);
        CHECK(((dark->star_empty >> 24) & 0xFFU) <= 48U);
        CHECK(((light->star_empty >> 24) & 0xFFU) <= 48U);
        CHECK((dark->star_filled & 0xFFU) >= 220U);

        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        mzt_track qitems[3];
        memset(qitems, 0, sizeof(qitems));
        qitems[0].index = 0;
        snprintf(qitems[0].occurrence_id, sizeof(qitems[0].occurrence_id), "occ-0");
        snprintf(qitems[0].title, sizeof(qitems[0].title), "Short");
        snprintf(qitems[0].artist, sizeof(qitems[0].artist), "Art");
        snprintf(qitems[0].album, sizeof(qitems[0].album), "Alb");
        snprintf(qitems[0].path, sizeof(qitems[0].path), "muzaiten-ext:fixture/opaque-id");
        qitems[1].index = 1;
        snprintf(qitems[1].occurrence_id, sizeof(qitems[1].occurrence_id), "occ-1");
        snprintf(qitems[1].title, sizeof(qitems[1].title), "Gone");
        snprintf(qitems[1].artist, sizeof(qitems[1].artist), "Art");
        snprintf(qitems[1].album, sizeof(qitems[1].album), "Alb");
        snprintf(qitems[1].path, sizeof(qitems[1].path), "/music/gone.flac");
        qitems[1].missing = true;
        qitems[2].index = 2;
        snprintf(qitems[2].occurrence_id, sizeof(qitems[2].occurrence_id), "occ-2");
        snprintf(qitems[2].title, sizeof(qitems[2].title),
                 "An Extraordinarily Long Track Title That Will Definitely Overflow The Queue Title Column "
                 "Even On A Wide Desktop Viewport With Very Generous Column Proportions");
        snprintf(qitems[2].artist, sizeof(qitems[2].artist), "Art");
        snprintf(qitems[2].album, sizeof(qitems[2].album), "Alb");
        snprintf(qitems[2].path, sizeof(qitems[2].path), "/music/long.flac");

        mzt_ipc_state syn = *state;
        syn.queue_items = qitems;
        syn.queue_count = 3U;
        syn.queue_total = 3;
        syn.queue_slice_offset = 0;
        syn.queue_revision = 40U;
        syn.queue_slice_revision = 40U;
        syn.initial_queue_done = true;
        syn.is_playing = true;
        syn.current_index = 0;
        snprintf(syn.current_occurrence_id, sizeof(syn.current_occurrence_id), "occ-0");
        syn.queue_can_generate = true;
        mzt_queue_frame_sync(ui, &syn);

        umber_frame f;
        ui->mouse_x = 0.0f;
        ui->mouse_y = 0.0f;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, &syn, renderer, &f));

        /* Pin #12: no green left border bar on playing row; Pin #15: 3 ok_green EQ bars in # column */
        int idx_col = -1, title_col = -1;
        for (int c = 0; c < ui->active_col_count; ++c) {
            if (ui->active_cols[c].col_kind == COL_KIND_INDEX) idx_col = c;
            if (ui->active_cols[c].col_kind == COL_KIND_TITLE) title_col = c;
        }
        CHECK(idx_col >= 0 && title_col >= 0);
        int eq_bars = 0;
        for (uint32_t i = 0U; i < f.count; ++i) {
            const umber_command *cmd = &f.commands[i];
            if (cmd->kind == UMBER_FILL && cmd->element == (uint32_t)ID_ROW_BASE) {
                CHECK(!(cmd->colour == ui->theme->ok_green && cmd->w <= 5.0f));
            }
            if (cmd->kind == UMBER_FILL && cmd->element == (uint32_t)(ID_ROW_BASE + 1U + (uint32_t)idx_col) &&
                cmd->colour == ui->theme->ok_green) {
                eq_bars++;
            }
            /* Pin #13: load more button is ghost style without border at rest */
            if (cmd->element == (uint32_t)ID_BTN_LOAD_MORE) {
                CHECK(cmd->kind != UMBER_BORDER);
                CHECK(cmd->kind != UMBER_FILL);
            }
        }
        CHECK(eq_bars == 3);

        /* Pin #14: short ext row shows NO raw URI tooltip; missing row shows File unavailable; truncated title shows full title */
        gishur_box r0 = {0}, r1 = {0}, t2 = {0};
        CHECK(mzt_find_box(&ui->last_gframe, ID_ROW_BASE, &r0));
        CHECK(mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 16U, &r1));
        CHECK(mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 32U + 1U + (uint64_t)title_col, &t2));

        ui->mouse_x = r0.x + 80.0f;
        ui->mouse_y = r0.y + r0.height * 0.5f;
        ui->hover_deadline_ms = mzt_now_ms() - 1.0;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, &syn, renderer, &f));
        CHECK(!ui->hover_visible && ui->hover_text == NULL);

        ui->mouse_x = r1.x + 80.0f;
        ui->mouse_y = r1.y + r1.height * 0.5f;
        ui->hover_deadline_ms = mzt_now_ms() - 1.0;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, &syn, renderer, &f));
        CHECK(ui->hover_visible && ui->hover_text != NULL &&
              strstr(ui->hover_text, "File unavailable") != NULL &&
              strstr(ui->hover_text, "/music/") == NULL);

        ui->mouse_x = t2.x + 12.0f;
        ui->mouse_y = t2.y + t2.height * 0.5f;
        ui->hover_deadline_ms = mzt_now_ms() - 1.0;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, &syn, renderer, &f));
        CHECK(ui->hover_visible && ui->hover_text != NULL &&
              strstr(ui->hover_text, "Extraordinarily Long Track Title") != NULL &&
              strstr(ui->hover_text, "/music/") == NULL);

        /* Pin #13 hover: ghost button shows rounded btn_hover fill */
        gishur_box lmb = {0};
        CHECK(mzt_find_box(&ui->last_gframe, ID_BTN_LOAD_MORE, &lmb));
        ui->mouse_x = lmb.x + lmb.width * 0.5f;
        ui->mouse_y = lmb.y + lmb.height * 0.5f;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, &syn, renderer, &f));
        bool found_hov_fill = false;
        for (uint32_t i = 0U; i < f.count; ++i) {
            const umber_command *cmd = &f.commands[i];
            if (cmd->element == (uint32_t)ID_BTN_LOAD_MORE) {
                CHECK(cmd->kind != UMBER_BORDER);
                if (cmd->kind == UMBER_FILL && cmd->colour == ui->theme->btn_hover) {
                    found_hov_fill = true;
                }
            }
        }
        CHECK(found_hov_fill);
    }

    /* Pins #3, #4, #5, #8, #10, #11, #23 Part 1: Extensions subheader chrome and multi-artist credits */
    {
        /* Pin #10: mzt_ext_refresh_label never emits internal confirmed counts or middle dots */
        {
            char lbuf[96];
            mzt_ipc_state rs;
            memset(&rs, 0, sizeof(rs));
            rs.ext_cached = true;
            rs.ext_in_detail = true;
            strcpy(rs.ext_collection_kind, "finite");
            rs.ext_item_count = 109U;
            rs.ext_total_count = 109;
            rs.ext_loading = true;
            const char *lbl = mzt_ext_refresh_label(&rs, lbuf, sizeof(lbuf));
            CHECK(lbl != NULL && !strstr(lbl, "confirmed") && !strstr(lbl, "\xC2\xB7"));
            rs.ext_cached = false;
            rs.ext_saved_tail = 50U;
            lbl = mzt_ext_refresh_label(&rs, lbuf, sizeof(lbuf));
            CHECK(lbl != NULL && !strstr(lbl, "confirmed") && !strstr(lbl, "\xC2\xB7"));
            rs.ext_loading = false;
            rs.ext_detail_load_failed = true;
            lbl = mzt_ext_refresh_label(&rs, lbuf, sizeof(lbuf));
            CHECK(lbl != NULL && !strcmp(lbl, "Refresh failed") && !strstr(lbl, "confirmed"));
            rs.ext_cached = true;
            rs.ext_saved_tail = 0U;
            lbl = mzt_ext_refresh_label(&rs, lbuf, sizeof(lbuf));
            CHECK(lbl != NULL && !strcmp(lbl, "Saved view only"));
            rs.ext_collection_kind[0] = '\0';
            rs.ext_detail_load_failed = false;
            rs.ext_total_count = 0;
            lbl = mzt_ext_refresh_label(&rs, lbuf, sizeof(lbuf));
            CHECK(lbl != NULL && !strstr(lbl, "confirmed") && !strstr(lbl, "\xC2\xB7"));
        }

        /* Open live extension with 3 destinations and verify Pins #3, #5, #8, #11 */
        mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
        mzt_ui_set_demo_mode(ui, false);
        ui->ext_search_input.focused = false;
        (void)p6_text_input_clear(&ui->ext_search_input);
        ui->ext_search_anim_t = 0.0f;
        ui->ext_search_anim_target = 0.0f;
        ui->ext_search_anim_active = false;
        ui->system_reduced_motion = false;
        mzt_ext_nav_clear(ui);

        /* Ensure clean browse state on a live extension with destinations */
        (void)drain();
        CHECK(mzt_ipc_fetch_extensions_status(client));
        sent("extensions-status");
        reply("{\"ok\":true,\"extensions\":[{\"id\":\"example\",\"name\":\"Example Service\","
              "\"enabled\":true,\"connected\":true,\"has_catalogue\":true,\"state\":\"ready\","
              "\"granted\":[\"catalogue\"],"
              "\"destinations\":[{\"id\":\"home\",\"label\":\"Home\"},"
              "{\"id\":\"explore\",\"label\":\"Explore\"},{\"id\":\"library\",\"label\":\"Library\"}]}]}");
        CHECK(mzt_ipc_ext_catalogue_browse(client, "home", NULL));
        sent("extension-catalogue-browse");
        reply("{\"ok\":true,\"serial\":99,\"items\":[{\"title\":\"Home Item\",\"artist\":\"A\","
              "\"source\":{\"service\":\"svc\",\"item\":\"album\",\"key\":\"alb-1\"}}]}");
        ui->ext_history = NULL;
        mzt_ext_visit_destination(ui, client, state, "example", 0, "home", false);
        (void)drain();
        reply("{\"ok\":true,\"serial\":100,\"items\":[{\"title\":\"Home Item\",\"artist\":\"A\","
              "\"source\":{\"service\":\"svc\",\"item\":\"album\",\"key\":\"alb-1\"}}]}");

        umber_frame f;
        ui->mouse_x = 0.0f;
        ui->mouse_y = 0.0f;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));

        /* Pin #3: Back and Forward are 26x26 icon-only buttons using chevron glyphs */
        gishur_box b_sh = {0}, b_bk = {0}, b_fw = {0}, b_ti = {0}, b_db = {0}, b_sb = {0}, b_sbtn = {0};
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_SUBHDR, &b_sh));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_BACK, &b_bk));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_FORWARD, &b_fw));
        CHECK(b_bk.width == 26.0f && b_fw.width == 26.0f);
        bool bk_icon = false, fw_icon = false;
        for (uint32_t i = 0U; i < f.count; ++i) {
            const umber_command *cmd = &f.commands[i];
            if (cmd->element == ID_EXT_BACK) {
                CHECK(cmd->kind != UMBER_TEXT);
                if (cmd->kind == UMBER_IMAGE && cmd->ref == MZT_IMG_CHEVRON_LEFT) bk_icon = true;
            }
            if (cmd->element == ID_EXT_FORWARD) {
                CHECK(cmd->kind != UMBER_TEXT);
                if (cmd->kind == UMBER_IMAGE && cmd->ref == MZT_IMG_CHEVRON_RIGHT) fw_icon = true;
            }
        }
        CHECK(bk_icon && fw_icon);

        /* Pin #3 tooltips */
        ui->mouse_x = b_bk.x + 12.0f;
        ui->mouse_y = b_bk.y + 12.0f;
        ui->hover_deadline_ms = mzt_now_ms() - 1.0;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(ui->hover_text != NULL && !strcmp(ui->hover_text, "Back"));
        ui->mouse_x = b_fw.x + 12.0f;
        ui->mouse_y = b_fw.y + 12.0f;
        ui->hover_deadline_ms = mzt_now_ms() - 1.0;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(ui->hover_text != NULL && !strcmp(ui->hover_text, "Forward"));

        /* Pin #11: redundant extension service name omitted on plain browse root */
        CHECK(!mzt_find_box(&ui->last_gframe, ID_EXT_TITLE, &b_ti));

        /* Pin #5: destination pills centered relative to ID_EXT_SUBHDR at 1280px */
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &b_db));
        float min_px = 1e9f, max_px = -1e9f;
        int pill_n = 0;
        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
            if (ui->ext_hits[hi].kind == MZT_EXT_HIT_DEST_PILL) {
                if (ui->ext_hits[hi].rect.x < min_px) min_px = ui->ext_hits[hi].rect.x;
                float rx = ui->ext_hits[hi].rect.x + ui->ext_hits[hi].rect.width;
                if (rx > max_px) max_px = rx;
                pill_n++;
            }
        }
        CHECK(pill_n >= 2);
        float pills_cx = (min_px + max_px) * 0.5f;
        float bar_cx = b_sh.x + b_sh.width * 0.5f;
        CHECK(fabsf(pills_cx - bar_cx) <= 2.0f);

        /* Narrow window clamps pills cleanly inside ID_EXT_DEST_BAR without overlapping controls */
        CHECK(mzt_ui_build_frame(ui, 720, 640, state, renderer, &f));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &b_db));
        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
            if (ui->ext_hits[hi].kind == MZT_EXT_HIT_DEST_PILL) {
                CHECK(ui->ext_hits[hi].rect.x >= b_db.x - 0.5f);
                CHECK(ui->ext_hits[hi].rect.x + ui->ext_hits[hi].rect.width <= b_db.x + b_db.width + 0.5f);
            }
        }

        /* Pin #8: floating leftward animated search pill with zero destination bar layout shift */
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        gishur_box b_db_before = {0};
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &b_db_before));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_SEARCH_BOX, &b_sb));
        CHECK(!mzt_find_box(&ui->last_gframe, ID_EXT_SEARCH_BTN, &b_sbtn));
        CHECK(b_sb.width == 28.0f);
        CHECK(ui->ext_search_pill_box.width == 28.0f);
        CHECK(!mzt_ui_needs_continuous_frames(ui));
        bool has_search_icon = false;
        for (uint32_t i = 0U; i < f.count; ++i) {
            if (f.commands[i].element == ID_EXT_SEARCH_BOX &&
                f.commands[i].kind == UMBER_IMAGE &&
                f.commands[i].ref == MZT_IMG_NAV_SEARCH) {
                has_search_icon = true;
            }
        }
        CHECK(has_search_icon);

        /* Ctrl+F opens and focuses leftward pill without shifting ID_EXT_DEST_BAR */
        key(SDLK_F, SDL_KMOD_CTRL);
        CHECK(ui->view == MZT_VIEW_EXTENSIONS && ui->ext_search_input.focused && ui->ext_search_open);
        double t0 = ui->ext_search_anim_start_ms;
        CHECK(ui->ext_search_anim_active && mzt_ui_needs_continuous_frames(ui));
        CHECK(mzt_ui_tick(ui, t0 + 90.0));
        CHECK(ui->ext_search_anim_t > 0.2f && ui->ext_search_anim_t < 0.99f);
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &b_db));
        CHECK(b_db.x == b_db_before.x && b_db.width == b_db_before.width);
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_SEARCH_BOX, &b_sb));
        CHECK(b_sb.width == 28.0f);
        CHECK(ui->ext_search_pill_box.width > 50.0f && ui->ext_search_pill_box.width < 220.0f);
        CHECK(mzt_ui_tick(ui, t0 + 250.0));
        CHECK(!ui->ext_search_anim_active && !mzt_ui_needs_continuous_frames(ui));
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &b_db));
        CHECK(b_db.x == b_db_before.x && b_db.width == b_db_before.width);
        CHECK(ui->ext_search_pill_box.width == 220.0f);
        CHECK(fabsf((ui->ext_search_pill_box.x + ui->ext_search_pill_box.width) - (b_sb.x + b_sb.width)) < 0.5f);

        /* Type query -> inline clear appears on floating pill; Enter submits and ID_EXT_TITLE shows Search: <q> */
        CHECK(p6_text_input_set_text(&ui->ext_search_input, "duo"));
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(ui->ext_search_clear_box.width >= 16.0f);
        key(SDLK_RETURN, SDL_KMOD_NONE);
        sent("\"query\":\"duo\"");
        reply("{\"ok\":true,\"serial\":101,\"items\":[]}");
        CHECK(!ui->ext_search_input.focused);
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_TITLE, &b_ti));

        /* '/' opens pill; Escape clears non-empty text, blurs, and collapses under reduced motion */
        ui->system_reduced_motion = true;
        key(SDLK_SLASH, SDL_KMOD_NONE);
        CHECK(ui->view == MZT_VIEW_EXTENSIONS && ui->ext_search_input.focused && ui->ext_search_open);
        CHECK(!ui->ext_search_anim_active && ui->ext_search_anim_t == 1.0f);
        key(SDLK_ESCAPE, SDL_KMOD_NONE);
        CHECK(!ui->ext_search_input.focused && !ui->ext_search_open &&
              p6_text_input_text(&ui->ext_search_input)[0] == '\0');
        CHECK(!ui->ext_search_anim_active && ui->ext_search_anim_t == 0.0f);
        CHECK(!mzt_ui_needs_continuous_frames(ui));
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(ui->ext_search_pill_box.width == 28.0f);

        /* Narrow-window regression: expanding search never shifts ID_EXT_DEST_BAR, clicking 'v' overflow
         * keeps search open + opens overflow popover, overlapping pill takes hit priority over covered tabs,
         * widening clears ext_dest_overflow_open, and stale invisible overlay never swallows clicks. */
        {
            mzt_ipc_state *mut_st = (mzt_ipc_state *)state;
            mzt_ext_dest *saved_dests = mut_st->extensions[0].destinations;
            int saved_dest_n = mut_st->extensions[0].destination_count;
            mzt_ext_dest many_dests[7] = {
                {.id = "home", .label = "Home"},
                {.id = "mixes", .label = "Mixes & Radio"},
                {.id = "explore", .label = "Explore"},
                {.id = "library", .label = "Library"},
                {.id = "playlists", .label = "Playlists"},
                {.id = "liked", .label = "Liked Songs"},
                {.id = "history", .label = "History"},
            };
            mut_st->extensions[0].destinations = many_dests;
            mut_st->extensions[0].destination_count = 7;

            /* 1. Narrow viewport (560px) overflows tabs; expanding search must NOT shift ID_EXT_DEST_BAR. */
            CHECK(mzt_ui_build_frame(ui, 560, 640, state, renderer, &f));
            gishur_box narrow_db_before = {0};
            CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &narrow_db_before));
            int narrow_overflow_before = ui->ext_dest_overflow_count;
            CHECK(narrow_overflow_before > 0 && ui->ext_dest_overflow_btn_box.width > 0.0f);

            key(SDLK_F, SDL_KMOD_CTRL);
            CHECK(ui->ext_search_open && ui->ext_search_input.focused);
            CHECK(mzt_ui_build_frame(ui, 560, 640, state, renderer, &f));
            gishur_box narrow_db_after = {0};
            CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &narrow_db_after));
            CHECK(narrow_db_after.x == narrow_db_before.x && narrow_db_after.width == narrow_db_before.width);
            CHECK(ui->ext_dest_overflow_count == narrow_overflow_before);

            /* 2. Ultra-narrow overlap check: clicking the leftward overhanging portion of the search pill
             * focuses search (does NOT trigger a destination tab underneath). */
            ui->ext_search_input.focused = false;
            SDL_Event click_pill_left = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                .down = true, .clicks = 1, .x = ui->ext_search_pill_box.x + 12.0f,
                .y = ui->ext_search_pill_box.y + ui->ext_search_pill_box.height * 0.5f}};
            CHECK(mzt_ui_handle_event(ui, &click_pill_left, client, NULL));
            CHECK(ui->ext_search_input.focused && ui->ext_search_open);

            /* 3. Clicking a visible destination pill left of the expanded search pill keeps search open. */
            float first_pill_x = 0.0f, first_pill_y = 0.0f;
            for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                if (ui->ext_hits[hi].kind == MZT_EXT_HIT_DEST_PILL &&
                    ui->ext_hits[hi].rect.x + ui->ext_hits[hi].rect.width < ui->ext_search_pill_box.x) {
                    first_pill_x = ui->ext_hits[hi].rect.x + ui->ext_hits[hi].rect.width * 0.5f;
                    first_pill_y = ui->ext_hits[hi].rect.y + ui->ext_hits[hi].rect.height * 0.5f;
                    break;
                }
            }
            CHECK(first_pill_x > 0.0f);
            SDL_Event click_tab = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                .down = true, .clicks = 1, .x = first_pill_x, .y = first_pill_y}};
            CHECK(mzt_ui_handle_event(ui, &click_tab, client, NULL));
            if (strstr(drain(), "\"command\":\"extension-catalogue-browse\"") != NULL) {
                reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":101,\"items\":[]}");
            }
            CHECK(!ui->ext_search_input.focused && ui->ext_search_open);

            /* 4. Clicking the 'v' overflow chevron (while search is open and mid-expand or collapsed)
             * keeps search open and opens the overflow popover cleanly without shifting ID_EXT_DEST_BAR. */
            ui->system_reduced_motion = false;
            ui->ext_search_open = true;
            ui->ext_search_anim_t = 0.0f;
            ui->ext_search_anim_active = false;
            CHECK(mzt_ui_build_frame(ui, 560, 640, state, renderer, &f));
            CHECK(ui->ext_dest_overflow_count > 0 && ui->ext_dest_overflow_btn_box.width > 0.0f);
            CHECK(ui->ext_dest_overflow_btn_box.x + ui->ext_dest_overflow_btn_box.width <= ui->ext_search_pill_box.x);
            float ox = ui->ext_dest_overflow_btn_box.x + ui->ext_dest_overflow_btn_box.width * 0.5f;
            float oy = ui->ext_dest_overflow_btn_box.y + ui->ext_dest_overflow_btn_box.height * 0.5f;
            SDL_Event click_ov = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                .down = true, .clicks = 1, .x = ox, .y = oy}};
            CHECK(mzt_ui_handle_event(ui, &click_ov, client, NULL));
            CHECK(ui->ext_dest_overflow_open && ui->ext_search_open);
            CHECK(mzt_ui_build_frame(ui, 560, 640, state, renderer, &f));
            CHECK(ui->popup_ext_dest_overflow_rect.visible);

            /* 5. Widening window so all tabs fit immediately clears ext_dest_overflow_open. */
            ui->system_reduced_motion = true;
            CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
            CHECK(ui->ext_dest_overflow_count == 0);
            CHECK(!ui->ext_dest_overflow_open && !ui->popup_ext_dest_overflow_rect.visible);

            /* 6. Defensive check: even if ext_dest_overflow_open is stale with !visible, clicks are NOT swallowed. */
            ui->ext_dest_overflow_open = true;
            ui->popup_ext_dest_overflow_rect.visible = false;
            gishur_box vp_b = {0};
            CHECK(mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &vp_b));
            SDL_Event click_vp = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                .down = true, .clicks = 1, .x = vp_b.x + 20.0f, .y = vp_b.y + 20.0f}};
            (void)mzt_ui_handle_event(ui, &click_vp, client, NULL);
            CHECK(!ui->ext_dest_overflow_open);
            CHECK(!ui->ext_search_open);

            mut_st->extensions[0].destinations = saved_dests;
            mut_st->extensions[0].destination_count = saved_dest_n;
        }
        ui->system_reduced_motion = false;

        /* Pin #4 + Pin #23 Part 1: multi-artist credits[], breadcrumb Home glyph, and clickable artist spans */
        mzt_ext_item det_req = {0};
        snprintf(det_req.service, sizeof(det_req.service), "svc");
        snprintf(det_req.item_type, sizeof(det_req.item_type), "album");
        snprintf(det_req.key, sizeof(det_req.key), "alb-multi");
        snprintf(det_req.kind, sizeof(det_req.kind), "release");
        snprintf(det_req.title, sizeof(det_req.title), "Collab LP");
        mzt_ext_visit_detail(ui, client, state, &det_req);
        sent("extension-catalogue-detail");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":102,\"total_count\":1,"
              "\"item\":{\"kind\":\"release\",\"title\":\"Collab LP\",\"released\":\"2026\","
              "\"source\":{\"service\":\"svc\",\"item\":\"album\",\"key\":\"alb-multi\"},"
              "\"credits\":["
              "{\"name\":\"Alice\",\"join\":\" & \",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\"}},"
              "{\"name\":\"Bob\",\"join\":\" feat. \",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\"}},"
              "{\"name\":\"Unlinked Guest\"}"
              "]},"
              "\"items\":[{\"kind\":\"track\",\"title\":\"Track 1\",\"artist\":\"Alice & Bob\","
              "\"source\":{\"service\":\"svc\",\"item\":\"track\",\"key\":\"trk-1\"}}]}");
        CHECK(state->ext_has_detail_root);
        CHECK(state->ext_detail_root.credit_count == 3);
        CHECK(state->ext_detail_root.credits[0].has_artist &&
              !strcmp(state->ext_detail_root.credits[0].artist_key, "art-alice") &&
              !strcmp(state->ext_detail_root.credits[0].join, " & "));
        CHECK(state->ext_detail_root.credits[1].has_artist &&
              !strcmp(state->ext_detail_root.credits[1].artist_key, "art-bob") &&
              !strcmp(state->ext_detail_root.credits[1].join, " feat. "));
        CHECK(!state->ext_detail_root.credits[2].has_artist &&
              !strcmp(state->ext_detail_root.credits[2].name, "Unlinked Guest"));
        CHECK(!strcmp(state->ext_detail_root.artist_key, "art-alice"));

        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        /* Pin #4: Home glyph present in breadcrumbs on Home > Collab LP */
        bool has_home_glyph = false;
        for (uint32_t i = 0U; i < f.count; ++i) {
            if (f.commands[i].element == ID_EXT_BREADCRUMBS &&
                f.commands[i].kind == UMBER_IMAGE &&
                f.commands[i].ref == MZT_IMG_HOME) {
                has_home_glyph = true;
            }
        }
        CHECK(has_home_glyph);

        /* Distinct clickable hit rects for Alice and Bob, with non-clickable " & " gap between them */
        int credit_hits = 0;
        gishur_box alice_b = {0}, bob_b = {0};
        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
            if (ui->ext_hits[hi].kind == MZT_EXT_HIT_DETAIL_CREDIT) {
                credit_hits++;
                if (ui->ext_hits[hi].index == 0) alice_b = ui->ext_hits[hi].rect;
                if (ui->ext_hits[hi].index == 1) bob_b = ui->ext_hits[hi].rect;
            }
        }
        CHECK(credit_hits == 2);
        CHECK(alice_b.width > 10.0f && bob_b.width > 10.0f);
        CHECK(bob_b.x > alice_b.x + alice_b.width + 2.0f);
        float sep_x = (alice_b.x + alice_b.width + bob_b.x) * 0.5f;
        float sep_y = alice_b.y + alice_b.height * 0.5f;
        const mzt_ext_hit *sep_hit = mzt_ext_hit_at(ui, sep_x, sep_y);
        CHECK(sep_hit == NULL || sep_hit->kind != MZT_EXT_HIT_DETAIL_CREDIT);

        /* Clicking Bob navigates specifically to art-bob */
        SDL_Event click_bob = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
            .down = true, .clicks = 1, .x = bob_b.x + bob_b.width * 0.5f, .y = bob_b.y + bob_b.height * 0.5f}};
        CHECK(mzt_ui_handle_event(ui, &click_bob, client, NULL));
        sent("\"key\":\"art-bob\"");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":103,\"item\":{\"kind\":\"artist\",\"title\":\"Bob\"},\"items\":[]}");

        /* Umber mzt_track parses entity_links.artists array into nav_artists[] */
        CHECK(mzt_ipc_fetch_queue(client, 0, 50, false));
        sent("\"command\":\"queue\"");
        reply("{\"ok\":true,\"tracks\":["
              "{\"index\":0,\"title\":\"Multi\",\"artist\":\"Alice & Bob\",\"path\":\"muzaiten-ext:example/m1\","
              "\"occurrence_id\":\"occ-m1\",\"entity_links\":{"
              "\"artist\":{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\",\"kind\":\"artist\"},"
              "\"artists\":["
              "{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\",\"kind\":\"artist\",\"name\":\"Alice\"},"
              "{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\",\"kind\":\"artist\",\"name\":\"Bob\"}"
              "]}}]}");
        CHECK(state->queue_count == 1U);
        CHECK(state->queue_items[0].navigation.nav_artist_count == 2);
        CHECK(!strcmp(state->queue_items[0].navigation.nav_artists[0].name, "Alice"));
        CHECK(!strcmp(state->queue_items[0].navigation.nav_artists[0].key, "art-alice"));
        CHECK(!strcmp(state->queue_items[0].navigation.nav_artists[1].name, "Bob"));
        CHECK(!strcmp(state->queue_items[0].navigation.nav_artists[1].key, "art-bob"));

        /* Legacy single entity_links.artist falls back into nav_artists[0] */
        CHECK(mzt_ipc_fetch_queue(client, 0, 50, false));
        sent("\"command\":\"queue\"");
        reply("{\"ok\":true,\"tracks\":["
              "{\"index\":0,\"title\":\"Solo\",\"artist\":\"Solo Act\",\"path\":\"muzaiten-ext:example/s1\","
              "\"occurrence_id\":\"occ-s1\",\"entity_links\":{"
              "\"artist\":{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-solo\",\"kind\":\"artist\"}"
              "}}]}");
        CHECK(state->queue_count == 1U);
        CHECK(state->queue_items[0].navigation.nav_artist_count == 1);
        CHECK(!strcmp(state->queue_items[0].navigation.nav_artists[0].name, "Solo Act"));
        CHECK(!strcmp(state->queue_items[0].navigation.nav_artists[0].key, "art-solo"));
    }

    /* Wave 2 (Pins #6, #9, #23 Part 2): Account avatars, Account > submenu, and multi-artist Go to artist submenus */
    {
        /* 1. Extensions status + accounts list with avatars + cached circular avatar image rendering */
        CHECK(mzt_ipc_fetch_extensions_status(client));
        sent("extensions-status");
        reply("{\"ok\":true,\"extensions\":[{\"id\":\"example\",\"name\":\"Example Service\","
              "\"enabled\":true,\"connected\":true,\"has_catalogue\":true,\"state\":\"ready\","
              "\"granted\":[\"catalogue\",\"connections\"],"
              "\"account_label\":\"Alice Smith\",\"account_handle\":\"@alice\","
              "\"account_avatar\":{\"ref\":\"av-alice\",\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"},"
              "\"connections\":[{\"connection\":\"c1\",\"generation\":1,\"connected\":true,\"retired\":false,"
              "\"account_label\":\"Alice Smith\",\"account_handle\":\"@alice\","
              "\"account_avatar\":{\"ref\":\"av-alice\",\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}}],"
              "\"destinations\":[{\"id\":\"home\",\"label\":\"Home\"}]}]}");
        if (strstr(drain(), "\"command\":\"queue\"") != NULL) {
            reply("{\"ok\":true,\"tracks\":[]}");
        }
        CHECK(mzt_ipc_ext_accounts_list(client, "example"));
        sent("extension-accounts-list");
        reply("{\"ok\":true,\"extension_id\":\"example\","
              "\"active_avatar\":{\"ref\":\"av-alice\",\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"},"
              "\"accounts\":["
              "{\"id\":\"acct-1\",\"label\":\"Alice Smith\",\"handle\":\"@alice\",\"active\":true,"
              "\"avatar\":{\"ref\":\"av-alice\",\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}},"
              "{\"id\":\"acct-2\",\"label\":\"Brand Studio\",\"handle\":\"@brand\",\"active\":false,\"is_brand\":true,"
              "\"avatar\":{\"ref\":\"av-brand\",\"sha256\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"}}"
              "]}");
        CHECK(state->ext_account_count == 2U);
        CHECK(!strcmp(state->ext_accounts[0].avatar_ref, "av-alice"));
        CHECK(!strcmp(state->ext_accounts[1].avatar_ref, "av-brand"));
        CHECK(!strcmp(state->ext_active_avatar_ref, "av-alice"));
        if (strstr(drain(), "\"command\":\"extension-catalogue-browse\"") != NULL) {
            reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":104,\"items\":[]}");
        }

        /* Write a valid 1x1 PNG to cache root and seed art_cache for av-alice to verify circular UMBER_IMAGE rendering. */
        char av_png_path[512];
        const char *sr = getenv("MUZAITEN_STATE_ROOT");
        CHECK(sr != NULL);
        snprintf(av_png_path, sizeof(av_png_path), "%.460s/test-avatar.png", sr);
        static const unsigned char tiny_png[] = {
            0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
            0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,
            0x89,0x00,0x00,0x00,0x0D,0x49,0x44,0x41,0x54,0x78,0x9C,0x63,0xD0,0xA8,0xB8,0xF4,
            0x1F,0x00,0x04,0xB0,0x02,0x72,0xA3,0x2D,0x09,0x49,0x00,0x00,0x00,0x00,0x49,0x45,
            0x4E,0x44,0xAE,0x42,0x60,0x82
        };
        FILE *afp = fopen(av_png_path, "wb");
        CHECK(afp != NULL && fwrite(tiny_png, 1U, sizeof(tiny_png), afp) == sizeof(tiny_png));
        fclose(afp);

        mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
        umber_frame f;
        /* Before avatar is cached -> monogram "AS" renders inside 28x28 circular button */
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        gishur_box b_ac = {0};
        CHECK(mzt_find_box(&ui->last_gframe, ID_EXT_ACCT_BTN, &b_ac));
        CHECK(b_ac.width == 28.0f && b_ac.height == 28.0f);
        bool saw_monogram = false;
        for (uint32_t i = 0U; i < f.count; ++i) {
            if (f.commands[i].element == ID_EXT_ACCT_BTN && f.commands[i].kind == UMBER_TEXT &&
                f.commands[i].text != NULL && strcmp(f.commands[i].text, "AS") == 0) {
                saw_monogram = true;
            }
        }
        CHECK(saw_monogram);

        /* Hover circular avatar button -> tooltip shows "Account: Alice Smith" */
        ui->mouse_x = b_ac.x + b_ac.width * 0.5f;
        ui->mouse_y = b_ac.y + b_ac.height * 0.5f;
        ui->hover_deadline_ms = mzt_now_ms() - 1.0;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(ui->hover_text != NULL && strcmp(ui->hover_text, "Account: Alice Smith") == 0);

        /* Once avatar PNG is cached in art_cache -> circular UMBER_IMAGE with radius 14.0f renders */
        char av_key[384];
        mzt_ext_format_avatar_key("example", "c1", "av-alice",
                                  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", av_key);
        CHECK(mzt_ipc_artwork_apply_result(client, av_key, "av-alice", "ready", true, av_png_path, 64, 64, 1));
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        bool saw_circular_img = false;
        for (uint32_t i = 0U; i < f.count; ++i) {
            if (f.commands[i].element == ID_EXT_ACCT_BTN && f.commands[i].kind == UMBER_IMAGE &&
                f.commands[i].radii[0] >= 13.5f) {
                saw_circular_img = true;
            }
        }
        CHECK(saw_circular_img);

        /* 2. Clicking second account inside Extensions Hub Popover -> Switch account > submenu invokes extension-account-switch! */
        gishur_box b_mo_hidden = {0};
        CHECK(!mzt_find_box(&ui->last_gframe, ID_EXT_MORE_BTN, &b_mo_hidden));
        mzt_open_ext_hub_overflow_menu(ui, client, 100.0f, 60.0f, state);
        CHECK(ui->ctx_menu.open && ui->ctx_menu.is_ext_hub && ui->ctx_menu.has_hub_account_card);
        int acct_sub_parent = -1;
        for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
            if (strcmp(ui->ctx_menu.items[ci].label, "Switch account") == 0 && ui->ctx_menu.items[ci].has_submenu) {
                acct_sub_parent = ci;
                break;
            }
        }
        CHECK(acct_sub_parent >= 0);
        int asub = ui->ctx_menu.items[acct_sub_parent].submenu_idx;
        CHECK(asub >= 0 && ui->ctx_menu.submenus[asub].is_account_picker && ui->ctx_menu.submenus[asub].count >= 5);
        CHECK(mzt_ui_invoke_ctx_sub_action(ui, asub, 1, client, NULL));
        sent("\"command\":\"extension-account-switch\"");
        reply("{\"ok\":true,\"extension_id\":\"example\",\"account_id\":\"acct-2\","
              "\"account_avatar\":{\"ref\":\"av-brand\",\"sha256\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"}}");
        CHECK(!strcmp(state->ext_active_avatar_ref, "av-brand"));
        /* Account switch triggers follow-up extension-accounts-list and extension-catalogue-browse. */
        {
            char *follow = drain();
            CHECK(strstr(follow, "\"command\":\"extension-accounts-list\"") != NULL);
            CHECK(strstr(follow, "\"command\":\"extension-catalogue-browse\"") != NULL);
        }
        reply("{\"ok\":true,\"extension_id\":\"example\","
              "\"active_avatar\":{\"ref\":\"av-brand\",\"sha256\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"},"
              "\"accounts\":["
              "{\"id\":\"acct-1\",\"label\":\"Alice Smith\",\"handle\":\"@alice\",\"active\":false},"
              "{\"id\":\"acct-2\",\"label\":\"Brand Studio\",\"handle\":\"@brand\",\"active\":true,"
              "\"avatar\":{\"ref\":\"av-brand\",\"sha256\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"}}"
              "]}");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":109,\"items\":[]}");
        if (strstr(drain(), "\"command\":\"extension-catalogue-browse\"") != NULL) {
            reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":109,\"items\":[]}");
        }
        (void)drain();

        /* 3. Clicking Artist #2 in Go to artist > submenu across all 4 surfaces navigates to Artist #2! */
        /* 3a. Extensions item context menu + 3b. Extensions detail overflow menu */
        mzt_ext_item det_req = {0};
        strcpy(det_req.service, "svc");
        strcpy(det_req.item_type, "album");
        strcpy(det_req.key, "alb-w2");
        strcpy(det_req.kind, "release");
        strcpy(det_req.title, "Wave 2 LP");
        mzt_ext_visit_detail(ui, client, state, &det_req);
        sent("extension-catalogue-detail");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":110,\"total_count\":1,"
              "\"item\":{\"kind\":\"release\",\"title\":\"Wave 2 LP\","
              "\"source\":{\"service\":\"svc\",\"item\":\"album\",\"key\":\"alb-w2\"},"
              "\"credits\":["
              "{\"name\":\"Alice\",\"join\":\" & \",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\"}},"
              "{\"name\":\"Bob\",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\"}}]},"
              "\"items\":[{\"kind\":\"track\",\"title\":\"Duet\",\"artist\":\"Alice & Bob\","
              "\"source\":{\"service\":\"svc\",\"item\":\"track\",\"key\":\"trk-duet\"},"
              "\"credits\":["
              "{\"name\":\"Alice\",\"join\":\" & \",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\"}},"
              "{\"name\":\"Bob\",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\"}}]}]}");

        /* 3a. Extensions item ctx menu -> Go to artist > Bob -> navigates to art-bob */
        mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, state, 0);
        int ga_idx = -1;
        for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
            if (!strcmp(ui->ctx_menu.items[ci].label, "Go to artist") && ui->ctx_menu.items[ci].has_submenu) {
                ga_idx = ci;
                break;
            }
        }
        CHECK(ga_idx >= 0);
        int gasub = ui->ctx_menu.items[ga_idx].submenu_idx;
        CHECK(gasub >= 0 && ui->ctx_menu.submenus[gasub].count == 2);
        CHECK(!strcmp(ui->ctx_menu.submenus[gasub].items[0].label, "Alice"));
        CHECK(!strcmp(ui->ctx_menu.submenus[gasub].items[1].label, "Bob"));
        CHECK(mzt_ui_invoke_ctx_sub_action(ui, gasub, 1, client, NULL));
        sent("\"key\":\"art-bob\"");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":111,\"item\":{\"kind\":\"artist\",\"title\":\"Bob\"},\"items\":[]}");

        /* Re-enter detail root to test 3b. Extensions detail overflow menu -> Go to artist > Bob */
        mzt_ext_visit_detail(ui, client, state, &det_req);
        sent("extension-catalogue-detail");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":112,\"total_count\":1,"
              "\"item\":{\"kind\":\"release\",\"title\":\"Wave 2 LP\","
              "\"source\":{\"service\":\"svc\",\"item\":\"album\",\"key\":\"alb-w2\"},"
              "\"credits\":["
              "{\"name\":\"Alice\",\"join\":\" & \",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\"}},"
              "{\"name\":\"Bob\",\"artist\":{\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\"}}]},"
              "\"items\":[]}");
        mzt_open_ext_detail_overflow_menu(ui, 120.0f, 120.0f, state);
        ga_idx = -1;
        for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
            if (!strcmp(ui->ctx_menu.items[ci].label, "Go to artist") && ui->ctx_menu.items[ci].has_submenu) {
                ga_idx = ci;
                break;
            }
        }
        CHECK(ga_idx >= 0);
        gasub = ui->ctx_menu.items[ga_idx].submenu_idx;
        CHECK(gasub >= 0 && ui->ctx_menu.submenus[gasub].count == 2);
        CHECK(mzt_ui_invoke_ctx_sub_action(ui, gasub, 1, client, NULL));
        sent("\"key\":\"art-bob\"");
        reply("{\"ok\":true,\"route_id\":\"R\",\"serial\":113,\"item\":{\"kind\":\"artist\",\"title\":\"Bob\"},\"items\":[]}");

        /* 3c. Queue context menu (Main Queue) -> Go to artist > Bob -> sends track-entity-detail for art-bob! */
        CHECK(mzt_ipc_fetch_queue(client, 0, 50, false));
        sent("\"command\":\"queue\"");
        reply("{\"ok\":true,\"tracks\":["
              "{\"index\":0,\"title\":\"Multi Queue\",\"artist\":\"Alice & Bob\",\"path\":\"muzaiten-ext:example/m2\","
              "\"occurrence_id\":\"occ-m2\",\"entity_links\":{"
              "\"artist\":{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\",\"kind\":\"artist\"},"
              "\"artists\":["
              "{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\",\"kind\":\"artist\",\"name\":\"Alice\"},"
              "{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\",\"kind\":\"artist\",\"name\":\"Bob\"}"
              "]}}]}");
        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &f));
        CHECK(ui->vis_row_count > 0);
        gishur_box qrow_box = {0};
        CHECK(mzt_find_box(&ui->last_gframe, (uint64_t)ID_ROW_BASE, &qrow_box));
        CHECK(mzt_ui_open_context_menu_at(ui, qrow_box.x + 24.0f,
                                          qrow_box.y + qrow_box.height * 0.5f, state));
        ga_idx = -1;
        for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
            if (!strcmp(ui->ctx_menu.items[ci].label, "Go to artist") && ui->ctx_menu.items[ci].has_submenu) {
                ga_idx = ci;
                break;
            }
        }
        CHECK(ga_idx >= 0);
        gasub = ui->ctx_menu.items[ga_idx].submenu_idx;
        CHECK(gasub >= 0 && ui->ctx_menu.submenus[gasub].count == 2);
        CHECK(!strcmp(ui->ctx_menu.submenus[gasub].items[0].label, "Alice"));
        CHECK(!strcmp(ui->ctx_menu.submenus[gasub].items[1].label, "Bob"));
        CHECK(mzt_ui_invoke_ctx_sub_action(ui, gasub, 1, client, NULL));
        sent("\"key\":\"art-bob\"");
        reply("{\"ok\":true}");

        /* 3d. PlayerBar info menu -> Go to artist > Bob -> sends track-entity-detail for art-bob! */
        CHECK(mzt_ipc_fetch_status(client));
        sent("\"command\":\"status\"");
        reply("{\"ok\":true,\"state\":\"Playing\",\"track\":{\"title\":\"Multi Queue\",\"artist\":\"Alice & Bob\","
              "\"path\":\"muzaiten-ext:example/m2\",\"occurrence_id\":\"occ-m2\","
              "\"entity_links\":{"
              "\"artist\":{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\",\"kind\":\"artist\"},"
              "\"artists\":["
              "{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-alice\",\"kind\":\"artist\",\"name\":\"Alice\"},"
              "{\"extension_id\":\"example\",\"connection_id\":\"c1\",\"connection_generation\":1,\"process_generation\":1,"
              "\"type\":\"catalogue-detail\",\"destination\":\"home\",\"service\":\"svc\",\"item\":\"artist\",\"key\":\"art-bob\",\"kind\":\"artist\",\"name\":\"Bob\"}"
              "]}}}");
        mzt_open_playerbar_info_ctx_menu(ui, 200.0f, 600.0f, state);
        ga_idx = -1;
        for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
            if (!strcmp(ui->ctx_menu.items[ci].label, "Go to artist") && ui->ctx_menu.items[ci].has_submenu) {
                ga_idx = ci;
                break;
            }
        }
        CHECK(ga_idx >= 0);
        gasub = ui->ctx_menu.items[ga_idx].submenu_idx;
        CHECK(gasub >= 0 && ui->ctx_menu.submenus[gasub].count == 2);
        CHECK(mzt_ui_invoke_ctx_sub_action(ui, gasub, 1, client, NULL));
        sent("\"key\":\"art-bob\"");
        reply("{\"ok\":true}");

        remove(av_png_path);
    }

    close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(client);
    mzt_renderer_destroy(renderer);
    puts("Umber catalogue scrolling passed");
    return 0;
}
