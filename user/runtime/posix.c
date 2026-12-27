#include "user.h"
#include "libc.h"
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int *__uos_errno_location(void)
{
#if defined(__aarch64__)
    uintptr_t current;
    __asm__ volatile("mrs %0,tpidr_el0" : "=r"(current));
    uintptr_t slot = (uintptr_t)uos_call2(UOS_SYS_GETTID, UOS_TID_ERRNO_SLOT, 0);
    if (!current) {
        __asm__ volatile("msr tpidr_el0,%0" ::"r"(slot) : "memory");
        current = slot;
    }
    return (int *)(current == slot ? current : slot);
#else
    /* The portable profile supports single-threaded POSIX applications. */
    static int error;
    return &error;
#endif
}

char *strerror(int error)
{
    switch (error) {
        case 0: return "No error";
        case EPERM: return "Operation not permitted";
        case ENOENT: return "No such file or directory";
        case ESRCH: return "No such process";
        case EINTR: return "Interrupted operation";
        case EIO: return "Input/output error";
        case E2BIG: return "Argument list too long";
        case EBADF: return "Bad file descriptor";
        case ECHILD: return "No child process";
        case EAGAIN: return "Resource temporarily unavailable";
        case ENOMEM: return "Out of memory";
        case EACCES: return "Permission denied";
        case EFAULT: return "Bad address";
        case EBUSY: return "Resource busy";
        case EEXIST: return "File exists";
        case EXDEV: return "Cross-device operation";
        case ENOTDIR: return "Not a directory";
        case EISDIR: return "Is a directory";
        case EINVAL: return "Invalid argument";
        case EMFILE: return "Too many open files";
        case ENOTTY: return "Inappropriate device operation";
        case ENOSPC: return "No space left on device";
        case EROFS: return "Read-only filesystem";
        case EPIPE: return "Broken pipe";
        case ERANGE: return "Result out of range";
        case EDEADLK: return "Resource deadlock";
        case ELOOP: return "Too many symbolic links";
        case ENOTSUP: return "Operation not supported";
        case EAFNOSUPPORT: return "Address family not supported";
        case ETIMEDOUT: return "Operation timed out";
        case ECANCELED: return "Operation canceled";
        case EOWNERDEAD: return "Owner died";
        case ENOTRECOVERABLE: return "State not recoverable";
        default: return "Unknown error";
    }
}
extern void uos_signal_restorer(void);

static int64_t result(int64_t value)
{
    if (value >= 0) { return value; }
    switch (value) {
        case UOS_EFAULT: errno = EFAULT; break;
        case UOS_EBADF: errno = EBADF; break;
        case UOS_ENOENT: errno = ENOENT; break;
        case UOS_EACCES: errno = EACCES; break;
        case UOS_EEXIST: errno = EEXIST; break;
        case UOS_EXDEV: errno = EXDEV; break;
        case UOS_EISDIR: errno = EISDIR; break;
        case UOS_ENOSPC: errno = ENOSPC; break;
        case UOS_ENOMEM: errno = ENOMEM; break;
        case UOS_EROFS: errno = EROFS; break;
        case UOS_EBUSY: errno = EBUSY; break;
        case UOS_ECHILD: errno = ECHILD; break;
        case UOS_EPIPE: errno = EPIPE; break;
        case UOS_EINTR: errno = EINTR; break;
        case UOS_EAGAIN: errno = EAGAIN; break;
        case UOS_ELOOP: errno = ELOOP; break;
        case UOS_ENOTTY: errno = ENOTTY; break;
        case UOS_EDEADLK: errno = EDEADLK; break;
        case UOS_ETIMEDOUT: errno = ETIMEDOUT; break;
        case UOS_EOWNERDEAD: errno = EOWNERDEAD; break;
        case UOS_ESTOPPED: errno = ECANCELED; break;
        case UOS_EIO: errno = EIO; break;
        default: errno = EINVAL; break;
    }
    return -1;
}

int sched_getaffinity(pid_t pid, size_t bytes, cpu_set_t *set)
{
    if (pid < 0 || bytes < sizeof(*set)) {
        errno = EINVAL;
        return -1;
    }
    if (!set) {
        errno = EFAULT;
        return -1;
    }
    struct uos_cpu_schedule info;
    int64_t status = uos_sched_control(UOS_SCHED_CPU_GET, (uint64_t)pid, (uintptr_t)&info);
    if (status == UOS_ECHILD) {
        errno = ESRCH;
        return -1;
    }
    if (status < 0) { return (int)result(status); }
    set->bits = info.affinity & info.online;
    return 0;
}

int sched_setaffinity(pid_t pid, size_t bytes, const cpu_set_t *set)
{
    if (pid < 0 || bytes < sizeof(*set)) {
        errno = EINVAL;
        return -1;
    }
    if (!set) {
        errno = EFAULT;
        return -1;
    }
    int64_t status = uos_sched_control(UOS_SCHED_AFFINITY, (uint64_t)pid, (uintptr_t)set->bits);
    if (status == UOS_ECHILD) {
        errno = ESRCH;
        return -1;
    }
    return (int)result(status);
}

