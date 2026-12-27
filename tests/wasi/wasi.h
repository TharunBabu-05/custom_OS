/* A freestanding WASI preview 1 shim for the task 608 test programs. The
 * imports are the standard wasi_snapshot_preview1 functions, so the same
 * .wasm files run under any WASI runtime. */
#ifndef WASI_SHIM_H
#define WASI_SHIM_H
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef struct {
    const void *buffer;
    u32 length;
} wasi_iovec;
#define WASI(name) __attribute__((import_module("wasi_snapshot_preview1"), import_name(#name)))
WASI(args_get) int args_get(char **argv, char *buffer);
WASI(args_sizes_get) int args_sizes_get(u32 *argc, u32 *bytes);
WASI(environ_get) int environ_get(char **env, char *buffer);
WASI(environ_sizes_get) int environ_sizes_get(u32 *count, u32 *bytes);
WASI(clock_time_get) int clock_time_get(u32 id, u64 precision, u64 *time);
WASI(clock_res_get) int clock_res_get(u32 id, u64 *resolution);
WASI(fd_write) int fd_write(int fd, const wasi_iovec *iov, int count, u32 *done);
WASI(fd_read) int fd_read(int fd, const wasi_iovec *iov, int count, u32 *done);
WASI(fd_close) int fd_close(int fd);
WASI(fd_seek) int fd_seek(int fd, long long offset, int whence, u64 *position);
WASI(fd_tell) int fd_tell(int fd, u64 *position);
WASI(fd_filestat_get) int fd_filestat_get(int fd, u8 *stat);
WASI(fd_prestat_get) int fd_prestat_get(int fd, u8 *prestat);
WASI(fd_prestat_dir_name) int fd_prestat_dir_name(int fd, char *path, u32 length);
WASI(fd_readdir) int fd_readdir(int fd, u8 *buffer, u32 length, u64 cookie, u32 *used);
WASI(path_open)
int path_open(
    int dirfd, u32 dirflags, const char *path, u32 length, u32 oflags, u64 rights, u64 inheriting, u32 fdflags,
    int *fd);
WASI(path_create_directory) int path_create_directory(int fd, const char *path, u32 length);
WASI(path_remove_directory) int path_remove_directory(int fd, const char *path, u32 length);
WASI(path_unlink_file) int path_unlink_file(int fd, const char *path, u32 length);
WASI(path_rename) int path_rename(int fd, const char *old, u32 old_length, int new_fd, const char *new, u32 new_length);
WASI(path_filestat_get) int path_filestat_get(int fd, u32 flags, const char *path, u32 length, u8 *stat);
WASI(poll_oneoff) int poll_oneoff(const u8 *in, u8 *out, u32 count, u32 *events);
WASI(random_get) int random_get(u8 *buffer, u32 length);
WASI(proc_exit) __attribute__((noreturn)) void proc_exit(int code);

enum { O_CREAT = 1, O_DIRECTORY = 2, O_EXCL = 4, O_TRUNC = 8 };
#define RIGHTS_RW ((1ULL << 1) | (1ULL << 6))
#define ENOTCAPABLE 76
#define EBADF 8

void *memset(void *d, int c, unsigned long n);
void *memcpy(void *d, const void *s, unsigned long n);
void *memset(void *d, int c, unsigned long n)
{
    u8 *p = d;
    while (n--) { *p++ = (u8)c; }
    return d;
}
void *memcpy(void *d, const void *s, unsigned long n)
{
    u8 *p = d;
    const u8 *q = s;
    while (n--) { *p++ = *q++; }
    return d;
}
static inline u32 slen(const char *s)
{
    u32 n = 0;
    while (s[n]) { ++n; }
    return n;
}
static inline int same(const char *a, const char *b, u32 n)
{
    for (u32 i = 0; i < n; ++i) {
        if (a[i] != b[i]) { return 0; }
    }
    return 1;
}
static inline void put(const char *s)
{
    wasi_iovec v = {s, slen(s)};
    u32 done;
    fd_write(1, &v, 1, &done);
}
static inline void putn(u64 value)
{
    char text[21];
    int i = 20;
    text[i] = 0;
    do {
        text[--i] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    put(text + i);
}
static inline u64 now(u32 clock)
{
    u64 t = 0;
    return clock_time_get(clock, 1, &t) ? 0 : t;
}
/* The fd of the preopened directory with this guest name, or -1. */
static inline int preopen(const char *name)
{
    for (int fd = 3; fd < 16; ++fd) {
        u8 prestat[8];
        char path[64];
        if (fd_prestat_get(fd, prestat)) { break; }
        u32 length = prestat[4] | prestat[5] << 8;
        if (length < sizeof(path) && !fd_prestat_dir_name(fd, path, length) && length == slen(name) &&
            same(path, name, length)) {
            return fd;
        }
    }
    return -1;
}
static inline int open_file(int dir, const char *path, u32 oflags, int *fd)
{ return path_open(dir, 0, path, slen(path), oflags, RIGHTS_RW, RIGHTS_RW, 0, fd); }
#endif
