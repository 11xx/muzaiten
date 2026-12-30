#include "ui_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "extension preferences line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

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

static mzt_ui *open_ui(mzt_renderer *renderer, const mzt_paths *paths) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, paths);
    mzt_ext_prefs_load(ui);
    return ui;
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "", dir[PATH_MAX], file[PATH_MAX + 32];
    mzt_paths_state_dir_umber(&paths, dir, sizeof(dir));
    snprintf(file, sizeof(file), "%s/extensions_prefs.json", dir);
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);

    mzt_ui *ui = open_ui(renderer, &paths);
    mzt_ext_dest_set_hidden(ui, "org.example.one", "charts", true);
    mzt_ext_shelf_set_hidden(ui, "org.example.one", "home", "new \"releases\"", true);
    struct stat st;
    CHECK(stat(file, &st) == 0 && st.st_size > 0);
    if (st.st_dev != flushed_dev || st.st_ino != flushed_ino || st.st_size != flushed_size) {
        fprintf(stderr, "extensions_prefs.json was published without flushing its contents\n");
        abort();
    }

    /* A failed flush keeps the previous choices and leaves nothing behind. */
    flush_fails = true;
    mzt_ext_dest_set_hidden(ui, "org.example.one", "podcasts", true);
    flush_fails = false;
    mzt_ui_destroy(ui);
    ui = open_ui(renderer, &paths);
    CHECK(mzt_ext_dest_is_hidden(ui, "org.example.one", "charts"));
    CHECK(!mzt_ext_dest_is_hidden(ui, "org.example.one", "podcasts"));
    CHECK(mzt_ext_shelf_is_hidden(ui, "org.example.one", "home", "new \"releases\""));
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    return 0;
}
