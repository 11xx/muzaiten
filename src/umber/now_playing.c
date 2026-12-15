#include "now_playing.h"
#include "renderer.h"
#include "ui_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#if MUZAITEN_UMBER_DEV_TOOLS
#include "now_canvas.h"
#include "now_pins.h"
#include "now_studio.h"

static bool editing(const mzt_now_player *p) {
    return mzt_now_pins_active(p->pins) || mzt_now_studio_active(p->studio);
}

static bool tool_event(mzt_now_player *p, const SDL_Event *e) {
    bool was = editing(p);
    if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&
        !(e->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT | SDL_KMOD_SHIFT))) {
        if (e->key.key == SDLK_F9 && p->pins) {
            mzt_now_studio_cancel(p->studio);
        } else if (e->key.key == SDLK_F12 && p->studio) {
            mzt_now_pins_cancel(p->pins);
        }
    }
    bool used = mzt_now_pins_event(p->pins, e) || mzt_now_studio_event(p->studio, e);
    if (was != editing(p)) {
        mzt_access_host_withdraw(p->host);
    }
    if (used || was || editing(p)) {
        p->redraw = true;
        return true;
    }
    return false;
}

static void decorate(void *data, int w, int h) {
    mzt_now_player *p = data;
    if (!editing(p)) {
        return;
    }
    const umber_studio_canvas_ops *ops = mzt_now_canvas_begin(p->canvas, w, h);
    if (!ops) {
        return;
    }
    if (mzt_now_pins_active(p->pins)) {
        mzt_now_pins_draw(p->pins, ops);
    } else {
        mzt_now_studio_draw(p->studio, ops);
    }
    const uint8_t *rgba = mzt_now_canvas_finish(p->canvas);
    gw_overlay(p->view, rgba, w, h, mzt_now_canvas_revision(p->canvas));
}
#else
static bool editing(const mzt_now_player *p) {
    (void)p;
    return false;
}
#endif

_Static_assert((int)MZT_VISUALIZER_BAND_COUNT == (int)GW_BANDS, "spectrum projection size");

/* The epoch gates track-scoped gestures. A new playback of the same occurrence
 * and an authoritative runtime reconnection both start a new epoch. */
static uint64_t mix_bytes(uint64_t h, const char *s) {
    for (; *s; ++s) {
        h = (h ^ (uint8_t)*s) * UINT64_C(1099511628211);
    }
    return h * UINT64_C(1099511628211);
}

static uint64_t epoch(const mzt_ipc_state *s) {
    uint64_t h = mix_bytes(s->connection_generation, s->store_generation);
    h = mix_bytes(h ^ s->incarnation, s->play_instance_id);
    return mix_bytes(h, s->current_occurrence_id);
}

static void track(gw_track *t, const char *id, const char *title, const char *artist, const char *album) {
    SDL_strlcpy(t->id, id, sizeof t->id);
    SDL_utf8strlcpy(t->title, title, sizeof t->title);
    SDL_utf8strlcpy(t->artist, artist, sizeof t->artist);
    SDL_utf8strlcpy(t->album, album, sizeof t->album);
    /* Procedural fallback art belongs to the record, never to a queue position. */
    t->seed = mix_bytes(mix_bytes(UINT64_C(14695981039346656037), artist), *album ? album : title);
}

static bool can_edit(const mzt_now_player *p, const mzt_ipc_state *s) {
    return mzt_now_art_can_move(p->art, p->host->ui, s) && !mzt_ipc_queue_mutation_pending(p->host->ipc);
}

