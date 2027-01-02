/* The stream editor behind sed (task 622); see sed_engine.h. Self-contained
 * apart from the regex engine, so it builds for user programs and host
 * tests alike. */
#include "sed_engine.h"
#include <stdint.h>

void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);

enum outcome { CYCLE_END, CYCLE_DELETE, CYCLE_RESTART, CYCLE_QUIT, RUN_ERROR };

static void set_error(struct sed *s, const char *message, size_t at)
{
    size_t n = 0, limit = sizeof(s->error) - 24;
    while (message[n] && n < limit) {
        s->error[n] = message[n];
        ++n;
    }
    const char *tail = " at char ";
    for (size_t i = 0; tail[i]; ++i) { s->error[n++] = tail[i]; }
    char digits[20];
    size_t d = 0;
    ++at;
    do {
        digits[d++] = (char)('0' + at % 10);
        at /= 10;
    } while (at);
    while (d) { s->error[n++] = digits[--d]; }
    s->error[n] = 0;
}

/* Parsing --------------------------------------------------------------- */

struct parse {
    struct sed *s;
    const char *start, *p;
    int blocks[SED_DEPTH], depth;
};

static bool fail_at(struct parse *ps, const char *message)
{
    set_error(ps->s, message, (size_t)(ps->p - ps->start));
    return false;
}

static void blanks(struct parse *ps)
{
    while (*ps->p == ' ' || *ps->p == '\t') { ++ps->p; }
}

static bool store_text(struct parse *ps, const char *data, size_t bytes, unsigned *offset)
{
    struct sed *s = ps->s;
    if (bytes > SED_TEXT_BYTES - s->text_used) { return fail_at(ps, "script text too long"); }
    memcpy(s->text + s->text_used, data, bytes);
    *offset = s->text_used;
    s->text_used += (unsigned)bytes;
    return true;
}

static bool compile_regex(struct parse *ps, const char *pattern, bool icase, int *index)
{
    struct sed *s = ps->s;
    if (!pattern[0]) {
        *index = -1; /* the last regular expression used */
        return true;
    }
    if (s->regex_count == SED_REGEXES) { return fail_at(ps, "too many regular expressions"); }
    int flags = (s->flags & SED_EXTENDED ? REG_EXTENDED : 0) | (icase ? REG_ICASE : 0);
    int status = regcomp(&s->regexes[s->regex_count], pattern, flags);
    if (status) {
        char message[64];
        regerror(status, NULL, message, sizeof(message));
        return fail_at(ps, message);
    }
    *index = (int)s->regex_count++;
    return true;
}

/* Reads a regular expression up to the unescaped delimiter, which is
 * consumed. "\delimiter" stands for the delimiter itself; a bracket
 * expression may contain it unescaped. */
static bool read_regex(struct parse *ps, char delimiter, char *out, size_t capacity)
{
    size_t n = 0;
    for (;;) {
        char c = *ps->p;
        if (!c || c == '\n') { return fail_at(ps, "unterminated regular expression"); }
        if (n + 3 >= capacity) { return fail_at(ps, "regular expression too long"); }
        if (c == delimiter) {
            ++ps->p;
            break;
        }
        if (c == '\\' && ps->p[1]) {
            if (ps->p[1] == delimiter) {
                out[n++] = delimiter;
            } else if (ps->p[1] == 'n') {
                out[n++] = '\n';
            } else {
                out[n++] = '\\';
                out[n++] = ps->p[1];
            }
            ps->p += 2;
            continue;
        }
        if (c == '[') {
            const char *q = ps->p + 1;
            if (*q == '^') { ++q; }
            if (*q == ']') { ++q; }
            while (*q && *q != ']' && *q != '\n') {
                if (*q == '[' && (q[1] == ':' || q[1] == '.' || q[1] == '=')) {
                    char kind = q[1];
                    q += 2;
                    while (*q && *q != '\n' && !(q[0] == kind && q[1] == ']')) { ++q; }
                    if (*q == kind) { q += 2; }
                } else {
                    ++q;
                }
            }
            if (*q == ']') {
                size_t bytes = (size_t)(q + 1 - ps->p);
                if (n + bytes + 1 >= capacity) { return fail_at(ps, "regular expression too long"); }
                memcpy(out + n, ps->p, bytes);
                n += bytes;
                ps->p = q + 1;
                continue;
            }
        }
        out[n++] = c;
        ++ps->p;
    }
    out[n] = 0;
    return true;
}

