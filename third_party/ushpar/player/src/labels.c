#include "labels.h"
#include <umber-shell/plat.h>
#include <umber/cpu.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { UI, MONO, DISPLAY = 14, MAX_LABELS = 64 };
static const uint32_t cream = 0xffe6f3ff, dim = 0xffb3bfc7, accent = 0xff8bceff, muted = 0xff716c6a;
typedef enum align { LEFT, CENTER, RIGHT } align;
typedef struct signature {
    gw_box controls[GW_MAX_CONTROLS], title, byline, track, volume_box;
    float title_scale, byline_scale;
    bool carousel;
    int play_finish;
    char design[128], knobs[4][USP_NAME];
    int width, height, seconds, duration, style, repeat, count;
    bool reduced, playing, shuffle, can_move, can_like, liked, volume, can_seek, connected, no_repeat, no_shuffle,
        can_start, queue_pending;
    struct {
        char title[256], artist[192], album[192];
    } tracks[GW_TRACKS];
} signature;

struct gw_labels {
    umber_cpu *cpu;
    umber_command cmd[MAX_LABELS];
    int32_t clips[MAX_LABELS][4];
    char storage[MAX_LABELS][512];
    uint32_t n;
    int width, height;
    uint8_t *rgba;
    uint8_t *patch;
    size_t capacity;
    SDL_Rect dirty;
    signature last;
    uint64_t rev;
};

static umber_cpu *fonts(const umber_face *available, size_t count) {
    ush_font_set base = {0}, display = {0};
    ush_font_discover_config config = {
        .sans_family = "Noto Sans", .mono_family = "Noto Sans Mono", .skip_fontconfig = true};
    if (!available || !count) {
        if (ush_fonts_discover(&config, &base) != USH_OK) {
            config.skip_fontconfig = false;
            if (ush_fonts_discover(&config, &base) != USH_OK) {
                return NULL;
            }
        }
        count = base.count;
        available = base.faces;
    }
    umber_face faces[UMBER_MAX_FACES];
    int n = 0;
    const char *paths[] = {"/usr/share/fonts/noto/NotoSerifDisplay-Regular.ttf",
                           "/usr/share/fonts/truetype/noto/NotoSerifDisplay-Regular.ttf",
                           "/usr/share/fonts/TTF/NotoSerifDisplay-Regular.ttf"};
    for (size_t i = 0; i < sizeof paths / sizeof paths[0] && !n; i++) {
        SDL_PathInfo info;
        if (SDL_GetPathInfo(paths[i], &info) && info.type == SDL_PATHTYPE_FILE) {
            faces[n++] = (umber_face){.path = paths[i], .weight = 400, .family = DISPLAY};
        }
    }
    if (!n) {
        config.skip_fontconfig = false;
        config.sans_family = "Noto Serif Display";
        (void)ush_fonts_discover(&config, &display);
        for (size_t i = 0; i < display.count; i++) {
            if (display.faces[i].family == USH_FONT_FAMILY_SANS && display.faces[i].weight == 400) {
                faces[n] = display.faces[i];
                faces[n++].family = DISPLAY;
                break;
            }
        }
    }
    for (size_t i = 0; i < count && n < UMBER_MAX_FACES; i++) {
        if (!available[i].group) {
            faces[n++] = available[i];
        }
    }
    char why[256] = {0};
    umber_cpu *cpu = umber_cpu_open(faces, n, why, sizeof why);
    if (cpu) {
        umber_cpu_set_text_quarter(cpu, true);
    } else {
        SDL_SetError("Now Playing text: %s", why);
    }
    ush_font_set_deinit(&base);
    ush_font_set_deinit(&display);
    return cpu;
}

gw_labels *gw_labels_with_fonts(const umber_face *faces, size_t count) {
    gw_labels *a = calloc(1, sizeof *a);
    if (a && !(a->cpu = fonts(faces, count))) {
        free(a);
        return NULL;
    }
    return a;
}

