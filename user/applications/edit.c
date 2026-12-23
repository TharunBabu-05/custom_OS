#include "text_io.h"
#include "utf8.h"
#include "libc.h"
#include "gui_client.h"
#include "sha256.h"
#include <string.h>

enum { EDIT_BYTES = 512, COMMAND_BYTES = 128 };
struct document {
    unsigned char text[EDIT_BYTES];
    size_t used;
};
struct editor {
    struct document doc, saved, previous;
    bool has_previous, undone;
};

static bool load(const char *path, struct document *doc)
{
    struct uos_file_info info;
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    uint64_t handle = (uint64_t)fd;
    bool good = !uos_fstat(handle, &info) && info.bytes <= sizeof(doc->text) &&
        uos_read(handle, doc->text, (size_t)info.bytes) == (int64_t)info.bytes;
    if (uos_close(handle) || !good) { return false; }
    doc->used = (size_t)info.bytes;
    return utf8_text(doc->text, doc->used);
}

static size_t line_end(const struct document *doc, size_t first)
{
    while (first < doc->used && doc->text[first] != '\n') { ++first; }
    return first;
}

static bool dirty(const struct editor *edit)
{ return text_compare(edit->doc.text, edit->doc.used, edit->saved.text, edit->saved.used) != 0; }

static bool contains(const unsigned char *line, size_t length, const char *query, size_t bytes)
{
    if (bytes > length) { return false; }
    for (size_t i = 0; i <= length - bytes; ++i) {
        if (!text_compare(line + i, bytes, (const unsigned char *)query, bytes)) { return true; }
    }
    return false;
}

static bool list(const struct document *doc, const char *query)
{
    unsigned index = 0, matches = 0;
    size_t bytes = uos_length(query);
    for (size_t first = 0; first < doc->used;) {
        size_t end = line_end(doc, first);
        ++index;
        if (!bytes || contains(doc->text + first, end - first, query, bytes)) {
            ++matches;
            if (!text_unsigned(index) || uos_puts("  ") != 2 || !text_write(doc->text + first, end - first) ||
                uos_puts("\n") != 1) {
                return false;
            }
        }
        first = end + 1;
    }
    if (bytes && !matches) { uos_puts("No matching lines.\n"); }
    return true;
}

static void splice(struct editor *edit, size_t first, size_t last, const char *text, size_t bytes, bool newline)
{
    struct document *doc = &edit->doc;
    size_t from = last, to = first + bytes + newline, tail = doc->used - last;
    if (to + tail > sizeof(doc->text)) {
        uos_puts("edit: 512-byte limit\n");
        return;
    }
    edit->previous = *doc;
    edit->has_previous = true;
    edit->undone = false;
    if (to > from) {
        for (size_t i = tail; i > 0; --i) { doc->text[to + i - 1] = doc->text[from + i - 1]; }
    } else {
        for (size_t i = 0; i < tail; ++i) { doc->text[to + i] = doc->text[from + i]; }
    }
    for (size_t i = 0; i < bytes; ++i) { doc->text[first + i] = text[i]; }
    if (newline) { doc->text[to - 1] = '\n'; }
    doc->used = to + tail;
}

static void append(struct editor *edit, const char *text)
{
    size_t start = edit->doc.used, bytes = uos_length(text);
    if (start && edit->doc.text[start - 1] != '\n') {
        char separated[COMMAND_BYTES];
        separated[0] = '\n';
        for (size_t i = 0; i < bytes; ++i) { separated[i + 1] = text[i]; }
        splice(edit, start, start, separated, bytes + 1, true);
    } else {
        splice(edit, start, start, text, bytes, true);
    }
}

static char *split(char *text)
{
    while (*text && *text != ' ') { ++text; }
    if (*text) { *text++ = 0; }
    return text;
}

static void change_line(struct editor *edit, char *number, char operation)
{
    char *text = split(number);
    unsigned wanted;
    if (!text_count(number, EDIT_BYTES, &wanted) || !wanted || (operation == 'd' && *text)) {
        uos_puts("edit: expected a line number\n");
        return;
    }
    struct document *doc = &edit->doc;
    size_t first = 0;
    for (unsigned i = 1; i < wanted && first < doc->used; ++i) { first = line_end(doc, first) + 1; }
    if (first >= doc->used) {
        uos_puts("edit: line does not exist\n");
        return;
    }
    if (operation == 'i') {
        splice(edit, first, first, text, uos_length(text), true);
        return;
    }
    size_t end = line_end(doc, first);
    bool newline = end < doc->used;
    splice(edit, first, end + newline, text, operation == 'd' ? 0 : uos_length(text), operation != 'd' && newline);
}

static void history(struct editor *edit, bool redo)
{
    if (!edit->has_previous || redo != edit->undone) {
        uos_puts(redo ? "Nothing to redo.\n" : "Nothing to undo.\n");
        return;
    }
    struct document current = edit->doc;
    edit->doc = edit->previous;
    edit->previous = current;
    edit->undone = !redo;
}

enum { SCREEN_COLS = 80, SCREEN_ROWS = 24, DOC_PAGE = 4096 };
struct screen_change {
    struct screen_change *next;
    size_t at, removed, added, before, after;
    uint64_t previous, revision;
    unsigned char bytes[];
};
struct history_page {
    struct history_page *next;
    size_t size, used;
    unsigned char data[];
};
struct screen_doc {
    struct screen_doc *next;
    struct screen_change *undo, *redo;
    struct history_page *history;
    uint64_t revision, saved, sequence;
    char path[256];
    char syntax;
    unsigned char *text;
    size_t used, limit, cursor, top, column;
    size_t capacity;
    unsigned width, height;
    const char *status;
    char checkpoint[256];
    unsigned char base_hash[32];
    uint64_t checkpoint_revision;
    uint64_t checkpoint_error_revision;
    int64_t checkpoint_after;
    bool missing_source, keep_checkpoint;
};