static bool read_number(struct parse *ps, unsigned long *value)
{
    if (*ps->p < '0' || *ps->p > '9') { return false; }
    unsigned long n = 0;
    while (*ps->p >= '0' && *ps->p <= '9') {
        if (n > 100000000ul) { return fail_at(ps, "number too large"); }
        n = n * 10 + (unsigned long)(*ps->p++ - '0');
    }
    *value = n;
    return true;
}

static bool parse_address(struct parse *ps, struct sed_address *a)
{
    char c = *ps->p;
    if (c >= '0' && c <= '9') {
        if (!read_number(ps, &a->line)) { return false; }
        if (!a->line) { return fail_at(ps, "invalid line address 0"); }
        a->kind = 1;
    } else if (c == '$') {
        ++ps->p;
        a->kind = 2;
    } else if (c == '/' || c == '\\') {
        char delimiter = '/';
        if (c == '\\') {
            delimiter = ps->p[1];
            if (!delimiter || delimiter == '\n' || delimiter == '\\') { return fail_at(ps, "bad delimiter"); }
            ++ps->p;
        }
        ++ps->p;
        char pattern[1024];
        if (!read_regex(ps, delimiter, pattern, sizeof(pattern)) || !compile_regex(ps, pattern, false, &a->regex)) {
            return false;
        }
        a->kind = 3;
    }
    return true;
}

/* Text of a, i and c: the one-line GNU form or the POSIX "a\" form, with
 * backslash-newline continuing the text. */
static bool parse_text(struct parse *ps, struct sed_command *cmd)
{
    blanks(ps);
    if (ps->p[0] == '\\') {
        ++ps->p;
        if (*ps->p == '\n') { ++ps->p; }
    }
    char text[SED_LINE_BYTES];
    size_t n = 0;
    while (*ps->p && *ps->p != '\n') {
        char c = *ps->p++;
        if (c == '\\' && *ps->p) { c = *ps->p++; }
        if (n == sizeof(text)) { return fail_at(ps, "text too long"); }
        text[n++] = c;
    }
    cmd->text_bytes = (unsigned)n;
    return store_text(ps, text, n, &cmd->text);
}

static bool parse_label(struct parse *ps, struct sed_command *cmd, bool required)
{
    blanks(ps);
    const char *start = ps->p;
    while (*ps->p && *ps->p != '\n' && *ps->p != ';' && *ps->p != ' ' && *ps->p != '\t' &&
           (*ps->p != '}' || cmd->name == ':')) {
        ++ps->p;
    }
    if (required && ps->p == start) { return fail_at(ps, "missing label"); }
    cmd->text_bytes = (unsigned)(ps->p - start);
    return store_text(ps, start, cmd->text_bytes, &cmd->text);
}

