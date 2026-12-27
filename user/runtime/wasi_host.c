/* WASI preview 1 host functions for uwasm (task 608). Every pointer from the
 * module is checked against linear memory before use. Paths are resolved
 * only relative to a preopened directory descriptor: absolute paths, ".."
 * and empty components are refused with ENOTCAPABLE, so a module cannot
 * name anything outside the directories it was given. */
#include "wasi_host.h"
#include "libc.h"
#include "user.h"

enum {
    E_SUCCESS = 0,
    E_2BIG = 1,
    E_ACCES = 2,
    E_BADF = 8,
    E_EXIST = 20,
    E_FAULT = 21,
    E_INVAL = 28,
    E_IO = 29,
    E_ISDIR = 31,
    E_NAMETOOLONG = 37,
    E_NOENT = 44,
    E_NOSPC = 51,
    E_NOSYS = 52,
    E_NOTDIR = 54,
    E_NOTEMPTY = 55,
    E_ROFS = 69,
    E_NOTCAPABLE = 76
};
enum { FT_CHAR = 2, FT_DIR = 3, FT_FILE = 4 };
enum { FD_MAX = 32 };
enum kind { FREE, STDIO, DIRECTORY, REGULAR };
struct descriptor {
    enum kind kind;
    int64_t handle;
    bool append, preopen;
    char path[WASI_PATH], guest[WASI_PATH];
};
static struct descriptor fds[FD_MAX];
static char strings[2048];
static unsigned used_strings, argc, envc;
static const char *argv[WASI_MAX_ARGS], *envp[WASI_MAX_ENV];

static const char *keep(const char *text)
{
    size_t n = strlen(text) + 1;
    if (n > sizeof(strings) - used_strings) { return NULL; }
    char *copy = strings + used_strings;
    memcpy(copy, text, n);
    used_strings += (unsigned)n;
    return copy;
}

bool wasi_setup(const struct wasi_options *o)
{
    memset(fds, 0, sizeof(fds));
    for (unsigned i = 0; i < 3; ++i) { fds[i] = (struct descriptor){.kind = STDIO, .handle = -1}; }
    used_strings = 0;
    argc = o->argc < WASI_MAX_ARGS ? o->argc : WASI_MAX_ARGS;
    envc = o->envc < WASI_MAX_ENV ? o->envc : WASI_MAX_ENV;
    for (unsigned i = 0; i < argc; ++i) {
        if (!(argv[i] = keep(o->argv[i]))) { return false; }
    }
    for (unsigned i = 0; i < envc; ++i) {
        if (!(envp[i] = keep(o->env[i]))) { return false; }
    }
    for (unsigned i = 0; i < o->preopens && i < WASI_MAX_PREOPENS; ++i) {
        struct uos_entry e;
        if (strlen(o->host[i]) >= WASI_PATH || strlen(o->guest[i]) >= WASI_PATH || uos_stat(o->host[i], &e) ||
            e.type != UOS_DIRECTORY) {
            return false;
        }
        struct descriptor *d = &fds[3 + i];
        *d = (struct descriptor){.kind = DIRECTORY, .handle = -1, .preopen = true};
        strlcpy(d->path, o->host[i], sizeof(d->path));
        strlcpy(d->guest, o->guest[i], sizeof(d->guest));
    }
    return true;
}

void wasi_close_all(void)
{
    for (unsigned i = 0; i < FD_MAX; ++i) {
        if (fds[i].kind == REGULAR && fds[i].handle >= 0) { (void)uos_close((uint64_t)fds[i].handle); }
        fds[i].kind = FREE;
    }
}

