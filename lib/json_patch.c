/* JSON trees, pointers and patches (task 675); see json_patch.h. */
#include "json_patch.h"
#include "json.h"

static void fail(struct jp_doc *d, const char *message)
{
    size_t i = 0;
    for (; message[i] && i + 1 < sizeof(d->error); ++i) { d->error[i] = message[i]; }
    d->error[i] = 0;
}

void jp_init(struct jp_doc *d)
{
    d->count = 0;
    d->used = 0;
    d->error[0] = 0;
}

static int new_node(struct jp_doc *d, enum jp_type type)
{
    if (d->count == JP_NODES) {
        fail(d, "document too large");
        return -1;
    }
    int id = (int)d->count++;
    d->nodes[id] = (struct jp_node){.type = (uint8_t)type, .first = -1, .next = -1};
    return id;
}

static bool keep_text(struct jp_doc *d, const char *s, size_t n, uint32_t *at)
{
    if (n > JP_TEXT - d->used) {
        fail(d, "document text too large");
        return false;
    }
    for (size_t i = 0; i < n; ++i) { d->text[d->used + i] = s[i]; }
    *at = (uint32_t)d->used;
    d->used += n;
    return true;
}

/* Decodes a string token (with its quotes and escapes) into the text pool. */
static int hex(char c)
{ return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static bool decode_string(struct jp_doc *d, const char *s, size_t n, uint32_t *at, uint32_t *length)
{
    if (n < 2 || s[0] != '"' || s[n - 1] != '"' || n - 2 > JP_TEXT - d->used) {
        fail(d, "bad string");
        return false;
    }
    *at = (uint32_t)d->used;
    char *out = d->text + d->used;
    size_t k = 0;
    for (size_t i = 1; i + 1 < n; ++i) {
        char c = s[i];
        if (c != '\\') {
            out[k++] = c;
            continue;
        }
        char e = s[++i];
        if (e != 'u') {
            out[k++] = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
            continue;
        }
        uint32_t cp = 0;
        for (int j = 0; j < 4; ++j) { cp = cp << 4 | (uint32_t)hex(s[i + 1 + j]); }
        i += 4;
        if (cp >= 0xd800 && cp <= 0xdbff && i + 6 < n && s[i + 1] == '\\' && s[i + 2] == 'u') {
            uint32_t low = 0;
            for (int j = 0; j < 4; ++j) { low = low << 4 | (uint32_t)hex(s[i + 3 + j]); }
            if (low >= 0xdc00 && low <= 0xdfff) {
                cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                i += 6;
            }
        }
        /* UTF-8 is never longer than the escape it replaces. */
        if (cp < 0x80) {
            out[k++] = (char)cp;
        } else if (cp < 0x800) {
            out[k++] = (char)(0xc0 | cp >> 6);
            out[k++] = (char)(0x80 | (cp & 0x3f));
        } else if (cp < 0x10000) {
            out[k++] = (char)(0xe0 | cp >> 12);
            out[k++] = (char)(0x80 | (cp >> 6 & 0x3f));
            out[k++] = (char)(0x80 | (cp & 0x3f));
        } else {
            out[k++] = (char)(0xf0 | cp >> 18);
            out[k++] = (char)(0x80 | (cp >> 12 & 0x3f));
            out[k++] = (char)(0x80 | (cp >> 6 & 0x3f));
            out[k++] = (char)(0x80 | (cp & 0x3f));
        }
    }
    d->used += k;
    *length = (uint32_t)k;
    return true;
}

/* Parsing through the event parser ------------------------------------------ */

struct builder {
    struct jp_doc *doc;
    int stack[JSON_DEPTH + 1], last[JSON_DEPTH + 1], root;
    unsigned depth;
    bool have_key, failed;
    uint32_t key, key_len;
};

static void attach(struct builder *b, int node)
{
    if (!b->depth) {
        b->root = node;
        return;
    }
    struct jp_doc *d = b->doc;
    if (b->have_key) {
        d->nodes[node].key = b->key;
        d->nodes[node].key_len = b->key_len;
        b->have_key = false;
    }
    int parent = b->stack[b->depth - 1], last = b->last[b->depth - 1];
    if (last < 0) {
        d->nodes[parent].first = node;
    } else {
        d->nodes[last].next = node;
    }
    b->last[b->depth - 1] = node;
}

static bool on_event(void *context, enum json_event event, unsigned depth, const char *text, size_t bytes)
{
    struct builder *b = context;
    struct jp_doc *d = b->doc;
    (void)depth;
    int node = -1;
    switch (event) {
        case JSON_OBJECT:
        case JSON_ARRAY:
            node = new_node(d, event == JSON_OBJECT ? JP_OBJECT : JP_ARRAY);
            if (node < 0) { return false; }
            attach(b, node);
            b->stack[b->depth] = node;
            b->last[b->depth++] = -1;
            return true;
        case JSON_END_OBJECT:
        case JSON_END_ARRAY: --b->depth; return true;
        case JSON_KEY: b->have_key = decode_string(d, text, bytes, &b->key, &b->key_len); return b->have_key;
        case JSON_STRING:
            node = new_node(d, JP_STRING);
            if (node < 0 || !decode_string(d, text, bytes, &d->nodes[node].text, &d->nodes[node].text_len)) {
                return false;
            }
            attach(b, node);
            return true;
        case JSON_NUMBER:
            node = new_node(d, JP_NUMBER);
            if (node < 0 || !keep_text(d, text, bytes, &d->nodes[node].text)) { return false; }
            d->nodes[node].text_len = (uint32_t)bytes;
            attach(b, node);
            return true;
        case JSON_LITERAL:
            node = new_node(d, bytes == 4 && text[0] == 't' ? JP_TRUE : bytes == 5 ? JP_FALSE : JP_NULL);
            if (node < 0) { return false; }
            attach(b, node);
            return true;
        default: return true;
    }
}

int jp_parse(struct jp_doc *d, const char *json, size_t bytes)
{
    static struct json_parser parser;
    struct builder b = {.doc = d, .root = -1};
    json_init(&parser, on_event, &b);
    if (!json_feed(&parser, json, bytes) || !json_finish(&parser) || b.root < 0) {
        if (!d->error[0]) { fail(d, "invalid JSON"); }
        return -1;
    }
    return b.root;
}

/* Pointers ------------------------------------------------------------------ */

static bool same(const struct jp_doc *d, uint32_t at, uint32_t n, const char *s, size_t m)
{
    if (n != m) { return false; }
    for (size_t i = 0; i < m; ++i) {
        if (d->text[at + i] != s[i]) { return false; }
    }
    return true;
}

/* Decodes one reference token (~1 is "/", ~0 is "~"); false when malformed. */
static bool token(const char *p, size_t n, char *out, size_t *out_n)
{
    size_t k = 0;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] == '~') {
            if (i + 1 >= n || (p[i + 1] != '0' && p[i + 1] != '1')) { return false; }
            out[k++] = p[++i] == '1' ? '/' : '~';
        } else {
            out[k++] = p[i];
        }
    }
    *out_n = k;
    return true;
}

