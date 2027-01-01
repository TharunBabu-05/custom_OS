#include "json.h"
#include "json_patch.h"
#include "text_io.h"
#include "libc.h"

struct step {
    const char *key;
    unsigned count, index;
    bool array;
};
static struct json_parser parser;
static struct {
    struct step path[JSON_DEPTH];
    unsigned count, selected;
    unsigned index[JSON_DEPTH];
    bool keyed[JSON_DEPTH], matched[JSON_DEPTH + 1], printing, found;
} query;

static bool event(void *unused, enum json_event type, unsigned depth, const char *data, size_t bytes)
{
    (void)unused;
    if (query.printing) {
        if (!text_write(data, bytes)) { return false; }
        if ((type == JSON_END_OBJECT || type == JSON_END_ARRAY) && depth == query.selected) {
            query.printing = false;
            return uos_puts("\n") == 1;
        }
        return true;
    }
    if (type == JSON_COLON || type == JSON_COMMA || type == JSON_END_ARRAY || type == JSON_END_OBJECT) { return true; }
    if (type == JSON_KEY) {
        if (!depth || depth > query.count) { return true; }
        const struct step *step = &query.path[depth - 1];
        query.keyed[depth - 1] = !step->array && bytes == step->count + 2 && !memcmp(data + 1, step->key, step->count);
        return true;
    }
    bool matched = !depth;
    if (depth && depth <= query.count) {
        const struct step *step = &query.path[depth - 1];
        matched = query.matched[depth - 1] &&
            (step->array ? query.index[depth - 1]++ == step->index : query.keyed[depth - 1]);
    }
    query.matched[depth] = matched;
    bool container = type == JSON_ARRAY || type == JSON_OBJECT;
    if (container && depth < JSON_DEPTH) {
        query.index[depth] = 0;
        query.keyed[depth] = false;
        if (depth < query.count && query.path[depth].array != (type == JSON_ARRAY)) { query.matched[depth] = false; }
    }
    if (!matched || depth != query.count || query.found) { return true; }
    query.found = true;
    if (!text_write(data, bytes)) { return false; }
    if (!container) { return uos_puts("\n") == 1; }
    query.printing = true;
    query.selected = depth;
    return true;
}

static bool path(const char *text)
{
    if (!strcmp(text, ".")) { return true; }
    for (; *text;) {
        if (query.count == JSON_DEPTH) { return false; }
        struct step *step = &query.path[query.count++];
        if (*text == '.') {
            ++text;
            step->key = text;
            while (isalnum((unsigned char)*text) || *text == '_' || *text == '-') { ++text; }
            if (text == step->key) { return false; }
            step->count = (unsigned)(text - step->key);
        } else if (*text == '[') {
            ++text;
            step->array = true;
            if (!isdigit((unsigned char)*text)) { return false; }
            for (; isdigit((unsigned char)*text); ++text) {
                unsigned digit = (unsigned)(*text - '0');
                if (step->index > (UINT32_MAX - digit) / 10) { return false; }
                step->index = step->index * 10 + digit;
            }
            if (*text++ != ']') { return false; }
        } else {
            return false;
        }
    }
    return query.count != 0;
}
/* ujq patch|merge DOCUMENT PATCH (task 675): RFC 6902 and RFC 7386. */
static bool write_out(void *context, const void *data, size_t bytes)
{
    (void)context;
    return uos_write(data, bytes) == (int64_t)bytes;
}

static int load(const char *path, char *text, size_t capacity, size_t *used)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return 1; }
    *used = 0;
    for (int64_t n; *used < capacity &&
         (n = uos_read((uint64_t)fd, text + *used, capacity - *used > 512 ? 512 : capacity - *used)) > 0;) {
        *used += (size_t)n;
    }
    return uos_close((uint64_t)fd) ? 1 : 0;
}

static int patch_command(bool merging, const char *document, const char *change)
{
    static struct jp_doc doc;
    static char text[2][16384];
    size_t used[2];
    if (load(document, text[0], sizeof(text[0]), &used[0]) || load(change, text[1], sizeof(text[1]), &used[1])) {
        uos_puts("ujq: cannot read input\n");
        return 1;
    }
    jp_init(&doc);
    int root = jp_parse(&doc, text[0], used[0]), p = root < 0 ? -1 : jp_parse(&doc, text[1], used[1]);
    if (p >= 0) {
        if (merging) {
            root = jp_merge(&doc, root, p);
        } else if (!jp_patch(&doc, &root, p)) {
            root = -1;
        }
    }
    if (root < 0 || p < 0) {
        printf("ujq: %s\n", doc.error);
        return 1;
    }
    return jp_write_json(&doc, root, write_out, NULL) && write_out(NULL, "\n", 1) ? 0 : 1;
}

int app_main(void)
{
    char filter[240], file[256], buffer[512];
    unsigned argc = uos_argc();
    if (argc == 4 && uos_arg(1, filter, sizeof(filter)) > 0 && (!strcmp(filter, "patch") || !strcmp(filter, "merge")) &&
        uos_arg(2, file, sizeof(file)) > 0 && uos_arg(3, buffer, sizeof(buffer)) > 0) {
        return patch_command(filter[0] == 'm', file, buffer);
    }
    if (argc < 2 || argc > 3 || uos_arg(1, filter, sizeof(filter)) <= 0 || !path(filter) ||
        (argc == 3 && uos_arg(2, file, sizeof(file)) <= 0)) {
        uos_puts("Usage: ujq .field[0].child [FILE] | ujq patch|merge DOCUMENT PATCH\n");
        return 2;
    }
    bool stdin_input = argc == 2 || !strcmp(file, "-");
    int64_t fd = stdin_input ? 0 : uos_open(file, UOS_READ);
    if (fd < 0) { return 1; }
    json_init(&parser, event, NULL);
    int64_t n;
    while ((n = stdin_input ? uos_stdin(buffer, sizeof(buffer)) : uos_read((uint64_t)fd, buffer, sizeof(buffer))) > 0) {
        if (!json_feed(&parser, buffer, (size_t)n)) { break; }
    }
    bool ok = !n && json_finish(&parser);
    if (!stdin_input && uos_close((uint64_t)fd)) { ok = false; }
    if (!ok) {
        uos_puts("ujq: invalid or oversized JSON input\n");
        return 1;
    }
    return query.found ? 0 : 3;
}