int open(const char *path, int flags, ...)
{
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    const int support = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_CLOEXEC;
    unsigned access = (unsigned)(flags & O_ACCMODE);
    if (flags & ~support || access == O_ACCMODE) {
        errno = EINVAL;
        return -1;
    }
    unsigned native = access == O_RDONLY ? UOS_READ : access == O_WRONLY ? UOS_WRITE : UOS_READ | UOS_WRITE;
    if (flags & O_CREAT) { native |= UOS_CREATE; }
    if (flags & O_EXCL) { native |= UOS_EXCL; }
    if (flags & O_TRUNC) { native |= UOS_TRUNC; }
    if (flags & O_APPEND) { native |= UOS_APPEND; }
    if (flags & O_CLOEXEC) { native |= UOS_CLOEXEC; }
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        unsigned mode = va_arg(args, unsigned);
        va_end(args);
        return (int)result(uos_call(
            UOS_SYS_NUMBERED_FD, UOS_NFD_OPEN_MODE, (uintptr_t)path, uos_length(path), native, mode & 0777, 0));
    }
    return (int)result(uos_nfd_open(path, native));
}
static int lock_request(int fd, struct uos_file_lock request, bool blocking)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    request.timeout_ms = blocking ? UOS_WAIT_MAX_MS : 0;
    int64_t status;
    do {
        status = uos_nfd_lock((unsigned)fd, &request);
    } while (blocking && status == UOS_ETIMEDOUT);
    return (int)result(status);
}
int flock(int fd, int operation)
{
    unsigned mode;
    switch (operation & ~LOCK_NB) {
        case LOCK_SH: mode = UOS_LOCK_SHARED; break;
        case LOCK_EX: mode = UOS_LOCK_EXCLUSIVE; break;
        case LOCK_UN: mode = UOS_LOCK_UNLOCK; break;
        default: errno = EINVAL; return -1;
    }
    return lock_request(fd, (struct uos_file_lock){.mode = mode | UOS_LOCK_WHOLE}, !(operation & LOCK_NB));
}
int fcntl(int fd, int command, ...)
{
    if (command != F_SETLK && command != F_SETLKW) {
        errno = EINVAL;
        return -1;
    }
    va_list args;
    va_start(args, command);
    const struct flock *range = va_arg(args, struct flock *);
    va_end(args);
    if (!range) {
        errno = EFAULT;
        return -1;
    }
    unsigned mode;
    switch (range->l_type) {
        case F_RDLCK: mode = UOS_LOCK_SHARED; break;
        case F_WRLCK: mode = UOS_LOCK_EXCLUSIVE; break;
        case F_UNLCK: mode = UOS_LOCK_UNLOCK; break;
        default: errno = EINVAL; return -1;
    }
    if (range->l_whence != SEEK_SET || range->l_start < 0 || (range->l_len < 0 && range->l_start + range->l_len < 0)) {
        errno = EINVAL;
        return -1;
    }
    uint64_t start = (uint64_t)range->l_start, bytes = (uint64_t)range->l_len;
    if (range->l_len < 0) {
        start = (uint64_t)(range->l_start + range->l_len);
        bytes = (uint64_t)(-(range->l_len + 1)) + 1;
    }
    return lock_request(fd, (struct uos_file_lock){.first = start, .length = bytes, .mode = mode}, command == F_SETLKW);
}
static ssize_t transfer(int fd, void *buffer, size_t bytes, bool reading)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (bytes > 512) { bytes = 512; }
    for (;;) {
        int64_t n = reading ? uos_nfd_read((unsigned)fd, buffer, bytes) : uos_nfd_write((unsigned)fd, buffer, bytes);
        if (n != UOS_EAGAIN) { return (ssize_t)result(n); }
        struct uos_poll_fd wait = {.fd = fd, .events = reading ? UOS_EVENT_READ : UOS_EVENT_WRITE};
        int64_t ready = uos_poll(&wait, 1, 5000);
        if (ready < 0) { return (ssize_t)result(ready); }
        if (wait.revents & UOS_EVENT_ERROR) {
            errno = EIO;
            return -1;
        }
    }
}
ssize_t read(int fd, void *buffer, size_t bytes) { return transfer(fd, buffer, bytes, true); }
ssize_t write(int fd, const void *buffer, size_t bytes) { return transfer(fd, (void *)buffer, bytes, false); }
off_t lseek(int fd, off_t offset, int base)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return result(uos_nfd_seek((unsigned)fd, offset, (unsigned)base));
}
int close(int fd)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return (int)result(uos_nfd_close((unsigned)fd));
}
int fsync(int fd)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return (int)result(uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, (unsigned)fd, 0, 0));
}
int fdatasync(int fd) { return fsync(fd); }

