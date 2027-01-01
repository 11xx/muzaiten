#include "access_host.h"
#include "desktop_control.h"
#include "ipc.h"
#include "layout_config.h"
#include "mzt_paths.h"
#include "p6/p6_utf8.h"
#include "renderer.h"
#include "studio_bridge.h"
#include "tray.h"
#include "ui_dialogs.h"
#include "ui_internal.h"

#include <SDL3/SDL.h>
#include <umber-shell/host.h>
#include <umber-shell/plat.h>
#if MUZAITEN_UMBER_DEV_TOOLS
#include <umber/studio_sdl.h>
#endif

#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef MUZAITEN_VERSION
#define MUZAITEN_VERSION "0.0.0+unknown"
#endif

static volatile sig_atomic_t g_sig_quit = 0;

static void handle_term_signal(int sig) {
    (void)sig;
    g_sig_quit = 1;
}

typedef struct mzt_wake_ctx {
    Uint32 event_type;
    _Atomic bool queued;
} mzt_wake_ctx;

static void handle_renderer_wake(void *user_data, uint32_t flags, uint64_t geometry_gen) {
    (void)flags;
    (void)geometry_gen;
    mzt_wake_ctx *ctx = (mzt_wake_ctx *)user_data;
    if (ctx == NULL || ctx->event_type == 0U || ctx->event_type == (Uint32)-1) return;
    if (atomic_exchange_explicit(&ctx->queued, true, memory_order_acq_rel)) return;
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ctx->event_type;
    if (!SDL_PushEvent(&ev)) {
        atomic_store_explicit(&ctx->queued, false, memory_order_release);
    }
}

typedef struct mzt_picker_target {
    uint64_t epoch;
    mzt_dialog_id dialog;
    int field;
    SDL_WindowID scan_window;
    uint64_t connection_generation;
} mzt_picker_target;

static struct {
    pthread_mutex_t lock;
    _Atomic bool ready;
    Uint32 event;
    bool in_flight;
    bool failed;
    mzt_picker_target target;
    char path[PATH_MAX];
    char initial[PATH_MAX];
} picker = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void SDLCALL native_picker_callback(void *data, const char *const *files, int filter) {
    (void)data;
    (void)filter;
    pthread_mutex_lock(&picker.lock);
    if (!picker.in_flight) {
        pthread_mutex_unlock(&picker.lock);
        return;
    }
    picker.in_flight = false;
    if (picker.event != 0U && picker.event != (Uint32)-1 &&
        (files == NULL || files[0] != NULL)) {
        picker.failed = files == NULL || files[1] != NULL || strlen(files[0]) >= sizeof(picker.path);
        snprintf(picker.path, sizeof(picker.path), "%s", picker.failed ? "" : files[0]);
        atomic_store_explicit(&picker.ready, true, memory_order_release);
        SDL_Event wake = {.type = picker.event};
        (void)SDL_PushEvent(&wake);
    }
    pthread_mutex_unlock(&picker.lock);
}

static p6_text_input *picker_input(mzt_ui *ui, const mzt_picker_target *target) {
    if (target->epoch != ui->picker_epoch || ui->dlg.active != target->dialog) return NULL;
    if (target->field == -1) {
        return ui->active_sheet == MZT_SHEET_AUTH && ui->ext_mgr_install_open
            ? &ui->ext_install_input : NULL;
    }
    if (target->field < 0 || target->field >= 3 ||
        (target->dialog == MZT_DLG_SOURCE_DIRS && !ui->dlg.src_add_open) ||
        (target->dialog == MZT_DLG_LINK_ROOTS && !ui->dlg.link_add_open)) return NULL;
    return &ui->dlg.inputs[target->field];
}

static bool picker_open(mzt_picker_target target, SDL_Window *win, mzt_picker_kind kind, const char *current) {
    pthread_mutex_lock(&picker.lock);
    if (picker.event == 0U || picker.event == (Uint32)-1 || picker.in_flight ||
        atomic_load_explicit(&picker.ready, memory_order_relaxed)) {
        pthread_mutex_unlock(&picker.lock);
        return false;
    }
    picker.target = target;
    snprintf(picker.initial, sizeof(picker.initial), "%s", current[0] == '/' ? current : "");
    const char *initial = picker.initial[0] != '\0' ? picker.initial : NULL;
    picker.in_flight = true;
    pthread_mutex_unlock(&picker.lock);

    static const SDL_DialogFileFilter playlists[] = {
        {"Playlist files", "m3u;m3u8;pls;csv;txt;jsonl;ndjson;json;xspf"},
    };
    static const SDL_DialogFileFilter radio_profile[] = {{"Radio profiles", "json"}};
    if (kind == MZT_PICKER_RADIO_EXPORT) {
        SDL_ShowSaveFileDialog(native_picker_callback, NULL, win, radio_profile, 1, initial);
    } else if (kind == MZT_PICKER_FOLDER) {
        SDL_ShowOpenFolderDialog(native_picker_callback, NULL, win, initial, false);
    } else {
        SDL_ShowOpenFileDialog(native_picker_callback, NULL, win,
                               kind == MZT_PICKER_PLAYLIST ? playlists : kind == MZT_PICKER_RADIO_IMPORT ? radio_profile : NULL,
                               kind == MZT_PICKER_PLAYLIST || kind == MZT_PICKER_RADIO_IMPORT ? 1 : 0, initial, false);
    }
    return true;
}

bool mzt_native_picker_open(mzt_ui *ui, SDL_Window *win, int field, mzt_picker_kind kind) {
    if (ui == NULL || win == NULL) return false;
    mzt_picker_target target = {.epoch = ui->picker_epoch, .dialog = ui->dlg.active, .field = field};
    p6_text_input *input = picker_input(ui, &target);
    return input != NULL && picker_open(target, win, kind, p6_text_input_text(input));
}

static mzt_picker_target scan_target(mzt_ui *ui, SDL_Window *win, const mzt_ipc_state *st) {
    return (mzt_picker_target){.epoch = ui->picker_epoch, .scan_window = SDL_GetWindowID(win),
                              .connection_generation = st->connection_generation};
}

bool mzt_native_scan_picker_open(mzt_ui *ui, SDL_Window *win, const mzt_ipc_state *st) {
    if (ui == NULL || win == NULL || st == NULL || st->conn != MZT_CONN_CONNECTED) return false;
    mzt_picker_target target = scan_target(ui, win, st);
    return target.scan_window != 0 && picker_open(target, win, MZT_PICKER_FOLDER, "");
}

static bool scan_root_valid(const char *path) {
    const size_t len = strlen(path);
    if (path[0] != '/' || p6_utf8_validate_single_line(path, len) != P6_OK) return false;
    /* The runtime trims Unicode whitespace from scan roots. Never scan a different path. */
    const char *end = path + len;
    const Uint32 last = SDL_StepBackUTF8(path, &end);
    return last != ' ' && last != 0x85 && last != 0xA0 && last != 0x1680 &&
           !(last >= 0x2000 && last <= 0x200A) && last != 0x2028 && last != 0x2029 &&
           last != 0x202F && last != 0x205F && last != 0x3000;
}

bool mzt_native_picker_apply(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    if (!atomic_load_explicit(&picker.ready, memory_order_acquire)) return false;
    pthread_mutex_lock(&picker.lock);
    if (picker.target.scan_window != 0) {
        const mzt_picker_target target = picker.target;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s", picker.path);
        const bool failed = picker.failed;
        atomic_store_explicit(&picker.ready, false, memory_order_release);
        pthread_mutex_unlock(&picker.lock);

        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        if (win == NULL || SDL_GetWindowID(win) != target.scan_window || ui->picker_epoch != target.epoch)
            return false;
        if (st == NULL || st->conn != MZT_CONN_CONNECTED || st->connection_generation != target.connection_generation)
            mzt_ui_set_notice(ui, "Runtime connection changed. Choose a directory again.");
        else if (failed || !scan_root_valid(path))
            mzt_ui_set_notice(ui, "Could not select a library directory.");
        else if (!mzt_ipc_library_scan_start_root(ipc, path, 0, false))
            mzt_ui_set_notice(ui, "Could not request the library scan.");
        return true;
    }
    p6_text_input *input = picker_input(ui, &picker.target);
    bool handled = input != NULL;
    /* A folder chooser returns an existing parent. Restore needs a new
     * child path, which stays editable until the explicit restore action. */
    if (handled && !picker.failed && picker.target.field == 1 && ui->dlg.active == MZT_DLG_CHECKPOINT_RESTORE) {
        size_t n = strlen(picker.path);
        const char *suffix = n && picker.path[n - 1] == '/' ? "muzaiten-restored" : "/muzaiten-restored";
        if (!n || strlen(suffix) >= sizeof(picker.path) - n) picker.failed = true;
        else memcpy(picker.path + n, suffix, strlen(suffix) + 1);
    }
    if (handled && (picker.failed || !p6_text_input_set_text(input, picker.path))) {
        if (picker.target.field < 0) {
            snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Could not select a path. Enter it here.");
        } else {
            snprintf(ui->dlg.notice, sizeof(ui->dlg.notice), "Could not select a path. Enter it here.");
            ui->dlg.notice_is_error = true;
        }
    }
    atomic_store_explicit(&picker.ready, false, memory_order_release);
    pthread_mutex_unlock(&picker.lock);
    return handled;
}

static bool picker_inject(mzt_picker_target target, const char *path) {
    /* Exercise the callback and main-thread handoff without opening a portal. */
    pthread_mutex_lock(&picker.lock);
    if (picker.event != 0U || picker.in_flight) {
        pthread_mutex_unlock(&picker.lock);
        return false;
    }
    picker.target = target;
    picker.in_flight = true;
    picker.event = SDL_EVENT_USER;
    pthread_mutex_unlock(&picker.lock);

    const char *files[] = {path, NULL};
    native_picker_callback(NULL, files, -1);
    pthread_mutex_lock(&picker.lock);
    picker.event = 0U;
    pthread_mutex_unlock(&picker.lock);
    return true;
}

bool mzt_native_picker_inject(mzt_ui *ui, int field, const char *path) {
    if (ui == NULL || path == NULL) return false;
    return picker_inject((mzt_picker_target){.epoch = ui->picker_epoch, .dialog = ui->dlg.active, .field = field}, path);
}

bool mzt_native_scan_picker_inject(mzt_ui *ui, SDL_Window *win, const mzt_ipc_state *st, const char *path) {
    return picker_inject(scan_target(ui, win, st), path);
}

static void map_main_window_pointer_event(SDL_Event *ev, SDL_WindowID main_win_id,
                                          const ush_geometry_snapshot *snap) {
    if (ev == NULL || snap == NULL || snap->logical_w <= 0 || snap->logical_h <= 0 ||
        !isfinite(snap->viewport_w) || snap->viewport_w <= 0.0f ||
        !isfinite(snap->viewport_h) || snap->viewport_h <= 0.0f) {
        return;
    }
    float rx = snap->viewport_w / (float)snap->logical_w;
    float ry = snap->viewport_h / (float)snap->logical_h;
    if (fabsf(rx - 1.0f) < 1e-6f && fabsf(ry - 1.0f) < 1e-6f) {
        return;
    }
    if ((ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        (main_win_id == 0U || ev->button.windowID == main_win_id)) {
        ev->button.x *= rx;
        ev->button.y *= ry;
    } else if (ev->type == SDL_EVENT_MOUSE_MOTION &&
               (main_win_id == 0U || ev->motion.windowID == main_win_id)) {
        ev->motion.x *= rx;
        ev->motion.y *= ry;
        ev->motion.xrel *= rx;
        ev->motion.yrel *= ry;
    } else if (ev->type == SDL_EVENT_MOUSE_WHEEL &&
               (main_win_id == 0U || ev->wheel.windowID == main_win_id)) {
        ev->wheel.mouse_x *= rx;
        ev->wheel.mouse_y *= ry;
    }
}

typedef struct cli_opts {
    const char *socket_path;
    const char *state_root;
    const char *data_dir;
    const char *state_dir;
    const char *cache_dir;
    const char *config_dir;
    bool dev_state;
    bool attach_runtime;
    bool start_runtime;
    bool no_start_runtime;
    bool startup_probe;
    bool probe_input;
    bool tray;
    bool no_tray;
    const char *offscreen_shot;
    const char *dump_umbf;
    const char *pins_path;
    const char *font_path;
    const char *layout_path;
    mzt_backend_pref backend;
    mzt_preset preset;
    bool has_preset;
    mzt_theme_id theme;
    bool has_theme;
    mzt_view initial_view;
    bool has_view;
    const char *submode;
    const char *search_query;
    const char *open_popover;
    const char *open_dialog;
    int open_menu;
    mzt_sheet initial_sheet;
    int width;
    int height;
    bool has_window_size;
    bool demo_fixture;
    const char *protocol_path;
    bool sheet_demo_state;
    bool inspector;
    bool studio;
    const char *studio_tab;
    bool studio_boxes;
    int open_pin;
    bool smoke_ipc;
    bool smoke_sheets;
    bool smoke_layout;
    bool smoke_scrobblers;
    bool smoke_extension_trust;
    bool smoke_pins;
    bool smoke_studio;
    bool timing;
    bool verbose;
    bool debug_telemetry;
    bool wait_vulkan;
    bool adaptive_glass;
    bool has_glass_mode;
    umber_glass glass_mode;
    int bench_frames;
} cli_opts;

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s [options]\n", prog);
    fputs(
            "  --socket, --runtime-socket <path> AF_UNIX path to Muzaiten runtime IPC socket\n"
            "  --state-root <dir>                Combined Muzaiten profile root (or MUZAITEN_STATE_ROOT)\n"
            "  --data-dir <dir>                  Override Muzaiten data directory\n"
            "  --state-dir <dir>                 Override Muzaiten state directory\n"
            "  --cache-dir <dir>                 Override Muzaiten cache directory\n"
            "  --config-dir <dir>                Override Muzaiten config directory\n"
            "  --dev-state                       Use <cwd>/dev-state profile root\n"
            "  --attach-runtime                  Require a running profile runtime\n"
            "  --start-runtime                   With --attach-runtime start a missing profile runtime\n"
            "  --startup-probe                   Measure interactive startup and exit as JSON\n"
            "  --input                           Exercise pointer input during a startup probe\n"
            "  --tray                            Request a StatusNotifierItem system tray icon\n"
            "  --no-start-runtime                Do not auto-spawn sibling muzaiten-runtime\n"
            "  --no-tray                         Disable StatusNotifierItem system tray icon\n"
            "  --protocol <absolute-path>        Serve local agent requests in a private directory\n"
            "  --demo-fixture                    Run with built-in offline Classic fixture\n"
            "  --backend auto|cpu|vulkan         Presentation backend (default: auto)\n"
            "  --adaptive-glass                  Opt in to adaptive frame-budget glass governor (default: off)\n"
            "  --glass-mode full|reduced|fallback  Override glass quality tier explicitly\n"
            "  --size <WxH>                      Window/render size (default: 1280x800)\n"
            "  --width <px>                      Window/render width (default: 1280)\n"
            "  --height <px>                     Window/render height (default: 800)\n"
            "  --preset classic|queue-focus|compact  Declarative layout preset (default: classic)\n"
            "  --theme system|light|dark         Color theme (default: light, Qt Adwaita Classic)\n"
            "  --layout <path>                   Load/save declarative .layout DSL file\n"
            "  --view library|queue|playlists|search|files|history|extensions|diagnostics\n"
            "                                    Initial workspace view (default: preset view)\n"
            "  --submode <name>                  Initial submode (explorer|panels|freeroam|library|scrobblers|history)\n"
            "  --search-query <text>             Initial search query text\n"
            "  --open-menu <0..9>                Open top menu dropdown by index\n"
            "  --open-popover <name>             Open floating popover (volume|heart|ext|details)\n"
            "  --open-dialog <name>              Open modal dialog by name (playback-profile|stop-after|...)\n", stderr);
    fputs(
            "  --sheet, --open-sheet none|settings|auth  Initial modal sheet (default: none)\n"
            "  --sheet-demo-state                Populate deterministic sheet state for offscreen renders\n"
            "  --font <path>                     Override primary sans TrueType font\n"
            "  --capture, --offscreen-shot, --capture-png <path>\n"
            "                                    Render a frame offscreen, save lossless .jxl or .png, and exit\n"
#if MUZAITEN_UMBER_DEV_TOOLS
            "  --dump-umbf <path.umbf>           Write self-contained Umber UMBF v4 capture and exit\n"
            "  --pins <path.json>                Load/save native node-anchored pin annotations\n"
            "  --open-pin <idx>                  Open pin card at index on startup\n"
            "  --studio                          Start with Umber Studio panel open (F12 toggles)\n"
            "  --studio-tab <element|theme|layout|inspector>  Initial Studio tab\n"
            "  --studio-boxes                    Enable persistent OKLCH gishur layout boxes (Ctrl+B)\n"
            "  --inspector                       Enable integrated Umber Inspector layers via Studio\n"
#endif
            "  --wait-vulkan                     In auto mode, wait for Vulkan handoff before final capture\n"
            "  --smoke-ipc, --smoke-runtime      Verify live IPC v2 attach, views, actions, undo, and capture\n"
#if MUZAITEN_UMBER_SMOKE
            "  --smoke-sheets                    Verify P6b/P6c Settings & Auth sheets, flip, IPC, and wipe\n"
            "  --smoke-scrobblers                Verify History controls with local socket peers\n"
            "  --smoke-extension-trust           Verify signed and unverified labels in the extensions manager\n"
            "  --smoke-layout                    Verify .layout DSL, .skin, hash state, columns, zoom, and menus\n"
#if MUZAITEN_UMBER_DEV_TOOLS
            "  --smoke-pins                      Verify studio_pins UAX #29 wrap, UMBF v4 readback, JSON & resize\n"
            "  --smoke-studio                    Verify libumber_studio contract, tabs, boxes, metrics & live tweaks\n"
#endif
#endif
            "  --timing                          Emit detailed startup and frame timing metrics\n"
            "  --verbose                         Emit structured startup, IPC, playback, and WSI diagnostics to stderr\n"
            "  --debug-telemetry                 Write opt-in JSONL telemetry events under state/telemetry (or MUZAITEN_DEBUG_TELEMETRY=1)\n"
            "  --bench-frames <N>                Run N synthetic sub-pixel scroll frames across views and print BENCH_JSON\n"
            "  --version                         Print build version and exit\n",
            stderr);
}

