#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "test_umber_import_dialog line %d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static int peer;
static mzt_ipc *ipc;
static mzt_ui *ui;
static mzt_ipc_state *state;
static mzt_renderer *renderer;
static mzt_access *accessibility;
static umber_frame last_frame;
static const ush_access_tree *last_tree;

static bool frame_has_text(const umber_frame *frame, const char *needle) {
    const size_t nlen = strlen(needle);
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < nlen) {
            continue;
        }
        for (size_t off = 0U; off + nlen <= cmd->length; ++off) {
            if (memcmp(cmd->text + off, needle, nlen) == 0) {
                return true;
            }
        }
    }
    return false;
}

static void render_and_check_access(int w, int h) {
    CHECK(mzt_ui_build_frame(ui, w, h, state, renderer, &last_frame));
    last_tree = mzt_access_build(accessibility, ui, state, w, h, true);
    CHECK(last_tree != NULL && last_tree->count > 2U);
    int focused = 0;
    for (size_t i = 0U; i < last_tree->count; ++i) {
        const ush_access_node *n = &last_tree->nodes[i];
        CHECK(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        CHECK(n->x + n->width <= last_tree->width && n->y + n->height <= last_tree->height);
        CHECK(n->name[0] != '\0');
        for (size_t j = 0U; j < i; ++j) {
            CHECK(strcmp(last_tree->nodes[j].id, n->id) != 0);
        }
        if ((n->flags & USH_ACCESS_FOCUSED) != 0U) {
            ++focused;
        }
    }
    CHECK(focused <= 1);
    mzt_ui_post_draw_scrub(ui);
}

static const ush_access_node *find_by_name(const char *role, const char *name) {
    for (size_t i = 0U; i < last_tree->count; ++i) {
        const ush_access_node *n = &last_tree->nodes[i];
        if ((role == NULL || strcmp(n->role, role) == 0) && strcmp(n->name, name) == 0) {
            return n;
        }
    }
    return NULL;
}

static void activate_name(const char *role, const char *name) {
    const ush_access_node *n = find_by_name(role, name);
    CHECK(n != NULL);
    const ush_access_request req = {
        .revision = last_tree->revision,
        .op = "act.activate",
        .node = n->id,
    };
    CHECK(mzt_access_action(ui, ipc, NULL, last_tree, &req) == NULL);
}

static mzt_json *read_command(const char *expected) {
    (void)mzt_ipc_poll(ipc, 0);
    for (;;) {
        char buf[16384];
        size_t n = 0U;
        do {
            CHECK(n < sizeof(buf) && recv(peer, buf + n, 1, MSG_DONTWAIT) == 1);
        } while (buf[n++] != '\n');
        mzt_json *req = mzt_json_parse(buf, n);
        CHECK(req != NULL);
        const char *cmd = mzt_json_str(mzt_json_get(req, "command"), "");
        if (strcmp(cmd, expected) == 0) {
            return req;
        }
        mzt_json_free(req);
    }
}

static void send_reply(mzt_json *req, const char *body) {
    const unsigned long long serial = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    CHECK(serial != 0ULL);
    CHECK(dprintf(peer, "{\"ok\":true,\"request_id\":%llu,%s}\n", serial, body) > 0);
    mzt_json_free(req);
    (void)mzt_ipc_poll(ipc, 0);
}

static void test_import_review_and_commit(void) {
    mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_IMPORT, ipc, NULL);
    render_and_check_access(1280, 720);
    CHECK(strcmp(mzt_dialog_title(ui->dlg.active), "Import playlist") == 0);
    CHECK(find_by_name("button", "Import") != NULL);
    CHECK(find_by_name("button", "Add") == NULL);

    /* Empty submit refuses locally without hitting IPC. */
    activate_name("button", "Import");
    CHECK(ui->dlg.notice_is_error && strstr(ui->dlg.notice, "source") != NULL);

    /* File source + playlist name -> dry-run preview. */
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[0], "/music/night-trains.m3u"));
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[1], "Night trains"));
    render_and_check_access(1280, 720);
    activate_name("button", "Match");
    mzt_json *req = read_command("playlist-import-file");
    const mzt_json *args = mzt_json_get(req, "args");
    CHECK(strcmp(mzt_json_str(mzt_json_get(args, "path"), ""), "/music/night-trains.m3u") == 0);
    CHECK(strcmp(mzt_json_str(mzt_json_get(args, "name"), ""), "Night trains") == 0);
    CHECK(mzt_json_bool(mzt_json_get(args, "dry_run"), false));
    CHECK(!mzt_json_bool(mzt_json_get(args, "exact_only"), true));
    send_reply(req,
        "\"dry_run\":true,\"preview_token\":\"tok-night\",\"name\":\"Night trains\","
        "\"matched_count\":2,\"unmatched_count\":2,\"total_entries\":4,\"entries\":["
        "{\"status\":\"matched\",\"title\":\"Blue in Green\",\"artist\":\"Miles Davis\","
        "\"resolved\":\"Original - FLAC\"},"
        "{\"status\":\"approximate\",\"score\":72,\"title\":\"Naima\",\"artist\":\"John Coltrane\","
        "\"resolved\":\"Best Guess\",\"candidates\":[{\"path\":\"/coltrane.flac\",\"label\":\"Original - FLAC\"}]},"
        "{\"status\":\"multi_match\",\"title\":\"Maiden Voyage\",\"artist\":\"Herbie Hancock\","
        "\"candidates\":[{\"path\":\"/hancock-orig.flac\",\"label\":\"Original - FLAC\"},"
        "{\"path\":\"/hancock-rem.alac\",\"label\":\"Remaster - ALAC\"}]},"
        "{\"status\":\"pending\",\"title\":\"Northbound\",\"artist\":\"Mara Vale\"}]");

    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "night-trains.m3u"));
    CHECK(frame_has_text(&last_frame, "2 matched"));
    CHECK(frame_has_text(&last_frame, "2 unresolved"));
    CHECK(frame_has_text(&last_frame, "Approx. 72%"));
    CHECK(frame_has_text(&last_frame, "Choose a copy..."));
    CHECK(frame_has_text(&last_frame, "No local match"));
    CHECK(find_by_name("button", "Import 4 songs") != NULL);

    /* Resize and dark theme keep valid accessibility and bounds. */
    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    render_and_check_access(420, 360);
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    render_and_check_access(1280, 720);

    /* Per-row candidate selection updates live counts immediately. */
    activate_name("button", "Choose a copy...");
    CHECK(state->playlist_import.entries[2].choice == 1);
    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "3 matched"));
    CHECK(frame_has_text(&last_frame, "1 unresolved"));

    /* Keyboard navigation and clear action with blurred inputs. */
    mzt_dialogs_blur_inputs(ui);
    CHECK(mzt_dialogs_handle_key(ui, SDLK_HOME, SDL_KMOD_NONE, ipc, NULL));
    CHECK(ui->dlg.pl_selection == 0);
    CHECK(mzt_dialogs_handle_key(ui, SDLK_DELETE, SDL_KMOD_NONE, ipc, NULL));
    CHECK(state->playlist_import.entries[0].choice == -1);
    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "2 matched"));
    CHECK(frame_has_text(&last_frame, "2 unresolved"));
    CHECK(find_by_name("button", "Keep") != NULL);

    /* Actual import commit transmits preview_token and both overrides. */
    activate_name("button", "Import 4 songs");
    req = read_command("playlist-import-file");
    args = mzt_json_get(req, "args");
    CHECK(!mzt_json_bool(mzt_json_get(args, "dry_run"), true));
    CHECK(strcmp(mzt_json_str(mzt_json_get(args, "preview_token"), ""), "tok-night") == 0);
    const mzt_json *overrides = mzt_json_get(args, "overrides");
    CHECK(mzt_json_len(overrides) == 2U);
    CHECK(mzt_json_i64(mzt_json_get(mzt_json_at(overrides, 0U), "index"), -1) == 0);
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_at(overrides, 0U), "action"), ""), "clear") == 0);
    CHECK(mzt_json_i64(mzt_json_get(mzt_json_at(overrides, 1U), "index"), -1) == 2);
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_at(overrides, 1U), "path"), ""), "/hancock-orig.flac") == 0);
    send_reply(req, "\"dry_run\":false,\"imported_count\":4,\"message\":\"Imported 4 tracks into \\\"Night trains\\\".\"");

    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "Playlist imported"));
    CHECK(find_by_name("button", "Close") != NULL);
    const ush_access_node *imp = find_by_name("button", "Import");
    CHECK(imp != NULL && (imp->flags & USH_ACCESS_ENABLED) == 0U);
}

