#include "now_picker.h"
#include "now_canvas.h"
#include "now_library.h"

#include <gw_program.h>
#include <umber/studio.h>

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PAGE = MZT_NOW_CANVAS_THUMBNAILS,
    PREVIEW_WIDTH = 416,
    PREVIEW_HEIGHT = 234,
    PRINT = 128,
};

typedef struct batch {
    usp_program *programs[PAGE];
    uint64_t generation;
    int scale;
} batch;

typedef struct preview {
    uint8_t *rgba;
    bool ready;
} preview;

typedef struct gallery {
    SDL_Thread *thread;
    SDL_Mutex *mutex;
    SDL_Condition *wake;
    batch pending;
    preview results[PAGE];
    bool stop, queued;
} gallery;

typedef enum command {
    DESIGN,
    QUALITY_AUTO,
    QUALITY_FULL,
    QUALITY_75,
    QUALITY_50,
    IMPORT,
    EXPORT,
    RELOAD,
    COPY,
    PREVIOUS,
    NEXT,
    DONE,
    PATH,
    INSTALL,
    CANCEL,
} command;

typedef struct button {
    const char *id, *name, *caption;
    float scale;
} button;

static const button buttons[] = {
    [DESIGN] = {0},
    [QUALITY_AUTO] = {.id = "now/quality[auto]", .name = "Automatic render quality", .caption = "Auto"},
    [QUALITY_FULL] = {.id = "now/quality[full]", .name = "Full render quality", .caption = "Full", .scale = 1.f},
    [QUALITY_75] = {.id = "now/quality[75]", .name = "75% render quality", .caption = "75%", .scale = .75f},
    [QUALITY_50] = {.id = "now/quality[50]", .name = "50% render quality", .caption = "50%", .scale = .5f},
    [IMPORT] = {.id = "now/import", .name = "Import a design", .caption = "Import"},
    [EXPORT] = {.id = "now/export", .name = "Export active design as a new variant", .caption = "Export variant"},
    [RELOAD] = {.id = "now/reload", .name = "Reload from disk", .caption = "Reload"},
    [COPY] = {.id = "now/copy", .name = "Copy export path", .caption = "Copy path"},
    [PREVIOUS] = {.id = "now/design-previous", .name = "Previous designs", .caption = "‹"},
    [NEXT] = {.id = "now/design-next", .name = "Next designs", .caption = "›"},
    [DONE] = {.id = "now/done", .name = "Close designs", .caption = "Done"},
    [PATH] = {.id = "now/path", .name = "Package path"},
    [INSTALL] = {.id = "now/install", .name = "Install and select design", .caption = "Install"},
    [CANCEL] = {.id = "now/cancel", .name = "Cancel import", .caption = "Cancel"},
};
static_assert(SDL_arraysize(buttons) == CANCEL + 1, "picker button definitions");
static_assert(PAGE + DONE - QUALITY_AUTO + 1 <= MZT_NOW_PICKER_MAX, "picker control capacity");

typedef struct placement {
    gw_box panel, quality, message, pager, hint;
    float d, inset, caption, header;
    int width, height, columns;
    bool narrow;
} placement;

typedef struct press {
    SDL_MouseID mouse;
    SDL_TouchID touch;
    SDL_FingerID finger;
    int item;
    bool active, direct;
} press;

typedef struct path_field {
    char value[4096];
    size_t cursor;
    bool open, replace, started;
} path_field;

struct mzt_now_picker {
    SDL_Window *window;
    gw_view *view;
    mzt_now_library *lib;
    gallery worker;
    int preview_scale, loaded[PAGE];
    bool unavailable[PAGE];
    mzt_now_picker_control controls[MZT_NOW_PICKER_MAX];
    command actions[MZT_NOW_PICKER_MAX], quality;
    int count, focus, hover;
    uint64_t revision, drawn_revision;
    size_t page;
    placement ui;
    press held;
    path_field input;
    char status[MZT_NOW_PICKER_STATUS], detail[MZT_NOW_PICKER_STATUS];
    bool active, error, exported;
    char labels[PAGE][USP_PACKAGE_TITLE_MAX + 8];
};

/* The gallery uses an invented record and palette. No playback metadata or
   artwork crosses into the preview thread. */
static void cover(uint8_t *rgba, int variant) {
    uint32_t seed = (uint32_t)variant + 1;
    for (int j = 0; j < PRINT; ++j) {
        for (int i = 0; i < PRINT; ++i) {
            float x = ((float)i + .5f) / (float)PRINT, y = ((float)j + .5f) / (float)PRINT;
            float center = .61f + .19f * sinf(4 * (float)variant);
            float sun = hypotf(x - center, y - .46f);
            float light = fmaxf(0, 1 - 1.7f * sun);
            float r = 22 + 153 * y + 165 * light, g = 32 + 40 * y + 131 * light, b = 86 + 44 * y + 12 * light;
            if (sun < .187f) {
                r = 255;
                g = 251 - 195 * (y - .27f);
                b = 188 - 315 * (y - .27f);
            }
            for (int layer = 0; layer < 4; ++layer) {
                float t = (float)layer, pos = x + .24f * t + (float)variant;
                float ridge = .54f + .074f * t + .08f * sinf(7 * pos) + .02f * cosf(18 * pos) + .01f * sinf(54 * pos);
                if (y > ridge) {
                    r = 149 - 42 * t;
                    g = 65 - 15 * t;
                    b = 98 - 17 * t;
                }
            }
            seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
            float grain = (float)(seed >> 28) - 8;
            if (y > .733f) {
                float wave = .33f + .13f * sinf(y * 287 + .1f * grain) + .3f * cosf(y * 143);
                float reflection = fmaxf(0, 1 - 4 * fabsf(x - center)) * (1 - (y - .73f) * 3) * (1 + wave);
                r = 18 + 222 * reflection + 15 * wave;
                g = 23 + 109 * reflection + 11 * wave;
                b = 51 + 44 * reflection + 13 * wave;
            }
            rgba[variant % 3] = (uint8_t)SDL_clamp(r + grain, 0, 255);
            rgba[(variant + 1) % 3] = (uint8_t)SDL_clamp(g + grain, 0, 255);
            rgba[(variant + 2) % 3] = (uint8_t)SDL_clamp(b + grain, 0, 255);
            rgba[3] = 255;
            rgba += 4;
        }
    }
}