static const struct {
    const char *name, *parameters;
} imports[] = {
    {"args_get", "ii"},
    {"args_sizes_get", "ii"},
    {"environ_get", "ii"},
    {"environ_sizes_get", "ii"},
    {"clock_res_get", "ii"},
    {"clock_time_get", "iIi"},
    {"fd_close", "i"},
    {"fd_fdstat_get", "ii"},
    {"fd_fdstat_set_flags", "ii"},
    {"fd_filestat_get", "ii"},
    {"fd_prestat_get", "ii"},
    {"fd_prestat_dir_name", "iii"},
    {"fd_read", "iiii"},
    {"fd_readdir", "iiiIi"},
    {"fd_seek", "iIii"},
    {"fd_sync", "i"},
    {"fd_tell", "ii"},
    {"fd_write", "iiii"},
    {"path_create_directory", "iii"},
    {"path_filestat_get", "iiiii"},
    {"path_open", "iiiiiIIii"},
    {"path_remove_directory", "iii"},
    {"path_rename", "iiiiii"},
    {"path_unlink_file", "iii"},
    {"poll_oneoff", "iiii"},
    {"proc_exit", "i"},
    {"random_get", "ii"},
    {"sched_yield", ""},
};
enum {
    ARGS_GET = 1,
    ARGS_SIZES,
    ENV_GET,
    ENV_SIZES,
    CLOCK_RES,
    CLOCK_TIME,
    FD_CLOSE,
    FD_FDSTAT,
    FD_SET_FLAGS,
    FD_FILESTAT,
    FD_PRESTAT,
    FD_PRESTAT_NAME,
    FD_READ,
    FD_READDIR,
    FD_SEEK,
    FD_SYNC,
    FD_TELL,
    FD_WRITE,
    PATH_MKDIR,
    PATH_FILESTAT,
    PATH_OPEN,
    PATH_RMDIR,
    PATH_RENAME,
    PATH_UNLINK,
    POLL,
    PROC_EXIT,
    RANDOM,
    YIELD
};

unsigned wasi_import(const unsigned char *name, size_t length, const char **parameters, bool *result)
{
    for (unsigned i = 0; i < sizeof(imports) / sizeof(imports[0]); ++i) {
        if (strlen(imports[i].name) == length && !memcmp(imports[i].name, name, length)) {
            *parameters = imports[i].parameters;
            *result = i + 1 != PROC_EXIT;
            return i + 1;
        }
    }
    return 0;
}

/* Linear memory of the current call. */
static uint8_t *mem;
static uint64_t mem_bytes;
static bool ok(uint64_t at, uint64_t n) { return at <= mem_bytes && n <= mem_bytes - at; }
static void put(uint64_t at, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) { mem[at + i] = (uint8_t)(value >> (8 * i)); }
}
static uint64_t get(uint64_t at, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) { value |= (uint64_t)mem[at + i] << (8 * i); }
    return value;
}

static unsigned host_error(int64_t r)
{
    switch (r) {
        case UOS_ENOENT: return E_NOENT;
        case UOS_EEXIST: return E_EXIST;
        case UOS_EROFS: return E_ROFS;
        case UOS_EISDIR: return E_ISDIR;
        case UOS_ENOSPC: return E_NOSPC;
        case UOS_EACCES: return E_ACCES;
        case UOS_EBADF: return E_BADF;
        case UOS_EBUSY: return E_NOTEMPTY;
        default: return E_IO;
    }
}

static struct descriptor *descriptor(uint64_t fd, enum kind want)
{
    if (fd >= FD_MAX || fds[fd].kind == FREE || (want != FREE && fds[fd].kind != want)) { return NULL; }
    return &fds[fd];
}

/* Join a relative guest path to a preopened directory, refusing escapes. */
static unsigned resolve(uint64_t dirfd, uint64_t path, uint64_t length, char out[WASI_PATH])
{
    struct descriptor *dir = descriptor(dirfd, DIRECTORY);
    if (!dir) { return E_BADF; }
    if (!ok(path, length)) { return E_FAULT; }
    if (!length || length >= WASI_PATH) { return length ? E_NAMETOOLONG : E_NOENT; }
    size_t n = strlen(dir->path);
    memcpy(out, dir->path, n + 1);
    const char *p = (const char *)mem + path, *end = p + length;
    if (*p == '/') { return E_NOTCAPABLE; }
    while (p < end) {
        const char *start = p;
        while (p < end && *p != '/') {
            if (!*p) { return E_INVAL; }
            ++p;
        }
        size_t part = (size_t)(p - start);
        if (p < end) { ++p; }
        if (!part || (part == 1 && start[0] == '.')) { continue; }
        if (part == 2 && start[0] == '.' && start[1] == '.') { return E_NOTCAPABLE; }
        if (n + 1 + part >= WASI_PATH) { return E_NAMETOOLONG; }
        if (n && out[n - 1] != '/') { out[n++] = '/'; }
        memcpy(out + n, start, part);
        n += part;
        out[n] = 0;
    }
    return E_SUCCESS;
}