struct recovery_header {
    unsigned char magic[8], origin[32], content[32];
    uint64_t bytes;
};

static void sha256_digest(const void *bytes, size_t size, unsigned char digest[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, bytes, size);
    sha256_final(&hash, digest);
}

static bool recovery_name(struct screen_doc *doc)
{
    unsigned char hash[32];
    char identity[512], cwd[256];
    const char *path = doc->path;
    if (*path != '/') {
        if (uos_getcwd(cwd, sizeof(cwd)) < 0) { return false; }
        int n = snprintf(identity, sizeof(identity), "%s%s%s", cwd, !strcmp(cwd, "/") ? "" : "/", path);
        if (n < 0 || (size_t)n >= sizeof(identity)) { return false; }
        path = identity;
    }
    sha256_digest(path, strlen(path), hash);
    char hex[25];
    for (unsigned i = 0; i < 12; ++i) {
        hex[i * 2] = "0123456789abcdef"[hash[i] >> 4];
        hex[i * 2 + 1] = "0123456789abcdef"[hash[i] & 15];
    }
    hex[24] = 0;
    const char *end = strrchr(path, '/');
    unsigned prefix = (unsigned)(end - path) + 1;
    if (prefix + sizeof(".edit-") + sizeof(hex) - 1 > sizeof(doc->checkpoint)) { return false; }
    memcpy(doc->checkpoint, path, prefix);
    snprintf(doc->checkpoint + prefix, sizeof(doc->checkpoint) - prefix, ".edit-%s", hex);
    return true;
}

static void recovery_drop(struct screen_doc *doc)
{
    if (*doc->checkpoint) { (void)uos_remove(doc->checkpoint, 0); }
    doc->keep_checkpoint = false;
}

static void recovery_checkpoint(struct screen_doc *doc, bool force)
{
    int64_t now = uos_time_ms();
    if (doc->keep_checkpoint || !*doc->checkpoint || doc->saved == doc->revision ||
        doc->checkpoint_revision == doc->revision || (!force && now < doc->checkpoint_after)) {
        return;
    }
    doc->checkpoint_after = now + 1000;
    size_t bytes = sizeof(struct recovery_header) + doc->used;
    if (bytes > doc->limit) {
        doc->status = "Recovery size limit";
        return;
    }
    int64_t map = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (map <= 0) {
        doc->status = "Recovery memory unavailable";
        return;
    }
    struct recovery_header *header = (void *)(uintptr_t)map;
    memcpy(header->magic, "UOEDIT1", 8);
    memcpy(header->origin, doc->base_hash, 32);
    sha256_digest(doc->text, doc->used, header->content);
    header->bytes = doc->used;
    memcpy(header + 1, doc->text, doc->used);
    if (uos_replace(doc->checkpoint, header, bytes) == (int64_t)bytes) {
        doc->checkpoint_revision = doc->revision;
    } else {
        doc->status = "Recovery checkpoint failed";
        if (doc->checkpoint_error_revision != doc->revision) {
            doc->checkpoint_error_revision = doc->revision;
            uos_puts("edit: recovery checkpoint write failed\n");
        }
    }
    (void)uos_munmap(header, bytes);
}

static void recovery_saved(struct screen_doc *doc)
{
    doc->saved = doc->revision;
    doc->missing_source = false;
    sha256_digest(doc->text, doc->used, doc->base_hash);
    recovery_drop(doc);
}

static bool screen_reserve(struct screen_doc *doc, size_t used)
{
    if (used > doc->limit) { return false; }
    if (doc->text && used <= doc->capacity) { return true; }
    size_t capacity = doc->capacity ? doc->capacity : DOC_PAGE;
    while (capacity < used) { capacity *= 2; }
    int64_t address = uos_mmap(NULL, capacity, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (address <= 0) { return false; }
    unsigned char *text = (void *)(uintptr_t)address;
    if (doc->text) {
        memcpy(text, doc->text, doc->used);
        if (uos_munmap(doc->text, doc->capacity)) {
            (void)uos_munmap(text, capacity);
            return false;
        }
    }
    doc->text = text;
    doc->capacity = capacity;
    return true;
}

static bool screen_load(struct screen_doc *doc, const char *path)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    struct uos_file_info info;
    bool ok = !uos_fstat((uint64_t)fd, &info) && screen_reserve(doc, info.bytes);
    if (ok) {
        doc->used = (size_t)info.bytes;
        for (size_t at = 0; ok && at < doc->used;) {
            size_t chunk = doc->used - at < TEXT_IO_BYTES ? doc->used - at : TEXT_IO_BYTES;
            ok = uos_read((uint64_t)fd, doc->text + at, chunk) == (int64_t)chunk;
            at += chunk;
        }
    }
    if (uos_close((uint64_t)fd) || !ok) { return false; }
    return utf8_text(doc->text, doc->used);
}

