#include "dir_walk.h"
#include "text_io.h"
#include "sha256.h"
#include "compress.h"
#include "tcp_io.h"
#include "tls_net.h"
#include "libc.h"
#include <string.h>

enum { CHUNK_BYTES = 4096, DIGEST = 32, HEADER = 48, RECORD = 12, MANIFEST_MAX = 1024 * 1024 };
static const unsigned char magic[8] = {'O', 'U', 'B', 'K', 1, 0, 0, 0};
static const unsigned char transfer[8] = {'O', 'U', 'B', 'D', 1, 0, 0, 0};
struct manifest {
    unsigned char *data;
    size_t used, capacity;
    uint32_t count;
};
struct item {
    const unsigned char *path, *digests;
    size_t path_bytes, chunks;
    uint64_t bytes;
    bool directory;
};
struct merkle {
    unsigned char peaks[32][DIGEST];
    uint32_t mask;
};
struct chunk {
    const unsigned char *hash;
    unsigned bytes;
    bool present;
};
struct inventory {
    struct chunk *slots;
    size_t count, capacity;
};
struct connection {
    struct tls_net net;
    struct tls13_channel *tls;
};

static void *map_buffer(size_t bytes)
{
    int64_t address = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    return address < 0 ? NULL : (void *)(uintptr_t)address;
}
static void unmap_buffer(void *buffer, size_t bytes)
{
    if (buffer) { (void)uos_munmap(buffer, bytes); }
}