void *mmap(void *address, size_t bytes, int protection, int flags, int fd, off_t offset)
{
    unsigned native;
    switch (flags & ~MAP_ANONYMOUS) {
        case MAP_SHARED: native = UOS_MAP_SHARED; break;
        case MAP_PRIVATE: native = UOS_MAP_PRIVATE; break;
        default: errno = EINVAL; return MAP_FAILED;
    }
    if (bytes > SIZE_MAX - 4095) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (!bytes || offset < 0 || (protection & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) ||
        ((flags & MAP_ANONYMOUS) && offset)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if ((flags & MAP_ANONYMOUS) && native == UOS_MAP_SHARED) {
        /* Shared anonymous memory is an unnamed shared memory object that
         * lives as long as some process maps it (task 578). */
        int object = memfd_create("anonymous", MFD_CLOEXEC);
        if (object < 0) { return MAP_FAILED; }
        void *mapped =
            ftruncate(object, (off_t)bytes) ? MAP_FAILED : mmap(address, bytes, protection, MAP_SHARED, object, 0);
        int saved = errno;
        (void)close(object);
        errno = saved;
        return mapped;
    }
    if (!(flags & MAP_ANONYMOUS) && fd < 0) {
        errno = EBADF;
        return MAP_FAILED;
    }
    if (flags & MAP_ANONYMOUS) {
        native |= UOS_MAP_ANON;
        fd = 0;
    } else {
        native |= UOS_MAP_NUMBERED;
    }
    int64_t status = uos_mmap(address, bytes, (unsigned)protection, native, (unsigned)fd, (uint64_t)offset);
    if (address && status == UOS_EEXIST) {
        status = uos_mmap(NULL, bytes, (unsigned)protection, native, (unsigned)fd, (uint64_t)offset);
    }
    if (status == UOS_ERROR) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    return status < 0 ? ((void)result(status), MAP_FAILED) : (void *)(uintptr_t)status;
}
int munmap(void *address, size_t bytes) { return (int)result(uos_munmap(address, bytes)); }
int shm_open(const char *name, int flags, mode_t mode)
{
    (void)mode;
    if (!name) {
        errno = EFAULT;
        return -1;
    }
    unsigned access = (unsigned)(flags & O_ACCMODE);
    if ((flags & ~(O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC)) || access == O_WRONLY || access == O_ACCMODE) {
        errno = EINVAL;
        return -1;
    }
    unsigned native = UOS_READ | (access == O_RDWR ? UOS_WRITE : 0) | (flags & O_CREAT ? UOS_CREATE : 0) |
        (flags & O_EXCL ? UOS_EXCL : 0) | (flags & O_TRUNC ? UOS_TRUNC : 0) | UOS_CLOEXEC;
    int64_t status = uos_shm_open(name, native);
    if (status == UOS_ERROR) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(status);
}
int shm_unlink(const char *name)
{
    if (!name) {
        errno = EFAULT;
        return -1;
    }
    int64_t status = uos_shm_unlink(name);
    if (status == UOS_ERROR) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(status);
}
int memfd_create(const char *name, unsigned flags)
{
    (void)name; /* names are for debugging on Linux; objects here have none */
    if (flags & ~MFD_CLOEXEC) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(uos_memfd(flags & MFD_CLOEXEC ? UOS_CLOEXEC : 0));
}
int ftruncate(int fd, off_t length)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    int64_t status = uos_shm_truncate((unsigned)fd, (uint64_t)length);
    if (status == UOS_EBADF || status == UOS_ERROR) {
        errno = status == UOS_EBADF && uos_nfd_fstat((unsigned)fd, &(struct uos_file_info){0}) ? EBADF : EINVAL;
        return -1;
    }
    return (int)result(status);
}
int fstat(int fd, struct stat *out)
{
    struct uos_file_info info;
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    int64_t status = uos_nfd_fstat((unsigned)fd, &info);
    if (status) { return (int)result(status); }
    *out = (struct stat){
        .st_mode = S_IFREG | (info.flags & UOS_WRITE ? 0600 : 0400), .st_size = (off_t)info.bytes, .st_nlink = 1};
    return 0;
}
int mprotect(void *address, size_t bytes, int protection)
{
    if (protection & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(uos_mprotect(address, bytes, (unsigned)protection));
}
int msync(void *address, size_t bytes, int flags)
{
    if (flags != MS_SYNC) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(uos_msync(address, bytes));
}

int dup2(int fd, int to)
{
    if (fd < 0 || to < 0) {
        errno = EBADF;
        return -1;
    }
    return (int)result(uos_nfd_dup2((unsigned)fd, (unsigned)to, 0));
}
int dup3(int fd, int to, int flags)
{
    if (fd < 0 || to < 0) {
        errno = EBADF;
        return -1;
    }
    if (fd == to || (flags & ~O_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(uos_nfd_dup2((unsigned)fd, (unsigned)to, flags & O_CLOEXEC ? UOS_CLOEXEC : 0));
}
int pipe2(int descriptors[2], int flags)
{
    if (!descriptors) {
        errno = EFAULT;
        return -1;
    }
    if (flags & ~O_CLOEXEC) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(uos_pipe(descriptors, flags & O_CLOEXEC ? UOS_CLOEXEC : 0));
}
int pipe(int descriptors[2]) { return pipe2(descriptors, 0); }

static int poll_wait(struct pollfd *fds, nfds_t count, uint64_t remaining)
{
    if (count > UOS_NUMBERED_FD_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (count && !fds) {
        errno = EFAULT;
        return -1;
    }
    struct uos_poll_fd native[UOS_NUMBERED_FD_MAX];
    native[0] = (struct uos_poll_fd){.fd = -1};
    for (nfds_t i = 0; i < count; ++i) {
        unsigned events = UOS_EVENT_INVALID;
        if (fds[i].events & POLLIN) { events |= UOS_EVENT_READ; }
        if (fds[i].events & POLLOUT) { events |= UOS_EVENT_WRITE; }
        native[i] = (struct uos_poll_fd){.fd = fds[i].fd, .events = (uint16_t)events};
    }
    for (;;) {
        unsigned interval = remaining > UOS_WAIT_MAX_MS ? UOS_WAIT_MAX_MS : (unsigned)remaining;
        int64_t status = uos_poll(native, count ? count : 1, interval);
        if (status < 0) { return (int)result(status); }
        if (status || remaining <= interval) { break; }
        if (remaining != UINT64_MAX) { remaining -= interval; }
    }
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
        unsigned flags = native[i].revents;
        short events = 0;
        if (flags & UOS_EVENT_INVALID) {
            events = POLLNVAL;
        } else {
            if (flags & UOS_EVENT_READ) { events |= POLLIN; }
            if (flags & UOS_EVENT_WRITE) { events |= POLLOUT; }
            if (flags & UOS_EVENT_HANGUP) { events |= POLLHUP; }
            if (flags & (UOS_EVENT_ERROR | UOS_EVENT_WRITE_CLOSED)) { events |= POLLERR; }
        }
        fds[i].revents = events;
        ready += events != 0;
    }
    return ready;
}

int poll(struct pollfd *fds, nfds_t count, int timeout)
{ return poll_wait(fds, count, timeout < 0 ? UINT64_MAX : (uint64_t)timeout); }

static uint64_t wait_ms(time_t seconds, unsigned fraction)
{
    return (uint64_t)seconds > (UINT64_MAX - 1 - fraction) / 1000 ? UINT64_MAX - 1
                                                                  : (uint64_t)seconds * 1000 + fraction;
}

int ppoll(struct pollfd *fds, nfds_t count, const struct timespec *timeout, const sigset_t *mask)
{
    if (mask) {
        errno = ENOTSUP;
        return -1;
    }
    if (!timeout) { return poll_wait(fds, count, UINT64_MAX); }
    if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    return poll_wait(fds, count, wait_ms(timeout->tv_sec, (unsigned)(timeout->tv_nsec + 999999) / 1000000));
}

int select(int nfds, fd_set *readable, fd_set *writable, fd_set *exceptional, struct timeval *timeout)
{
    if (nfds < 0 || nfds > FD_SETSIZE ||
        (timeout && (timeout->tv_sec < 0 || timeout->tv_usec < 0 || timeout->tv_usec >= 1000000L))) {
        errno = EINVAL;
        return -1;
    }
    struct pollfd rows[FD_SETSIZE];
    unsigned count = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        short events = 0;
        if (readable && FD_ISSET(fd, readable)) { events |= POLLIN; }
        if (writable && FD_ISSET(fd, writable)) { events |= POLLOUT; }
        if (exceptional && FD_ISSET(fd, exceptional)) {
            errno = ENOTSUP;
            return -1;
        }
        if (events) { rows[count++] = (struct pollfd){.fd = fd, .events = events}; }
    }
    uint64_t duration = timeout ? wait_ms(timeout->tv_sec, (unsigned)(timeout->tv_usec + 999) / 1000) : UINT64_MAX;
    int status = poll_wait(rows, count, duration);
    if (status < 0) { return -1; }
    for (unsigned i = 0; i < count; ++i) {
        if (rows[i].revents & POLLNVAL) {
            errno = EBADF;
            return -1;
        }
    }
    fd_set read_result = {0}, write_result = {0};
    int ready = 0;
    for (unsigned i = 0; i < count; ++i) {
        struct pollfd row = rows[i];
        if ((row.events & POLLIN) && (row.revents & (POLLIN | POLLHUP | POLLERR))) {
            FD_SET(row.fd, &read_result);
            ++ready;
        }
        if ((row.events & POLLOUT) && (row.revents & (POLLOUT | POLLERR))) {
            FD_SET(row.fd, &write_result);
            ++ready;
        }
    }
    if (readable) { *readable = read_result; }
    if (writable) { *writable = write_result; }
    if (exceptional) { FD_ZERO(exceptional); }
    return ready;
}

int ioctl(int fd, unsigned long request, ...)
{
    size_t bytes;
    switch (request) {
        case UOS_IOCTL_TTY_SIZE:
        case TIOCGWINSZ: bytes = sizeof(struct uos_tty_size); break;
        case UOS_IOCTL_FB_MODE: bytes = sizeof(struct uos_fb_mode); break;
        case UOS_IOCTL_BLOCK_BYTES: bytes = sizeof(uint64_t); break;
        default: errno = ENOTTY; return -1;
    }
    va_list args;
    va_start(args, request);
    void *out = va_arg(args, void *);
    va_end(args);
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    if (request == TIOCGWINSZ) {
        struct uos_tty_size size;
        int64_t status = uos_ioctl((unsigned)fd, UOS_IOCTL_TTY_SIZE, &size, sizeof(size));
        if (status < 0) { return (int)result(status); }
        if (size.rows > UINT16_MAX || size.columns > UINT16_MAX) {
            errno = ERANGE;
            return -1;
        }
        *(struct winsize *)out =
            (struct winsize){.ws_row = (unsigned short)size.rows, .ws_col = (unsigned short)size.columns};
        return 0;
    }
    return (int)result(uos_ioctl((unsigned)fd, (unsigned)request, out, bytes));
}

static int64_t tty_flags(int fd, unsigned request, unsigned flags)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
#if !defined(__aarch64__)
    (void)request;
    (void)flags;
    errno = ENOTTY;
    return -1;
#else
    return result(uos_call(UOS_SYS_NUMBERED_FD, UOS_NFD_IOCTL, (unsigned)fd, request, flags, 0, 0));
#endif
}

int isatty(int fd) { return tty_flags(fd, UOS_IOCTL_TTY_MODE, 0) >= 0; }

int tcgetattr(int fd, struct termios *attributes)
{
    if (!attributes) {
        errno = EFAULT;
        return -1;
    }
    int64_t flags = tty_flags(fd, UOS_IOCTL_TTY_MODE, 0);
    if (flags < 0) { return -1; }
    *attributes = (struct termios){
        .c_oflag = (unsigned)flags & OPOST,
        .c_lflag = (unsigned)flags & (ECHO | ICANON | ISIG),
        .c_cc = {[VMIN] = 1, [VTIME] = 0}};
    return 0;
}

int tcsetattr(int fd, int action, const struct termios *attributes)
{
    if (!attributes) {
        errno = EFAULT;
        return -1;
    }
    if (action < TCSANOW || action > TCSAFLUSH) {
        errno = EINVAL;
        return -1;
    }
    if (action != TCSANOW || attributes->c_iflag || attributes->c_cflag ||
        (attributes->c_lflag & ~(ECHO | ICANON | ISIG)) || (attributes->c_oflag & ~OPOST) ||
        attributes->c_cc[VMIN] != 1 || attributes->c_cc[VTIME]) {
        errno = ENOTSUP;
        return -1;
    }
    return (int)tty_flags(fd, UOS_IOCTL_TTY_SET_MODE, attributes->c_lflag | attributes->c_oflag);
}

void cfmakeraw(struct termios *attributes) { *attributes = (struct termios){.c_cc = {[VMIN] = 1, [VTIME] = 0}}; }
static int stat_file(const char *path, struct stat *out, unsigned op)
{
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    struct uos_file_metadata info;
    if (result(uos_vfs_control(op, path, (uintptr_t)&info, sizeof(info))) < 0) { return -1; }
    *out = (struct stat){info.mode,    (off_t)info.bytes, info.inode, info.links,
                         info.created, info.modified,     info.uid,   info.gid};
    return 0;
}
int stat(const char *path, struct stat *out) { return stat_file(path, out, UOS_VFS_STAT); }
int lstat(const char *path, struct stat *out) { return stat_file(path, out, UOS_VFS_LSTAT); }
int fstatat(int dirfd, const char *path, struct stat *out, int flags)
{
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    if (flags & ~AT_SYMLINK_NOFOLLOW) {
        errno = EINVAL;
        return -1;
    }
    if (dirfd != AT_FDCWD && *path != '/') {
        errno = ENOTSUP;
        return -1;
    }
    return stat_file(path, out, flags & AT_SYMLINK_NOFOLLOW ? UOS_VFS_LSTAT : UOS_VFS_STAT);
}
int chmod(const char *path, mode_t mode)
{
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    return (int)result(uos_vfs_control(UOS_VFS_CHMOD, path, mode & 0777, 0));
}
int getrlimit(int resource, struct rlimit *limit)
{
    struct uos_rlimit request = {.resource = (uint32_t)resource};
    if (!limit) {
        errno = EFAULT;
        return -1;
    }
    int64_t status = uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_RLIMIT_GET, (uintptr_t)&request, sizeof(request), 0);
    if (status < 0) { return (int)result(status); }
    rlim_t value = !request.value ? RLIM_INFINITY : resource == RLIMIT_CPU ? request.value / 1000000 : request.value;
    *limit = (struct rlimit){value, value};
    return 0;
}
int setrlimit(int resource, const struct rlimit *limit)
{
    if (!limit) {
        errno = EFAULT;
        return -1;
    }
    rlim_t value = limit->rlim_cur;
    struct uos_rlimit request = {
        .resource = (uint32_t)resource,
        .value = value == RLIM_INFINITY ? 0
            : resource == RLIMIT_CPU    ? value * 1000000
                                        : value};
    return (int)result(uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_RLIMIT_SET, (uintptr_t)&request, sizeof(request), 0));
}

