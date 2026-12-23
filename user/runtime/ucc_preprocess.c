#include "ucc_preprocess.h"
#include "native_dev.h"

enum {
    MACROS = 96,
    MACRO_NAME = 48,
    MACRO_VALUE = 256,
    MACRO_ARGS = 8,
    ARG_BYTES = 512,
    REPLACEMENT_BYTES = 2048,
    INCLUDE_DEPTH = 12,
    CONDITIONS = 16
};
struct macro {
    char name[MACRO_NAME], value[MACRO_VALUE], parameter[MACRO_ARGS][MACRO_NAME];
    unsigned count;
    bool active, function;
};
struct preprocessor {
    struct macro macros[MACROS];
    char *output;
    size_t used, capacity;
    const char *directory;
    const char *error;
    unsigned line;
};
static struct {
    char args[MACRO_ARGS][ARG_BYTES], replacement[REPLACEMENT_BYTES];
} scratch[INCLUDE_DEPTH + 1];

static bool ident(int ch) { return isalnum(ch) || ch == '_'; }
static const char *horizontal(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r') { ++p; }
    return p;
}

static void trim_directive(char *text)
{
    char quote = 0;
    char *p = text;
    for (; *p; ++p) {
        if (quote) {
            if (*p == '\\' && p[1]) {
                ++p;
            } else if (*p == quote) {
                quote = 0;
            }
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (*p == '/' && p[1] == '/') {
            break;
        }
    }
    while (p > text && (p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\r')) { --p; }
    *p = 0;
}

static bool append(struct preprocessor *pp, const char *p, size_t n)
{
    if (n > pp->capacity - pp->used) {
        pp->error = "expanded source exceeds limit";
        return false;
    }
    memcpy(pp->output + pp->used, p, n);
    pp->used += n;
    return true;
}

static const char *literal_end(const char *p, const char *end)
{
    int quote = *p++;
    while (p < end && *p != quote) { p += (*p == '\\' && p + 1 < end) ? 2 : 1; }
    return p < end ? p + 1 : end;
}

static bool expand(struct preprocessor *, const char *, const char *, bool *, unsigned);

static bool expand_argument(struct preprocessor *pp, const char *begin, const char *end, char *buffer, unsigned depth)
{
    char *output = pp->output;
    size_t used = pp->used, capacity = pp->capacity;
    pp->output = buffer;
    pp->used = 0;
    pp->capacity = ARG_BYTES - 1;
    bool comment = false, ok = expand(pp, begin, end, &comment, depth) && !comment;
    buffer[pp->used] = 0;
    pp->output = output;
    pp->used = used;
    pp->capacity = capacity;
    return ok;
}

static bool
expand_function(struct preprocessor *pp, struct macro *m, const char **cursor, const char *end, unsigned depth)
{
    const char *arg = *cursor + 1, *p = arg;
    unsigned args = 0, nesting = 0;
    for (; p < end;) {
        if (*p == '"' || *p == '\'') {
            p = literal_end(p, end);
            continue;
        }
        if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) { ++p; }
            if (p + 1 >= end) { break; }
            p += 2;
            continue;
        }
        if (p + 1 < end && p[0] == '/' && p[1] == '/') { break; }
        if (*p == '(') {
            ++nesting;
        } else if (*p == ')' && nesting) {
            --nesting;
        } else if (!nesting && (*p == ',' || *p == ')')) {
            if (m->count || *p == ',' || args || horizontal(arg) != p) {
                if (args == m->count) { break; }
                if (!expand_argument(pp, arg, p, scratch[depth].args[args++], depth + 1)) { return false; }
            }
            if (*p == ')') {
                if (args == m->count) {
                    *cursor = p + 1;
                    break;
                }
                p = end;
                break;
            }
            arg = p + 1;
        }
        ++p;
    }
    if (p == end || *cursor != p + 1) {
        pp->error = "macro argument count or closing parenthesis";
        return false;
    }

    char *buffer = scratch[depth].replacement;
    size_t used = 0;
    const char *limit = m->value + strlen(m->value);
    for (const char *part = m->value; part < limit;) {
        const char *start = part;
        if (*part == '"' || *part == '\'') {
            part = literal_end(part, limit);
        } else if (ident((unsigned char)*part)) {
            while (part < limit && ident((unsigned char)*part)) { ++part; }
        } else {
            ++part;
        }
        size_t bytes = (size_t)(part - start);
        for (unsigned i = 0; i < m->count; ++i) {
            if (strlen(m->parameter[i]) == bytes && !memcmp(m->parameter[i], start, bytes)) {
                start = scratch[depth].args[i];
                bytes = strlen(start);
                break;
            }
        }
        if (bytes > REPLACEMENT_BYTES - used) {
            pp->error = "macro replacement exceeds limit";
            return false;
        }
        memcpy(buffer + used, start, bytes);
        used += bytes;
    }
    bool comment = false;
    m->active = true;
    bool ok = expand(pp, buffer, buffer + used, &comment, depth + 1);
    m->active = false;
    return ok;
}

static struct macro *find(struct preprocessor *pp, const char *p, size_t n)
{
    for (unsigned i = 0; i < MACROS; ++i) {
        if (strlen(pp->macros[i].name) == n && !memcmp(pp->macros[i].name, p, n)) { return &pp->macros[i]; }
    }
    return NULL;
}

/* A bounded subset of preprocessing expressions, including macro aliases. */
static bool condition_value(struct preprocessor *pp, const char *text, bool *value, unsigned depth)
{
    if (depth > INCLUDE_DEPTH) { return false; }
    const char *p = horizontal(text);
    bool inverse = false;
    while (*p == '!') {
        inverse = !inverse;
        p = horizontal(p + 1);
    }
    bool result;
    if (isdigit((unsigned char)*p)) {
        char *end;
        result = strtoul(p, &end, 0) != 0;
        if (*horizontal(end)) { return false; }
    } else {
        const char *end = p;
        while (ident((unsigned char)*end)) { ++end; }
        if (end == p) { return false; }
        bool defined = end - p == 7 && !memcmp(p, "defined", 7);
        if (defined) {
            p = horizontal(end);
            bool bracket = *p == '(';
            if (bracket) { p = horizontal(p + 1); }
            if (!isalpha((unsigned char)*p) && *p != '_') { return false; }
            end = p;
            while (ident((unsigned char)*end)) { ++end; }
            result = find(pp, p, (size_t)(end - p)) != NULL;
            end = horizontal(end);
            if (bracket && *end++ != ')') { return false; }
            if (*horizontal(end)) { return false; }
        } else {
            if (*horizontal(end)) { return false; }
            struct macro *m = find(pp, p, (size_t)(end - p));
            result = false;
            if (m && !m->function && !condition_value(pp, m->value, &result, depth + 1)) { return false; }
        }
    }
    *value = result != inverse;
    return true;
}

/* Comments and quoted literals are copied without expanding their contents. */
static bool expand(struct preprocessor *pp, const char *p, const char *end, bool *comment, unsigned depth)
{
    if (depth > INCLUDE_DEPTH) {
        pp->error = "recursive macro";
        return false;
    }
    while (p < end) {
        const char *start = p;
        if (*comment) {
            while (p < end && !(p + 1 < end && p[0] == '*' && p[1] == '/')) { ++p; }
            if (p < end) {
                p += 2;
                *comment = false;
            }
        } else if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            *comment = true;
            p += 2;
        } else if (p + 1 < end && p[0] == '/' && p[1] == '/') {
            p = end;
        } else if (*p == '"' || *p == '\'') {
            p = literal_end(p, end);
        } else if (isalpha((unsigned char)*p) || *p == '_') {
            while (p < end && ident((unsigned char)*p)) { ++p; }
            struct macro *m = find(pp, start, (size_t)(p - start));
            if (m && !m->active) {
                if (m->function) {
                    const char *call = p;
                    while (call < end && isspace((unsigned char)*call)) { ++call; }
                    if (call == end || *call != '(') {
                        if (!append(pp, start, (size_t)(p - start))) { return false; }
                        continue;
                    }
                    if (!expand_function(pp, m, &call, end, depth)) { return false; }
                    p = call;
                    continue;
                }
                bool unused = false;
                m->active = true;
                bool ok = expand(pp, m->value, m->value + strlen(m->value), &unused, depth + 1);
                m->active = false;
                if (!ok) { return false; }
                continue;
            }
        } else if (isdigit((unsigned char)*p)) {
            while (p < end && ident((unsigned char)*p)) { ++p; }
        } else {
            ++p;
        }
        if (!append(pp, start, (size_t)(p - start))) { return false; }
    }
    return true;
}