static bool parse_size_arg(const char *s, int *out_w, int *out_h) {
    if (s == NULL) return false;
    int w = 0, h = 0;
    if (sscanf(s, "%dx%d", &w, &h) == 2 || sscanf(s, "%dX%d", &w, &h) == 2) {
        if (w >= 320 && h >= 240) {
            *out_w = w;
            *out_h = h;
            return true;
        }
    }
    return false;
}

static bool parse_args(int argc, char **argv, cli_opts *o) {
    memset(o, 0, sizeof(*o));
    o->backend = MZT_BACKEND_AUTO;
    o->preset = MZT_PRESET_CLASSIC;
    o->theme = MZT_THEME_LIGHT;
    o->initial_view = MZT_VIEW_LIBRARY;
    o->open_menu = -1;
    o->open_pin = -1;
    o->width = 1280;
    o->height = 800;

    const char *env_verbose = getenv("MUZAITEN_VERBOSE");
    if (env_verbose != NULL &&
        (strcmp(env_verbose, "1") == 0 || strcmp(env_verbose, "true") == 0 ||
         strcmp(env_verbose, "TRUE") == 0 || strcmp(env_verbose, "yes") == 0)) {
        o->verbose = true;
    }
    const char *env_telem = getenv("MUZAITEN_DEBUG_TELEMETRY");
    if (env_telem != NULL &&
        (strcmp(env_telem, "1") == 0 || strcmp(env_telem, "true") == 0 ||
         strcmp(env_telem, "TRUE") == 0 || strcmp(env_telem, "yes") == 0)) {
        o->debug_telemetry = true;
    }

    const struct {
        const char *name;
        const char **value;
    } paths[] = {
        {"--socket", &o->socket_path}, {"--runtime-socket", &o->socket_path},
        {"--state-root", &o->state_root}, {"--data-dir", &o->data_dir},
        {"--state-dir", &o->state_dir}, {"--cache-dir", &o->cache_dir}, {"--config-dir", &o->config_dir},
    };
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        bool path = false;
        for (size_t j = 0; j < SDL_arraysize(paths); ++j) {
            size_t len = strlen(paths[j].name);
            if (strncmp(a, paths[j].name, len) || (a[len] && a[len] != '=')) continue;
            const char *value = a[len] ? a + len + 1 : (++i < argc ? argv[i] : NULL);
            if (!value || !*value) {
                fprintf(stderr, "%s requires a path\n", paths[j].name);
                return false;
            }
            *paths[j].value = value;
            path = true;
            break;
        }
        if (path) continue;
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            print_usage(argv[0]);
            exit(0);
        } else if (strcmp(a, "--version") == 0) {
            printf("muzaiten-umber %s\n", MUZAITEN_VERSION);
            exit(0);
        } else if (strcmp(a, "--dev-state") == 0) {
            o->dev_state = true;
        } else if (strcmp(a, "--attach-runtime") == 0) {
            o->attach_runtime = true;
        } else if (strcmp(a, "--start-runtime") == 0) {
            o->start_runtime = true;
        } else if (strcmp(a, "--startup-probe") == 0) {
            o->startup_probe = true;
        } else if (strcmp(a, "--input") == 0) {
            o->probe_input = true;
        } else if (strcmp(a, "--tray") == 0) {
            o->tray = true;
        } else if (strcmp(a, "--no-start-runtime") == 0) {
            o->no_start_runtime = true;
        } else if (strcmp(a, "--protocol") == 0) {
            if (o->protocol_path || i + 1 >= argc || argv[i + 1][0] != '/') {
                fprintf(stderr, "--protocol requires one absolute socket path\n");
                return false;
            }
            o->protocol_path = argv[++i];
        } else if (strcmp(a, "--no-tray") == 0) {
            o->no_tray = true;
        } else if ((strcmp(a, "--capture") == 0 || strcmp(a, "--offscreen-shot") == 0 ||
                    strcmp(a, "--capture-png") == 0) && i + 1 < argc) {
            o->offscreen_shot = argv[++i];
        } else if (strcmp(a, "--dump-umbf") == 0 && i + 1 < argc) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->dump_umbf = argv[++i];
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--pins") == 0 && i + 1 < argc) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->pins_path = argv[++i];
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--open-pin") == 0 && i + 1 < argc) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->open_pin = atoi(argv[++i]);
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--studio") == 0) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->studio = true;
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--studio-tab") == 0 && i + 1 < argc) {
#if MUZAITEN_UMBER_DEV_TOOLS
            const char *tab = argv[++i];
            if (strcmp(tab, "element") != 0 && strcmp(tab, "theme") != 0 &&
                strcmp(tab, "layout") != 0 && strcmp(tab, "inspector") != 0) {
                fprintf(stderr, "Unknown --studio-tab: %s (expected element|theme|layout|inspector)\n", tab);
                return false;
            }
            o->studio_tab = tab;
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--studio-boxes") == 0) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->studio_boxes = true;
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--font") == 0 && i + 1 < argc) {
            o->font_path = argv[++i];
        } else if (strcmp(a, "--layout") == 0 && i + 1 < argc) {
            o->layout_path = argv[++i];
        } else if (strcmp(a, "--preset") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (!mzt_preset_from_name(p, &o->preset)) {
                fprintf(stderr, "Unknown --preset: %s (expected classic|queue-focus|compact)\n", p);
                return false;
            }
            o->has_preset = true;
        } else if (strcmp(a, "--theme") == 0 && i + 1 < argc) {
            const char *t = argv[++i];
            if (!mzt_theme_from_name(t, &o->theme)) {
                fprintf(stderr, "Unknown --theme: %s (expected system|light|dark)\n", t);
                return false;
            }
            o->has_theme = true;
        } else if (strcmp(a, "--backend") == 0 && i + 1 < argc) {
            const char *b = argv[++i];
            if (strcmp(b, "auto") == 0) o->backend = MZT_BACKEND_AUTO;
            else if (strcmp(b, "cpu") == 0) o->backend = MZT_BACKEND_CPU;
            else if (strcmp(b, "vulkan") == 0) o->backend = MZT_BACKEND_VULKAN;
            else {
                fprintf(stderr, "Unknown --backend: %s (expected auto|cpu|vulkan)\n", b);
                return false;
            }
        } else if (strcmp(a, "--adaptive-glass") == 0) {
            o->adaptive_glass = true;
        } else if (strcmp(a, "--glass-mode") == 0 && i + 1 < argc) {
            const char *gm = argv[++i];
            if (strcmp(gm, "full") == 0) o->glass_mode = UMBER_GLASS_FULL;
            else if (strcmp(gm, "reduced") == 0) o->glass_mode = UMBER_GLASS_REDUCED;
            else if (strcmp(gm, "fallback") == 0) o->glass_mode = UMBER_GLASS_FALLBACK;
            else {
                fprintf(stderr, "Unknown --glass-mode: %s (expected full|reduced|fallback)\n", gm);
                return false;
            }
            o->has_glass_mode = true;
        } else if (strcmp(a, "--view") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (!mzt_view_from_name(v, &o->initial_view)) {
                fprintf(stderr, "Unknown --view: %s\n", v);
                return false;
            }
            o->has_view = true;
        } else if (strcmp(a, "--submode") == 0 && i + 1 < argc) {
            o->submode = argv[++i];
        } else if (strcmp(a, "--search-query") == 0 && i + 1 < argc) {
            o->search_query = argv[++i];
        } else if (strcmp(a, "--open-menu") == 0 && i + 1 < argc) {
            o->open_menu = atoi(argv[++i]);
        } else if (strcmp(a, "--open-popover") == 0 && i + 1 < argc) {
            o->open_popover = argv[++i];
        } else if (strcmp(a, "--open-dialog") == 0 && i + 1 < argc) {
            const char *dn = argv[++i];
            if (!mzt_ui_is_valid_dialog_name(dn)) {
                fprintf(stderr, "Unknown --open-dialog: %s\n", dn);
                return false;
            }
            o->open_dialog = dn;
        } else if ((strcmp(a, "--sheet") == 0 || strcmp(a, "--open-sheet") == 0) && i + 1 < argc) {
            const char *sh = argv[++i];
            if (strcmp(sh, "none") == 0) o->initial_sheet = MZT_SHEET_NONE;
            else if (strcmp(sh, "settings") == 0) o->initial_sheet = MZT_SHEET_SETTINGS;
            else if (strcmp(sh, "auth") == 0) o->initial_sheet = MZT_SHEET_AUTH;
            else {
                fprintf(stderr, "Unknown --sheet: %s (expected none|settings|auth)\n", sh);
                return false;
            }
        } else if (strcmp(a, "--sheet-demo-state") == 0) {
            o->sheet_demo_state = true;
        } else if (strcmp(a, "--inspector") == 0) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->inspector = true;
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--size") == 0 && i + 1 < argc) {
            o->has_window_size = true;
            const char *sz = argv[++i];
            if (!parse_size_arg(sz, &o->width, &o->height)) {
                fprintf(stderr, "Invalid --size: %s (expected WxH, e.g. 1280x800)\n", sz);
                return false;
            }
        } else if (strcmp(a, "--width") == 0 && i + 1 < argc) {
            o->has_window_size = true;
            o->width = atoi(argv[++i]);
        } else if (strcmp(a, "--height") == 0 && i + 1 < argc) {
            o->has_window_size = true;
            o->height = atoi(argv[++i]);
        } else if (strcmp(a, "--demo-fixture") == 0) {
            o->demo_fixture = true;
        } else if (strcmp(a, "--smoke-ipc") == 0 || strcmp(a, "--smoke-runtime") == 0) {
            o->smoke_ipc = true;
        } else if (strcmp(a, "--smoke-sheets") == 0) {
            o->smoke_sheets = true;
        } else if (strcmp(a, "--smoke-scrobblers") == 0) {
            o->smoke_scrobblers = true;
            o->demo_fixture = true;
        } else if (strcmp(a, "--smoke-extension-trust") == 0) {
            o->smoke_extension_trust = true;
            o->demo_fixture = true;
        } else if (strcmp(a, "--smoke-layout") == 0) {
            o->smoke_layout = true;
        } else if (strcmp(a, "--smoke-pins") == 0) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->smoke_pins = true;
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--smoke-studio") == 0) {
#if MUZAITEN_UMBER_DEV_TOOLS
            o->smoke_studio = true;
#else
            fprintf(stderr, "%s requires a build with -DMUZAITEN_UMBER_DEV_TOOLS=ON\n", a);
            return false;
#endif
        } else if (strcmp(a, "--timing") == 0) {
            o->timing = true;
        } else if (strcmp(a, "--verbose") == 0) {
            o->verbose = true;
        } else if (strcmp(a, "--debug-telemetry") == 0) {
            o->debug_telemetry = true;
        } else if (strcmp(a, "--wait-vulkan") == 0) {
            o->wait_vulkan = true;
        } else if (strcmp(a, "--bench-frames") == 0 && i + 1 < argc) {
            o->bench_frames = atoi(argv[++i]);
            if (o->bench_frames < 1) {
                fprintf(stderr, "Invalid --bench-frames value (expected >= 1)\n");
                return false;
            }
        } else {
            fprintf(stderr, "Unknown argument: %s\n", a);
            print_usage(argv[0]);
            return false;
        }
    }
    if (o->start_runtime && (!o->attach_runtime || o->no_start_runtime)) {
        fprintf(stderr, "--start-runtime requires --attach-runtime and conflicts with --no-start-runtime\n");
        return false;
    }
    if (o->probe_input && !o->startup_probe) {
        fprintf(stderr, "--input requires --startup-probe\n");
        return false;
    }
    if (o->startup_probe) o->timing = false;
    if (o->width < 320) o->width = 320;
    if (o->height < 240) o->height = 240;
    return true;
}

static bool meaningful_frame(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (st->conn == MZT_CONN_DEMO) return true;
    if (!mzt_ipc_handshake_ready(st)) return false;
    /* Empty pages count. A placeholder or a failed request cannot satisfy Library readiness. */
    return mzt_ui_get_view(ui) != MZT_VIEW_LIBRARY || st->lib_tracks_received;
}

static void print_timings(const mzt_renderer *r, mzt_backend_pref pref) {
    const mzt_render_timings *t = mzt_renderer_timings(r);
    if (t == NULL) return;
    const char *pref_name = (pref == MZT_BACKEND_AUTO) ? "auto" : (pref == MZT_BACKEND_CPU ? "cpu" : "vulkan");
    double sdl_ms = t->sdl_ready_ms > 0.0 ? (t->sdl_ready_ms - t->exec_start_ms) : 0.0;
    double rnd_ms = t->renderer_ready_ms > 0.0 ? (t->renderer_ready_ms - t->exec_start_ms) : 0.0;
    double ff_ms = t->first_frame_ms > 0.0 ? (t->first_frame_ms - t->exec_start_ms) : 0.0;
    double ipc_ms = t->ipc_ready_ms > 0.0 ? (t->ipc_ready_ms - t->exec_start_ms) : 0.0;
    double fmf_exec_ms = t->first_meaningful_frame_ms > 0.0 ? (t->first_meaningful_frame_ms - t->exec_start_ms) : 0.0;
    double ipc_to_fmf_ms = (t->first_meaningful_frame_ms > 0.0 && t->ipc_ready_ms > 0.0)
        ? (t->first_meaningful_frame_ms - t->ipc_ready_ms)
        : 0.0;
    double vk_ready = t->vk_ready_ms > 0.0 ? (t->vk_ready_ms - t->exec_start_ms) : -1.0;
    double vk_handoff = t->vk_handoff_ms > 0.0 ? (t->vk_handoff_ms - t->exec_start_ms) : -1.0;

    printf("TIMING_JSON {\"backend_pref\":\"%s\",\"active_badge\":\"%s\",\"vulkan_active\":%s,"
           "\"wsi_direct\":%s,\"wsi_vsync\":%s,"
           "\"exec_to_sdl_ms\":%.3f,\"exec_to_renderer_ms\":%.3f,"
           "\"exec_to_first_frame_ms\":%.3f,\"exec_to_ipc_ready_ms\":%.3f,"
           "\"ipc_ready_to_first_meaningful_frame_ms\":%.3f,\"exec_to_first_meaningful_frame_ms\":%.3f,"
           "\"vk_ready_ms\":%.3f,\"vk_handoff_ms\":%.3f,\"last_draw_ms\":%.3f,"
           "\"frames_presented\":%llu,\"cpu_frames\":%llu,\"vk_frames\":%llu}\n",
           pref_name,
           mzt_renderer_badge(r),
           mzt_renderer_is_vulkan_active(r) ? "true" : "false",
           mzt_renderer_is_wsi_active(r) ? "true" : "false",
           mzt_renderer_is_wsi_vsync(r) ? "true" : "false",
           sdl_ms, rnd_ms, ff_ms, ipc_ms, ipc_to_fmf_ms, fmf_exec_ms,
           vk_ready, vk_handoff, t->last_draw_ms,
           (unsigned long long)t->frames_presented,
           (unsigned long long)t->cpu_frames,
           (unsigned long long)t->vk_frames);
    fflush(stdout);
}

