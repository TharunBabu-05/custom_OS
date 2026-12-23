#include "ninep.h"
#include <string.h>

enum {
    HDR = 7,
    QID = 13,
    TVERSION = 100,
    TATTACH = 104,
    TWALK = 110,
    TREAD = 116,
    TCLUNK = 120,
    TLOPEN = 12,
    TGETATTR = 24,
    TREADDIR = 40,
    RLERROR = 7,
    ROOT_FID = 0
};
struct message {
    struct ninep *fs;
    size_t put, end;
    uint8_t type;
};

static uint64_t read_number(const void *data, unsigned width)
{
    const uint8_t *p = data;
    uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) { value |= (uint64_t)p[i] << (i * 8); }
    return value;
}
static void write_number(void *data, uint64_t value, unsigned width)
{
    uint8_t *p = data;
    for (unsigned i = 0; i < width; ++i) { p[i] = (uint8_t)(value >> (i * 8)); }
}
static size_t length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static struct message begin(struct ninep *fs, uint8_t type) { return (struct message){fs, HDR, 0, type}; }
static void put(struct message *m, uint64_t value, unsigned width)
{
    write_number(m->fs->request + m->put, value, width);
    m->put += width;
}
static void string(struct message *m, const char *s, size_t bytes)
{
    put(m, bytes, 2);
    memcpy(m->fs->request + m->put, s, bytes);
    m->put += bytes;
}
static enum fs_result invalid(struct ninep *fs)
{
    fs->failed = true;
    return FS_CORRUPT;
}

static enum fs_result rpc(struct message *m)
{
    struct ninep *fs = m->fs;
    if (fs->failed || m->put > fs->msize) { return FS_NOT_READY; }
    unsigned tag = m->type == TVERSION ? 65535 : fs->tag++ % 65535;
    uint8_t *req = fs->request, *reply = fs->reply;
    write_number(req, m->put, 4);
    req[4] = m->type;
    write_number(req + 5, tag, 2);
    if (!fs->exchange(fs->context, req, m->put, reply, fs->msize, &m->end)) {
        fs->failed = true;
        return FS_IO;
    }
    if (m->end < HDR || m->end > fs->msize || read_number(reply, 4) != m->end || read_number(reply + 5, 2) != tag) {
        return invalid(fs);
    }
    if (reply[4] == RLERROR) {
        if (m->end != HDR + 4) { return invalid(fs); }
        switch (read_number(reply + HDR, 4)) {
            case 2: return FS_NOT_FOUND;
            case 1:
            case 13: return FS_ACCESS;
            case 20: return FS_NOT_DIR;
            case 21: return FS_IS_DIR;
            case 30: return FS_READ_ONLY;
            case 40: return FS_LOOP;
            default: return FS_IO;
        }
    }
    return reply[4] == m->type + 1 ? FS_OK : invalid(fs);
}

enum fs_result ninep_attach(struct ninep *fs, const char *export)
{
    if (!fs || !fs->exchange || !export || length(export) > 255) { return FS_BAD_ARGUMENT; }
    fs->msize = NINEP_MESSAGE;
    fs->tag = 0;
    fs->failed = false;
    static const char dialect[] = "9P2000.L";
    struct message m = begin(fs, TVERSION);
    put(&m, NINEP_MESSAGE, 4);
    string(&m, dialect, sizeof(dialect) - 1);
    enum fs_result r = rpc(&m);
    if (r != FS_OK) { return r; }
    if (m.end != HDR + 6 + sizeof(dialect) - 1 || read_number(fs->reply + HDR + 4, 2) != sizeof(dialect) - 1) {
        return invalid(fs);
    }
    for (size_t i = 0; i < sizeof(dialect) - 1; ++i) {
        if (fs->reply[HDR + 6 + i] != (uint8_t)dialect[i]) { return invalid(fs); }
    }
    unsigned ms = (unsigned)read_number(fs->reply + HDR, 4);
    if (ms < 512 || ms > NINEP_MESSAGE) { return invalid(fs); }
    fs->msize = ms;
    m = begin(fs, TATTACH);
    put(&m, ROOT_FID, 4);
    put(&m, UINT32_MAX, 4);
    string(&m, "ouros", 5);
    string(&m, export, length(export));
    put(&m, UINT32_MAX, 4);
    r = rpc(&m);
    return r == FS_OK && (m.end != HDR + QID || !(fs->reply[HDR] & 0x80)) ? invalid(fs) : r;
}