/* An array index: digits without a leading zero. */
static bool index_of(const char *t, size_t n, size_t *index)
{
    if (!n || n > 9 || (n > 1 && t[0] == '0')) { return false; }
    size_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (t[i] < '0' || t[i] > '9') { return false; }
        v = v * 10 + (size_t)(t[i] - '0');
    }
    *index = v;
    return true;
}

static int child(const struct jp_doc *d, int container, const char *t, size_t n, int *previous)
{
    *previous = -1;
    const struct jp_node *c = &d->nodes[container];
    if (c->type == JP_OBJECT) {
        for (int k = c->first; k >= 0; *previous = k, k = d->nodes[k].next) {
            if (same(d, d->nodes[k].key, d->nodes[k].key_len, t, n)) { return k; }
        }
        return -1;
    }
    size_t index;
    if (c->type != JP_ARRAY || !index_of(t, n, &index)) { return -1; }
    int k = c->first;
    for (size_t i = 0; k >= 0 && i < index; ++i) {
        *previous = k;
        k = d->nodes[k].next;
    }
    return k;
}

/* Resolves all but the last token: the parent container and the last token. */
static int parent_of(const struct jp_doc *d, int root, const char *p, size_t n, char *last, size_t *last_n)
{
    if (!n || p[0] != '/') { return -1; }
    size_t cut = n;
    while (p[cut - 1] != '/') { --cut; }
    if (!token(p + cut, n - cut, last, last_n)) { return -1; }
    return jp_resolve(d, root, p, cut - 1);
}

