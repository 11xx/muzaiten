// Preload this library to count the work of a muzaiten process. It passes every
// call on, so the process behaves as it always does. The counts live in the
// file that MUZAITEN_WORK_COUNTS names, as four 64-bit numbers.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include <sqlite3.h>

struct counts {
    _Atomic unsigned long long rows;   // rows that SQLite handed over
    _Atomic unsigned long long steps;  // operations of the SQLite machine
    _Atomic unsigned long long writes; // finished statements that can write
    _Atomic unsigned long long frames; // pictures shown on the software path
};

static struct counts discarded;
static struct counts *counts = &discarded;

__attribute__((constructor)) static void open_counts(void)
{
    const char *path = getenv("MUZAITEN_WORK_COUNTS");
    const int file = path ? open(path, O_RDWR | O_CLOEXEC) : -1;
    if (file < 0) return;
    void *shared = mmap(NULL, sizeof(*counts), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    close(file);
    if (shared != MAP_FAILED) counts = shared;
}

int sqlite3_step(sqlite3_stmt *statement)
{
    static int (*next)(sqlite3_stmt *);
    if (!next) next = (int (*)(sqlite3_stmt *))dlsym(RTLD_NEXT, "sqlite3_step");
    const int before = sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_VM_STEP, 0);
    const int result = next(statement);
    const int after = sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_VM_STEP, 0);
    if (after > before) counts->steps += (unsigned long long)(after - before);
    if (result == SQLITE_ROW) ++counts->rows;
    if (result == SQLITE_DONE && !sqlite3_stmt_readonly(statement)) ++counts->writes;
    return result;
}

struct SDL_Window;

bool SDL_UpdateWindowSurface(struct SDL_Window *window)
{
    static bool (*next)(struct SDL_Window *);
    if (!next) next = (bool (*)(struct SDL_Window *))dlsym(RTLD_NEXT, "SDL_UpdateWindowSurface");
    ++counts->frames;
    return next(window);
}

struct SDL_Renderer;

bool SDL_RenderPresent(struct SDL_Renderer *renderer)
{
    static bool (*next)(struct SDL_Renderer *);
    if (!next) next = (bool (*)(struct SDL_Renderer *))dlsym(RTLD_NEXT, "SDL_RenderPresent");
    ++counts->frames;
    return next(renderer);
}