gw_labels *gw_labels_open(void) {
    return gw_labels_with_fonts(NULL, 0);
}
void gw_labels_close(gw_labels *a) {
    if (!a) {
        return;
    }
    umber_cpu_close(a->cpu);
    free(a->patch);
    free(a->rgba);
    free(a);
}
const SDL_Rect *gw_labels_dirty(const gw_labels *a) {
    return a->dirty.w > 0 && a->dirty.h > 0 ? &a->dirty : NULL;
}
const uint8_t *gw_labels_pixels(const gw_labels *a) {
    return a->rgba;
}
uint64_t gw_labels_revision(const gw_labels *a) {
    return a->rev;
}
static float width(gw_labels *a, const char *s, float size, int weight, uint32_t face) {
    uint32_t len = (uint32_t)strlen(s);
    umber_text_caret_rect pos = {0};
    return umber_cpu_text_caret(a->cpu, s, len, size, weight, face, len, &pos) ? pos.x : 0;
}
static gw_box box(float x, float y, float w, float h) {
    return (gw_box){x, y, w, h};
}
static void label(gw_labels *a, gw_box b, const char *text, float size, int weight, uint32_t font, uint32_t color,
                  align side) {
    if (!text || !*text || a->n >= MAX_LABELS || b.w < 1 || b.h < 1) {
        return;
    }
    char *s = a->storage[a->n];
    SDL_utf8strlcpy(s, text, sizeof a->storage[0]);
    float tw = width(a, s, size, weight, font);
    if (tw > b.w) {
        size *= fmaxf(.975f * b.w / tw, font == DISPLAY ? .58f : .89f);
        tw = width(a, s, size, weight, font);
    }
    if (tw > b.w) {
        char full[512];
        SDL_strlcpy(full, s, sizeof full);
        size_t n = strlen(s), hi = n, lo = 0;
        while (lo < hi) {
            size_t mid = (hi + lo + 1) / 2, k = mid;
            while (k && ((unsigned char)full[k] & 0xc0) == 0x80) {
                k--;
            }
            if (k + 4 > sizeof full) {
                hi = mid - 1;
                continue;
            }
            memcpy(s, full, k);
            memcpy(s + k, "…", 4);
            if (width(a, s, size, weight, font) <= b.w) {
                lo = mid;
            } else {
                hi = mid - 1;
            }
        }
        while (lo && ((unsigned char)full[lo] & 0xc0) == 0x80) {
            lo--;
        }
        memcpy(s, full, lo);
        memcpy(s + lo, "…", 4);
        tw = width(a, s, size, weight, font);
    }
    float shift = (b.w - tw) * (side == LEFT ? 0.f : side == CENTER ? .5f : 1.f);
    int32_t *clip = a->clips[a->n];
    clip[0] = (int)floorf(b.x);
    clip[1] = (int)floorf(b.y);
    clip[2] = (int)ceilf(b.w);
    clip[3] = (int)ceilf(b.h);
    umber_command *k = a->cmd + a->n++;
    *k = (umber_command){.kind = UMBER_TEXT,
                         .x = b.x + shift,
                         .y = b.y,
                         .w = b.w,
                         .h = b.h,
                         .colour = color,
                         .length = (uint32_t)strlen(s),
                         .text = s,
                         .ref = font,
                         .clip = (uint16_t)a->n,
                         .p = {size, (float)weight, 1}};
}
static void line(gw_labels *a, float x, float y, float u, float v, float stroke, uint32_t col) {
    float dx = u - x, dy = v - y, r = .5f * stroke, den = fmaxf(dx * dx + dy * dy, .0001f);
    int x0 = (int)fmaxf(0, floorf(fminf(x, u) - r - 1)), x1 = (int)fminf(a->width, ceilf(fmaxf(x, u) + r + 1));
    int y0 = (int)fmaxf(0, floorf(fminf(y, v) - r - 1)), y1 = (int)fminf(a->height, ceilf(fmaxf(y, v) + r + 1));
    for (int j = y0; j < y1; j++) {
        for (int i = x0; i < x1; i++) {
            float px = i + .5f - x, py = j + .5f - y;
            float t = fminf(1, fmaxf(0, (px * dx + py * dy) / den));
            float q = r + .5f - hypotf(px - t * dx, py - t * dy);
            if (q <= 0) {
                continue;
            }
            uint8_t *dst = a->rgba + 4 * ((size_t)j * a->width + i);
            float opacity = fminf(1, q) * (col >> 24) / 255.f;
            for (int k = 0; k < 4; k++) {
                float src = k == 3 ? 255.f : (float)((col >> (k * 8)) & 255);
                dst[k] = (uint8_t)(.5f + dst[k] + (src - dst[k]) * opacity);
            }
        }
    }
}
typedef struct pen {
    gw_labels *a;
    float x, y, s;
    uint32_t ink;
} pen;
static void stroke(pen p, float x, float y, float u, float v, float size) {
    line(p.a, p.x + p.s * x, p.y + p.s * y, p.x + p.s * u, p.y + p.s * v, p.s * size, p.ink);
}
static void triangle(pen p, float x, float y, float w, float h) {
    for (float k = 0; k < fabsf(w); k += .64f / p.s) {
        float d = x + copysignf(k, w), r = h * .5f * (1 - k / fabsf(w));
        stroke(p, d, y - r, d, y + r, 1.25f);
    }
}
static void arc(pen p, float x, float y, float r, float start, float end, float width) {
    for (int i = 0; i < 20; i++) {
        float a = start + (end - start) * i / 20, b = a + (end - start) * .05f;
        stroke(p, x + r * cosf(a), y + r * sinf(a), x + r * cosf(b), y + r * sinf(b), width);
    }
}
static void heart(pen p, bool fill) {
    for (int i = 0; i < 64; i++) {
        float t = i * .09817477f, b = t + .09817477f;
        float x = 11 * powf(sinf(t), 3), y = -.68f * (13 * cosf(t) - 5 * cosf(2 * t) - 2 * cosf(3 * t) - cosf(4 * t));
        float u = 11 * powf(sinf(b), 3), v = -.68f * (13 * cosf(b) - 5 * cosf(2 * b) - 2 * cosf(3 * b) - cosf(4 * b));
        stroke(p, x, y, u, v, 1.9f);
        if (fill) {
            stroke(p, x, y, 0, 1, 2);
        }
    }
}
static void timecode(char *s, size_t n, int sec) {
    if (sec >= 3600) {
        snprintf(s, n, "%d:%02d:%02d", sec / 3600, sec / 60 % 60, sec % 60);
    } else {
        snprintf(s, n, "%d:%02d", sec / 60, sec % 60);
    }
}
static gw_box elapsed_area(const gw_layout *l) {
    float s = l->scale;
    return box(l->track.x, l->track.y + 7 * s, 172 * s, 40 * s);
}