static void fixture(gw_frame *frame, uint8_t art[GW_TRACKS][PRINT * PRINT * 4]) {
    static const char *const titles[] = {"Sunward", "Afterglow", "North", "Orbit", "Sky", "Tides"};
    static_assert(SDL_arraysize(titles) == GW_TRACKS, "preview tracks");
    *frame = (gw_frame){
        .count = GW_TRACKS,
        .epoch = 1,
        .revision = 1,
        .elapsed = 102,
        .duration = 239,
        .volume = .75f,
        .connected = true,
        .playing = true,
        .can_like = true,
        .can_seek = true,
        .can_volume = true,
    };
    for (int i = 0; i < GW_TRACKS; ++i) {
        cover(art[i], i);
        gw_track *t = &frame->tracks[i];
        SDL_strlcpy(t->title, titles[i], sizeof t->title);
        SDL_strlcpy(t->id, titles[i], sizeof t->id);
        SDL_strlcpy(t->artist, "Aster", sizeof t->artist);
        SDL_strlcpy(t->album, "Coastlines", sizeof t->album);
        t->image_revision = 1;
        t->width = PRINT;
        t->height = PRINT;
        t->rgba = art[i];
    }
    for (int i = 0; i < GW_BANDS; ++i) {
        frame->bands[i] = .48f + .29f * sinf((float)i);
    }
}

static uint8_t *render(gw_view *view, const gw_frame *frame, const usp_program *program, int scale) {
    if (!view || !program || !gw_activate(view, program, NULL)) {
        return NULL;
    }
    int width = scale * PREVIEW_WIDTH, height = scale * PREVIEW_HEIGHT;
    uint8_t *pixels = malloc((size_t)width * (size_t)height * 4);
    if (pixels && (!gw_draw(view, frame, width, height, 3.4, pixels) || gw_fault(view))) {
        free(pixels);
        return NULL;
    }
    return pixels;
}

static int SDLCALL paint_gallery(void *data) {
    gallery *g = data;
    uint8_t (*art)[PRINT * PRINT * 4] = malloc(sizeof(*art) * GW_TRACKS);
    if (!art) {
        return 0;
    }
    gw_frame frame;
    fixture(&frame, art);
    SDL_LockMutex(g->mutex);
    while (!g->stop) {
        if (!g->queued) {
            SDL_WaitCondition(g->wake, g->mutex);
            continue;
        }
        batch work = g->pending;
        memset(g->pending.programs, 0, sizeof g->pending.programs);
        g->queued = false;
        SDL_UnlockMutex(g->mutex);

        gw_view *view = gw_open(NULL, GW_GLASS, false, true);
        bool obsolete = false;
        for (int i = 0; i < PAGE; ++i) {
            if (work.programs[i] && !obsolete) {
                uint8_t *pixels = render(view, &frame, work.programs[i], work.scale);
                SDL_LockMutex(g->mutex);
                obsolete = g->stop || g->pending.generation != work.generation;
                if (obsolete) {
                    free(pixels);
                } else {
                    g->results[i] = (preview){.rgba = pixels, .ready = true};
                }
                SDL_UnlockMutex(g->mutex);
            }
            free(work.programs[i]);
        }
        gw_close(view);
        SDL_LockMutex(g->mutex);
    }
    SDL_UnlockMutex(g->mutex);
    free(art);
    return 0;
}

static void cancel_previews(mzt_now_picker *p) {
    gallery *g = &p->worker;
    if (g->thread) {
        SDL_LockMutex(g->mutex);
        ++g->pending.generation;
        g->queued = false;
        for (int i = 0; i < PAGE; ++i) {
            free(g->pending.programs[i]);
            g->pending.programs[i] = NULL;
            free(g->results[i].rgba);
            g->results[i] = (preview){0};
        }
        SDL_UnlockMutex(g->mutex);
    }
    p->preview_scale = 0;
}

static void reset_gallery(mzt_now_picker *p) {
    cancel_previews(p);
    memset(p->loaded, 0, sizeof p->loaded);
    memset(p->unavailable, 0, sizeof p->unavailable);
}

static void request_gallery(mzt_now_picker *p, int scale) {
    gallery *g = &p->worker;
    p->preview_scale = scale;
    if (!g->thread && g->mutex && g->wake) {
        g->thread = SDL_CreateThread(paint_gallery, "design previews", g);
    }
    batch next = {.scale = scale};
    for (int i = 0; i < PAGE; ++i) {
        size_t index = p->page * PAGE + (size_t)i;
        if (index >= mzt_now_library_count(p->lib)) {
            break;
        }
        const usp_program *src = g->thread ? mzt_now_library_preview(p->lib, index) : NULL;
        if (src) {
            next.programs[i] = malloc(sizeof *src);
            if (next.programs[i]) {
                *next.programs[i] = *src;
                continue;
            }
        }
        p->unavailable[i] = true;
    }
    if (g->thread) {
        SDL_LockMutex(g->mutex);
        next.generation = g->pending.generation;
        g->pending = next;
        g->queued = true;
        SDL_SignalCondition(g->wake);
        SDL_UnlockMutex(g->mutex);
    }
}

static void previews(mzt_now_picker *p, const umber_studio_canvas_ops *ops) {
    /* A larger display keeps the current thumbnails until sharper ones arrive. */
    int scale = p->controls[0].rect.w > 560 ? 2 : 1;
    if (p->preview_scale < scale) {
        cancel_previews(p);
        request_gallery(p, scale);
    }
    gallery *g = &p->worker;
    if (!g->thread) {
        return;
    }
    preview results[PAGE];
    SDL_LockMutex(g->mutex);
    memcpy(results, g->results, sizeof results);
    memset(g->results, 0, sizeof g->results);
    SDL_UnlockMutex(g->mutex);
    for (int i = 0; i < PAGE; ++i) {
        if (results[i].ready) {
            uint8_t *rgba = results[i].rgba;
            int width = PREVIEW_WIDTH * p->preview_scale, height = PREVIEW_HEIGHT * p->preview_scale;
            if (rgba && mzt_now_canvas_upload(ops, (uint32_t)i + 1, width, height, rgba)) {
                p->loaded[i] = p->preview_scale;
            }
            p->unavailable[i] = !p->loaded[i];
            free(rgba);
        }
    }
}

static size_t pages(const mzt_now_picker *p) {
    return (mzt_now_library_count(p->lib) + PAGE - 1) / PAGE;
}

static gw_box box(const placement *ui, float x, float y, float w, float h) {
    return (gw_box){ui->panel.x + x * ui->d, ui->panel.y + y * ui->d, w * ui->d, h * ui->d};
}

