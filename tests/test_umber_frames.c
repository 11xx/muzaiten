/* Print a digest of the drawing commands of many desktop states, one line each.
 * tests/check_umber_frames.sh compares two checkouts with it. */
#include "ui_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t time_ns;
Uint64 __wrap_SDL_GetTicksNS(void) { return time_ns; }
bool __wrap_SDL_OpenURL(const char *url) { return url != NULL; }
uint64_t __wrap_ush_host_visible_clock_ns(const ush_host *host) {
    (void)host;
    return time_ns;
}

Uint64 __wrap_SDL_GetTicks(void) { return time_ns / 1000000U; } /* the blinking caret */
double __wrap_mzt_now_ms(void) { return (double)time_ns / 1e6; }

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;

static uint64_t mix(uint64_t digest, const void *data, size_t size) {
    const unsigned char *bytes = data;
    for (size_t i = 0; i < size; ++i) digest = (digest ^ bytes[i]) * UINT64_C(1099511628211);
    return digest;
}

/* A page about the running program shows its memory and times, so only its shape counts. */
static bool live;

static void print_frame(const char *name, int width, int height) {
    umber_frame frame;
    /* The second frame has the layout that the first one measured. */
    for (int i = 0; i < 2; ++i) {
        time_ns += UINT64_C(2000000000);
        assert(mzt_ui_build_frame(ui, width, height, state, renderer, &frame));
    }
    uint64_t digest = mix(UINT64_C(14695981039346656037), &frame.clear, sizeof frame.clear);
    for (uint32_t i = 0; i < frame.count; ++i) {
        umber_command c = frame.commands[i];
        if (live) {
            digest = mix(digest, &c.kind, sizeof c.kind);
            digest = mix(digest, &c.y, sizeof c.y);
            continue;
        }
        if (c.text) digest = mix(digest, c.text, c.length);
        c.text = NULL;
        /* Field by field, so that padding does not count. */
        digest = mix(digest, &c.kind, sizeof c.kind);
        digest = mix(digest, &c.clip, sizeof c.clip);
        digest = mix(digest, &c.element, sizeof c.element);
        digest = mix(digest, &c.x, 8U * sizeof(float));
        digest = mix(digest, &c.colour, 2U * sizeof(uint32_t));
        digest = mix(digest, c.p, sizeof c.p);
        digest = mix(digest, &c.ref, 2U * sizeof(uint32_t));
        digest = mix(digest, &c.plane, sizeof c.plane);
        digest = mix(digest, &c.reflect, sizeof c.reflect);
    }
    digest = mix(digest, frame.clips, 4U * sizeof(int32_t) * frame.clip_count);
    const char *wanted = getenv("FRAME");
    if (wanted && *wanted && strstr(name, wanted)) {
        for (uint32_t i = 0; i < frame.count; ++i) {
            const umber_command *c = &frame.commands[i];
            printf("%s %u: kind %u clip %u element %08x at %g %g %g %g colours %08x %08x p %g %g %g %g ref %u %.*s\n",
                   name, i, c->kind, c->clip, c->element, c->x, c->y, c->w, c->h, c->colour, c->colour2, c->p[0], c->p[1],
                   c->p[2], c->p[3], c->ref, c->text ? (int)c->length : 0, c->text ? c->text : "");
        }
    }
    printf("%s %dx%d %u %016llx\n", name, width, height, frame.count, (unsigned long long)digest);
}

static void point(float x, float y) {
    SDL_Event move = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = x, .y = y}};
    (void)mzt_ui_handle_event(ui, &move, ipc, NULL);
}

static void views(const char *fixture) {
    static const char *const names[] = {"queue", "library", "playlists", "search", "files", "history",
                                        "extensions", "diagnostics"};
    static const char *const presets[] = {"classic", "queue-focus", "compact"};
    static const int sizes[][2] = {{1280, 800}, {900, 600}, {1720, 1000}};
    char name[128];
    for (int preset = 0; preset < 3; ++preset) {
        mzt_ui_apply_preset(ui, (mzt_preset)preset, false);
        for (int theme = MZT_THEME_LIGHT; theme <= MZT_THEME_DARK; ++theme) {
            mzt_ui_set_theme(ui, (mzt_theme_id)theme);
            for (int view = 0; view < 8; ++view) {
                mzt_ui_cancel_interaction(ui, NULL);
                mzt_ui_set_view(ui, (mzt_view)view);
                live = view == MZT_VIEW_DIAGNOSTICS;
                for (int size = 0; size < 3; ++size) {
                    snprintf(name, sizeof name, "%s/%s/%s/%s", fixture, presets[preset],
                             theme == MZT_THEME_DARK ? "dark" : "light", names[view]);
                    print_frame(name, sizes[size][0], sizes[size][1]);
                }
                /* What the pointer lights up, across the window. */
                for (int i = 0; i < 6 && preset == 0; ++i) {
                    static const float spots[][2] = {{90, 300}, {500, 220}, {640, 500}, {1180, 300}, {1180, 700}, {640, 60}};
                    point(spots[i][0], spots[i][1]);
                    snprintf(name, sizeof name, "%s/%s/%s/%s/pointer-%d", fixture, presets[preset],
                             theme == MZT_THEME_DARK ? "dark" : "light", names[view], i);
                    print_frame(name, 1280, 800);
                }
                SDL_Event leave = {.type = SDL_EVENT_WINDOW_MOUSE_LEAVE};
                (void)mzt_ui_handle_event(ui, &leave, ipc, NULL);
            }
        }
    }
}