static void elapsed_label(gw_labels *a, const gw_layout *l, const signature *v) {
    char pos[32];
    timecode(pos, sizeof pos, v->seconds);
    label(a, elapsed_area(l), v->count > 0 ? pos : "–:––", (l->portrait ? 23 : 20) * l->scale, 400, MONO, cream, LEFT);
}

static void words(gw_labels *a, const gw_layout *l, const gw_frame *f, const signature *v) {
    float s = l->scale, w = l->width, left = l->footer.x, right = w - left, foot = l->footer.y;
    bool phone = l->portrait, center = phone || v->style == GW_AURORA;
    const gw_track *t = &f->tracks[0];
    bool present = v->count > 0;
    char by[464];
    snprintf(by, sizeof by, "%s%s%s", t->artist, t->artist[0] && t->album[0] ? "   ·   " : "", t->album);
    const char *title = present ? (t->title[0] ? t->title : "Untitled")
                                : (!f->connected  ? "Reconnecting"
                                   : f->can_start ? "Ready to play"
                                                  : "Nothing playing");
    label(a, l->hero, title,
          (!present                ? 52
           : center                ? 55
           : v->style == GW_SLEEVE ? 98
                                   : 81) *
              s * l->title_size,
          400, DISPLAY, cream, center ? CENTER : LEFT);
    label(a, l->byline,
          present ? by
                  : (f->connected ? (f->can_start ? "Press play to start the queue" : "Add a track to begin")
                                  : "Waiting for the player"),
          (phone                   ? 25
           : v->style == GW_SLEEVE ? 28
                                   : 24) *
              s * l->byline_size,
          400, UI, dim, center ? CENTER : LEFT);
    char end[32];
    timecode(end, sizeof end, v->duration);
    float timeY = l->track.y + 7 * s;
    elapsed_label(a, l, v);
    label(a, box(l->track.x + l->track.w - 172 * s, timeY, 172 * s, 40 * s), v->duration ? end : "–:––",
          (phone ? 23 : 20) * s, 400, MONO, cream, RIGHT);
    float heading = (phone ? 72 : 50) * s;
    label(a, box(left, foot, 220 * s, heading), v->shuffle ? "Queue" : "Up next", (phone ? 25 : 20) * s, 500, UI, cream,
          LEFT);
    label(a, box(right - 192 * s, foot, 154 * s, heading), "Open queue", (phone ? 22 : 18) * s, 400, UI, cream, RIGHT);
    if (!l->visible) {
        label(a, box(left, foot + heading, l->footer.w, l->footer.h - heading),
              v->queue_pending ? "Loading the queue"
              : v->count       ? "End of the queue"
              : v->can_start   ? "Your queue is ready"
              : v->connected   ? "The queue is empty"
                               : "Connecting to the player",
              22 * s, 400, UI, dim, CENTER);
    }
    for (int i = 0; i < l->visible; i++) {
        gw_box b = l->covers[i], card = l->cards[i];
        const gw_track *row = &f->tracks[i + 1];
        if (l->carousel) {
            label(a, box(card.x + 5 * s, card.y + card.h - 30 * s, card.w - 10 * s, 30 * s), row->title,
                  (phone ? 19 : 17) * s, 500, UI, cream, CENTER);
        } else if (phone) {
            label(a, box(card.x + 6 * s, b.y + b.h + 3 * s, card.w - 12 * s, 34 * s), row->title, 20 * s, 500, UI,
                  cream, CENTER);
        } else {
            float start = b.x + b.w + 15 * s, span = card.x + card.w - start - (f->can_move ? 34 : 12) * s,
                  mid = b.y + .5f * b.h;
            label(a, box(start, mid - 29 * s, span, 30 * s), row->title, 19 * s, 500, UI, cream, LEFT);
            label(a, box(start, mid + 1 * s, span, 28 * s), row->artist, 17 * s, 400, UI, dim, LEFT);
        }
    }
    for (int i = 0; i < l->n; i++) {
        const gw_control *c = &l->control[i];
        gw_box b = c->rect;
        if (c->action == GW_SWITCH) {
            label(a, box(b.x + 18 * s, b.y, b.w - 66 * s, b.h), v->design, 21 * s, 500, UI, cream, CENTER);
        }
        if (c->action == GW_ADJUST) {
            gw_box caption = box(b.x - b.w * .4f, b.y + b.h + 1 * s, b.w * 1.8f, 22 * s);
            label(a, caption, c->name, 14 * s, 600, UI, dim, CENTER);
        }
        if (c->action == GW_REPEAT && v->repeat == 2) {
            label(a, b, "1", 15 * s, 600, UI, accent, CENTER);
        }
    }
}