int jp_resolve(const struct jp_doc *d, int root, const char *p, size_t n)
{
    int node = root;
    if (n && p[0] != '/') { return -1; }
    for (size_t at = 0; at < n && node >= 0;) {
        size_t end = at + 1;
        while (end < n && p[end] != '/') { ++end; }
        char t[256];
        size_t tn;
        if (end - at - 1 >= sizeof(t) || !token(p + at + 1, end - at - 1, t, &tn)) { return -1; }
        int previous;
        node = child(d, node, t, tn, &previous);
        at = end;
    }
    return node;
}

/* Trees ---------------------------------------------------------------------- */

static int clone(struct jp_doc *d, int node)
{
    int copy = new_node(d, (enum jp_type)d->nodes[node].type);
    if (copy < 0) { return -1; }
    d->nodes[copy].text = d->nodes[node].text;
    d->nodes[copy].text_len = d->nodes[node].text_len;
    int last = -1;
    for (int k = d->nodes[node].first; k >= 0; k = d->nodes[k].next) {
        int c = clone(d, k);
        if (c < 0) { return -1; }
        d->nodes[c].key = d->nodes[k].key;
        d->nodes[c].key_len = d->nodes[k].key_len;
        if (last < 0) {
            d->nodes[copy].first = c;
        } else {
            d->nodes[last].next = c;
        }
        last = c;
    }
    return copy;
}

bool jp_equal(const struct jp_doc *d, int a, int b)
{
    const struct jp_node *x = &d->nodes[a], *y = &d->nodes[b];
    if (x->type != y->type) { return false; }
    if (x->type == JP_NUMBER || x->type == JP_STRING) {
        return same(d, x->text, x->text_len, d->text + y->text, y->text_len);
    }
    if (x->type == JP_ARRAY) {
        int i = x->first, j = y->first;
        for (; i >= 0 && j >= 0; i = d->nodes[i].next, j = d->nodes[j].next) {
            if (!jp_equal(d, i, j)) { return false; }
        }
        return i < 0 && j < 0;
    }
    if (x->type == JP_OBJECT) {
        unsigned count_x = 0, count_y = 0;
        for (int i = x->first; i >= 0; i = d->nodes[i].next, ++count_x) {
            int previous, j = child(d, b, d->text + d->nodes[i].key, d->nodes[i].key_len, &previous);
            if (j < 0 || !jp_equal(d, i, j)) { return false; }
        }
        for (int j = y->first; j >= 0; j = d->nodes[j].next) { ++count_y; }
        return count_x == count_y;
    }
    return true;
}

static void unlink_child(struct jp_doc *d, int parent, int node, int previous)
{
    if (previous < 0) {
        d->nodes[parent].first = d->nodes[node].next;
    } else {
        d->nodes[previous].next = d->nodes[node].next;
    }
    d->nodes[node].next = -1;
}