static void test_import_sources_and_exact_only(void) {
    /* Switching source mode clears finished state and supports paste and URL. */
    activate_name("button", "Paste tracklist");
    CHECK(!state->playlist_import.has_result);
    CHECK(mzt_dialogs_handle_text_input(ui, "Miles Davis - So What", 21U));
    render_and_check_access(1280, 720);
    CHECK(mzt_dialogs_handle_key(ui, SDLK_RETURN, SDL_KMOD_CTRL, ipc, NULL));
    mzt_json *req = read_command("playlist-import-file");
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_get(req, "args"), "text"), ""),
                 "Miles Davis - So What") == 0);
    send_reply(req, "\"dry_run\":true,\"entries\":[]");
    render_and_check_access(1280, 720);

    activate_name("checkbox", "Exact only");
    CHECK(ui->dlg.pl_exact_only && !state->playlist_import.has_result);
    render_and_check_access(1280, 720);

    activate_name("button", "URL");
    render_and_check_access(1280, 720);
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[0], "https://music.youtube.com/playlist?list=PLtest"));
    CHECK(mzt_dialogs_handle_key(ui, SDLK_RETURN, SDL_KMOD_NONE, ipc, NULL));
    req = read_command("playlist-import-file");
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_get(req, "args"), "url"), ""),
                 "https://music.youtube.com/playlist?list=PLtest") == 0);
    CHECK(mzt_json_bool(mzt_json_get(mzt_json_get(req, "args"), "exact_only"), false));
    send_reply(req, "\"dry_run\":true,\"entries\":[]");

    mzt_dialogs_close(ui, NULL);
}