static bool parse_substitute(struct parse *ps, struct sed_command *cmd)
{
    char delimiter = *ps->p;
    if (!delimiter || delimiter == '\n' || delimiter == '\\') { return fail_at(ps, "bad delimiter"); }
    ++ps->p;
    char pattern[1024], replacement[SED_LINE_BYTES];
    if (!read_regex(ps, delimiter, pattern, sizeof(pattern))) { return false; }
    size_t n = 0;
    for (;;) {
        char c = *ps->p;
        if (!c || c == '\n') { return fail_at(ps, "unterminated s command"); }
        if (n + 2 >= sizeof(replacement)) { return fail_at(ps, "replacement too long"); }
        ++ps->p;
        if (c == delimiter) { break; }
        if (c == '\\' && *ps->p) {
            char d = *ps->p++;
            if (d == delimiter && d != '&' && (d < '1' || d > '9')) {
                replacement[n++] = d;
            } else {
                replacement[n++] = '\\';
                replacement[n++] = d;
            }
            continue;
        }
        replacement[n++] = c;
    }
    bool icase = false;
    cmd->nth = 1;
    for (;;) {
        char c = *ps->p;
        unsigned long number;
        if (c == 'g') {
            cmd->global = true;
            ++ps->p;
        } else if (c == 'p') {
            cmd->print = true;
            ++ps->p;
        } else if (c == 'I' || c == 'i') {
            icase = true;
            ++ps->p;
        } else if (c >= '1' && c <= '9') {
            if (!read_number(ps, &number)) { return false; }
            cmd->nth = number > 100000 ? 100000 : (int)number;
        } else if (c == 'w') {
            return fail_at(ps, "the w flag is not supported");
        } else {
            break;
        }
    }
    cmd->text_bytes = (unsigned)n;
    return compile_regex(ps, pattern, icase, &cmd->regex) && store_text(ps, replacement, n, &cmd->text);
}

static bool read_y_part(struct parse *ps, char delimiter, unsigned char *out, size_t *count)
{
    size_t n = 0;
    for (;;) {
        char c = *ps->p;
        if (!c || c == '\n') { return fail_at(ps, "unterminated y command"); }
        ++ps->p;
        if (c == delimiter) { break; }
        if (c == '\\' && *ps->p) {
            char d = *ps->p++;
            c = d == 'n' ? '\n' : d;
        }
        if (n == 256) { return fail_at(ps, "y strings too long"); }
        out[n++] = (unsigned char)c;
    }
    *count = n;
    return true;
}

static bool parse_transliterate(struct parse *ps, struct sed_command *cmd)
{
    char delimiter = *ps->p;
    if (!delimiter || delimiter == '\n' || delimiter == '\\') { return fail_at(ps, "bad delimiter"); }
    ++ps->p;
    unsigned char from[256], to[256];
    size_t from_count, to_count;
    if (!read_y_part(ps, delimiter, from, &from_count) || !read_y_part(ps, delimiter, to, &to_count)) { return false; }
    if (from_count != to_count) { return fail_at(ps, "y strings differ in length"); }
    for (unsigned i = 0; i < 256; ++i) { cmd->map[i] = (unsigned char)i; }
    for (size_t i = 0; i < from_count; ++i) { cmd->map[from[i]] = to[i]; }
    return true;
}

static bool labels_equal(const struct sed *s, const struct sed_command *a, const struct sed_command *b)
{
    if (a->text_bytes != b->text_bytes) { return false; }
    for (unsigned i = 0; i < a->text_bytes; ++i) {
        if (s->text[a->text + i] != s->text[b->text + i]) { return false; }
    }
    return true;
}

