#include "layout_config.h"
#include "mzt_layout_dsl.h"
#include "mzt_paths.h"
#include "mzt_workspace_state.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "skin names line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static void check_restart(const mzt_paths *paths, const char *skin) {
    char sha[65] = "", err[256] = "";
    mzt_workspace_compute_base_hash(NULL, MZT_PRESET_CLASSIC, sha, NULL);
    mzt_layout_config saved, loaded;
    mzt_layout_apply_preset(&saved, MZT_PRESET_CLASSIC);
    CHECK(mzt_paths_is_safe_name(skin));
    snprintf(saved.skin_name, sizeof(saved.skin_name), "%s", skin);
    saved.artist_sidebar_width += 57.0f;
    char base[PATH_MAX];
    mzt_paths_layout_file(paths, base, sizeof(base));
    CHECK(mzt_workspace_save_runtime(paths, base, sha, &saved, err, sizeof(err)));

    mzt_workspace_load_result res;
    CHECK(mzt_workspace_load(paths, base, MZT_PRESET_CLASSIC, &loaded, &res, err, sizeof(err)));
    if (!res.applied_workspace_state || strcmp(loaded.skin_name, skin) != 0 ||
        fabsf(loaded.artist_sidebar_width - saved.artist_sidebar_width) > 0.5f) {
        fprintf(stderr, "skin \"%s\": adjustments %s, skin \"%s\"\n", skin,
                res.applied_workspace_state ? "kept" : "lost", loaded.skin_name);
        abort();
    }
}

static void check_file(const char *value, const char *expected) {
    char text[256], err[256] = "";
    int n = snprintf(text, sizeof(text), "layout version=1 preset=classic skin=%s\n", value);
    mzt_layout_config cfg;
    CHECK(mzt_layout_dsl_parse(&cfg, text, (size_t)n, "test", err, sizeof(err)));
    CHECK(strcmp(cfg.skin_name, expected) == 0);
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));

    static const char *const names[] = {
        "classic", "night-2.0", "My Skin", " edge ", "Night (blue)", "a==b", "Tom & Jo; [x] {y} $z | w?!",
        "Night #2", "100%", "a%20b", "\"quoted\"", "Bl\xc3\xa5 natt", "\xe5\xa4\x9c",
    };
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i) check_restart(&paths, names[i]);

    /* Files with a plain name keep their meaning, also where a percent sign starts no escape. */
    check_file("night-2.0", "night-2.0");
    check_file("Bl\xc3\xa5", "Bl\xc3\xa5");
    check_file("100%", "100%");
    check_file("50%off", "50%off");
    check_file("My%20Skin", "My Skin");

    char text[256], err[256] = "";
    mzt_layout_config cfg;
    int n = snprintf(text, sizeof(text), "layout version=1 preset=classic skin=..%%2Fother\n");
    CHECK(!mzt_layout_dsl_parse(&cfg, text, (size_t)n, "test", err, sizeof(err)) && err[0]);
    n = snprintf(text, sizeof(text), "layout version=1 preset=classic skin=%070d\n", 0);
    err[0] = '\0';
    CHECK(!mzt_layout_dsl_parse(&cfg, text, (size_t)n, "test", err, sizeof(err)) && err[0]);
    return 0;
}
