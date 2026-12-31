#define _GNU_SOURCE
#if !defined(MUZAITEN_HAVE_FONTCONFIG) || !MUZAITEN_HAVE_FONTCONFIG
int main(void) { return 0; }
#else
#include "renderer.h"

#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "fonts:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

/* A system that keeps every font outside the folders the desktop knows. */
int access(const char *path, int mode) {
    if (!strncmp(path, "/usr/share/fonts/", 17)) return -1;
    return (int)syscall(SYS_faccessat, AT_FDCWD, path, mode);
}

static void link_font(const char *family, const char *dir, const char *name) {
    FcPattern *pat = FcNameParse((const FcChar8 *)family);
    CHECK(pat);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, pat, &result);
    FcChar8 *file = NULL;
    CHECK(match && FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch);
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(symlink((const char *)file, path) == 0);
    FcPatternDestroy(match);
    FcPatternDestroy(pat);
}

static mzt_renderer *open_renderer(char *why, size_t size) {
    return mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, NULL, 0, why, size);
}

static float width(mzt_renderer *r, int weight, uint32_t family) {
    umber_text_sel_rect rect[4] = {0};
    const uint32_t n = mzt_renderer_text_selection_rects(r, "Blue in Green", 13, 13, weight, family, 0, 13, rect, 4);
    return n ? rect[0].width : 0;
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    CHECK(tmp);
    char dir[PATH_MAX - 64], conf[PATH_MAX], why[256] = "";
    snprintf(dir, sizeof(dir), "%s/fonts.XXXXXX", tmp);
    CHECK(mkdtemp(dir));
    snprintf(conf, sizeof(conf), "%s/fonts.conf", dir);
    FILE *f = fopen(conf, "w");
    CHECK(f);
    fprintf(f, "<fontconfig><dir>%s</dir><cachedir>%s/cache</cachedir></fontconfig>", dir, dir);
    CHECK(fclose(f) == 0);

    CHECK(FcInit());
    link_font("sans-serif", dir, "sans.ttf");
    link_font("sans-serif:bold", dir, "sans-bold.ttf");
    link_font("monospace", dir, "mono.ttf");
    CHECK(setenv("FONTCONFIG_FILE", conf, 1) == 0);
    mzt_renderer *r = open_renderer(why, sizeof(why));
    CHECK(r);
    CHECK(width(r, 400, 0) > 0);
    CHECK(width(r, 700, 0) > 0);
    CHECK(width(r, 400, 1) > 0);
    mzt_renderer_destroy(r);

    static const char *const names[] = {"sans.ttf", "sans-bold.ttf", "mono.ttf"};
    for (int i = 0; i < 3; ++i) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        CHECK(unlink(path) == 0);
    }
    CHECK(!open_renderer(why, sizeof(why)));
    CHECK(strstr(why, "font"));
    return 0;
}
#endif
