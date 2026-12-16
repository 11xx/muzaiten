#define _POSIX_C_SOURCE 200809L

#include "now_access.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mzt_paths.h"
#include "now_library.h"
#include "scene.h"
#include <umber/studio.h>

typedef struct fixture {
    gw_frame frame;
    gw_layout layout;
    gw_input input;
    gw_intent intent;
    mzt_now_access *access;
    const ush_access_tree *tree;
    bool drift, redraw;
    int sent;
} fixture;

static bool send_event(void *context, const SDL_Event *e) {
    fixture *t = context;
    ++t->sent;
    bool changed = gw_input_event(&t->input, &t->layout, &t->frame, e, 1, 1, &t->intent);
    if (t->drift && e->type == SDL_EVENT_KEY_DOWN && e->key.key == SDLK_TAB) {
        t->drift = false;
        t->frame.tracks[1].id[0] = 'Z';
    }
    return changed;
}

static void publish(fixture *t) {
    gw_input_validate(&t->input, &t->layout, &t->frame);
    t->tree = mzt_now_access_build(t->access, &t->layout, &t->input, &t->frame, send_event, t);
    assert(t->tree && t->tree->revision && !strcmp(t->tree->screen, "now-playing"));
    assert(t->tree->nodes[0].parent_id && !*t->tree->nodes[0].parent_id);
    int focused = 0;
    for (size_t i = 0; i < t->tree->count; ++i) {
        const ush_access_node *n = &t->tree->nodes[i];
        assert(*n->id && *n->name && !strstr(n->id, "private"));
        assert(!i || !strcmp(n->parent_id, "now/window"));
        assert(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        assert(n->x + n->width <= t->tree->width && n->y + n->height <= t->tree->height);
        assert(!n->actions || (n->flags & USH_ACCESS_ENABLED));
        if (n->flags & USH_ACCESS_FOCUSED) {
            ++focused;
        }
        for (size_t j = 0; j < i; ++j) {
            assert(strcmp(n->id, t->tree->nodes[j].id));
        }
    }
    assert(focused <= 1);
}

static void draw(fixture *t, bool portrait) {
    gw_layout_build(&t->layout, &t->frame, portrait ? 800 : 1920, portrait ? 1200 : 1080,
                    portrait ? GW_SLEEVE : GW_GLASS, portrait);
    publish(t);
}

static const ush_access_node *find(const fixture *t, const char *id) {
    for (size_t i = 0; i < t->tree->count; ++i) {
        if (!strcmp(t->tree->nodes[i].id, id)) {
            return &t->tree->nodes[i];
        }
    }
    return NULL;
}

static const char *request(fixture *t, const char *op, const char *node, const char *key, uint64_t revision) {
    t->intent = (gw_intent){0};
    t->redraw = false;
    t->sent = 0;
    const ush_access_request r = {.op = op, .node = node, .key = key, .revision = revision};
    return mzt_now_access_action(t->access, t->tree, &r, &t->redraw);
}

static void accept(fixture *t, const char *op, const char *node, const char *key, gw_action action) {
    assert(!request(t, op, node, key, t->tree->revision));
    assert(t->redraw && t->intent.action == action && t->sent <= GW_MAX_CONTROLS + 1);
    publish(t);
}

static void all_controls(fixture *t) {
    draw(t, false);
    assert(!strcmp(find(t, "now/title")->name, "Song"));
    assert(!strcmp(find(t, "now/byline")->name, "Artist, Album"));
    assert(!strcmp(find(t, "now/seek")->value, "0:25 of 1:40"));
    assert(strstr(find(t, "now/volume")->description, "50%"));
    assert(find(t, "now/shuffle")->flags & USH_ACCESS_CHECKED);
    assert(t->tree->count == (size_t)t->layout.n + 3);
    uint64_t rev = t->tree->revision;
    t->input.hover = 1;
    t->frame.bands[1] = 0.5f;
    ++t->frame.tracks[0].image_revision;
    t->frame.elapsed += .25;
    publish(t);
    assert(t->tree->revision == rev);
    t->frame.elapsed += 1;
    publish(t);
    assert(t->tree->revision > rev);
    assert(!strcmp(request(t, "act.key", NULL, "Space", rev), "unavailable"));
    assert(!t->sent);
    for (int i = 0; i < t->layout.n; ++i) {
        const gw_control *c = &t->layout.control[i];
        const ush_access_node *n = &t->tree->nodes[i + 3];
        assert(n->actions == (USH_ACCESS_ACTIVATE | USH_ACCESS_FOCUS));
        accept(t, "act.activate", n->id, NULL, c->action);
        assert(t->input.focus == i && (n->flags & USH_ACCESS_FOCUSED));
        assert(t->intent.slot == c->slot);
        if (c->action == GW_SEEK) {
            assert(fabs(t->intent.value - .3125) < .0001);
        } else if (c->action == GW_VOLUME) {
            assert(fabs(t->intent.value - .55) < .0001);
        } else if (c->action == GW_SWITCH) {
            assert(t->intent.value == -1);
        }
    }
    accept(t, "act.key", NULL, "v", GW_SWITCH);
    assert(t->intent.value == (double)GW_STYLES);
    accept(t, "act.focus", "now/seek", NULL, GW_NONE);
    accept(t, "act.key", NULL, "Shift+Enter", GW_SEEK);
    assert(fabs(t->intent.value - .2125) < .0001);
    accept(t, "act.key", NULL, "Down", GW_VOLUME);
    assert(fabs(t->intent.value - .45) < .0001);
    accept(t, "act.key", NULL, "Escape", GW_EXIT);
}

static void occurrences(fixture *t) {
    draw(t, true);
    const ush_access_node *volume = find(t, "now/volume");
    assert(t->layout.volume.w > 0.f && volume && !strcmp(volume->role, "slider"));
    assert(!strcmp(volume->value, "50%") && (volume->flags & USH_ACCESS_ENABLED));
    accept(t, "act.activate", volume->id, NULL, GW_VOLUME);
    assert(fabs(t->intent.value - .55) < .0001);
    assert(t->layout.visible == 3);
    const ush_access_node *first = &t->tree->nodes[t->tree->count - 3];
    assert(!strcmp(first[0].name, first[1].name) && strcmp(first[0].id, first[1].id));
    char id[128];
    SDL_strlcpy(id, first->id, sizeof id);
    accept(t, "act.focus", id, NULL, GW_NONE);
    accept(t, "act.key", NULL, "Shift+Right", GW_MOVE);
    assert(t->intent.slot == 1 && t->intent.target == 2);
    gw_track saved = t->frame.tracks[1];
    t->frame.tracks[1] = t->frame.tracks[2];
    t->frame.tracks[2] = saved;
    assert(!strcmp(request(t, "act.activate", id, NULL, t->tree->revision), "unavailable"));
    assert(!t->sent);
    draw(t, true);
    assert(find(t, id)->flags & USH_ACCESS_FOCUSED);
    accept(t, "act.activate", id, NULL, GW_PLAY);
    assert(t->intent.slot == 2);
    ++t->frame.epoch;
    publish(t);
    assert(!find(t, id));
    assert(!strcmp(request(t, "act.activate", id, NULL, t->tree->revision), "unknown-node"));
    t->drift = true;
    assert(!strcmp(request(t, "act.activate", first->id, NULL, t->tree->revision), "unavailable"));
    assert(t->redraw && t->sent == 1 && t->intent.action == GW_NONE);
    t->frame.tracks[1] = t->frame.tracks[2];
    draw(t, false);
    assert(!find(t, "now/unavailable[1]")->actions && !find(t, "now/unavailable[2]")->actions);
}

static void gestures(fixture *t) {
    const ush_access_node *n = find(t, "now/seek");
    SDL_Event e = {.button = {
                       .type = SDL_EVENT_MOUSE_BUTTON_DOWN,
                       .button = SDL_BUTTON_LEFT,
                       .x = (float)(n->x + n->width / 2),
                       .y = (float)(n->y + n->height / 2),
                   }};
    assert(send_event(t, &e));
    publish(t);
    assert(t->input.held >= 0 && !t->tree->at_rest);
    assert(!strcmp(request(t, "act.activate", "now/exit", NULL, t->tree->revision), "inactive"));
    assert(!t->sent && t->input.held >= 0);
    accept(t, "act.key", NULL, "Escape", GW_NONE);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP;
    assert(!send_event(t, &e));
    assert(t->input.held == -1 && t->intent.action == GW_NONE && t->tree->at_rest);
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    assert(send_event(t, &e));
    e.type = SDL_EVENT_MOUSE_BUTTON_UP;
    assert(send_event(t, &e) && t->intent.action == GW_SEEK && !t->input.keyboard);
    publish(t);
    accept(t, "act.focus", "now/seek", NULL, GW_NONE);
    assert(t->input.keyboard && (find(t, "now/seek")->flags & USH_ACCESS_FOCUSED));
    t->frame = (gw_frame){0};
    draw(t, false);
    assert(!strcmp(find(t, "now/title")->name, "Disconnected"));
    assert(!strcmp(request(t, "act.activate", "now/seek", NULL, t->tree->revision), "inactive"));
    assert(!t->sent);
    accept(t, "act.activate", "now/exit", NULL, GW_EXIT);
    t->frame.connected = true;
    draw(t, true);
    assert(!find(t, "now/toggle")->actions);
    t->frame.can_start = true;
    draw(t, true);
    assert(!strcmp(find(t, "now/toggle")->name, "Play queue"));
    accept(t, "act.activate", "now/toggle", NULL, GW_TOGGLE);
    t->frame.can_start = false;
    t->frame.count = 1;
    SDL_strlcpy(t->frame.tracks[0].title, "Truncated\xe2", sizeof t->frame.tracks[0].title);
    draw(t, false);
    assert(!strcmp(find(t, "now/title")->name, "Truncated?"));
    assert(!find(t, "now/toggle")->actions);
    t->frame.can_volume = true;
    t->frame.volume = NAN;
    draw(t, false);
    assert(!find(t, "now/volume")->actions && !*find(t, "now/volume")->value);
    t->frame.volume = 1;
    publish(t);
    assert(find(t, "now/volume")->actions && !strcmp(find(t, "now/volume")->value, "100%"));
    int count = t->layout.n;
    t->layout.n = GW_MAX_CONTROLS + 1;
    assert(!mzt_now_access_build(t->access, &t->layout, &t->input, &t->frame, send_event, t));
    t->layout.n = count;
    assert(!strcmp(request(t, "act.key", NULL, "Escape", t->tree->revision), "unavailable"));
    assert(!t->sent);
}

static void draw_picker(fixture *t, mzt_now_picker *picker) {
    mzt_now_picker_draw(picker, &(umber_studio_canvas_ops){0});
    t->tree = mzt_now_access_build_picker(t->access, picker);
    assert(t->tree && !strcmp(t->tree->screen, "now-picker") && !mzt_now_access_picker_stale(t->access));
    const ush_access_node *root = find(t, "now/picker");
    assert(root && !strcmp(root->role, "dialog") && (root->flags & USH_ACCESS_MODAL));
    assert(!*root->parent_id && !root->actions && !strcmp(root->description, mzt_now_picker_status(picker)));
    assert(!find(t, "now/title") && !find(t, "now/switch") && !find(t, "now/toggle"));
    const mzt_now_picker_control *items;
    size_t count = mzt_now_picker_controls(picker, &items);
    assert(count && t->tree->count == count + 1);
    for (size_t i = 0; i < count; ++i) {
        const mzt_now_picker_control *c = &items[i];
        const ush_access_node *n = &t->tree->nodes[i + 1];
        assert(!strcmp(n->parent_id, root->id) && !strcmp(n->id, c->id) && !strcmp(n->name, c->name));
        assert(n->actions == (USH_ACCESS_ACTIVATE | USH_ACCESS_FOCUS));
        assert(!!(n->flags & USH_ACCESS_FOCUSED) == c->focused);
        assert(!!(n->flags & USH_ACCESS_SELECTED) == c->selected);
        assert(!!(n->flags & USH_ACCESS_SELECTABLE) == c->selectable);
        assert(!!(n->flags & USH_ACCESS_EDITABLE) == c->entry);
        assert(n->width > 0 && n->height > 0 && n->x == ceil(c->rect.x) && n->y == ceil(c->rect.y));
        assert(n->x + n->width == floor((double)c->rect.x + c->rect.w));
        assert(n->y + n->height == floor((double)c->rect.y + c->rect.h));
    }
}

static void refused(const fixture *t, const char *error, const char *reason) {
    assert(error && !strcmp(error, reason) && !t->redraw);
}

static void picker_gestures(fixture *t, mzt_now_picker *picker) {
    const ush_access_node *n = find(t, "now/quality[50]");
    assert(n);
    ush_access_request r = {
        .op = "act.activate",
        .node = "now/done",
        .revision = t->tree->revision,
        .x = n->x + n->width / 2.,
        .y = n->y + n->height / 2.,
        .has_point = true,
        .physical = true,
    };
    refused(t, mzt_now_access_action(t->access, t->tree, &r, &t->redraw), "unsupported");
    r.physical = false;
    refused(t, mzt_now_access_action(t->access, t->tree, &r, &t->redraw), "unavailable");
    SDL_Event press = {.button = {
                           .type = SDL_EVENT_MOUSE_BUTTON_DOWN,
                           .button = SDL_BUTTON_LEFT,
                           .x = (float)r.x,
                           .y = (float)r.y,
                       }};
    assert(mzt_now_picker_event(picker, &press));
    assert(mzt_now_access_picker_stale(t->access));
    refused(t, request(t, "act.activate", "now/done", NULL, r.revision), "unavailable");
    draw_picker(t, picker);
    assert(!t->tree->at_rest);
    refused(t, request(t, "act.activate", "now/done", NULL, t->tree->revision), "inactive");
    press.type = SDL_EVENT_MOUSE_BUTTON_UP;
    press.button.x = 0;
    press.button.y = 0;
    assert(mzt_now_picker_event(picker, &press));
    draw_picker(t, picker);
    assert(t->tree->at_rest && !(find(t, "now/quality[50]")->flags & USH_ACCESS_SELECTED));
    r.node = NULL;
    r.revision = t->tree->revision;
    assert(!mzt_now_access_action(t->access, t->tree, &r, &t->redraw) && t->redraw);
    draw_picker(t, picker);
    assert(find(t, "now/quality[50]")->flags & USH_ACCESS_SELECTED);
}

static void picker_import(fixture *t, mzt_now_picker *picker) {
    assert(!request(t, "act.activate", "now/import", NULL, t->tree->revision));
    assert(!t->sent && t->redraw);
    draw_picker(t, picker);
    assert(!find(t, "now/import") && !find(t, "now/design[glasswave]"));
    refused(t, request(t, "act.activate", "now/done", NULL, t->tree->revision), "unknown-node");
    SDL_Event e = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = "private-folder/secret.ushpack"}};
    assert(mzt_now_picker_event(picker, &e));
    draw_picker(t, picker);
    const ush_access_node *path = find(t, "now/path");
    assert(path && !strcmp(path->role, "entry") && (path->flags & USH_ACCESS_EDITABLE));
    for (size_t i = 0; i < t->tree->count; ++i) {
        const ush_access_node *n = &t->tree->nodes[i];
        assert(!strstr(n->name, "private-folder") && !strstr(n->description, "private-folder"));
        assert(!strstr(n->id, "private-folder") && !*n->value);
    }
    assert(!request(t, "act.key", NULL, "Escape", t->tree->revision) && !t->sent);
    draw_picker(t, picker);
    assert(!find(t, "now/path") && find(t, "now/import"));
}