static void panel(placement *ui, float w, float h) {
    float x = ((float)ui->width - w * ui->d) / 2;
    float y = ((float)ui->height - h * ui->d) / 2;
    ui->panel = (gw_box){x, y, w * ui->d, h * ui->d};
}

static mzt_now_picker_control *add(mzt_now_picker *p, command action, gw_box rect) {
    assert(p->count < MZT_NOW_PICKER_MAX);
    int index = p->count++;
    p->actions[index] = action;
    mzt_now_picker_control *c = &p->controls[index];
    *c = (mzt_now_picker_control){
        .rect = rect,
        .focused = p->focus == index,
        .entry = action == PATH,
        .selectable = action <= QUALITY_50,
        .selected = action == p->quality,
    };
    if (action != DESIGN) {
        SDL_strlcpy(c->id, buttons[action].id, sizeof c->id);
        SDL_strlcpy(c->name, buttons[action].name, sizeof c->name);
    }
    return c;
}

static void import_layout(mzt_now_picker *p) {
    placement *ui = &p->ui;
    float w = fminf(596, (float)ui->width / ui->d - 20);
    panel(ui, w, 268);
    ui->inset = 20;
    add(p, PATH, box(ui, 20, 98, w - 40, 48));
    ui->message = box(ui, 20, 148, w - 40, 52);
    add(p, INSTALL, box(ui, w - 122, 202, 102, 44));
    add(p, CANCEL, box(ui, w - 230, 202, 98, 44));
}

static void toolbar(mzt_now_picker *p, float w, float top) {
    placement *ui = &p->ui;
    float pad = ui->inset;
    float width = w - pad * 2;
    float segment = ui->narrow ? width / 4 : 69;
    float y = top + (ui->narrow ? 31 : 14);
    float x = w - pad - 4 * segment;
    ui->quality = ui->narrow ? box(ui, pad, y - 29, width, 24) : box(ui, pad, y, x - pad - 10, 42);
    for (int i = 0; i < 4; ++i) {
        add(p, (command)(QUALITY_AUTO + i), box(ui, x + (float)i * segment, y, segment, 42));
    }
    y += 69;
    float button_width = ui->narrow ? (width - 16) * .29f : 90;
    float variant_width = ui->narrow ? width - 16 - 2 * button_width : 142;
    add(p, IMPORT, box(ui, pad, y, button_width, 42));
    add(p, EXPORT, box(ui, pad + button_width + 8, y, variant_width, 42));
    add(p, RELOAD, box(ui, pad + button_width + variant_width + 16, y, button_width, 42));
    ui->hint = ui->narrow ? box(ui, pad, y + 88, width, 19) : box(ui, pad + 350, y, width - 350, 42);
    ui->message = box(ui, pad, y + 45, width - (p->exported ? 110 : 0), 44);
    if (p->exported) {
        add(p, COPY, box(ui, w - pad - 100, y + 49, 100, 36));
    }
}

static void gallery_layout(mzt_now_picker *p, bool strip) {
    placement *ui = &p->ui;
    float width = (float)ui->width / ui->d;
    float height = (float)ui->height / ui->d;
    bool narrow = width < 588;
    ui->narrow = narrow;
    ui->columns = strip ? 4 : 2;
    float columns = (float)ui->columns, rows = (float)PAGE / columns;
    float pad = narrow ? 14 : 21;
    float header = strip ? 64 : narrow ? 68 : 76;
    float footer = narrow ? 216 : 174;
    float page_row = narrow && pages(p) > 1 ? 46 : 0;
    float gap = narrow ? 9 : 14;
    float caption = narrow ? 34 : 40;
    float margin = strip ? 24 : SDL_clamp(height - 624, 24, 70);
    float max_h = (height - margin - header - footer - page_row - (rows - 1) * gap) / rows;
    float max_w = (fminf(width - 20, strip ? 1080 : 852) - 2 * pad - (columns - 1) * gap) / columns;
    float cw = fminf(max_w, (max_h - caption - 6) * 16 / 9 + 12);
    float ch = (cw - 12) * 9 / 16 + caption + 6;
    float w = 2 * pad + columns * cw + (columns - 1) * gap;
    float top = header + rows * ch + (rows - 1) * gap;
    panel(ui, w, top + page_row + footer);
    ui->inset = pad;
    ui->caption = caption;
    ui->header = header;
    size_t remaining = mzt_now_library_count(p->lib) - p->page * PAGE;
    int visible = remaining < PAGE ? (int)remaining : PAGE;
    if (visible == 1 && !strip) {
        cw = fminf(w - 2 * pad, cw * 1.5f);
        ch = (cw - 12) * 9 / 16 + caption + 6;
    }
    if (visible <= ui->columns) {
        header += (top - header - ch) / 2;
    }
    for (int i = 0; i < PAGE; ++i) {
        size_t index = p->page * PAGE + (size_t)i;
        const mzt_now_design *entry = mzt_now_library_entry(p->lib, index);
        if (!entry) {
            break;
        }
        int last = visible - (i / ui->columns) * ui->columns;
        float cells = (float)(last < ui->columns ? last : ui->columns);
        float left = (w - cells * cw - (cells - 1) * gap) / 2;
        float x = left + (float)(i % ui->columns) * (cw + gap);
        float y = header + (float)(i / ui->columns) * (ch + gap);
        mzt_now_picker_control *c = add(p, DESIGN, box(ui, x, y, cw, ch));
        int len = snprintf(c->id, sizeof c->id, "now/design[%s]", entry->id);
        if (len < 0 || (size_t)len >= sizeof c->id) {
            --p->count;
            break;
        }
        SDL_strlcpy(c->name, entry->name, sizeof c->name);
        c->selected = index == mzt_now_library_current(p->lib);
    }
    toolbar(p, w, top + page_row);
    float button_y = (ui->header - 42) / 2;
    if (pages(p) > 1) {
        float x = narrow ? (w - 160) / 2 : w - pad - 257;
        float y = narrow ? top + 5 : button_y;
        add(p, PREVIOUS, box(ui, x, y, 42, 42));
        ui->pager = box(ui, x + 42, y, 76, 42);
        add(p, NEXT, box(ui, x + 118, y, 42, 42));
    }
    add(p, DONE, box(ui, w - pad - 76, button_y, 76, 42));
}