static void test_picker_and_recording_matches(void) {
    mzt_playlist_info pl = {
        .id = 12,
        .core_id = "pl_night",
        .name = "Night trains",
        .is_core = true,
    };
    mzt_playlist_candidate cand = {
        .path = "/music/blue.flac",
        .label = "Blue in Green (FLAC)",
    };
    mzt_playlist_track item = {
        .item_id = 44,
        .occurrence_id = "occ_44",
        .recording_id = "rec_44",
        .source_text = "Miles Davis - Blue in Green",
        .candidates = &cand,
        .candidate_count = 1U,
    };

    /* Edit match picker renders context, Candidate badge, Replace and Clear match. */
    mzt_dialogs_open_playlist_add(ui, &pl, &item, ipc, NULL);
    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "Edit match"));
    CHECK(frame_has_text(&last_frame, "Imported as: Miles Davis - Blue in Green"));
    CHECK(frame_has_text(&last_frame, "Blue in Green (FLAC)"));
    CHECK(frame_has_text(&last_frame, "Candidate"));
    CHECK(find_by_name("button", "Replace") != NULL);
    CHECK(find_by_name("button", "Clear match") != NULL);

    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    render_and_check_access(420, 360);
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    render_and_check_access(1280, 720);

    activate_name("button", "Clear match");
    mzt_json *req = read_command("playlist-edit-match");
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_get(req, "args"), "occurrence_id"), ""), "occ_44") == 0);
    send_reply(req, "\"updated\":true");
    CHECK(ui->dlg.active == MZT_DLG_NONE);

    /* Add song picker disables Add when empty and enables it once results arrive. */
    mzt_dialogs_open_playlist_add(ui, &pl, NULL, ipc, NULL);
    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "Add song"));
    const ush_access_node *add_btn = find_by_name("button", "Add");
    CHECK(add_btn != NULL && (add_btn->flags & USH_ACCESS_ENABLED) == 0U);
    CHECK(p6_text_input_set_text(&ui->dlg.inputs[0], "Naima"));
    mzt_dialogs_playlist_query_changed(ui, ipc);
    req = read_command("search-query");
    send_reply(req,
        "\"results\":[{\"track\":{\"path\":\"/music/naima.flac\",\"title\":\"Naima\","
        "\"artist\":\"John Coltrane\",\"album\":\"Giant Steps\"}}]");
    render_and_check_access(1280, 720);
    add_btn = find_by_name("button", "Add");
    CHECK(add_btn != NULL && (add_btn->flags & USH_ACCESS_ENABLED) != 0U);
    CHECK(frame_has_text(&last_frame, "Naima"));
    mzt_dialogs_close(ui, NULL);

    /* Recording matches dialog renders Accept / Withdraw pills and submits selected match. */
    snprintf(state->store_generation, sizeof(state->store_generation), "generation_fixture");
    mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_MATCHES, &pl, &item, NULL, ipc, NULL);
    req = read_command("portable-matches");
    send_reply(req,
        "\"matches\":[{\"other\":\"recording_a\",\"basis\":\"fingerprint\",\"withdraw\":false},"
        "{\"other\":\"recording_b\",\"basis\":\"prior\",\"withdraw\":true}]");
    render_and_check_access(1280, 720);
    CHECK(frame_has_text(&last_frame, "Recording matches"));
    CHECK(frame_has_text(&last_frame, "recording_a"));
    CHECK(frame_has_text(&last_frame, "Accept"));
    CHECK(frame_has_text(&last_frame, "Withdraw"));
    CHECK(mzt_dialogs_handle_key(ui, SDLK_DOWN, SDL_KMOD_NONE, ipc, NULL));
    CHECK(mzt_dialogs_handle_key(ui, SDLK_RETURN, SDL_KMOD_NONE, ipc, NULL));
    req = read_command("portable-match");
    CHECK(mzt_json_bool(mzt_json_get(mzt_json_get(req, "args"), "withdraw"), false));
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_get(req, "args"), "other"), ""), "recording_b") == 0);
    send_reply(req, "\"revision\":\"rev-2\"");
    mzt_dialogs_close(ui, NULL);
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(renderer != NULL);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    state->hello_done = true;
    state->multiplexed_requests = true;
    state->protocol_version = 2;
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    accessibility = mzt_access_create();
    CHECK(accessibility != NULL);

    test_import_review_and_commit();
    test_import_sources_and_exact_only();
    test_picker_and_recording_matches();

    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    puts("Umber import and match dialog tests passed");
    return 0;
}
