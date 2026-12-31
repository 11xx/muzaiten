#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "skin sizes line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_ui *ui;

static float text_size(uint32_t style) {
    return mzt_style_info_for(ui, style).size;
}

static float body(const mzt_ui *u) { (void)u; return text_size(STYLE_BODY); }
static float small(const mzt_ui *u) { (void)u; return text_size(STYLE_SMALL); }

static const struct {
    const char *section, *key;
    float (*used)(const mzt_ui *);
    float lowest, highest;    /* The file may hold these. */
    float smallest, largest;  /* The window uses this much of them. */
} sizes[] = {
    {"geometry", "menu height", mzt_ui_menu_height, 12.0f, 128.0f, 18.0f, 36.0f},
    {"geometry", "nav height", mzt_ui_nav_height, 16.0f, 128.0f, 24.0f, 48.0f},
    {"geometry", "player height", mzt_ui_player_height, 24.0f, 256.0f, 48.0f, 96.0f},
    {"radius", "control r", mzt_ui_control_radius, 0.0f, 64.0f, 0.0f, 12.0f},
    {"radius", "card r", mzt_ui_card_radius, 0.0f, 64.0f, 0.0f, 16.0f},
    {"type", "body size", body, 6.0f, 64.0f, 8.0f, 0.0f},
    {"type", "small size", small, 6.0f, 64.0f, 8.0f, 0.0f},
};

static float with(size_t i, float value) {
    char text[128], err[256] = "";
    int n = snprintf(text, sizeof(text), "[%s]\n%s %.2f\n", sizes[i].section, sizes[i].key, (double)value);
    mzt_skin_init_defaults(&ui->skin);
    CHECK(mzt_skin_parse(&ui->skin, text, (size_t)n, "own.skin", err, sizeof(err)));
    return sizes[i].used(ui);
}

int main(void) {
    ui = calloc(1U, sizeof(*ui));
    CHECK(ui);
    mzt_layout_apply_preset(&ui->layout, MZT_PRESET_CLASSIC);
    int wrong = 0;
    for (size_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        /* A larger value never makes anything smaller. */
        float before = with(i, sizes[i].lowest);
        for (float v = sizes[i].lowest; v <= sizes[i].highest; v += 0.5f) {
            /* 62 is the built-in height, which leaves the choice to the layout. */
            if (sizes[i].used == mzt_ui_player_height && fabsf(v - 62.0f) <= 0.5f) continue;
            float used = with(i, v);
            if (used + 0.01f < before) {
                fprintf(stderr, "%s %.1f gives %.1f, less than the %.1f before it\n", sizes[i].key,
                        (double)v, (double)used, (double)before);
                ++wrong;
                break;
            }
            before = used;
        }
        if (sizes[i].largest <= 0.0f) continue;
        if (with(i, sizes[i].lowest) != sizes[i].smallest || with(i, sizes[i].highest) != sizes[i].largest) {
            fprintf(stderr, "%s runs from %.1f to %.1f\n", sizes[i].key, (double)with(i, sizes[i].lowest),
                    (double)with(i, sizes[i].highest));
            ++wrong;
        }
    }
    CHECK(wrong == 0);

    mzt_skin_init_defaults(&ui->skin);
    CHECK(mzt_ui_menu_height(ui) == 22.0f && mzt_ui_nav_height(ui) == 34.0f && mzt_ui_player_height(ui) == 62.0f);
    CHECK(text_size(STYLE_BODY) == mzt_style_info(STYLE_BODY).size);
    ui->layout.player_bar_height = 120.0f;
    CHECK(mzt_ui_player_height(ui) == 96.0f);
    ui->layout.player_bar_height = 80.0f;
    CHECK(mzt_ui_player_height(ui) == 80.0f);
    free(ui);
    return 0;
}