static struct uos_resid current_resid(void)
{
    struct uos_resid ids = {0};
    (void)uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_GETRES, (uintptr_t)&ids);
    return ids;
}
uid_t getuid(void) { return current_resid().ruid; }
uid_t geteuid(void) { return current_resid().euid; }
gid_t getgid(void) { return current_resid().rgid; }
gid_t getegid(void) { return current_resid().egid; }
static int set_resid(struct uos_resid ids)
{ return (int)result(uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_SETRES, (uintptr_t)&ids)); }
int setresuid(uid_t real, uid_t effective, uid_t saved)
{ return set_resid((struct uos_resid){real, effective, saved, UOS_ID_KEEP, UOS_ID_KEEP, UOS_ID_KEEP}); }
int setresgid(gid_t real, gid_t effective, gid_t saved)
{ return set_resid((struct uos_resid){UOS_ID_KEEP, UOS_ID_KEEP, UOS_ID_KEEP, real, effective, saved}); }
int getresuid(uid_t *real, uid_t *effective, uid_t *saved)
{
    struct uos_resid ids;
    int64_t status = uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_GETRES, (uintptr_t)&ids);
    if (status >= 0) {
        if (real) { *real = ids.ruid; }
        if (effective) { *effective = ids.euid; }
        if (saved) { *saved = ids.suid; }
    }
    return (int)result(status);
}
int getresgid(gid_t *real, gid_t *effective, gid_t *saved)
{
    struct uos_resid ids;
    int64_t status = uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_GETRES, (uintptr_t)&ids);
    if (status >= 0) {
        if (real) { *real = ids.rgid; }
        if (effective) { *effective = ids.egid; }
        if (saved) { *saved = ids.sgid; }
    }
    return (int)result(status);
}
/* POSIX setuid: with EUID 0 all three IDs change, otherwise only the
 * effective one, to the real or saved ID. */