static void put32(unsigned char *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(value >> (8 * i)); }
}
static uint32_t get32(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static bool name_ok(const unsigned char *p, size_t n, bool paths)
{
    if (!n || n >= DIR_WALK_PATH_BYTES) { return false; }
    for (size_t at = 0; at < n;) {
        size_t first = at;
        while (at < n && p[at] != '/') {
            if (p[at] < 32 || p[at] == 127 || p[at] == '\\') { return false; }
            ++at;
        }
        size_t bytes = at - first;
        if (!bytes || bytes > 31 || (p[first] == '.' && (bytes == 1 || (bytes == 2 && p[first + 1] == '.')))) {
            return false;
        }
        if (at < n && (!paths || ++at == n)) { return false; }
    }
    return true;
}
static void digest(const void *data, size_t bytes, unsigned char hash[DIGEST])
{
    struct sha256 sha;
    sha256_init(&sha);
    sha256_update(&sha, data, bytes);
    sha256_final(&sha, hash);
}
static void leaf(const void *data, size_t bytes, unsigned char hash[DIGEST])
{
    struct sha256 sha;
    const unsigned char tag = 0;
    sha256_init(&sha);
    sha256_update(&sha, &tag, 1);
    sha256_update(&sha, data, bytes);
    sha256_final(&sha, hash);
}
static void branch(const unsigned char *left, const unsigned char *right, unsigned char out[DIGEST])
{
    unsigned char input[2 * DIGEST + 1] = {1};
    memcpy(input + 1, left, DIGEST);
    memcpy(input + 1 + DIGEST, right, DIGEST);
    digest(input, sizeof(input), out);
}
static void merkle_add(struct merkle *tree, const void *data, size_t bytes)
{
    unsigned char hash[DIGEST];
    leaf(data, bytes, hash);
    unsigned i = 0;
    while (tree->mask & (1u << i)) {
        branch(tree->peaks[i], hash, hash);
        tree->mask &= ~(1u << i);
        ++i;
    }
    memcpy(tree->peaks[i], hash, DIGEST);
    tree->mask |= 1u << i;
}
static void merkle_root(const struct merkle *tree, unsigned char out[DIGEST])
{
    bool have = false;
    for (unsigned i = 0; i < 32; ++i) {
        if (!(tree->mask & (1u << i))) { continue; }
        if (have) {
            branch(tree->peaks[i], out, out);
        } else {
            memcpy(out, tree->peaks[i], DIGEST);
            have = true;
        }
    }
    if (!have) { leaf("", 0, out); }
}
static bool joined(char out[256], const char *base, const char *piece)
{
    size_t a = strlen(base), b = strlen(piece);
    bool slash = a && base[a - 1] != '/';
    if (a + slash + b >= 256) { return false; }
    memcpy(out, base, a);
    if (slash) { out[a++] = '/'; }
    memcpy(out + a, piece, b + 1);
    return true;
}
static bool mkdir_if_needed(const char *path)
{
    if (!uos_mkdir(path)) { return true; }
    struct uos_file_metadata info;
    return !uos_vfs_control(UOS_VFS_LSTAT, path, (uintptr_t)&info, sizeof(info)) && (info.mode & 0170000) == 0040000;
}
static bool repository(const char *root)
{
    char path[256];
    return mkdir_if_needed(root) && joined(path, root, "chunks") && mkdir_if_needed(path) &&
        joined(path, root, "snapshots") && mkdir_if_needed(path);
}
static bool sync_repository(const char *root)
{
    struct uos_fs_info info;
    return !uos_statfs(root, &info) && (info.type != UOS_FS_SNAPSHOT || !uos_sync());
}
static bool manifest_path(char out[256], const char *repo, const char *name)
{
    char directory[256];
    return name_ok((const unsigned char *)name, strlen(name), false) && joined(directory, repo, "snapshots") &&
        joined(out, directory, name);
}
static bool chunk_path(char out[256], const char *repo, const unsigned char hash[DIGEST], bool create)
{
    const char *alphabet = "abcdefghijklmnopqrstuvwxyz234567";
    char id[53], directory[256], prefix[256];
    unsigned pending = 0, bits = 0, n = 0;
    for (unsigned i = 0; i < DIGEST; ++i) {
        pending = (pending << 8) | hash[i];
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            id[n++] = alphabet[(pending >> bits) & 31];
        }
    }
    if (bits) { id[n++] = alphabet[(pending << (5 - bits)) & 31]; }
    id[n] = 0;
    char half[27];
    memcpy(half, id, 26);
    half[26] = 0;
    return joined(directory, repo, "chunks") && joined(prefix, directory, half) &&
        (!create || mkdir_if_needed(prefix)) && joined(out, prefix, id + 26);
}
static bool write_all(int64_t fd, const void *buffer, size_t bytes)
{
    const unsigned char *p = buffer;
    while (bytes) {
        size_t n = bytes > 512 ? 512 : bytes;
        int64_t actual = uos_write_file((uint64_t)fd, p, n);
        if (actual <= 0 || actual > (int64_t)n) { return false; }
        bytes -= (size_t)actual;
        p += actual;
    }
    return true;
}
static bool publish(const char *path, const char *repo, const void *data, size_t bytes)
{
    char temporary[256], leaf_name[30];
    unsigned clock = (unsigned)uos_time_us(), owner = (unsigned)uos_gettid();
    int64_t fd = UOS_EEXIST;
    for (unsigned attempt = 0; attempt < 8 && fd == UOS_EEXIST; ++attempt) {
        (void)snprintf(leaf_name, sizeof(leaf_name), ".stage-%08x%08x", owner, clock + attempt);
        if (!joined(temporary, repo, leaf_name)) { return false; }
        fd = uos_open(temporary, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    }
    if (fd < 0) { return false; }
    bool ok = write_all(fd, data, bytes);
    ok = !uos_close((uint64_t)fd) && ok && !uos_rename(temporary, path);
    if (!ok) { (void)uos_remove(temporary, 0); }
    return ok;
}
static bool unpack(const unsigned char *packed, size_t n, unsigned char *raw, size_t bytes, const unsigned char *hash)
{
    if (!n || n > bytes) { return false; }
    if (n == bytes) {
        memcpy(raw, packed, n);
    } else {
        size_t actual;
        if (!lz4_unpack(packed, n, raw, bytes, &actual) || actual != bytes) { return false; }
    }
    unsigned char observed[DIGEST];
    digest(raw, bytes, observed);
    return !memcmp(observed, hash, DIGEST);
}
static bool load_chunk(
    const char *repo, const unsigned char *hash, size_t bytes, unsigned char *raw, unsigned char *packed,
    size_t *packed_bytes)
{
    char path[256];
    return chunk_path(path, repo, hash, false) && tls_file(path, packed, bytes, packed_bytes) &&
        unpack(packed, *packed_bytes, raw, bytes, hash);
}
static bool keep_chunk(
    const char *repo, const unsigned char *hash, size_t bytes, unsigned char *raw, const unsigned char *incoming,
    size_t n)
{
    char path[256];
    unsigned char check[CHUNK_BYTES];
    size_t have;
    if (load_chunk(repo, hash, bytes, raw, check, &have)) { return true; }
    return chunk_path(path, repo, hash, true) && unpack(incoming, n, raw, bytes, hash) &&
        (publish(path, repo, incoming, n) || load_chunk(repo, hash, bytes, raw, check, &have));
}
static bool item_at(const struct manifest *m, size_t *at, struct item *out)
{
    if (*at > m->used || m->used - *at < RECORD) { return false; }
    const unsigned char *h = m->data + *at;
    size_t length = h[1];
    uint64_t bytes = get32(h + 4) | (uint64_t)get32(h + 8) << 32;
    if ((h[0] != UOS_DIRECTORY && h[0] != UOS_FILE) || h[2] || h[3] || (h[0] == UOS_DIRECTORY && bytes) ||
        length > m->used - *at - RECORD || !name_ok(h + RECORD, length, true)) {
        return false;
    }
    uint64_t chunks = bytes / CHUNK_BYTES + (bytes % CHUNK_BYTES != 0);
    if (chunks > (m->used - *at - RECORD - length) / DIGEST) { return false; }
    *out = (struct item){h + RECORD, h + RECORD + length, length, (size_t)chunks, bytes, h[0] == UOS_DIRECTORY};
    *at += RECORD + length + (size_t)chunks * DIGEST;
    return true;
}
static unsigned chunk_size(const struct item *entry, size_t index)
{
    uint64_t left = entry->bytes - index * (uint64_t)CHUNK_BYTES;
    return left > CHUNK_BYTES ? CHUNK_BYTES : (unsigned)left;
}
static bool manifest_check(struct manifest *m)
{
    if (m->used < HEADER || m->used > MANIFEST_MAX || memcmp(m->data, magic, sizeof(magic)) ||
        get32(m->data + 12) != m->used - HEADER) {
        return false;
    }
    m->count = get32(m->data + 8);
    struct merkle tree = {0};
    size_t at = HEADER;
    for (unsigned i = 0; i < m->count; ++i) {
        struct item entry;
        size_t start = at;
        if (!item_at(m, &at, &entry)) { return false; }
        merkle_add(&tree, m->data + start, at - start);
    }
    unsigned char root[DIGEST];
    merkle_root(&tree, root);
    return at == m->used && !memcmp(root, m->data + 16, DIGEST);
}
static bool load_manifest(const char *repo, const char *name, struct manifest *m)
{
    char path[256];
    struct uos_entry info;
    if (!manifest_path(path, repo, name) || uos_stat(path, &info) || info.bytes < HEADER || info.bytes > MANIFEST_MAX) {
        return false;
    }
    m->capacity = (size_t)info.bytes;
    m->data = map_buffer(m->capacity);
    return m->data && tls_file(path, m->data, (size_t)info.bytes, &m->used) && manifest_check(m);
}
struct snapshot {
    struct manifest *manifest;
    struct merkle tree;
    const char *repo;
    size_t prefix;
};
static bool capture(const char *path, const char *name, const struct uos_entry *entry, void *context)
{
    (void)name;
    struct snapshot *s = context;
    if (!s->prefix) {
        s->prefix = strlen(path) + (path[strlen(path) - 1] != '/');
        return entry->type == UOS_DIRECTORY;
    }
    struct uos_file_metadata metadata;
    if (uos_vfs_control(UOS_VFS_LSTAT, path, (uintptr_t)&metadata, sizeof(metadata)) ||
        ((metadata.mode & 0170000) != (entry->type == UOS_DIRECTORY ? 0040000 : 0100000))) {
        return false;
    }
    const char *relative = path + s->prefix;
    size_t n = strlen(relative);
    uint64_t bytes = entry->type == UOS_FILE ? entry->bytes : 0;
    uint64_t chunks = bytes / CHUNK_BYTES + (bytes % CHUNK_BYTES != 0);
    struct manifest *m = s->manifest;
    if (!name_ok((const unsigned char *)relative, n, true) || m->used + RECORD + n > MANIFEST_MAX ||
        chunks > (MANIFEST_MAX - m->used - RECORD - n) / DIGEST) {
        return false;
    }
    unsigned char *record = m->data + m->used;
    memset(record, 0, RECORD);
    record[0] = (unsigned char)entry->type;
    record[1] = (unsigned char)n;
    put32(record + 4, (uint32_t)bytes);
    put32(record + 8, (uint32_t)(bytes >> 32));
    memcpy(record + RECORD, relative, n);
    int64_t fd = entry->type == UOS_FILE ? uos_open(path, UOS_READ) : -1;
    if (entry->type == UOS_FILE && fd < 0) { return false; }
    unsigned char raw[CHUNK_BYTES], packed[CHUNK_BYTES], decoded[CHUNK_BYTES];
    bool ok = true;
    for (uint64_t i = 0, left = bytes; i < chunks && ok; ++i) {
        size_t wanted = left > CHUNK_BYTES ? CHUNK_BYTES : (size_t)left;
        for (size_t at = 0; at < wanted;) {
            size_t count = wanted - at > 512 ? 512 : wanted - at;
            if (uos_read((uint64_t)fd, raw + at, count) != (int64_t)count) {
                ok = false;
                break;
            }
            at += count;
        }
        if (!ok) { break; }
        unsigned char *hash = record + RECORD + n + i * DIGEST;
        digest(raw, wanted, hash);
        size_t compressed;
        bool smaller = lz4_pack(raw, wanted, packed, wanted, &compressed) && compressed < wanted;
        ok = keep_chunk(s->repo, hash, wanted, decoded, smaller ? packed : raw, smaller ? compressed : wanted);
        left -= wanted;
    }
    if (fd >= 0) {
        unsigned char extra;
        ok = ok && uos_read((uint64_t)fd, &extra, 1) == 0;
        ok = !uos_close((uint64_t)fd) && ok;
    }
    if (ok) {
        size_t added = RECORD + n + (size_t)chunks * DIGEST;
        merkle_add(&s->tree, record, added);
        m->used += added;
        ++m->count;
    }
    return ok;
}
static bool check_or_restore(const char *repo, const struct manifest *m, const char *dest)
{
    size_t at = HEADER;
    for (unsigned i = 0; i < m->count; ++i) {
        struct item entry;
        if (!item_at(m, &at, &entry)) { return false; }
        char path[256];
        int64_t fd = -1;
        if (dest) {
            char relative[256];
            memcpy(relative, entry.path, entry.path_bytes);
            relative[entry.path_bytes] = 0;
            if (!joined(path, dest, relative)) { return false; }
            if (entry.directory) {
                if (uos_mkdir(path)) { return false; }
                continue;
            }
            fd = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
            if (fd < 0) { return false; }
        }
        bool good = true;
        for (size_t c = 0; c < entry.chunks && good; ++c) {
            unsigned char raw[CHUNK_BYTES], packed[CHUNK_BYTES];
            size_t n;
            unsigned bytes = chunk_size(&entry, c);
            good = load_chunk(repo, entry.digests + c * DIGEST, bytes, raw, packed, &n) &&
                (fd < 0 || write_all(fd, raw, bytes));
        }
        if (fd >= 0) { good = !uos_close((uint64_t)fd) && good; }
        if (!good) { return false; }
    }
    return true;
}

static void discard_restore(const char *stage, const struct manifest *m)
{
    size_t bytes = m->count * sizeof(uint32_t);
    uint32_t *offsets = bytes ? map_buffer(bytes) : NULL;
    size_t at = HEADER;
    unsigned count = 0;
    while (offsets && count < m->count) {
        struct item entry;
        offsets[count] = (uint32_t)at;
        if (!item_at(m, &at, &entry)) { break; }
        ++count;
    }
    while (count) {
        struct item entry;
        at = offsets[--count];
        if (!item_at(m, &at, &entry)) { continue; }
        char relative[256], path[256];
        memcpy(relative, entry.path, entry.path_bytes);
        relative[entry.path_bytes] = 0;
        if (joined(path, stage, relative)) { (void)uos_remove(path, entry.directory); }
    }
    unmap_buffer(offsets, bytes);
    if (uos_remove(stage, 1)) { printf("ubackup: incomplete restore remains at %s\n", stage); }
}

static bool restore_tree(const char *repo, const struct manifest *m, const char *destination)
{
    char target[256], parent[256];
    size_t length = strlen(destination);
    while (length > 1 && destination[length - 1] == '/') { --length; }
    if (!length || length >= sizeof(target)) { return false; }
    memcpy(target, destination, length);
    target[length] = 0;

    const char *slash = strrchr(target, '/');
    size_t prefix = slash ? (size_t)(slash - target) : 0;
    if (prefix) {
        memcpy(parent, target, prefix);
        parent[prefix] = 0;
    } else {
        (void)strlcpy(parent, slash ? "/" : ".", sizeof(parent));
    }
    struct uos_fs_info info;
    if (uos_statfs(parent, &info)) { return false; }
    if (info.type != UOS_FS_SNAPSHOT || info.version != 7) {
        return !uos_mkdir(target) && check_or_restore(repo, m, target);
    }
    struct uos_entry existing;
    if (!uos_stat(target, &existing)) { return false; }

    char stage[256], name[30];
    (void)snprintf(name, sizeof(name), ".restore-%08x%08x", (unsigned)uos_gettid(), (unsigned)uos_time_us());
    if (!joined(stage, parent, name) || uos_mkdir(stage)) { return false; }
    struct uos_file_metadata mode;
    bool modes = (info.flags & UOS_FS_MODE_BITS) != 0;
    bool ok = (!modes ||
               (!uos_vfs_control(UOS_VFS_LSTAT, stage, (uintptr_t)&mode, sizeof(mode)) &&
                !uos_vfs_control(UOS_VFS_CHMOD, stage, 0700, 0))) &&
        check_or_restore(repo, m, stage);
    if (ok && modes) { ok = !uos_vfs_control(UOS_VFS_CHMOD, stage, mode.mode & 0777, 0); }
    if (ok) { ok = !uos_sync() && !uos_rename(stage, target); }
    if (!ok) { discard_restore(stage, m); }
    return ok;
}

static struct chunk *entry_for(struct inventory *index, const unsigned char *hash)
{
    size_t i = (get32(hash) ^ get32(hash + 16)) & (index->capacity - 1);
    while (index->slots[i].hash && memcmp(index->slots[i].hash, hash, DIGEST)) { i = (i + 1) & (index->capacity - 1); }
    return &index->slots[i];
}
static bool inventory(const struct manifest *m, struct inventory *index)
{
    size_t limit = (m->used - HEADER) / DIGEST, capacity = 2;
    while (capacity < 2 * limit) { capacity *= 2; }
    index->slots = map_buffer(capacity * sizeof(*index->slots));
    index->capacity = capacity;
    if (!index->slots) { return false; }
    size_t at = HEADER;
    for (unsigned i = 0; i < m->count; ++i) {
        struct item item;
        if (!item_at(m, &at, &item)) { return false; }
        for (size_t n = 0; n < item.chunks; ++n) {
            const unsigned char *hash = item.digests + n * DIGEST;
            struct chunk *entry = entry_for(index, hash);
            unsigned bytes = chunk_size(&item, n);
            if (entry->hash && bytes != entry->bytes) { return false; }
            if (!entry->hash) {
                *entry = (struct chunk){hash, bytes, false};
                ++index->count;
            }
        }
    }
    return true;
}
static bool send_bytes(struct connection *c, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    while (bytes) {
        size_t n = bytes > 4096 ? 4096 : bytes;
        if (c->tls ? !tls13_write(c->tls, p, n) : tcp_write_all(c->net.socket, p, n, c->net.deadline) != 0) {
            return false;
        }
        p += n;
        bytes -= n;
    }
    return true;
}
static bool recv_bytes(struct connection *c, void *data, size_t bytes)
{
    unsigned char *p = data;
    if (!c->tls) { return tcp_read_exact(c->net.socket, p, bytes, c->net.deadline) == 0; }
    while (bytes) {
        size_t n = bytes > 4096 ? 4096 : bytes;
        int64_t actual = tls13_read(c->tls, p, n);
        if (actual <= 0 || actual > (int64_t)n) { return false; }
        p += actual;
        bytes -= (size_t)actual;
    }
    return true;
}
static bool
difference(const char *repo, const struct manifest *old, const struct manifest *next, struct connection *c, bool resume)
{
    struct inventory base = {0}, wanted = {0};
    bool ok = (!old->data || inventory(old, &base)) && inventory(next, &wanted);
    size_t changed = 0;
    for (size_t i = 0; ok && i < wanted.capacity; ++i) {
        struct chunk *now = &wanted.slots[i];
        if (!now->hash) { continue; }
        now->present = base.slots && entry_for(&base, now->hash)->hash;
        changed += !now->present;
    }
    if (!c && ok) { printf("ubackup: %zu new chunks of %zu\n", changed, wanted.count); }
    if (c && ok) {
        unsigned char header[16];
        memcpy(header, transfer, 8);
        if (resume) { header[4] = 2; }
        put32(header + 8, (uint32_t)next->used);
        put32(header + 12, resume ? 0 : (uint32_t)changed);
        ok = send_bytes(c, header, sizeof(header)) && send_bytes(c, next->data, next->used);
        if (resume && ok) {
            unsigned char *missing = map_buffer(wanted.capacity);
            ok = missing && recv_bytes(c, missing, wanted.capacity);
            changed = 0;
            for (size_t i = 0; ok && i < wanted.capacity; ++i) {
                struct chunk *now = &wanted.slots[i];
                if (missing[i] > 1 || (missing[i] && !now->hash)) {
                    ok = false;
                    break;
                }
                now->present = !missing[i];
                changed += missing[i];
            }
            unmap_buffer(missing, wanted.capacity);
        }
        for (size_t i = 0; ok && i < wanted.capacity; ++i) {
            struct chunk *now = &wanted.slots[i];
            if (!now->hash || now->present) { continue; }
            unsigned char frame[DIGEST + 4], raw[CHUNK_BYTES], packed[CHUNK_BYTES];
            size_t bytes;
            if (!load_chunk(repo, now->hash, now->bytes, raw, packed, &bytes)) {
                ok = false;
                break;
            }
            memcpy(frame, now->hash, DIGEST);
            put32(frame + DIGEST, (uint32_t)bytes);
            ok = send_bytes(c, frame, sizeof(frame)) && send_bytes(c, packed, bytes);
        }
        unsigned char ack;
        ok = ok && recv_bytes(c, &ack, 1) && ack == 1;
        if (ok) { printf("ubackup: sent %zu new chunks\n", changed); }
    }
    unmap_buffer(base.slots, base.capacity * sizeof(*base.slots));
    unmap_buffer(wanted.slots, wanted.capacity * sizeof(*wanted.slots));
    return ok;
}
static bool receive(const char *repo, const char *path, struct connection *c)
{
    unsigned char header[16];
    struct inventory index = {0};
    struct manifest m = {0};
    bool ok = recv_bytes(c, header, sizeof(header));
    bool resume = ok && header[4] == 2;
    if (resume) { header[4] = 1; }
    ok = ok && !memcmp(header, transfer, 8);
    uint32_t bytes = ok ? get32(header + 8) : 0, count = ok ? get32(header + 12) : 0;
    if (bytes < HEADER || bytes > MANIFEST_MAX || count > bytes / DIGEST) { return false; }
    m.data = map_buffer(bytes);
    m.used = bytes;
    m.capacity = bytes;
    ok = m.data && recv_bytes(c, m.data, bytes) && manifest_check(&m) && inventory(&m, &index) && count <= index.count;
    if (resume && ok) {
        unsigned char *missing = map_buffer(index.capacity);
        ok = missing && count == 0;
        for (size_t i = 0; ok && i < index.capacity; ++i) {
            struct chunk *entry = &index.slots[i];
            unsigned char raw[CHUNK_BYTES], packed[CHUNK_BYTES];
            size_t stored;
            if (!entry->hash) { continue; }
            entry->present = load_chunk(repo, entry->hash, entry->bytes, raw, packed, &stored);
            missing[i] = !entry->present;
            count += missing[i];
        }
        ok = ok && send_bytes(c, missing, index.capacity);
        unmap_buffer(missing, index.capacity);
    }
    for (unsigned i = 0; i < count && ok; ++i) {
        unsigned char frame[DIGEST + 4], packed[CHUNK_BYTES], raw[CHUNK_BYTES];
        if (!recv_bytes(c, frame, sizeof(frame))) {
            ok = false;
            break;
        }
        struct chunk *entry = entry_for(&index, frame);
        uint32_t n = get32(frame + DIGEST);
        ok = entry->hash && !entry->present && n && n <= entry->bytes && recv_bytes(c, packed, n) &&
            keep_chunk(repo, entry->hash, entry->bytes, raw, packed, n);
        if (ok) { entry->present = true; }
    }
    ok = ok && check_or_restore(repo, &m, NULL) && publish(path, repo, m.data, m.used) && sync_repository(repo);
    unsigned char ack = ok;
    ok = send_bytes(c, &ack, 1) && ok;
    if (ok) { printf("ubackup: received %u chunks\n", count); }
    unmap_buffer(index.slots, index.capacity * sizeof(*index.slots));
    unmap_buffer(m.data, m.capacity);
    return ok;
}
static bool send_snapshot(
    const char *repo, const struct manifest *base, const struct manifest *next, const char *address, const char *port,
    const char *host, const char *root_path, bool resume)
{
    struct uos_tcp_peer peer;
    struct connection c = {0};
    if (!tls_net_peer(address, port, &peer) || !tls_net_open(&c.net, &peer)) { return false; }
    bool ok = true;
    struct tls13_channel tls;
    if (host) {
        unsigned char der[PINNED_CERT_MAX];
        struct tls13_certificate certificate = {.der = der};
        struct uos_utc_time time;
        enum tls13_auth_result auth;
        ok = tls_file(root_path, der, sizeof(der), &certificate.bytes) && !uos_utc_time(&time);
        if (ok) {
            struct tls13_roots roots = {.anchors = &certificate, .count = 1, .now = time.unix_seconds};
            struct tls13_io io = tls_net_io(&c.net);
            ok = tls13_connect(&tls, &io, host, NULL, NULL, &roots, &auth) == TLS13_CLIENT_OK;
            if (ok) { c.tls = &tls; }
        }
    }
    ok = ok && difference(repo, base, next, &c, resume);
    if (c.tls) { (void)tls13_close(c.tls); }
    tls_net_close(&c.net);
    return ok;
}
static bool receive_snapshot(const char *repo, const char *name, unsigned port, const char *identity)
{
    char path[256];
    struct tls_net_server server;
    if (!manifest_path(path, repo, name) || !repository(repo) ||
        (identity && !tls_net_identity_bundle(&server, identity))) {
        return false;
    }
    int64_t listener = uos_tcp_listen((uint16_t)port);
    if (listener < 0) { return false; }
    uos_puts("ubackup: listening\n");
    int64_t until = uos_time_ms() + 30000, fd;
    while ((fd = uos_tcp_accept((uint64_t)listener)) == UOS_EAGAIN && uos_time_ms() < until) {
        if (uos_sleep_ms(20) < 0) { break; }
    }
    (void)uos_tcp_close((uint64_t)listener);
    if (fd <= 0) { return false; }
    struct connection c = {.net = {.socket = (uint64_t)fd, .deadline = uos_time_ms() + 75000}};
    struct tls13_channel tls;
    bool ok = true;
    if (identity) {
        struct tls13_io io = tls_net_io(&c.net);
        ok = tls13_accept(&tls, &io, &server.identity) == TLS13_CLIENT_OK;
        if (ok) { c.tls = &tls; }
    }
    ok = ok && receive(repo, path, &c);
    if (c.tls) { (void)tls13_close(c.tls); }
    tls_net_close(&c.net);
    return ok;
}
int app_main(void)
{
    char action[12], repo[256], a[256], b[256];
    int64_t argc = uos_argc();
    if (argc < 4 || uos_arg(1, action, sizeof(action)) <= 0 || uos_arg(2, repo, sizeof(repo)) <= 0 ||
        uos_arg(3, a, sizeof(a)) <= 0 || (argc >= 5 && uos_arg(4, b, sizeof(b)) <= 0)) {
        uos_puts(
            "Usage: ubackup create REPO SOURCE SNAP | verify REPO SNAP | restore REPO SNAP DEST\n"
            "       ubackup retain REPO SOURCE SNAP TOKEN | diff REPO BASE SNAP\n"
            "       ubackup send|send-resume REPO BASE|- SNAP ADDRESS:PORT [HOST ROOT.DER]\n"
            "       ubackup receive REPO SNAP PORT [IDENTITY]\n");
        return 2;
    }
    struct manifest one = {0}, two = {0};
    bool ok = false;
    if ((argc == 5 && !strcmp(action, "create")) || (argc == 6 && !strcmp(action, "retain"))) {
        char path[256], token[256];
        struct uos_entry check;
        if (manifest_path(path, repo, b) && uos_stat(path, &check) < 0 &&
            (argc == 5 || uos_arg(5, token, sizeof(token)) > 0)) {
            const char *tree = argc == 6 ? token : a;
            char absolute[256], cwd[256], destination[256];
            bool have = uos_getcwd(cwd, sizeof(cwd)) >= 0 &&
                (tree[0] == '/' ? strlcpy(absolute, tree, sizeof(absolute)) < sizeof(absolute)
                                : joined(absolute, cwd, tree)) &&
                (repo[0] == '/' ? strlcpy(destination, repo, sizeof(destination)) < sizeof(destination)
                                : joined(destination, cwd, repo));
            size_t length = have ? strlen(absolute) : 0;
            if (length > 1 && absolute[length - 1] == '/') { absolute[--length] = 0; }
            bool separate = length > 1 && name_ok((const unsigned char *)absolute + 1, length - 1, true) &&
                name_ok((const unsigned char *)destination + 1, strlen(destination) - 1, true) &&
                (strncmp(absolute, destination, length) || (destination[length] && destination[length] != '/'));
            if (separate && argc == 6 && uos_snapshot(a, absolute) < 0) {
                uos_puts("ubackup: snapshot retention failed\n");
                return 1;
            }
            if (separate && repository(repo)) {
                one = (struct manifest){.data = map_buffer(MANIFEST_MAX), .used = HEADER, .capacity = MANIFEST_MAX};
                struct snapshot s = {.manifest = &one, .repo = repo};
                if (one.data && dir_walk(absolute, capture, &s) == DIR_WALK_OK) {
                    memcpy(one.data, magic, sizeof(magic));
                    put32(one.data + 8, one.count);
                    put32(one.data + 12, (uint32_t)(one.used - HEADER));
                    merkle_root(&s.tree, one.data + 16);
                    ok = publish(path, repo, one.data, one.used) && sync_repository(repo);
                }
            }
        }
    } else if ((argc == 4 && !strcmp(action, "verify")) || (argc == 5 && !strcmp(action, "restore"))) {
        ok = load_manifest(repo, a, &one) && check_or_restore(repo, &one, NULL) &&
            (argc == 4 || restore_tree(repo, &one, b));
    } else if ((argc == 5 && !strcmp(action, "diff")) ||
               ((argc == 6 || argc == 8) && (!strcmp(action, "send") || !strcmp(action, "send-resume")))) {
        ok = (!strcmp(a, "-") || load_manifest(repo, a, &one)) && load_manifest(repo, b, &two);
        if (ok && argc == 5) {
            ok = difference(repo, &one, &two, NULL, false);
        } else if (ok) {
            char endpoint[22], host[254], root[256];
            char *port = uos_arg(5, endpoint, sizeof(endpoint)) > 0 ? strchr(endpoint, ':') : NULL;
            if (port) { *port++ = 0; }
            ok = port && (argc == 6 || (uos_arg(6, host, sizeof(host)) > 0 && uos_arg(7, root, sizeof(root)) > 0)) &&
                send_snapshot(
                     repo, &one, &two, endpoint, port, argc == 8 ? host : NULL, argc == 8 ? root : NULL,
                     !strcmp(action, "send-resume"));
        }
    } else if ((argc == 5 || argc == 6) && !strcmp(action, "receive")) {
        unsigned port;
        char identity[256];
        ok = text_count(b, 65535, &port) && port && (argc == 5 || uos_arg(5, identity, sizeof(identity)) > 0) &&
            receive_snapshot(repo, a, port, argc == 6 ? identity : NULL);
    }
    unmap_buffer(one.data, one.capacity);
    unmap_buffer(two.data, two.capacity);
    uos_puts(ok ? "ubackup: complete\n" : "ubackup: operation failed\n");
    return ok ? 0 : 1;
}