static void picker_pages(fixture *t, mzt_now_picker *picker, mzt_now_library *library) {
    assert(!request(t, "act.activate", "now/export", NULL, t->tree->revision));
    draw_picker(t, picker);
    const char *path = mzt_now_library_export_path(library);
    assert(*path && find(t, "now/copy") && !strstr(t->tree->nodes[0].description, path));
    assert(!request(t, "act.activate", "now/export", NULL, t->tree->revision));
    draw_picker(t, picker);
    assert(find(t, "now/copy") && !strcmp(path, mzt_now_library_export_path(library)));
    assert(!request(t, "act.activate", "now/import", NULL, t->tree->revision));
    draw_picker(t, picker);
    SDL_Event e = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = path}};
    assert(mzt_now_picker_event(picker, &e));
    draw_picker(t, picker);
    assert(!request(t, "act.activate", "now/install", NULL, t->tree->revision));
    draw_picker(t, picker);
    char id[sizeof(((mzt_now_picker_control *)0)->id)];
    int len = snprintf(id, sizeof id, "now/design[%s]", mzt_now_library_id(library));
    assert(len > 0 && (size_t)len < sizeof id);
    assert(find(t, id) && (find(t, id)->flags & USH_ACCESS_SELECTED));
    assert(!find(t, "now/design[sleeve]") && !find(t, "now/path"));
    uint64_t revision = t->tree->revision;
    assert(!request(t, "act.activate", "now/design-previous", NULL, revision));
    draw_picker(t, picker);
    assert(!find(t, id) && find(t, "now/design[sleeve]"));
    refused(t, request(t, "act.activate", id, NULL, revision), "unavailable");
    refused(t, request(t, "act.activate", id, NULL, t->tree->revision), "unknown-node");
    assert(!request(t, "act.activate", "now/design[sleeve]", NULL, t->tree->revision));
    draw_picker(t, picker);
    assert(!strcmp(mzt_now_library_id(library), "sleeve"));
}

