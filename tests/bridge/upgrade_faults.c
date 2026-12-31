/* Counts the calls that change files below UPGRADE_FAULT_ROOT and spoils one.
 *
 * UPGRADE_FAULT_LOG  writes one letter for each call: w write, s sync,
 *                    d directory sync, r rename, u unlink.
 * UPGRADE_FAULT_AT   the call to spoil, counted from 1.
 * UPGRADE_FAULT_KIND kill ends the process before the call. error fails this
 *                    call with EIO. full fails this and every later write with
 *                    ENOSPC, as a full disk does. freed does the same, but
 *                    64 MiB are free when somebody looks, as after a failed
 *                    step removed its files.
 *                    stall keeps this call waiting for a minute.
 * UPGRADE_FAULT_UNLINK  the end of a path. The process ends before it removes
 *                    that file, or fails to remove it when the kind is error.
 * UPGRADE_FAULT_LEASE  a file that the first shared lock creates. The lock is
 *                    taken once a test has removed it.
 * UPGRADE_FAULT_DELAY_US how long each call waits, so that a test can follow
 *                    a small upgrade.
 * UPGRADE_FAULT_FREE the free bytes that every file system reports, or only
 *                    the one of UPGRADE_FAULT_FREE_BELOW. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static const char *root;
static size_t root_length;
static long at, calls;
static useconds_t delay;
static char kind;
static int log_fd = -1;
static ssize_t (*real_write)(int, const void *, size_t);

static void prepare(void)
{
    const char *value = getenv("UPGRADE_FAULT_AT");
    const char *log = getenv("UPGRADE_FAULT_LOG");
    root = getenv("UPGRADE_FAULT_ROOT");
    root_length = root ? strlen(root) : 0;
    at = value ? strtol(value, NULL, 10) : 0;
    value = getenv("UPGRADE_FAULT_KIND");
    kind = !value ? 'k' : strcmp(value, "freed") == 0 ? 'r' : value[0];
    real_write = dlsym(RTLD_NEXT, "write");
    value = getenv("UPGRADE_FAULT_DELAY_US");
    delay = value ? (useconds_t)strtoul(value, NULL, 10) : 0;
    if (log) log_fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
}

/* Returns the error for the call, or 0 to let it happen. */
static int judge(char letter)
{
    int error = 0;
    pthread_mutex_lock(&lock);
    const long call = ++calls;
    if (log_fd >= 0) (void)!real_write(log_fd, &letter, 1);
    if (at && call == at && kind == 'k') kill(getpid(), SIGKILL);
    if (at && call == at && kind == 'e') error = EIO;
    if (at && call >= at && (kind == 'f' || kind == 'r') && letter == 'w') error = ENOSPC;
    pthread_mutex_unlock(&lock);
    if (delay) usleep(delay);
    if (at && call == at && kind == 's') sleep(60);
    return error;
}

static int below(const char *path)
{
    return root && strncmp(path, root, root_length) == 0;
}

static int descriptor_below(int fd)
{
    char link[64], path[PATH_MAX];
    pthread_once(&once, prepare);
    if (!root) return 0;
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const ssize_t size = readlink(link, path, sizeof path - 1);
    if (size <= 0) return 0;
    path[size] = 0;
    return below(path);
}

static int path_below(int directory, const char *path)
{
    pthread_once(&once, prepare);
    return path[0] == '/' ? below(path) : directory != AT_FDCWD && descriptor_below(directory);
}

#define REAL(result, name, ...) \
    static result (*real)(__VA_ARGS__); \
    if (!real) real = (result (*)(__VA_ARGS__))dlsym(RTLD_NEXT, name)
#define SPOIL(condition, letter) \
    do { \
        const int saved = errno; \
        const int error = (condition) ? judge(letter) : 0; \
        errno = error ? error : saved; \
        if (error) return -1; \
    } while (0)

