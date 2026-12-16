#include "scene.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static gw_box box(float x, float y, float w, float h) {
    return (gw_box){x, y, w, h};
}

static gw_box centered(float x, float y, float w, float h) {
    return box(x - w * .5f, y - h * .5f, w, h);
}

static void add(gw_layout *l, gw_box rect, gw_action action, int slot, bool enabled, const char *name) {
    if (l->n >= GW_MAX_CONTROLS) {
        return;
    }
    gw_control *b = &l->control[l->n++];
    *b = (gw_control){.rect = rect, .slot = slot, .action = action, .enabled = enabled};
    snprintf(b->name, sizeof b->name, "%s", name);
}

void gw_layout_build(gw_layout *l, const gw_frame *f, int width, int height, gw_style style, bool reduced) {
    float w = (float)width, h = (float)height;
    bool portrait = w < 1.08f * h, glass = style == GW_GLASS;
    float s = portrait ? fminf(w / 716, h / 1130) : fminf(w / 1260, h / 941);
    *l = (gw_layout){.width = w, .height = h, .scale = s, .portrait = portrait};
    l->title_size = l->byline_size = 1;
    l->card_spacing = l->card_defocus = 1;
    static const char *const titles[GW_STYLES] = {"Glasswave", "Sleeve", "Groove", "Aurora"};
    snprintf(l->design, sizeof l->design, "%s", titles[(unsigned)style < GW_STYLES ? style : GW_GLASS]);
    float margin = portrait ? 35 * s : fmaxf(40 * s, w * .025f);
    float rail = fminf(w - 2 * margin, 1860 * s), left = (w - rail) * .5f;
    float bar = (portrait ? 56 : 36) * s, hit = (portrait ? 78 : 54) * s;
#ifndef GW_SINGLE_STYLE
    float switch_x = portrait || style == GW_AURORA || style == GW_GROOVE ? left + 128 * s : w * .5f;
    add(l, centered(switch_x, bar, (portrait ? 252 : 258) * s, hit), GW_SWITCH, 0, true, "Choose design");
#endif
    {
        l->volume = portrait ? box(w - left - 316 * s, bar - 2 * s, 119 * s, 4 * s)
                             : box(w - left - 380 * s, bar - 2 * s, 202 * s, 4 * s);
        add(l, centered(l->volume.x + l->volume.w * .5f, bar, l->volume.w + 22 * s, hit), GW_VOLUME, 0, f->can_volume,
            "Volume");
    }
    add(l, centered(w - left - 1.7f * hit, bar, hit, hit), GW_MOTION, 0, true,
        reduced ? "Resume motion" : "Reduce motion");
    add(l, centered(w - left - .45f * hit, bar, hit, hit), GW_EXIT, 0, true, "Leave Now Playing");

    float foot_h = s * (portrait ? 251 : 229);
    if (portrait && h > s * 1340) {
        foot_h = 285 * s;
    }
    float foot = h - foot_h;
    l->footer = box(left, foot, rail, foot_h);
    float floor = foot - s * (portrait ? 244 : 207);
    float top = s * (portrait ? 123 : 75);
    float space = floor - top;
    float art_side;
    bool split = !portrait && !glass && style != GW_AURORA;
    float transport_center = .5f * w;
    float x0 = left + (portrait ? 14 : 28) * s;
    float x1 = w - x0;
    if (glass) {
        if (portrait) {
            art_side = fminf(267 * s, space * .328f);
            l->artwork = centered(w * .5f, top + .5f * art_side, art_side, art_side);
            float ty = top + art_side + 15 * s;
            l->hero = box(left, ty, rail, 77 * s);
            l->byline = box(left, ty + 78 * s, rail, 50 * s);
            top = ty + 135 * s;
        } else {
            art_side = fminf(171 * s, space * .40f);
            float start = w * .5f - 370 * s;
            l->artwork = box(start, top, art_side, art_side);
            float tx = start + art_side + 38 * s;
            float tw = w - left - tx - 126 * s;
            l->hero = box(tx, top + 1 * s, tw, art_side * .596f);
            l->byline = box(tx + 3 * s, top + art_side * .574f, tw - 3 * s, art_side * .33f);
            top += art_side * .85f;
        }
        float fieldH = floor - top;
        l->line = top + fieldH * .516f;
        l->radius = fminf(.366f * fieldH, 107 * s);
        l->wave = box(0, top, w, fieldH);
    } else if (style == GW_AURORA) {
        float extent = fminf(space - (portrait ? 178 : 144) * s, rail * .74f);
        art_side = fminf(extent, (portrait ? 485 : 357) * s);
        float ty = top + fmaxf(0, (space - art_side - (portrait ? 174 : 142) * s) * .5f);
        l->artwork = centered(w * .5f, ty + art_side * .5f, art_side, art_side);
        ty += art_side + 14 * s;
        l->hero = box(left, ty, rail, 70 * s);
        l->byline = box(left, ty + 71 * s, rail, 40 * s);
        l->wave = box(left, floor - 24 * s, rail, 48 * s);
        l->line = floor;
    } else if (split) {
        float extent = foot - top;
        art_side = fminf(extent * (style == GW_GROOVE ? .935f : .865f), rail * .445f);
        l->artwork = centered(left + .252f * rail, top + extent * .494f, art_side, art_side);
        x0 = left + rail * .532f;
        x1 = w - left - rail * .035f;
        transport_center = (x0 + x1) * .5f;
        float ty = top + extent * .145f;
        l->hero = box(x0, ty, x1 - x0, 134 * s);
        l->byline = box(x0 + 2 * s, ty + 133 * s, x1 - x0 - 2 * s, 55 * s);
        floor = top + extent * .54f;
        l->wave = box(x0 - 12 * s, floor - 24 * s, x1 - x0 + 24 * s, 52 * s);
        l->line = floor;
    } else {
        float edge = fminf(space - (portrait ? 174 : 148) * s, rail * .84f);
        art_side = fminf(edge, (portrait ? 568 : 476) * s);
        float y = top + fmaxf(0, (space - edge - (portrait ? 174 : 148) * s) * .5f);
        y += fmaxf(0, edge - art_side) * .5f;
        l->artwork = centered(w * .5f, y + art_side * .5f, art_side, art_side);
        float ty = y + art_side + 14 * s;
        l->hero = box(left, ty, rail, 74 * s);
        l->byline = box(left, ty + 76 * s, rail, 42 * s);
        l->wave = box(left, floor - 27 * s, rail, 54 * s);
        l->line = floor;
    }
    float buttonY = (floor + foot) * .5f + 5 * s;
    float keyD = (portrait ? 165 : split ? 123 : 149) * s;
    l->dial = centered(transport_center, buttonY, keyD, keyD);
    l->track = box(x0, floor - 1.5f * s, x1 - x0, 3 * s);
    bool active = f->connected && f->count > 0;
    float likeX =
        glass && !portrait ? fminf(w - left - hit * .5f, l->hero.x + l->hero.w + 34 * s) : w - left - hit * .5f;
    float likeY = l->byline.y + l->byline.h * .5f;
    if (f->can_like) {
        if (split) {
            likeX = x1 - hit * .5f;
            l->byline.w -= hit;
        } else if (portrait) {
            l->byline.x += hit;
            l->byline.w -= 2 * hit;
        }
        add(l, centered(likeX, likeY, hit, hit), GW_LIKE, 0, active, f->liked ? "Unlike" : "Like");
    }
    float seekTop = glass ? l->wave.y : floor - 26 * s;
    add(l, split ? l->wave : box(0, seekTop, w, floor + 22 * s - seekTop), GW_SEEK, 0,
        active && f->can_seek && f->duration > 0, "Seek");
    float far = fminf((split ? x1 - x0 : rail) * .424f, 323 * s), near = fminf(far * .56f, 180 * s);
    float transportHit = fminf((portrait ? 85 : 74) * s, far - near - 3 * s);
    add(l, centered(transport_center - far, buttonY, transportHit, transportHit), GW_SHUFFLE, 0,
        active && !f->no_shuffle, f->shuffle ? "Shuffle off" : "Shuffle on");
    add(l, centered(transport_center - near, buttonY, transportHit, transportHit), GW_PREVIOUS, 0, active,
        "Previous track");
    add(l, l->dial, GW_TOGGLE, 0, active || (f->connected && f->can_start),
        f->playing     ? "Pause"
        : f->can_start ? "Play queue"
                       : "Play");
    add(l, centered(transport_center + near, buttonY, transportHit, transportHit), GW_FORWARD, 0, active, "Next track");
    add(l, centered(transport_center + far, buttonY, transportHit, transportHit), GW_REPEAT, 0, active && !f->no_repeat,
        f->repeat == 0   ? "Repeat all"
        : f->repeat == 1 ? "Repeat one"
                         : "Repeat off");
    float heading = (portrait ? 72 : 50) * s;
    add(l, box(w - left - 200 * s, foot, 200 * s, heading), GW_QUEUE, 0, true, "Open queue");
    int cols = portrait ? 3 : (rail / s < 1430 ? 4 : 5);
    float stride = rail / (float)cols;
    l->visible = f->count > cols ? cols : f->count > 0 ? f->count - 1 : 0;
    for (int i = 0; i < l->visible; i++) {
        float x = left + (float)i * stride, y = foot + heading;
        float side = fminf(foot_h - heading - 34 * s, stride * (portrait ? .67f : .422f));
        l->cards[i] = box(x, y, stride, foot_h - heading - 8 * s);
        l->covers[i] = box(x + (portrait ? (stride - side) * .5f : 0), y + 6 * s, side, side);
        char name[320];
        snprintf(name, sizeof name, "Play %s", f->tracks[i + 1].title);
        add(l, l->cards[i], GW_PLAY, i + 1, active && f->tracks[i + 1].id[0], name);
    }
}
