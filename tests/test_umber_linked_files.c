#include "layout_config.h"
#include "mzt_layout_dsl.h"
#include "mzt_skin.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "linked files line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static void check_link(const char *path) {
    struct stat st;
    CHECK(lstat(path, &st) == 0);
    if (S_ISLNK(st.st_mode)) return;
    fprintf(stderr, "%s was a link and is now a file of its own\n", strrchr(path, '/') + 1);
    abort();
}

int main(void) {
    char dir[PATH_MAX - 64], kept[PATH_MAX], link_path[PATH_MAX], err[256] = "";
    snprintf(dir, sizeof(dir), "%s/linked-files.XXXXXX", getenv("TMPDIR"));
    CHECK(mkdtemp(dir));
    snprintf(kept, sizeof(kept), "%s/kept", dir);
    CHECK(mkdir(kept, 0700) == 0);

    mzt_layout_config layout, loaded;
    mzt_layout_apply_preset(&layout, MZT_PRESET_CLASSIC);
    snprintf(kept, sizeof(kept), "%s/kept/own.layout", dir);
    snprintf(link_path, sizeof(link_path), "%s/own.layout", dir);
    CHECK(mzt_layout_dsl_save_file(&layout, kept, err, sizeof(err)));
    CHECK(symlink("kept/own.layout", link_path) == 0);
    layout.artist_sidebar_width += 40.0f;
    CHECK(mzt_layout_dsl_save_file(&layout, link_path, err, sizeof(err)));
    check_link(link_path);
    CHECK(mzt_layout_dsl_load_file(&loaded, kept, err, sizeof(err)));
    CHECK(fabsf(loaded.artist_sidebar_width - layout.artist_sidebar_width) < 0.5f);

    mzt_skin skin, read_back;
    mzt_skin_init_defaults(&skin);
    snprintf(kept, sizeof(kept), "%s/kept/own.skin", dir);
    snprintf(link_path, sizeof(link_path), "%s/own.skin", dir);
    CHECK(mzt_skin_save_file(&skin, kept, err, sizeof(err)));
    CHECK(symlink(kept, link_path) == 0);
    skin.dark.row_alt = MZT_RGBA(1, 2, 3, 255);
    CHECK(mzt_skin_save_file(&skin, link_path, err, sizeof(err)));
    check_link(link_path);
    mzt_skin_init_defaults(&read_back);
    CHECK(mzt_skin_load_file(&read_back, kept, err, sizeof(err)) && read_back.dark.row_alt == skin.dark.row_alt);

    /* A private file stays private, also behind a link. */
    CHECK(chmod(kept, 0600) == 0);
    CHECK(mzt_skin_save_file(&skin, link_path, err, sizeof(err)));
    struct stat st;
    CHECK(stat(kept, &st) == 0 && (st.st_mode & 0777) == 0600);

    /* A file that already has the name of the temporary copy is not ours. */
    char taken[PATH_MAX + 64];
    snprintf(taken, sizeof(taken), "%s.tmp.%ld", kept, (long)getpid());
    FILE *other = fopen(taken, "w");
    CHECK(other && fclose(other) == 0);
    snprintf(taken, sizeof(taken), "%s.tmp.%ld.0", kept, (long)getpid());
    other = fopen(taken, "w");
    CHECK(other && fclose(other) == 0);
    CHECK(mzt_skin_save_file(&skin, link_path, err, sizeof(err)));
    CHECK(access(taken, F_OK) == 0);
    snprintf(taken, sizeof(taken), "%s.tmp.%ld", kept, (long)getpid());
    CHECK(access(taken, F_OK) == 0);

    /* The folder behind a link may be away for a while. The link stays, and the save fails. */
    snprintf(link_path, sizeof(link_path), "%s/lost.layout", dir);
    CHECK(symlink("missing/other.layout", link_path) == 0);
    err[0] = '\0';
    CHECK(!mzt_layout_dsl_save_file(&layout, link_path, err, sizeof(err)));
    CHECK(err[0] != '\0');
    check_link(link_path);
    return 0;
}