/* The bar at the bottom: a running job, then each warning. */
static void notices(void) {
    live = false;
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    state->scan_running = true;
    snprintf(state->scan_text, sizeof state->scan_text, "Reading 40 of 100 files");
    print_frame("notice/scan", 1280, 800);
    state->analysis_running = true;
    print_frame("notice/scan-and-analysis", 900, 600);
    state->scan_running = state->analysis_running = false;
    snprintf(state->output_warning, sizeof state->output_warning, "The device plays another rate");
    print_frame("notice/output", 1280, 800);
    state->output_warning[0] = 0;
    snprintf(state->stalled_occurrence_id, sizeof state->stalled_occurrence_id, "stalled");
    snprintf(state->stall_message, sizeof state->stall_message, "The song does not answer");
    print_frame("notice/stalled", 1280, 800);
    state->stalled_occurrence_id[0] = state->stall_message[0] = 0;
    state->dsd_prompt_id = 7U;
    print_frame("notice/dsd", 1280, 800);
    state->dsd_prompt_id = 0U;
}

/* A fixed random walk with the pointer, the wheel and the keyboard. It reaches menus, popovers, selections and
 * scrolled lists that the states above do not. */
static void walk(const char *fixture, uint32_t seed, int steps) {
    static const SDL_Keycode keys[] = {SDLK_DOWN, SDLK_UP, SDLK_LEFT, SDLK_RIGHT, SDLK_TAB, SDLK_RETURN, SDLK_SPACE,
                                       SDLK_ESCAPE, SDLK_ESCAPE, SDLK_HOME, SDLK_END, SDLK_PAGEDOWN, SDLK_F, SDLK_A,
                                       SDLK_1, SDLK_2, SDLK_3, SDLK_4, SDLK_5, SDLK_6, SDLK_7, SDLK_SLASH, SDLK_J};
    char name[128];
    live = false;
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
    for (int step = 0; step < steps; ++step) {
        if (step % 50 == 0) {
            if (ui->dlg.active != MZT_DLG_NONE) mzt_dialogs_close(ui, NULL);
            mzt_ui_cancel_interaction(ui, NULL);
            mzt_ui_set_view(ui, (mzt_view)(step / 50 % MZT_VIEW_DIAGNOSTICS));
        }
        uint32_t draw[4];
        for (int i = 0; i < 4; ++i) {
            seed = seed * 1664525U + 1013904223U;
            draw[i] = seed >> 8U;
        }
        const float x = (float)(draw[0] % 1280U), y = (float)(draw[1] % 800U);
        const uint32_t action = draw[2] % 10U;
        point(x, y);
        if (action < 5U) {
            SDL_Event click = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .down = true, .x = x, .y = y}};
            click.button.button = action == 0U ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            click.button.clicks = action == 1U ? 2 : 1;
            (void)mzt_ui_handle_event(ui, &click, ipc, NULL);
            click.type = SDL_EVENT_MOUSE_BUTTON_UP;
            click.button.down = false;
            (void)mzt_ui_handle_event(ui, &click, ipc, NULL);
        } else if (action < 7U) {
            SDL_Event wheel = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .mouse_x = x, .mouse_y = y}};
            wheel.wheel.y = action == 5U ? -3.0f : 2.0f;
            (void)mzt_ui_handle_event(ui, &wheel, ipc, NULL);
        } else {
            SDL_Event key = {.key = {.type = SDL_EVENT_KEY_DOWN, .down = true}};
            key.key.key = keys[draw[3] % (sizeof keys / sizeof keys[0])];
            (void)mzt_ui_handle_event(ui, &key, ipc, NULL);
        }
        live = ui->view == MZT_VIEW_DIAGNOSTICS;
        snprintf(name, sizeof name, "%s/walk-%d", fixture, step);
        print_frame(name, 1280, 800);
    }
}

static void dialogs(void) {
    char name[64];
    live = false;
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    for (int id = MZT_DLG_NONE + 1; id < MZT_DLG_COUNT; ++id) {
        mzt_dialogs_open(ui, (mzt_dialog_id)id, ipc, NULL);
        snprintf(name, sizeof name, "dialog-%d", id);
        print_frame(name, 1280, 800);
        print_frame(name, 900, 600);
        mzt_dialogs_close(ui, NULL);
    }
}

int main(void) {
    assert(SDL_Init(SDL_INIT_VIDEO));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, why, sizeof why);
    assert(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    ipc = mzt_ipc_create();
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    views("empty");
    mzt_ipc_load_demo_fixture(ipc);
    views("demo");
    dialogs();
    notices();
    walk("demo", 1U, 1500);
    mzt_ipc_load_bench_fixture(ipc);
    views("many");
    walk("many", 2U, 1500);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    return 0;
}