static void icons(gw_labels *a, const gw_layout *l, const gw_frame *f, const signature *v) {
    float s = l->scale, left = l->footer.x, right = l->width - left, foot = l->footer.y,
          header = (l->portrait ? 72 : 50) * s;
    line(a, left, foot, right, foot, fmaxf(1, s), 0x806e8394);
    line(a, left, foot + header - 4 * s, right, foot + header - 4 * s, fmaxf(1, s), 0x606e8394);
    for (int i = 0; i < l->n; i++) {
        const gw_control *c = &l->control[i];
        gw_box b = c->rect;
        pen p = {a, b.x + .5f * b.w, b.y + .5f * b.h, s, c->enabled ? cream : muted};
        switch (c->action) {
        case GW_SWITCH: {
            p.x = b.x + b.w - 20 * s;

            stroke(p, -6, -3, 0, 3, 1.7f);
            stroke(p, 0, 3, 6, -3, 1.7f);
            break;
        }
        case GW_VOLUME:
            p.x = l->volume.x - 31 * s;
            stroke(p, -10, -4, -10, 4, 1.8f);
            stroke(p, -10, -4, -5, -4, 1.8f);
            stroke(p, -10, 4, -5, 4, 1.8f);
            stroke(p, -5, -4, 1, -10, 1.8f);
            stroke(p, -5, 4, 1, 10, 1.8f);
            stroke(p, 1, -10, 1, 10, 1.8f);
            arc(p, 0, 0, 7, -.65f, .65f, 1.65f);
            arc(p, 0, 0, 12, -.76f, .76f, 1.65f);
            break;
        case GW_MOTION:
            if (v->reduced) {
                p.ink = accent;
            }
            for (int k = 0; k < 3; k++) {
                for (int j = -12; j < 12; j++) {
                    float h = (k - 1) * 6;
                    stroke(p, j, h + 2 * sinf(.28f * j), j + 1, h + 2 * sinf(.28f * (j + 1)), 1.7f);
                }
            }
            if (v->reduced) {
                stroke(p, -10, 13, 10, -13, 2.5f);
            }
            break;
        case GW_EXIT:
            for (int x = -1; x <= 1; x += 2) {
                for (int y = -1; y <= 1; y += 2) {
                    stroke(p, x * 4, y * 4, x * 11, y * 4, 2);
                    stroke(p, x * 4, y * 4, x * 4, y * 11, 2);
                }
            }
            break;
        case GW_LIKE:
            if (f->liked) {
                p.ink = accent;
            }
            heart(p, f->liked);
            break;
        case GW_SHUFFLE:
            if (f->shuffle) {
                p.ink = accent;
            }
            for (int k = -1; k <= 1; k += 2) {
                stroke(p, -17, k * 9, -11, k * 9, 2.5f);
                stroke(p, -11, k * 9, -4, k * 3, 2.5f);
                stroke(p, -4, k * 3, 5, -k * 5, 2.5f);
                stroke(p, 5, -k * 5, 10, -k * 9, 2.5f);
                stroke(p, 10, -k * 9, 14, -k * 9, 2.5f);
                triangle(p, 13, -k * 9, 7, 10);
            }
            break;
        case GW_PREVIOUS:
        case GW_FORWARD: {
            int d = c->action == GW_FORWARD ? 1 : -1;
            triangle(p, -13 * d, 0, 25 * d, 28);
            stroke(p, d * 15, -13, d * 15, 13, 4);
            break;
        }
        case GW_TOGGLE:
            p.ink = l->play_finish == 3 ? cream : 0xff090506;
            p.s *= b.w / (s * (l->portrait ? 165.f : v->style == GW_GLASS || v->style == GW_AURORA ? 149.f : 123.f));
            if (v->playing) {
                for (int k = -1; k <= 1; k += 2) {
                    for (int j = 0; j < 4; j++) {
                        stroke(p, k * (9 + 2 * j), -22, k * (9 + 2 * j), 22, 6);
                    }
                }
            } else {
                triangle(p, -13, 0, 38, 47);
            }
            break;
        case GW_REPEAT:
            if (v->repeat) {
                p.ink = accent;
            }
            stroke(p, -9, -11, 9, -11, 2.55f);
            stroke(p, -9, 11, 9, 11, 2.55f);
            arc(p, -9, -3, 8, -3.1416f, -1.5708f, 2.55f);
            arc(p, 9, 3, 8, 0, 1.5708f, 2.55f);
            stroke(p, -17, -3, -17, 1, 2.55f);
            stroke(p, 17, 3, 17, -1, 2.55f);
            triangle(p, 9, -11, 7, 9);
            triangle(p, -9, 11, -7, 9);
            break;
        case GW_QUEUE:
            p.x = right - 13 * s;
            stroke(p, -9, 0, 9, 0, 1.8f);
            stroke(p, 3, -6, 9, 0, 1.8f);
            stroke(p, 3, 6, 9, 0, 1.8f);
            break;
        case GW_PLAY:
            if (v->can_move && !l->portrait && !l->carousel) {
                p.x = b.x + b.w - 19 * s;
                p.y = l->covers[c->slot - 1].y + .5f * l->covers[c->slot - 1].h;
                for (int x = -1; x <= 1; x += 2) {
                    for (int y = -1; y <= 1; y++) {
                        stroke(p, 4 * x, 8 * y, 4 * x, 8 * y, 2.7f);
                    }
                }
            }
            break;
        default:
            break;
        }
    }
}
static uint8_t *row(gw_labels *a, SDL_Rect r, int y) {
    return a->rgba + 4 * ((size_t)(r.y + y) * a->width + r.x);
}
static bool inside(const gw_labels *a, SDL_Rect r) {
    return r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.x + r.w <= a->width && r.y + r.h <= a->height;
}
static bool patch_elapsed(gw_labels *a, const gw_layout *l, const signature *v) {
    // Keeping the original fractional glyph origin makes a patch pixel-identical
    // to an uncached full render, even at a fractional display scale.
    a->n = 0;
    elapsed_label(a, l, v);
    if (a->n != 1) {
        return false;
    }
    int32_t *clip = a->clips[0];
    SDL_Rect rect = {clip[0], clip[1], clip[2], clip[3]};
    if (!inside(a, rect)) {
        return false;
    }
    size_t bytes = (size_t)rect.w * rect.h * 4;
    if (bytes > a->capacity) {
        uint8_t *tmp = realloc(a->patch, bytes);
        if (!tmp) {
            return false;
        }
        a->patch = tmp;
        a->capacity = bytes;
    }
    a->cmd[0].x -= rect.x;
    a->cmd[0].y -= rect.y;
    clip[0] = clip[1] = 0;
    umber_frame frame = {.commands = a->cmd, .count = 1, .clips = clip, .clip_count = 1};
    if (!umber_cpu_draw(a->cpu, &frame, a->patch, rect.w, rect.h)) {
        return false;
    }
    for (int y = 0; y < rect.h; y++) {
        memcpy(row(a, rect, y), a->patch + 4 * (size_t)y * rect.w, (size_t)rect.w * 4);
    }
    a->dirty = rect;
    return true;
}