static void layout(mzt_now_picker *p) {
    const gw_layout *scene = gw_controls(p->view);
    float width = scene->width, height = scene->height;
    float display = p->window ? SDL_GetWindowDisplayScale(p->window) : 1;
    float scale = fmaxf(fmaxf(1, display), fminf(width / 1480, height / 900));
    bool strip = width >= 1.65f * height && height < 548 * scale;
    float fit = fminf(width / (strip ? 680 : 344), height / (strip ? 402 : 648));
    float d = fminf(fit, scale);
    p->held = (press){0};
    p->hover = -1;
    p->count = 0;
    memset(p->labels, 0, sizeof p->labels);
    ++p->revision;
    p->ui = (placement){.width = (int)width, .height = (int)height, .d = d};
    if (d <= 0) {
        return;
    }
    if (p->input.open) {
        import_layout(p);
    } else {
        gallery_layout(p, strip);
    }
    if (p->count && p->focus >= p->count) {
        p->focus = p->count - 1;
        p->controls[p->focus].focused = true;
    }
}

static void focus(mzt_now_picker *p, int item) {
    if (item >= 0 && item < p->count) {
        if (p->focus != item) {
            ++p->revision;
        }
        p->focus = item;
        for (int i = 0; i < p->count; ++i) {
            p->controls[i].focused = i == item;
        }
    }
}

static void show(mzt_now_picker *p, size_t page, int item) {
    if (p->page != page) {
        reset_gallery(p);
        p->page = page;
    }
    p->focus = item;
    layout(p);
}

static void show_current(mzt_now_picker *p) {
    size_t current = mzt_now_library_current(p->lib);
    show(p, current / PAGE, (int)(current % PAGE));
}

static void flip(mzt_now_picker *p, bool forward) {
    size_t n = pages(p);
    if (n > 1) {
        show(p, (p->page + (forward ? 1 : n - 1)) % n, 0);
    }
}

static void close_path(mzt_now_picker *p) {
    if (p->input.started) {
        SDL_StopTextInput(p->window);
    }
    p->input = (path_field){0};
}

mzt_now_picker *mzt_now_picker_create(SDL_Window *win, gw_view *view, mzt_now_library *lib) {
    if (!view || !lib) {
        return NULL;
    }
    mzt_now_picker *p = calloc(1, sizeof *p);
    if (p) {
        p->window = win;
        p->view = view;
        p->lib = lib;
        p->quality = QUALITY_AUTO;
        p->worker.mutex = SDL_CreateMutex();
        p->worker.wake = SDL_CreateCondition();
    }
    return p;
}

void mzt_now_picker_cancel(mzt_now_picker *p) {
    if (p && p->active) {
        close_path(p);
        p->active = false;
        p->count = 0;
        p->held = (press){0};
        reset_gallery(p);
        gw_cancel_input(p->view);
    }
}

void mzt_now_picker_destroy(mzt_now_picker *p) {
    if (p) {
        mzt_now_picker_cancel(p);
        gallery *g = &p->worker;
        if (g->thread) {
            SDL_LockMutex(g->mutex);
            g->stop = true;
            SDL_SignalCondition(g->wake);
            SDL_UnlockMutex(g->mutex);
            SDL_WaitThread(g->thread, NULL);
        }
        if (g->wake) {
            SDL_DestroyCondition(g->wake);
        }
        if (g->mutex) {
            SDL_DestroyMutex(g->mutex);
        }
        free(p);
    }
}

bool mzt_now_picker_active(const mzt_now_picker *p) {
    return p && p->active;
}

static void message(mzt_now_picker *p, const char *status, bool error) {
    p->error = error;
    p->exported = false;
    p->detail[0] = 0;
    SDL_utf8strlcpy(p->status, status, sizeof p->status);
    ++p->revision;
}

void mzt_now_picker_open(mzt_now_picker *p) {
    if (p && !p->active) {
        gw_cancel_input(p->view);
        p->active = true;
        const char *notice = mzt_now_library_notice(p->lib);
        message(p, *notice ? notice : "Drop a .ushpack here or choose Import.", *notice != 0);
        show_current(p);
    }
}

uint64_t mzt_now_picker_view(const mzt_now_picker *p, int *width, int *height, bool *held) {
    if (!mzt_now_picker_active(p) || !p->count || p->drawn_revision != p->revision) {
        return 0;
    }
    *width = p->ui.width;
    *height = p->ui.height;
    *held = p->held.active;
    return p->revision;
}

size_t mzt_now_picker_controls(const mzt_now_picker *p, const mzt_now_picker_control **controls) {
    *controls = mzt_now_picker_active(p) ? p->controls : NULL;
    return *controls ? (size_t)p->count : 0;
}

const char *mzt_now_picker_status(const mzt_now_picker *p) {
    return mzt_now_picker_active(p) ? p->status : "";
}

static void result(mzt_now_picker *p, bool ok, const char *success, const char *failure) {
    const char *error = mzt_now_library_error(p->lib);
    message(p, ok ? success : failure, !ok || *error);
    if (*error) {
        SDL_utf8strlcpy(p->detail, error, sizeof p->detail);
    }
}

static bool package_path(const char *path) {
    const char *ext = path ? strrchr(path, '.') : NULL;
    return ext && !SDL_strcasecmp(ext, ".ushpack");
}

static void install(mzt_now_picker *p, const char *path) {
    if (!package_path(path)) {
        message(p, "Enter the path to a .ushpack file.", true);
        layout(p);
        return;
    }
    size_t count = mzt_now_library_count(p->lib);
    bool ok = mzt_now_library_import(p->lib, path);
    result(p, ok, "Installed and selected the new design.", "Import failed. Check the package and try again.");
    if (ok || count != mzt_now_library_count(p->lib)) {
        reset_gallery(p);
        close_path(p);
        show_current(p);
    } else {
        p->input.replace = p->input.open;
        p->focus = 0;
        layout(p);
    }
}

static void begin_path(mzt_now_picker *p) {
    p->input.open = true;
    if (p->window && !SDL_TextInputActive(p->window)) {
        p->input.started = SDL_StartTextInput(p->window);
    }
    message(p, "Drop a .ushpack file or paste its path.", false);
    p->focus = 0;
    layout(p);
}

static void cancel_path(mzt_now_picker *p) {
    close_path(p);
    message(p, "Drop a .ushpack here or choose Import.", false);
    layout(p);
    for (int i = 0; i < p->count; ++i) {
        if (p->actions[i] == IMPORT) {
            focus(p, i);
            break;
        }
    }
}