static int cmp_double_asc(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

static double percentile_sorted(const double *sorted, int n, double pct) {
    if (sorted == NULL || n <= 0) return 0.0;
    if (n == 1) return sorted[0];
    double rank = (pct / 100.0) * (double)(n - 1);
    int lo = (int)floor(rank);
    int hi = (int)ceil(rank);
    if (lo < 0) lo = 0;
    if (hi >= n) hi = n - 1;
    double frac = rank - (double)lo;
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

typedef struct bench_view_stats {
    const char *name;
    mzt_view view;
    double build_p50_ms;
    double build_p95_ms;
    double draw_p50_ms;
    double draw_p95_ms;
    double total_p50_ms;
    double total_p95_ms;
    double total_p99_ms;
} bench_view_stats;

static bool run_bench_frames(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, const cli_opts *opts) {
    if (ui == NULL || ipc == NULL || rnd == NULL || opts == NULL || opts->bench_frames < 1) {
        return false;
    }
    if (opts->backend == MZT_BACKEND_AUTO && !mzt_renderer_is_vulkan_active(rnd)) {
        mzt_renderer_start_async_vulkan(rnd);
        (void)mzt_renderer_wait_handoff(rnd, 5000);
    }

    mzt_ipc_load_bench_fixture(ipc);
    mzt_renderer_mark_ipc_ready(rnd);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);

    mzt_ui_apply_preset(ui, opts->has_preset ? opts->preset : MZT_PRESET_CLASSIC, false);
    if (opts->has_theme) {
        mzt_ui_set_theme(ui, opts->theme);
    }

    bench_view_stats views[5] = {
        {.name = "library",    .view = MZT_VIEW_LIBRARY},
        {.name = "queue",      .view = MZT_VIEW_QUEUE},
        {.name = "playlists",  .view = MZT_VIEW_PLAYLISTS},
        {.name = "search",     .view = MZT_VIEW_SEARCH},
        {.name = "extensions", .view = MZT_VIEW_EXTENSIONS},
    };

    int n = opts->bench_frames;
    double *build_ms = (double *)calloc((size_t)n, sizeof(double));
    double *draw_ms = (double *)calloc((size_t)n, sizeof(double));
    double *total_ms = (double *)calloc((size_t)n, sizeof(double));
    if (build_ms == NULL || draw_ms == NULL || total_ms == NULL) {
        free(total_ms);
        free(draw_ms);
        free(build_ms);
        fprintf(stderr, "bench-frames: out of memory\n");
        return false;
    }

    bool ok = true;
    umber_frame uf = {0};
    for (int vi = 0; vi < 5 && ok; ++vi) {
        mzt_ui_set_view(ui, views[vi].view);
        mzt_ui_set_search_query(ui, views[vi].view == MZT_VIEW_SEARCH ? "Movement" : "");
        mzt_ui_bench_set_scroll(ui, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);

        /* Warm up text/layout/pipeline caches before sampling steady-state sub-pixel scroll frames. */
        for (int w = 0; w < 4; ++w) {
            double ws = (double)w * 1.25;
            mzt_ui_bench_set_scroll(ui, ws, ws * 0.5, ws, ws * 0.5, ws * 0.5, ws);
            if (!mzt_ui_build_frame(ui, opts->width, opts->height, st, rnd, &uf) ||
                !mzt_renderer_draw(rnd, &uf, false, true)) {
                mzt_ui_post_draw_scrub(ui);
                fprintf(stderr, "bench-frames: warmup failed on view '%s'\n", views[vi].name);
                ok = false;
                break;
            }
            mzt_ui_post_draw_scrub(ui);
        }
        mzt_renderer_finish(rnd);
        if (!ok) break;

        for (int f = 0; f < n; ++f) {
            double s = (double)(f + 1) * 3.75;
            mzt_ui_bench_set_scroll(ui, s, s * 0.65, s * 1.35, s * 0.50, s * 0.45, s * 1.85);
            double t0 = mzt_now_ms();
            if (!mzt_ui_build_frame(ui, opts->width, opts->height, st, rnd, &uf)) {
                mzt_ui_post_draw_scrub(ui);
                fprintf(stderr, "bench-frames: build failed on view '%s' frame %d\n", views[vi].name, f);
                ok = false;
                break;
            }
            double t1 = mzt_now_ms();
            if (!mzt_renderer_draw(rnd, &uf, false, true)) {
                mzt_ui_post_draw_scrub(ui);
                fprintf(stderr, "bench-frames: draw failed on view '%s' frame %d\n", views[vi].name, f);
                ok = false;
                break;
            }
            double t2 = mzt_now_ms();
            mzt_ui_post_draw_scrub(ui);

            build_ms[f] = t1 - t0;
            draw_ms[f] = t2 - t1;
            total_ms[f] = t2 - t0;
        }
        mzt_renderer_finish(rnd);
        if (!ok) break;

        qsort(build_ms, (size_t)n, sizeof(double), cmp_double_asc);
        qsort(draw_ms, (size_t)n, sizeof(double), cmp_double_asc);
        qsort(total_ms, (size_t)n, sizeof(double), cmp_double_asc);

        views[vi].build_p50_ms = percentile_sorted(build_ms, n, 50.0);
        views[vi].build_p95_ms = percentile_sorted(build_ms, n, 95.0);
        views[vi].draw_p50_ms = percentile_sorted(draw_ms, n, 50.0);
        views[vi].draw_p95_ms = percentile_sorted(draw_ms, n, 95.0);
        views[vi].total_p50_ms = percentile_sorted(total_ms, n, 50.0);
        views[vi].total_p95_ms = percentile_sorted(total_ms, n, 95.0);
        views[vi].total_p99_ms = percentile_sorted(total_ms, n, 99.0);
    }

    free(total_ms);
    free(draw_ms);
    free(build_ms);
    if (!ok) return false;

    const char *backend_str = mzt_renderer_is_vulkan_active(rnd) ? "vulkan" : "cpu";
    printf("BENCH_JSON {\"backend\":\"%s\",\"frames\":%d,\"width\":%d,\"height\":%d,\"views\":{",
           backend_str, n, opts->width, opts->height);
    for (int vi = 0; vi < 5; ++vi) {
        if (vi > 0) putchar(',');
        printf("\"%s\":{\"build_p50_ms\":%.3f,\"build_p95_ms\":%.3f,"
               "\"draw_p50_ms\":%.3f,\"draw_p95_ms\":%.3f,"
               "\"total_p50_ms\":%.3f,\"total_p95_ms\":%.3f,\"total_p99_ms\":%.3f}",
               views[vi].name,
               views[vi].build_p50_ms, views[vi].build_p95_ms,
               views[vi].draw_p50_ms, views[vi].draw_p95_ms,
               views[vi].total_p50_ms, views[vi].total_p95_ms, views[vi].total_p99_ms);
    }
    printf("}}\n");
    ush_geometry_snapshot g = mzt_renderer_geometry(rnd);
    ush_host_stats hst;
    memset(&hst, 0, sizeof(hst));
    (void)mzt_renderer_host_stats(rnd, &hst);
    printf("WSI_INFO interactive_direct_wsi=enabled_for_auto_and_vulkan frames_in_flight=2 "
           "default_present_mode=fifo_tear_free bench_mode=offscreen_no_readback active_backend=%s "
           "text_scale=%.4f governor=%s present_wait_calls=%llu present_wait_timeouts=%llu "
           "stale_frame_drops=%llu\n",
           backend_str,
           (double)g.text_scale,
           mzt_renderer_governor_enabled(rnd) ? "on" : "off",
           (unsigned long long)hst.present_wait_calls,
           (unsigned long long)hst.present_wait_timeouts,
           (unsigned long long)hst.stale_frame_drops);
    fflush(stdout);
    return true;
}

static void print_startup_verbose(const mzt_renderer *rnd, const mzt_ipc *ipc,
                                  const cli_opts *opts, const char *socket_label) {
    if (!opts->verbose || rnd == NULL) return;
    char ts[24];
    mzt_format_wall_ts(ts);
    ush_geometry_snapshot g = mzt_renderer_geometry(rnd);
    umber_text_optics opt = mzt_renderer_text_optics(rnd);
    const char *pref = (opts->backend == MZT_BACKEND_AUTO) ? "auto"
                     : (opts->backend == MZT_BACKEND_CPU ? "cpu" : "vulkan");
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    const char *sock = (socket_label != NULL && socket_label[0] != '\0')
        ? socket_label
        : (st != NULL && st->socket_path[0] != '\0' ? st->socket_path : "demo-fixture");
    fprintf(stderr,
            "[%s] startup: pref=%s backend=%s wsi=%s present_mode=%s logical=%dx%d physical=%dx%d "
            "scale=%.3fx%.3f text_scale=%.4f viewport=%.1fx%.1f governor=%s "
            "faces=%d optics=(gamma=%.2f,contrast=%.2f) socket=%s\n",
            ts,
            pref,
            mzt_renderer_badge(rnd),
            mzt_renderer_is_wsi_active(rnd) ? "direct" : "offscreen",
            mzt_renderer_present_mode_name(rnd),
            g.logical_w, g.logical_h, g.pixel_w, g.pixel_h,
            (double)g.scale_x, (double)g.scale_y,
            (double)g.text_scale, (double)g.viewport_w, (double)g.viewport_h,
            mzt_renderer_governor_enabled(rnd) ? "on" : "off",
            mzt_renderer_face_count(rnd),
            (double)opt.gamma, (double)opt.contrast,
            sock);
    fflush(stderr);
}

static bool run_smoke_ipc(mzt_ipc *ipc, mzt_renderer *rnd, mzt_ui *ui, const cli_opts *opts) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st->conn != MZT_CONN_CONNECTED) {
        fprintf(stderr, "smoke-ipc: not connected to live Muzaiten IPC (%s)\n", st->last_error);
        return false;
    }
    if (!st->hello_done || !st->subscribed || !st->initial_status_done || !st->initial_queue_done) {
        fprintf(stderr, "smoke-ipc: handshake incomplete (hello=%d sub=%d status=%d queue=%d)\n",
                st->hello_done, st->subscribed, st->initial_status_done, st->initial_queue_done);
        return false;
    }
    if (st->protocol_version < 2) {
        fprintf(stderr, "smoke-ipc: expected protocol_version >= 2, got %d\n", st->protocol_version);
        return false;
    }

    /* Exercise live IPC v2 read endpoints across all views. */
    if (!mzt_ipc_fetch_library_artists(ipc, "album_artist", "", "name", "asc", 0, 100) ||
        !mzt_ipc_fetch_library_albums(ipc, "album_artist", "", "", "year", "desc", 0, 100) ||
        !mzt_ipc_fetch_library_tracks(ipc, "album_artist", "", "", "", "album_track", "asc", 0, 200) ||
        !mzt_ipc_fetch_playlists(ipc) ||
        !mzt_ipc_fetch_files_roots(ipc) ||
        !mzt_ipc_fetch_files_list(ipc, "library", "", 0, 100) ||
        !mzt_ipc_fetch_history(ipc, 0, 50, "", NULL, 0U) ||
        !mzt_ipc_fetch_history_stats(ipc) ||
        !mzt_ipc_fetch_scrobblers(ipc) ||
        !mzt_ipc_radio_status(ipc) ||
        !mzt_ipc_fetch_extensions_list(ipc) ||
        !mzt_ipc_drain(ipc, 15000)) {
        fprintf(stderr, "smoke-ipc: v2 domain queries failed (%s)\n", st->last_error);
        return false;
    }
    if (!st->lib_artists_loaded || !st->lib_albums_loaded || !st->lib_tracks_loaded ||
        !st->playlists_loaded || !st->snapshots_loaded ||
        !st->files_roots_loaded || !st->files_loaded ||
        !st->history_loaded || !st->scrobblers_loaded || !st->extensions_loaded) {
        fprintf(stderr,
                "smoke-ipc: v2 loaders incomplete: art=%d alb=%d trk=%d pl=%d snap=%d "
                "froot=%d flist=%d hist=%d scrob=%d ext=%d err='%s'\n",
                st->lib_artists_loaded, st->lib_albums_loaded, st->lib_tracks_loaded,
                st->playlists_loaded, st->snapshots_loaded,
                st->files_roots_loaded, st->files_loaded,
                st->history_loaded, st->scrobblers_loaded, st->extensions_loaded,
                st->last_error);
        return false;
    }

    /* Live search-query (with spans & timing_us) when library has tracks. */
    if (st->lib_track_count > 0U && st->lib_tracks[0].title[0] != '\0') {
        char qword[256];
        snprintf(qword, sizeof(qword), "%s", st->lib_tracks[0].title);
        char *sp = strchr(qword, ' ');
        if (sp != NULL && sp > qword) *sp = '\0';
        if (!mzt_ipc_search_v2(ipc, qword, false, 0, 50) || !mzt_ipc_drain(ipc, 15000)) {
            fprintf(stderr, "smoke-ipc: search-query failed (%s)\n", st->last_error);
            return false;
        }
        if (st->search_hit_count == 0U) {
            fprintf(stderr, "smoke-ipc: search-query(%s) returned 0 hits (indexed=%d)\n",
                    qword, st->search_indexed_tracks);
            return false;
        }
    }

    /* Live artwork-resolve for first album or current track. */
    bool art_resolved_hit = false;
    if (st->lib_album_count > 0U &&
        (st->lib_albums[0].representative_dir[0] != '\0' || st->lib_albums[0].representative_path[0] != '\0')) {
        const char *rk = st->lib_albums[0].artwork_token[0] ? st->lib_albums[0].artwork_token
                       : (st->lib_albums[0].representative_dir[0]
                          ? st->lib_albums[0].representative_dir
                          : st->lib_albums[0].representative_path);
        (void)mzt_ipc_artwork_resolve_local(ipc, rk, st->lib_albums[0].representative_dir,
                                            st->lib_albums[0].representative_path, 256);
        (void)mzt_ipc_drain(ipc, 3000);
        art_resolved_hit = (mzt_ipc_artwork_lookup(st, rk, NULL, NULL) != NULL);
    } else if (st->current_path[0] != '\0') {
        (void)mzt_ipc_artwork_resolve_current(ipc, 256);
        (void)mzt_ipc_drain(ipc, 3000);
        art_resolved_hit = (st->current_artwork_path[0] != '\0');
    }

    /* Frame 0: immediate meaningful render on active startup backend */
    umber_frame uf = {0};
    if (!mzt_ui_build_frame(ui, opts->width, opts->height, st, rnd, &uf) ||
        !mzt_renderer_draw(rnd, &uf, opts->offscreen_shot != NULL, true)) {
        mzt_ui_post_draw_scrub(ui);
        fprintf(stderr, "smoke-ipc: initial frame draw failed\n");
        return false;
    }
    mzt_ui_post_draw_scrub(ui);

    /* Kick off async Vulkan in auto mode so GPU init overlaps with IPC round-trip checks */
    if (opts->backend == MZT_BACKEND_AUTO) {
        mzt_renderer_start_async_vulkan(rnd);
    }

    /* 1. Play/Pause round-trip (first playback in a fresh cache dir may build GStreamer's registry) */
    uint64_t wm_before = st->effect_watermark;
    bool playing_before = st->is_playing;
    bool pp_sent = mzt_ipc_play_pause(ipc);
    bool pp_drained = pp_sent && mzt_ipc_drain(ipc, 10000);
    if (!pp_sent || !pp_drained) {
        fprintf(stderr,
                "smoke-ipc: play-pause failed (sent=%d drained=%d conn=%d replies=%llu events=%llu last_event='%s' err='%s')\n",
                pp_sent ? 1 : 0, pp_drained ? 1 : 0, (int)st->conn,
                (unsigned long long)st->replies_received, (unsigned long long)st->events_received,
                st->last_event, st->last_error);
        return false;
    }
    if (st->queue_total > 0 && st->effect_watermark <= wm_before) {
        fprintf(stderr, "smoke-ipc: play-pause did not advance effect_watermark (%llu -> %llu)\n",
                (unsigned long long)wm_before, (unsigned long long)st->effect_watermark);
        return false;
    }

    /* 2. Queue-jump by occurrence_id */
    int target_row = st->queue_count >= 2U ? 1 : 0;
    if (st->queue_count > 0U) {
        const mzt_track *tr = &st->queue_items[target_row];
        if (tr->occurrence_id[0] == '\0') {
            fprintf(stderr, "smoke-ipc: queue item %d missing occurrence_id\n", target_row);
            return false;
        }
        char target_occ[128];
        snprintf(target_occ, sizeof(target_occ), "%s", tr->occurrence_id);
        if (!mzt_ipc_queue_jump(ipc, target_occ, tr->index) || !mzt_ipc_drain(ipc, 3000)) {
            fprintf(stderr, "smoke-ipc: queue-jump by occurrence failed (%s)\n", st->last_error);
            return false;
        }
        if (st->last_error[0] != '\0') {
            fprintf(stderr, "smoke-ipc: queue-jump rejected: %s\n", st->last_error);
            return false;
        }
        if (st->current_occurrence_id[0] != '\0' && strcmp(st->current_occurrence_id, target_occ) != 0) {
            fprintf(stderr, "smoke-ipc: queue-jump occurrence mismatch (%s vs %s)\n",
                    st->current_occurrence_id, target_occ);
            return false;
        }
    }

    /* 3. Volume round-trip */
    if (!mzt_ipc_volume(ipc, 64.0) || !mzt_ipc_drain(ipc, 3000)) {
        fprintf(stderr, "smoke-ipc: volume failed (%s)\n", st->last_error);
        return false;
    }
    if (fabs(st->volume_percent - 64.0) > 2.0) {
        fprintf(stderr, "smoke-ipc: volume expected ~64%%, got %.1f%%\n", st->volume_percent);
        return false;
    }

    /* 4. Actor-scoped queue-append + queue-undo round-trip */
    if (st->queue_count > 0U && st->queue_items[0].path[0] != '\0') {
        int count_before = st->queue_total;
        char sample_path[512];
        snprintf(sample_path, sizeof(sample_path), "%s", st->queue_items[0].path);
        if (!mzt_ipc_queue_append_path(ipc, sample_path) || !mzt_ipc_drain(ipc, 3000)) {
            fprintf(stderr, "smoke-ipc: queue-append failed (%s)\n", st->last_error);
            return false;
        }
        mzt_ipc_fetch_queue(ipc, 0, 64, false);
        mzt_ipc_drain(ipc, 3000);
        int count_after_append = st->queue_total;
        if (count_after_append != count_before + 1) {
            fprintf(stderr, "smoke-ipc: queue-append count mismatch (%d -> %d)\n",
                    count_before, count_after_append);
            return false;
        }
        if (!mzt_ipc_queue_undo(ipc) || !mzt_ipc_drain(ipc, 3000)) {
            fprintf(stderr, "smoke-ipc: queue-undo failed (%s)\n", st->last_error);
            return false;
        }
        mzt_ipc_fetch_queue(ipc, 0, 64, false);
        mzt_ipc_drain(ipc, 3000);
        if (st->queue_total != count_before) {
            fprintf(stderr, "smoke-ipc: queue-undo did not restore count (%d vs %d)\n",
                    st->queue_total, count_before);
            return false;
        }
    }

    /* 5. Diagnostics refresh */
    if (!mzt_ipc_fetch_diagnostics(ipc) || !mzt_ipc_drain(ipc, 3000)) {
        fprintf(stderr, "smoke-ipc: diagnostic-status failed (%s)\n", st->last_error);
        return false;
    }
    if (st->diag_connected_clients < 1) {
        fprintf(stderr, "smoke-ipc: expected >=1 connected client in diagnostics\n");
        return false;
    }

    /* 5b. Failed IPC reply error toast persistence across subsequent ok:true reply */
    uint64_t notice_seq_before = st->notice_seq;
    if (!mzt_ipc_play_file(ipc, "/nonexistent-muzaiten-smoke-probe.wav") || !mzt_ipc_drain(ipc, 3000)) {
        fprintf(stderr, "smoke-ipc: error-probe play-file transport failed\n");
        return false;
    }
    if (st->notice_seq <= notice_seq_before || !st->notice_is_error || st->notice_text[0] == '\0') {
        fprintf(stderr, "smoke-ipc: failed IPC reply did not push persistent error notice\n");
        return false;
    }
    uint64_t notice_seq_after_err = st->notice_seq;
    char saved_err_notice[256];
    snprintf(saved_err_notice, sizeof(saved_err_notice), "%s", st->notice_text);
    if (!mzt_ipc_fetch_status(ipc) || !mzt_ipc_drain(ipc, 3000)) {
        fprintf(stderr, "smoke-ipc: post-error status refresh failed\n");
        return false;
    }
    if (st->notice_seq != notice_seq_after_err || !st->notice_is_error ||
        strcmp(st->notice_text, saved_err_notice) != 0) {
        fprintf(stderr, "smoke-ipc: subsequent ok:true reply wiped persistent error notice\n");
        return false;
    }

    /* 6. Complete async Vulkan handoff if running in auto mode, then capture final live frame */
    if (opts->backend == MZT_BACKEND_AUTO) {
        (void)mzt_renderer_wait_handoff(rnd, 5000);
    }

    if (!mzt_ui_build_frame(ui, opts->width, opts->height, st, rnd, &uf) ||
        !mzt_renderer_draw(rnd, &uf, opts->offscreen_shot != NULL, true)) {
        mzt_ui_post_draw_scrub(ui);
        fprintf(stderr, "smoke-ipc: post-action render failed\n");
        return false;
    }
    mzt_ui_post_draw_scrub(ui);

    if (opts->offscreen_shot != NULL) {
        char why[256] = "";
        if (!mzt_renderer_save_image(rnd, opts->offscreen_shot, why, sizeof(why))) {
            fprintf(stderr, "smoke-ipc: save image failed: %s\n", why);
            return false;
        }
    }

    printf("SMOKE_IPC_OK proto=%d lib_artists=%zu lib_albums=%zu lib_tracks=%zu "
           "search_hits=%zu art_hit=%d playlists=%zu snapshots=%zu history=%zu extensions=%zu "
           "queue_total=%d current_index=%d playing_before=%d playing_after=%d "
           "volume=%.0f clients=%d watermark=%llu queue_rev=%llu vulkan_active=%d\n",
           st->protocol_version, st->lib_artist_count, st->lib_album_count, st->lib_track_count,
           st->search_hit_count, art_resolved_hit ? 1 : 0, st->playlist_count, st->snapshot_count,
           st->history_count, st->extension_count,
           st->queue_total, st->current_index, playing_before ? 1 : 0, st->is_playing ? 1 : 0,
           st->volume_percent, st->diag_connected_clients,
           (unsigned long long)st->effect_watermark, (unsigned long long)st->queue_revision,
           mzt_renderer_is_vulkan_active(rnd) ? 1 : 0);
    fflush(stdout);
    return true;
}

