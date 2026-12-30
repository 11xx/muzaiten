#include "ui_internal.h"

#include <SDL3/SDL.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "cover-cache:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static const mzt_theme *theme;

static void write_cover(const char *path, uint8_t red, uint8_t blue) {
    SDL_Surface *s = SDL_CreateSurface(2, 2, SDL_PIXELFORMAT_RGBA32);
    CHECK(s && SDL_FillSurfaceRect(s, NULL, SDL_MapSurfaceRGBA(s, red, 0, blue, 255)));
    CHECK(SDL_SavePNG(s, path));
    SDL_DestroySurface(s);
}

static uint32_t show(mzt_icon_bank *bank, const char *path, uint8_t *red, uint8_t *blue) {
    double deadline = mzt_now_ms() + 5000.0;
    uint32_t slot = 0;
    do {
        mzt_icon_bank_begin_frame(bank);
        (void)mzt_icon_bank_pump_decoded(bank, renderer, 8);
        slot = mzt_icon_bank_resolve_png_file(bank, renderer, theme, path, red, NULL, blue);
        mzt_icon_bank_end_frame(bank);
        if (!mzt_icon_bank_has_pending(bank)) break;
        SDL_Delay(1);
    } while (mzt_now_ms() < deadline);
    return slot;
}

/* Two covers whose paths differ only near the end stay two covers, and
 * clearing one by its path leaves the other alone. */
static void long_paths(const char *root, bool sync) {
    char dir[PATH_MAX - 64];
    size_t len = (size_t)snprintf(dir, sizeof(dir), "%s/%s", root, sync ? "sync" : "async");
    CHECK(mkdir(dir, 0700) == 0);
    while (len < 700) {
        len += (size_t)snprintf(dir + len, sizeof(dir) - len, "/%0100d", 0);
        CHECK(mkdir(dir, 0700) == 0);
    }
    char first[PATH_MAX], second[PATH_MAX];
    snprintf(first, sizeof(first), "%s/first.png", dir);
    snprintf(second, sizeof(second), "%s/second.png", dir);
    write_cover(first, 255, 0);
    write_cover(second, 0, 255);

    mzt_icon_bank *bank = calloc(1, sizeof(*bank));
    CHECK(bank);
    mzt_icon_bank_init(bank);
    mzt_icon_bank_set_sync_decode(bank, sync);
    uint8_t red = 0, blue = 0;
    uint32_t a = show(bank, first, &red, &blue);
    CHECK(a >= MZT_IMG_COVER_BASE && red > 200 && blue < 50);
    uint32_t b = show(bank, second, &red, &blue);
    CHECK(b >= MZT_IMG_COVER_BASE && b != a && red < 50 && blue > 200);

    /* A replaced file is read again once its path is cleared. */
    CHECK(unlink(first) == 0);
    write_cover(first, 255, 255);
    struct timespec past[2] = {{.tv_sec = 1}, {.tv_sec = 1}};
    CHECK(utimensat(AT_FDCWD, first, past, 0) == 0);
    CHECK(show(bank, first, &red, &blue) == a && blue < 50);
    mzt_icon_bank_invalidate_png(bank, first);
    (void)show(bank, first, &red, &blue);
    (void)show(bank, first, &red, &blue);
    CHECK(red > 200 && blue > 200);
    CHECK(show(bank, second, &red, &blue) == b && red < 50 && blue > 200);

    mzt_icon_bank_invalidate_png(bank, NULL);
    CHECK(show(bank, second, &red, &blue) >= MZT_IMG_COVER_BASE && red < 50 && blue > 200);
    mzt_icon_bank_destroy(bank);
    free(bank);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    char base[PATH_MAX];
    snprintf(base, sizeof(base), "%s/covers.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    CHECK(mkdtemp(base));
    mzt_paths paths = {0};
    char why[256] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 320, 240, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    theme = mzt_theme_get(MZT_THEME_DARK);
    long_paths(base, true);
    long_paths(base, false);
    mzt_renderer_destroy(renderer);
    puts("Umber cover cache passed");
    return 0;
}