static void activate(mzt_now_picker *p, int item) {
    command action = p->actions[item];
    switch (action) {
    case DESIGN: {
        size_t index = p->page * PAGE + (size_t)item;
        bool ok = mzt_now_library_select(p->lib, index);
        result(p, ok, mzt_now_library_status(p->lib), "Could not switch designs.");
        layout(p);
        break;
    }
    case QUALITY_AUTO:
    case QUALITY_FULL:
    case QUALITY_75:
    case QUALITY_50:
        p->quality = action;
        gw_quality(p->view, buttons[action].scale);
        message(p,
                !strcmp(gw_driver(p->view), "cpu") ? "Software rendering always uses full resolution."
                                                   : "Text and controls stay at full resolution.",
                false);
        layout(p);
        break;
    case IMPORT:
        begin_path(p);
        break;
    case EXPORT: {
        bool ok = mzt_now_library_export(p->lib, NULL);
        result(p, ok, "Variant exported.", "Could not export this variant.");
        p->exported = ok;
        layout(p);
        break;
    }
    case COPY: {
        bool ok = SDL_SetClipboardText(mzt_now_library_export_path(p->lib));
        message(p, ok ? "Export path copied." : "Could not copy the export path.", !ok);
        p->exported = true;
        break;
    }
    case RELOAD: {
        bool ok = mzt_now_library_reload(p->lib);
        const char *notice = mzt_now_library_notice(p->lib);
        if (ok && *notice) {
            message(p, notice, true);
        } else {
            result(p, ok, "Reloaded from disk.", "Could not reload. The current design is still active.");
        }
        if (ok) {
            reset_gallery(p);
            show_current(p);
        } else {
            layout(p);
        }
        break;
    }
    case PREVIOUS:
    case NEXT:
        flip(p, action == NEXT);
        break;
    case DONE:
        mzt_now_picker_cancel(p);
        break;
    case PATH:
        break;
    case INSTALL:
        install(p, p->input.value);
        break;
    case CANCEL:
        cancel_path(p);
        break;
    }
}

bool mzt_now_picker_target(mzt_now_picker *p, const char *id, bool run) {
    if (!mzt_now_picker_active(p) || !id || p->held.active) {
        return false;
    }
    for (int i = 0; i < p->count; ++i) {
        if (!strcmp(id, p->controls[i].id)) {
            focus(p, i);
            if (run) {
                activate(p, i);
            }
            return true;
        }
    }
    return false;
}

static void insert(mzt_now_picker *p, const char *text) {
    path_field *field = &p->input;
    if (!text || !*text) {
        return;
    }
    size_t length = field->replace ? 0 : strlen(field->value);
    size_t n = strlen(text);
    if (n >= sizeof field->value - length) {
        message(p, "The path is too long.", true);
        return;
    }
    const char *s = text;
    size_t remaining = n;
    while (remaining) {
        const char *start = s;
        uint32_t cp = SDL_StepUTF8(&s, &remaining);
        if (cp < ' ' || cp == 127 || (cp == SDL_INVALID_UNICODE_CODEPOINT && s == start + 1)) {
            message(p, "Enter one file path in UTF-8.", true);
            return;
        }
    }
    if (field->replace) {
        field->replace = false;
        field->cursor = 0;
        field->value[0] = 0;
    }
    char *at = field->value + field->cursor;
    memmove(at + n, at, length - field->cursor + 1);
    memcpy(at, text, n);
    field->cursor += n;
    message(p, "Press Enter to install and select this design.", false);
}