int setuid(uid_t id) { return geteuid() ? setresuid(UOS_ID_KEEP, id, UOS_ID_KEEP) : setresuid(id, id, id); }
int setgid(gid_t id) { return geteuid() ? setresgid(UOS_ID_KEEP, id, UOS_ID_KEEP) : setresgid(id, id, id); }
int seteuid(uid_t id) { return setresuid(UOS_ID_KEEP, id, UOS_ID_KEEP); }
int setegid(gid_t id) { return setresgid(UOS_ID_KEEP, id, UOS_ID_KEEP); }
int setgroups(size_t count, const gid_t *groups)
{
    if (count > UOS_GROUPS_MAX || (count && !groups)) {
        errno = EINVAL;
        return -1;
    }
    struct uos_groups request = {.count = (uint32_t)count};
    for (size_t i = 0; i < count; ++i) { request.gids[i] = groups[i]; }
    return (int)result(uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_SETGROUPS, (uintptr_t)&request));
}
int getgroups(int size, gid_t *groups)
{
    struct uos_groups current;
    int64_t status = uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_GETGROUPS, (uintptr_t)&current);
    if (status < 0) { return (int)result(status); }
    if (!size) { return (int)current.count; }
    if (size < 0 || (unsigned)size < current.count || !groups) {
        errno = EINVAL;
        return -1;
    }
    for (unsigned i = 0; i < current.count; ++i) { groups[i] = current.gids[i]; }
    return (int)current.count;
}

int chown(const char *path, uid_t owner, gid_t group)
{
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    return (int)result(uos_vfs_control(UOS_VFS_CHOWN, path, (uint64_t)owner, (size_t)group));
}
mode_t umask(mode_t mask) { return (mode_t)uos_call2(UOS_SYS_VFS_CONTROL, UOS_VFS_UMASK, mask & 0777); }
int link(const char *old, const char *path)
{
    if (!old || !path) {
        errno = EFAULT;
        return -1;
    }
    return (int)result(uos_vfs_control(UOS_VFS_LINK, old, (uintptr_t)path, uos_length(path)));
}
int symlink(const char *target, const char *path)
{
    if (!target || !path) {
        errno = EFAULT;
        return -1;
    }
    return (int)result(uos_vfs_control(UOS_VFS_SYMLINK, target, (uintptr_t)path, uos_length(path)));
}
ssize_t readlink(const char *path, char *out, size_t bytes)
{
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    return (ssize_t)result(uos_vfs_control(UOS_VFS_READLINK, path, (uintptr_t)out, bytes > 255 ? 255 : bytes));
}
int unlink(const char *path)
{
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    return (int)result(uos_remove(path, 0));
}
int chdir(const char *path)
{
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    return (int)result(uos_chdir(path));
}
char *getcwd(char *buffer, size_t capacity)
{
    if (!buffer) {
        errno = EFAULT;
        return NULL;
    }
    if (!capacity) {
        errno = EINVAL;
        return NULL;
    }
    char path[256];
    int64_t length = uos_getcwd(path, sizeof(path));
    if (length < 0) {
        (void)result(length);
        return NULL;
    }
    if ((uint64_t)length >= sizeof(path)) {
        errno = EIO;
        return NULL;
    }
    if ((uint64_t)length >= capacity) {
        errno = ERANGE;
        return NULL;
    }
    memcpy(buffer, path, (size_t)length + 1);
    return buffer;
}

struct uos_dir {
    char path[256];
    unsigned index;
    struct dirent current;
};

DIR *opendir(const char *path)
{
    if (!path) {
        errno = EFAULT;
        return NULL;
    }
    size_t len = strnlen(path, 256);
    if (!len) {
        errno = ENOENT;
        return NULL;
    }
    if (len >= 256) {
        errno = EINVAL;
        return NULL;
    }
    struct uos_entry info;
    int64_t status = uos_stat(path, &info);
    if (status < 0) {
        (void)result(status);
        return NULL;
    }
    if (info.type != UOS_DIRECTORY) {
        errno = ENOTDIR;
        return NULL;
    }
    DIR *dir = calloc(1, sizeof(*dir));
    if (!dir) {
        errno = ENOMEM;
        return NULL;
    }
    if (*path == '/') {
        memcpy(dir->path, path, len + 1);
    } else {
        if (!getcwd(dir->path, sizeof(dir->path))) {
            free(dir);
            return NULL;
        }
        size_t prefix = strlen(dir->path);
        if (prefix > 1) { dir->path[prefix++] = '/'; }
        if (prefix + len >= sizeof(dir->path)) {
            free(dir);
            errno = EINVAL;
            return NULL;
        }
        memcpy(dir->path + prefix, path, len + 1);
        len += prefix;
    }
    while (len > 1 && dir->path[len - 1] == '/') { dir->path[--len] = 0; }
    return dir;
}

struct dirent *readdir(DIR *dir)
{
    if (!dir) {
        errno = EBADF;
        return NULL;
    }
    struct uos_entry entry;
    int64_t status = uos_readdir(dir->path, dir->index, &entry);
    if (status < 0) {
        (void)result(status);
        return NULL;
    }
    if (!status) { return NULL; }
    size_t n = strnlen(entry.name, sizeof(entry.name));
    if (n == sizeof(entry.name)) {
        errno = EIO;
        return NULL;
    }
    ++dir->index;
    dir->current.d_ino = dir->index;
    dir->current.d_type = entry.type == UOS_DIRECTORY ? DT_DIR : entry.type == UOS_FILE ? DT_REG : DT_UNKNOWN;
    memcpy(dir->current.d_name, entry.name, n);
    dir->current.d_name[n] = 0;
    return &dir->current;
}