static unsigned new_fd(void)
{
    for (unsigned i = 3; i < FD_MAX; ++i) {
        if (fds[i].kind == FREE) { return i; }
    }
    return FD_MAX;
}

static unsigned strings_get(const char *const *list, unsigned count, uint64_t pointers, uint64_t buffer)
{
    uint64_t at = buffer;
    for (unsigned i = 0; i < count; ++i) {
        size_t n = strlen(list[i]) + 1;
        if (!ok(pointers + 4 * i, 4) || !ok(at, n)) { return E_FAULT; }
        put(pointers + 4 * i, at, 4);
        memcpy(mem + at, list[i], n);
        at += n;
    }
    return E_SUCCESS;
}
static unsigned strings_sizes(const char *const *list, unsigned count, uint64_t count_at, uint64_t size_at)
{
    if (!ok(count_at, 4) || !ok(size_at, 4)) { return E_FAULT; }
    uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i) { total += strlen(list[i]) + 1; }
    put(count_at, count, 4);
    put(size_at, total, 4);
    return E_SUCCESS;
}

static unsigned now(uint64_t id, uint64_t *ns)
{
    if (id == 0) {
        struct uos_utc_time t;
        int64_t us = uos_time_us();
        if (uos_utc_time(&t) || us < 0) { return E_INVAL; }
        *ns = t.unix_seconds * 1000000000ULL + (uint64_t)(us % 1000000) * 1000;
        return E_SUCCESS;
    }
    if (id > 3) { return E_INVAL; }
    int64_t us = uos_time_us();
    if (us < 0) { return E_IO; }
    *ns = (uint64_t)us * 1000;
    return E_SUCCESS;
}

static unsigned transfer(uint64_t fd, uint64_t iovs, uint64_t count, uint64_t done, bool reading)
{
    struct descriptor *d = descriptor(fd, FREE);
    if (!d || d->kind == DIRECTORY) { return d ? E_ISDIR : E_BADF; }
    if (count > 64 || !ok(iovs, count * 8) || !ok(done, 4)) { return E_FAULT; }
    if (d->kind == STDIO && (reading ? fd != 0 : fd == 0)) { return E_BADF; }
    uint64_t moved = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t at = get(iovs + 8 * i, 4), length = get(iovs + 8 * i + 4, 4);
        if (!ok(at, length)) { return E_FAULT; }
        for (uint64_t off = 0; off < length;) {
            size_t n = length - off < 512 ? (size_t)(length - off) : 512;
            void *p = mem + at + off;
            int64_t r = d->kind == REGULAR
                ? (reading ? uos_read((uint64_t)d->handle, p, n) : uos_write_file((uint64_t)d->handle, p, n))
                : reading ? uos_stdin(p, n)
                : fd == 1 ? uos_write(p, n)
                          : uos_nfd_write(2, p, n);
            if (r < 0) {
                if (moved) { break; }
                return host_error(r);
            }
            moved += (uint64_t)r;
            off += (uint64_t)r;
            if ((size_t)r < n) {
                put(done, moved, 4);
                return E_SUCCESS;
            }
        }
    }
    put(done, moved, 4);
    return E_SUCCESS;
}

static unsigned filestat(uint64_t at, unsigned type, uint64_t size)
{
    if (!ok(at, 64)) { return E_FAULT; }
    memset(mem + at, 0, 64);
    put(at + 16, type, 1);
    put(at + 24, 1, 8);
    put(at + 32, size, 8);
    return E_SUCCESS;
}

