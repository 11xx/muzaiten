#include "layout_config.h"
#include "mzt_layout_dsl.h"
#include "mzt_skin.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "layout flush line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static bool flush_fails;
static dev_t flushed_dev;
static ino_t flushed_ino;
static off_t flushed_size;

/* Stands in for the libc call of the linked desktop objects. */
int fsync(int fd) {
    struct stat st;
    if (flush_fails) {
        errno = EIO;
        return -1;
    }
    if (fstat(fd, &st) == 0) {
        flushed_dev = st.st_dev;
        flushed_ino = st.st_ino;
        flushed_size = st.st_size;
    }
    return 0;
}

static void check_flushed(const char *path) {
    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size > 0);
    if (st.st_dev != flushed_dev || st.st_ino != flushed_ino || st.st_size != flushed_size) {
        fprintf(stderr, "%s was published without flushing its contents\n", path);
        abort();
    }
}

static char *contents(const char *path) {
    FILE *fp = fopen(path, "rb");
    CHECK(fp);
    char *text = calloc(1, 65536);
    CHECK(text && fread(text, 1, 65535, fp) > 0 && fclose(fp) == 0);
    return text;
}

int main(void) {
    char dir[PATH_MAX], layout_path[PATH_MAX + 32], skin_path[PATH_MAX + 32], err[256] = "";
    snprintf(dir, sizeof(dir), "%s/layout-flush.XXXXXX", getenv("TMPDIR"));
    CHECK(mkdtemp(dir));
    snprintf(layout_path, sizeof(layout_path), "%s/own.layout", dir);
    snprintf(skin_path, sizeof(skin_path), "%s/own.skin", dir);

    mzt_layout_config layout;
    mzt_layout_apply_preset(&layout, MZT_PRESET_CLASSIC);
    CHECK(mzt_layout_dsl_save_file(&layout, layout_path, err, sizeof(err)));
    check_flushed(layout_path);

    mzt_skin skin;
    mzt_skin_init_defaults(&skin);
    CHECK(mzt_skin_save_file(&skin, skin_path, err, sizeof(err)));
    check_flushed(skin_path);

    /* A failed flush reports an error and leaves the previous file alone. */
    char *before = contents(layout_path);
    layout.artist_sidebar_width += 40.0f;
    flush_fails = true;
    CHECK(!mzt_layout_dsl_save_file(&layout, layout_path, err, sizeof(err)) && err[0]);
    char *after = contents(layout_path);
    CHECK(strcmp(before, after) == 0);
    free(before);
    free(after);
    return 0;
}