static bool recovery_read(struct screen_doc *doc, bool restore, bool *conflict)
{
    if (!*doc->checkpoint) { return false; }
    int64_t fd = uos_open(doc->checkpoint, UOS_READ);
    if (fd < 0) { return false; }
    struct recovery_header head;
    struct uos_file_info info;
    bool ok = !uos_fstat(fd, &info) && uos_read(fd, &head, sizeof(head)) == sizeof(head) &&
        !memcmp(head.magic, "UOEDIT1", 8) && head.bytes <= doc->limit && info.bytes == sizeof(head) + head.bytes;
    size_t size = ok ? (size_t)head.bytes : 0;
    int64_t mapping =
        ok ? uos_mmap(NULL, size ? size : 1, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0) : -1;
    ok = ok && mapping > 0;
    unsigned char *buffer = (void *)(uintptr_t)mapping;
    for (size_t at = 0; ok && at < size;) {
        size_t count = size - at > 512 ? 512 : size - at;
        ok = uos_read(fd, buffer + at, count) == (int64_t)count;
        at += count;
    }
    (void)uos_close(fd);
    if (ok) {
        unsigned char digest[32];
        sha256_digest(buffer, size, digest);
        ok = !memcmp(digest, head.content, sizeof(digest)) && utf8_text(buffer, size);
    }
    if (ok) {
        *conflict = doc->missing_source || memcmp(doc->base_hash, head.origin, 32);
        if (restore) {
            ok = screen_reserve(doc, size);
            if (ok) {
                memcpy(doc->text, buffer, size);
                doc->used = size;
                doc->revision = ++doc->sequence;
            }
        }
    }
    if (mapping > 0) { (void)uos_munmap(buffer, size ? size : 1); }
    return ok;
}