static int seconds(double d) {
    return (int)fmax(0, fmin(1e8, d));
}
bool gw_labels_draw(gw_labels *a, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                    bool reduced) {
    signature v;
    memset(&v, 0, sizeof v);
    int knobs = 0;
    for (int i = 0; i < l->n; i++) {
        v.controls[i] = l->control[i].rect;
        if (l->control[i].action == GW_ADJUST && knobs < 4) {
            SDL_strlcpy(v.knobs[knobs++], l->control[i].name, USP_NAME);
        }
    }
    v.carousel = l->carousel;
    v.play_finish = l->play_finish;
    v.title = l->hero;
    v.byline = l->byline;
    v.track = l->track;
    v.volume_box = l->volume;
    v.title_scale = l->title_size;
    v.byline_scale = l->byline_size;
    SDL_strlcpy(v.design, l->design, sizeof v.design);
    v.width = (int)l->width;
    v.height = (int)l->height;
    v.seconds = seconds(f->elapsed);
    v.duration = seconds(f->duration);
    if (input->held >= 0 && input->held_action == GW_SEEK) {
        v.seconds = seconds(input->preview * f->duration);
    }
    v.style = style;
    v.repeat = f->repeat;
    v.count = f->count;
    v.reduced = reduced;
    v.playing = f->playing;
    v.shuffle = f->shuffle;
    v.can_like = f->can_like;
    v.liked = f->liked;
    v.can_move = f->can_move;
    v.can_seek = f->can_seek;
    v.connected = f->connected;
    v.volume = f->can_volume;
    v.no_repeat = f->no_repeat;
    v.no_shuffle = f->no_shuffle;
    v.can_start = f->can_start;
    v.queue_pending = f->queue_pending;
    for (int i = 0; i < f->count; i++) {
        SDL_strlcpy(v.tracks[i].title, f->tracks[i].title, sizeof v.tracks[0].title);
        SDL_strlcpy(v.tracks[i].artist, f->tracks[i].artist, sizeof v.tracks[0].artist);
        if (!i) {
            SDL_strlcpy(v.tracks[i].album, f->tracks[i].album, sizeof v.tracks[0].album);
        }
    }
    if (a->rev && !memcmp(&a->last, &v, sizeof v)) {
        return true;
    }
    a->dirty = (SDL_Rect){0};
    bool clock_changed = a->last.seconds != v.seconds;
    if (a->rev && clock_changed) {
        signature before = a->last;
        before.seconds = v.seconds;
        if (!memcmp(&before, &v, sizeof v) && patch_elapsed(a, l, &v)) {
            a->last = v;
            ++a->rev;
            return true;
        }
    }
    if (a->width != v.width || a->height != v.height) {
        uint8_t *buf = realloc(a->rgba, (size_t)v.width * v.height * 4);
        if (!buf) {
            return false;
        }
        a->rgba = buf;
        a->width = v.width;
        a->height = v.height;
    }
    a->n = 0;
    words(a, l, f, &v);
    umber_frame frame = {.commands = a->cmd, .count = a->n, .clips = &a->clips[0][0], .clip_count = a->n};
    if (!umber_cpu_draw(a->cpu, &frame, a->rgba, v.width, v.height)) {
        return false;
    }
    icons(a, l, f, &v);
    a->last = v;
    a->rev++;
    return true;
}