/* Adds value at pointer p (RFC 6902 "add"). */
static bool add(struct jp_doc *d, int *root, const char *p, size_t n, int value)
{
    if (!n) {
        *root = value;
        return true;
    }
    char last[256];
    size_t last_n;
    int parent = parent_of(d, *root, p, n, last, &last_n);
    if (parent < 0) {
        fail(d, "add: the parent does not exist");
        return false;
    }
    struct jp_node *c = &d->nodes[parent];
    if (c->type == JP_OBJECT) {
        int previous, existing = child(d, parent, last, last_n, &previous);
        uint32_t key;
        if (!keep_text(d, last, last_n, &key)) { return false; }
        d->nodes[value].key = key;
        d->nodes[value].key_len = (uint32_t)last_n;
        if (existing >= 0) {
            d->nodes[value].next = d->nodes[existing].next;
            if (previous < 0) {
                c->first = value;
            } else {
                d->nodes[previous].next = value;
            }
            return true;
        }
        int tail = -1;
        for (int k = c->first; k >= 0; k = d->nodes[k].next) { tail = k; }
        if (tail < 0) {
            c->first = value;
        } else {
            d->nodes[tail].next = value;
        }
        return true;
    }
    if (c->type != JP_ARRAY) {
        fail(d, "add: the parent is not a container");
        return false;
    }
    size_t index, size = 0;
    int tail = -1;
    for (int k = c->first; k >= 0; k = d->nodes[k].next) {
        ++size;
        tail = k;
    }
    if (last_n == 1 && last[0] == '-') {
        index = size;
    } else if (!index_of(last, last_n, &index) || index > size) {
        fail(d, "add: the array index is out of range");
        return false;
    }
    if (index == size) {
        if (tail < 0) {
            c->first = value;
        } else {
            d->nodes[tail].next = value;
        }
        return true;
    }
    int previous = -1, k = c->first;
    for (size_t i = 0; i < index; ++i) {
        previous = k;
        k = d->nodes[k].next;
    }
    d->nodes[value].next = k;
    if (previous < 0) {
        c->first = value;
    } else {
        d->nodes[previous].next = value;
    }
    return true;
}

/* Detaches the node at p and returns it, or -1. */
static int detach(struct jp_doc *d, int root, const char *p, size_t n)
{
    char last[256];
    size_t last_n;
    int parent = parent_of(d, root, p, n, last, &last_n), previous;
    int node = parent < 0 ? -1 : child(d, parent, last, last_n, &previous);
    if (node >= 0) { unlink_child(d, parent, node, previous); }
    return node;
}

static bool member(const struct jp_doc *d, int object, const char *name, const char **text, size_t *bytes)
{
    size_t m = 0;
    while (name[m]) { ++m; }
    int previous, node = child(d, object, name, m, &previous);
    if (node < 0 || d->nodes[node].type != JP_STRING) { return false; }
    *text = d->text + d->nodes[node].text;
    *bytes = d->nodes[node].text_len;
    return true;
}

static bool apply(struct jp_doc *d, int *root, int op)
{
    const char *kind, *path, *from;
    size_t kind_n, path_n, from_n;
    if (d->nodes[op].type != JP_OBJECT || !member(d, op, "op", &kind, &kind_n) ||
        !member(d, op, "path", &path, &path_n)) {
        fail(d, "an operation needs op and path");
        return false;
    }
    int previous, value = child(d, op, "value", 5, &previous);
    if (kind_n == 3 && same(d, (uint32_t)(kind - d->text), 3, "add", 3)) {
        if (value < 0 || (value = clone(d, value)) < 0) { return fail(d, "add: missing value"), false; }
        return add(d, root, path, path_n, value);
    }
    if (kind_n == 6 && same(d, (uint32_t)(kind - d->text), 6, "remove", 6)) {
        if (!path_n || detach(d, *root, path, path_n) < 0) { return fail(d, "remove: no such value"), false; }
        return true;
    }
    if (kind_n == 7 && same(d, (uint32_t)(kind - d->text), 7, "replace", 7)) {
        if (value < 0) { return fail(d, "replace: missing value"), false; }
        if (jp_resolve(d, *root, path, path_n) < 0) { return fail(d, "replace: no such value"), false; }
        if (path_n) { (void)detach(d, *root, path, path_n); }
        return (value = clone(d, value)) >= 0 && add(d, root, path, path_n, value);
    }
    if ((kind_n == 4 && same(d, (uint32_t)(kind - d->text), 4, "move", 4)) ||
        (kind_n == 4 && same(d, (uint32_t)(kind - d->text), 4, "copy", 4))) {
        if (!member(d, op, "from", &from, &from_n)) { return fail(d, "move/copy: missing from"), false; }
        int source = jp_resolve(d, *root, from, from_n);
        if (source < 0) { return fail(d, "move/copy: from does not exist"), false; }
        if (kind[0] == 'm') {
            bool inside = path_n > from_n && same(d, (uint32_t)(path - d->text), (uint32_t)from_n, from, from_n) &&
                path[from_n] == '/';
            if (inside) { return fail(d, "move: into its own child"), false; }
            if (from_n == path_n && same(d, (uint32_t)(path - d->text), (uint32_t)path_n, from, from_n)) {
                return true;
            }
            if (from_n) { (void)detach(d, *root, from, from_n); }
            return add(d, root, path, path_n, source);
        }
        return (source = clone(d, source)) >= 0 && add(d, root, path, path_n, source);
    }
    if (kind_n == 4 && same(d, (uint32_t)(kind - d->text), 4, "test", 4)) {
        int target = jp_resolve(d, *root, path, path_n);
        if (value < 0 || target < 0 || !jp_equal(d, target, value)) { return fail(d, "test failed"), false; }
        return true;
    }
    fail(d, "unknown operation");
    return false;
}