static int clamp_window_dimension(int value, int min, int max) {
    if (value < min) return min;
    return value > max ? max : value;
}

static bool headless_video_driver(const char *driver) {
    return driver != NULL && (strcmp(driver, "dummy") == 0 || strcmp(driver, "offscreen") == 0);
}

static bool window_has_global_position(void) {
    const char *driver = SDL_GetCurrentVideoDriver();
    return driver != NULL && strcmp(driver, "wayland") != 0 && !headless_video_driver(driver);
}

static void apply_window_mode(SDL_Window *window, const mzt_window_state *state) {
    if (window == NULL) return;
    if (state->has_pos && window_has_global_position()) {
        SDL_Point point = {state->x, state->y};
        SDL_Rect bounds;
        SDL_DisplayID display = SDL_GetDisplayForPoint(&point);
        if (display != 0U && SDL_GetDisplayBounds(display, &bounds) && SDL_PointInRect(&point, &bounds)) {
            if (SDL_GetDisplayUsableBounds(display, &bounds)) {
                int max_x = bounds.x + SDL_max(0, bounds.w - state->w);
                int max_y = bounds.y + SDL_max(0, bounds.h - state->h);
                point.x = clamp_window_dimension(point.x, bounds.x, max_x);
                point.y = clamp_window_dimension(point.y, bounds.y, max_y);
            }
            (void)SDL_SetWindowPosition(window, point.x, point.y);
        }
    }
    if (state->maximized) (void)SDL_MaximizeWindow(window);
    if (state->fullscreen) (void)SDL_SetWindowFullscreen(window, true);
}

static void capture_window_state(SDL_Window *window, mzt_window_state *state) {
    if (window == NULL) return;
    SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    /* A window that is away reports neither, and comes back as it was. */
    if ((flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) != 0U) return;
    state->fullscreen = (flags & SDL_WINDOW_FULLSCREEN) != 0U;
    if (!state->fullscreen) state->maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0U;
    if (state->fullscreen || state->maximized) return;

    int w, h, x, y;
    if (SDL_GetWindowSize(window, &w, &h) && w > 0 && h > 0) {
        state->w = w;
        state->h = h;
    }
    if (window_has_global_position() && SDL_GetWindowPosition(window, &x, &y)) {
        state->has_pos = true;
        state->x = x;
        state->y = y;
    }
}

static bool window_state_event(const SDL_Event *ev, SDL_WindowID window_id) {
    switch (ev->type) {
    case SDL_EVENT_WINDOW_MOVED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_SHOWN:
        return ev->window.windowID == window_id;
    default:
        return false;
    }
}

static bool show_main_window(mzt_renderer *rnd, SDL_Window *win) {
    /* Focus can be denied even when the compositor maps the window. */
    if (!ush_desktop_show_raise(win) && (SDL_GetWindowFlags(win) & SDL_WINDOW_HIDDEN)) {
        fprintf(stderr, "muzaiten-umber: could not show window: %s\n", SDL_GetError());
        return false;
    }
    mzt_renderer_set_hidden(rnd, false);
    return true;
}

static bool hide_to_tray(mzt_renderer *rnd, SDL_Window *win, mzt_ui *ui,
                         mzt_window_state *state, bool persist_session, mzt_tray *tray) {
    if (!mzt_tray_shown(tray)) return false;
    if (persist_session) {
        capture_window_state(win, state);
        mzt_ui_update_session(ui, state, mzt_now_ms(), true);
    }
    if (!SDL_HideWindow(win)) return false;
    ui->tray_prompt_until = 0;
    ui->picker_epoch++;
    ush_drop_batch_cancel(&ui->drop);
    mzt_renderer_set_hidden(rnd, true);
    return true;
}

static const char *link_notice(mzt_link_state link, bool may_start) {
    switch (link) {
    case MZT_LINK_RECONNECTING: return "Reconnecting to the player...";
    case MZT_LINK_DETACHED:
        return may_start ? "The player is not running. Click here to start it."
                         : "The player is not running. Waiting for it to return.";
    case MZT_LINK_RESTARTING: return "Starting the player...";
    case MZT_LINK_STOPPED: return "The player was stopped. Click here to start it.";
    case MZT_LINK_FAILED: return "The player stopped unexpectedly. Click here to try again.";
    case MZT_LINK_UP: break;
    }
    return NULL;
}

/* The CLI owns detached startup and profile selection. An explicitly started
 * service survives desktop exit, unlike a child owned by the desktop. A first
 * start can be slow, so only a request to quit ends the wait. */
static bool start_standalone_runtime(const mzt_paths_cli *profile) {
    char cli[PATH_MAX];
    const char *base = SDL_GetBasePath();
    if (!base || snprintf(cli, sizeof(cli), "%smuzaiten", base) >= (int)sizeof(cli)) return false;
    const char *args[18] = {cli, "runtime", "start", "--wait", "--json"};
    size_t n = 5;
    const char *names[] = {"--state-root", "--data-dir", "--state-dir", "--cache-dir", "--config-dir"};
    const char *values[] = {profile->state_root, profile->data_dir, profile->state_dir,
                            profile->cache_dir, profile->config_dir};
    for (size_t i = 0; i < SDL_arraysize(names); ++i) {
        if (!values[i]) continue;
        args[n++] = names[i];
        args[n++] = values[i];
    }
    if (profile->dev_state) args[n++] = "--dev-state";
    args[n] = NULL;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void *)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_Process *process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!process) return false;
    int code = -1;
    bool ended = false;
    while (!g_sig_quit && !(ended = SDL_WaitProcess(process, false, &code))) SDL_Delay(20);
    SDL_DestroyProcess(process);
    return ended && code == 0;
}

/* Distinguish synthetic motion from real, pen and touch pointer traffic. */
static const SDL_MouseID probe_mouse = UINT32_MAX - 2U;

typedef struct startup_probe {
    double first_frame, event_loop, runtime_ready, meaningful, input_handled;
    bool complete;
} startup_probe;

static bool runtime_confirmed(const mzt_ipc_state *st) {
    const mzt_json *info = st->workflows[MZT_WORKFLOW_RUNTIME_INFO].data;
    return mzt_json_u64(mzt_json_get(info, "request_id"), 0) > 0 &&
           mzt_json_bool(mzt_json_get(info, "ok"), false) &&
           mzt_json_bool(mzt_json_get(info, "headless"), false) &&
           mzt_json_bool(mzt_json_get(info, "startup_complete"), false) &&
           mzt_json_num(mzt_json_get(info, "protocol_version"), 0) == 2 &&
           mzt_json_u64(mzt_json_get(info, "pid"), 0) > 0 && st->incarnation &&
           mzt_json_u64(mzt_json_get(info, "incarnation"), 0) == st->incarnation &&
           !strcmp(mzt_json_str(mzt_json_get(info, "generation"), ""), st->store_generation);
}

/* The host can accept a submission and later drop it. Drain each probe
 * submission separately so an earlier placeholder cannot satisfy readiness. */
static bool probe_presented(ush_host *host, uint64_t before) {
    if (ush_host_wait_idle_timeout(host, UINT64_C(2000000000)) != USH_OK) return false;
    (void)ush_host_present_pending(host);
    ush_host_stats stats;
    ush_host_stats_get(host, &stats);
    return !stats.worker_failed && stats.last_presented && stats.presented_frames > before;
}

static void print_probe(const startup_probe *probe, double start, bool remote) {
    printf("{\"ok\":true,\"remote_runtime\":%s,\"phases\":["
           "{\"phase\":\"first_frame\",\"ms\":%.3f,\"ok\":true},"
           "{\"phase\":\"frame_event_loop_ready\",\"ms\":%.3f,\"ok\":true},"
           "{\"phase\":\"runtime_ready\",\"ms\":%.3f,\"ok\":true},"
           "{\"phase\":\"first_meaningful_frame\",\"ms\":%.3f,\"ok\":true}",
           remote ? "true" : "false", probe->first_frame - start, probe->event_loop - start,
           probe->runtime_ready - start, probe->meaningful - start);
    if (probe->input_handled)
        printf(",{\"phase\":\"first_input_handled\",\"ms\":%.3f,\"ok\":true}", probe->input_handled - start);
    puts("]}");
}