bool sed_compile(struct sed *s, const char *script, int flags)
{
    s->count = 0;
    s->regex_count = 0;
    s->text_used = 0;
    s->flags = flags;
    s->error[0] = 0;
    struct parse ps = {.s = s, .start = script, .p = script};
    for (;;) {
        while (*ps.p == ' ' || *ps.p == '\t' || *ps.p == '\n' || *ps.p == ';') { ++ps.p; }
        if (!*ps.p) { break; }
        if (*ps.p == '#') {
            while (*ps.p && *ps.p != '\n') { ++ps.p; }
            continue;
        }
        if (s->count == SED_COMMANDS) { return fail_at(&ps, "too many commands"); }
        struct sed_command *cmd = &s->commands[s->count];
        memset(cmd, 0, sizeof(*cmd));
        cmd->regex = -1;
        if (!parse_address(&ps, &cmd->first)) { return false; }
        if (cmd->first.kind && *ps.p == ',') {
            ++ps.p;
            if (!parse_address(&ps, &cmd->second)) { return false; }
            if (!cmd->second.kind) { return fail_at(&ps, "unexpected ,"); }
        }
        blanks(&ps);
        while (*ps.p == '!') {
            cmd->negate = true;
            ++ps.p;
            blanks(&ps);
        }
        cmd->name = *ps.p;
        if (!cmd->name) { return fail_at(&ps, "missing command"); }
        ++ps.p;
        bool ok = true, check_end = true;
        switch (cmd->name) {
            case '{':
                if (ps.depth == SED_DEPTH) { return fail_at(&ps, "blocks nested too deeply"); }
                ps.blocks[ps.depth++] = (int)s->count;
                check_end = false; /* a command may follow at once */
                break;
            case '}':
                if (cmd->first.kind || cmd->negate) { return fail_at(&ps, "} takes no address"); }
                if (!ps.depth) { return fail_at(&ps, "unexpected }"); }
                s->commands[ps.blocks[--ps.depth]].target = (int)s->count;
                break;
            case '=':
            case 'd':
            case 'D':
            case 'p':
            case 'P':
            case 'n':
            case 'N':
            case 'q':
            case 'h':
            case 'H':
            case 'g':
            case 'G':
            case 'x': break;
            case 'a':
            case 'i':
            case 'c':
                ok = parse_text(&ps, cmd);
                check_end = false;
                break;
            case ':':
                if (cmd->first.kind) { return fail_at(&ps, ": takes no address"); }
                ok = parse_label(&ps, cmd, true);
                break;
            case 'b':
            case 't': ok = parse_label(&ps, cmd, false); break;
            case 's': ok = parse_substitute(&ps, cmd); break;
            case 'y': ok = parse_transliterate(&ps, cmd); break;
            default: --ps.p; return fail_at(&ps, "unknown command");
        }
        if (!ok) { return false; }
        if (check_end) {
            blanks(&ps);
            if (*ps.p && *ps.p != '\n' && *ps.p != ';' && *ps.p != '}' && *ps.p != '#') {
                return fail_at(&ps, "extra characters after command");
            }
        }
        ++s->count;
    }
    if (ps.depth) { return fail_at(&ps, "unmatched {"); }
    for (unsigned i = 0; i < s->count; ++i) {
        struct sed_command *cmd = &s->commands[i];
        if (cmd->name != 'b' && cmd->name != 't') { continue; }
        cmd->target = (int)s->count;
        if (!cmd->text_bytes) { continue; }
        bool found = false;
        for (unsigned j = 0; j < s->count && !found; ++j) {
            if (s->commands[j].name == ':' && labels_equal(s, &s->commands[j], cmd)) {
                cmd->target = (int)j;
                found = true;
            }
        }
        if (!found) {
            ps.p = ps.start;
            return fail_at(&ps, "undefined label");
        }
    }
    return true;
}

void sed_free(struct sed *s)
{
    for (unsigned i = 0; i < s->regex_count; ++i) { regfree(&s->regexes[i]); }
    s->regex_count = 0;
}

/* Execution ------------------------------------------------------------ */

static const char *first_newline(const char *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (data[i] == '\n') { return data + i; }
    }
    return NULL;
}

static bool emit(struct sed *s, const char *data, size_t bytes)
{
    if (s->failure) { return false; }
    if (bytes && !s->write(s->context, data, bytes)) {
        s->failure = 1;
        return false;
    }
    return true;
}
static bool emit_line(struct sed *s, const char *data, size_t bytes)
{ return emit(s, data, bytes) && emit(s, "\n", 1); }