static void picker_controls(fixture *t) {
    const char *root = getenv("MUZAITEN_STATE_ROOT");
    assert(root && *root);
    mzt_paths paths = {0};
    int n = snprintf(paths.config_dir, sizeof paths.config_dir, "%s/access-XXXXXX", root);
    assert(n > 0 && (size_t)n < sizeof paths.config_dir && mkdtemp(paths.config_dir));
    gw_view *view = gw_open(NULL, GW_GLASS, true, true);
    assert(view);
    mzt_now_library *library = mzt_now_library_create(view, &paths);
    t->frame = (gw_frame){.connected = true};
    assert(library && gw_draw(view, &t->frame, 960, 720, 0, NULL));
    mzt_now_picker *picker = mzt_now_picker_create(NULL, view, library);
    assert(picker && !mzt_now_access_build_picker(t->access, picker));
    t->layout = *gw_controls(view);
    publish(t);
    assert(!strcmp(find(t, "now/switch")->name, "Choose design, Glasswave"));
    uint64_t player_revision = t->tree->revision;
    mzt_now_picker_open(picker);
    assert(!mzt_now_access_build_picker(t->access, picker));
    draw_picker(t, picker);
    assert(t->tree->revision > player_revision && (find(t, "now/design[glasswave]")->flags & USH_ACCESS_SELECTED));
    refused(t, request(t, "act.activate", "now/done", NULL, player_revision), "unavailable");
    ush_access_tree previous = *t->tree;
    draw_picker(t, picker);
    assert(t->tree->revision == previous.revision);
    const char *sleeve = "now/design[sleeve]";
    assert(!request(t, "act.focus", sleeve, NULL, previous.revision) && t->redraw && !t->sent);
    draw_picker(t, picker);
    assert(t->tree->revision > previous.revision && (find(t, sleeve)->flags & USH_ACCESS_FOCUSED));
    assert(gw_current_style(view) == GW_GLASS);
    ush_access_request old = {.op = "act.activate", .node = sleeve, .revision = previous.revision};
    refused(t, mzt_now_access_action(t->access, &previous, &old, &t->redraw), "unavailable");
    assert(!request(t, "act.activate", sleeve, NULL, t->tree->revision) && !t->sent && t->redraw);
    draw_picker(t, picker);
    assert(gw_current_style(view) == GW_SLEEVE && (find(t, sleeve)->flags & USH_ACCESS_SELECTED));
    assert(!request(t, "act.key", NULL, "Shift+Tab", t->tree->revision) && !t->sent);
    draw_picker(t, picker);
    assert(find(t, "now/design[glasswave]")->flags & USH_ACCESS_FOCUSED);
    assert(find(t, sleeve)->flags & USH_ACCESS_SELECTED);
    refused(t, request(t, "act.key", NULL, "v", t->tree->revision), "bad-argument");
    assert(!t->sent);
    picker_gestures(t, picker);
    picker_import(t, picker);
    picker_pages(t, picker, library);
    uint64_t revision = t->tree->revision;
    assert(!request(t, "act.activate", "now/done", NULL, revision) && !mzt_now_picker_active(picker));
    assert(mzt_now_access_picker_stale(t->access));
    refused(t, request(t, "act.activate", sleeve, NULL, revision), "unavailable");
    assert(!mzt_now_access_build_picker(t->access, picker));
    mzt_now_picker_destroy(picker);
    assert(gw_draw(view, &t->frame, 960, 720, 1, NULL));
    t->layout = *gw_controls(view);
    publish(t);
    assert(t->tree->revision > revision && !find(t, "now/picker"));
    assert(!strcmp(find(t, "now/switch")->name, "Choose design, Sleeve"));
    refused(t, request(t, "act.activate", "now/switch", NULL, revision), "unavailable");
    accept(t, "act.activate", "now/switch", NULL, GW_SWITCH);
    assert(t->intent.value == -1);
    mzt_now_library_destroy(library);
    gw_close(view);
}

