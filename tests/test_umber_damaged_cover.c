#include "ui_internal.h"

#include <SDL3/SDL.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "damaged-cover:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static mzt_icon_bank *bank;
static const mzt_theme *theme;

static uint32_t frame(const char *path) {
    mzt_icon_bank_begin_frame(bank);
    (void)mzt_icon_bank_pump_decoded(bank, renderer, 8);
    uint32_t slot = mzt_icon_bank_resolve_png_file(bank, renderer, theme, path, NULL, NULL, NULL);
    mzt_icon_bank_end_frame(bank);
    return slot;
}

/* Draws until the file has been read, and returns the slot of the frame that shows the result. */
static uint32_t settle(const char *path) {
    double deadline = mzt_now_ms() + 5000.0;
    for (;;) {
        pthread_mutex_lock(&bank->mu);
        bool done = bank->completed_count > 0U;
        pthread_mutex_unlock(&bank->mu);
        uint32_t slot = frame(path);
        if (done) return slot;
        CHECK(mzt_now_ms() < deadline);
        SDL_Delay(1);
    }
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/damaged-cover.png", tmp && *tmp ? tmp : "/tmp");
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite("not a picture", 1, 13, f) == 13 && fclose(f) == 0);

    mzt_paths paths = {0};
    char why[256] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 320, 240, true, false, NULL, &paths, 0, why, sizeof(why));
    bank = calloc(1, sizeof(*bank));
    CHECK(renderer && bank);
    theme = mzt_theme_get(MZT_THEME_DARK);
    mzt_icon_bank_init(bank);
    mzt_icon_bank_set_sync_decode(bank, false);

    /* One read is enough to know that the file is not a picture. */
    CHECK(settle(path) == MZT_IMG_ALBUM_FALLBACK_DARK);
    CHECK(!mzt_icon_bank_has_pending(bank));
    for (int i = 0; i < 20; ++i) CHECK(frame(path) == MZT_IMG_ALBUM_FALLBACK_DARK);
    CHECK(!mzt_icon_bank_has_pending(bank));

    /* Clearing the path after the file changed reads it at once. */
    SDL_Surface *s = SDL_CreateSurface(2, 2, SDL_PIXELFORMAT_RGBA32);
    CHECK(s && SDL_SavePNG(s, path));
    SDL_DestroySurface(s);
    mzt_icon_bank_invalidate_png(bank, path);
    CHECK(settle(path) >= MZT_IMG_COVER_BASE);

    /* A picture that turns into a damaged file gives way to the placeholder. */
    f = fopen(path, "wb");
    CHECK(f && fwrite("damaged", 1, 7, f) == 7 && fclose(f) == 0);
    mzt_icon_bank_invalidate_png(bank, path);
    CHECK(settle(path) == MZT_IMG_ALBUM_FALLBACK_DARK && !mzt_icon_bank_has_pending(bank));

    /* Without a notice about the file, a later frame asks again. */
    for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) bank->covers[i].retry_ms = 0.0;
    (void)frame(path);
    CHECK(mzt_icon_bank_has_pending(bank));

    mzt_icon_bank_destroy(bank);
    free(bank);
    mzt_renderer_destroy(renderer);
    puts("Umber damaged cover passed");
    return 0;
}