static void fetch(struct sed *s)
{
    s->have_next = false;
    if (s->input_done) { return; }
    size_t bytes = 0;
    int status = s->read(s->context, s->next, &bytes);
    if (status < 0) { s->failure = 1; }
    if (status <= 0 || bytes > SED_LINE_BYTES) {
        if (status > 0) { s->failure = 2; }
        s->input_done = true;
        return;
    }
    s->next_bytes = bytes;
    s->have_next = true;
}

/* Loads the next input line into the pattern space, or appends it after a
 * newline. False when there is no next line. */
static bool load_line(struct sed *s, bool append)
{
    if (!s->have_next) { return false; }
    size_t at = append ? s->space_bytes + 1 : 0;
    if (at + s->next_bytes > SED_SPACE_BYTES) {
        set_error(s, "pattern space overflow", (size_t)s->line);
        s->failure = 2;
        return false;
    }
    if (append) { s->space[s->space_bytes] = '\n'; }
    memcpy(s->space + at, s->next, s->next_bytes);
    s->space_bytes = at + s->next_bytes;
    s->space[s->space_bytes] = 0;
    ++s->line;
    s->replaced = false;
    fetch(s);
    return true;
}

static regex_t *resolve(struct sed *s, int index)
{
    if (index < 0) { index = s->last_regex; }
    if (index < 0) {
        set_error(s, "no previous regular expression", 0);
        s->failure = 2;
        return NULL;
    }
    s->last_regex = index;
    return &s->regexes[index];
}

static bool address_match(struct sed *s, const struct sed_address *a)
{
    if (a->kind == 1) { return s->line == a->line; }
    if (a->kind == 2) { return !s->have_next; }
    regex_t *re = resolve(s, a->regex);
    return re && !regexec(re, s->space, 0, NULL, 0);
}

static bool selected(struct sed *s, struct sed_command *c)
{
    bool hit;
    if (!c->first.kind) {
        hit = true;
    } else if (!c->second.kind) {
        hit = address_match(s, &c->first);
    } else if (c->active) {
        hit = true;
        if (c->second.kind == 1 ? s->line >= c->second.line : address_match(s, &c->second)) { c->active = false; }
    } else if (address_match(s, &c->first)) {
        hit = true;
        c->active = !(c->second.kind == 1 && c->second.line <= s->line);
    } else {
        hit = false;
    }
    return hit != c->negate;
}

static bool put(struct sed *s, char *out, size_t *used, const char *data, size_t bytes)
{
    if (bytes > SED_SPACE_BYTES - *used) {
        set_error(s, "pattern space overflow", (size_t)s->line);
        s->failure = 2;
        return false;
    }
    memcpy(out + *used, data, bytes);
    *used += bytes;
    return true;
}

static bool substitute(struct sed *s, const struct sed_command *cmd)
{
    regex_t *re = resolve(s, cmd->regex);
    if (!re) { return false; }
    static char out[SED_SPACE_BYTES + 1];
    const char *ps = s->space, *rep = s->text + cmd->text;
    size_t len = s->space_bytes, used = 0, at = 0, previous_end = 0;
    bool done = false, have_previous = false;
    int count = 0;
    regmatch_t m[10];
    while (at <= len) {
        if (regexec(re, ps + at, 10, m, at ? REG_NOTBOL : 0)) { break; }
        size_t so = at + (size_t)m[0].rm_so, eo = at + (size_t)m[0].rm_eo;
        /* An empty match right after the previous match is not a new one. */
        if (so == eo && have_previous && so == previous_end) {
            if (so >= len) { break; }
            if (!put(s, out, &used, ps + at, so - at + 1)) { return false; }
            at = so + 1;
            continue;
        }
        if (!put(s, out, &used, ps + at, so - at)) { return false; }
        if (++count >= cmd->nth) {
            for (unsigned i = 0; i < cmd->text_bytes; ++i) {
                char c = rep[i];
                bool ok;
                if (c == '&') {
                    ok = put(s, out, &used, ps + so, eo - so);
                } else if (c == '\\' && i + 1 < cmd->text_bytes) {
                    char d = rep[++i];
                    if (d >= '1' && d <= '9') {
                        const regmatch_t *g = &m[d - '0'];
                        ok = g->rm_so < 0 || put(s, out, &used, ps + at + g->rm_so, (size_t)(g->rm_eo - g->rm_so));
                    } else {
                        char literal = d == 'n' ? '\n' : d;
                        ok = put(s, out, &used, &literal, 1);
                    }
                } else {
                    ok = put(s, out, &used, &c, 1);
                }
                if (!ok) { return false; }
            }
            done = true;
        } else if (!put(s, out, &used, ps + so, eo - so)) {
            return false;
        }
        have_previous = true;
        previous_end = eo;
        if (so == eo) {
            if (so < len && !put(s, out, &used, ps + so, 1)) { return false; }
            at = so + 1;
        } else {
            at = eo;
        }
        if (done && !cmd->global) { break; }
    }
    if (!done) { return true; }
    if (at < len && !put(s, out, &used, ps + at, len - at)) { return false; }
    memcpy(s->space, out, used);
    s->space_bytes = used;
    s->space[used] = 0;
    s->replaced = true;
    return !cmd->print || emit_line(s, s->space, s->space_bytes);
}