static void adjustments(fixture *t) {
    gw_input_reset(&t->input);
    t->frame = (gw_frame){0};
    t->layout = (gw_layout){
        .width = 600,
        .height = 400,
        .n = 2,
        .control =
            {
                {.action = GW_ADJUST, .slot = 3, .name = "Glow", .enabled = true, .rect = {10, 20, 140, 48}},
                {.action = GW_ADJUST, .slot = 47, .name = "Glow", .enabled = true, .rect = {10, 80, 140, 48}},
            },
        .adjustments = {[3] = .25f, [47] = .5f},
        .adjustment_ids = {[3] = "halo", [47] = "cover_glow"},
    };
    const char *id = "now/adjust[cover_glow]";
    publish(t);
    const ush_access_node *n = find(t, id);
    assert(n && !strcmp(n->name, "Glow") && !strcmp(n->role, "slider") && !strcmp(n->value, "50%"));
    assert(strstr(n->description, "50%") && strstr(n->description, "Home") && strstr(n->description, "End"));
    assert(!strcmp(find(t, "now/adjust[halo]")->value, "25%"));
    accept(t, "act.focus", id, NULL, GW_NONE);
    assert(t->input.focus_slot == 47 && (find(t, id)->flags & USH_ACCESS_FOCUSED));
    accept(t, "act.activate", id, NULL, GW_ADJUST);
    assert(t->intent.slot == 47 && fabs(t->intent.value - .55) < .00001);
    accept(t, "act.key", NULL, "Shift+Right", GW_ADJUST);
    assert(t->intent.slot == 47 && fabs(t->intent.value - .505) < .00001);
    accept(t, "act.key", NULL, "Left", GW_ADJUST);
    assert(t->intent.slot == 47 && t->intent.value < .5);
    accept(t, "act.key", NULL, "Up", GW_ADJUST);
    assert(t->intent.slot == 47 && t->intent.value > .5);
    accept(t, "act.key", NULL, "Home", GW_ADJUST);
    assert(t->intent.slot == 47 && t->intent.value == 0);
    accept(t, "act.key", NULL, "End", GW_ADJUST);
    assert(t->intent.slot == 47 && t->intent.value == 1);

    uint64_t revision = t->tree->revision;
    t->layout.adjustments[47] = .5001f;
    refused(t, request(t, "act.activate", id, NULL, revision), "unavailable");
    assert(!t->sent);
    publish(t);
    assert(t->tree->revision > revision && !strcmp(find(t, id)->value, "50%"));
    t->layout.adjustments[47] = .505f;
    publish(t);
    assert(!strcmp(find(t, id)->value, "50.5%"));
    revision = t->tree->revision;
    SDL_strlcpy(t->layout.adjustment_ids[47], "other", sizeof t->layout.adjustment_ids[47]);
    refused(t, request(t, "act.key", NULL, "Up", revision), "unavailable");
    assert(!t->sent);
    SDL_strlcpy(t->layout.adjustment_ids[3], "cover_glow", sizeof t->layout.adjustment_ids[3]);
    publish(t);
    assert(t->tree->revision > revision && !strcmp(find(t, id)->value, "25%"));
    accept(t, "act.activate", id, NULL, GW_ADJUST);
    assert(t->intent.slot == 3 && t->intent.value > .25);
    t->layout.control[0].enabled = false;
    publish(t);
    assert(!find(t, id)->actions);
    refused(t, request(t, "act.activate", id, NULL, t->tree->revision), "inactive");

    SDL_strlcpy(t->layout.adjustment_ids[47], "cover_glow", sizeof t->layout.adjustment_ids[47]);
    assert(!mzt_now_access_build(t->access, &t->layout, &t->input, &t->frame, send_event, t));
    t->layout.control[1].slot = (int)SDL_arraysize(t->layout.adjustments);
    assert(!mzt_now_access_build(t->access, &t->layout, &t->input, &t->frame, send_event, t));
}

