#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "cover-previews:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { COVERS = MZT_PLACEHOLDER_POOL_SLOTS + 40, FIRST = MZT_IMG_PLACEHOLDER_BASE };

/* Asks for the preview of every cover, as one frame with all of them does. */
static int frame(mzt_icon_bank *bank, mzt_renderer *renderer, int first) {
    uint8_t taken[MZT_PLACEHOLDER_POOL_SLOTS] = {0};
    int drawn = 0;
    int shared = 0;
    mzt_icon_bank_begin_frame(bank);
    for (int i = first; i < first + COVERS; ++i) {
        /* A square preview: 5 header bytes, then 19 for the detail and one for the shape. */
        uint8_t bytes[25] = {(uint8_t)i, (uint8_t)(i >> 8), 0x10, 0x07, 0x10};
        bytes[24] = 0xFF;
        const uint32_t slot = mzt_icon_bank_resolve_placeholder(bank, renderer, bytes, sizeof(bytes));
        if (slot == 0U) continue;
        ++drawn;
        shared += taken[slot - FIRST]++ != 0;
    }
    if (shared) fprintf(stderr, "%d covers took the preview of another one on screen\n", shared);
    CHECK(shared == 0);
    return drawn;
}

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);
    mzt_icon_bank *bank = calloc(1, sizeof(*bank));
    CHECK(bank);
    mzt_icon_bank_init(bank);

    CHECK(frame(bank, renderer, 0) == MZT_PLACEHOLDER_POOL_SLOTS);
    CHECK(frame(bank, renderer, 0) == MZT_PLACEHOLDER_POOL_SLOTS);
    /* Covers that scroll into view still replace those that left it. */
    CHECK(frame(bank, renderer, 1000) == MZT_PLACEHOLDER_POOL_SLOTS);

    mzt_icon_bank_destroy(bank);
    free(bank);
    mzt_renderer_destroy(renderer);
    puts("Umber cover previews passed");
    return 0;
}
