#include "now_access.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "scene.h"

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
            assert(t->intent.value == (double)GW_STYLES);
        }
    }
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
    mzt_now_access_destroy(t.access);
    puts("Now Playing accessibility checks passed");
    return 0;
}