static bool process(struct preprocessor *, const char *, const char *, unsigned);

static const char *macro_parameters(struct macro *m, const char *p)
{
    if (*p != '(') { return p; }
    m->function = true;
    p = horizontal(p + 1);
    if (*p == ')') { return p + 1; }
    for (;;) {
        const char *name = p;
        if (!(isalpha((unsigned char)*p) || *p == '_') || m->count == MACRO_ARGS) { return NULL; }
        while (ident((unsigned char)*p)) { ++p; }
        size_t bytes = (size_t)(p - name);
        if (bytes >= MACRO_NAME) { return NULL; }
        for (unsigned i = 0; i < m->count; ++i) {
            if (strlen(m->parameter[i]) == bytes && !memcmp(m->parameter[i], name, bytes)) { return NULL; }
        }
        memcpy(m->parameter[m->count++], name, bytes);
        p = horizontal(p);
        if (*p == ')') { return p + 1; }
        if (*p != ',') { return NULL; }
        p = horizontal(p + 1);
    }
}

static bool include_file(struct preprocessor *pp, const char *path, const char *arg, unsigned depth)
{
    char location[DEV_PATH];
    bool relative = *arg == '"';
    if (!relative && *arg != '<') { return false; }
    const char *name = arg + 1, *end = strchr(name, relative ? '"' : '>');
    if (!end || end == name || *horizontal(end + 1) || (size_t)(end - name) >= DEV_PATH ||
        memchr(name, '\\', (size_t)(end - name)) || memchr(name, '\r', (size_t)(end - name))) {
        return false;
    }
    char file[DEV_PATH];
    memcpy(file, name, (size_t)(end - name));
    file[end - name] = 0;
    const char *slash = strrchr(path, '/');
    if (relative) {
        size_t prefix = slash && file[0] != '/' ? (size_t)(slash - path + 1) : 0;
        if (prefix + strlen(file) < sizeof(location)) {
            memcpy(location, path, prefix);
            (void)strlcpy(location + prefix, file, sizeof(location) - prefix);
            size_t size;
            char *source = dev_source(location, DEV_SOURCE_MAX, &size);
            if (source) {
                bool ok = process(pp, location, source, depth + 1);
                free(source);
                return ok;
            }
        }
    }
    const char *directories[] = {pp->directory, "/boot/sdk"};
    for (unsigned i = 0; i < sizeof(directories) / sizeof(*directories); ++i) {
        if (!directories[i] || file[0] == '/') { continue; }
        int n = snprintf(location, sizeof(location), "%s/%s", directories[i], file);
        if (n < 0 || (size_t)n >= sizeof(location)) { continue; }
        size_t size;
        char *source = dev_source(location, DEV_SOURCE_MAX, &size);
        if (source) {
            bool ok = process(pp, location, source, depth + 1);
            free(source);
            return ok;
        }
    }
    pp->error = "include file unavailable";
    return false;
}