static void edit_path(mzt_now_picker *p, const SDL_KeyboardEvent *e) {
    path_field *field = &p->input;
    const char *at = field->value + field->cursor;
    const char *left = at;
    const char *right = at;
    if (field->cursor) {
        SDL_StepBackUTF8(field->value, &left);
    }
    if (*at) {
        SDL_StepUTF8(&right, NULL);
    }
    bool ctrl = (e->mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    if (ctrl && e->key == SDLK_V && !e->repeat) {
        char *paste = SDL_GetClipboardText();
        insert(p, paste);
        SDL_free(paste);
    } else if (ctrl && e->key == SDLK_A) {
        field->replace = true;
    } else if (e->key == SDLK_HOME || e->key == SDLK_END) {
        field->cursor = e->key == SDLK_HOME ? 0 : strlen(field->value);
        field->replace = false;
    } else if (e->key == SDLK_LEFT || e->key == SDLK_RIGHT) {
        if (field->replace) {
            field->cursor = e->key == SDLK_LEFT ? 0 : strlen(field->value);
        } else {
            field->cursor = (size_t)((e->key == SDLK_LEFT ? left : right) - field->value);
        }
        field->replace = false;
    } else if (e->key == SDLK_BACKSPACE || e->key == SDLK_DELETE) {
        if (field->replace) {
            field->cursor = 0;
            field->value[0] = 0;
            field->replace = false;
        } else {
            const char *tail = e->key == SDLK_DELETE ? right : at;
            if (e->key == SDLK_BACKSPACE) {
                field->cursor = (size_t)(left - field->value);
            }
            memmove(field->value + field->cursor, tail, strlen(tail) + 1);
        }
        message(p, "Drop a .ushpack file or paste its path.", false);
    }
    ++p->revision;
}

static void navigate(mzt_now_picker *p, int delta) {
    int item = p->focus + delta;
    if (p->actions[p->focus] == DESIGN && pages(p) > 1 && (item < 0 || item >= PAGE || p->actions[item] != DESIGN)) {
        if (delta < 0) {
            size_t last = p->page ? p->page * PAGE : mzt_now_library_count(p->lib);
            show(p, (last - 1) / PAGE, (int)((last - 1) % PAGE));
        } else {
            flip(p, true);
        }
    } else {
        focus(p, (item + p->count) % p->count);
    }
}

static void key(mzt_now_picker *p, const SDL_KeyboardEvent *e) {
    if (e->key == SDLK_ESCAPE && !e->repeat) {
        if (p->input.open) {
            cancel_path(p);
        } else {
            mzt_now_picker_cancel(p);
        }
        return;
    }
    if (p->held.active || !p->count) {
        return;
    }
    bool entry = p->actions[p->focus] == PATH;
    if (e->key == SDLK_TAB) {
        int delta = (e->mod & SDL_KMOD_SHIFT) ? -1 : 1;
        focus(p, (p->focus + delta + p->count) % p->count);
    } else if (e->key == SDLK_RETURN || e->key == SDLK_KP_ENTER || (e->key == SDLK_SPACE && !entry)) {
        if (!e->repeat) {
            if (entry) {
                install(p, p->input.value);
            } else {
                activate(p, p->focus);
            }
        }
    } else if (entry) {
        edit_path(p, e);
    } else if (e->key == SDLK_HOME || e->key == SDLK_END) {
        focus(p, e->key == SDLK_HOME ? 0 : p->count - 1);
    } else if (e->key == SDLK_LEFT || e->key == SDLK_RIGHT) {
        navigate(p, e->key == SDLK_LEFT ? -1 : 1);
    } else if (e->key == SDLK_UP || e->key == SDLK_DOWN) {
        int step = p->actions[p->focus] == DESIGN ? p->ui.columns : 1;
        navigate(p, e->key == SDLK_UP ? -step : step);
    } else if (!p->input.open && (e->key == SDLK_PAGEUP || e->key == SDLK_PAGEDOWN)) {
        flip(p, e->key == SDLK_PAGEDOWN);
    }
}

static bool contains(gw_box b, float x, float y) {
    return x >= b.x && y >= b.y && x < b.x + b.w && y < b.y + b.h;
}

static int hit(const mzt_now_picker *p, float x, float y) {
    for (int i = 0; i < p->count; ++i) {
        if (contains(p->controls[i].rect, x, y)) {
            return i;
        }
    }
    return contains(p->ui.panel, x, y) ? -1 : -2;
}

static void release(mzt_now_picker *p) {
    if (p->held.active) {
        p->held = (press){0};
        ++p->revision;
    }
    p->hover = -1;
}

static void pointer(mzt_now_picker *p, const SDL_Event *e) {
    bool touch = e->type >= SDL_EVENT_FINGER_DOWN && e->type <= SDL_EVENT_FINGER_CANCELED;
    bool move = e->type == SDL_EVENT_FINGER_MOTION || e->type == SDL_EVENT_MOUSE_MOTION;
    bool down = e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
    float x, y;
    press pos = {.active = true, .direct = touch};
    if (touch) {
        if (e->tfinger.touchID == SDL_MOUSE_TOUCHID) {
            return;
        }
        pos.touch = e->tfinger.touchID;
        pos.finger = e->tfinger.fingerID;
        x = e->tfinger.x * (float)p->ui.width;
        y = e->tfinger.y * (float)p->ui.height;
    } else {
        pos.mouse = move ? e->motion.which : e->button.which;
        if (pos.mouse == SDL_TOUCH_MOUSEID || (!move && e->button.button != SDL_BUTTON_LEFT)) {
            return;
        }
        x = move ? e->motion.x : e->button.x;
        y = move ? e->motion.y : e->button.y;
        int w, h;
        if (p->window && SDL_GetWindowSize(p->window, &w, &h) && w > 0 && h > 0) {
            x *= (float)p->ui.width / (float)w;
            y *= (float)p->ui.height / (float)h;
        }
    }
    press held = p->held;
    if (held.active && (down || held.direct != touch || held.mouse != pos.mouse || held.touch != pos.touch ||
                        held.finger != pos.finger)) {
        return;
    }
    pos.item = hit(p, x, y);
    if (e->type == SDL_EVENT_FINGER_CANCELED || !isfinite(x) || !isfinite(y)) {
        release(p);
    } else if (down) {
        p->held = pos;
        p->hover = pos.item;
        ++p->revision;
        focus(p, pos.item);
    } else if (move) {
        p->hover = pos.item;
    } else if (held.active) {
        release(p);
        if (held.item == pos.item) {
            if (pos.item >= 0) {
                activate(p, pos.item);
            } else if (pos.item == -2) {
                if (p->input.open) {
                    cancel_path(p);
                } else {
                    mzt_now_picker_cancel(p);
                }
            }
        }
    }
}

bool mzt_now_picker_event(mzt_now_picker *p, const SDL_Event *event) {
    if (!p || !event) {
        return false;
    }
    if ((event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP) && event->key.key == SDLK_F10 &&
        !(event->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT | SDL_KMOD_SHIFT))) {
        if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat) {
            if (p->active) {
                mzt_now_picker_cancel(p);
            } else {
                mzt_now_picker_open(p);
            }
        }
        return true;
    }
    if (event->type == SDL_EVENT_DROP_FILE && (p->active || package_path(event->drop.data))) {
        mzt_now_picker_open(p);
        install(p, event->drop.data);
        return true;
    }
    if (!p->active) {
        return false;
    }
    switch (event->type) {
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        p->count = 0;
        ++p->revision;
        release(p);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
        release(p);
        break;
    case SDL_EVENT_MOUSE_REMOVED:
        if (!p->held.direct && p->held.mouse == event->mdevice.which) {
            release(p);
        }
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        p->hover = -1;
        break;
    case SDL_EVENT_KEY_DOWN:
        key(p, &event->key);
        break;
    case SDL_EVENT_TEXT_INPUT:
        if (p->input.open && p->focus == 0 && !p->held.active) {
            insert(p, event->text.text);
        }
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!p->held.active && !p->input.open && isfinite(event->wheel.y) && event->wheel.y != 0) {
            flip(p, (event->wheel.y < 0) != (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED));
        }
        break;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_CANCELED:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_MOTION:
        if (p->count) {
            pointer(p, event);
        }
        break;
    default:
        break;
    }
    return true;
}

static const uint32_t white = 0xfff8f7f6, muted = 0xffcfc4b9, gold = 0xff8bccff, ink = 0xff151412;
static const uint32_t line = 0x28ffffff, focus_ring = 0xffffd99b;

typedef enum align { LEFT, CENTER, RIGHT } align;

static gw_box inset(gw_box r, float pad) {
    return (gw_box){r.x + pad, r.y + pad, r.w - 2 * pad, r.h - 2 * pad};
}

static void clip(const umber_studio_canvas_ops *ops, gw_box r) {
    int32_t region[] = {(int32_t)roundf(r.x), (int32_t)roundf(r.y), (int32_t)roundf(r.w), (int32_t)roundf(r.h)};
    ops->clip(ops->user, region);
}

static void label(const umber_studio_canvas_ops *ops, gw_box r, float size, int weight, uint32_t color,
                  const char *text, align alignment) {
    float x = r.x;
    if (alignment != LEFT) {
        float extra = r.w - mzt_now_canvas_measure(ops, text, size, weight);
        x += alignment == RIGHT ? extra : fmaxf(0, extra / 2);
    }
    clip(ops, r);
    ops->text_ui(ops->user, x, r.y, r.h, size, weight, color, text, (uint32_t)strlen(text));
    ops->clip(ops->user, NULL);
}