static void project(const mzt_now_player *p, const mzt_ipc_state *s, double now, gw_frame *f) {
    memset(f, 0, sizeof *f);
    f->epoch = epoch(s);
    f->revision = s->queue_revision;
    f->connected = s->conn == MZT_CONN_CONNECTED || s->conn == MZT_CONN_DEMO;
    f->can_volume = f->connected;
    f->volume = (float)fmax(0., fmin(1., s->volume_percent / 100.));
    if (!mzt_ipc_has_active_track(s)) {
        f->can_start = f->connected && s->queue_total > 0;
        (void)mzt_ipc_now_preference(p->host->ipc, false, NULL);
        return;
    }
    track(&f->tracks[0], s->current_occurrence_id, s->current_title, s->current_artist, s->current_album);
    f->count = 1;
    for (int i = 1; i < GW_TRACKS; ++i) {
        const mzt_track *tr = mzt_now_art_track(p->art, s, i);
        if (!tr) {
            break;
        }
        track(&f->tracks[i], tr->occurrence_id, tr->title, tr->artist, tr->album);
        ++f->count;
    }
    f->queue_pending = f->count == 1 && s->current_index >= 0 && s->current_index < s->queue_total - 1;
    f->playing = s->is_playing;
    f->no_repeat = s->repeat_ipc_unsupported;
    f->no_shuffle = s->shuffle_ipc_unsupported;
    f->shuffle = *s->shuffle_mode && strcasecmp(s->shuffle_mode, "off") != 0;
    f->repeat = !strcasecmp(s->repeat_mode, "one") ? 2 : !strcasecmp(s->repeat_mode, "all") ? 1 : 0;
    f->can_like = mzt_ipc_now_preference(p->host->ipc, true, &f->liked);
    f->can_move = can_edit(p, s);
    double length = s->tb_duration_ms > 0 ? (double)s->tb_duration_ms / 1000.0 : s->duration_sec;
    if (isfinite(length) && length > 0. && length < (double)INT64_MAX / 1000.) {
        f->duration = length;
    }
    f->can_seek = *s->current_occurrence_id && f->duration > 0.;
    f->elapsed = fmax(0., mzt_ipc_interpolated_elapsed_sec(s, now));
    if (s->visualizer_available) {
        memcpy(f->bands, s->visualizer_bands, sizeof f->bands);
    }
}

static bool queue_action(mzt_now_player *p, const mzt_ipc_state *s, gw_intent intent) {
    const gw_frame *held = &p->shown;
    if (held->revision != s->queue_revision || intent.slot < 1 || intent.slot >= held->count ||
        mzt_ipc_queue_mutation_pending(p->host->ipc)) {
        return false;
    }
    for (int i = 0; i < held->count; i++) {
        const mzt_track *tr = mzt_now_art_track(p->art, s, i);
        if (!tr || strcmp(tr->occurrence_id, held->tracks[i].id) != 0) {
            return false;
        }
    }
    const char *id = held->tracks[intent.slot].id;
    if (intent.action == GW_PLAY) {
        return mzt_ipc_queue_jump(p->host->ipc, id, -1);
    }
    if (!held->can_move || !can_edit(p, s) || intent.target < 1 || intent.target >= held->count ||
        intent.target == intent.slot) {
        return false;
    }
    /* The runtime accepts a pre-removal gap, anchored to the preceding occurrence. */
    int gap = intent.target + (intent.target > intent.slot ? 1 : 0);
    if (s->current_index < 0 || s->current_index > INT_MAX - gap) {
        return false;
    }
    const char *anchor = held->tracks[gap - 1].id;
    if (!*anchor || !strcmp(anchor, id)) {
        return false;
    }
    return mzt_ipc_queue_move_many_anchored(p->host->ipc, &id, NULL, 1, s->current_index + gap, anchor);
}

