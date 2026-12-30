#define _GNU_SOURCE
#include "mzt_paths.h"
#include "renderer.h"

#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "pipeline cache:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

/* Software drivers return no pipelines worth keeping, so watch for the lookup itself. */
static char cache[PATH_MAX];
static int lookups;

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    if (*cache && !strncmp(path, cache, strlen(cache))) ++lookups;
    return (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}

int main(void) {
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[256] = "";
    mzt_paths_vk_cache_dir(&paths, cache, sizeof(cache));
    mzt_renderer *r = mzt_renderer_create(MZT_BACKEND_VULKAN, 320, 240, true, true, NULL, &paths, 0,
                                          why, sizeof(why));
    if (!r) {
        printf("No Vulkan driver: %s\n", why);
        return 0;
    }
    mzt_renderer_destroy(r);
    CHECK(lookups > 0);
    return 0;
}