static void card_title(const umber_studio_canvas_ops *ops, gw_box row, float size, const char *title, char *short_title,
                       size_t cap) {
    if (mzt_now_canvas_measure(ops, title, size, 700) <= row.w) {
        SDL_strlcpy(short_title, title, cap);
        return;
    }
    const char *tail = strrchr(title, '(');
    if (!tail || mzt_now_canvas_measure(ops, tail, size, 700) >= row.w * .74f) {
        tail = "";
    }
    const char *end = *tail ? tail : title + strlen(title);
    while (end > title) {
        SDL_StepBackUTF8(title, &end);
        int n = snprintf(short_title, cap, "%.*s…%s%s", (int)(end - title), title, *tail ? " " : "", tail);
        if (n > 0 && (size_t)n < cap && mzt_now_canvas_measure(ops, short_title, size, 700) <= row.w) {
            return;
        }
    }
    SDL_strlcpy(short_title, "…", cap);
}

static void card(mzt_now_picker *p, const umber_studio_canvas_ops *ops, int i) {
    const mzt_now_picker_control *c = p->controls + i;
    gw_box r = c->rect;
    float d = p->ui.d;
    bool small = r.w < 260 * d;
    gw_box image = inset(r, 6 * d);
    image.h = r.h - (p->ui.caption + 6) * d;
    void *u = ops->user;
    uint32_t fill = c->selected ? 0xff263544 : 0xff302b26;
    ops->fill(u, r.x, r.y, r.w, r.h, 15 * d, fill);
    if (p->loaded[i] && ops->image) {
        ops->image(u, image.x, image.y, image.w, image.h, (uint32_t)i + 1, UINT32_MAX);
    } else {
        ops->gradient(u, image.x, image.y, image.w, image.h, 10 * d, 0xff44372e, 0xff1a1615, 115);
        label(ops, image, 13 * d, 400, muted, p->unavailable[i] ? "No preview" : "Rendering…", CENTER);
    }
    float ring = (small ? 14 : 16) * d;
    gw_box row = {r.x + 14 * d, image.y + image.h, r.w - 28 * d, p->ui.caption * d};
    float x = row.x + row.w - ring, y = row.y + (row.h - ring) / 2;
    row.w -= ring + 8 * d;
    if (c->selected && !small && mzt_now_canvas_measure(ops, c->name, 16 * d, 700) + 50 * d < row.w) {
        row.w -= 50 * d;
        gw_box tag = {x - 50 * d, row.y, 43 * d, row.h};
        label(ops, tag, 12 * d, 400, gold, "Active", RIGHT);
    }
    float size = (small ? 14 : 16) * d;
    if (!p->labels[i][0]) {
        card_title(ops, row, size, c->name, p->labels[i], sizeof p->labels[i]);
    }
    label(ops, row, size, 700, c->selected ? gold : white, p->labels[i], LEFT);
    ops->border(u, x, y, ring, ring, 1.5f * d, ring / 2, c->selected ? gold : 0xff9b9084);
    if (c->selected) {
        ops->fill(u, x + 4 * d, y + 4 * d, ring - 8 * d, ring - 8 * d, ring / 2, gold);
    }
    ops->border(u, r.x, r.y, r.w, r.h, (c->selected ? 2 : 1) * d, 15 * d, c->selected ? gold : line);
}

static void button_face(const mzt_now_picker *p, const umber_studio_canvas_ops *ops, int i) {
    const mzt_now_picker_control *c = p->controls + i;
    command action = p->actions[i];
    bool main = action == DONE || action == INSTALL;
    bool arrow = action == PREVIOUS || action == NEXT;
    bool quality = action >= QUALITY_AUTO && action <= QUALITY_50;
    float d = p->ui.d;
    gw_box r = c->rect;
    void *u = ops->user;
    if (quality) {
        r = inset(r, 2 * d);
    }
    if (main) {
        ops->gradient(u, r.x, r.y, r.w, r.h, 12 * d, 0xffb1e1ff, 0xff76bafd, 74);
    } else if (c->selected || !quality) {
        uint32_t fill = c->selected ? 0xff524840 : 0xff302b26;
        ops->fill(u, r.x, r.y, r.w, r.h, 10 * d, fill);
        ops->border(u, r.x, r.y, r.w, r.h, d, 10 * d, line);
    }
    float size = arrow ? 25 : p->ui.narrow ? 13 : 14;
    uint32_t color = main ? ink : quality && !c->selected ? muted : white;
    label(ops, r, size * d, 700, color, buttons[action].caption, CENTER);
}

static void field_face(const mzt_now_picker *p, const umber_studio_canvas_ops *ops, gw_box r) {
    float d = p->ui.d;
    void *u = ops->user;
    ops->fill(u, r.x, r.y, r.w, r.h, 10 * d, 0xff13110f);
    ops->border(u, r.x, r.y, r.w, r.h, d, 10 * d, line);
    r.x += 12 * d;
    r.w -= 24 * d;
    const path_field *field = &p->input;
    char prefix[sizeof field->value];
    memcpy(prefix, field->value, field->cursor);
    prefix[field->cursor] = 0;
    float cursor = mzt_now_canvas_measure(ops, prefix, 15 * d, 400);
    float x = r.x - fmaxf(0, cursor + 3 * d - r.w);
    bool empty = !*field->value;
    const char *value = empty ? "Path to a .ushpack file" : field->value;
    clip(ops, r);
    if (field->replace && !empty) {
        float width = mzt_now_canvas_measure(ops, value, 15 * d, 400);
        ops->fill(u, x, r.y + 10 * d, width, r.h - 20 * d, 2 * d, 0xff77523c);
    }
    ops->text_ui(u, x, r.y, r.h, 15 * d, 400, empty ? muted : white, value, (uint32_t)strlen(value));
    if (!p->focus && (!field->replace || empty)) {
        ops->fill(u, x + cursor, r.y + 12 * d, 2 * d, r.h - 24 * d, d, gold);
    }
    ops->clip(u, NULL);
}