static int run_desktop(cli_opts opts, double exec_start_ms) {
    const ush_desktop_app desktop = {
        .name = MZT_DESKTOP_NAME, .id = MZT_DESKTOP_ID, .version = MUZAITEN_VERSION, .type = "mediaplayer",
    };
    ush_status prepared = ush_desktop_prepare(&desktop);
    if (prepared != USH_OK) {
        fprintf(stderr, "muzaiten-umber: desktop preparation failed (%d): %s\n", (int)prepared, SDL_GetError());
        return 1;
    }

    mzt_paths_cli pcli = {
        .data_dir = opts.data_dir,
        .state_dir = opts.state_dir,
        .cache_dir = opts.cache_dir,
        .config_dir = opts.config_dir,
        .state_root = opts.state_root,
        .dev_state = opts.dev_state,
    };
    mzt_paths paths;
    memset(&paths, 0, sizeof(paths));
    (void)mzt_paths_resolve(&pcli, &paths);

    bool any_smoke = (opts.smoke_ipc || opts.smoke_sheets || opts.smoke_layout || opts.smoke_scrobblers ||
                      opts.smoke_extension_trust || opts.smoke_pins || opts.smoke_studio);
    bool offscreen_only = (opts.offscreen_shot != NULL || opts.dump_umbf != NULL ||
                           opts.bench_frames > 0 || any_smoke);
    bool interactive = !offscreen_only && !opts.demo_fixture && opts.initial_sheet == MZT_SHEET_NONE &&
                       !opts.open_dialog && !opts.open_popover;
    if ((opts.startup_probe || opts.attach_runtime) && (!interactive || opts.sheet_demo_state)) {
        fprintf(stderr, "Startup probes and runtime attachment require a live interactive desktop\n");
        return 2;
    }
    if (opts.protocol_path && offscreen_only) {
        fprintf(stderr, "--protocol requires an interactive session\n");
        return 2;
    }
    bool hosted_pins_smoke = opts.smoke_pins && opts.bench_frames == 0 &&
        !opts.smoke_ipc && !opts.smoke_layout && !opts.smoke_sheets && !opts.smoke_studio;
    char why[256] = "";

    const char *video_hint = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    if (video_hint == NULL) video_hint = getenv("SDL_VIDEODRIVER");
    if (!offscreen_only) {
        SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
        /* Wayland relies on a texture-backed blit even when the scene is
         * rasterized on the CPU. X11 can present a native software surface. */
        bool direct_x11 = video_hint ? !strcmp(video_hint, "x11") :
            getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY") && !getenv("WAYLAND_SOCKET");
        if (opts.backend == MZT_BACKEND_CPU && direct_x11) {
            SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_DEFAULT);
            SDL_SetHintWithPriority(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0", SDL_HINT_DEFAULT);
        }
    }

    if (opts.socket_path != NULL && opts.socket_path[0] != '\0') {
        char sock_err[256] = "";
        if (!mzt_paths_validate_socket_path(opts.socket_path, sock_err, sizeof(sock_err))) {
            fprintf(stderr, "muzaiten-umber: %s\n", sock_err);
            return 1;
        }
    }
    bool persist_session = !offscreen_only && !opts.demo_fixture && !headless_video_driver(video_hint);
    if (opts.startup_probe && setenv("MUZAITEN_REFUSE_SECOND_INSTANCE", "1", 1) != 0) return 1;
    if (opts.startup_probe || (persist_session && !opts.socket_path)) {
        mzt_desktop_result result = mzt_desktop_acquire(&paths);
        if (result != MZT_DESKTOP_OWNER) {
            if (opts.startup_probe) return 1;
            if (opts.protocol_path && result == MZT_DESKTOP_RAISED) {
                fprintf(stderr, "The existing desktop owns this profile. No agent socket was opened.\n");
                return 1;
            }
            return result == MZT_DESKTOP_RAISED ? 0 : 1;
        }
    }
    mzt_session_state session;
    bool has_session = mzt_session_load(&paths, &session);
    bool restore_window = persist_session && has_session && !opts.has_window_size;
    mzt_window_state window_state = {.w = opts.width, .h = opts.height};
    window_state.tray_explained = has_session && session.window.tray_explained;
    if (restore_window) {
        window_state = session.window;
        window_state.w = session.window.w > 0 ? clamp_window_dimension(session.window.w, 640, 7680) : opts.width;
        window_state.h = session.window.h > 0 ? clamp_window_dimension(session.window.h, 480, 4320) : opts.height;
    }

    mzt_ipc *ipc = mzt_ipc_create();
    if (!ipc) return 1;
    mzt_ipc_set_verbose(ipc, opts.verbose);
    mzt_ipc_set_telemetry_state_dir(ipc, paths.state_dir);
    if (opts.debug_telemetry) {
        mzt_ipc_set_debug_telemetry(ipc, true, paths.state_dir);
    }
    char resolved_socket_label[512] = "";
    if (!offscreen_only) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_term_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        (void)sigaction(SIGINT, &sa, NULL);
        (void)sigaction(SIGTERM, &sa, NULL);
    }
    const bool may_start_runtime = !opts.no_start_runtime && !opts.attach_runtime && !opts.socket_path;
    const bool resolved = !offscreen_only && !opts.demo_fixture &&
                          mzt_ipc_resolve_socket_paths(opts.socket_path, &paths, resolved_socket_label,
                                                       sizeof(resolved_socket_label));
    if (resolved) mzt_ipc_set_runtime(ipc, &paths, &pcli, resolved_socket_label, may_start_runtime, opts.startup_probe);
    if (interactive && resolved && !mzt_ipc_connect(ipc, resolved_socket_label) &&
        !opts.no_start_runtime && !opts.socket_path) {
        if (opts.start_runtime) {
            if (start_standalone_runtime(&pcli)) (void)mzt_ipc_connect(ipc, resolved_socket_label);
        } else if (!opts.attach_runtime) {
            (void)mzt_ipc_start_runtime(ipc, &paths, &pcli, true);
        }
    }
    bool require_runtime = opts.startup_probe || opts.attach_runtime || (interactive && opts.socket_path);
    if (require_runtime && mzt_ipc_get_state(ipc)->conn != MZT_CONN_CONNECTED &&
        mzt_ipc_get_state(ipc)->conn != MZT_CONN_CONNECTING) {
        fprintf(stderr, "No muzaiten-runtime is listening at %s\n", resolved_socket_label);
        mzt_ipc_destroy(ipc);
        return 1;
    }

    mzt_renderer *rnd = mzt_renderer_create(opts.backend, window_state.w, window_state.h,
                                            offscreen_only, hosted_pins_smoke, opts.font_path, &paths,
                                            exec_start_ms, why, sizeof(why));
    if (rnd == NULL) {
        fprintf(stderr, "muzaiten-umber: renderer init failed: %s\n", why);
        mzt_ipc_destroy(ipc);
        return 1;
    }
    persist_session = persist_session && !headless_video_driver(SDL_GetCurrentVideoDriver());
    if (persist_session && restore_window) apply_window_mode(mzt_renderer_window(rnd), &window_state);
    if (opts.startup_probe) persist_session = false;
    mzt_renderer_set_verbose(rnd, opts.verbose);
    if (opts.adaptive_glass) {
        mzt_renderer_set_governor_enabled(rnd, true);
    }
    if (opts.has_glass_mode) {
        mzt_renderer_set_glass_mode(rnd, opts.glass_mode);
    }

    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    if (ui == NULL) {
        fprintf(stderr, "muzaiten-umber: gishur UI init failed\n");
        mzt_ipc_destroy(ipc);
        mzt_renderer_destroy(rnd);
        return 1;
    }
    bool early_offline_only = opts.demo_fixture || opts.bench_frames > 0 ||
                              (!opts.smoke_ipc && (opts.smoke_layout || opts.smoke_pins || opts.smoke_studio));
    mzt_ui_set_demo_mode(ui, early_offline_only);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, rnd);
    ui->files_ipc = ipc;

    mzt_studio_bridge *studio = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd),
                                                         &paths, opts.pins_path, opts.smoke_pins);
    if (studio == NULL) {
        fprintf(stderr, "muzaiten-umber: Umber Studio init failed\n");
        mzt_ipc_destroy(ipc);
        mzt_ui_destroy(ui);
        mzt_renderer_destroy(rnd);
        return 1;
    }
    if (opts.pins_path != NULL && opts.pins_path[0] != '\0' && !opts.smoke_pins) {
        if (mzt_studio_bridge_load_pins(studio, opts.pins_path, NULL, 0U)) {
            mzt_studio_bridge_set_pins_visible(studio, true);
        }
        if (opts.open_pin >= 0) {
            (void)mzt_studio_bridge_open_pin(studio, opts.open_pin);
        }
    }
    if (opts.studio) {
        mzt_studio_bridge_set_active(studio, true);
    }
    if (opts.studio_tab != NULL) {
        mzt_studio_bridge_set_tab(studio, opts.studio_tab);
    }
    if (opts.studio_boxes) {
        mzt_studio_bridge_set_boxes(studio, true);
    }
    if (opts.inspector) {
        mzt_studio_bridge_set_inspector_parts(studio,
                                              UMBER_INSPECT_BOXES | UMBER_INSPECT_LENSES | UMBER_INSPECT_TOTALS,
                                              UMBER_HEAT_GPU);
    }
    if (opts.has_glass_mode) {
        mzt_studio_bridge_set_glass_tier(studio, rnd, opts.glass_mode,
                                         opts.glass_mode == UMBER_GLASS_FALLBACK);
    }
    mzt_renderer_set_studio_hooks(rnd, ui, studio);

    /* Apply hash-aware declarative .layout, .skin, and workspace/session state */
    mzt_ui_load_workspace_and_skin(ui, opts.layout_path, opts.has_preset, opts.preset,
                                   !opts.has_view && !any_smoke, has_session ? &session : NULL);

    ush_portal *portal = NULL;
    {
        ush_portal_config pcfg;
        memset(&pcfg, 0, sizeof(pcfg));
        pcfg.disable_dbus = opts.demo_fixture || offscreen_only;
        if (ush_portal_open_with_config(&pcfg, &portal) == USH_OK && portal != NULL) {
            ush_portal_appearance app;
            if (ush_portal_appearance_get(portal, &app)) {
                mzt_ui_set_portal_appearance(ui, &app);
            }
        }
    }

    if (opts.has_theme) {
        mzt_ui_set_theme(ui, opts.theme);
    }
    if (opts.has_view) {
        mzt_ui_set_view(ui, opts.initial_view);
    }
    if (opts.submode != NULL) {
        mzt_ui_set_submode(ui, opts.submode);
    }
    if (opts.search_query != NULL) {
        mzt_ui_set_search_query(ui, opts.search_query);
    }
    if (opts.open_menu >= 0) {
        mzt_ui_set_open_menu(ui, opts.open_menu);
    }
    if (opts.open_popover != NULL && strcasecmp(opts.open_popover, "details") != 0) {
        mzt_ui_set_open_popover(ui, opts.open_popover);
    }

    bool offline_smoke_only = !opts.smoke_ipc &&
                              (opts.smoke_layout || opts.smoke_pins || opts.smoke_studio);

    if (opts.bench_frames > 0) {
        bool ok = run_bench_frames(ui, ipc, rnd, &opts);
        if (opts.timing) print_timings(rnd, opts.backend);
        if (portal != NULL) ush_portal_close(portal);
        mzt_ipc_destroy(ipc);
        mzt_studio_bridge_destroy(studio);
        mzt_ui_destroy(ui);
        mzt_renderer_destroy(rnd);
        return ok ? 0 : 1;
    }

    const char *connecting = "Connecting to Muzaiten...";
    if (interactive) {
        mzt_ui_set_notice_ex(ui, connecting, false, false, 10000);
    } else if (opts.demo_fixture) {
        mzt_ipc_load_demo_fixture(ipc);
        mzt_renderer_mark_ipc_ready(rnd);
        snprintf(resolved_socket_label, sizeof(resolved_socket_label), "demo-fixture");
    } else {
        char sock_path[512] = "";
        bool connected = false;
        if (mzt_ipc_resolve_socket_paths(opts.socket_path, &paths, sock_path, sizeof(sock_path))) {
            snprintf(resolved_socket_label, sizeof(resolved_socket_label), "%s", sock_path);
            if (!mzt_ipc_connect(ipc, sock_path)) {
                if (!opts.no_start_runtime && opts.socket_path == NULL && !offline_smoke_only) {
                    if (mzt_ipc_start_runtime(ipc, &paths, &pcli, false))
                        (void)mzt_ipc_connect(ipc, sock_path);
                }
            }
            if (mzt_ipc_get_state(ipc)->conn == MZT_CONN_CONNECTED &&
                mzt_ipc_wait_ready(ipc, 3000)) {
                mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
                bool capture_library = (opts.offscreen_shot != NULL || opts.dump_umbf != NULL) &&
                                       mzt_ui_get_view(ui) == MZT_VIEW_LIBRARY;
                (void)mzt_ipc_drain(ipc, capture_library ? 5000 : 2000);
                mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
                if (capture_library && mzt_ipc_get_state(ipc)->lib_tracks_loading) {
                    /* Restored selections can resolve to catalogue keys after the first replies. */
                    (void)mzt_ipc_drain(ipc, 2000);
                }
                mzt_renderer_mark_ipc_ready(rnd);
                connected = true;
            }
        }
        if (!connected && offline_smoke_only) {
            mzt_ipc_load_demo_fixture(ipc);
            mzt_renderer_mark_ipc_ready(rnd);
            snprintf(resolved_socket_label, sizeof(resolved_socket_label), "demo-fixture");
        }
    }
    print_startup_verbose(rnd, ipc, &opts, resolved_socket_label);

    if (opts.initial_sheet != MZT_SHEET_NONE) {
        if (opts.sheet_demo_state) {
            mzt_ui_apply_sheet_demo_state(ui, opts.initial_sheet, ipc);
            (void)mzt_ipc_drain(ipc, 1500);
        } else {
            if (opts.initial_sheet == MZT_SHEET_AUTH && opts.demo_fixture) {
                (void)mzt_ipc_fetch_extensions_status(ipc);
                (void)mzt_ipc_ext_vault_status(ipc);
            }
            mzt_ui_set_sheet(ui, opts.initial_sheet, mzt_renderer_window(rnd));
        }
    }
    if (opts.open_popover != NULL && strcasecmp(opts.open_popover, "details") == 0) {
        mzt_dialogs_open(ui, MZT_DLG_ANNOTATION_DETAILS, ipc, mzt_renderer_window(rnd));
        if (!opts.demo_fixture) (void)mzt_ipc_drain(ipc, 1500);
    }
    if (opts.open_dialog != NULL && opts.open_dialog[0] != '\0') {
        (void)mzt_ui_open_dialog_by_name(ui, opts.open_dialog, ipc, mzt_renderer_window(rnd));
        if (!opts.demo_fixture) (void)mzt_ipc_drain(ipc, 1500);
    }

    if (any_smoke) {
        if (opts.backend == MZT_BACKEND_AUTO && opts.wait_vulkan && !opts.smoke_ipc) {
            mzt_renderer_start_async_vulkan(rnd);
            (void)mzt_renderer_wait_handoff(rnd, 5000);
        }
        bool ok = true;
        bool shot_written = false;

#if defined(MUZAITEN_UMBER_SMOKE) && MUZAITEN_UMBER_SMOKE
        if (ok && opts.smoke_scrobblers) ok = mzt_ui_run_smoke_scrobblers(rnd);
        if (ok && opts.smoke_extension_trust) ok = mzt_ui_run_smoke_extension_trust(rnd);
        if (ok && opts.smoke_layout) {
            ok = mzt_ui_run_smoke_layout(ui, ipc, rnd, opts.width, opts.height, opts.layout_path);
        }
        if (ok && opts.smoke_sheets) {
            ok = mzt_ui_run_smoke_sheets(ui, ipc, rnd, opts.width, opts.height);
        }
        if (ok && opts.smoke_pins) {
            ok = mzt_ui_run_smoke_pins(ui, ipc, rnd, studio, opts.width, opts.height,
                                       opts.offscreen_shot, opts.dump_umbf);
            if (ok && opts.offscreen_shot != NULL) shot_written = true;
        }
        if (ok && opts.smoke_studio) {
            ok = mzt_ui_run_smoke_studio(ui, ipc, rnd, studio, opts.width, opts.height,
                                         shot_written ? NULL : opts.offscreen_shot);
            if (ok && opts.offscreen_shot != NULL) shot_written = true;
        }
#else
        if (opts.smoke_scrobblers || opts.smoke_extension_trust || opts.smoke_layout || opts.smoke_sheets ||
            opts.smoke_pins || opts.smoke_studio) {
            fprintf(stderr,
                    "muzaiten-umber: UI smoke harnesses require a test-enabled build (BUILD_TESTING=ON)\n");
            ok = false;
        }
#endif
        if (ok && opts.smoke_ipc) {
            ok = run_smoke_ipc(ipc, rnd, ui, &opts);
            if (ok && opts.offscreen_shot != NULL) shot_written = true;
        }
        if (ok && opts.offscreen_shot != NULL && !shot_written) {
            const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
            umber_frame uf = {0};
            if (!mzt_ui_build_frame(ui, opts.width, opts.height, st, rnd, &uf) ||
                !mzt_renderer_draw(rnd, &uf, true, true) ||
                !mzt_renderer_save_image(rnd, opts.offscreen_shot, why, sizeof(why))) {
                fprintf(stderr, "muzaiten-umber: smoke capture failed: %s\n", why);
                ok = false;
            }
            mzt_ui_post_draw_scrub(ui);
        }
        if (opts.timing) print_timings(rnd, opts.backend);
        if (mzt_ipc_owns_runtime(ipc)) {
            (void)mzt_ipc_shutdown_runtime(ipc, 4500);
        }
        if (portal != NULL) ush_portal_close(portal);
        mzt_ipc_destroy(ipc);
        mzt_studio_bridge_destroy(studio);
        mzt_ui_destroy(ui);
        mzt_renderer_destroy(rnd);
        return ok ? 0 : 1;
    }

    if (opts.offscreen_shot != NULL || opts.dump_umbf != NULL) {
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        umber_frame uf = {0};
        bool meaningful = meaningful_frame(ui, st);
        umber_studio_layout slay;
        mzt_studio_bridge_compute_layout(studio, opts.width, opts.height, &slay);
        int app_w = (int)lroundf(slay.canvas_rect.w > 1.0f ? slay.canvas_rect.w : (float)opts.width);
        int app_h = (int)lroundf(slay.canvas_rect.h > 1.0f ? slay.canvas_rect.h : (float)opts.height);

        if (!mzt_ui_build_frame(ui, app_w, app_h, st, rnd, &uf)) {
            mzt_ui_post_draw_scrub(ui);
            fprintf(stderr, "muzaiten-umber: offscreen frame build failed\n");
            if (portal != NULL) ush_portal_close(portal);
            mzt_ipc_destroy(ipc);
            mzt_studio_bridge_destroy(studio);
            mzt_ui_destroy(ui);
            mzt_renderer_destroy(rnd);
            return 1;
        }
        if (slay.is_framed) {
            mzt_ui_offset_frame(ui, &uf, slay.canvas_rect.x, slay.canvas_rect.y);
        }
        if (mzt_studio_bridge_has_overlay(studio)) {
            mzt_studio_bridge_sync(studio, ui, rnd, opts.width, opts.height);
        }

        if (mzt_studio_bridge_needs_recording(studio) && opts.offscreen_shot != NULL && !opts.wait_vulkan) {
            (void)mzt_renderer_draw(rnd, &uf, false, meaningful);
            mzt_studio_bridge_sync(studio, ui, rnd, opts.width, opts.height);
        }

        if (!mzt_renderer_draw(rnd, &uf, opts.offscreen_shot != NULL && !opts.wait_vulkan, meaningful)) {
            mzt_ui_post_draw_scrub(ui);
            fprintf(stderr, "muzaiten-umber: offscreen draw failed\n");
            if (portal != NULL) ush_portal_close(portal);
            mzt_ipc_destroy(ipc);
            mzt_studio_bridge_destroy(studio);
            mzt_ui_destroy(ui);
            mzt_renderer_destroy(rnd);
            return 1;
        }
        if (opts.backend == MZT_BACKEND_AUTO && opts.wait_vulkan) {
            mzt_ui_post_draw_scrub(ui);
            mzt_renderer_start_async_vulkan(rnd);
            (void)mzt_renderer_wait_handoff(rnd, 5000);
            if (!mzt_ui_build_frame(ui, app_w, app_h, st, rnd, &uf)) {
                mzt_ui_post_draw_scrub(ui);
                fprintf(stderr, "muzaiten-umber: post-handoff offscreen build failed\n");
                if (portal != NULL) ush_portal_close(portal);
                mzt_ipc_destroy(ipc);
                mzt_studio_bridge_destroy(studio);
                mzt_ui_destroy(ui);
                mzt_renderer_destroy(rnd);
                return 1;
            }
            if (slay.is_framed) mzt_ui_offset_frame(ui, &uf, slay.canvas_rect.x, slay.canvas_rect.y);
            if (mzt_studio_bridge_has_overlay(studio)) {
                mzt_studio_bridge_sync(studio, ui, rnd, opts.width, opts.height);
            }
            if (!mzt_renderer_draw(rnd, &uf, opts.offscreen_shot != NULL, meaningful)) {
                mzt_ui_post_draw_scrub(ui);
                fprintf(stderr, "muzaiten-umber: post-handoff offscreen draw failed\n");
                if (portal != NULL) ush_portal_close(portal);
                mzt_ipc_destroy(ipc);
                mzt_studio_bridge_destroy(studio);
                mzt_ui_destroy(ui);
                mzt_renderer_destroy(rnd);
                return 1;
            }
        }
        if (opts.dump_umbf != NULL) {
            if (!mzt_renderer_save_umbf(rnd, &uf, ui, opts.dump_umbf, why, sizeof(why))) {
                mzt_ui_post_draw_scrub(ui);
                fprintf(stderr, "muzaiten-umber: failed writing %s: %s\n", opts.dump_umbf, why);
                if (portal != NULL) ush_portal_close(portal);
                mzt_ipc_destroy(ipc);
                mzt_studio_bridge_destroy(studio);
                mzt_ui_destroy(ui);
                mzt_renderer_destroy(rnd);
                return 1;
            }
        }
        mzt_ui_post_draw_scrub(ui);
        if (opts.offscreen_shot != NULL) {
            if (!mzt_renderer_save_image(rnd, opts.offscreen_shot, why, sizeof(why))) {
                fprintf(stderr, "muzaiten-umber: failed writing %s: %s\n", opts.offscreen_shot, why);
                if (portal != NULL) ush_portal_close(portal);
                mzt_ipc_destroy(ipc);
                mzt_studio_bridge_destroy(studio);
                mzt_ui_destroy(ui);
                mzt_renderer_destroy(rnd);
                return 1;
            }
        }
        if (opts.timing) print_timings(rnd, opts.backend);
        if (mzt_ipc_owns_runtime(ipc)) {
            (void)mzt_ipc_shutdown_runtime(ipc, 4500);
        }
        if (portal != NULL) ush_portal_close(portal);
        mzt_ipc_destroy(ipc);
        mzt_studio_bridge_destroy(studio);
        mzt_ui_destroy(ui);
        mzt_renderer_destroy(rnd);
        return 0;
    }

    /* Interactive desktop loop: present Frame 0 immediately, then kick off async Vulkan handoff. */
    ush_geometry_snapshot cur_geom = mzt_renderer_geometry(rnd);
    int win_w = cur_geom.logical_w > 0 ? cur_geom.logical_w : opts.width;
    int win_h = cur_geom.logical_h > 0 ? cur_geom.logical_h : opts.height;
    int vp_wi = cur_geom.viewport_w > 0.0f ? (int)lroundf(cur_geom.viewport_w) : win_w;
    int vp_hi = cur_geom.viewport_h > 0.0f ? (int)lroundf(cur_geom.viewport_h) : win_h;
    bool running = true;
    bool window_visible = true;
    bool prev_drawable = mzt_renderer_is_drawable(rnd);
    bool stop_runtime_on_quit = false;
    if (!opts.demo_fixture && !offscreen_only && !headless_video_driver(SDL_GetCurrentVideoDriver())) {
        picker.event = SDL_RegisterEvents(1);
    }
    bool dirty = true;
    uint64_t last_state_ver = UINT64_MAX;
    bool vk_kicked = mzt_renderer_is_vulkan_active(rnd);
    double last_status_poll_ms = mzt_now_ms();
    double last_play_tick_ms = last_status_poll_ms;
    double last_caret_tick_ms = last_status_poll_ms;
    int last_stop_seconds = 0;
    SDL_Window *win = mzt_renderer_window(rnd);
    SDL_WindowID main_win_id = win != NULL ? SDL_GetWindowID(win) : 0U;
    ui->drop.window_id = main_win_id;
    if (persist_session && !restore_window) capture_window_state(win, &window_state);
    double refresh_hz = mzt_renderer_refresh_hz(rnd);
    umber_frame last_uf = {0};
    startup_probe probe = {0};
    const double probe_deadline = exec_start_ms + 25000;
    bool attaching = interactive;
    mzt_link_state link = MZT_LINK_UP;
    double next_runtime_poll = 0;
    mzt_tray tray = {0};
    if (!attaching) tray = mzt_tray_create(win, opts.tray || !opts.no_tray, mzt_ipc_owns_runtime(ipc));
    ush_event_queue ev_q;
    memset(&ev_q, 0, sizeof(ev_q));

    /* The wait API already coalesces its returned event. Dispatch it before polling again. */
    SDL_Event waited_event;
    bool have_waited_event = false;
    bool post_draw_pending = false;
    bool pending_trace = false;
    int pending_pixel_w = 0, pending_pixel_h = 0;
    bool pending_access_publish = false;
    int pending_app_w = 0, pending_app_h = 0, pending_off_x = 0, pending_off_y = 0;
    bool pending_at_rest = false;
    ush_host *host = mzt_renderer_host(rnd);

    mzt_wake_ctx wake_ctx;
    wake_ctx.event_type = SDL_RegisterEvents(1);
    atomic_init(&wake_ctx.queued, false);
    if (wake_ctx.event_type != 0U && wake_ctx.event_type != (Uint32)-1) {
        mzt_renderer_set_wake_callback(rnd, handle_renderer_wake, &wake_ctx);
        if (ui->icon_bank.sync_inited) {
            pthread_mutex_lock(&ui->icon_bank.mu);
            ui->icon_bank.ready_event = wake_ctx.event_type;
            pthread_mutex_unlock(&ui->icon_bank.mu);
        }
    }

    mzt_access_host access_host;
    bool access_ok = mzt_access_host_open(&access_host, ui, ipc, win, opts.protocol_path);
    if (!access_ok) {
        running = false;
        stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
    }
    while (running) {
        if (opts.startup_probe && mzt_now_ms() >= probe_deadline) {
            fprintf(stderr, "Startup readiness timed out\n");
            break;
        }
        if (g_sig_quit) {
            running = false;
            stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
            break;
        }
        if (!mzt_renderer_studio_ready(rnd)) {
            ush_host_stats hst;
            if (mzt_renderer_host_stats(rnd, &hst) && hst.worker_failed) {
                running = false;
                stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
                break;
            }
            SDL_PumpEvents();
            SDL_Delay(1);
            continue;
        }
        if (post_draw_pending) {
            if (pending_trace) {
                mzt_icon_bank_trace_submission(&ui->icon_bank, &last_uf, pending_pixel_w, pending_pixel_h);
                pending_trace = false;
            }
            if (pending_access_publish) {
                mzt_access_host_publish(&access_host, mzt_ipc_get_state(ipc), pending_app_w, pending_app_h,
                                        pending_off_x, pending_off_y, pending_at_rest);
                pending_access_publish = false;
            }
            mzt_ui_post_draw_scrub(ui);
            mzt_studio_bridge_draw_popout(studio);
            post_draw_pending = false;
        }

        /* Dispatch only before processing the next batch of input and runtime
         * updates. Rebuild after an action before either transport may act again. */
        if (!dirty && !have_waited_event && mzt_access_host_pump(&access_host)) dirty = true;
        while (true) {
            SDL_Event ev;
            if (have_waited_event) {
                ev = waited_event;
                have_waited_event = false;
            } else if (!ush_event_poll_coalesced(&ev_q, &ev)) {
                break;
            }
            if (access_host.wake_event && ev.type == access_host.wake_event) {
                if (!dirty && mzt_access_host_pump(&access_host)) dirty = true;
                continue;
            }
            if (ev.type == SDL_EVENT_QUIT) {
                running = false;
                stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
                break;
            }
            if (wake_ctx.event_type != 0U && wake_ctx.event_type != (Uint32)-1 &&
                ev.type == wake_ctx.event_type) {
                atomic_store_explicit(&wake_ctx.queued, false, memory_order_release);
                continue;
            }

            if (persist_session && window_state_event(&ev, main_win_id)) {
                capture_window_state(win, &window_state);
            }

            /* Observe window visibility, occlusion, scale, and resize transitions before UI routing. */
            bool obs_redraw = false;
            bool obs_handled = mzt_renderer_observe_window_event(rnd, &ev, &obs_redraw);
            bool host_cancel = ush_host_take_cancel_interaction(host);
            if (host_cancel || ush_event_cancels_interaction(&ev, main_win_id)) {
                mzt_ui_cancel_interaction(ui, win);
                mzt_studio_bridge_cancel_interaction(studio);
                dirty = true;
            }
            if (obs_redraw) {
                dirty = true;
            }
            if (obs_handled) {
                cur_geom = mzt_renderer_geometry(rnd);
                if (cur_geom.logical_w > 0 && cur_geom.logical_h > 0) {
                    win_w = cur_geom.logical_w;
                    win_h = cur_geom.logical_h;
                }
                vp_wi = cur_geom.viewport_w > 0.0f ? (int)lroundf(cur_geom.viewport_w) : win_w;
                vp_hi = cur_geom.viewport_h > 0.0f ? (int)lroundf(cur_geom.viewport_h) : win_h;
                refresh_hz = mzt_renderer_refresh_hz(rnd);
            }

#if MUZAITEN_UMBER_DEV_TOOLS
            if (ev.type == SDL_EVENT_MOUSE_MOTION && mzt_studio_bridge_is_dragging(studio)) {
                (void)umber_studio_sdl_coalesce_motion(&ev, 32);
            }
#endif

            if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.windowID == main_win_id &&
                ev.key.key == SDLK_ESCAPE && ui->drop.collecting) {
                ush_drop_batch_cancel(&ui->drop);
                dirty = true;
                continue;
            }
            if (ev.type == SDL_EVENT_DROP_BEGIN || ev.type == SDL_EVENT_DROP_POSITION ||
                ev.type == SDL_EVENT_DROP_FILE || ev.type == SDL_EVENT_DROP_TEXT || ev.type == SDL_EVENT_DROP_COMPLETE) {
                bool workspace = window_visible && mzt_renderer_is_drawable(rnd) &&
                    !mzt_studio_bridge_active(studio) && !mzt_studio_bridge_pins_visible(studio);
                if (mzt_dialogs_handle_drop(ui, &ev, ipc, win, workspace)) dirty = true;
                continue;
            }

            /* Map main-window SDL logical pointer coordinates into unified isotropic viewport space. */
            map_main_window_pointer_event(&ev, main_win_id, &cur_geom);

            bool studio_consumed = false;
            bool allow_studio = (window_visible && mzt_renderer_is_drawable(rnd)) ||
                                mzt_studio_bridge_is_popout_event(studio, &ev);
            if (allow_studio &&
                mzt_studio_bridge_handle_event(studio, ui, rnd, &last_uf, &ev,
                                               vp_wi, vp_hi, win, &studio_consumed)) {
                dirty = true;
            }
            if (studio_consumed) {
                continue;
            }

            if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                win != NULL && ev.window.windowID == main_win_id) {
                if (link == MZT_LINK_UP && persist_session && window_visible &&
                    !window_state.tray_explained && mzt_tray_shown(&tray)) {
                    mzt_ui_cancel_interaction(ui, win);
                    ui->tray_prompt_until = SDL_GetTicks() + 8000;
                    ui->tray_quit_selected = false;
                    window_state.tray_explained = true;
                    dirty = true;
                    continue;
                }
                /* Without a player there is nothing to keep running unseen. */
                if (link == MZT_LINK_UP &&
                    hide_to_tray(rnd, win, ui, &window_state, persist_session, &tray)) {
                    mzt_ui_cancel_interaction(ui, win);
                    mzt_studio_bridge_on_window_hidden(studio, ui, win);
                    window_visible = false;
                    continue;
                }
                running = false;
                stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
                break;
            }

            if (ev.type == SDL_EVENT_KEY_DOWN &&
                ev.key.key == SDLK_Q &&
                (!mzt_ui_overlay_active(ui) || ui->dlg.active == MZT_DLG_LIBRARY_UPGRADE) &&
                (ev.key.mod & SDL_KMOD_CTRL) != 0 &&
                (ev.key.mod & SDL_KMOD_ALT) == 0) {
                running = false;
                stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
                break;
            }

            if (ev.type == SDL_EVENT_WINDOW_RESIZED ||
                ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                if (win != NULL && ev.window.windowID == main_win_id) {
                    cur_geom = mzt_renderer_geometry(rnd);
                    if (cur_geom.logical_w > 0 && cur_geom.logical_h > 0) {
                        win_w = cur_geom.logical_w;
                        win_h = cur_geom.logical_h;
                    }
                    vp_wi = cur_geom.viewport_w > 0.0f ? (int)lroundf(cur_geom.viewport_w) : win_w;
                    vp_hi = cur_geom.viewport_h > 0.0f ? (int)lroundf(cur_geom.viewport_h) : win_h;
                    refresh_hz = mzt_renderer_refresh_hz(rnd);
                    dirty = true;
                }
            } else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || ev.type == SDL_EVENT_WINDOW_MOVED) {
                if (win != NULL && ev.window.windowID == main_win_id) {
                    if (access_host.tree) dirty = true;
                    cur_geom = mzt_renderer_geometry(rnd);
                    if (cur_geom.logical_w > 0 && cur_geom.logical_h > 0) {
                        win_w = cur_geom.logical_w;
                        win_h = cur_geom.logical_h;
                    }
                    vp_wi = cur_geom.viewport_w > 0.0f ? (int)lroundf(cur_geom.viewport_w) : win_w;
                    vp_hi = cur_geom.viewport_h > 0.0f ? (int)lroundf(cur_geom.viewport_h) : win_h;
                    refresh_hz = mzt_renderer_refresh_hz(rnd);
                }
            } else if (ev.type == SDL_EVENT_WINDOW_EXPOSED ||
                       ev.type == SDL_EVENT_WINDOW_SHOWN ||
                       ev.type == SDL_EVENT_WINDOW_RESTORED ||
                       ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
                if (ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED) mzt_ui_set_window_focused(ui, true);
                dirty = true;
            } else if (ev.type == SDL_EVENT_WINDOW_OCCLUDED ||
                       ev.type == SDL_EVENT_WINDOW_HIDDEN ||
                       ev.type == SDL_EVENT_WINDOW_MINIMIZED) {
                /* Handled by visibility gate below. */
            } else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST && !window_visible) {
                mzt_ui_set_window_focused(ui, false);
            } else if (window_visible) {
                SDL_Event app_ev = ev;
                umber_studio_layout slay;
                mzt_studio_bridge_compute_layout(studio, vp_wi, vp_hi, &slay);
                if (slay.is_framed) {
                    if (app_ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || app_ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                        app_ev.button.x -= slay.canvas_rect.x;
                        app_ev.button.y -= slay.canvas_rect.y;
                    } else if (app_ev.type == SDL_EVENT_MOUSE_MOTION) {
                        app_ev.motion.x -= slay.canvas_rect.x;
                        app_ev.motion.y -= slay.canvas_rect.y;
                    } else if (app_ev.type == SDL_EVENT_MOUSE_WHEEL) {
                        app_ev.wheel.mouse_x -= slay.canvas_rect.x;
                        app_ev.wheel.mouse_y -= slay.canvas_rect.y;
                    }
                }
                if (mzt_ui_handle_event(ui, &app_ev, ipc, win)) {
                    if (opts.probe_input && probe.meaningful && app_ev.type == SDL_EVENT_MOUSE_MOTION &&
                        app_ev.motion.windowID == main_win_id && app_ev.motion.which == probe_mouse &&
                        ui->mouse_x == app_ev.motion.x && ui->mouse_y == app_ev.motion.y &&
                        ui->hover_deadline_ms > 0.0)
                        probe.input_handled = mzt_now_ms();
                    dirty = true;
                }
            }
        }
        if (!running) break;

        if (mzt_ipc_poll(ipc, 0)) {
            dirty = true;
        }
        if (portal != NULL) {
            ush_portal_appearance app;
            if (ush_portal_poll_appearance(portal, &app)) {
                bool prev_eff = mzt_ui_effective_is_dark(ui);
                bool prev_motion = ui->system_reduced_motion;
                mzt_ui_set_portal_appearance(ui, &app);
                if (mzt_ui_effective_is_dark(ui) != prev_eff || prev_motion != ui->system_reduced_motion) {
                    dirty = true;
                }
            }
        }
        if (mzt_renderer_poll_handoff(rnd)) {
            dirty = true;
            if (opts.timing) print_timings(rnd, opts.backend);
        }
        mzt_renderer_poll_stats(rnd);

        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        bool ready = mzt_ipc_handshake_ready(st);
        if (require_runtime && (attaching || opts.startup_probe)) {
            if (st->startup_reply_invalid || (probe.runtime_ready && !ready)) {
                fprintf(stderr, "Invalid or incomplete runtime startup reply\n");
                access_ok = false;
                break;
            }
            if (ready && !probe.runtime_ready) {
                const mzt_workflow_reply *info = &st->workflows[MZT_WORKFLOW_RUNTIME_INFO];
                double now = mzt_now_ms();
                ready = !info->pending && runtime_confirmed(st);
                if (ready) {
                    probe.runtime_ready = now;
                } else if (!info->pending && now >= next_runtime_poll) {
                    bool starting = info->data && mzt_json_bool(mzt_json_get(info->data, "ok"), false) &&
                                    !mzt_json_bool(mzt_json_get(info->data, "startup_complete"), true);
                    if ((info->data && !starting) ||
                        !mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_RUNTIME_INFO, "runtime-info", "{}")) {
                        fprintf(stderr, "Runtime did not confirm startup\n");
                        access_ok = false;
                        break;
                    }
                    next_runtime_poll = now + 100;
                }
            }
        }
        if (interactive && !opts.startup_probe && mzt_dialogs_follow_upgrade(ui, ipc, win)) dirty = true;
        if (ready) mzt_renderer_mark_ipc_ready(rnd);
        if (attaching && st->conn != MZT_CONN_CONNECTING) {
            bool expired = mzt_ipc_handshake_expired(ipc);
            if (require_runtime && expired) ready = false;
            if (ready || st->conn != MZT_CONN_CONNECTED || expired) {
                attaching = false;
                dirty = true;
                if (!ready && (!may_start_runtime || require_runtime)) {
                    mzt_ui_set_notice_ex(ui, "Could not connect to the runtime.", true, false, 7500);
                    if (require_runtime) {
                        fprintf(stderr, "Could not connect to the runtime.\n");
                        access_ok = false;
                        break;
                    }
                } else if (!strcmp(ui->status_notice, connecting)) {
                    mzt_ui_set_notice(ui, NULL);
                }
                tray = mzt_tray_create(win, opts.tray || !opts.no_tray, mzt_ipc_owns_runtime(ipc));
            }
        }

        if (opts.startup_probe && probe.first_frame) {
            if (!probe.event_loop) probe.event_loop = mzt_now_ms();
            if (probe.meaningful && ready && (!opts.probe_input || probe.input_handled)) {
                probe.complete = mzt_now_ms() < probe_deadline && !g_sig_quit;
                break;
            }
        }

        /* A desktop must never outlive its player unseen, nor refuse to show
         * itself because the player is gone. */
        if (!attaching && resolved && !opts.startup_probe) {
            mzt_link_state next = mzt_ipc_tend_link(ipc);
            if (next != link) {
                link = next;
                ui->link_notice = link_notice(link, may_start_runtime);
                if (opts.verbose) fprintf(stderr, "muzaiten-umber: runtime link: %s\n",
                                          ui->link_notice ? ui->link_notice : "ready");
                dirty = true;
            }
            if (!window_visible && link == MZT_LINK_FAILED) {
                window_visible = show_main_window(rnd, win);
                dirty = true;
            }
            if (!window_visible && (link == MZT_LINK_STOPPED || link == MZT_LINK_FAILED)) {
                stop_runtime_on_quit = false;
                break;
            }
            mzt_tray_set_owner(&tray, mzt_ipc_owns_runtime(ipc));
        }

        /* A long upgrade must not keep another launch from finding this window. */
        if (!attaching || st->upgrade.state[0]) {
            bool picker_busy = true;
            if (pthread_mutex_trylock(&picker.lock) == 0) {
                picker_busy = picker.in_flight || atomic_load_explicit(&picker.ready, memory_order_acquire);
                pthread_mutex_unlock(&picker.lock);
            }
            mzt_desktop_action action = mzt_desktop_dispatch(&(mzt_desktop_state){
                .window = win, .ui = ui, .ipc = ipc, .timings = mzt_renderer_timings(rnd),
                .tray_icon = tray.item != NULL, .studio_overlay = mzt_studio_bridge_has_overlay(studio),
                .input_busy = picker_busy || access_host.accepted,
            });
            if (action == MZT_DESKTOP_QUIT) {
                stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
                break;
            }
            if (action == MZT_DESKTOP_SHOW) {
                window_visible = true;
                mzt_renderer_set_hidden(rnd, false);
                mzt_ipc_revive_runtime(ipc);
            }
            if (action == MZT_DESKTOP_REDRAW) mzt_access_host_withdraw(&access_host);
            if (action != MZT_DESKTOP_IDLE) dirty = true;
        }

        if (ui->tray_prompt_until && (link != MZT_LINK_UP || !mzt_tray_shown(&tray))) {
            ui->tray_prompt_until = 0;
            dirty = true;
        } else if (ui->tray_prompt_until && SDL_GetTicks() >= ui->tray_prompt_until &&
                   ui->requested_tray_action == MZT_TRAY_ACT_NONE) {
            ui->requested_tray_action = MZT_TRAY_ACT_HIDE;
        }
        if (tray.item != NULL || ui->requested_tray_action != MZT_TRAY_ACT_NONE) {
            if (!opts.demo_fixture && st->hello_done && st->protocol_version >= 2 && !st->legacy_settings_requested)
                (void)mzt_ipc_fetch_ui_legacy_settings(ipc);
            for (int iter = 0; iter < 32 && running; ++iter) {
                int vol_delta = 0;
                mzt_tray_action tact = ui->requested_tray_action;
                ui->requested_tray_action = MZT_TRAY_ACT_NONE;
                if (tact == MZT_TRAY_ACT_NONE) {
                    tact = mzt_tray_poll(&tray, &vol_delta);
                }
                mzt_tray_scroll(&tray, ipc, vol_delta, mzt_now_ms());
                if (tact == MZT_TRAY_ACT_NONE) {
                    break;
                }
                switch (tact) {
                case MZT_TRAY_ACT_SHOW:
                    if (win && show_main_window(rnd, win)) {
                        window_visible = true;
                        dirty = true;
                        mzt_ipc_revive_runtime(ipc);
                    }
                    break;
                case MZT_TRAY_ACT_HIDE:
                    if (win && window_visible && hide_to_tray(rnd, win, ui, &window_state, persist_session, &tray)) {
                        mzt_ui_cancel_interaction(ui, win);
                        mzt_studio_bridge_on_window_hidden(studio, ui, win);
                        window_visible = false;
                    }
                    break;
                case MZT_TRAY_ACT_PLAY_PAUSE:
                    (void)mzt_ipc_play_pause(ipc);
                    break;
                case MZT_TRAY_ACT_NEXT:
                    (void)mzt_ipc_next(ipc);
                    break;
                case MZT_TRAY_ACT_PREV:
                    (void)mzt_ipc_prev(ipc);
                    break;
                case MZT_TRAY_ACT_STOP:
                    (void)mzt_ipc_stop(ipc);
                    break;
                case MZT_TRAY_ACT_QUIT:
                    running = false;
                    stop_runtime_on_quit = true;
                    break;
                case MZT_TRAY_ACT_DETACH_QUIT:
                    running = false;
                    stop_runtime_on_quit = false;
                    break;
                case MZT_TRAY_ACT_NONE:
                default:
                    break;
                }
            }
            /* Registration loss may arrive without a user action. */
            if (running && !window_visible && !mzt_tray_shown(&tray)) {
                window_visible = show_main_window(rnd, win);
                dirty = true;
                if (!window_visible) {
                    running = false;
                    stop_runtime_on_quit = mzt_ipc_owns_runtime(ipc);
                }
            }
            if (running) {
                bool showing = window_visible && (win == NULL || !(SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED));
                mzt_tray_update(&tray, showing, st->tray_always_visible, st->is_playing,
                                st->current_artist, st->current_title);
            }
        }
        if (!running) break;

        if (mzt_native_picker_apply(ui, ipc, win)) dirty = true;
        if (persist_session) mzt_ui_update_session(ui, &window_state, mzt_now_ms(), false);

        ush_geometry_snapshot snap;
        bool drawable = mzt_renderer_begin_frame(rnd, &snap) && window_visible;
        if (mzt_renderer_service_host(rnd)) dirty = true;
        if (mzt_renderer_lost(rnd)) {
            /* A lost device draws nothing more. Go on in a new window at the same place. */
            mzt_ui_cancel_interaction(ui, win);
            ush_drop_batch_cancel(&ui->drop);
            mzt_access_host_withdraw(&access_host);
            capture_window_state(win, &window_state);
            mzt_renderer_set_studio_hooks(rnd, ui, NULL);
            mzt_studio_bridge_destroy(studio);
            const bool recovered = mzt_renderer_recover(rnd, window_state.w, window_state.h);
            studio = recovered ? mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &paths,
                                                          opts.pins_path, false) : NULL;
            if (!studio) {
                win = NULL;
                access_ok = false;
                break;
            }
            mzt_renderer_set_studio_hooks(rnd, ui, studio);
            ui->measure_core = mzt_renderer_measure_core(rnd);
            host = mzt_renderer_host(rnd);
            win = mzt_renderer_window(rnd);
            main_win_id = win != NULL ? SDL_GetWindowID(win) : 0U;
            ui->drop.window_id = main_win_id;
            access_host.window = win;
            if (wake_ctx.event_type != 0U && wake_ctx.event_type != (Uint32)-1)
                mzt_renderer_set_wake_callback(rnd, handle_renderer_wake, &wake_ctx);
            (void)mzt_tray_create(win, false, false);
            apply_window_mode(win, &window_state);
            if (!window_visible) (void)SDL_HideWindow(win);
            mzt_renderer_set_hidden(rnd, !window_visible);
            last_uf = (umber_frame){0};
            dirty = true;
            drawable = mzt_renderer_begin_frame(rnd, &snap) && window_visible;
        }
        if (snap.geometry_gen != cur_geom.geometry_gen) dirty = true;
        if (ush_host_take_cancel_interaction(host) || (!drawable && prev_drawable)) {
            mzt_ui_cancel_interaction(ui, win);
            mzt_studio_bridge_cancel_interaction(studio);
            dirty = true;
        }
        if (drawable && !prev_drawable) dirty = true;
        prev_drawable = drawable;
        if (!drawable || !window_visible) {
            mzt_access_host_withdraw(&access_host);
            (void)mzt_access_host_pump(&access_host);
        }

        bool popout_retry = mzt_studio_bridge_retry_popout(studio);
        if (!window_visible && !popout_retry && !mzt_studio_bridge_popout_open(studio)) {
            struct pollfd pfds[2];
            nfds_t nfds = 0U;
            int ifd = mzt_ipc_fd(ipc);
            int tfd = ush_tray_fd(tray.item);
            if (ifd >= 0) {
                pfds[nfds].fd = ifd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
            if (tfd >= 0) {
                pfds[nfds].fd = tfd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
            if (nfds > 0U) {
                (void)poll(pfds, nfds, 100);
            } else {
                SDL_Delay(50);
            }
            continue;
        }

        if (!drawable) {
            /* Window is occluded or minimized: pause all background ticks and WSI draws
             * so zero FIFO barriers queue while away. Wake immediately on SDL window events. */
            int wait = mzt_access_host_wait_ms(&access_host, popout_retry ? 4 : 50);
            if (wait > 0) have_waited_event = ush_event_wait_coalesced(&waited_event, wait);
            continue;
        }

        double now = mzt_now_ms();
        bool hover_waiting = ui->hover_deadline_ms > 0.0 && !ui->hover_visible;
        if (hover_waiting && now >= ui->hover_deadline_ms) dirty = true;
        int dsd_seconds = mzt_dsd_seconds(st, now);
        if (dsd_seconds != ui->dsd_seconds_drawn) dirty = true;
        const int stop_seconds = mzt_stop_after_seconds(st, now);
        if (stop_seconds != last_stop_seconds) {
            last_stop_seconds = stop_seconds;
            dirty = true;
        }
        if (ready || !interactive) mzt_ui_sync_live_ipc(ui, ipc, now);
        mzt_ui_apply_text_entry(ui, win);
        if (mzt_ui_tick(ui, now)) {
            dirty = true;
        }
        if (mzt_studio_bridge_tick(studio, (uint64_t)now)) {
            dirty = true;
        }
        if (mzt_ui_take_studio_toggle_request(ui)) {
            mzt_studio_bridge_set_active(studio, !mzt_studio_bridge_active(studio));
            mzt_renderer_sync_studio_recording(rnd);
            mzt_studio_bridge_sync(studio, ui, rnd, vp_wi, vp_hi);
            dirty = true;
        }
        if (mzt_ui_take_pin_arm_request(ui)) {
            if (mzt_studio_bridge_toggle_pins_for_ui(studio, ui, win)) {
                dirty = true;
            }
        }

        if (st->state_version != last_state_ver) {
            last_state_ver = st->state_version;
            dirty = true;
        }

        /* Dual-mode pacing:
         * - Active mode (smooth scroll, drag, flash, or dirty input): run at full display refresh_hz.
         * - Idle playback: redraw while visible when the seekbar moves half a physical pixel or the
         *   elapsed time label changes, dropping back to 250 ms when occluded, minimized, paused,
         *   or in reduced-motion mode. */
        bool animating = mzt_ui_needs_continuous_frames(ui) ||
                         mzt_studio_bridge_is_animating(studio, (uint64_t)now);
        if (animating) {
            dirty = true;
        }
        double play_interval_ms = 250.0;
        if (st->conn == MZT_CONN_CONNECTED && st->is_playing && st->has_timebase) {
            SDL_WindowFlags wf = win != NULL ? SDL_GetWindowFlags(win) : 0U;
            bool occluded = !window_visible ||
                            (wf & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) != 0U;
            if (!occluded && !ui->system_reduced_motion) {
                double frame_ms = (refresh_hz >= 24.0 && refresh_hz <= 480.0) ? (1000.0 / refresh_hz) : 16.6667;
                if (frame_ms > 50.0) frame_ms = 50.0;
                double pscale = (isfinite(snap.scale_x) && snap.scale_x > 0.0f) ? (double)snap.scale_x : 1.0;
                double seek_px = ui->has_last_seek_box ? ((double)ui->last_seek_box.width * pscale) : 0.0;
                double dur_ms = st->tb_duration_ms > 0 ? (double)st->tb_duration_ms : (st->duration_sec * 1000.0);
                double rate = st->tb_rate > 0.0 ? st->tb_rate : 1.0;
                double drawn_sec = mzt_ipc_interpolated_elapsed_sec(st, last_play_tick_ms);
                play_interval_ms = mzt_playback_redraw_ms(drawn_sec, dur_ms, rate, seek_px, frame_ms);
            }
        }
        if (st->conn == MZT_CONN_CONNECTED && st->is_playing) {
            if (st->has_timebase) {
                if (!dirty && (now - last_play_tick_ms) >= play_interval_ms) {
                    last_play_tick_ms = now;
                    dirty = true;
                }
            } else if ((now - last_status_poll_ms) >= 500.0) {
                last_status_poll_ms = now;
                mzt_ipc_fetch_status(ipc);
            }
        }
        bool caret_focused = mzt_ui_has_focused_text_input(ui);
        if (!dirty && caret_focused && (now - last_caret_tick_ms) >= 250.0) {
            last_caret_tick_ms = now;
            dirty = true;
        }

        if (dirty) {
            double frame_start_ms = mzt_now_ms();
            umber_frame uf = {0};
            bool meaningful = meaningful_frame(ui, st);
            if (opts.startup_probe)
                meaningful = ready && st->lib_tracks_received && !st->lib_tracks_loading &&
                             !st->read_failures[MZT_READ_SCOPE_TRACKS].failed_request;
            cur_geom = snap;
            if (snap.logical_w > 0 && snap.logical_h > 0) {
                win_w = snap.logical_w;
                win_h = snap.logical_h;
            }
            float ts = (isfinite(snap.text_scale) && snap.text_scale > 0.0f) ? snap.text_scale : 1.0f;
            float vp_w = (isfinite(snap.viewport_w) && snap.viewport_w > 0.0f) ? snap.viewport_w : (float)win_w;
            float vp_h = (isfinite(snap.viewport_h) && snap.viewport_h > 0.0f) ? snap.viewport_h : (float)win_h;
            vp_wi = (int)lroundf(vp_w);
            vp_hi = (int)lroundf(vp_h);
            mzt_ui_set_scale(ui, ts, ts);

            umber_studio_layout slay;
            mzt_studio_bridge_compute_layout(studio, vp_wi, vp_hi, &slay);
            float app_w = slay.is_framed
                ? (slay.canvas_rect.w > 1.0f ? slay.canvas_rect.w : vp_w)
                : vp_w;
            float app_h = slay.is_framed
                ? (slay.canvas_rect.h > 1.0f ? slay.canvas_rect.h : vp_h)
                : vp_h;
            bool draw_busy = false;
            if (mzt_ui_build_frame_viewport(ui, app_w, app_h, st, rnd, &uf)) {
                mzt_icon_bank_end_frame(&ui->icon_bank);
                /* Renderer retirement can wake the loop well before the next display frame. */
                if (ui->marquees.frame) {
                    uint64_t next = ui->marquees.now_ns + (uint64_t)(1e9 / refresh_hz);
                    if (!ui->marquees.deadline_ns || next < ui->marquees.deadline_ns)
                        ui->marquees.deadline_ns = next;
                }
                if (slay.is_framed) {
                    mzt_ui_offset_frame(ui, &uf, slay.canvas_rect.x, slay.canvas_rect.y);
                }
                if (mzt_studio_bridge_has_overlay(studio)) {
                    mzt_studio_bridge_sync(studio, ui, rnd, vp_wi, vp_hi);
                }
                (void)mzt_studio_bridge_process_pending_shot(studio, ui, rnd, &uf);
                (void)mzt_studio_bridge_update_thumb(studio, ui, rnd, &uf, vp_wi, vp_hi);
                ush_host_stats before;
                if (opts.startup_probe && (!win || !mzt_renderer_host_stats(rnd, &before))) {
                    fprintf(stderr, "Startup probe requires an interactive presentation host\n");
                    break;
                }
                bool trace = ui->icon_bank.trace_enabled && win && !offscreen_only &&
                             !headless_video_driver(SDL_GetCurrentVideoDriver());
                uint64_t submissions = trace ? mzt_renderer_window_submissions(rnd) : 0;
                bool submitted = mzt_renderer_draw_for_geometry(rnd, &uf, &snap, false, meaningful);
                bool trace_now = trace && submitted && mzt_renderer_window_submissions(rnd) > submissions;
                if (opts.startup_probe) {
                    if (!submitted || !probe_presented(host, before.presented_frames)) {
                        fprintf(stderr, "Startup frame was not presented\n");
                        break;
                    }
                    double presented = mzt_now_ms();
                    if (!probe.first_frame) probe.first_frame = presented;
                    if (meaningful && !probe.meaningful) {
                        probe.meaningful = presented;
                        if (opts.probe_input) {
                            SDL_Event motion = {.motion = {.type = SDL_EVENT_MOUSE_MOTION,
                                .windowID = main_win_id, .which = probe_mouse,
                                .x = ui->mouse_x < app_w / 2 ? (float)win_w * 0.75f : (float)win_w * 0.25f,
                                .y = (float)win_h * 0.5f}};
                            if (!SDL_PushEvent(&motion)) break;
                        }
                    }
                }
                draw_busy = mzt_renderer_last_was_busy(rnd);
                mzt_desktop_frame(mzt_ui_get_view(ui), submitted && !draw_busy && meaningful);
                last_uf = uf;
                bool want_access_pub = submitted && !draw_busy;
                int pub_w = (int)lroundf(app_w);
                int pub_h = (int)lroundf(app_h);
                int pub_ox = slay.is_framed ? (int)lroundf(slay.canvas_rect.x) : 0;
                int pub_oy = slay.is_framed ? (int)lroundf(slay.canvas_rect.y) : 0;
                bool pub_rest = meaningful && !mzt_ui_needs_continuous_frames(ui) &&
                                !mzt_ui_has_pending_async_work(ui);
                if (mzt_renderer_studio_ready(rnd)) {
                    if (trace_now) {
                        mzt_icon_bank_trace_submission(&ui->icon_bank, &uf, snap.pixel_w, snap.pixel_h);
                    }
                    if (want_access_pub) {
                        mzt_access_host_publish(&access_host, st, pub_w, pub_h, pub_ox, pub_oy, pub_rest);
                    } else {
                        mzt_access_host_withdraw(&access_host);
                    }
                    mzt_ui_post_draw_scrub(ui);
                    mzt_studio_bridge_draw_popout(studio);
                } else {
                    if (!want_access_pub) {
                        mzt_access_host_withdraw(&access_host);
                    }
                    pending_trace = trace_now;
                    pending_pixel_w = snap.pixel_w;
                    pending_pixel_h = snap.pixel_h;
                    pending_access_publish = want_access_pub;
                    pending_app_w = pub_w;
                    pending_app_h = pub_h;
                    pending_off_x = pub_ox;
                    pending_off_y = pub_oy;
                    pending_at_rest = pub_rest;
                    post_draw_pending = true;
                }
                if (!vk_kicked) {
                    vk_kicked = true;
                    if (opts.timing) print_timings(rnd, opts.backend);
                    if (opts.backend == MZT_BACKEND_AUTO) {
                        mzt_renderer_start_async_vulkan(rnd);
                    }
                }
            } else {
                mzt_access_host_withdraw(&access_host);
            }
            double frame_end_ms = mzt_now_ms();
            if (st->is_playing) last_play_tick_ms = frame_end_ms;
            if (post_draw_pending) {
                dirty = false;
                continue;
            }
            if (!mzt_renderer_uses_render_thread(rnd) &&
                (draw_busy || mzt_renderer_has_pending_retry(rnd))) {
                /* Keep dirty on direct WSI busy-skip and back off 4 ms until presented. */
                dirty = true;
                have_waited_event = ush_event_wait_coalesced(&waited_event, 4);
            } else {
                dirty = false;
            }

            /* Active animation pacing when submission does not block on synchronous vblank
             * (CPU, mailbox, or non-blocking render-thread FIFO submission). */
            bool still_anim = mzt_ui_needs_continuous_frames(ui) ||
                              mzt_studio_bridge_is_animating(studio, (uint64_t)frame_end_ms);
            if (!dirty && still_anim &&
                (!mzt_renderer_is_wsi_vsync(rnd) || mzt_renderer_uses_render_thread(rnd))) {
                double budget_ms = 1000.0 / refresh_hz;
                double remain_ms = budget_ms - (frame_end_ms - frame_start_ms);
                if (remain_ms >= 1.0) {
                    int wait_ms = (int)floor(fmin(remain_ms, (double)INT_MAX));
                    if (wait_ms > 0) have_waited_event = ush_event_wait_coalesced(&waited_event, wait_ms);
                } else if (remain_ms > 0.15) {
                    SDL_DelayNS((Uint64)(remain_ms * 1000000.0));
                }
            }
        } else {
            int idle_wait_ms = 250;
            if (popout_retry || mzt_renderer_has_pending_retry(rnd)) {
                idle_wait_ms = 4;
            } else if (ui->art_sync_dirty ||
                       (!ui->icon_bank.ready_event && mzt_icon_bank_has_pending(&ui->icon_bank))) {
                idle_wait_ms = 8;
            } else if (mzt_renderer_handoff_pending(rnd)) {
                idle_wait_ms = 16;
            } else {
                if (st->conn == MZT_CONN_CONNECTED && st->is_playing) {
                    double next_play_ms = play_interval_ms - (now - last_play_tick_ms);
                    int pw = (int)ceil(next_play_ms);
                    /* This wait does not see runtime replies, so it stays short between frames. */
                    int max_pw = (int)ceil(fmin(play_interval_ms, 50.0));
                    if (pw < 1) pw = 1;
                    if (pw > max_pw) pw = max_pw;
                    if (pw < idle_wait_ms) idle_wait_ms = pw;
                }
                if (caret_focused) {
                    double next_caret_ms = 250.0 - (now - last_caret_tick_ms);
                    int cw = (int)ceil(next_caret_ms);
                    if (cw < 16) cw = 16;
                    if (cw > 100) cw = 100;
                    if (cw < idle_wait_ms) idle_wait_ms = cw;
                }
            }
            if (hover_waiting) {
                int until_hover = (int)fmin(250.0, fmax(1.0, ceil(ui->hover_deadline_ms - now)));
                if (until_hover < idle_wait_ms) idle_wait_ms = until_hover;
            }
            if (dsd_seconds > 0) {
                double next_second = (double)st->dsd_deadline_ms - (double)(dsd_seconds - 1) * 1000.0;
                int until_second = (int)fmin(250.0, fmax(1.0, ceil(next_second - now)));
                if (until_second < idle_wait_ms) idle_wait_ms = until_second;
            }
            /* SDL waits do not wake for runtime socket input. */
            if ((attaching || (now - mzt_renderer_timings(rnd)->ipc_ready_ms < 4000.0 &&
                mzt_ui_get_view(ui) == MZT_VIEW_LIBRARY &&
                (st->lib_tracks_loading || st->lib_artists_loading || st->lib_albums_loading))) &&
                idle_wait_ms > 8) idle_wait_ms = 8;
            idle_wait_ms = mzt_marquee_wait_ms(ui, idle_wait_ms);
            idle_wait_ms = mzt_skel_wait_ms(ui, idle_wait_ms);
            idle_wait_ms = mzt_prefetch_wait_ms(ui, idle_wait_ms);
            idle_wait_ms = mzt_studio_bridge_wait_ms(studio, (uint64_t)now, idle_wait_ms);
            idle_wait_ms = mzt_access_host_wait_ms(&access_host, idle_wait_ms);
            if (idle_wait_ms > 0) have_waited_event = ush_event_wait_coalesced(&waited_event, idle_wait_ms);
        }
    }

    mzt_access_host_close(&access_host);
    /* Retire wake callback synchronously before leaving wake_ctx scope or destroying host. */
    mzt_renderer_set_wake_callback(rnd, NULL, NULL);
    if (opts.verbose) {
        ush_host_stats hst;
        if (mzt_renderer_host_stats(rnd, &hst)) {
            char ts_buf[24];
            mzt_format_wall_ts(ts_buf);
            ush_geometry_snapshot fg = mzt_renderer_geometry(rnd);
            fprintf(stderr,
                    "[%s] shutdown: presented=%llu busy_skips=%llu stale_drops=%llu "
                    "present_wait_calls=%llu present_wait_timeouts=%llu "
                    "transient_skips=%llu worker_failed=%d image_upload_errors=%llu retired_image_ops=%llu "
                    "text_scale=%.4f governor=%s\n",
                    ts_buf,
                    (unsigned long long)hst.presented_frames,
                    (unsigned long long)hst.busy_skips,
                    (unsigned long long)hst.stale_frame_drops,
                    (unsigned long long)hst.present_wait_calls,
                    (unsigned long long)hst.present_wait_timeouts,
                    (unsigned long long)hst.transient_skips,
                    hst.worker_failed,
                    (unsigned long long)hst.image_upload_errors,
                    (unsigned long long)hst.retired_image_ops,
                    (double)fg.text_scale,
                    mzt_renderer_governor_enabled(rnd) ? "on" : "off");
            fflush(stderr);
        }
    }
    pthread_mutex_lock(&picker.lock);
    picker.event = 0U;
    pthread_mutex_unlock(&picker.lock);
    if (persist_session) {
        capture_window_state(win, &window_state);
        mzt_ui_update_session(ui, &window_state, mzt_now_ms(), true);
    }
    if (opts.timing) print_timings(rnd, opts.backend);
    bool owned = mzt_ipc_owns_runtime(ipc);
    if (opts.startup_probe) stop_runtime_on_quit = owned;
    if (stop_runtime_on_quit && !mzt_ipc_shutdown_runtime(ipc, 4500)) access_ok = false;
    if (portal != NULL) ush_portal_close(portal);
    ush_tray_close(tray.item);
    mzt_ipc_destroy(ipc);
    mzt_studio_bridge_destroy(studio);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(rnd);
    mzt_desktop_finish(access_ok && (!opts.startup_probe || probe.complete) ? 0 : 1);
    if (opts.startup_probe) {
        if (!access_ok || !probe.complete) return 1;
        print_probe(&probe, exec_start_ms, !owned);
    }
    return access_ok ? 0 : 1;
}

int main(int argc, char **argv) {
    double start = mzt_now_ms();
    cli_opts opts;
    int result = parse_args(argc, argv, &opts) ? run_desktop(opts, start) : 2;
    if (opts.startup_probe && result != 0)
        puts("{\"ok\":false,\"error\":\"Startup probe failed\",\"phases\":[]}");
    return result;
}