static enum fs_result clunk(struct ninep *fs, unsigned fid)
{
    struct message m = begin(fs, TCLUNK);
    put(&m, fid, 4);
    enum fs_result r = rpc(&m);
    return r == FS_OK && m.end == HDR ? FS_OK : invalid(fs);
}
static enum fs_result finish(struct ninep *fs, unsigned fid, enum fs_result result)
{
    if (fid == ROOT_FID || fs->failed) { return result; }
    enum fs_result closed = clunk(fs, fid);
    return result == FS_OK ? closed : result;
}

static enum fs_result walk(struct ninep *fs, const char *path, unsigned *result, bool *directory)
{
    unsigned fid = ROOT_FID;
    *directory = true;
    do {
        while (*path == '/') { ++path; }
        const char *name = path;
        while (*path && *path != '/') { ++path; }
        size_t n = (size_t)(path - name);
        if (n > RAMFS_NAME_MAX || (n && name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')))) {
            return finish(fs, fid, FS_INVALID_PATH);
        }
        if (!*directory) { return finish(fs, fid, FS_NOT_DIR); }
        unsigned next = fid == 1 ? 2 : 1;
        struct message m = begin(fs, TWALK);
        put(&m, fid, 4);
        put(&m, next, 4);
        put(&m, n != 0, 2);
        if (n) { string(&m, name, n); }
        enum fs_result r = rpc(&m);
        if (r != FS_OK) { return finish(fs, fid, r); }
        unsigned expected = n != 0;
        if (m.end == HDR + 2 && expected && !read_number(fs->reply + HDR, 2)) { return finish(fs, fid, FS_NOT_FOUND); }
        if (m.end != HDR + 2 + QID * expected || read_number(fs->reply + HDR, 2) != expected) { return invalid(fs); }
        uint8_t type = expected ? fs->reply[HDR + 2] : 0x80;
        if (fid != ROOT_FID && clunk(fs, fid) != FS_OK) { return FS_IO; }
        fid = next;
        if (type & 2) { return finish(fs, fid, FS_UNSUPPORTED); } /* Symlinks are outside this profile. */
        *directory = (type & 0x80) != 0;
        while (*path == '/') { ++path; }
    } while (*path);
    *result = fid;
    return FS_OK;
}

enum fs_result ninep_stat(struct ninep *fs, const char *path, struct ninep_info *info)
{
    unsigned fid;
    bool directory;
    enum fs_result r = walk(fs, path, &fid, &directory);
    if (r != FS_OK) { return r; }
    struct message m = begin(fs, TGETATTR);
    put(&m, fid, 4);
    put(&m, 0x7ff, 8);
    r = rpc(&m);
    if (r == FS_OK) {
        if (m.end != HDR + 153 || !(read_number(fs->reply + HDR, 8) & 1)) { return invalid(fs); }
        uint64_t mode = read_number(fs->reply + HDR + 21, 4) & 0170000;
        if (mode != (directory ? 0040000u : 0100000u)) { return finish(fs, fid, FS_UNSUPPORTED); }
        *info = (struct ninep_info){directory ? 0 : read_number(fs->reply + HDR + 49, 8), directory};
    }
    return finish(fs, fid, r);
}

static enum fs_result open_fid(struct ninep *fs, unsigned fid, bool directory)
{
    struct message m = begin(fs, TLOPEN);
    put(&m, fid, 4);
    put(&m, directory ? 00200000 : 0, 4);
    enum fs_result r = rpc(&m);
    return r == FS_OK && m.end != HDR + QID + 4 ? invalid(fs) : r;
}
static enum fs_result
read_fid(struct ninep *fs, unsigned fid, uint8_t type, uint64_t offset, unsigned count, size_t *got)
{
    struct message m = begin(fs, type);
    put(&m, fid, 4);
    put(&m, offset, 8);
    put(&m, count, 4);
    enum fs_result r = rpc(&m);
    if (r != FS_OK) { return r; }
    if (m.end < HDR + 4) { return invalid(fs); }
    size_t n = (size_t)read_number(fs->reply + HDR, 4);
    if (n > count || n != m.end - HDR - 4) { return invalid(fs); }
    *got = n;
    return FS_OK;
}

enum fs_result
ninep_read(struct ninep *fs, const char *path, uint64_t offset, void *buffer, size_t bytes, size_t *count)
{
    *count = 0;
    if (bytes > UINT64_MAX - offset) { return FS_BAD_ARGUMENT; }
    unsigned fid;
    bool directory;
    enum fs_result r = walk(fs, path, &fid, &directory);
    if (r != FS_OK) { return r; }
    if (directory) { return finish(fs, fid, FS_IS_DIR); }
    r = open_fid(fs, fid, false);
    while (r == FS_OK && *count < bytes) {
        size_t want = bytes - *count, got = 0;
        if (want > fs->msize - HDR - 4) { want = fs->msize - HDR - 4; }
        r = read_fid(fs, fid, TREAD, offset + *count, (unsigned)want, &got);
        if (r != FS_OK || !got) { break; }
        memcpy((uint8_t *)buffer + *count, fs->reply + HDR + 4, got);
        *count += got;
    }
    return finish(fs, fid, r);
}

enum fs_result ninep_list(struct ninep *fs, const char *path, ramfs_emit emit, void *context)
{
    unsigned fid;
    bool directory;
    enum fs_result r = walk(fs, path, &fid, &directory);
    if (r != FS_OK) { return r; }
    if (!directory) {
        r = finish(fs, fid, FS_OK);
        struct ninep_info info;
        if (r == FS_OK) { r = ninep_stat(fs, path, &info); }
        if (r == FS_OK) {
            const char *leaf = path;
            for (; *path; ++path) {
                if (*path == '/') { leaf = path + 1; }
            }
            emit(leaf, false, (size_t)info.bytes, context);
        }
        return r;
    }
    r = open_fid(fs, fid, true);
    uint64_t cursor = 0;
    for (unsigned batch = 0; r == FS_OK && batch < 1024; ++batch) {
        size_t got = 0;
        r = read_fid(fs, fid, TREADDIR, cursor, fs->msize - HDR - 4, &got);
        if (r != FS_OK || !got) { return finish(fs, fid, r); }
        size_t at = HDR + 4, end = at + got;
        while (at < end) {
            if (end - at < 24) { return invalid(fs); }
            const uint8_t *entry = fs->reply + at;
            uint64_t next = read_number(entry + QID, 8);
            size_t n = (size_t)read_number(entry + 22, 2);
            if (!n || n > end - at - 24 || next == cursor) { return invalid(fs); }
            at += 24 + n;
            cursor = next;
            if (n > RAMFS_NAME_MAX || (entry[21] != 4 && entry[21] != 8)) { continue; }
            char name[RAMFS_NAME_MAX + 1];
            for (size_t i = 0; i < n; ++i) {
                if (!entry[24 + i] || entry[24 + i] == '/') { return invalid(fs); }
                name[i] = (char)entry[24 + i];
            }
            name[n] = 0;
            if (name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.'))) { continue; }
            emit(name, entry[21] == 4, 0, context);
        }
    }
    return finish(fs, fid, r == FS_OK ? FS_BAD_ARGUMENT : r);
}
