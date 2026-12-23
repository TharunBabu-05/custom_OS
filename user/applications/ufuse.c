#include "fuse_abi.h"
#include "http_net.h"
#include "ustar.h"
#include "compress.h"
#include "libc.h"
#include "text_io.h"
#include <string.h>

enum { MAX_FILE = 32768, MAX_IMAGE = 1024 * 1024, MAX_MEMBERS = 128 };
struct member {
    char path[UOS_FUSE_PATH];
    const unsigned char *data;
    uint32_t bytes;
    bool directory;
};
struct provider {
    struct member members[MAX_MEMBERS];
    unsigned count;
    unsigned char *storage, *expanded;
    size_t storage_size, expanded_bytes;
    char directory[UOS_FUSE_PATH], host[254], route[HTTP1_PATH_MAX];
    struct uos_tcp_peer peer;
    bool write, network;
};
static void *map_buffer(size_t bytes)
{
    int64_t address = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    return address < 0 ? NULL : (void *)(uintptr_t)address;
}
static void unmap_buffer(void *buffer, size_t size)
{
    if (buffer) { (void)uos_munmap(buffer, size); }
}

static uint16_t get16(const unsigned char *p) { return (uint16_t)(p[0] | (unsigned)p[1] << 8); }
static uint32_t get32(const unsigned char *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static bool valid_path(const char *name)
{
    while (*name) {
        size_t n = 0;
        while (name[n] && name[n] != '/') {
            if ((unsigned char)name[n] < 32 || name[n] == '\\' || name[n] == 127) { return false; }
            ++n;
        }
        if (!n || n > 31 || (name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')))) { return false; }
        name += n;
        if (*name && !*++name) { return false; }
    }
    return true;
}
static struct member *find(struct provider *p, const char *name)
{
    for (unsigned i = 0; i < p->count; ++i) {
        if (!strcmp(p->members[i].path, name)) { return &p->members[i]; }
    }
    return NULL;
}
static bool add(struct provider *p, char *name, bool directory, const unsigned char *data, uint32_t bytes)
{
    if (!valid_path(name)) { return false; }
    for (char *slash = name; *slash; ++slash) {
        if (*slash != '/') { continue; }
        *slash = 0;
        struct member *parent = find(p, name);
        if (!parent && p->count < MAX_MEMBERS) {
            parent = &p->members[p->count++];
            (void)strlcpy(parent->path, name, sizeof(parent->path));
            parent->directory = true;
        }
        *slash = '/';
        if (!parent || !parent->directory) { return false; }
    }
    if (!*name) { return directory; }
    struct member *m = find(p, name);
    if (m) { return m->directory && directory; }
    if (p->count == MAX_MEMBERS) { return false; }
    m = &p->members[p->count++];
    (void)strlcpy(m->path, name, sizeof(m->path));
    m->directory = directory;
    m->data = data;
    m->bytes = bytes;
    return true;
}
static bool tar(struct provider *p, size_t bytes)
{
    struct ustar_index index;
    if (!ustar_scan(p->storage, bytes, &index)) { return false; }
    for (unsigned i = 0; i < index.count; ++i) {
        struct ustar_member m;
        unsigned offset = index.offsets[i];
        ustar_member_at(p->storage, (uint16_t)offset, &m);
        if (!add(p, m.path, m.directory, p->storage + offset + USTAR_BLOCK, m.bytes)) { return false; }
    }
    return true;
}
static bool zip_member(struct provider *p, const unsigned char *central, unsigned end)
{
    const unsigned char *in = p->storage;
    unsigned flags = get16(central + 8), method = get16(central + 10), n = get16(central + 28);
    unsigned at = get32(central + 42), packed = get32(central + 20), bytes = get32(central + 24);
    if ((flags & ~0x080eu) || (method != 0 && method != 8) || !n || n >= 256 || get16(central + 34) ||
        bytes > MAX_FILE || at > end || end - at < 30 || get32(in + at) != 0x04034b50 || get16(in + at + 6) != flags ||
        get16(in + at + 8) != method || get16(in + at + 26) != n) {
        return false;
    }
    unsigned start = at + 30 + n + get16(in + at + 28);
    if (start > end || packed > end - start || memcmp(in + at + 30, central + 46, n) || memchr(central + 46, 0, n)) {
        return false;
    }
    char name[256];
    memcpy(name, central + 46, n);
    name[n] = 0;
    bool directory = name[n - 1] == '/';
    if (directory) { name[--n] = 0; }
    if (directory && (!n || bytes)) { return false; }
    if (method == 0 && packed != bytes) { return false; }
    const unsigned char *data = in + start;
    if (method == 8) {
        if (bytes > MAX_IMAGE - p->expanded_bytes) { return false; }
        if (!p->expanded) { p->expanded = map_buffer(MAX_IMAGE); }
        if (!p->expanded) { return false; }
        unsigned char *expanded = p->expanded + p->expanded_bytes;
        size_t decoded;
        if (!deflate_unpack(in + start, packed, expanded, bytes, &decoded) || decoded != bytes) { return false; }
        data = expanded;
        p->expanded_bytes += bytes;
    }
    return compression_crc32(data, bytes) == get32(central + 16) && add(p, name, directory, data, bytes);
}
static bool zip(struct provider *p, size_t bytes)
{
    if (bytes < 22) { return false; }
    const unsigned char *in = p->storage;
    unsigned end = (unsigned)bytes - 22;
    while (get32(in + end) != 0x06054b50 || get16(in + end + 20) != bytes - end - 22) {
        if (!end || bytes - end - 22 >= 65535) { return false; }
        --end;
    }
    unsigned count = get16(in + end + 10), at = get32(in + end + 16), central = at;
    if (count > MAX_MEMBERS || get16(in + end + 4) || get16(in + end + 6) || get16(in + end + 8) != count || at > end ||
        get32(in + end + 12) != end - at) {
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (end - at < 46 || get32(in + at) != 0x02014b50) { return false; }
        unsigned entry = 46 + get16(in + at + 28) + get16(in + at + 30) + get16(in + at + 32);
        if (entry > end - at || !zip_member(p, in + at, central)) { return false; }
        at += entry;
    }
    return at == end;
}
static bool archive(struct provider *p, const char *mode, const char *path)
{
    struct uos_entry info;
    if (uos_stat(path, &info) || info.type != UOS_FILE || !info.bytes || info.bytes > MAX_IMAGE) { return false; }
    p->storage_size = (size_t)info.bytes;
    p->storage = map_buffer(p->storage_size);
    if (!p->storage) { return false; }
    size_t bytes;
    if (!tls_file(path, p->storage, (size_t)info.bytes, &bytes)) { return false; }
    if (!strcmp(mode, "zip")) { return zip(p, bytes); }
    if (bytes >= 2 && p->storage[0] == 0x1f && p->storage[1] == 0x8b) {
        unsigned char *unpacked = map_buffer(USTAR_LIMIT);
        if (!unpacked || !gzip_unpack(p->storage, bytes, unpacked, USTAR_LIMIT, &bytes)) {
            unmap_buffer(unpacked, USTAR_LIMIT);
            return false;
        }
        unmap_buffer(p->storage, p->storage_size);
        p->storage = unpacked;
        p->storage_size = USTAR_LIMIT;
    }
    return tar(p, bytes);
}
static bool directory_path(struct provider *p, const char *name, char dest[256])
{
    size_t root = strlen(p->directory), n = strlen(name);
    if (root + n >= 256) { return false; }
    memcpy(dest, p->directory, root);
    memcpy(dest + root, name, n + 1);
    /* Reject symlink components in the mirror of the trusted source tree. */
    for (size_t i = root + 1; i <= root + n; ++i) {
        if (dest[i] && dest[i] != '/') { continue; }
        char c = dest[i];
        dest[i] = 0;
        struct uos_file_metadata info;
        bool ok =
            !uos_vfs_control(UOS_VFS_LSTAT, dest, (uintptr_t)&info, sizeof(info)) && (info.mode & 0170000) != 0120000;
        dest[i] = c;
        if (!ok) { return false; }
    }
    return true;
}
static void directory_reply(struct provider *p, struct uos_fuse_message *m, unsigned wanted)
{
    char path[256];
    if (!directory_path(p, m->path, path)) {
        m->status = UOS_FUSE_MISSING;
        return;
    }
    if (m->operation == UOS_FUSE_LOOKUP) {
        struct uos_entry entry;
        if (uos_stat(path, &entry)) {
            m->status = UOS_FUSE_MISSING;
            return;
        }
        m->type = entry.type;
        m->size = entry.bytes;
        m->readonly = !p->write;
    } else if (m->operation == UOS_FUSE_READDIR) {
        struct uos_entry entry;
        int64_t n = uos_readdir(path, m->offset, &entry);
        if (n > 0) {
            memcpy(m->data, &entry, sizeof(entry));
            m->bytes = sizeof(entry);
        } else if (n < 0) {
            m->status = UOS_FUSE_IO;
        }
    } else {
        bool write = m->operation == UOS_FUSE_WRITE;
        if (write && !p->write) {
            m->status = UOS_FUSE_DENIED;
            return;
        }
        int64_t fd = uos_open(path, write ? UOS_WRITE : UOS_READ);
        if (fd < 0) {
            m->status = UOS_FUSE_DENIED;
            return;
        }
        int64_t n = write ? uos_pwrite((uint64_t)fd, m->data, wanted, m->offset)
                          : uos_pread((uint64_t)fd, m->data, wanted, m->offset);
        if (uos_close((uint64_t)fd) || n < 0) {
            m->status = UOS_FUSE_IO;
        } else {
            m->bytes = (uint32_t)n;
        }
    }
}
struct response {
    unsigned char *data;
    size_t bytes;
};
static bool body(void *ctx, const void *data, size_t bytes)
{
    struct response *r = ctx;
    if (bytes > MAX_FILE - r->bytes) { return false; }
    memcpy(r->data + r->bytes, data, bytes);
    r->bytes += bytes;
    return true;
}
static bool refresh(struct provider *p)
{
    struct tls_net tcp = {0};
    if (!tls_net_open(&tcp, &p->peer)) { return false; }
    struct http_net net = {&tcp, NULL};
    struct http1_io io = http_net_io(&net);
    struct http1_message reply;
    struct response data = {.data = p->expanded};
    bool ok = http1_get(&io, p->host, p->route, true) && http1_headers(&io, &reply, false) == 1 &&
        reply.status == 200 && http1_body(&io, &reply, body, &data);
    tls_net_close(&tcp);
    if (ok) {
        memcpy(p->storage, p->expanded, data.bytes);
        p->members[0].bytes = (uint32_t)data.bytes;
    }
    return ok;
}
static void archive_reply(struct provider *p, struct uos_fuse_message *m, unsigned wanted)
{
    const char *name = *m->path ? m->path + 1 : m->path;
    struct member *member = *name ? find(p, name) : NULL;
    if (*name && !member) {
        m->status = UOS_FUSE_MISSING;
        return;
    }
    if (m->operation == UOS_FUSE_LOOKUP) {
        if (p->network && !refresh(p)) {
            m->status = UOS_FUSE_IO;
            return;
        }
        m->type = !member || member->directory ? UOS_DIRECTORY : UOS_FILE;
        m->size = member ? member->bytes : 0;
        m->readonly = 1;
    } else if (m->operation == UOS_FUSE_READDIR) {
        if (member && !member->directory) {
            m->status = UOS_FUSE_MISSING;
            return;
        }
        size_t prefix = strlen(name);
        uint64_t index = 0;
        for (unsigned i = 0; i < p->count; ++i) {
            const struct member *m2 = &p->members[i];
            const char *leaf = m2->path;
            if (prefix) {
                if (strncmp(leaf, name, prefix) || leaf[prefix] != '/') { continue; }
                leaf += prefix + 1;
            }
            if (strchr(leaf, '/') || index++ != m->offset) { continue; }
            struct uos_entry entry = {.bytes = m2->bytes, .type = m2->directory ? UOS_DIRECTORY : UOS_FILE};
            (void)strlcpy(entry.name, leaf, sizeof(entry.name));
            memcpy(m->data, &entry, sizeof(entry));
            m->bytes = sizeof(entry);
            break;
        }
    } else if (m->operation == UOS_FUSE_WRITE) {
        m->status = UOS_FUSE_DENIED;
    } else if (member && !member->directory && m->offset < member->bytes) {
        size_t n = member->bytes - (size_t)m->offset;
        if (n > wanted) { n = wanted; }
        memcpy(m->data, member->data + m->offset, n);
        m->bytes = (uint32_t)n;
    }
}
static bool serve(struct provider *p, unsigned seconds)
{
    int64_t fd = uos_nfd_open("/dev/fuse", UOS_READ | UOS_WRITE | UOS_CLOEXEC);
    if (fd < 0) {
        printf("ufuse: /dev/fuse open failed (%lld)\n", (long long)fd);
        return false;
    }
    int64_t mounted = uos_ioctl((unsigned)fd, UOS_IOCTL_FUSE_MOUNT, NULL, 0);
    bool good = mounted == 0;
    if (!good) { printf("ufuse: mount failed (%lld)\n", (long long)mounted); }
    if (good) { uos_puts("ufuse: mounted at /mnt/fuse\n"); }
    int64_t deadline = uos_time_ms() + (int64_t)seconds * 1000;
    while (good && uos_time_ms() < deadline) {
        struct uos_poll_fd poll = {.fd = (int32_t)fd, .events = UOS_EVENT_READ};
        int64_t ready = uos_poll(&poll, 1, 100);
        if (ready < 0) {
            good = false;
            break;
        }
        if (!ready) { continue; }
        struct uos_fuse_message m;
        int64_t r = uos_ioctl((unsigned)fd, UOS_IOCTL_FUSE_NEXT, &m, sizeof(m));
        if (r == UOS_EAGAIN) { continue; }
        if (r) {
            good = false;
            break;
        }
        unsigned wanted = m.bytes;
        m.bytes = 0;
        if (p->directory[0]) {
            directory_reply(p, &m, wanted);
        } else {
            archive_reply(p, &m, wanted);
        }
        r = uos_ioctl((unsigned)fd, UOS_IOCTL_FUSE_REPLY, &m, sizeof(m));
        if (r && r != UOS_ENOENT) { good = false; }
    }
    (void)uos_ioctl((unsigned)fd, UOS_IOCTL_FUSE_UNMOUNT, NULL, 0);
    (void)uos_nfd_close((unsigned)fd);
    return good;
}
int app_main(void)
{
    char mode[8], path[256], duration[5];
    unsigned seconds;
    int64_t argc = uos_argc();
    if ((argc != 4 && argc != 6) || uos_arg(1, mode, sizeof(mode)) <= 0 || uos_arg(2, path, sizeof(path)) <= 0 ||
        uos_arg((unsigned)argc - 1, duration, sizeof(duration)) <= 0 || !text_count(duration, 300, &seconds) ||
        !seconds) {
        uos_puts("Usage: ufuse tar|zip|dir|rwdir PATH SECONDS | ufuse http IP:PORT HOST PATH SECONDS\n");
        return 2;
    }
    struct provider *p = calloc(1, sizeof(*p));
    if (!p) { return 1; }
    bool ok = false;
    if (argc == 4 && (!strcmp(mode, "tar") || !strcmp(mode, "zip"))) {
        ok = archive(p, mode, path);
    } else if (argc == 4 && (!strcmp(mode, "dir") || !strcmp(mode, "rwdir"))) {
        struct uos_file_metadata info;
        ok = path[0] == '/' && path[1] && valid_path(path + 1) && strncmp(path, "/mnt", 4) &&
            !uos_vfs_control(UOS_VFS_LSTAT, path, (uintptr_t)&info, sizeof(info)) && (info.mode & 0170000) == 0040000;
        if (ok) {
            (void)strlcpy(p->directory, path, sizeof(p->directory));
            p->write = !strcmp(mode, "rwdir");
        }
    } else if (argc == 6 && !strcmp(mode, "http")) {
        char *port = strchr(path, ':');
        if (port) { *port++ = 0; }
        ok = port && tls_net_peer(path, port, &p->peer) && uos_arg(3, p->host, sizeof(p->host)) > 0 &&
            uos_arg(4, p->route, sizeof(p->route)) > 0;
        if (ok) {
            p->storage = map_buffer(MAX_FILE);
            p->storage_size = MAX_FILE;
            p->network = true;
            p->expanded = map_buffer(MAX_FILE);
            char name[] = "body";
            ok = p->storage && p->expanded && add(p, name, false, p->storage, 0) && refresh(p);
        }
    }
    if (ok) {
        ok = serve(p, seconds);
    } else {
        uos_puts("ufuse: source unavailable or invalid\n");
    }
    unmap_buffer(p->expanded, p->network ? MAX_FILE : MAX_IMAGE);
    unmap_buffer(p->storage, p->storage_size);
    free(p);
    if (!ok) { uos_puts("ufuse: source or mount unavailable\n"); }
    return ok ? 0 : 1;
}
