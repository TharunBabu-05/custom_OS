/* The upstream gzip backend needs only these file operations. */
#include "user.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

int *__uos_errno_location(void)
{
    static int value;
    return &value;
}

static int64_t result(int64_t value)
{
    if (value >= 0) { return value; }
    switch (value) {
        case UOS_EBADF: errno = EBADF; break;
        case UOS_ENOENT: errno = ENOENT; break;
        case UOS_EINTR: errno = EINTR; break;
        case UOS_ENOSPC: errno = ENOSPC; break;
        case UOS_EACCES: errno = EACCES; break;
        case UOS_ENOMEM: errno = ENOMEM; break;
        case UOS_EROFS: errno = EROFS; break;
        default: errno = EIO; break;
    }
    return -1;
}

int open(const char *path, int flags, ...)
{
    unsigned access;
    switch (flags & O_ACCMODE) {
        case O_RDONLY: access = UOS_READ; break;
        case O_WRONLY: access = UOS_WRITE; break;
        case O_RDWR: access = UOS_READ | UOS_WRITE; break;
        default: errno = EINVAL; return -1;
    }
    if (flags & O_CREAT) { access |= UOS_CREATE; }
    if (flags & O_TRUNC) { access |= UOS_TRUNC; }
    if (flags & O_EXCL) { access |= UOS_EXCL; }
    if (flags & O_APPEND) { access |= UOS_APPEND; }
    return (int)result(uos_open(path, access));
}

ssize_t read(int fd, void *out, size_t bytes)
{ return (ssize_t)result(uos_read((uint64_t)fd, out, bytes > 512 ? 512 : bytes)); }

ssize_t write(int fd, const void *data, size_t bytes)
{ return (ssize_t)result(uos_write_file((uint64_t)fd, data, bytes > 512 ? 512 : bytes)); }

off_t lseek(int fd, off_t offset, int base) { return (off_t)result(uos_seek((uint64_t)fd, offset, (unsigned)base)); }

int close(int fd) { return (int)result(uos_close((uint64_t)fd)); }
