/* Bounded single-core RAM filesystem. Metadata is static; nonempty files own
 * heap buffers. Short files can share a PMM page without sharing ownership. */
#include "ramfs.h"
#include "memory.h"
#include "heap.h"
#include <string.h>
struct node {
    bool used;
    int parent;
    char name[RAMFS_NAME_MAX + 1];
    unsigned inode;
};
struct inode {
    char *data;
    struct fs_metadata info;
    unsigned pins;
};
static struct node nodes[RAMFS_NODES];
static struct inode inodes[RAMFS_NODES];
static bool ready;
static int tmpfs_root = -1;
static unsigned create_mask, current_uid, current_gid;
/* Supplementary groups of the current identity (task 549). */
static unsigned current_groups[FS_GROUPS_MAX], current_group_count;
static uint64_t now, serial;
/* A lookup's result is tied to the namespace and permission generation and
 * to the complete caller identity. Inode metadata itself remains live. */
static struct ramfs_name_entry {
    uint64_t generation;
    int cwd, node;
    unsigned uid, gid, group_count, groups[FS_GROUPS_MAX];
    enum fs_result result;
    char path[RAMFS_PATH_MAX];
} name_entries[64];
static uint64_t name_generation = 1, name_hits, name_misses;
static bool cache_names = true;

void ramfs_name_cache_set(bool enabled)
{
    cache_names = enabled;
    ++name_generation;
}

