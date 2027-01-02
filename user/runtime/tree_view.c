/* The Unix tree layout (task 708); see tree_view.h. The lines are those of
 * tree 2.x: "|-- ", "`-- " and "|   " outside a UTF-8 locale, and box
 * drawing, with two no-break spaces in the vertical line, for utf8. */
#include "tree_view.h"

enum { LINE_VERTICAL, LINE_BRANCH, LINE_CORNER };
static const char *const ascii_lines[] = {"|   ", "|-- ", "`-- "};
static const char *const utf8_lines[] = {
    "\342\224\202\302\240\302\240 ", "\342\224\234\342\224\200\342\224\200 ", "\342\224\224\342\224\200\342\224\200 "};

static size_t text_bytes(const char *text)
{
    size_t n = 0;
    while (text[n]) { ++n; }
    return n;
}

static bool put(struct tv_tree *t, const char *text)
{ return t->source.write(t->source.context, text, text_bytes(text)); }

static int compare(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

void tv_init(struct tv_tree *t, const struct tv_options *options, const struct tv_source *source)
{
    t->options = *options;
    t->source = *source;
    t->counts = (struct tv_counts){0};
    t->used = 0;
    t->length = 0;
    t->path[0] = 0;
}

/* Shell sort by name: names in one directory are distinct. */
static void sort(struct tv_entry *entries, unsigned count)
{
    unsigned gap = 1;
    while (gap < count / 3) { gap = gap * 3 + 1; }
    for (; gap; gap /= 3) {
        for (unsigned i = gap; i < count; ++i) {
            struct tv_entry moving = entries[i];
            unsigned j = i;
            for (; j >= gap && compare(entries[j - gap].name, moving.name) > 0; j -= gap) {
                entries[j] = entries[j - gap];
            }
            entries[j] = moving;
        }
    }
}

static bool valid_name(const char *name)
{
    if (!name[0] || (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])))) { return false; }
    for (; *name; ++name) {
        if (*name == '/') { return false; }
    }
    return true;
}

/* Lists the directory at t->path onto the pool, filtered and sorted:
 * 1 when read, 0 when it cannot be read (the pool is left as it was). */
static int load(struct tv_tree *t, unsigned *count, enum tv_result *result)
{
    unsigned first = t->used;
    struct tv_entry entry;
    for (unsigned index = 0;; ++index) {
        if (index == TV_LISTED) {
            *result = TV_LIMIT;
            return 0;
        }
        int r = t->source.list(t->source.context, t->path, index, &entry);
        if (r < 0) {
            t->used = first;
            return 0;
        }
        if (!r) { break; }
        entry.name[TV_NAME_BYTES - 1] = 0;
        if (!valid_name(entry.name) || (!t->options.all && entry.name[0] == '.') ||
            (t->options.directories && !entry.directory)) {
            continue;
        }
        if (t->used == TV_ENTRIES) {
            *result = TV_LIMIT;
            return 0;
        }
        t->pool[t->used++] = entry;
    }
    *count = t->used - first;
    sort(t->pool + first, *count);
    return 1;
}

static bool append(struct tv_tree *t, const char *name)
{
    size_t n = text_bytes(name), at = t->length;
    bool separate = at && t->path[at - 1] != '/';
    if (at + separate + n >= TV_PATH_BYTES) { return false; }
    if (separate) { t->path[at++] = '/'; }
    for (size_t i = 0; i <= n; ++i) { t->path[at + i] = name[i]; }
    t->length = at + n;
    return true;
}

static bool size_field(struct tv_tree *t, uint64_t bytes)
{
    char field[32];
    unsigned at = sizeof(field);
    field[--at] = 0;
    field[--at] = ' ';
    field[--at] = ' ';
    field[--at] = ']';
    unsigned digits = 0;
    do {
        field[--at] = (char)('0' + bytes % 10);
        bytes /= 10;
        ++digits;
    } while (bytes);
    for (; digits < 11; ++digits) { field[--at] = ' '; }
    field[--at] = '[';
    return put(t, field + at);
}

/* One line: the prefix for the levels above, the branch, the size, the
 * name and an error mark. Level 0 is a root and has no prefix. */
static bool
line(struct tv_tree *t, unsigned level, bool last, const struct tv_entry *entry, const char *name, bool failed)
{
    const char *const *lines = t->options.utf8 ? utf8_lines : ascii_lines;
    for (unsigned i = 1; i < level; ++i) {
        if (!put(t, t->more[i] ? lines[LINE_VERTICAL] : "    ")) { return false; }
    }
    if (level && !put(t, lines[last ? LINE_CORNER : LINE_BRANCH])) { return false; }
    if (entry && t->options.sizes && !size_field(t, entry->bytes)) { return false; }
    return put(t, name) && (!failed || put(t, "  [error opening dir]")) && put(t, "\n");
}

static enum tv_result children(struct tv_tree *t, unsigned first, unsigned count, unsigned level)
{
    for (unsigned i = 0; i < count; ++i) {
        const struct tv_entry *entry = &t->pool[first + i];
        bool last = i + 1 == count;
        size_t saved = t->length;
        if (!append(t, entry->name)) { return TV_LIMIT; }
        bool descend = entry->directory && (!t->options.depth || level < t->options.depth);
        ++*(entry->directory ? &t->counts.directories : &t->counts.files);
        unsigned below = t->used, listed = 0;
        enum tv_result result = TV_OK;
        bool readable = descend && load(t, &listed, &result);
        if (result != TV_OK) { return result; }
        if (descend && !readable) { ++t->counts.errors; }
        if (!line(t, level, last, entry, entry->name, descend && !readable)) { return TV_WRITE; }
        if (listed) {
            if (level + 1 >= TV_DEPTH) { return TV_LIMIT; }
            t->more[level] = !last;
            result = children(t, below, listed, level + 1);
            if (result != TV_OK) { return result; }
        }
        t->used = below;
        t->length = saved;
        t->path[saved] = 0;
    }
    return TV_OK;
}

enum tv_result tv_print(struct tv_tree *t, const char *root)
{
    t->used = 0;
    t->length = 0;
    t->path[0] = 0;
    if (!append(t, root)) { return TV_LIMIT; }
    struct tv_entry entry;
    if (t->source.stat(t->source.context, t->path, &entry) < 0) {
        ++t->counts.errors;
        return line(t, 0, true, NULL, root, true) ? TV_OK : TV_WRITE;
    }
    if (!entry.directory) {
        ++t->counts.files;
        return line(t, 0, true, &entry, root, false) ? TV_OK : TV_WRITE;
    }
    unsigned listed = 0;
    enum tv_result result = TV_OK;
    bool readable = load(t, &listed, &result);
    if (result != TV_OK) { return result; }
    if (!readable) { ++t->counts.errors; }
    if (!line(t, 0, true, &entry, root, !readable)) { return TV_WRITE; }
    return children(t, 0, listed, 1);
}

static bool count_text(struct tv_tree *t, unsigned long value, const char *one, const char *many)
{
    char digits[24];
    unsigned at = sizeof(digits);
    digits[--at] = 0;
    unsigned long v = value;
    do {
        digits[--at] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    return put(t, digits + at) && put(t, value == 1 ? one : many);
}

bool tv_report(struct tv_tree *t)
{
    if (!put(t, "\n") || !count_text(t, t->counts.directories, " directory", " directories")) { return false; }
    if (!t->options.directories && (!put(t, ", ") || !count_text(t, t->counts.files, " file", " files"))) {
        return false;
    }
    return put(t, "\n");
}