static unsigned open_path(const uint64_t *a)
{
    uint64_t oflags = a[4], rights = a[5], fdflags = a[7], out = a[8];
    char path[WASI_PATH];
    unsigned e = resolve(a[0], a[2], a[3], path);
    if (e) { return e; }
    if (!ok(out, 4)) { return E_FAULT; }
    unsigned fd = new_fd();
    if (fd == FD_MAX) { return E_NOSPC; }
    struct uos_entry entry;
    bool exists = !uos_stat(path, &entry);
    struct descriptor *dir = &fds[a[0]];
    if ((oflags & 2) || (exists && entry.type == UOS_DIRECTORY)) {
        if (!exists) { return E_NOENT; }
        if (entry.type != UOS_DIRECTORY) { return E_NOTDIR; }
        if (oflags & 1 && oflags & 4) { return E_EXIST; }
        fds[fd] = (struct descriptor){.kind = DIRECTORY, .handle = -1};
    } else {
        bool write = (rights & (1u << 6)) || (oflags & 9) || (fdflags & 1);
        unsigned flags = (rights & (1u << 1) ? UOS_READ : 0) | (write ? UOS_WRITE : 0) | (oflags & 1 ? UOS_CREATE : 0) |
            (oflags & 4 ? UOS_EXCL : 0) | (oflags & 8 ? UOS_TRUNC : 0) | (fdflags & 1 ? UOS_APPEND : 0);
        if (!(flags & (UOS_READ | UOS_WRITE))) { flags |= UOS_READ; }
        int64_t h = uos_open(path, flags);
        if (h < 0) { return host_error(h); }
        fds[fd] = (struct descriptor){.kind = REGULAR, .handle = h, .append = (fdflags & 1) != 0};
    }
    strlcpy(fds[fd].path, path, sizeof(fds[fd].path));
    strlcpy(fds[fd].guest, dir->guest, sizeof(fds[fd].guest));
    put(out, fd, 4);
    return E_SUCCESS;
}

static unsigned readdir(const uint64_t *a)
{
    struct descriptor *d = descriptor(a[0], DIRECTORY);
    uint64_t buffer = a[1], length = a[2], cookie = a[3], used_at = a[4];
    if (!d) { return E_BADF; }
    if (!ok(buffer, length) || !ok(used_at, 4)) { return E_FAULT; }
    uint64_t used = 0;
    for (uint64_t index = cookie; used < length && index < UOS_DIRECTORY_ENTRIES; ++index) {
        struct uos_entry e;
        if (uos_readdir(d->path, (unsigned)index, &e) <= 0) { break; } /* 1 per entry, 0 at the end */
        size_t n = strnlen(e.name, sizeof(e.name));
        uint8_t record[24 + sizeof(e.name)] = {0};
        for (unsigned i = 0; i < 8; ++i) {
            record[i] = (uint8_t)((index + 1) >> (8 * i));
            record[8 + i] = (uint8_t)((index + 1) >> (8 * i));
        }
        record[16] = (uint8_t)n;
        record[20] = e.type == UOS_DIRECTORY ? FT_DIR : FT_FILE;
        memcpy(record + 24, e.name, n);
        uint64_t size = 24 + n, room = length - used;
        memcpy(mem + buffer + used, record, size < room ? size : room);
        used += size < room ? size : room;
    }
    put(used_at, used, 4);
    return E_SUCCESS;
}

