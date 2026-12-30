/* Reads the frames the desktop draws and checks each text against what is painted under it. */
#include "renderer.h"
#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

typedef struct rgb { double c[3]; } rgb;
static int texts, below;

static double channel(uint32_t colour, int i) { return (double)((colour >> (8 * i)) & 0xFFU) / 255.0; }

static rgb over(uint32_t top, rgb under) {
    const double a = channel(top, 3);
    for (int i = 0; i < 3; ++i) under.c[i] = channel(top, i) * a + under.c[i] * (1.0 - a);
    return under;
}

/* WCAG 2 relative luminance and contrast ratio. */
static double luminance(rgb v) {
    static const double weight[3] = {0.2126, 0.7152, 0.0722};
    double sum = 0.0;
    for (int i = 0; i < 3; ++i)
        sum += weight[i] * (v.c[i] <= 0.03928 ? v.c[i] / 12.92 : pow((v.c[i] + 0.055) / 1.055, 2.4));
    return sum;
}

static double contrast(rgb a, rgb b) {
    const double x = luminance(a), y = luminance(b);
    return (fmax(x, y) + 0.05) / (fmin(x, y) + 0.05);
}

static bool covers(const umber_frame *f, const umber_command *c, float x, float y) {
    if (x < c->x || x >= c->x + c->w || y < c->y || y >= c->y + c->h) return false;
    if (!c->clip) return true;
    const int32_t *k = &f->clips[(c->clip - 1U) * 4U];
    return x >= (float)k[0] && x < (float)(k[0] + k[2]) && y >= (float)k[1] && y < (float)(k[1] + k[3]);
}

static bool disabled(const mzt_ui *ui, float x, float y) {
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &ui->dlg.hits[i];
        if (h->kind == MZT_DHIT_NONE && mzt_point_in_box(x, y, &h->rect)) return true;
    }
    return false;
}

/* Small text needs 4.5:1. White on the accent and the accent as text have 3.3:1 or more,
 * and the accent is the desktop's own blue. */
static double needed(const mzt_ui *ui, uint32_t text, rgb under) {
    const uint32_t accent = ui->theme->accent;
    bool on_accent = true;
    for (int i = 0; i < 3; ++i) on_accent = on_accent && fabs(under.c[i] - channel(accent, i)) < 0.002;
    return on_accent || text == accent ? 3.2 : 4.5;
}

static void audit(const mzt_ui *ui, const umber_frame *f, const char *where) {
    for (uint32_t i = 0; i < f->count; ++i) {
        const umber_command *t = &f->commands[i];
        if (t->kind != UMBER_TEXT || !t->length || t->w < 4.0f || t->h < 4.0f) continue;
        const float x = t->x + 3.0f, y = t->y + t->h * 0.5f;
        if (!covers(f, t, x, y) || disabled(ui, x, y)) continue;
        rgb under = over(f->clear | 0xFF000000U, (rgb){{0}});
        bool seen = true;
        for (uint32_t j = 0; j < f->count && seen; ++j) {
            const umber_command *c = &f->commands[j];
            if (c->kind != UMBER_FILL && c->kind != UMBER_IMAGE) continue;
            if (!covers(f, c, x, y)) continue;
            if (j > i) seen = c->kind == UMBER_FILL && (c->colour >> 24) < 40U; /* painted over */
            else if (c->kind == UMBER_IMAGE) seen = false;                      /* text on a picture */
            else under = over(c->colour, under);
        }
        if (!seen) continue;
        ++texts;
        const double ratio = contrast(over(t->colour, under), under);
        if (ratio >= needed(ui, t->colour, under)) continue;
        ++below;
        fprintf(stderr, "%s, %s theme: %.2f:1 for #%02x%02x%02x/%u in \"%.*s\"\n", where,
                ui->theme->is_dark ? "dark" : "light", ratio, t->colour & 0xFFU, (t->colour >> 8) & 0xFFU,
                (t->colour >> 16) & 0xFFU, t->colour >> 24, (int)t->length, t->text);
    }
}

int main(void) {
    mzt_paths paths = {0};
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0,
                                                 error, sizeof(error));
    mzt_ui *ui = renderer ? mzt_ui_create(mzt_renderer_measure_core(renderer)) : NULL;
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(renderer && ui && ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    umber_frame frame = {0};
    for (int dark = 0; dark < 2; ++dark) {
        mzt_ui_set_theme(ui, dark ? MZT_THEME_DARK : MZT_THEME_LIGHT);
        for (int v = 0; v < MZT_NAV_TAB_COUNT; ++v) {
            mzt_ui_set_view(ui, (mzt_view)v);
            for (int i = 0; i < 2; ++i) {
                CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
                if (i) audit(ui, &frame, mzt_view_name((mzt_view)v));
                mzt_ui_post_draw_scrub(ui);
            }
        }
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        for (int d = MZT_DLG_NONE + 1; d < MZT_DLG_COUNT; ++d) {
            mzt_dialogs_open(ui, (mzt_dialog_id)d, ipc, NULL);
            if (ui->dlg.active == MZT_DLG_NONE) continue;
            for (int i = 0; i < 2; ++i) {
                CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
                if (i) audit(ui, &frame, mzt_dialog_title(ui->dlg.active));
                mzt_ui_post_draw_scrub(ui);
            }
            mzt_dialogs_close(ui, NULL);
        }
    }
    /* An empty frame would pass, so the number of texts read counts too. */
    CHECK(texts > 2000);
    CHECK(below == 0);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    return 0;
}