/* Appends "\n" and other to target (pattern or hold space). */
static bool join(struct sed *s, char *target, size_t *bytes, const char *other, size_t other_bytes)
{
    if (*bytes + 1 + other_bytes > SED_SPACE_BYTES) {
        set_error(s, "pattern space overflow", (size_t)s->line);
        s->failure = 2;
        return false;
    }
    target[*bytes] = '\n';
    memmove(target + *bytes + 1, other, other_bytes);
    *bytes += 1 + other_bytes;
    target[*bytes] = 0;
    return true;
}

static bool flush_appends(struct sed *s)
{
    for (unsigned i = 0; i < s->append_count; ++i) {
        const struct sed_command *cmd = &s->commands[s->appends[i]];
        if (!emit_line(s, s->text + cmd->text, cmd->text_bytes)) { return false; }
    }
    s->append_count = 0;
    return true;
}

static enum outcome execute(struct sed *s)
{
    bool quiet = (s->flags & SED_QUIET) != 0;
    unsigned pc = 0;
    while (pc < s->count) {
        struct sed_command *cmd = &s->commands[pc];
        if (s->step_limit && ++s->steps > s->step_limit) {
            set_error(s, "step limit reached", (size_t)s->line);
            s->failure = 2;
            return RUN_ERROR;
        }
        if (cmd->name == '}' || cmd->name == ':') {
            ++pc;
            continue;
        }
        bool hit = selected(s, cmd);
        if (s->failure) { return RUN_ERROR; }
        if (!hit) {
            pc = cmd->name == '{' ? (unsigned)cmd->target + 1 : pc + 1;
            continue;
        }
        const char *newline;
        char digits[24];
        size_t n = 0;
        unsigned long line;
        switch (cmd->name) {
            case '{': break;
            case '=':
                line = s->line;
                do {
                    digits[sizeof(digits) - 1 - n++] = (char)('0' + line % 10);
                    line /= 10;
                } while (line);
                if (!emit_line(s, digits + sizeof(digits) - n, n)) { return RUN_ERROR; }
                break;
            case 'a':
                if (s->append_count < SED_COMMANDS) { s->appends[s->append_count++] = pc; }
                break;
            case 'i':
                if (!emit_line(s, s->text + cmd->text, cmd->text_bytes)) { return RUN_ERROR; }
                break;
            case 'c':
                if ((!cmd->second.kind || !cmd->active) && !emit_line(s, s->text + cmd->text, cmd->text_bytes)) {
                    return RUN_ERROR;
                }
                return CYCLE_DELETE;
            case 'd': return CYCLE_DELETE;
            case 'D':
                newline = first_newline(s->space, s->space_bytes);
                if (!newline) { return CYCLE_DELETE; }
                n = (size_t)(newline - s->space) + 1;
                memmove(s->space, s->space + n, s->space_bytes - n);
                s->space_bytes -= n;
                s->space[s->space_bytes] = 0;
                return CYCLE_RESTART;
            case 'p':
                if (!emit_line(s, s->space, s->space_bytes)) { return RUN_ERROR; }
                break;
            case 'P':
                newline = first_newline(s->space, s->space_bytes);
                if (!emit_line(s, s->space, newline ? (size_t)(newline - s->space) : s->space_bytes)) {
                    return RUN_ERROR;
                }
                break;
            case 'n':
                if (!s->have_next) { return CYCLE_QUIT; }
                if ((!quiet && !emit_line(s, s->space, s->space_bytes)) || !flush_appends(s) || !load_line(s, false)) {
                    return RUN_ERROR;
                }
                break;
            case 'N':
                if (!s->have_next) { return CYCLE_QUIT; }
                if (!flush_appends(s) || !load_line(s, true)) { return RUN_ERROR; }
                break;
            case 'q': return CYCLE_QUIT;
            case 'h':
                memcpy(s->hold, s->space, s->space_bytes + 1);
                s->hold_bytes = s->space_bytes;
                break;
            case 'H':
                if (!join(s, s->hold, &s->hold_bytes, s->space, s->space_bytes)) { return RUN_ERROR; }
                break;
            case 'g':
                memcpy(s->space, s->hold, s->hold_bytes + 1);
                s->space_bytes = s->hold_bytes;
                s->space[s->space_bytes] = 0;
                break;
            case 'G':
                if (!join(s, s->space, &s->space_bytes, s->hold, s->hold_bytes)) { return RUN_ERROR; }
                break;
            case 'x': {
                static char swap[SED_SPACE_BYTES + 1];
                size_t bytes = s->space_bytes;
                memcpy(swap, s->space, bytes + 1);
                memcpy(s->space, s->hold, s->hold_bytes + 1);
                s->space_bytes = s->hold_bytes;
                s->space[s->space_bytes] = 0;
                memcpy(s->hold, swap, bytes + 1);
                s->hold_bytes = bytes;
                s->hold[bytes] = 0;
                break;
            }
            case 'b': pc = (unsigned)cmd->target; continue;
            case 't':
                if (s->replaced) {
                    s->replaced = false;
                    pc = (unsigned)cmd->target;
                    continue;
                }
                break;
            case 's':
                if (!substitute(s, cmd)) { return RUN_ERROR; }
                break;
            case 'y':
                for (size_t i = 0; i < s->space_bytes; ++i) {
                    s->space[i] = (char)cmd->map[(unsigned char)s->space[i]];
                }
                break;
            default: break;
        }
        ++pc;
    }
    return CYCLE_END;
}

int sed_run(struct sed *s, sed_read read, sed_write write, void *context)
{
    s->read = read;
    s->write = write;
    s->context = context;
    s->line = 0;
    s->have_next = s->input_done = s->replaced = false;
    s->failure = 0;
    s->space_bytes = s->hold_bytes = 0;
    s->space[0] = s->hold[0] = 0;
    s->append_count = 0;
    s->last_regex = -1;
    s->steps = 0;
    for (unsigned i = 0; i < s->count; ++i) { s->commands[i].active = false; }
    fetch(s);
    bool restart = false, quiet = (s->flags & SED_QUIET) != 0;
    while (!s->failure) {
        if (!restart && !load_line(s, false)) { break; }
        restart = false;
        enum outcome result = execute(s);
        if (result == RUN_ERROR) { break; }
        if ((result == CYCLE_END || result == CYCLE_QUIT) && !quiet && !emit_line(s, s->space, s->space_bytes)) {
            break;
        }
        if (!flush_appends(s) || result == CYCLE_QUIT) { break; }
        restart = result == CYCLE_RESTART;
    }
    return s->failure;
}