void ramfs_name_cache_stats(uint64_t *hits, uint64_t *misses)
{
    *hits = name_hits;
    *misses = name_misses;
}
void ramfs_set_file_defaults(unsigned mask, uint64_t timestamp)
{
    create_mask = mask & 0777;
    now = timestamp;
}
void fs_identity(unsigned uid, unsigned gid)
{
    current_uid = uid;
    current_gid = gid;
    current_group_count = 0;
}
void fs_identity_groups(const unsigned *groups, unsigned count)
{
    current_group_count = count < FS_GROUPS_MAX ? count : FS_GROUPS_MAX;
    for (unsigned i = 0; i < current_group_count; ++i) { current_groups[i] = groups[i]; }
}
bool fs_group_member(unsigned gid)
{
    if (gid == current_gid) { return true; }
    for (unsigned i = 0; i < current_group_count; ++i) {
        if (current_groups[i] == gid) { return true; }
    }
    return false;
}
void fs_get_identity(unsigned *uid, unsigned *gid)
{
    *uid = current_uid;
    *gid = current_gid;
}
bool fs_mode_allows(const struct fs_metadata *info, unsigned owner_bits)
{
    unsigned shift = !current_uid || current_uid == info->uid ? 0 : fs_group_member(info->gid) ? 3 : 6;
    unsigned mask = owner_bits >> shift;
    return (info->mode & mask) == mask;
}
static struct inode *inode_for(int node) { return &inodes[nodes[node].inode]; }
static bool directory(int node) { return (inode_for(node)->info.mode & FS_MODE_TYPE) == FS_MODE_DIR; }
static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool valid_node(int n) { return n >= 0 && n < RAMFS_NODES && nodes[n].used; }
static bool name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
        c == '-';
}
static int child(int parent, const char *name)
{
    for (int i = 1; i < RAMFS_NODES; ++i) {
        if (nodes[i].used && nodes[i].parent == parent && equal(nodes[i].name, name)) { return i; }
    }
    return -1;
}
static int free_node(void)
{
    for (int i = 1; i < RAMFS_NODES; ++i) {
        if (!nodes[i].used) { return i; }
    }
    return -1;
}
static void attach_node(int n, int parent, const char *name, unsigned inode)
{
    ++name_generation;
    nodes[n] = (struct node){.used = true, .parent = parent, .inode = inode};
    size_t i = 0;
    do {
        nodes[n].name[i] = name[i];
    } while (name[i++]);
}
static bool make_node_with(int n, int parent, const char *name, unsigned type, unsigned mask, uint64_t timestamp)
{
    unsigned i = 0;
    while (i < RAMFS_NODES && (inodes[i].info.links || inodes[i].pins)) { ++i; }
    if (i == RAMFS_NODES) { return false; }
    unsigned mode = type == FS_MODE_DIR || type == FS_MODE_LINK ? 0777 : 0666;
    if (type != FS_MODE_LINK) { mode &= ~mask; }
    inodes[i] = (struct inode){
        .info = {
            .inode = ++serial,
            .created = timestamp,
            .modified = timestamp,
            .mode = type | mode,
            .links = 1,
            .uid = current_uid,
            .gid = current_gid}};
    attach_node(n, parent, name, i);
    return true;
}
static bool make_node(int n, int parent, const char *name, unsigned type)
{ return make_node_with(n, parent, name, type, create_mask, now); }
static bool drop_node(int node)
{
    struct inode *inode = inode_for(node);
    if (inode->info.links == 1 && !inode->pins) {
        if (!kfree(inode->data)) { return false; }
        *inode = (struct inode){0};
    } else {
        --inode->info.links;
    }
    nodes[node] = (struct node){0};
    ++name_generation;
    return true;
}
static enum fs_result path_length(const char *path, size_t *length)
{
    if (!path) { return FS_BAD_ARGUMENT; }
    size_t n = 0;
    while (n < RAMFS_PATH_MAX && path[n]) { ++n; }
    if (n == RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
    if (!n) { return FS_INVALID_PATH; }
    *length = n;
    return FS_OK;
}
static enum fs_result lookup_uncached(int cwd, const char *path, int *node)
{
    int current = *path == '/' ? 0 : cwd;
    const char *p = path;
    while (*p) {
        if (!directory(current)) { return FS_NOT_DIR; }
        if (!fs_mode_allows(&inode_for(current)->info, 0100)) { return FS_ACCESS; }
        while (*p == '/') { ++p; }
        if (!*p) { break; }
        char name[RAMFS_NAME_MAX + 1];
        size_t n = 0;
        while (*p && *p != '/') {
            if (!name_char(*p)) { return FS_INVALID_PATH; }
            if (n == RAMFS_NAME_MAX) { return FS_NAME_TOO_LONG; }
            name[n++] = *p++;
        }
        name[n] = '\0';
        if (equal(name, ".")) { continue; }
        if (equal(name, "..")) {
            current = nodes[current].parent;
            continue;
        }
        current = child(current, name);
        if (current < 0) { return FS_NOT_FOUND; }
    }
    *node = current;
    return FS_OK;
}

static bool same_identity(const struct ramfs_name_entry *entry)
{
    if (entry->uid != current_uid || entry->gid != current_gid || entry->group_count != current_group_count) {
        return false;
    }
    for (unsigned i = 0; i < current_group_count; ++i) {
        if (entry->groups[i] != current_groups[i]) { return false; }
    }
    return true;
}

enum fs_result ramfs_lookup(int cwd, const char *path, int *node)
{
    if (!ready) { return FS_NOT_READY; }
    if (!node || !valid_node(cwd) || !directory(cwd)) { return FS_BAD_ARGUMENT; }
    size_t length;
    enum fs_result r = path_length(path, &length);
    if (r != FS_OK) { return r; }
    if (!cache_names) {
        ++name_misses;
        return lookup_uncached(cwd, path, node);
    }
    uint32_t hash = 2166136261u ^ (uint32_t)cwd;
    for (size_t i = 0; i < length; ++i) { hash = (hash ^ (unsigned char)path[i]) * 16777619u; }
    struct ramfs_name_entry *entry = &name_entries[hash % (sizeof(name_entries) / sizeof(name_entries[0]))];
    if (entry->generation == name_generation && entry->cwd == cwd && same_identity(entry) && equal(path, entry->path)) {
        ++name_hits;
        if (entry->result == FS_OK) { *node = entry->node; }
        return entry->result;
    }
    ++name_misses;
    r = lookup_uncached(cwd, path, node);
    if (r == FS_OK || r == FS_NOT_FOUND) {
        entry->generation = name_generation;
        entry->cwd = cwd;
        entry->uid = current_uid;
        entry->gid = current_gid;
        entry->group_count = current_group_count;
        for (unsigned i = 0; i < current_group_count; ++i) { entry->groups[i] = current_groups[i]; }
        entry->result = r;
        if (r == FS_OK) { entry->node = *node; }
        for (size_t i = 0; i <= length; ++i) { entry->path[i] = path[i]; }
    }
    return r;
}
enum fs_result ramfs_node_path(int node, char *buffer, size_t capacity)
{
    if (!ready) { return FS_NOT_READY; }
    if (!buffer || !capacity || !valid_node(node)) { return FS_BAD_ARGUMENT; }
    char reverse[RAMFS_PATH_MAX];
    size_t used = 0;
    unsigned depth = 0;
    while (node) {
        if (++depth >= RAMFS_NODES || !valid_node(node)) { return FS_BAD_ARGUMENT; }
        size_t length = 0;
        while (nodes[node].name[length]) { ++length; }
        if (used + length + 1 >= sizeof(reverse)) { return FS_PATH_TOO_LONG; }
        while (length) { reverse[used++] = nodes[node].name[--length]; }
        reverse[used++] = '/';
        node = nodes[node].parent;
    }
    if (!used) { reverse[used++] = '/'; }
    if (capacity <= used) { return FS_PATH_TOO_LONG; }
    for (size_t i = 0; i < used; ++i) { buffer[i] = reverse[used - i - 1]; }
    buffer[used] = '\0';
    return FS_OK;
}
enum fs_result ramfs_pwd(int node, char *buffer, size_t capacity)
{
    if (!ready) { return FS_NOT_READY; }
    if (!valid_node(node) || !directory(node)) { return FS_BAD_ARGUMENT; }
    return ramfs_node_path(node, buffer, capacity);
}
static enum fs_result parent_path(int cwd, const char *path, bool is_directory, int *parent, char *name)
{
    size_t length;
    enum fs_result r = path_length(path, &length);
    if (r != FS_OK) { return r; }
    if (path[length - 1] == '/' && !is_directory) { return FS_NOT_DIR; }
    while (length && path[length - 1] == '/') { --length; }
    if (!length) { return FS_EXISTS; }
    size_t start = length;
    while (start && path[start - 1] != '/') { --start; }
    size_t name_length = length - start;
    if (name_length > RAMFS_NAME_MAX) { return FS_NAME_TOO_LONG; }
    for (size_t i = 0; i < name_length; ++i) {
        if (!name_char(path[start + i])) { return FS_INVALID_PATH; }
        name[i] = path[start + i];
    }
    name[name_length] = '\0';
    if (equal(name, ".") || equal(name, "..")) { return FS_INVALID_PATH; }
    if (start) {
        char prefix[RAMFS_PATH_MAX];
        for (size_t i = 0; i < start; ++i) { prefix[i] = path[i]; }
        prefix[start] = '\0';
        r = ramfs_lookup(cwd, prefix, parent);
        if (r != FS_OK) { return r; }
    } else {
        *parent = cwd;
    }
    if (!valid_node(*parent) || !directory(*parent)) { return FS_NOT_DIR; }
    if (!fs_mode_allows(&inode_for(*parent)->info, 0300)) { return FS_ACCESS; }
    char canonical[RAMFS_PATH_MAX];
    r = ramfs_pwd(*parent, canonical, sizeof(canonical));
    if (r != FS_OK) { return r; }
    size_t n = 0;
    while (canonical[n]) { ++n; }
    if (n + (*parent ? 1 : 0) + name_length >= RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
    return FS_OK;
}
enum fs_result ramfs_chdir(int cwd, const char *path, int *out)
{
    if (!out) { return FS_BAD_ARGUMENT; }
    int node;
    enum fs_result r = ramfs_lookup(cwd, path, &node);
    if (r != FS_OK) { return r; }
    if (!directory(node)) { return FS_NOT_DIR; }
    *out = node;
    return FS_OK;
}
enum fs_result ramfs_list(int cwd, const char *path, ramfs_emit emit, void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    int node;
    enum fs_result r = ramfs_lookup(cwd, path, &node);
    if (r != FS_OK) { return r; }
    if (!directory(node)) {
        emit(nodes[node].name, false, (size_t)inode_for(node)->info.bytes, context);
        return FS_OK;
    }
    if (!fs_mode_allows(&inode_for(node)->info, 0400)) { return FS_ACCESS; }
    for (int i = 1; i < RAMFS_NODES; ++i) {
        if (nodes[i].used && nodes[i].parent == node) {
            emit(nodes[i].name, directory(i), (size_t)inode_for(i)->info.bytes, context);
        }
    }
    return FS_OK;
}
enum fs_result ramfs_read(int cwd, const char *path, const char **data, size_t *length)
{
    if (!data || !length) { return FS_BAD_ARGUMENT; }
    int node;
    enum fs_result r = ramfs_lookup(cwd, path, &node);
    if (r != FS_OK) { return r; }
    if (directory(node)) { return FS_IS_DIR; }
    struct inode *inode = inode_for(node);
    if (!fs_mode_allows(&inode->info, 0400)) { return FS_ACCESS; }
    *data = inode->data ? inode->data : "";
    *length = (size_t)inode->info.bytes;
    return FS_OK;
}
struct inode *ramfs_pin_read(const char *path)
{
    int node;
    if (ramfs_lookup(0, path, &node) != FS_OK) { return NULL; }
    struct inode *inode = inode_for(node);
    if ((inode->info.mode & FS_MODE_TYPE) != FS_MODE_FILE || !fs_mode_allows(&inode->info, 0400)) { return NULL; }
    ++inode->pins;
    return inode;
}
void ramfs_unpin(struct inode *inode)
{
    if (!inode || --inode->pins || inode->info.links) { return; }
    if (kfree(inode->data)) { *inode = (struct inode){0}; }
}
bool ramfs_pin_at(const struct inode *inode, const char *path)
{
    int node;
    return inode->info.links && ramfs_lookup(0, path, &node) == FS_OK && inode == inode_for(node);
}
enum fs_result ramfs_read_pin(const struct inode *inode, uint32_t offset, void *data, size_t bytes, size_t *count)
{
    if (!fs_mode_allows(&inode->info, 0400)) { return FS_ACCESS; }
    size_t length = (size_t)inode->info.bytes;
    size_t available = offset < length ? length - offset : 0;
    if (bytes > available) { bytes = available; }
    for (size_t i = 0; i < bytes; ++i) { ((char *)data)[i] = inode->data[offset + i]; }
    *count = bytes;
    return FS_OK;
}
enum fs_result ramfs_mkdir_at(int cwd, const char *path, unsigned mask, uint64_t timestamp)
{
    if (!ready) { return FS_NOT_READY; }
    if (!valid_node(cwd) || !directory(cwd)) { return FS_BAD_ARGUMENT; }
    int parent;
    char name[RAMFS_NAME_MAX + 1];
    enum fs_result r = parent_path(cwd, path, true, &parent, name);
    if (r != FS_OK) { return r; }
    if (child(parent, name) >= 0) { return FS_EXISTS; }
    int node = free_node();
    if (node < 0) { return FS_NO_NODES; }
    return make_node_with(node, parent, name, FS_MODE_DIR, mask, timestamp) ? FS_OK : FS_NO_NODES;
}
enum fs_result ramfs_mkdir(int cwd, const char *path) { return ramfs_mkdir_at(cwd, path, create_mask, now); }
/* The open file's cursor lock serializes write aliases. A write lease
 * excludes other descriptions, and the round pins the namespace. */
bool ramfs_slice_patch(
    const char *path, uint32_t size, uint32_t offset, const void *data, size_t length, uint64_t timestamp)
{
    int node;
    if (ramfs_lookup(0, path, &node) != FS_OK) { return false; }
    struct inode *inode = inode_for(node);
    if ((inode->info.mode & FS_MODE_TYPE) != FS_MODE_FILE || !fs_mode_allows(&inode->info, 0200) ||
        inode->info.bytes != size || offset > size || length > size - offset) {
        return false;
    }
    if (length) {
        const char *bytes = data;
        for (size_t i = 0; i < length; ++i) { inode->data[offset + i] = bytes[i]; }
        inode->info.modified = timestamp;
    }
    return true;
}

static bool in_tmpfs(int node)
{
    if (tmpfs_root < 0) { return false; }
    for (; node; node = nodes[node].parent) {
        if (node == tmpfs_root) { return true; }
    }
    return false;
}

enum fs_result ramfs_enable_tmpfs(void) { return ramfs_chdir(0, "/tmp", &tmpfs_root); }

enum fs_result ramfs_patch(const char *path, uint32_t size, uint32_t offset, const void *data, size_t length)
{
    if (offset > size || length > size - offset || (length && !data)) { return FS_BAD_ARGUMENT; }
    int node;
    enum fs_result r = ramfs_lookup(0, path, &node);
    if (r != FS_OK) { return r; }
    if (!in_tmpfs(node)) { return FS_UNSUPPORTED; }
    if (size > TMPFS_FILE_MAX) { return FS_FILE_TOO_LARGE; }
    struct inode *inode = inode_for(node);
    if (directory(node)) { return FS_IS_DIR; }
    if ((inode->info.mode & FS_MODE_TYPE) != FS_MODE_FILE || !fs_mode_allows(&inode->info, 0200)) { return FS_ACCESS; }
    char *old = inode->data;
    char *destination = size ? old : NULL;
    size_t capacity = old ? heap_usable_size(old) : 0;
    if (size > capacity) {
        destination = kvmalloc(size);
        if (!destination) { return FS_NO_MEMORY; }
        capacity = heap_usable_size(destination);
        if (old) { memcpy(destination, old, (size_t)inode->info.bytes); }
    }
    if (destination) {
        if (length) { memmove(destination + offset, data, length); }
        if (offset > inode->info.bytes) {
            memset(destination + inode->info.bytes, 0, offset - (size_t)inode->info.bytes);
        }
        size_t end = offset + length;
        if (end < inode->info.bytes) { end = (size_t)inode->info.bytes; }
        if (end < size) { memset(destination + end, 0, size - end); }
        memset(destination + size, 0, capacity - size);
    }
    if (old != destination && !kfree(old)) {
        (void)kfree(destination);
        return FS_BAD_ARGUMENT;
    }
    inode->data = destination;
    inode->info.bytes = size;
    inode->info.modified = now;
    return FS_OK;
}

enum fs_result
ramfs_write_at(int cwd, const char *path, const char *data, size_t length, unsigned mask, uint64_t timestamp)
{
    if (!ready) { return FS_NOT_READY; }
    if ((!data && length) || !valid_node(cwd) || !directory(cwd)) { return FS_BAD_ARGUMENT; }
    if (length > TMPFS_FILE_MAX) { return FS_FILE_TOO_LARGE; }
    int node;
    enum fs_result r = ramfs_lookup(cwd, path, &node);
    int parent = 0;
    char name[RAMFS_NAME_MAX + 1] = {0};
    bool create = false;
    if (r == FS_NOT_FOUND) {
        r = parent_path(cwd, path, false, &parent, name);
        if (r != FS_OK) { return r; }
        node = free_node();
        if (node < 0) { return FS_NO_NODES; }
        create = true;
    } else if (r != FS_OK) {
        return r;
    } else if (directory(node)) {
        return FS_IS_DIR;
    }
    if (length > RAMFS_FILE_MAX && !in_tmpfs(create ? parent : node)) { return FS_FILE_TOO_LARGE; }
    struct inode *inode = create ? NULL : inode_for(node);
    if (inode && ((inode->info.mode & FS_MODE_TYPE) != FS_MODE_FILE || !fs_mode_allows(&inode->info, 0200))) {
        return FS_ACCESS;
    }
    char *old = inode ? inode->data : NULL, *destination = NULL;
    size_t capacity = old ? heap_usable_size(old) : 0;
    if (old && !capacity) { return FS_BAD_ARGUMENT; }
    if (length) {
        destination = length <= capacity ? old : length > RAMFS_FILE_MAX ? kvmalloc(length) : kmalloc(length);
        if (!destination) { return FS_NO_MEMORY; }
        /* Copy before releasing old storage: callers may be overwriting a
         * file with a slice of its own current contents. Allocation failure
         * leaves the previous data, node table and length unchanged. */
        for (size_t i = 0; i < length; ++i) { destination[i] = data[i]; }
        size_t allocated = heap_usable_size(destination);
        for (size_t i = length; i < allocated; ++i) { destination[i] = 0; }
    }
    if (old && old != destination && !kfree(old)) { return FS_BAD_ARGUMENT; }
    if (create) {
        if (!make_node_with(node, parent, name, FS_MODE_FILE, mask, timestamp)) {
            (void)kfree(destination);
            return FS_NO_NODES;
        }
        inode = inode_for(node);
    }
    inode->data = destination;
    inode->info.bytes = length;
    inode->info.modified = timestamp;
    return FS_OK;
}
enum fs_result ramfs_write(int cwd, const char *path, const char *data, size_t length)
{ return ramfs_write_at(cwd, path, data, length, create_mask, now); }
enum fs_result ramfs_touch(int cwd, const char *path)
{
    int node;
    enum fs_result r = ramfs_lookup(cwd, path, &node);
    if (r == FS_OK) {
        if (directory(node)) { return FS_IS_DIR; }
        if (!fs_mode_allows(&inode_for(node)->info, 0200)) { return FS_ACCESS; }
        inode_for(node)->info.modified = now;
        return FS_OK;
    }
    if (r != FS_NOT_FOUND) { return r; }
    return ramfs_write(cwd, path, NULL, 0);
}
static bool sticky_allows(int parent, int target)
{
    return !current_uid || !(inode_for(parent)->info.mode & FS_MODE_STICKY) ||
        current_uid == inode_for(parent)->info.uid || current_uid == inode_for(target)->info.uid;
}
enum fs_result ramfs_remove(int cwd, const char *path, bool is_directory)
{
    int node;
    enum fs_result r = ramfs_lookup(cwd, path, &node);
    if (r != FS_OK) { return r; }
    if (!node || node == cwd) { return FS_BUSY; }
    if (!fs_mode_allows(&inode_for(nodes[node].parent)->info, 0300) || !sticky_allows(nodes[node].parent, node)) {
        return FS_ACCESS;
    }
    if (is_directory != directory(node)) { return is_directory ? FS_NOT_DIR : FS_IS_DIR; }
    if (is_directory) {
        for (int i = 1; i < RAMFS_NODES; ++i) {
            if (nodes[i].used && nodes[i].parent == node) { return FS_NOT_EMPTY; }
        }
    }
    return drop_node(node) ? FS_OK : FS_BAD_ARGUMENT;
}
struct ramfs_stats ramfs_get_stats(void)
{
    struct ramfs_stats s = {.ready = ready};
    for (int i = 0; i < RAMFS_NODES; ++i) {
        if (!nodes[i].used) { continue; }
        if (directory(i)) {
            ++s.directories;
        } else {
            ++s.files;
        }
    }
    for (int i = 0; i < RAMFS_NODES; ++i) {
        if (!inodes[i].info.links && !inodes[i].pins) { continue; }
        if (inodes[i].data) {
            ++s.buffers;
            size_t capacity = heap_usable_size(inodes[i].data);
            s.capacity_bytes += capacity;
            bool first = true;
            uintptr_t base = (uintptr_t)inodes[i].data & ~(uintptr_t)(PAGE_SIZE - 1);
            for (int j = 0; j < i; ++j) {
                if (inodes[j].data && ((uintptr_t)inodes[j].data & ~(uintptr_t)(PAGE_SIZE - 1)) == base) {
                    first = false;
                    break;
                }
            }
            if (first) { s.pages += capacity > PAGE_SIZE ? (unsigned)((capacity + PAGE_SIZE - 1) / PAGE_SIZE) : 1; }
        }
        s.bytes += (size_t)inodes[i].info.bytes;
    }
    return s;
}
static enum fs_result move_file(int cwd, const char *source, const char *target, bool replace)
{
    int node;
    enum fs_result r = ramfs_lookup(cwd, source, &node);
    if (r != FS_OK) { return r; }
    if (directory(node)) { return FS_IS_DIR; }
    if (!fs_mode_allows(&inode_for(nodes[node].parent)->info, 0300) || !sticky_allows(nodes[node].parent, node)) {
        return FS_ACCESS;
    }
    int parent;
    char name[RAMFS_NAME_MAX + 1];
    r = parent_path(cwd, target, false, &parent, name);
    if (r != FS_OK) { return r; }
    int existing = child(parent, name);
    if (existing == node) { return FS_OK; }
    if (existing >= 0) {
        if (!replace) { return FS_EXISTS; }
        if (directory(existing)) { return FS_IS_DIR; }
        if (!sticky_allows(parent, existing)) { return FS_ACCESS; }
        if (nodes[existing].inode == nodes[node].inode) { return FS_OK; }
        /* No namespace mutation until releasing the old buffer succeeds.
         * VFS has checked both path leases; kernel work is serialized. */
        if (!drop_node(existing)) { return FS_BAD_ARGUMENT; }
    }
    /* Reuse the source node and buffer, even when the node table is full. */
    ++name_generation;
    nodes[node].parent = parent;
    size_t n = 0;
    do {
        nodes[node].name[n] = name[n];
    } while (name[n++]);
    return FS_OK;
}
enum fs_result ramfs_rename_file(int cwd, const char *source, const char *target)
{ return move_file(cwd, source, target, false); }
enum fs_result ramfs_publish_file(int cwd, const char *source, const char *target)
{ return move_file(cwd, source, target, true); }
enum fs_result ramfs_metadata(const char *path, struct fs_metadata *info)
{
    int node;
    enum fs_result r = ramfs_lookup(0, path, &node);
    if (r == FS_OK) { *info = inode_for(node)->info; }
    return r;
}
enum fs_result ramfs_chmod(const char *path, unsigned mode)
{
    if (mode & ~0777u) { return FS_BAD_ARGUMENT; }
    int node;
    enum fs_result r = ramfs_lookup(0, path, &node);
    if (r == FS_OK) {
        struct fs_metadata *info = &inode_for(node)->info;
        if (current_uid && current_uid != info->uid) { return FS_ACCESS; }
        info->mode = (info->mode & (FS_MODE_TYPE | FS_MODE_STICKY)) | mode;
        ++name_generation;
    }
    return r;
}
enum fs_result ramfs_chown(const char *path, unsigned uid, unsigned gid)
{
    if (current_uid) { return FS_ACCESS; }
    int node;
    enum fs_result r = ramfs_lookup(0, path, &node);
    if (r == FS_OK) {
        struct fs_metadata *info = &inode_for(node)->info;
        info->uid = uid;
        info->gid = gid;
        ++name_generation;
    }
    return r;
}
enum fs_result ramfs_link(const char *source, const char *target)
{
    int node;
    enum fs_result r = ramfs_lookup(0, source, &node);
    if (r != FS_OK) { return r; }
    if (directory(node)) { return FS_IS_DIR; }
    if (current_uid && current_uid != inode_for(node)->info.uid) { return FS_ACCESS; }
    int parent;
    char name[RAMFS_NAME_MAX + 1];
    r = parent_path(0, target, false, &parent, name);
    if (r != FS_OK) { return r; }
    if (child(parent, name) >= 0) { return FS_EXISTS; }
    int slot = free_node();
    if (slot < 0) { return FS_NO_NODES; }
    attach_node(slot, parent, name, nodes[node].inode);
    ++inode_for(node)->info.links;
    return FS_OK;
}
enum fs_result ramfs_symlink(const char *target, const char *path)
{
    size_t length;
    enum fs_result r = path_length(target, &length);
    if (r != FS_OK) { return r; }
    int parent;
    char name[RAMFS_NAME_MAX + 1];
    r = parent_path(0, path, false, &parent, name);
    if (r != FS_OK) { return r; }
    if (child(parent, name) >= 0) { return FS_EXISTS; }
    int slot = free_node();
    if (slot < 0) { return FS_NO_NODES; }
    char *data = kmalloc(length);
    if (!data) { return FS_NO_MEMORY; }
    for (size_t i = 0; i < length; ++i) { data[i] = target[i]; }
    if (!make_node(slot, parent, name, FS_MODE_LINK)) {
        (void)kfree(data);
        return FS_NO_NODES;
    }
    struct inode *inode = inode_for(slot);
    inode->data = data;
    inode->info.bytes = length;
    return FS_OK;
}
enum fs_result ramfs_readlink(const char *path, char *buffer, size_t capacity, size_t *count)
{
    int node;
    enum fs_result r = ramfs_lookup(0, path, &node);
    if (r != FS_OK) { return r; }
    const struct inode *inode = inode_for(node);
    if ((inode->info.mode & FS_MODE_TYPE) != FS_MODE_LINK) { return FS_BAD_ARGUMENT; }
    size_t n = capacity < inode->info.bytes ? capacity : (size_t)inode->info.bytes;
    for (size_t i = 0; i < n; ++i) { buffer[i] = inode->data[i]; }
    *count = n;
    return FS_OK;
}
static enum fs_result reset(void)
{
    tmpfs_root = -1;
    ++name_generation;
    ready = false;
    bool good = true;
    for (int i = 0; i < RAMFS_NODES; ++i) {
        if (inodes[i].data) {
            if (!kfree(inodes[i].data)) {
                good = false;
            } else {
                inodes[i].data = NULL;
            }
        }
    }
    if (!good) { return FS_BAD_ARGUMENT; }
    for (int i = 0; i < RAMFS_NODES; ++i) {
        nodes[i] = (struct node){0};
        inodes[i] = (struct inode){0};
    }
    return FS_OK;
}
enum fs_result ramfs_init(const char *board)
{
    enum fs_result r = reset();
    if (r != FS_OK) { return r; }
    if (!board) { return FS_BAD_ARGUMENT; }
    if (!heap_get_stats().ready || heap_get_stats().poisoned) { return FS_NOT_READY; }
    create_mask = 022;
    make_node(0, 0, "", FS_MODE_DIR);
    ready = true;
    const char *directories[] = {"/etc",  "/home", "/home/user", "/tmp",     "/boot", "/dev",
                                 "/proc", "/sys",  "/var",       "/var/log", "/mnt",  "/data"};
    for (unsigned i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
        r = ramfs_mkdir(0, directories[i]);
        if (r != FS_OK) { goto failed; }
    }
    int tmp_node;
    r = ramfs_lookup(0, "/tmp", &tmp_node);
    if (r != FS_OK) { goto failed; }
    inode_for(tmp_node)->info.mode = FS_MODE_DIR | FS_MODE_STICKY | 0777;
    ++name_generation;
    static const char readme[] =
        "Welcome to OurOS. This root filesystem lives in RAM.\n"
        "Commands: pwd, ls, cd, cat, mkdir, touch, write, rm, rmdir, fsinfo.\n"
        "Try these commands on separate lines:\nmkdir /tmp/demo\nwrite /tmp/demo/note.txt hello\n"
        "RAM files disappear after reset. storageinit mounts read-only FAT32 at /boot.\n"
        "Pi USB2 pendrive reads work; RAM file contents use the kernel heap.\n";
    r = ramfs_write(0, "/README.txt", readme, sizeof(readme) - 1);
    if (r != FS_OK) { goto failed; }
    r = ramfs_write(0, "/etc/hostname", "ouros\n", 6);
    if (r != FS_OK) { goto failed; }
    char board_text[64];
    size_t n = 0;
    while (board[n] && n < sizeof(board_text) - 2) {
        board_text[n] = board[n];
        ++n;
    }
    if (board[n]) {
        r = FS_BAD_ARGUMENT;
        goto failed;
    }
    board_text[n++] = '\n';
    r = ramfs_write(0, "/etc/board", board_text, n);
    if (r != FS_OK) { goto failed; }
    create_mask = 0;
    return FS_OK;
failed:
    (void)reset();
    return r;
}
const char *ramfs_error(enum fs_result result)
{
    static const char *const messages[] = {
        "ok",
        "path not found",
        "not a directory",
        "is a directory",
        "already exists",
        "invalid path",
        "name too long",
        "path too long",
        "node table full",
        "out of kernel heap memory",
        "file too large for this operation",
        "directory not empty",
        "root or current directory is busy",
        "filesystem not mounted or unavailable",
        "invalid argument",
        "read-only filesystem",
        "storage I/O error",
        "corrupt filesystem",
        "unsupported filesystem format",
        "invalid or foreign file handle",
        "file access mode denied",
        "file handle table exhausted",
        "cross-filesystem rename is unsupported",
        "no file space available",
        "operation would block",
        "terminal unavailable",
        "too many symbolic links"};
    if ((unsigned)result >= sizeof(messages) / sizeof(messages[0])) { return "unknown filesystem error"; }
    return messages[result];
}