static void adjustment_hit_test(fixture *t) {
    gw_input_reset(&t->input);
    t->frame = (gw_frame){0};
    t->layout = (gw_layout){
        .width = 600,
        .height = 400,
        .n = 2,
        .control =
            {
                {.action = GW_MOTION, .name = "Reduce motion", .enabled = true, .rect = {0, 0, 300, 200}},
                {.action = GW_ADJUST, .slot = 47, .name = "Glow", .enabled = true, .rect = {56, 80, 48, 48}},
            },
        .adjustments = {[47] = .5f},
        .adjustment_ids = {[47] = "cover_glow"},
    };
    publish(t);
    ush_access_request point = {
        .op = "act.activate", .has_point = true, .x = 80, .y = 104, .revision = t->tree->revision};
    assert(!mzt_now_access_action(t->access, t->tree, &point, &t->redraw));
    assert(t->intent.action == GW_ADJUST && t->intent.slot == 47);
    publish(t);
    point.revision = t->tree->revision;
    point.x = 57;
    point.y = 81;
    assert(!mzt_now_access_action(t->access, t->tree, &point, &t->redraw));
    assert(t->intent.action == GW_MOTION);
}

int main(void) {
    fixture t = {0};
    t.access = mzt_now_access_create();
    gw_input_reset(&t.input);
    t.frame = (gw_frame){
        .count = GW_TRACKS,
        .epoch = 11,
        .revision = 27,
        .elapsed = 25,
        .duration = 100,
        .volume = .5f,
        .connected = true,
        .can_volume = true,
        .can_like = true,
        .can_seek = true,
        .can_move = true,
        .shuffle = true,
    };
    for (int i = 0; i < GW_TRACKS; ++i) {
        gw_track *track = &t.frame.tracks[i];
        snprintf(track->id, sizeof track->id, "private[%d]", i);
        SDL_strlcpy(track->title, "Song", sizeof track->title);
        SDL_strlcpy(track->artist, "Artist", sizeof track->artist);
        SDL_strlcpy(track->album, "Album", sizeof track->album);
    }
    all_controls(&t);
    occurrences(&t);
    gestures(&t);
    picker_controls(&t);
    adjustments(&t);
    adjustment_hit_test(&t);
    mzt_now_access_destroy(t.access);
    puts("Now Playing accessibility checks passed");
    return 0;
}