ssize_t write(int fd, const void *data, size_t size)
{
    REAL(ssize_t, "write", int, const void *, size_t);
    SPOIL(descriptor_below(fd), 'w');
    return real(fd, data, size);
}

ssize_t pwrite(int fd, const void *data, size_t size, off_t offset)
{
    REAL(ssize_t, "pwrite", int, const void *, size_t, off_t);
    SPOIL(descriptor_below(fd), 'w');
    return real(fd, data, size, offset);
}

ssize_t pwrite64(int fd, const void *data, size_t size, off64_t offset)
{
    REAL(ssize_t, "pwrite64", int, const void *, size_t, off64_t);
    SPOIL(descriptor_below(fd), 'w');
    return real(fd, data, size, offset);
}

static char sync_letter(int fd)
{
    struct stat info;
    return fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) ? 'd' : 's';
}

int fsync(int fd)
{
    REAL(int, "fsync", int);
    SPOIL(descriptor_below(fd), sync_letter(fd));
    return real(fd);
}

int fdatasync(int fd)
{
    REAL(int, "fdatasync", int);
    SPOIL(descriptor_below(fd), sync_letter(fd));
    return real(fd);
}

int rename(const char *from, const char *to)
{
    REAL(int, "rename", const char *, const char *);
    SPOIL(path_below(AT_FDCWD, to), 'r');
    return real(from, to);
}

int renameat(int from_directory, const char *from, int to_directory, const char *to)
{
    REAL(int, "renameat", int, const char *, int, const char *);
    SPOIL(path_below(to_directory, to), 'r');
    return real(from_directory, from, to_directory, to);
}

int renameat2(int from_directory, const char *from, int to_directory, const char *to, unsigned flags)
{
    REAL(int, "renameat2", int, const char *, int, const char *, unsigned);
    SPOIL(path_below(to_directory, to), 'r');
    return real(from_directory, from, to_directory, to, flags);
}

static int before_unlink(const char *path)
{
    const char *name = getenv("UPGRADE_FAULT_UNLINK");
    const size_t length = strlen(path), end = name ? strlen(name) : 0;
    if (!end || length < end || strcmp(path + length - end, name) != 0) return 0;
    pthread_once(&once, prepare);
    if (kind != 'e') kill(getpid(), SIGKILL);
    errno = EIO;
    return -1;
}

int flock(int fd, int operation)
{
    REAL(int, "flock", int, int);
    static atomic_flag waited = ATOMIC_FLAG_INIT;
    const char *sign = getenv("UPGRADE_FAULT_LEASE");
    if (sign && (operation & LOCK_SH) && !atomic_flag_test_and_set(&waited)) {
        close(open(sign, O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        while (access(sign, F_OK) == 0) usleep(10000);
    }
    return real(fd, operation);
}

int unlink(const char *path)
{
    REAL(int, "unlink", const char *);
    if (before_unlink(path)) return -1;
    SPOIL(path_below(AT_FDCWD, path), 'u');
    return real(path);
}

int unlinkat(int directory, const char *path, int flags)
{
    REAL(int, "unlinkat", int, const char *, int);
    if (before_unlink(path)) return -1;
    SPOIL(path_below(directory, path), 'u');
    return real(directory, path, flags);
}

int statvfs(const char *path, struct statvfs *info)
{
    REAL(int, "statvfs", const char *, struct statvfs *);
    const int result = real(path, info);
    pthread_once(&once, prepare);
    const char *value = getenv("UPGRADE_FAULT_FREE");
    const char *only = getenv("UPGRADE_FAULT_FREE_BELOW");
    if (only && strncmp(path, only, strlen(only)) != 0) value = NULL;
    const int full = (kind == 'f' || kind == 'r') && at && calls >= at;
    if (result == 0 && (value || full))
        info->f_bavail = info->f_bfree = full ? (kind == 'r' ? (64 << 20) / info->f_frsize : 0) : (fsblkcnt_t)strtoull(value, NULL, 10) / info->f_frsize;
    return result;
}
