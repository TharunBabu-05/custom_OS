/* One-way directory synchronisation decisions (task 709); see sync_plan.h.
 * Each directory's source and target listings are read onto a shared
 * pool, sorted by name and merged: a name only in the source is copied
 * or made, one only in the target is deleted with --delete, and one in
 * both is compared by size, then by SHA-256. */
#include "sync_plan.h"
#include "sha256.h"

static size_t text_bytes(const char *text)
{
    size_t n = 0;
    while (text[n]) { ++n; }
    return n;
}

static int compare(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void sort(struct sp_entry *entries, unsigned count)
{
    unsigned gap = 1;
    while (gap < count / 3) { gap = gap * 3 + 1; }
    for (; gap; gap /= 3) {
        for (unsigned i = gap; i < count; ++i) {
            struct sp_entry moving = entries[i];
            unsigned j = i;
            for (; j >= gap && compare(entries[j - gap].name, moving.name) > 0; j -= gap) {
                entries[j] = entries[j - gap];
            }
            entries[j] = moving;
        }
    }
}

void sp_init(struct sp_sync *s, const struct sp_options *options, const struct sp_source *source)
{
    s->options = *options;
    s->source = *source;
    s->totals = (struct sp_totals){0};
    s->used = 0;
    s->length = 0;
    s->path[0] = 0;
}

static bool act(struct sp_sync *s, enum sp_action action, const struct sp_entry *entry)
{ return s->source.act(s->source.context, action, s->path, entry); }

static bool push(struct sp_sync *s, const char *name, size_t *saved)
{
    size_t n = text_bytes(name), at = s->length;
    *saved = at;
    if (at + (at != 0) + n >= SP_PATH_BYTES) { return false; }
    if (at) { s->path[at++] = '/'; }
    for (size_t i = 0; i <= n; ++i) { s->path[at + i] = name[i]; }
    s->length = at + n;
    return true;
}

static void pop(struct sp_sync *s, size_t saved)
{
    s->length = saved;
    s->path[saved] = 0;
}

/* Reads the directory at s->path on one side onto the pool, sorted. */
static enum sp_result load(struct sp_sync *s, enum sp_side side, unsigned *count)
{
    unsigned first = s->used;
    struct sp_entry entry;
    for (unsigned index = 0;; ++index) {
        if (index == SP_LISTED) { return SP_LIMIT; }
        int r = s->source.list(s->source.context, side, s->path, index, &entry);
        if (r < 0) { return SP_READ; }
        if (!r) { break; }
        entry.name[SP_NAME_BYTES - 1] = 0;
        const char *name = entry.name;
        if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))) { continue; }
        bool valid = name[0] && (entry.kind == SP_FILE || entry.kind == SP_DIRECTORY);
        for (; *name; ++name) { valid = valid && *name != '/'; }
        if (!valid) { return SP_READ; }
        if (s->used == SP_ENTRIES) { return SP_LIMIT; }
        s->pool[s->used++] = entry;
    }
    *count = s->used - first;
    sort(s->pool + first, *count);
    return SP_OK;
}

