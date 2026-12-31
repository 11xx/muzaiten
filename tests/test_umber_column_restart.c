#include "layout_config.h"
#include "mzt_layout_dsl.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "column restart line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static const struct {
    const char *name;
    size_t offset;
} tables[] = {
    {"library", offsetof(mzt_layout_config, track_cols)},
    {"queue", offsetof(mzt_layout_config, queue_cols)},
    {"playlists", offsetof(mzt_layout_config, playlist_cols)},
    {"files", offsetof(mzt_layout_config, files_cols)},
    {"history", offsetof(mzt_layout_config, history_cols)},
    {"extensions", offsetof(mzt_layout_config, ext_track_cols)},
};

int main(void) {
    int changed = 0;
    for (int preset = 0; preset <= MZT_PRESET_COMPACT; ++preset) {
        mzt_layout_config before, after;
        mzt_layout_apply_preset(&before, (mzt_preset)preset);
        char text[MZT_LAYOUT_DSL_CAP], err[256] = "";
        size_t len = mzt_layout_dsl_format(&before, text, sizeof(text));
        CHECK(len > 0U && mzt_layout_dsl_parse(&after, text, len, "saved", err, sizeof(err)));
        for (size_t t = 0U; t < sizeof(tables) / sizeof(tables[0]); ++t) {
            const mzt_col_table *a = (const mzt_col_table *)((const char *)&before + tables[t].offset);
            const mzt_col_table *b = (const mzt_col_table *)((const char *)&after + tables[t].offset);
            CHECK(a->count > 0 && a->count == b->count);
            for (int i = 0; i < a->count; ++i) {
                const mzt_col_spec *x = &a->cols[i], *y = &b->cols[i];
                CHECK(strcmp(x->key, y->key) == 0 && strcmp(x->label, y->label) == 0);
                CHECK(x->baseline_width == y->baseline_width && x->min_width == y->min_width);
                CHECK(x->priority == y->priority && x->absorber == y->absorber && x->visible == y->visible);
                if (x->right_align == y->right_align) continue;
                fprintf(stderr, "%s column \"%s\" moves from %s to %s after a restart\n", tables[t].name, x->label,
                        x->right_align ? "right" : "left", y->right_align ? "right" : "left");
                ++changed;
            }
        }
    }
    CHECK(changed == 0);
    return 0;
}