int closedir(DIR *dir)
{
    if (!dir) {
        errno = EBADF;
        return -1;
    }
    free(dir);
    return 0;
}
void rewinddir(DIR *dir)
{
    if (dir) { dir->index = 0; }
}
pid_t getpid(void) { return (pid_t)uos_getpid(); }
static pid_t job_result(int64_t value)
{
    if (value == UOS_ECHILD) {
        errno = ESRCH;
        return -1;
    }
    if (value == UOS_EACCES) {
        errno = EPERM;
        return -1;
    }
    if (value == UOS_ERROR) {
        errno = EINVAL;
        return -1;
    }
    return (pid_t)result(value);
}
pid_t setsid(void) { return job_result(uos_setsid()); }
int setpgid(pid_t pid, pid_t pgid)
{
    if (pid < 0 || pgid < 0) {
        errno = EINVAL;
        return -1;
    }
    return (int)job_result(uos_setpgid((uint64_t)pid, (uint64_t)pgid));
}
pid_t getpgid(pid_t pid) { return pid < 0 ? (errno = ESRCH, -1) : job_result(uos_getpgid((uint64_t)pid)); }
pid_t getpgrp(void) { return job_result(uos_getpgid(0)); }
pid_t getsid(pid_t pid) { return pid < 0 ? (errno = ESRCH, -1) : job_result(uos_getsid((uint64_t)pid)); }
/* The controlling terminal is the caller's standard input. */
int tcsetpgrp(int fd, pid_t pgrp)
{
    if (fd != 0 || pgrp <= 0) {
        errno = fd != 0 ? ENOTTY : EINVAL;
        return -1;
    }
    return (int)job_result(uos_tcsetpgrp((uint64_t)pgrp));
}
pid_t tcgetpgrp(int fd)
{
    if (fd != 0) {
        errno = ENOTTY;
        return -1;
    }
    return job_result(uos_tcgetpgrp());
}
pid_t fork(void) { return result(uos_fork()); }
pid_t waitpid(pid_t pid, int *status, int options)
{ return result(uos_call4(UOS_SYS_WAITPID, (uint64_t)pid, (uintptr_t)status, (unsigned)options, 0)); }
pid_t wait(int *status) { return waitpid(-1, status, 0); }

int execve(const char *file, char *const argv[], char *const envp[])
{
    if (!file) {
        errno = EFAULT;
        return -1;
    }
    char path[256] = {0};
    size_t file_bytes = strnlen(file, sizeof(path));
    if (file_bytes == sizeof(path) || !file_bytes) {
        errno = ENOENT;
        return -1;
    }
    memcpy(path, file, file_bytes + 1);
    struct app_args args = {0};
    if (!argv || !argv[0] || !*argv[0]) {
        args.count = 1;
        args.used = (unsigned)file_bytes + 1;
        memcpy(args.bytes, file, args.used);
    } else {
        while (argv[args.count]) {
            size_t bytes = strnlen(argv[args.count], APP_ARG_BYTES - args.used);
            if (args.count == APP_ARG_LIMIT || bytes == APP_ARG_BYTES - args.used) {
                errno = E2BIG;
                return -1;
            }
            args.offset[args.count] = args.used;
            memcpy(args.bytes + args.used, argv[args.count++], bytes + 1);
            args.used += (unsigned)bytes + 1;
        }
    }
    struct app_environment env = {0};
    if (envp) {
        for (unsigned i = 0; envp[i]; ++i) {
            if (i == APP_ENV_LIMIT) {
                errno = E2BIG;
                return -1;
            }
            const char *equals = strchr(envp[i], '=');
            if (!equals || equals == envp[i]) {
                errno = EINVAL;
                return -1;
            }
            size_t name = (size_t)(equals - envp[i]), value = strnlen(equals + 1, APP_ENV_VALUE_BYTES);
            if (name >= APP_ENV_NAME_BYTES || value >= APP_ENV_VALUE_BYTES) {
                errno = E2BIG;
                return -1;
            }
            memcpy(env.entries[i].name, envp[i], name);
            memcpy(env.entries[i].value, equals + 1, value + 1);
            ++env.count;
        }
    }
    return (int)result(uos_call4(UOS_SYS_EXECVE, (uintptr_t)&args, (uintptr_t)path, (uintptr_t)&env, 0));
}