static bool process(struct preprocessor *pp, const char *path, const char *p, unsigned depth)
{
    struct {
        bool parent, condition, alternate;
    } condition[CONDITIONS];
    unsigned levels = 0, line = 0;
    bool enabled = true, comment = false;
    if (depth > INCLUDE_DEPTH) {
        pp->error = "include nesting is too deep";
        return false;
    }
    for (; *p; ++line) {
        const char *end = strchr(p, '\n');
        if (!end) { end = p + strlen(p); }
        const char *first = horizontal(p);
        if (!comment && first < end && *first == '#') {
            char directive[MACRO_VALUE + MACRO_NAME + 24];
            size_t n = (size_t)(end - first);
            if (n >= sizeof(directive)) {
                pp->error = "directive exceeds limit";
                goto fail;
            }
            memcpy(directive, first + 1, n - 1);
            directive[n - 1] = 0;
            trim_directive(directive);
            const char *op = horizontal(directive), *arg = op;
            while (ident((unsigned char)*arg)) { ++arg; }
            size_t command = (size_t)(arg - op);
            arg = horizontal(arg);
#define IS(s) (command == sizeof(s) - 1 && !memcmp(op, s, sizeof(s) - 1))
            if (IS("ifdef") || IS("ifndef") || IS("if")) {
                if (levels == CONDITIONS) { goto fail; }
                bool test = false;
                if (enabled && IS("if") && !condition_value(pp, arg, &test, 0)) { goto fail; }
                if (!IS("if")) {
                    const char *tail = arg;
                    if (!isalpha((unsigned char)*tail) && *tail != '_') { goto fail; }
                    while (ident((unsigned char)*tail)) { ++tail; }
                    if (*horizontal(tail)) { goto fail; }
                    test = (find(pp, arg, (size_t)(tail - arg)) != NULL) == IS("ifdef");
                }
                condition[levels].parent = enabled;
                condition[levels].condition = test;
                condition[levels++].alternate = false;
                enabled = enabled && test;
            } else if (IS("elif")) {
                if (!levels || !*arg || condition[levels - 1].alternate) { goto fail; }
                bool test = false;
                if (condition[levels - 1].parent && !condition[levels - 1].condition &&
                    !condition_value(pp, arg, &test, 0)) {
                    goto fail;
                }
                enabled = condition[levels - 1].parent && test;
                condition[levels - 1].condition |= test;
            } else if (IS("else")) {
                if (!levels || *arg || condition[levels - 1].alternate) { goto fail; }
                condition[levels - 1].alternate = true;
                enabled = condition[levels - 1].parent && !condition[levels - 1].condition;
            } else if (IS("endif")) {
                if (!levels || *arg) { goto fail; }
                enabled = condition[--levels].parent;
            } else if (enabled && IS("include")) {
                if (!include_file(pp, path, arg, depth)) { goto fail; }
            } else if (enabled && (IS("define") || IS("undef"))) {
                const char *tail = arg;
                if (!(isalpha((unsigned char)*tail) || *tail == '_')) { goto fail; }
                while (ident((unsigned char)*tail)) { ++tail; }
                size_t length = (size_t)(tail - arg);
                if (length >= MACRO_NAME) { goto fail; }
                struct macro *m = find(pp, arg, length);
                const char *value = horizontal(tail);
                if (IS("undef")) {
                    if (*value) { goto fail; }
                    if (m) { *m = (struct macro){0}; }
                } else {
                    for (unsigned i = 0; !m && i < MACROS; ++i) {
                        if (!pp->macros[i].name[0]) { m = &pp->macros[i]; }
                    }
                    if (!m) {
                        pp->error = "macro table full";
                        goto fail;
                    }
                    *m = (struct macro){0};
                    tail = macro_parameters(m, tail);
                    if (!tail) { goto fail; }
                    value = horizontal(tail);
                    if (strlen(value) >= MACRO_VALUE) { goto fail; }
                    memcpy(m->name, arg, length);
                    m->name[length] = 0;
                    (void)strlcpy(m->value, value, sizeof(m->value));
                }
            } else if (enabled && command) {
                goto fail;
            }
#undef IS
        } else if (enabled && !expand(pp, p, end, &comment, 0)) {
            goto fail;
        }
        if (!append(pp, "\n", 1)) { goto fail; }
        p = end + (*end == '\n');
    }
    if (!levels && !comment) { return true; }
fail:
    if (!pp->error) { pp->error = "unsupported or malformed preprocessing directive"; }
    if (!pp->line) {
        pp->line = line + 1;
        printf("ucc: %s:%u: %s\n", path, pp->line, pp->error);
    }
    return false;
}

const char *ucc_preprocess(const char *path, const char *include_directory)
{
    static struct preprocessor pp;
    static char output[DEV_SOURCE_MAX + 1];
    size_t size;
    char *source = dev_source(path, DEV_SOURCE_MAX, &size);
    if (!source) { return NULL; }
    memset(&pp, 0, sizeof(pp));
    pp.output = output;
    pp.capacity = DEV_SOURCE_MAX;
    pp.directory = include_directory;
    bool ok = process(&pp, path, source, 0);
    output[pp.used] = 0;
    free(source);
    return ok ? output : NULL;
}