/* Clock subscriptions sleep until the earliest deadline; others are ready. */
static unsigned poll(const uint64_t *a)
{
    uint64_t in = a[0], out = a[1], count = a[2], events_at = a[3];
    if (!count || count > 16 || !ok(in, count * 48) || !ok(out, count * 32) || !ok(events_at, 4)) {
        return count ? E_FAULT : E_INVAL;
    }
    uint64_t start, wake = UINT64_MAX;
    if (now(1, &start)) { return E_IO; }
    bool immediate = false;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t s = in + 48 * i;
        if (get(s + 8, 1) != 0) {
            immediate = true;
            continue;
        }
        uint64_t timeout = get(s + 24, 8), deadline = timeout;
        if (!(get(s + 40, 2) & 1)) { deadline = start + timeout; }
        if (deadline < wake) { wake = deadline; }
    }
    if (!immediate && wake != UINT64_MAX) {
        for (uint64_t t = start; t < wake && !now(1, &t);) {
            uint64_t left = (wake - t) / 1000;
            if (!left) { break; }
            (void)uos_sleep_us(left > 100000 ? 100000 : (unsigned)left);
        }
    }
    uint64_t current, written = 0;
    if (now(1, &current)) { return E_IO; }
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t s = in + 48 * i, e = out + 32 * written;
        bool clock = get(s + 8, 1) == 0;
        uint64_t deadline = get(s + 24, 8);
        if (clock && !(get(s + 40, 2) & 1)) { deadline += start; }
        if (clock && deadline > current) { continue; }
        memset(mem + e, 0, 32);
        put(e, get(s, 8), 8);
        put(e + 10, get(s + 8, 1), 1);
        ++written;
    }
    put(events_at, written, 4);
    return E_SUCCESS;
}