/* Publish recovered text under a new name without replacing either document. */
static bool recovery_copy(const struct screen_doc *doc, const char *target)
{
    char temporary[256];
    const char *slash = strrchr(target, '/');
    int prefix = slash ? (int)(slash - target) + 1 : 0;
    int length =
        snprintf(temporary, sizeof(temporary), "%.*s.recover-%llu", prefix, target, (unsigned long long)uos_getpid());
    if (length <= 0 || (size_t)length >= sizeof(temporary)) { return false; }
    int64_t handle = uos_open(temporary, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (handle < 0) { return false; }
    bool ok = !uos_close(handle) && uos_replace(temporary, doc->text, doc->used) == (int64_t)doc->used && !uos_sync() &&
        !uos_rename(temporary, target);
    if (!ok) { (void)uos_remove(temporary, 0); }
    return ok;
}

static size_t screen_line_start(const struct screen_doc *doc, size_t at)
{
    while (at && doc->text[at - 1] != '\n') { --at; }
    return at;
}

static size_t screen_line_end(const struct screen_doc *doc, size_t at)
{
    while (at < doc->used && doc->text[at] != '\n') { ++at; }
    return at;
}
static bool screen_keyword(char syntax, const unsigned char *word, size_t length)
{
    static const char *const c_words[] = {"break",  "case",     "char",   "const",    "continue", "default", "do",
                                          "else",   "enum",     "extern", "for",      "if",       "int",     "long",
                                          "return", "short",    "sizeof", "static",   "struct",   "switch",  "typedef",
                                          "union",  "unsigned", "void",   "volatile", "while"};
    static const char *const asm_words[] = {"add", "adr", "adrp", "and", "b",   "bl",  "br",   "cbnz",
                                            "cbz", "cmp", "eor",  "ldp", "ldr", "mov", "movk", "movz",
                                            "orr", "ret", "sp",   "stp", "str", "sub", "svc"};
    if (syntax == 's' &&
        (word[0] == '.' || ((word[0] == 'x' || word[0] == 'w' || word[0] == 'v') && length > 1 && isdigit(word[1])))) {
        return true;
    }
    const char *const *words = syntax == 'c' ? c_words : asm_words;
    size_t count = syntax == 'c' ? sizeof(c_words) / sizeof(*c_words) : sizeof(asm_words) / sizeof(*asm_words);
    for (size_t i = 0; i < count; ++i) {
        if (strlen(words[i]) == length && !memcmp(words[i], word, length)) { return true; }
    }
    return false;
}

static bool screen_word(unsigned char c) { return isalnum(c) || c == '_' || c == '.'; }

static bool screen_row(const struct screen_doc *doc, size_t start, bool *block_comment, bool output)
{
    size_t end = screen_line_end(doc, start), shown = 0, used = 0, keyword_end = 0, comment_end = 0;
    char line[SCREEN_COLS * 6 + 16];
    unsigned previous = 0;
    unsigned char quote = 0;
    bool comment = false, escaped = false;
    size_t column = 0;
    for (size_t at = start, next_at; at < end; at = next_at, ++column) {
        next_at = utf8_next(doc->text, end, at);
        unsigned char c = doc->text[at];
        unsigned char next = at + 1 < end ? doc->text[at + 1] : 0;
        if (*block_comment) {
            if (c == '*' && next == '/' && at >= comment_end) {
                *block_comment = false;
                comment_end = at + 2;
            }
        } else if (doc->syntax && !quote && !comment && at >= comment_end) {
            comment = (doc->syntax == 'c' && c == '#') || (doc->syntax == 's' && c == ';') || (c == '/' && next == '/');
            if (doc->syntax == 'c' && c == '/' && next == '*') {
                *block_comment = true;
                comment_end = at + 2;
            }
            if (at >= keyword_end && screen_word(c) && (at == start || !screen_word(doc->text[at - 1]))) {
                size_t last = at + 1;
                while (last < end && screen_word(doc->text[last])) { ++last; }
                if (screen_keyword(doc->syntax, doc->text + at, last - at)) { keyword_end = last; }
            }
        }
        bool commented = comment || *block_comment || at < comment_end;
        unsigned color = !doc->syntax        ? 0
            : commented                      ? 2
            : quote || c == '"' || c == '\'' ? 3
            : at < keyword_end               ? 5
            : isdigit(c)                     ? 6
                                             : 0;
        if (!commented) {
            if (!quote && (c == '"' || c == '\'')) {
                quote = c;
            } else if (quote && !escaped && c == quote) {
                quote = 0;
            }
            escaped = quote && !escaped && c == '\\';
        }
        if (!output || column < doc->column || shown == doc->width) { continue; }
        if (color != previous) {
            const char *ansi = color == 2 ? "\033[32m"
                : color == 3              ? "\033[33m"
                : color == 5              ? "\033[35m"
                : color == 6              ? "\033[36m"
                                          : "\033[0m";
            while (*ansi) { line[used++] = *ansi++; }
            previous = color;
        }
        size_t bytes = next_at - at;
        if (c == '\r') { continue; }
        if (bytes > sizeof(line) - used - 8) { break; }
        if (c == '\t') {
            line[used++] = ' ';
        } else {
            memcpy(line + used, doc->text + at, bytes);
            used += bytes;
        }
        ++shown;
    }
    return !output || (text_write(line, used) && uos_puts("\033[0m\033[K\r\n") == 9);
}

static bool screen_draw(struct screen_doc *doc)
{
    size_t row_start = screen_line_start(doc, doc->cursor), column = utf8_columns(doc->text, row_start, doc->cursor);
    if (doc->top > row_start) { doc->top = row_start; }
    unsigned row = 1;
    for (size_t at = doc->top; at < row_start; ++row) { at = screen_line_end(doc, at) + 1; }
    while (row > doc->height) {
        doc->top = screen_line_end(doc, doc->top) + 1;
        --row;
    }
    if (column < doc->column) { doc->column = column; }
    if (column - doc->column >= doc->width) { doc->column = column - doc->width + 1; }
    size_t next = doc->top;
    if (uos_puts("\033[H") != 3) { return false; }
    bool block_comment = false;
    if (doc->syntax == 'c') {
        for (size_t at = 0; at < next; at = screen_line_end(doc, at) + 1) {
            (void)screen_row(doc, at, &block_comment, false);
        }
    }
    for (unsigned i = 0; i < doc->height; ++i) {
        size_t end = screen_line_end(doc, next);
        if (!screen_row(doc, next, &block_comment, true)) { return false; }
        next = end + (end < doc->used);
    }
    const char *status = doc->status  ? doc->status
        : doc->revision != doc->saved ? "* ^S Save ^F Find ^R Replace ^Q Quit ^X Discard"
                                      : "  ^S Save ^F Find ^R Replace ^Q Quit ^X Discard";
    size_t n = uos_length(status);
    if (!text_write(status, n < doc->width ? n : doc->width)) { return false; }
    if (!doc->status && n + 1 < doc->width) {
        size_t room = doc->width - n - 1, length = strlen(doc->path);
        if (uos_puts(" ") != 1 ||
            !text_write(doc->path + (length > room ? length - room : 0), length < room ? length : room)) {
            return false;
        }
    }
    return uos_puts("\033[K") == 3 && uos_puts("\033[") == 2 && text_unsigned(row) && uos_puts(";") == 1 &&
        text_unsigned((unsigned)(column - doc->column) + 1) && uos_puts("H") == 1;
}

static void screen_vertical(struct screen_doc *doc, bool up, unsigned rows)
{
    size_t first = screen_line_start(doc, doc->cursor), column = utf8_columns(doc->text, first, doc->cursor);
    size_t target = first;
    while (rows--) {
        if (up && !target) { break; }
        size_t end = screen_line_end(doc, target);
        if (!up && end == doc->used) { break; }
        target = up ? screen_line_start(doc, target - 1) : end + 1;
    }
    size_t end = screen_line_end(doc, target);
    if (end < doc->used && end > target && doc->text[end - 1] == '\r') { --end; }
    doc->cursor = utf8_column(doc->text, target, end, column);
}
static struct screen_change *screen_allocate_change(struct screen_doc *doc, size_t bytes)
{
    const size_t align = _Alignof(struct screen_change);
    struct history_page *page = doc->history;
    size_t at = page ? (page->used + align - 1) & ~(align - 1) : 0;
    if (!page || bytes > page->size - sizeof(*page) - at) {
        size_t size = page ? 4 * DOC_PAGE : DOC_PAGE;
        while (size < sizeof(*page) + bytes) { size *= 2; }
        int64_t address = uos_mmap(NULL, size, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
        if (address <= 0) { return NULL; }
        struct history_page *fresh = (void *)(uintptr_t)address;
        *fresh = (struct history_page){.next = page, .size = size};
        doc->history = page = fresh;
        at = 0;
    }
    page->used = at + bytes;
    return (void *)(page->data + at);
}

static void screen_apply(struct screen_doc *doc, size_t at, size_t removed, const unsigned char *text, size_t added)
{
    memmove(doc->text + at + added, doc->text + at + removed, doc->used - at - removed);
    if (added) { memcpy(doc->text + at, text, added); }
    doc->used = doc->used - removed + added;
}

static bool screen_splice(struct screen_doc *doc, size_t at, size_t removed, const void *text, size_t added)
{
    if (!screen_reserve(doc, doc->used - removed + added)) { return false; }
    struct screen_change *entry = screen_allocate_change(doc, sizeof(*entry) + removed + added);
    if (!entry) { return false; }
    *entry = (struct screen_change){
        .next = doc->undo,
        .at = at,
        .removed = removed,
        .added = added,
        .before = doc->cursor,
        .after = at + added,
        .previous = doc->revision,
        .revision = ++doc->sequence};
    if (removed) { memcpy(entry->bytes, doc->text + at, removed); }
    if (added) { memcpy(entry->bytes + removed, text, added); }
    screen_apply(doc, at, removed, entry->bytes + removed, added);
    doc->cursor = entry->after;
    doc->revision = entry->revision;
    doc->undo = entry;
    doc->redo = NULL;
    return true;
}

static void screen_history(struct screen_doc *doc, bool redo)
{
    struct screen_change **from = redo ? &doc->redo : &doc->undo;
    struct screen_change **to = redo ? &doc->undo : &doc->redo;
    struct screen_change *entry = *from;
    if (!entry) {
        doc->status = redo ? "Nothing to redo" : "Nothing to undo";
        return;
    }
    if (redo) {
        screen_apply(doc, entry->at, entry->removed, entry->bytes + entry->removed, entry->added);
        doc->cursor = entry->after;
        doc->revision = entry->revision;
    } else {
        screen_apply(doc, entry->at, entry->added, entry->bytes, entry->removed);
        doc->cursor = entry->before;
        doc->revision = entry->previous;
    }
    *from = entry->next;
    entry->next = *to;
    *to = entry;
}

static bool screen_match(struct screen_doc *doc, size_t anchor, const char *query, size_t length)
{
    if (!length || length > doc->used) { return false; }
    size_t first = doc->used;
    for (size_t at = 0; at < doc->used; at = utf8_next(doc->text, doc->used, at)) {
        if (length <= doc->used - at && !memcmp(doc->text + at, query, length)) {
            size_t boundary = at;
            while (boundary < at + length) { boundary = utf8_next(doc->text, doc->used, boundary); }
            if (boundary != at + length) { continue; }
            if (at >= anchor) {
                doc->cursor = at;
                return true;
            }
            if (first == doc->used) { first = at; }
        }
    }
    if (first == doc->used) { return false; }
    doc->cursor = first;
    return true;
}

static bool screen_prompt(struct screen_doc *doc, const char *label, char answer[80], bool search)
{
    size_t used = 0, anchor = doc->cursor, origin = anchor;
    bool match = false;
    for (;;) {
        if (search && !screen_draw(doc)) { break; }
        if (uos_puts("\033[") < 0 || !text_unsigned(doc->height + 1) || uos_puts(";1H\033[K") < 0 ||
            uos_puts(label) < 0 || !text_write(answer, used) ||
            (search && used && !match && used + uos_length(label) + 11 <= doc->width && uos_puts(" [no match]") < 0)) {
            break;
        }
        int64_t key = uos_readkey(UOS_KEY_TIMEOUT_MAX_MS);
        if (key == UOS_ETIMEDOUT) { continue; }
        if (key < 0 || key == 3 || key == 24) { break; }
        if (key == '\n') {
            answer[used] = 0;
            if (!search || match) { return true; }
            if (used) { doc->status = "No match"; }
            break;
        }
        if (search && key == 6 && match) {
            anchor = utf8_next(doc->text, doc->used, doc->cursor);
        } else if ((key == 8 || key == 127) && used) {
            --used;
            anchor = origin;
        } else if (key >= 32 && key < 127 && used < 79 && used + uos_length(label) < doc->width) {
            answer[used++] = (char)key;
            anchor = origin;
        } else {
            continue;
        }
        if (search) {
            match = screen_match(doc, anchor, answer, used);
            if (!match) { doc->cursor = origin; }
        }
    }
    if (search) { doc->cursor = origin; }
    return false;
}

static void screen_search(struct screen_doc *doc, bool replace)
{
    char query[80], replacement[80];
    if (!screen_prompt(doc, replace ? "Replace: " : "Find: ", query, true)) { return; }
    if (!replace) {
        doc->status = "Match";
        return;
    }
    if (!screen_prompt(doc, "With: ", replacement, false)) { return; }
    doc->status = screen_splice(doc, doc->cursor, uos_length(query), replacement, uos_length(replacement))
        ? "Replaced"
        : "File or memory limit reached";
}

static void screen_key(struct screen_doc *doc, int64_t key)
{
    size_t pos = doc->cursor;
    if (key == UOS_KEY_LEFT && pos) {
        doc->cursor = utf8_previous(doc->text, pos);
    } else if (key == UOS_KEY_RIGHT && pos < doc->used) {
        doc->cursor = utf8_next(doc->text, doc->used, pos);
    } else if (key == UOS_KEY_HOME) {
        doc->cursor = screen_line_start(doc, pos);
    } else if (key == UOS_KEY_END) {
        doc->cursor = screen_line_end(doc, pos);
        if (doc->cursor && doc->text[doc->cursor - 1] == '\r') { --doc->cursor; }
    } else if (key == UOS_KEY_UP || key == UOS_KEY_DOWN || key == UOS_KEY_PAGE_UP || key == UOS_KEY_PAGE_DOWN) {
        screen_vertical(doc, key == UOS_KEY_UP || key == UOS_KEY_PAGE_UP, key >= UOS_KEY_PAGE_UP ? doc->height : 1);
    } else if (key == UOS_KEY_DELETE || key == 8 || key == 127) {
        if (key == UOS_KEY_DELETE ? pos == doc->used : pos == 0) { return; }
        if (key != UOS_KEY_DELETE) { pos = utf8_previous(doc->text, pos); }
        if (!screen_splice(doc, pos, utf8_next(doc->text, doc->used, pos) - pos, NULL, 0)) {
            doc->status = "Undo memory exhausted";
        }
    } else if (key == '\n' || key == '\t' || (key >= ' ' && key <= '~')) {
        unsigned char byte = (unsigned char)key;
        if (!screen_splice(doc, pos, 0, &byte, 1)) { doc->status = "File or memory limit reached"; }
    }
}

static void screen_release(struct screen_doc *doc)
{
    if (doc->text) { (void)uos_munmap(doc->text, doc->capacity); }
    while (doc->history) {
        struct history_page *page = doc->history;
        doc->history = page->next;
        (void)uos_munmap(page, page->size);
    }
    free(doc);
}

static void screen_close_all(struct screen_doc *doc)
{
    while (doc) {
        struct screen_doc *next = doc->next;
        screen_release(doc);
        doc = next;
    }
}

static struct screen_doc *screen_open(const char *path, unsigned width, unsigned height)
{
    struct uos_fs_info volume;
    struct uos_file_metadata info;
    int64_t file = uos_vfs_control(UOS_VFS_STAT, path, (uintptr_t)&info, 0);
    bool new_file = file == UOS_ENOENT;
    char parent[256];
    if (strnlen(path, sizeof(parent)) == sizeof(parent)) { return NULL; }
    size_t slash = 0;
    for (size_t i = 0; path[i]; ++i) {
        if (path[i] == '/') { slash = i + 1; }
    }
    if (slash) {
        memcpy(parent, path, slash);
        parent[slash] = 0;
    } else {
        memcpy(parent, ".", 2);
    }
    if (file && !new_file) { return NULL; }
    if (!path[slash] || uos_statfs(new_file ? parent : path, &volume) || !volume.max_write_bytes ||
        (volume.flags & UOS_FS_READONLY)) {
        return NULL;
    }
    struct screen_doc *doc = malloc(sizeof(*doc));
    if (!doc) { return NULL; }
    *doc = (struct screen_doc){.width = width, .height = height, .limit = (size_t)volume.max_write_bytes};
    const char *ext = strrchr(path, '.');
    if (ext && (strcmp(ext, ".asm") == 0 || strcmp(ext, ".ASM") == 0)) {
        doc->syntax = 's';
    } else if (ext && ext[1] && !ext[2]) {
        int ch = tolower((unsigned char)ext[1]);
        if (ch == 'c' || ch == 'h') {
            doc->syntax = 'c';
        } else if (ch == 's') {
            doc->syntax = 's';
        }
    }
    (void)strlcpy(doc->path, path, sizeof(doc->path));
    if (!(new_file ? screen_reserve(doc, 0) : screen_load(doc, path))) {
        screen_release(doc);
        return NULL;
    }
    doc->missing_source = new_file;
    sha256_digest(doc->text, doc->used, doc->base_hash);
    (void)recovery_name(doc);
    return doc;
}

static void terminal_recovery(struct screen_doc *doc)
{
    bool conflict = false;
    if (!recovery_read(doc, false, &conflict)) { return; }
    doc->status = conflict ? "Source changed/missing. R recover, K keep, D discard"
                           : "Recovery available. R recover, K keep, D discard";
    if (!screen_draw(doc)) { return; }
    for (;;) {
        int64_t key = uos_readkey(1000);
        if (key == 'r' || key == 'R') {
            doc->status = recovery_read(doc, true, &conflict) ? "Recovered unsaved document" : "Recovery read failed";
            return;
        }
        if (key == 'd' || key == 'D') {
            recovery_drop(doc);
            doc->status = "Checkpoint discarded";
            return;
        }
        if (key != 'k' && key != 'K' && key != 27 && key >= 0) { continue; }
        if (key == UOS_ETIMEDOUT) { continue; }
        doc->keep_checkpoint = true;
        doc->status = "Checkpoint kept";
        return;
    }
}

static bool screen_unsaved(const struct screen_doc *doc)
{
    for (; doc; doc = doc->next) {
        if (doc->saved != doc->revision) { return true; }
    }
    return false;
}

static struct screen_doc *screen_previous(struct screen_doc *first, struct screen_doc *active)
{
    struct screen_doc *doc = first;
    while (doc->next && doc->next != active) { doc = doc->next; }
    return doc;
}

static int screen_edit(unsigned first_arg, unsigned argc, const struct uos_terminal_info *terminal)
{
    if (terminal->columns < 8 || terminal->rows < 3) { return 1; }
    unsigned width = (terminal->columns < SCREEN_COLS ? terminal->columns : SCREEN_COLS) - 1;
    unsigned height = (terminal->rows < SCREEN_ROWS ? terminal->rows : SCREEN_ROWS) - 1;
    char path[256];
    struct screen_doc *first = NULL, **tail = &first;
    for (unsigned i = first_arg; i < argc; ++i) {
        if (uos_arg(i, path, sizeof(path)) <= 0 || !(*tail = screen_open(path, width, height))) {
            uos_puts("edit: cannot open writable UTF-8 text\n");
            screen_close_all(first);
            return 1;
        }
        tail = &(*tail)->next;
    }
    struct screen_doc *doc = first;
    int result = 1;
    int64_t mode = uos_terminal_mode();
    if (mode < 0) { goto done; }
    for (unsigned i = 0; uos_terminal_set_mode(0); ++i) {
        if (i == 20 || uos_sleep_ms(10)) { goto done; }
    }
    uos_puts("\033[2J");
    terminal_recovery(doc);
    while (screen_draw(doc)) {
        int64_t key;
        do {
            key = uos_readkey(1000);
            for (struct screen_doc *tab = first; tab; tab = tab->next) { recovery_checkpoint(tab, false); }
        } while (key == UOS_ETIMEDOUT);
        doc->status = NULL;
        if (key < 0) { break; }
        if (key == 24 || key == 3 || (key == 17 && !screen_unsaved(first))) {
            if (key == 24) {
                for (struct screen_doc *tab = first; tab; tab = tab->next) { recovery_drop(tab); }
            }
            result = key == 3 ? 130 : 0;
            break;
        }
        if (key == 17) {
            doc->status = "Unsaved changes  ^S Save  ^X Discard";
        } else if (key == 19) {
            if (uos_replace(doc->path, doc->text, doc->used) == (int64_t)doc->used) {
                recovery_saved(doc);
                doc->status = "Saved";
            } else {
                doc->status = "Save failed";
            }
        } else if (key == 6 || key == 18) {
            screen_search(doc, key == 18);
        } else if (key == 26 || key == 25) {
            screen_history(doc, key == 25);
        } else if (key == 14 || key == 16) {
            doc = key == 14 ? (doc->next ? doc->next : first) : screen_previous(first, doc);
            doc->status = doc->path;
        } else if (key == 15) {
            char name[80];
            if (!screen_prompt(doc, "Open: ", name, false) || !*name) { continue; }
            struct screen_doc *tab = first;
            while (tab && strcmp(tab->path, name)) { tab = tab->next; }
            if (!tab) {
                tab = screen_open(name, width, height);
                if (!tab) {
                    doc->status = "Cannot open file";
                    continue;
                }
                *tail = tab;
                tail = &tab->next;
                terminal_recovery(tab);
            }
            doc = tab;
            doc->status = doc->path;
        } else if (key == 23) {
            if (doc->saved != doc->revision) {
                doc->status = "Save this tab before closing";
                continue;
            }
            if (doc == first && !doc->next) {
                result = 0;
                break;
            }
            struct screen_doc **link = &first;
            while (*link != doc) { link = &(*link)->next; }
            *link = doc->next;
            if (!*link) { tail = link; }
            screen_release(doc);
            doc = *link ? *link : first;
        } else {
            screen_key(doc, key);
        }
        recovery_checkpoint(doc, false);
    }
    uos_puts("\033[2J\033[H");
    if (uos_terminal_set_mode((unsigned)mode)) { result = 1; }
done:
    screen_close_all(first);
    return result;
}

static bool gui_editor_draw(struct gui_client *gui, struct screen_doc *doc, bool complete)
{
    uint16_t before[GUI_PIXELS];
    if (!complete) { memcpy(before, gui->pixels, GUI_BYTES); }
    memset(gui->pixels, 0, GUI_BYTES);
    size_t line = screen_line_start(doc, doc->cursor);
    size_t columns = utf8_columns(doc->text, line, doc->cursor);
    size_t horizontal = columns > 7 ? columns - 7 : 0;
    for (unsigned row = 0; row < 3 && line <= doc->used; ++row) {
        size_t end = screen_line_end(doc, line);
        size_t from = utf8_column(doc->text, line, end, horizontal);
        size_t to = utf8_column(doc->text, from, end, 8);
        gui_text_span(gui->pixels, 0, row * 8, doc->text + from, to - from, 0xffff);
        if (!row) {
            unsigned cursor = (unsigned)(columns - horizontal) * 8;
            for (unsigned i = 0; i < 8; ++i) { gui->pixels[7 * GUI_WIDTH + cursor + i] = 0xffe0; }
        }
        line = end + 1;
    }
    gui_text_scaled(gui->pixels, 1, 24, doc->status ? doc->status : "^O ^S ^A ^Q", 0x9dff, 8);
    unsigned first = 0, last = GUI_HEIGHT;
    if (!complete) {
        while (first < last && !memcmp(before + first * GUI_WIDTH, gui->pixels + first * GUI_WIDTH, GUI_WIDTH * 2)) {
            ++first;
        }
        while (last > first &&
               !memcmp(before + (last - 1) * GUI_WIDTH, gui->pixels + (last - 1) * GUI_WIDTH, GUI_WIDTH * 2)) {
            --last;
        }
    }
    return first == last || gui_present(gui, (struct ui_rect){0, (int)first, GUI_WIDTH, (int)(last - first)});
}

static void graphical_recovery(struct gui_client *gui, struct screen_doc *doc)
{
    bool conflict = false;
    if (!recovery_read(doc, false, &conflict)) { return; }
    memset(gui->pixels, 0, GUI_BYTES);
    gui_text_scaled(gui->pixels, 0, 0, conflict ? "File changed" : "Recovery found", 0xffe0, 8);
    gui_text_scaled(gui->pixels, 0, 8, conflict ? "R Save copy" : "R Recover", 0xffff, 8);
    gui_text_scaled(gui->pixels, 0, 16, "K Keep", 0xffff, 8);
    gui_text_scaled(gui->pixels, 0, 24, "D Discard", 0xffff, 8);
    if (!gui_present(gui, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT})) { return; }
    struct canvas_input event;
    for (;;) {
        if (!gui_next(gui, &event, 250) || event.kind != CANVAS_KEY) { continue; }
        if (event.key == 'r') {
            if (!conflict) {
                (void)recovery_read(doc, true, &conflict);
                break;
            }
            char target[256] = "";
            if (gui_file_dialog(gui, true, target)) {
                struct screen_doc *copy = screen_open(doc->path, 8, 3);
                bool saved = copy && recovery_read(copy, true, &conflict) && recovery_copy(copy, target);
                if (copy) { screen_release(copy); }
                doc->status = saved ? "Copy recovered" : "Copy failed";
            }
            doc->keep_checkpoint = true;
            break;
        }
        if (event.key == 'd') {
            recovery_drop(doc);
            break;
        }
        if (event.key == 'k' || event.key == 27 || event.key == CANVAS_CLOSE) {
            doc->keep_checkpoint = true;
            break;
        }
    }
}

static int graphical_edit(char path[256])
{
    struct gui_client gui;
    if (!gui_open(&gui, "Editor")) { return 1; }
    if (!*path && !gui_file_dialog(&gui, false, path)) {
        gui_close(&gui);
        return 0;
    }
    struct screen_doc *doc = screen_open(path, 8, 3);
    if (!doc) {
        gui_close(&gui);
        return 1;
    }
    graphical_recovery(&gui, doc);
    bool ok = true, complete = true;
    while ((ok = gui_editor_draw(&gui, doc, complete))) {
        complete = false;
        struct canvas_input event;
        while (!gui_next(&gui, &event, 250)) { recovery_checkpoint(doc, false); }
        if (event.kind != CANVAS_KEY) { continue; }
        doc->status = NULL;
        if (event.key == 17 || event.key == CANVAS_CLOSE) {
            recovery_checkpoint(doc, true);
            break;
        }
        if (event.key == 15) {
            if (doc->saved != doc->revision) {
                doc->status = "Save first";
                continue;
            }
            complete = true;
            if (!gui_file_dialog(&gui, false, path)) { continue; }
            struct screen_doc *next = screen_open(path, 8, 3);
            if (next) {
                screen_release(doc);
                doc = next;
                graphical_recovery(&gui, doc);
            } else {
                doc->status = "Open failed";
            }
        } else if (event.key == 19 || event.key == 1) {
            (void)strlcpy(path, doc->path, 256);
            complete = event.key == 1;
            if (event.key == 1 && !gui_file_dialog(&gui, true, path)) { continue; }
            if (uos_replace(path, doc->text, doc->used) == (int64_t)doc->used) {
                recovery_saved(doc);
                (void)strlcpy(doc->path, path, sizeof(doc->path));
                doc->checkpoint[0] = 0;
                (void)recovery_name(doc);
                doc->status = "Saved";
            } else {
                doc->status = "Save failed";
            }
        } else if (event.key == CANVAS_PASTE || event.key == 22) {
            char text[GUI_CLIPBOARD_BYTES];
            if (gui_clipboard(&gui, text, false) && *text && utf8_text(text, strlen(text))) {
                if (!screen_splice(doc, doc->cursor, 0, text, strlen(text))) {
                    doc->status = "File or memory limit reached";
                }
            } else {
                doc->status = "No text to paste";
            }
        } else if (event.key == 26 || event.key == 25) {
            screen_history(doc, event.key == 25);
        } else {
            screen_key(doc, event.key == '\r' ? '\n' : event.key);
        }
        recovery_checkpoint(doc, false);
    }
    screen_release(doc);
    gui_close(&gui);
    return ok ? 0 : 1;
}

int app_main(void)
{
    char path[256], line[COMMAND_BYTES], option[8] = {0};
    struct uos_terminal_info terminal;
    int64_t argc = uos_argc();
    unsigned first = 1;
    bool screen = true;
    char recovery_option[16];
    if (argc == 4 && uos_arg(1, recovery_option, sizeof(recovery_option)) > 0 &&
        !strcmp(recovery_option, "--recover")) {
        char target[256];
        if (uos_arg(2, path, sizeof(path)) <= 0 || uos_arg(3, target, sizeof(target)) <= 0) { return 2; }
        struct screen_doc *doc = screen_open(path, 8, 3);
        bool conflict = false;
        bool ok = doc && recovery_read(doc, true, &conflict) && recovery_copy(doc, target);
        if (doc) { screen_release(doc); }
        uos_puts(ok ? "edit: recovered a separate copy\n" : "edit: recovery copy failed\n");
        return ok ? 0 : 1;
    }
    if (argc >= 2 && uos_arg(1, option, sizeof(option)) > 0) {
        if (text_equal(option, "--gui") && argc <= 3) {
            path[0] = 0;
            if (argc == 3 && uos_arg(2, path, sizeof(path)) <= 0) { return 2; }
            return graphical_edit(path);
        }
        if (text_equal(option, "-l")) {
            screen = false;
            first = 2;
        } else if (text_equal(option, "-v")) {
            first = 2;
        }
    }
    if (argc <= first || (!screen && argc != 3)) {
        uos_puts("Usage: edit [-v] PATH [PATH ...] | edit -l PATH\n");
        return 2;
    }
    if (uos_terminal_info(&terminal) || (terminal.flags & UOS_TERMINAL_OUTPUT_FILE)) {
        uos_puts("edit: requires an interactive terminal\n");
        return 1;
    }
    if (screen) { return screen_edit(first, (unsigned)argc, &terminal); }
    if (uos_arg(first, path, sizeof(path)) <= 0) { return 2; }
    struct uos_fs_info volume;
    struct editor edit = {0};
    if (uos_statfs(path, &volume) || (volume.flags & UOS_FS_READONLY) || !load(path, &edit.doc)) {
        uos_puts("edit: need an existing writable UTF-8 text file up to 512 bytes\n");
        return 1;
    }
    edit.saved = edit.doc;
    uos_puts(
        "edit: list | find TEXT | add TEXT | insert LINE TEXT | set LINE TEXT | del LINE\n"
        "      undo | redo | status | save | quit | discard\n");
    for (;;) {
        uos_puts("edit> ");
        int64_t result = uos_readline(line, sizeof(line));
        if (result == UOS_EOF) {
            if (!dirty(&edit)) { return 0; }
            uos_puts("edit: unsaved edits discarded\n");
            return 1;
        }
        if (result == UOS_EINTR) { return 1; }
        if (result < 0) {
            uos_puts("edit: input rejected\n");
            continue;
        }
        if (!result) { continue; }
        char *arg = split(line);
        if (text_equal(line, "add")) {
            append(&edit, arg);
        } else if (text_equal(line, "set") || text_equal(line, "del") || text_equal(line, "insert")) {
            change_line(&edit, arg, line[0]);
        } else if (text_equal(line, "find")) {
            if (!*arg) {
                uos_puts("Usage: find TEXT\n");
            } else if (!list(&edit.doc, arg)) {
                return 1;
            }
        } else if (*arg) {
            uos_puts("edit: unexpected arguments\n");
        } else if (text_equal(line, "list")) {
            if (!list(&edit.doc, "")) { return 1; }
        } else if (text_equal(line, "undo") || text_equal(line, "redo")) {
            history(&edit, line[0] == 'r');
        } else if (text_equal(line, "status")) {
            uos_puts(dirty(&edit) ? "Unsaved changes.\n" : "No unsaved changes.\n");
        } else if (text_equal(line, "discard")) {
            return 0;
        } else if (text_equal(line, "quit")) {
            if (!dirty(&edit)) { return 0; }
            uos_puts("edit: save or discard unsaved changes\n");
        } else if (text_equal(line, "save")) {
            if (dirty(&edit) && uos_replace(path, edit.doc.text, edit.doc.used) != (int64_t)edit.doc.used) {
                uos_puts("edit: save failed, changes kept in memory\n");
                continue;
            }
            edit.saved = edit.doc;
            uos_puts("Saved.\n");
        } else {
            uos_puts("edit: unknown command\n");
        }
    }
}