bool sp_digest(struct sp_sync *s, enum sp_side side, const char *path, uint64_t bytes, unsigned char digest[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    for (uint64_t at = 0; at < bytes;) {
        size_t wanted = bytes - at < SP_CHUNK ? (size_t)(bytes - at) : SP_CHUNK;
        int64_t n = s->source.read(s->source.context, side, path, at, s->chunk, wanted);
        if (n <= 0 || (uint64_t)n > wanted) { return false; }
        sha256_update(&hash, s->chunk, (size_t)n);
        at += (uint64_t)n;
    }
    sha256_final(&hash, digest);
    return true;
}

static enum sp_result sync_directory(struct sp_sync *, bool present);

/* A source entry the target lacks: copy a file, make and fill a directory. */
static enum sp_result add(struct sp_sync *s, const struct sp_entry *entry)
{
    if (entry->kind == SP_FILE) {
        if (!act(s, SP_COPY, entry)) { return SP_STOPPED; }
        ++s->totals.copied;
        s->totals.bytes += entry->bytes;
        return SP_OK;
    }
    if (!act(s, SP_MKDIR, entry)) { return SP_STOPPED; }
    ++s->totals.made;
    return sync_directory(s, false);
}

/* A target entry to remove; a directory loses its contents first. */
static enum sp_result remove_entry(struct sp_sync *s, const struct sp_entry *entry)
{
    if (entry->kind == SP_DIRECTORY) {
        unsigned first = s->used, count = 0;
        enum sp_result result = load(s, SP_TARGET, &count);
        if (result != SP_OK) { return result; }
        for (unsigned i = 0; i < count; ++i) {
            size_t saved;
            if (!push(s, s->pool[first + i].name, &saved)) { return SP_LIMIT; }
            result = remove_entry(s, &s->pool[first + i]);
            if (result != SP_OK) { return result; }
            pop(s, saved);
        }
        s->used = first;
    }
    if (!act(s, entry->kind == SP_DIRECTORY ? SP_RMDIR : SP_DELETE, entry)) { return SP_STOPPED; }
    ++s->totals.deleted;
    return SP_OK;
}

static enum sp_result reconcile(struct sp_sync *s, const struct sp_entry *source, const struct sp_entry *target)
{
    if (source->kind == SP_FILE && target->kind == SP_FILE) {
        bool same = false;
        if (source->bytes == target->bytes) {
            unsigned char a[32], b[32], differ = 0;
            if (!sp_digest(s, SP_SOURCE, s->path, source->bytes, a) ||
                !sp_digest(s, SP_TARGET, s->path, target->bytes, b)) {
                return SP_READ;
            }
            for (unsigned i = 0; i < 32; ++i) { differ |= a[i] ^ b[i]; }
            same = !differ;
        }
        if (same) {
            ++s->totals.unchanged;
            return SP_OK;
        }
        if (!act(s, SP_UPDATE, source)) { return SP_STOPPED; }
        ++s->totals.updated;
        s->totals.bytes += source->bytes;
        return SP_OK;
    }
    if (source->kind == SP_DIRECTORY && target->kind == SP_DIRECTORY) { return sync_directory(s, true); }
    if (!s->options.delete_extra) {
        if (!act(s, SP_CONFLICT, target)) { return SP_STOPPED; }
        ++s->totals.conflicts;
        return SP_OK;
    }
    enum sp_result result = remove_entry(s, target);
    return result != SP_OK ? result : add(s, source);
}

static enum sp_result sync_directory(struct sp_sync *s, bool present)
{
    unsigned first = s->used, sources = 0, targets = 0;
    enum sp_result result = load(s, SP_SOURCE, &sources);
    if (result == SP_OK && present) { result = load(s, SP_TARGET, &targets); }
    if (result != SP_OK) { return result; }
    const struct sp_entry *from = s->pool + first, *to = from + sources;
    unsigned i = 0, j = 0;
    while (i < sources || j < targets) {
        int order = i == sources ? 1 : j == targets ? -1 : compare(from[i].name, to[j].name);
        size_t saved;
        if (!push(s, order > 0 ? to[j].name : from[i].name, &saved)) { return SP_LIMIT; }
        if (order < 0) {
            result = add(s, &from[i++]);
        } else if (order > 0) {
            result = s->options.delete_extra ? remove_entry(s, &to[j]) : SP_OK;
            ++j;
        } else {
            result = reconcile(s, &from[i++], &to[j++]);
        }
        if (result != SP_OK) { return result; }
        pop(s, saved);
    }
    s->used = first;
    return SP_OK;
}

enum sp_result sp_run(struct sp_sync *s)
{
    s->used = 0;
    pop(s, 0);
    struct sp_entry root, target;
    if (s->source.stat(s->source.context, SP_SOURCE, "", &root) < 0) { return SP_READ; }
    if (root.kind != SP_DIRECTORY) { return SP_NOT_DIRECTORY; }
    if (s->source.stat(s->source.context, SP_TARGET, "", &target) < 0) { return SP_READ; }
    if (target.kind == SP_FILE) {
        if (!s->options.delete_extra) {
            ++s->totals.conflicts;
            return act(s, SP_CONFLICT, &target) ? SP_OK : SP_STOPPED;
        }
        if (!act(s, SP_DELETE, &target)) { return SP_STOPPED; }
        ++s->totals.deleted;
    }
    bool present = target.kind == SP_DIRECTORY;
    if (!present) {
        if (!act(s, SP_MKDIR, &root)) { return SP_STOPPED; }
        ++s->totals.made;
    }
    return sync_directory(s, present);
}

bool sp_normalize(const char *cwd, const char *path, char out[SP_PATH_BYTES])
{
    bool rooted = path[0] == '/' || (path[0] != '/' && cwd && cwd[0] == '/');
    size_t length = 0, base = rooted;
    unsigned up = 0; /* leading ".." segments of a relative result */
    if (rooted) { out[length++] = '/'; }
    const char *parts[2] = {path[0] == '/' || !cwd ? "" : cwd, path};
    for (unsigned p = 0; p < 2; ++p) {
        for (const char *at = parts[p]; *at;) {
            while (*at == '/') { ++at; }
            const char *start = at;
            while (*at && *at != '/') { ++at; }
            size_t n = (size_t)(at - start);
            if (!n || (n == 1 && start[0] == '.')) { continue; }
            if (n == 2 && start[0] == '.' && start[1] == '.' && length > base + up * 3) {
                while (length > base && out[length - 1] != '/') { --length; }
                if (length > base) { --length; }
                continue;
            }
            if (n == 2 && start[0] == '.' && start[1] == '.') {
                if (rooted) { continue; }
                ++up;
            }
            if (length + (length > base) + n >= SP_PATH_BYTES) { return false; }
            if (length > base) { out[length++] = '/'; }
            for (size_t i = 0; i < n; ++i) { out[length++] = start[i]; }
        }
    }
    if (!length) { out[length++] = '.'; }
    out[length] = 0;
    return true;
}

static bool inside(const char *inner, const char *outer)
{
    size_t n = text_bytes(outer);
    for (size_t i = 0; i < n; ++i) {
        if (inner[i] != outer[i]) { return false; }
    }
    return !inner[n] || inner[n] == '/' || (n && outer[n - 1] == '/');
}

bool sp_nested(const char *a, const char *b) { return inside(a, b) || inside(b, a); }