int posix_spawn(
    pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attributes,
    char *const argv[], char *const envp[])
{
    if (!file || !argv) { return EINVAL; }
    if (actions || attributes) { return ENOTSUP; }
    int saved_errno = errno;
    int descriptors[2];
    if (pipe2(descriptors, O_CLOEXEC) < 0) {
        int error = errno;
        errno = saved_errno;
        return error;
    }
    pid_t child = fork();
    if (!child) {
        (void)close(descriptors[0]);
        execve(file, argv, envp);
        int error = errno;
        ssize_t count;
        do {
            count = write(descriptors[1], &error, sizeof(error));
        } while (count < 0 && errno == EINTR);
        _exit(127);
    }
    int error = child < 0 ? errno : 0;
    (void)close(descriptors[1]);
    if (child > 0) {
        ssize_t count;
        do {
            count = read(descriptors[0], &error, sizeof(error));
        } while (count < 0 && errno == EINTR);
        if (count) {
            if (count != (ssize_t)sizeof(error)) { error = EIO; }
            while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    (void)close(descriptors[0]);
    if (!error && pid) { *pid = child; }
    errno = saved_errno;
    return error;
}

int clock_gettime(clockid_t clock, struct timespec *out)
{
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    if (clock == CLOCK_MONOTONIC) {
        int64_t ms = uos_time_ms();
        if (ms < 0) { return (int)result(ms); }
        *out = (struct timespec){ms / 1000, (long)(ms % 1000) * 1000000};
        return 0;
    }
    if (clock != CLOCK_REALTIME) {
        errno = EINVAL;
        return -1;
    }
    struct uos_utc_time now;
    if (uos_utc_time(&now) || now.unix_seconds > INT64_MAX) {
        errno = EIO;
        return -1;
    }
    *out = (struct timespec){(time_t)now.unix_seconds, 0};
    return 0;
}

int clock_getres(clockid_t clock, struct timespec *out)
{
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) {
        errno = EINVAL;
        return -1;
    }
    if (out) { *out = clock == CLOCK_MONOTONIC ? (struct timespec){0, 1000000L} : (struct timespec){1, 0}; }
    return 0;
}

int nanosleep(const struct timespec *requested, struct timespec *remaining)
{
    if (!requested) {
        errno = EFAULT;
        return -1;
    }
    time_t seconds = requested->tv_sec;
    long ns = requested->tv_nsec;
    if (seconds < 0 || ns < 0 || ns >= 1000000000) {
        errno = EINVAL;
        return -1;
    }
    unsigned fraction = (unsigned)(ns + 999L) / 1000u;
    while (seconds || fraction) {
        unsigned interval = seconds ? 1000000u : fraction;
        int64_t started = uos_time_ms();
        int64_t status = uos_sleep_us(interval);
        if (status) {
            if (status == UOS_EINTR && remaining) {
                int64_t elapsed = uos_time_ms() - started;
                unsigned used = elapsed <= 0 ? 0 : elapsed >= 1000 ? interval : (unsigned)elapsed * 1000;
                if (used > interval) { used = interval; }
                if (seconds && used) {
                    --seconds;
                    fraction += 1000000u - used;
                } else if (!seconds) {
                    fraction -= used;
                }
                *remaining =
                    (struct timespec){seconds + (time_t)(fraction / 1000000u), (long)(fraction % 1000000u) * 1000};
            }
            return (int)result(status);
        }
        if (seconds) {
            --seconds;
        } else {
            fraction = 0;
        }
    }
    return 0;
}
unsigned sleep(unsigned seconds)
{
    struct timespec requested = {seconds, 0}, remaining = requested;
    if (!nanosleep(&requested, &remaining)) { return 0; }
    return (unsigned)remaining.tv_sec + (remaining.tv_nsec != 0);
}
int usleep(unsigned microseconds)
{
    struct timespec requested = {microseconds / 1000000u, (long)(microseconds % 1000000u) * 1000L};
    return nanosleep(&requested, NULL);
}
_Noreturn void _exit(int code)
{
    (void)uos_call2(UOS_SYS_EXIT, (unsigned)code, 0);
    for (;;) {}
}
int sigemptyset(sigset_t *set)
{
    if (!set) {
        errno = EFAULT;
        return -1;
    }
    *set = 0;
    return 0;
}
int sigaddset(sigset_t *set, int signal)
{
    if (!set || signal <= 0 || signal >= 64) {
        errno = EINVAL;
        return -1;
    }
    *set |= 1ULL << (unsigned)signal;
    return 0;
}
int sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
    if (set && (how < SIG_BLOCK || how > SIG_SETMASK)) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(uos_call4(UOS_SYS_SIGACTION, (unsigned)how, (uintptr_t)set, (uintptr_t)old, UOS_SIG_MASK));
}
int sigsuspend(const sigset_t *mask)
{
    if (!mask) {
        errno = EFAULT;
        return -1;
    }
#if defined(__aarch64__)
    return (int)result(uos_call2(UOS_SYS_SIGNAL_WAIT, *mask, UOS_SIGNAL_SUSPEND));
#else
    errno = ENOTSUP;
    return -1;
#endif
}
int sigaltstack(const stack_t *stack, stack_t *old)
{
    struct uos_sigstack next = {0}, previous;
    if (stack) {
        if (stack->ss_flags != SS_DISABLE && (stack->ss_flags || stack->ss_size < MINSIGSTKSZ)) {
            errno = EINVAL;
            return -1;
        }
        next = (struct uos_sigstack){(uintptr_t)stack->ss_sp, stack->ss_size, (unsigned)stack->ss_flags};
    }
    int64_t status =
        uos_call4(UOS_SYS_SIGACTION, 0, stack ? (uintptr_t)&next : 0, old ? (uintptr_t)&previous : 0, UOS_SIG_STACK);
    if (status >= 0 && old) {
        *old = (stack_t){(void *)(uintptr_t)previous.base, (size_t)previous.bytes, (int)previous.flags};
    }
    return (int)result(status);
}
int sigaction(int signal, const struct sigaction *action, struct sigaction *old)
{
#if !defined(__aarch64__)
    (void)signal;
    (void)action;
    (void)old;
    errno = ENOTSUP;
    return -1;
#else
    struct uos_sigaction_ex request = {0}, previous;
    if (action) {
        if (action->sa_flags & ~(SA_ONSTACK | SA_NODEFER | SA_RESTART | SA_SIGINFO)) {
            errno = EINVAL;
            return -1;
        }
        request.code.handler = (uintptr_t)action->sa_handler;
        request.code.restorer = (uintptr_t)uos_signal_restorer;
        request.mask = action->sa_mask;
        request.flags = (unsigned)action->sa_flags;
    }
    int64_t status = uos_call4(
        UOS_SYS_SIGACTION, (unsigned)signal, action ? (uintptr_t)&request : 0, old ? (uintptr_t)&previous : 0,
        UOS_SIG_EXTENDED);
    if (status >= 0 && old) {
        *old = (struct sigaction){
            .sa_handler = (void (*)(int))(uintptr_t)previous.code.handler,
            .sa_mask = previous.mask,
            .sa_flags = (int)previous.flags};
    }
    return (int)result(status);
#endif
}
int kill(pid_t pid, int signal) { return (int)result(uos_call2(UOS_SYS_SIGNAL_SEND, (uint64_t)pid, (unsigned)signal)); }
int raise(int signal) { return kill(getpid(), signal); }
int sigqueue(pid_t pid, int signal, union sigval value)
{
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(value));
    return (int)result(uos_call4(UOS_SYS_SIGNAL_SEND, (uint64_t)pid, (unsigned)signal, bits, UOS_SIGNAL_QUEUE));
}

static const char *socket_path(const struct sockaddr *address, socklen_t bytes, char path[48])
{
    const size_t prefix = offsetof(struct sockaddr_un, sun_path);
    if (!address || bytes <= prefix || bytes > sizeof(struct sockaddr_un) || address->sa_family != AF_UNIX) {
        errno = EINVAL;
        return NULL;
    }
    const struct sockaddr_un *local = (const struct sockaddr_un *)address;
    size_t length = strnlen(local->sun_path, bytes - prefix);
    if (!length || length >= 48) {
        errno = EINVAL;
        return NULL;
    }
    memcpy(path, local->sun_path, length);
    path[length] = 0;
    return path;
}
int socket(int family, int type, int protocol)
{
    if (family != AF_UNIX) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if (protocol || ((type & ~SOCK_CLOEXEC) != SOCK_STREAM && (type & ~SOCK_CLOEXEC) != SOCK_DGRAM)) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(
        uos_socket((unsigned)family, (unsigned)(type & ~SOCK_CLOEXEC), type & SOCK_CLOEXEC ? UOS_CLOEXEC : 0));
}
int bind(int fd, const struct sockaddr *address, socklen_t bytes)
{
    char name[48];
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return socket_path(address, bytes, name) ? (int)result(uos_bind((unsigned)fd, name)) : -1;
}
int connect(int fd, const struct sockaddr *address, socklen_t bytes)
{
    char name[48];
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return socket_path(address, bytes, name) ? (int)result(uos_connect((unsigned)fd, name)) : -1;
}
int listen(int fd, int backlog)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return (int)result(uos_listen((unsigned)fd, backlog < 0 ? 0u : (unsigned)backlog));
}
static bool socket_wait(int fd, unsigned interest)
{
    struct uos_poll_fd watch = {.fd = fd, .events = (uint16_t)interest};
    if (result(uos_poll(&watch, 1, 5000)) < 0) { return false; }
    if (watch.revents & UOS_EVENT_ERROR) {
        errno = EBADF;
        return false;
    }
    return true;
}
int accept(int fd, struct sockaddr *address, socklen_t *bytes)
{
    if (fd < 0 || (address && !bytes)) {
        errno = fd < 0 ? EBADF : EFAULT;
        return -1;
    }
    for (;;) {
        int64_t n = uos_accept((unsigned)fd);
        if (n != UOS_EAGAIN) {
            if (n >= 0 && bytes) { *bytes = 0; }
            return (int)result(n);
        }
        if (!socket_wait(fd, UOS_EVENT_READ)) { return -1; }
    }
}