static bool commit(mzt_now_player *p, gw_intent intent) {
    mzt_ipc *ipc = p->host->ipc;
    const mzt_ipc_state *s = mzt_ipc_get_state(ipc);
    const gw_frame *f = &p->shown;
    switch (intent.action) {
    case GW_NONE:
        return true;
    case GW_QUEUE:
    case GW_EXIT:
        p->closing = true;
        p->open_queue = intent.action == GW_QUEUE;
        return true;
    case GW_SWITCH:
        p->style = intent.value == GW_STYLES ? (gw_style)((p->style + 1) % GW_STYLES) : (gw_style)intent.value;
        gw_select(p->view, p->style, p->reduced);
        return true;
    case GW_MOTION:
        p->follow_system = false;
        p->reduced = !p->reduced;
        gw_select(p->view, p->style, p->reduced);
        return true;
    default:
        break;
    }
    if (!s || !f->connected || f->epoch != epoch(s) || !isfinite(intent.value)) {
        return false;
    }
    if (intent.action == GW_VOLUME) {
        return f->can_volume && mzt_ipc_volume(ipc, intent.value * 100.);
    }
    if (intent.action == GW_TOGGLE && f->can_start && !f->count) {
        return s->queue_total > 0 && !mzt_ipc_has_active_track(s) && s->queue_revision == f->revision &&
               mzt_ipc_play_pause(ipc);
    }
    if (!mzt_ipc_has_active_track(s) || !f->count || !*f->tracks[0].id ||
        strcmp(s->current_occurrence_id, f->tracks[0].id) != 0) {
        return false;
    }
    switch (intent.action) {
    case GW_PREVIOUS:
        return mzt_ipc_prev(ipc);
    case GW_FORWARD:
        return mzt_ipc_next(ipc);
    case GW_TOGGLE:
        return s->is_playing == f->playing && mzt_ipc_play_pause(ipc);
    case GW_LIKE:
        return f->can_like && mzt_ipc_now_set_like(ipc, !f->liked);
    case GW_SHUFFLE:
        return !s->shuffle_ipc_unsupported && mzt_ipc_shuffle(ipc, f->shuffle ? "off" : "queue");
    case GW_REPEAT:
        return !s->repeat_ipc_unsupported && mzt_ipc_repeat(ipc, f->repeat == 0   ? "all"
                                                                 : f->repeat == 1 ? "one"
                                                                                  : "off");
    case GW_SEEK:
        return f->can_seek && intent.value >= 0. && intent.value <= 1. &&
               mzt_ipc_seek_ms(ipc, (int64_t)llround(intent.value * f->duration * 1000.));
    case GW_MOVE:
    case GW_PLAY:
        return queue_action(p, s, intent);
    default:
        return false;
    }
}

static bool send_event(void *data, const SDL_Event *e) {
    mzt_now_player *p = data;
    if (!p->view || !p->visible || p->closing || editing(p)) {
        return false;
    }
    gw_intent intent = {0};
    if (!gw_event(p->view, &p->shown, e, &intent)) {
        return false;
    }
    p->redraw = true;
    return commit(p, intent);
}

static double display_rate(SDL_Window *win) {
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
    return mode && mode->refresh_rate > 1.f ? (double)mode->refresh_rate : 60.;
}

bool mzt_now_player_event(mzt_now_player *p, const SDL_Event *e) {
    if (e->type == SDL_EVENT_MOUSE_REMOVED && p->window) {
#if MUZAITEN_UMBER_DEV_TOOLS
        if (p->canvas) {
            (void)tool_event(p, e);
        }
#endif
        (void)send_event(p, e);
    }
    if (!p->window || SDL_GetWindowFromEvent(e) != p->window) {
        return false;
    }
    if (e->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        p->closing = true;
    }
    if (e->type >= SDL_EVENT_WINDOW_FIRST && e->type <= SDL_EVENT_WINDOW_LAST) {
        p->redraw = true;
        if (e->type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || e->type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
            p->refresh = display_rate(p->window);
        }
    }
#if MUZAITEN_UMBER_DEV_TOOLS
    if (p->canvas && tool_event(p, e)) {
        return true;
    }
#endif
    (void)send_event(p, e);
    return true;
}

void mzt_now_player_close(mzt_now_player *p) {
    if (!p->window) {
        return;
    }
    if (p->host->showing_now) {
        mzt_access_host_withdraw(p->host);
    }
    mzt_ipc_visualizer_tick(p->host->ipc, mzt_now_ms(), false);
    mzt_ipc_now_preference(p->host->ipc, false, NULL);
    if (p->verbose) {
        fprintf(stderr, "Now Playing closed: frames=%llu signal_frames=%llu first_draw_ms=%.1f\n",
                (unsigned long long)p->frames, (unsigned long long)p->signals, p->first_ms);
    }
#if MUZAITEN_UMBER_DEV_TOOLS
    mzt_now_pins_destroy(p->pins);
    mzt_now_studio_destroy(p->studio);
    mzt_now_canvas_destroy(p->canvas);
    p->pins = NULL;
    p->studio = NULL;
    p->canvas = NULL;
#endif
    mzt_now_art_destroy(p->art);
    gw_close(p->view);
    SDL_DestroyWindow(p->window);
    p->art = NULL;
    p->window = NULL;
    p->view = NULL;
    p->closing = false;
    p->visible = false;
    p->owns_access = false;
    p->open_queue = false;
    p->shown = (gw_frame){0};
}

