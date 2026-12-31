/* Preloaded into a player: the listing number HOLD_AT of the directory
 * HOLD_DIRECTORY waits. It creates the file HOLD_MARK and goes on when that
 * file is gone. */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

DIR *opendir(const char *path)
{
    static int seen;
    const char *directory = getenv("HOLD_DIRECTORY"), *at = getenv("HOLD_AT"), *mark = getenv("HOLD_MARK");
    if (directory && at && mark && strcmp(path, directory) == 0 && ++seen == atoi(at)) {
        close(open(mark, O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        while (access(mark, F_OK) == 0) usleep(1000);
    }
    return ((DIR *(*)(const char *))dlsym(RTLD_NEXT, "opendir"))(path);
}
