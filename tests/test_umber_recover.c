#include "renderer.h"
#include "ui.h"

#include "../third_party/umber-shell/src/host/ush_host_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "recover:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { ICON = 40, COVER = MZT_RENDERER_COVER_BASE };

static void lose_device(void *data, ush_host *h, const umber_frame *frame, uint64_t gen, ush_draw_outcome *out) {
    (void)data; (void)h; (void)frame; (void)gen;
    *out = (ush_draw_outcome){.backend_lost = true};
}

static uint64_t presented(mzt_renderer *r) {
    ush_host_stats st;
    CHECK(mzt_renderer_host_stats(r, &st));
    return st.presented_frames;
}

/* One full-size picture from SLOT, returned as the colour in the middle. */
static uint32_t draw(mzt_renderer *r, uint32_t slot) {
    umber_command cmd = {.kind = UMBER_IMAGE, .w = 64, .h = 64, .colour = 0xFFFFFFFFU, .ref = slot};
    umber_frame frame = {.commands = &cmd, .count = 1};
    const uint8_t *px;
    int w, h;
    if (!mzt_renderer_draw(r, &frame, true, true) || !mzt_renderer_captured_rgba(r, &px, &w, &h)) return 0;
    const uint8_t *mid = px + ((size_t)(h / 2) * (size_t)w + (size_t)(w / 2)) * 4U;
    return (uint32_t)mid[0] << 16 | (uint32_t)mid[1] << 8 | mid[2];
}

int main(void) {
    char why[256] = "";
    mzt_renderer *r = mzt_renderer_create(MZT_BACKEND_CPU, 64, 64, true, true, NULL, NULL, 0, why, sizeof(why));
    if (!r) fprintf(stderr, "%s\n", why);
    CHECK(r);
    static uint8_t red[4 * 4 * 4], blue[4 * 4 * 4];
    for (size_t i = 0; i < sizeof(red); i += 4) {
        memcpy(red + i, "\xff\0\0\xff", 4);
        memcpy(blue + i, "\0\0\xff\xff", 4);
    }
    CHECK(mzt_renderer_set_image(r, ICON, 4, 4, red));
    CHECK(mzt_renderer_set_cover_image(r, COVER, 4, 4, blue, 7));
    CHECK(draw(r, ICON) == 0xFF0000U);
    CHECK(draw(r, COVER) == 0x0000FFU);
    CHECK(!mzt_renderer_lost(r));

    /* The graphics driver resets while the window is open. */
    for (int round = 0; round < 2; ++round) {
        ush_host_set_draw_exec_hook(mzt_renderer_host(r), lose_device, NULL);
        umber_frame empty = {0};
        (void)mzt_renderer_draw(r, &empty, false, true);
        for (int i = 0; i < 2000 && !mzt_renderer_lost(r); ++i) SDL_Delay(1);
        CHECK(mzt_renderer_lost(r));
        (void)mzt_renderer_service_host(r);

        CHECK(mzt_renderer_recover(r, 64, 64));
        CHECK(!mzt_renderer_lost(r));
        CHECK(mzt_renderer_measure_core(r) && presented(r) == 0);
        CHECK(draw(r, ICON) == 0xFF0000U);
        /* The interface asks for a cover again once its slot reads as lost. */
        CHECK(mzt_renderer_image_was_lost(r, COVER));
        CHECK(mzt_renderer_set_cover_image(r, COVER, 4, 4, blue, 7));
        CHECK(draw(r, COVER) == 0x0000FFU);
    }
    /* A third loss in a row means that no renderer works here. */
    CHECK(!mzt_renderer_recover(r, 64, 64));
    mzt_renderer_destroy(r);
    return 0;
}