void mzt_now_player_shutdown(mzt_now_player *p) {
    if (p->device) {
        SDL_DestroyGPUDevice(p->device);
        p->device = NULL;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
}

static bool start(mzt_now_player *p) {
    p->frames = 0;
    p->signals = 0;
    p->last_signal = 0;
    p->origin_ms = mzt_now_ms();
    p->first_ms = 0.;
    SDL_Window *parent = p->host->window;
    mzt_ui_cancel_interaction(p->host->ui, parent);
    if (p->follow_system) {
        p->reduced = p->host->ui->system_reduced_motion;
    }
    SDL_DisplayID display = SDL_GetDisplayForWindow(parent);
    SDL_Rect area = {0, 0, 1240, 720};
    if (display) {
        (void)SDL_GetDisplayBounds(display, &area);
    }
    p->window = SDL_CreateWindow("Muzaiten · Now Playing", area.w, area.h,
                                 SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!p->window) {
        return false;
    }
    if (display) {
        int center = (int)SDL_WINDOWPOS_CENTERED_DISPLAY(display);
        (void)SDL_SetWindowPosition(p->window, center, center);
    }
    p->art = mzt_now_art_create();
    /* On Wayland, tearing down a second Vulkan device while the primary
     * render thread waits for a presentation can invalidate the driver's
     * wait path. Pin the device, never the artwork or its window. */
    if (!p->cpu && !p->device && SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        p->device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
        if (!p->device) {
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
    }
    gw_host context = {.device = p->device};
#if MUZAITEN_UMBER_DEV_TOOLS
    context.decorate = decorate;
    context.user = p;
#endif
    context.faces = mzt_renderer_faces(p->renderer, &context.face_count);
    p->view = gw_open_on(p->window, p->style, p->reduced, &context);
    if (!p->view || !p->art) {
        return false;
    }
#if MUZAITEN_UMBER_DEV_TOOLS
    p->canvas = mzt_now_canvas_create(context.faces, context.face_count);
    if (p->canvas) {
        p->pins = mzt_now_pins_create(p->bridge, p->window, p->view, p->paths);
        p->studio = mzt_now_studio_create(p->window, p->view, p->paths);
    }
#endif
    (void)SDL_SetWindowFullscreen(p->window, true);
    if (!SDL_ShowWindow(p->window)) {
        return false;
    }
    (void)SDL_RaiseWindow(p->window);
    p->refresh = display_rate(p->window);
    p->redraw = true;
    p->status_ms = mzt_now_ms();
    p->next_ms = p->status_ms;
    if (p->verbose) {
        fprintf(stderr, "Now Playing: %s, display %.2f Hz\n", gw_driver(p->view), p->refresh);
    }
    return true;
}

static bool failed(mzt_now_player *p) {
    fprintf(stderr, "muzaiten-umber: Now Playing unavailable: %s\n", SDL_GetError());
    mzt_ui_set_notice(p->host->ui, "Could not display Now Playing");
    mzt_now_player_close(p);
    return true;
}

static bool present(mzt_now_player *p, double now, bool active) {
    int w = 0, h = 0;
    if (!SDL_GetWindowSizeInPixels(p->window, &w, &h) || w <= 0 || h <= 0) {
        p->next_ms = now + 32.;
        return true;
    }
    const mzt_ipc_state *s = mzt_ipc_get_state(p->host->ipc);
    gw_frame fresh;
    project(p, s, now, &fresh);
    bool changed = mzt_now_art_update(p->art, p->host->ui, p->host->ipc, &fresh);
    if (!editing(p) && !p->redraw && !changed && p->reduced && !fresh.playing && !gw_art_waiting(p->view) && !p->host->accepted &&
        p->frames) {
        gw_frame state = fresh;
        for (int i = 0; i < GW_TRACKS; i++) {
            state.tracks[i].rgba = NULL;
        }
        if (!memcmp(&p->shown, &state, sizeof state)) {
            if (active) {
                mzt_access_host_publish_now(p->host, p->window, gw_controls(p->view), gw_selection(p->view), &p->shown,
                                            send_event, p);
            }
            p->next_ms = now + 100.;
            return true;
        }
    }
#if MUZAITEN_UMBER_DEV_TOOLS
    if (p->canvas) {
        mzt_now_studio_signal(p->studio, s->visualizer_available && fresh.playing && !p->reduced);
        mzt_now_studio_sync(p->studio);
    }
#endif
    if (!gw_draw(p->view, &fresh, w, h, (now - p->origin_ms) * .001, NULL)) {
        return false;
    }
    if (!p->frames) {
        p->first_ms = mzt_now_ms() - p->origin_ms;
    }
    p->frames++;
    if (s->visualizer_available && p->last_signal != s->visualizer_sequence) {
        p->signals++;
        p->last_signal = s->visualizer_sequence;
    }
    p->shown = fresh;
    for (int i = 0; i < GW_TRACKS; i++) {
        p->shown.tracks[i].rgba = NULL;
    }
    if (active && !editing(p)) {
        mzt_access_host_publish_now(p->host, p->window, gw_controls(p->view), gw_selection(p->view), &p->shown,
                                    send_event, p);
    }
    p->redraw = false;
    bool software = strcmp(gw_driver(p->view), "cpu") == 0;
    double rate = fmin(software ? 60. : 240., p->refresh);
    if (p->reduced && !gw_art_waiting(p->view)) {
        rate = fresh.playing ? 15. : 5.;
    }
    double interval = 1000. / rate;
    if (p->next_ms > now + interval || p->next_ms < now - interval) {
        p->next_ms = now;
    }
    if (p->next_ms <= now + .25) {
        p->next_ms += interval;
    }
    return true;
}

bool mzt_now_player_update(mzt_now_player *p, double now, bool ready) {
    bool transition = false;
    if (mzt_ui_take_now_playing_request(p->host->ui)) {
        if (p->window) {
            p->closing = true;
        } else if (!start(p)) {
            return failed(p);
        } else {
            transition = true;
            now = mzt_now_ms();
        }
    }
    if (!p->window) {
        return transition;
    }
    if (p->closing) {
        if (p->open_queue) {
            mzt_ui_set_view(p->host->ui, MZT_VIEW_QUEUE);
        }
        /* Leaving the player respects an explicit tray hide. Opening the
         * queue is a separate navigation request that needs a visible host. */
        p->restore = p->open_queue || !(SDL_GetWindowFlags(p->host->window) & SDL_WINDOW_HIDDEN);
        mzt_now_player_close(p);
        return true;
    }
    SDL_WindowFlags flags = SDL_GetWindowFlags(p->window);
    bool visible = (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) == 0;
    bool active = visible && ((flags & SDL_WINDOW_INPUT_FOCUS) != 0 || SDL_GetKeyboardFocus() != p->host->window);
    if (active != p->owns_access) {
        p->owns_access = active;
        mzt_access_host_withdraw(p->host);
        p->redraw = true;
        transition = true;
    }
    if (visible != p->visible) {
        p->visible = visible;
        mzt_now_art_set_visible(p->art, p->host->ui, visible);
        if (!visible) {
            mzt_ipc_now_preference(p->host->ipc, false, NULL);
        }
        p->redraw = true;
    }
    if (p->follow_system && p->reduced != p->host->ui->system_reduced_motion) {
        p->reduced = p->host->ui->system_reduced_motion;
        gw_select(p->view, p->style, p->reduced);
        p->redraw = true;
    }
    bool spectrum = visible && p->style == GW_GLASS && !p->reduced && ready;
    mzt_ipc_visualizer_tick(p->host->ipc, now, spectrum);
    if (!visible) {
        return transition;
    }
    const mzt_ipc_state *s = mzt_ipc_get_state(p->host->ipc);
    if (!s->has_timebase && s->is_playing && now - p->status_ms >= 500.) {
        p->status_ms = now;
        (void)mzt_ipc_fetch_status(p->host->ipc);
    }
    if (p->redraw || now + .25 >= p->next_ms || (active && p->host->accepted)) {
        if (ready) {
            mzt_ui_sync_live_ipc(p->host->ui, p->host->ipc, now);
        }
        if (!present(p, now, active)) {
            return failed(p);
        }
    }
    return transition;
}

int mzt_now_player_wait(const mzt_now_player *p, int timeout_ms) {
    if (!p->visible) {
        return timeout_ms;
    }
    double ms = p->redraw ? 0. : ceil(p->next_ms - mzt_now_ms() - .25);
    if (ms <= 0.) {
        return 0;
    }
    return ms < (double)timeout_ms ? (int)ms : timeout_ms;
}