bool wasi_call(
    unsigned id, const uint64_t *a, uint64_t *out, uint8_t *memory, uint64_t bytes, bool *exited, unsigned *exit_code)
{
    mem = memory;
    mem_bytes = bytes;
    unsigned e = E_SUCCESS;
    char path[WASI_PATH], other[WASI_PATH];
    struct descriptor *d;
    switch (id) {
        case ARGS_GET: e = strings_get(argv, argc, a[0], a[1]); break;
        case ARGS_SIZES: e = strings_sizes(argv, argc, a[0], a[1]); break;
        case ENV_GET: e = strings_get(envp, envc, a[0], a[1]); break;
        case ENV_SIZES: e = strings_sizes(envp, envc, a[0], a[1]); break;
        case CLOCK_RES:
            if (a[0] > 3) {
                e = E_INVAL;
            } else if (!ok(a[1], 8)) {
                e = E_FAULT;
            } else {
                put(a[1], 1000, 8);
            }
            break;
        case CLOCK_TIME: {
            uint64_t ns = 0;
            if (!ok(a[2], 8)) {
                e = E_FAULT;
            } else if (!(e = now(a[0], &ns))) {
                put(a[2], ns, 8);
            }
            break;
        }
        case FD_CLOSE:
            if (!(d = descriptor(a[0], FREE)) || a[0] < 3) {
                e = E_BADF;
            } else {
                if (d->kind == REGULAR && uos_close((uint64_t)d->handle)) { e = E_IO; }
                d->kind = FREE;
            }
            break;
        case FD_FDSTAT:
            if (!(d = descriptor(a[0], FREE))) {
                e = E_BADF;
            } else if (!ok(a[1], 24)) {
                e = E_FAULT;
            } else {
                memset(mem + a[1], 0, 24);
                put(a[1], d->kind == STDIO ? FT_CHAR : d->kind == DIRECTORY ? FT_DIR : FT_FILE, 1);
                put(a[1] + 2, d->append ? 1 : 0, 2);
                put(a[1] + 8, 0x1fffffffULL, 8);
                put(a[1] + 16, 0x1fffffffULL, 8);
            }
            break;
        case FD_SET_FLAGS: e = descriptor(a[0], FREE) ? (a[1] & ~1ULL ? E_INVAL : E_SUCCESS) : E_BADF; break;
        case FD_FILESTAT:
            if (!(d = descriptor(a[0], FREE))) {
                e = E_BADF;
            } else if (d->kind == REGULAR) {
                struct uos_file_info info;
                e = uos_fstat((uint64_t)d->handle, &info) ? E_IO : filestat(a[1], FT_FILE, info.bytes);
            } else {
                e = filestat(a[1], d->kind == STDIO ? FT_CHAR : FT_DIR, 0);
            }
            break;
        case FD_PRESTAT:
            if (!(d = descriptor(a[0], DIRECTORY)) || !d->preopen) {
                e = E_BADF;
            } else if (!ok(a[1], 8)) {
                e = E_FAULT;
            } else {
                put(a[1], 0, 4);
                put(a[1] + 4, strlen(d->guest), 4);
            }
            break;
        case FD_PRESTAT_NAME:
            if (!(d = descriptor(a[0], DIRECTORY)) || !d->preopen) {
                e = E_BADF;
            } else if (!ok(a[1], a[2])) {
                e = E_FAULT;
            } else if (a[2] < strlen(d->guest)) {
                e = E_NAMETOOLONG;
            } else {
                memcpy(mem + a[1], d->guest, strlen(d->guest));
            }
            break;
        case FD_READ: e = transfer(a[0], a[1], a[2], a[3], true); break;
        case FD_WRITE: e = transfer(a[0], a[1], a[2], a[3], false); break;
        case FD_READDIR: e = readdir(a); break;
        case FD_SEEK:
        case FD_TELL:
            if (!(d = descriptor(a[0], FREE)) || d->kind != REGULAR) {
                e = d ? E_INVAL : E_BADF;
            } else {
                uint64_t at = id == FD_SEEK ? a[3] : a[1];
                int64_t offset = id == FD_SEEK ? (int64_t)a[1] : 0;
                unsigned whence = id == FD_SEEK ? (unsigned)a[2] : UOS_SEEK_CUR;
                int64_t r = whence > 2 ? UOS_ERROR : uos_seek((uint64_t)d->handle, offset, whence);
                if (!ok(at, 8)) {
                    e = E_FAULT;
                } else if (r < 0) {
                    e = whence > 2 ? E_INVAL : host_error(r);
                } else {
                    put(at, (uint64_t)r, 8);
                }
            }
            break;
        case FD_SYNC: e = descriptor(a[0], FREE) ? (uos_sync() ? E_IO : E_SUCCESS) : E_BADF; break;
        case PATH_MKDIR:
            if (!(e = resolve(a[0], a[1], a[2], path))) {
                int64_t r = uos_mkdir(path);
                e = r ? host_error(r) : E_SUCCESS;
            }
            break;
        case PATH_FILESTAT:
            if (!(e = resolve(a[0], a[2], a[3], path))) {
                struct uos_entry entry;
                int64_t r = uos_stat(path, &entry);
                e = r ? host_error(r) : filestat(a[4], entry.type == UOS_DIRECTORY ? FT_DIR : FT_FILE, entry.bytes);
            }
            break;
        case PATH_OPEN: e = open_path(a); break;
        case PATH_RMDIR:
        case PATH_UNLINK:
            if (!(e = resolve(a[0], a[1], a[2], path))) {
                struct uos_entry entry;
                int64_t r = uos_stat(path, &entry);
                if (r) {
                    e = host_error(r);
                } else if ((entry.type == UOS_DIRECTORY) != (id == PATH_RMDIR)) {
                    e = id == PATH_RMDIR ? E_NOTDIR : E_ISDIR;
                } else if ((r = uos_remove(path, id == PATH_RMDIR))) {
                    e = host_error(r);
                }
            }
            break;
        case PATH_RENAME:
            if (!(e = resolve(a[0], a[1], a[2], path)) && !(e = resolve(a[3], a[4], a[5], other))) {
                int64_t r = uos_rename(path, other);
                e = r ? host_error(r) : E_SUCCESS;
            }
            break;
        case POLL: e = poll(a); break;
        case PROC_EXIT:
            *exit_code = (unsigned)(a[0] & 255);
            *exited = true;
            return true;
        case RANDOM:
            if (!ok(a[0], a[1])) {
                e = E_FAULT;
            } else {
                for (uint64_t at = 0; at < a[1] && !e;) {
                    size_t n = a[1] - at < UOS_RANDOM_MAX ? (size_t)(a[1] - at) : UOS_RANDOM_MAX;
                    e = uos_random(mem + a[0] + at, n) ? E_IO : E_SUCCESS;
                    at += n;
                }
            }
            break;
        case YIELD: (void)uos_yield(); break;
        default: e = E_NOSYS; break;
    }
    *out = e;
    return true;
}
