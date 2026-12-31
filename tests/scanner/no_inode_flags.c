/* Preloaded into a process to make every file look as if it were on a
 * filesystem without inode flags, such as exFAT or a network mount. */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <linux/fs.h>
#include <stdarg.h>

int ioctl(int fd, unsigned long request, ...)
{
    va_list arguments;
    va_start(arguments, request);
    void *argument = va_arg(arguments, void *);
    va_end(arguments);
    if (request == FS_IOC_GETFLAGS || request == FS_IOC_SETFLAGS) {
        errno = ENOTTY;
        return -1;
    }
    int (*next)(int, unsigned long, ...) = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    return next(fd, request, argument);
}