bool jp_patch(struct jp_doc *d, int *root, int patch)
{
    if (patch < 0 || d->nodes[patch].type != JP_ARRAY) {
        fail(d, "a patch is an array of operations");
        return false;
    }
    /* Work on a copy so a failing operation leaves the document unchanged. */
    int work = clone(d, *root);
    if (work < 0) { return false; }
    for (int op = d->nodes[patch].first; op >= 0; op = d->nodes[op].next) {
        if (!apply(d, &work, op)) { return false; }
    }
    *root = work;
    return true;
}

int jp_merge(struct jp_doc *d, int target, int patch)
{
    if (d->nodes[patch].type != JP_OBJECT) { return clone(d, patch); }
    if (target < 0 || d->nodes[target].type != JP_OBJECT) {
        target = new_node(d, JP_OBJECT);
        if (target < 0) { return -1; }
    }
    for (int k = d->nodes[patch].first; k >= 0; k = d->nodes[k].next) {
        const char *name = d->text + d->nodes[k].key;
        size_t n = d->nodes[k].key_len;
        int previous, existing = child(d, target, name, n, &previous);
        if (d->nodes[k].type == JP_NULL) {
            if (existing >= 0) { unlink_child(d, target, existing, previous); }
            continue;
        }
        int merged = jp_merge(d, existing, k);
        if (merged < 0) { return -1; }
        d->nodes[merged].key = d->nodes[k].key;
        d->nodes[merged].key_len = (uint32_t)n;
        if (existing >= 0) {
            d->nodes[merged].next = d->nodes[existing].next;
            if (previous < 0) {
                d->nodes[target].first = merged;
            } else {
                d->nodes[previous].next = merged;
            }
        } else {
            int tail = -1;
            for (int t = d->nodes[target].first; t >= 0; t = d->nodes[t].next) { tail = t; }
            if (tail < 0) {
                d->nodes[target].first = merged;
            } else {
                d->nodes[tail].next = merged;
            }
        }
    }
    return target;
}

bool jp_write_json(const struct jp_doc *d, int node, jp_write write, void *context)
{
    const struct jp_node *n = &d->nodes[node];
    switch (n->type) {
        case JP_NULL: return write(context, "null", 4);
        case JP_TRUE: return write(context, "true", 4);
        case JP_FALSE: return write(context, "false", 5);
        case JP_NUMBER: return write(context, d->text + n->text, n->text_len);
        case JP_STRING: return json_quote(d->text + n->text, n->text_len, write, context);
        default: break;
    }
    bool object = n->type == JP_OBJECT;
    if (!write(context, object ? "{" : "[", 1)) { return false; }
    for (int k = n->first; k >= 0; k = d->nodes[k].next) {
        if (k != n->first && !write(context, ",", 1)) { return false; }
        if (object &&
            (!json_quote(d->text + d->nodes[k].key, d->nodes[k].key_len, write, context) || !write(context, ":", 1))) {
            return false;
        }
        if (!jp_write_json(d, k, write, context)) { return false; }
    }
    return write(context, object ? "}" : "]", 1);
}