int shutdown(int fd, int how)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (how < SHUT_RD || how > SHUT_RDWR) {
        errno = EINVAL;
        return -1;
    }
    if (how != SHUT_WR) {
        errno = ENOTSUP;
        return -1;
    }
    return (int)result(uos_nfd_tcp_shutdown_write((unsigned)fd));
}

static bool message_bytes(const struct msghdr *message, uint32_t *bytes)
{
    size_t count = 0;
    if (!message || (message->msg_iovlen && !message->msg_iov)) {
        errno = EFAULT;
        return false;
    }
    for (size_t i = 0; i < message->msg_iovlen; ++i) {
        const struct iovec *row = &message->msg_iov[i];
        if (row->iov_len > UOS_LOCAL_MSG_MAX - count) {
            errno = E2BIG;
            return false;
        }
        if (row->iov_len && !row->iov_base) {
            errno = EFAULT;
            return false;
        }
        count += row->iov_len;
    }
    *bytes = (uint32_t)count;
    return true;
}
static bool copy_control(const struct msghdr *message, struct uos_local_msgvec *vector)
{
    if (message->msg_controllen && !message->msg_control) {
        errno = EFAULT;
        return false;
    }
    size_t at = 0, bytes = message->msg_controllen;
    while (bytes - at >= sizeof(struct cmsghdr)) {
        struct cmsghdr header;
        const unsigned char *control = (const unsigned char *)message->msg_control + at;
        memcpy(&header, control, sizeof(header));
        if (header.cmsg_len < CMSG_LEN(0) || header.cmsg_len > bytes - at || header.cmsg_level != SOL_SOCKET ||
            header.cmsg_type != SCM_RIGHTS) {
            errno = EINVAL;
            return false;
        }
        size_t length = header.cmsg_len - CMSG_LEN(0);
        if (length % sizeof(int) || length / sizeof(int) > UOS_LOCAL_RIGHTS_MAX - vector->count) {
            errno = EINVAL;
            return false;
        }
        for (size_t i = 0; i < length; i += sizeof(int)) {
            int fd;
            memcpy(&fd, control + CMSG_LEN(0) + i, sizeof(fd));
            vector->entries[vector->count++] = (struct uos_local_right){fd, 0};
        }
        if (header.cmsg_len > SIZE_MAX - sizeof(size_t) || CMSG_ALIGN(header.cmsg_len) > bytes - at) { break; }
        at += CMSG_ALIGN(header.cmsg_len);
    }
    return true;
}
ssize_t sendmsg(int fd, const struct msghdr *message, int flags)
{
    if (flags || fd < 0) {
        errno = flags ? EINVAL : EBADF;
        return -1;
    }
    unsigned char payload[UOS_LOCAL_MSG_MAX];
    struct uos_local_msgvec vector = {.message = {.data = (uintptr_t)payload, .fd = -1}};
    if (!message_bytes(message, &vector.message.bytes) || !copy_control(message, &vector)) { return -1; }
    if (message->msg_name && !socket_path(message->msg_name, message->msg_namelen, vector.message.name)) { return -1; }
    size_t at = 0;
    for (size_t i = 0; i < message->msg_iovlen; ++i) {
        const struct iovec *row = &message->msg_iov[i];
        if (row->iov_len) {
            memcpy(payload + at, row->iov_base, row->iov_len);
            at += row->iov_len;
        }
    }
    for (;;) {
        int64_t sent = uos_sendmsgv((unsigned)fd, &vector);
        if (sent != UOS_EAGAIN) { return result(sent); }
        if (!socket_wait(fd, UOS_EVENT_WRITE)) { return -1; }
    }
}
ssize_t recvmsg(int fd, struct msghdr *message, int flags)
{
    if (flags & ~MSG_CMSG_CLOEXEC || fd < 0) {
        errno = fd < 0 ? EBADF : EINVAL;
        return -1;
    }
    unsigned char payload[UOS_LOCAL_MSG_MAX];
    struct uos_local_msgvec vector = {
        .message = {.data = (uintptr_t)payload, .flags = UOS_MSG_DISCARD_RIGHTS, .fd = -1}};
    if (!(flags & MSG_CMSG_CLOEXEC)) { vector.message.flags |= UOS_MSG_INHERIT_RIGHTS; }
    if (!message_bytes(message, &vector.message.bytes)) { return -1; }
    if (message->msg_control && message->msg_controllen >= CMSG_LEN(0)) {
        size_t available = (message->msg_controllen - CMSG_LEN(0)) / sizeof(int);
        vector.count = (uint32_t)(available > UOS_LOCAL_RIGHTS_MAX ? UOS_LOCAL_RIGHTS_MAX : available);
    }
    int64_t received;
    while ((received = uos_recvmsgv((unsigned)fd, &vector)) == UOS_EAGAIN) {
        if (!socket_wait(fd, UOS_EVENT_READ)) { return -1; }
    }
    if (received < 0) { return result(received); }
    size_t at = 0, total = (size_t)received;
    for (size_t i = 0; i < message->msg_iovlen && at < total; ++i) {
        const struct iovec *row = &message->msg_iov[i];
        size_t bytes = row->iov_len < total - at ? row->iov_len : total - at;
        if (bytes) {
            memcpy(row->iov_base, payload + at, bytes);
            at += bytes;
        }
    }
    if (message->msg_name && vector.message.name[0]) {
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        (void)strlcpy(address.sun_path, vector.message.name, sizeof(address.sun_path));
        socklen_t size = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(address.sun_path) + 1);
        memcpy(message->msg_name, &address, message->msg_namelen < size ? message->msg_namelen : size);
        message->msg_namelen = size;
    } else {
        message->msg_namelen = 0;
    }
    if (vector.message.flags & UOS_MSG_DISCARD_RIGHTS) { vector.count = 0; }
    if (vector.count) {
        size_t length = CMSG_LEN(vector.count * sizeof(int));
        struct cmsghdr control = {length, SOL_SOCKET, SCM_RIGHTS};
        unsigned char *write = message->msg_control;
        memcpy(write, &control, sizeof(control));
        write += CMSG_LEN(0);
        for (unsigned i = 0; i < vector.count; ++i) {
            int descriptor = vector.entries[i].fd;
            memcpy(write, &descriptor, sizeof(descriptor));
            write += sizeof(descriptor);
        }
        message->msg_controllen = length;
    } else {
        message->msg_controllen = 0;
    }
    message->msg_flags = (vector.message.flags & UOS_MSG_CTRUNC ? MSG_CTRUNC : 0) |
        (vector.message.flags & UOS_MSG_TRUNC ? MSG_TRUNC : 0);
    return received;
}
