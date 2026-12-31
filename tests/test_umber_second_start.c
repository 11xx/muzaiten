/* Starting the desktop a second time asks the command line for the selected
 * library. A command which never answers must not hold the second start. */
#include "desktop_control.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

static void write_command(const char *path, const char *body) {
    FILE *file = fopen(path, "w");
    CHECK(file && fputs(body, file) >= 0 && fclose(file) == 0);
    CHECK(chmod(path, 0700) == 0);
}

/* Runs a second start in its own process. Returns its result, or -1 when it
 * still waits after the limit. */
static int second_start(unsigned limit_seconds) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        signal(SIGALRM, SIG_DFL);
        alarm(limit_seconds);
        execl("/proc/self/exe", "second-start", "--second", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(int argc, char **argv) {
    mzt_paths paths;
    mzt_paths_cli cli = {0};
    CHECK(mzt_paths_resolve(&cli, &paths));
    if (argc > 1 && !strcmp(argv[1], "--second")) return (int)mzt_desktop_acquire(&paths);
    CHECK(mzt_desktop_acquire(&paths) == MZT_DESKTOP_OWNER);

    char command[PATH_MAX];
    CHECK(snprintf(command, sizeof(command), "%smuzaiten", SDL_GetBasePath()) < (int)sizeof(command));
    CHECK(access(command, F_OK) != 0);
    CHECK(setenv("MUZAITEN_STORE_GENERATION", "selected", 1) == 0);

    write_command(command, "#!/bin/sh\necho '{\"ok\":false}'\nexit 1\n");
    int quick = second_start(10);
    write_command(command, "#!/bin/sh\nexec sleep 60\n");
    int stuck = second_start(25);
    unlink(command);
    CHECK(quick == MZT_DESKTOP_REFUSED);
    CHECK(stuck == MZT_DESKTOP_REFUSED);
    return 0;
}