static void quality_bar(const mzt_now_picker *p, const umber_studio_canvas_ops *ops, gw_box segment) {
    const placement *ui = &p->ui;
    float d = ui->d;
    void *u = ops->user;
    gw_box b = ui->quality;
    float applied = gw_current_scale(p->view);
    const char *detail = applied == .75f ? "75% applied" : applied == .5f ? "50% applied" : "100% applied";
    label(ops, b, 14 * d, 700, white, "Render quality", LEFT);
    label(ops, b, 13 * d, 400, muted, detail, RIGHT);
    ops->fill(u, segment.x, segment.y, 4 * segment.w, segment.h, 12 * d, 0xff13110f);
    ops->border(u, segment.x, segment.y, 4 * segment.w, segment.h, d, 12 * d, line);
    ops->fill(u, b.x, segment.y + 55 * d, ui->panel.w - ui->inset * 2 * d, d, 0, line);
    if (pages(p) > 1) {
        char text[32];
        int n = snprintf(text, sizeof text, "%zu / %zu", p->page + 1, pages(p));
        if (n > 0 && (size_t)n < sizeof text) {
            label(ops, ui->pager, 14 * d, 700, white, text, CENTER);
        }
    }
#if !defined(MUZAITEN_UMBER_DEV_TOOLS) || MUZAITEN_UMBER_DEV_TOOLS
    const char *hint = "F12 Studio    F9 Pins";
#else
    const char *hint = "F10 Close";
#endif
    label(ops, ui->hint, 13 * d, 400, muted, hint, ui->narrow ? CENTER : RIGHT);
}

static void draw_message(const mzt_now_picker *p, const umber_studio_canvas_ops *ops) {
    gw_box r = p->ui.message;
    const char *text = *p->detail ? p->detail : p->status;
    float d = p->ui.d;
    uint32_t color = p->error ? 0xff9db0ff : muted;
    if (p->exported) {
        r.h /= 2;
        label(ops, r, 13 * d, 700, color, text, LEFT);
        r.y += r.h;
        const char *path = mzt_now_library_export_path(p->lib);
        bool fits = mzt_now_canvas_measure(ops, path, 12 * d, 400) <= r.w;
        label(ops, r, 12 * d, 400, muted, path, fits ? LEFT : RIGHT);
    } else if (mzt_now_canvas_measure(ops, text, 13 * d, 400) > r.w) {
        r.h /= 2;
        char first[MZT_NOW_PICKER_STATUS];
        SDL_utf8strlcpy(first, text, sizeof first);
        while (*first && mzt_now_canvas_measure(ops, first, 13 * d, 400) > r.w) {
            char *space = strrchr(first, ' ');
            if (!space) {
                break;
            }
            *space = 0;
        }
        label(ops, r, 13 * d, 400, color, first, LEFT);
        r.y += r.h;
        const char *rest = text + strlen(first);
        label(ops, r, 13 * d, 400, color, *rest == ' ' ? rest + 1 : rest, LEFT);
    } else {
        label(ops, r, 13 * d, 400, color, text, LEFT);
    }
}

/* Restrict the shadow and outline to the edges of the opaque sheet. The
   disjoint clips keep the software renderer from shading its interior twice. */
static void sheet(const placement *ui, const umber_studio_canvas_ops *ops) {
    float d = ui->d, radius = 24 * d;
    gw_box r = ui->panel;
    int32_t left = (int32_t)ceilf(r.x + radius);
    int32_t top = (int32_t)ceilf(r.y + radius);
    int32_t right = (int32_t)floorf(r.x + r.w - radius);
    int32_t bottom = (int32_t)floorf(r.y + r.h - radius);
    const int32_t clips[][4] = {
        {0, 0, ui->width, top},
        {0, bottom, ui->width, ui->height - bottom},
        {0, top, left, bottom - top},
        {right, top, ui->width - right, bottom - top},
        {left, top, right - left, bottom - top},
    };
    void *u = ops->user;
    for (size_t i = 0; i < SDL_arraysize(clips); ++i) {
        bool edge = i + 1 < SDL_arraysize(clips);
        ops->clip(u, clips[i]);
        if (edge && ops->shadow) {
            ops->shadow(u, r.x, r.y + 8 * d, r.w, r.h, radius, 25 * d, 0x99000000);
        }
        ops->gradient(u, r.x, r.y, r.w, r.h, radius, 0xff2c2520, 0xff181513, 103);
        if (edge) {
            ops->border(u, r.x, r.y, r.w, r.h, d, radius, 0x3affffff);
        }
    }
    ops->clip(u, NULL);
}

void mzt_now_picker_draw(mzt_now_picker *p, const umber_studio_canvas_ops *ops) {
    if (!mzt_now_picker_active(p) || !ops) {
        return;
    }
    const gw_layout *scene = gw_controls(p->view);
    if (!p->count || scene->width != (float)p->ui.width || scene->height != (float)p->ui.height) {
        layout(p);
    }
    p->drawn_revision = p->revision;
    if (!p->count || !ops->fill || !ops->text_ui || !ops->border || !ops->clip || !ops->gradient) {
        return;
    }
    if (!p->input.open && ops->image) {
        previews(p, ops);
    }
    const placement *ui = &p->ui;
    float d = ui->d;
    void *u = ops->user;
    float w = ui->panel.w;
    ops->fill(u, 0, 0, scene->width, scene->height, 0, 0xb70f0b07);
    sheet(ui, ops);
    if (p->input.open) {
        label(ops, box(ui, 20, 14, w / d - 40, 42), 22 * d, 700, white, "Import a design", LEFT);
        label(ops, box(ui, 20, 52, w / d - 40, 26), 14 * d, 400, muted, "Install a local package and switch to it.",
              LEFT);
    } else {
        float header = ui->header;
        float space = w / d - 2 * ui->inset - (ui->narrow || pages(p) < 2 ? 86 : 265);
        label(ops, box(ui, ui->inset, 0, space, header), (ui->narrow ? 19 : 23) * d, 700, white, "Now Playing designs",
              LEFT);
    }
    for (int i = 0; i < p->count; ++i) {
        command action = p->actions[i];
        gw_box r = p->controls[i].rect;
        if (action == QUALITY_AUTO) {
            quality_bar(p, ops, r);
        }
        if (action == DESIGN) {
            card(p, ops, i);
        } else if (action == PATH) {
            field_face(p, ops, r);
        } else {
            button_face(p, ops, i);
        }
    }
    draw_message(p, ops);
    if (!p->input.open) {
        mzt_now_canvas_highlights(ops);
    }
    for (int i = 0; i < p->count; ++i) {
        gw_box r = p->controls[i].rect;
        float radius = (p->actions[i] == DESIGN ? 15 : 11) * d;
        if (p->hover == i) {
            bool held = p->held.active && p->held.item == i;
            ops->fill(u, r.x, r.y, r.w, r.h, radius, held ? 0x38000000 : 0x14ffffff);
            if (!p->controls[i].selected) {
                ops->border(u, r.x, r.y, r.w, r.h, d, radius, muted);
            }
        }
        if (p->focus == i) {
            gw_box outer = inset(r, -3 * d);
            ops->border(u, outer.x, outer.y, outer.w, outer.h, 1.5f * d, radius + 3 * d, focus_ring);
        }
    }
}
