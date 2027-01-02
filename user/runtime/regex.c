/* POSIX regular expressions (task 631); see regex.h for the semantics.
 *
 * regcomp parses the pattern into a tree and compiles it into a program for a
 * backtracking machine. regexec tries each start position in turn and, at the
 * first one that matches, explores every path to find the longest match.
 * Without back-references, the future of a path depends only on its program
 * counter and text position, so a visited-state bitmap bounds the work to
 * (program size) x (text length) for the whole call. Back-references make the
 * future depend on the captures, so those programs run without the bitmap
 * under a step budget, and exceeding it returns REG_ESPACE.
 *
 * The file needs only malloc, calloc, free, memcpy and memset, so it builds
 * for every user-space target and for host tests. */
#include "regex.h"
#include <stdbool.h>
#include <stdint.h>

void *malloc(size_t);
void *calloc(size_t, size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);

enum { MAX_NODES = 1024, MAX_CODE = 2048, MAX_SETS = 64, MAX_GROUPS = 64, MAX_DEPTH = 64 };
enum { STEP_BUDGET = 50000000, UNBOUNDED = -1, SMALL_BYTES = 32768 };
#define MAX_STACK_BYTES ((size_t)64 << 20)

/* Zeroed buffers. The OurOS user allocator serves objects of at most 64 KiB,
 * so larger ones (the visited bitmap of a long line, a deep backtracking
 * stack) are anonymous page mappings there. Hosted builds use calloc. */
#if __STDC_HOSTED__
static void *buffer_alloc(size_t bytes) { return calloc(bytes ? bytes : 1, 1); }
static void buffer_free(void *p, size_t bytes)
{
    (void)bytes;
    free(p);
}
#else
#include "user.h"
static size_t pages_of(size_t bytes) { return (bytes + 4095) & ~(size_t)4095; }
static void *buffer_alloc(size_t bytes)
{
    if (bytes <= SMALL_BYTES) { return calloc(bytes ? bytes : 1, 1); }
    int64_t at = uos_mmap(0, pages_of(bytes), UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    return at < 0 ? NULL : (void *)(uintptr_t)at;
}
static void buffer_free(void *p, size_t bytes)
{
    if (!p) { return; }
    if (bytes <= SMALL_BYTES) {
        free(p);
    } else {
        (void)uos_munmap(p, pages_of(bytes));
    }
}
#endif

enum kind { N_EMPTY, N_CHAR, N_ANY, N_SET, N_BOL, N_EOL, N_BREF, N_CAT, N_ALT, N_REP, N_GROUP };
struct node {
    unsigned char kind, ch;
    unsigned short set;
    int child, next, min, max, group;
};

enum op { O_CHAR, O_ANY, O_SET, O_SPLIT, O_JMP, O_SAVE, O_BOL, O_EOL, O_BREF, O_LOOPSET, O_LOOPCHK, O_MATCH };
struct inst {
    unsigned char op, ch;
    unsigned short arg;
    int x, y;
};

struct program {
    size_t bytes;
    int count, nsub, nregs, flags;
    bool backrefs, anchored;
    struct inst *code;
    unsigned char (*sets)[32];
};

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* Parsing ------------------------------------------------------------- */

struct parser {
    const unsigned char *at;
    int flags, error, groups, depth, count, set_count;
    bool backrefs, closed[MAX_GROUPS + 1];
    struct node *nodes;
    unsigned char (*sets)[32];
};

static bool ere(const struct parser *p) { return (p->flags & REG_EXTENDED) != 0; }
static void fail(struct parser *p, int error)
{
    if (!p->error) { p->error = error; }
}
static int node(struct parser *p, enum kind kind)
{
    if (p->error) { return -1; }
    if (p->count == MAX_NODES) {
        fail(p, REG_ESPACE);
        return -1;
    }
    int id = p->count++;
    p->nodes[id] = (struct node){.kind = (unsigned char)kind, .child = -1, .next = -1};
    return id;
}
static int literal(struct parser *p, int ch)
{
    int id = node(p, N_CHAR);
    if (id >= 0) { p->nodes[id].ch = (unsigned char)(p->flags & REG_ICASE ? lower(ch) : ch); }
    return id;
}

static bool in_class(const char *name, size_t length, int c)
{
    static const struct {
        const char *name;
        int kind;
    } classes[] = {{"alpha", 0}, {"digit", 1}, {"alnum", 2}, {"upper", 3}, {"lower", 4},  {"space", 5},
                   {"blank", 6}, {"punct", 7}, {"print", 8}, {"graph", 9}, {"cntrl", 10}, {"xdigit", 11}};
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        const char *n = classes[i].name;
        size_t j = 0;
        while (j < length && n[j] && n[j] == name[j]) { ++j; }
        if (j != length || n[j]) { continue; }
        bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'), digit = c >= '0' && c <= '9';
        switch (classes[i].kind) {
            case 0: return alpha;
            case 1: return digit;
            case 2: return alpha || digit;
            case 3: return c >= 'A' && c <= 'Z';
            case 4: return c >= 'a' && c <= 'z';
            case 5: return c == ' ' || (c >= '\t' && c <= '\r');
            case 6: return c == ' ' || c == '\t';
            case 7: return c > ' ' && c < 127 && !alpha && !digit;
            case 8: return c >= ' ' && c < 127;
            case 9: return c > ' ' && c < 127;
            case 10: return c < ' ' || c == 127;
            default: return digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        }
    }
    return false;
}
static bool class_known(const char *name, size_t length)
{
    static const char *const names[] = {"alpha", "digit", "alnum", "upper", "lower", "space",
                                        "blank", "punct", "print", "graph", "cntrl", "xdigit"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        size_t j = 0;
        while (j < length && names[i][j] && names[i][j] == name[j]) { ++j; }
        if (j == length && !names[i][j]) { return true; }
    }
    return false;
}

static void set_bit(unsigned char *bits, int c) { bits[c >> 3] |= (unsigned char)(1u << (c & 7)); }

/* A [.x.] or [=x=] element: one byte, returned; -1 on error. */
static int bracket_symbol(struct parser *p, unsigned char kind)
{
    const unsigned char *start = p->at;
    int symbol = *p->at;
    if (!symbol) {
        fail(p, REG_EBRACK);
        return -1;
    }
    ++p->at;
    if (p->at[0] != kind || p->at[1] != ']') {
        p->at = start;
        fail(p, p->at[0] ? REG_ECOLLATE : REG_EBRACK);
        return -1;
    }
    p->at += 2;
    return symbol;
}

static int bracket(struct parser *p)
{
    if (p->set_count == MAX_SETS) {
        fail(p, REG_ESPACE);
        return -1;
    }
    unsigned char bits[32] = {0};
    bool negate = false, first = true;
    if (*p->at == '^') {
        negate = true;
        ++p->at;
    }
    for (;;) {
        int c = *p->at;
        if (!c) {
            fail(p, REG_EBRACK);
            return -1;
        }
        if (c == ']' && !first) {
            ++p->at;
            break;
        }
        first = false;
        int low;
        if (c == '[' && p->at[1] == ':') {
            const char *name = (const char *)p->at + 2;
            size_t length = 0;
            while (name[length] && !(name[length] == ':' && name[length + 1] == ']')) { ++length; }
            if (!name[length]) {
                fail(p, REG_EBRACK);
                return -1;
            }
            if (!class_known(name, length)) {
                fail(p, REG_ECTYPE);
                return -1;
            }
            for (int ch = 1; ch < 256; ++ch) {
                if (in_class(name, length, ch)) { set_bit(bits, ch); }
            }
            p->at = (const unsigned char *)name + length + 2;
            continue;
        }
        if (c == '[' && (p->at[1] == '=' || p->at[1] == '.')) {
            unsigned char kind = p->at[1];
            p->at += 2;
            low = bracket_symbol(p, kind);
            if (low < 0) { return -1; }
            if (kind == '=') {
                set_bit(bits, low);
                continue;
            }
        } else {
            low = c;
            ++p->at;
        }
        if (p->at[0] == '-' && p->at[1] && p->at[1] != ']') {
            int high;
            p->at += 1;
            if (p->at[0] == '[' && p->at[1] == '.') {
                p->at += 2;
                high = bracket_symbol(p, '.');
                if (high < 0) { return -1; }
            } else {
                high = *p->at++;
            }
            if (high < low) {
                fail(p, REG_ERANGE);
                return -1;
            }
            for (int ch = low; ch <= high; ++ch) { set_bit(bits, ch); }
        } else {
            set_bit(bits, low);
        }
    }
    if (p->flags & REG_ICASE) {
        for (int ch = 'A'; ch <= 'Z'; ++ch) {
            bool either = (bits[ch >> 3] >> (ch & 7) & 1) || (bits[lower(ch) >> 3] >> (lower(ch) & 7) & 1);
            if (either) {
                set_bit(bits, ch);
                set_bit(bits, lower(ch));
            }
        }
    }
    if (negate) {
        for (int i = 0; i < 32; ++i) { bits[i] = (unsigned char)~bits[i]; }
        if (p->flags & REG_NEWLINE) { bits['\n' >> 3] &= (unsigned char)~(1u << ('\n' & 7)); }
    }
    bits[0] &= 0xfe; /* NUL ends the text */
    int id = node(p, N_SET);
    if (id < 0) { return -1; }
    memcpy(p->sets[p->set_count], bits, 32);
    p->nodes[id].set = (unsigned short)p->set_count++;
    return id;
}

static int alternation(struct parser *);

/* Is the parser at the end of a concatenation: the pattern's end, an
 * alternation bar or the close of an open group? */
static bool at_cat_end(const struct parser *p)
{
    const unsigned char *s = p->at;
    if (!*s) { return true; }
    if (ere(p)) { return *s == '|' || (*s == ')' && p->depth > 0); }
    return s[0] == '\\' && (s[1] == '|' || (s[1] == ')' && p->depth > 0));
}

static int group(struct parser *p)
{
    if (++p->depth > MAX_DEPTH || p->groups == MAX_GROUPS) {
        fail(p, REG_ESPACE);
        return -1;
    }
    int number = ++p->groups, id = node(p, N_GROUP);
    if (id < 0) { return -1; }
    p->nodes[id].group = number;
    p->nodes[id].child = alternation(p);
    if (p->error) { return -1; }
    bool closed = ere(p) ? *p->at == ')' : p->at[0] == '\\' && p->at[1] == ')';
    if (!closed) {
        fail(p, REG_EPAREN);
        return -1;
    }
    p->at += ere(p) ? 1 : 2;
    --p->depth;
    p->closed[number] = true;
    return id;
}

static int escape(struct parser *p)
{
    int c = *p->at;
    if (!c) {
        fail(p, REG_EESCAPE);
        return -1;
    }
    ++p->at;
    if (c >= '1' && c <= '9') {
        if (c - '0' > p->groups || !p->closed[c - '0']) {
            fail(p, REG_ESUBREG);
            return -1;
        }
        int id = node(p, N_BREF);
        if (id >= 0) { p->nodes[id].group = c - '0'; }
        p->backrefs = true;
        return id;
    }
    if (c == ')' && !ere(p)) {
        fail(p, REG_EPAREN);
        return -1;
    }
    if (c == 'n') { return literal(p, '\n'); }
    if (c == 't') { return literal(p, '\t'); }
    return literal(p, c);
}

/* One atom, or -2 when the next character is not an atom here. */
static int atom(struct parser *p, bool first)
{
    int c = *p->at;
    if (ere(p)) {
        if (c == '(') {
            ++p->at;
            return group(p);
        }
        if (c == '^') {
            ++p->at;
            return node(p, N_BOL);
        }
        if (c == '$') {
            ++p->at;
            return node(p, N_EOL);
        }
    } else {
        if (c == '\\' && p->at[1] == '(') {
            p->at += 2;
            return group(p);
        }
        if (c == '^' && first) {
            ++p->at;
            return node(p, N_BOL);
        }
        if (c == '$') {
            ++p->at;
            if (at_cat_end(p)) { return node(p, N_EOL); }
            return literal(p, '$');
        }
    }
    if (c == '.') {
        ++p->at;
        return node(p, N_ANY);
    }
    if (c == '[') {
        ++p->at;
        return bracket(p);
    }
    if (c == '\\') {
        ++p->at;
        return escape(p);
    }
    ++p->at;
    return literal(p, c);
}

static bool read_number(struct parser *p, int *value)
{
    if (*p->at < '0' || *p->at > '9') { return false; }
    int n = 0;
    while (*p->at >= '0' && *p->at <= '9') {
        n = n * 10 + (*p->at++ - '0');
        if (n > RE_DUP_MAX) { n = RE_DUP_MAX + 1; }
    }
    *value = n;
    return true;
}

/* An interval after "{" (ERE) or "\{" (BRE). */
static bool interval(struct parser *p, int *min, int *max)
{
    if (!read_number(p, min)) {
        fail(p, *p->at ? REG_BADBR : REG_EBRACE);
        return false;
    }
    *max = *min;
    if (*p->at == ',') {
        ++p->at;
        if (!read_number(p, max)) { *max = UNBOUNDED; }
    }
    bool closed = ere(p) ? *p->at == '}' : p->at[0] == '\\' && p->at[1] == '}';
    if (!closed) {
        fail(p, *p->at ? REG_BADBR : REG_EBRACE);
        return false;
    }
    p->at += ere(p) ? 1 : 2;
    if (*min > RE_DUP_MAX || *max > RE_DUP_MAX || (*max != UNBOUNDED && *max < *min)) {
        fail(p, REG_BADBR);
        return false;
    }
    return true;
}

/* A repetition operator at the parser, with its bounds; false if none. */
static bool repetition(struct parser *p, int *min, int *max)
{
    const unsigned char *s = p->at;
    if (*s == '*') {
        ++p->at;
        *min = 0;
        *max = UNBOUNDED;
        return true;
    }
    if (ere(p)) {
        if (*s == '+' || *s == '?') {
            ++p->at;
            *min = *s == '+';
            *max = *s == '+' ? UNBOUNDED : 1;
            return true;
        }
        if (*s == '{' && s[1] >= '0' && s[1] <= '9') {
            ++p->at;
            return interval(p, min, max);
        }
        return false;
    }
    if (s[0] == '\\' && (s[1] == '+' || s[1] == '?')) {
        p->at += 2;
        *min = s[1] == '+';
        *max = s[1] == '+' ? UNBOUNDED : 1;
        return true;
    }
    if (s[0] == '\\' && s[1] == '{') {
        p->at += 2;
        return interval(p, min, max);
    }
    return false;
}

static int concatenation(struct parser *p)
{
    int list = node(p, N_CAT), last = -1;
    bool first = true;
    while (!p->error && !at_cat_end(p)) {
        int item;
        /* A repetition operator with nothing before it is a literal. */
        if (first && *p->at == '*') {
            ++p->at;
            item = literal(p, '*');
        } else {
            item = atom(p, first);
        }
        bool anchor = item >= 0 && p->nodes[item].kind == N_BOL && !ere(p);
        first = anchor; /* BRE: "*" after a leading "^" is literal too */
        int min, max;
        while (item >= 0 && !anchor && !p->error && repetition(p, &min, &max)) {
            int rep = node(p, N_REP);
            if (rep < 0) { break; }
            p->nodes[rep].child = item;
            p->nodes[rep].min = min;
            p->nodes[rep].max = max;
            item = rep;
        }
        if (p->error || item < 0) { break; }
        if (last < 0) {
            p->nodes[list].child = item;
        } else {
            p->nodes[last].next = item;
        }
        last = item;
    }
    return p->error ? -1 : list;
}

static int alternation(struct parser *p)
{
    int list = node(p, N_ALT), last = -1;
    for (;;) {
        int item = concatenation(p);
        if (item < 0) { return -1; }
        if (last < 0) {
            p->nodes[list].child = item;
        } else {
            p->nodes[last].next = item;
        }
        last = item;
        if (ere(p) && *p->at == '|') {
            ++p->at;
        } else if (!ere(p) && p->at[0] == '\\' && p->at[1] == '|') {
            p->at += 2;
        } else {
            return list;
        }
    }
}

/* Code generation ------------------------------------------------------ */

struct generator {
    const struct node *nodes;
    struct inst *code;
    int count, loops, error;
};

static int emit(struct generator *g, enum op op)
{
    if (g->error) { return 0; }
    if (g->count == MAX_CODE) {
        g->error = REG_ESPACE;
        return 0;
    }
    int id = g->count++;
    g->code[id] = (struct inst){.op = (unsigned char)op};
    return id;
}

static bool cannot_be_empty(const struct node *n) { return n->kind == N_CHAR || n->kind == N_ANY || n->kind == N_SET; }

static void generate(struct generator *g, int id);

static void loop(struct generator *g, const struct node *n)
{
    const struct node *child = &g->nodes[n->child];
    for (int i = 0; i < n->min; ++i) { generate(g, n->child); }
    if (n->max != UNBOUNDED) {
        int patches = -1;
        for (int i = n->min; i < n->max && !g->error; ++i) {
            int split = emit(g, O_SPLIT);
            g->code[split].x = g->count;
            g->code[split].y = patches;
            patches = split;
            generate(g, n->child);
        }
        while (patches >= 0 && !g->error) {
            int previous = g->code[patches].y;
            g->code[patches].y = g->count;
            patches = previous;
        }
        return;
    }
    if (cannot_be_empty(child)) {
        int split = emit(g, O_SPLIT);
        g->code[split].x = g->count;
        generate(g, n->child);
        int jump = emit(g, O_JMP);
        g->code[jump].x = split;
        g->code[split].y = g->count;
        return;
    }
    /* The first iteration may be empty; later ones must consume text, so the
     * loop ends and a repeated group keeps its last non-empty iteration. */
    int skip = -1;
    if (!n->min) {
        skip = emit(g, O_SPLIT);
        g->code[skip].x = g->count;
        generate(g, n->child);
    }
    int reg = g->loops++;
    int split = emit(g, O_SPLIT);
    g->code[split].x = g->count;
    int set = emit(g, O_LOOPSET);
    g->code[set].arg = (unsigned short)reg;
    generate(g, n->child);
    int check = emit(g, O_LOOPCHK);
    g->code[check].arg = (unsigned short)reg;
    int jump = emit(g, O_JMP);
    g->code[jump].x = split;
    g->code[split].y = g->count;
    if (skip >= 0) { g->code[skip].y = g->count; }
}

static void generate(struct generator *g, int id)
{
    if (g->error) { return; }
    const struct node *n = &g->nodes[id];
    int at;
    switch (n->kind) {
        case N_EMPTY: break;
        case N_CHAR:
            at = emit(g, O_CHAR);
            g->code[at].ch = n->ch;
            break;
        case N_ANY: emit(g, O_ANY); break;
        case N_SET:
            at = emit(g, O_SET);
            g->code[at].arg = n->set;
            break;
        case N_BOL: emit(g, O_BOL); break;
        case N_EOL: emit(g, O_EOL); break;
        case N_BREF:
            at = emit(g, O_BREF);
            g->code[at].arg = (unsigned short)n->group;
            break;
        case N_CAT:
            for (int item = n->child; item >= 0 && !g->error; item = g->nodes[item].next) { generate(g, item); }
            break;
        case N_ALT: {
            int patches = -1;
            for (int item = n->child; item >= 0 && !g->error; item = g->nodes[item].next) {
                if (g->nodes[item].next < 0) {
                    generate(g, item);
                    break;
                }
                int split = emit(g, O_SPLIT);
                g->code[split].x = g->count;
                generate(g, item);
                int jump = emit(g, O_JMP);
                g->code[jump].x = patches;
                patches = jump;
                g->code[split].y = g->count;
            }
            while (patches >= 0 && !g->error) {
                int previous = g->code[patches].x;
                g->code[patches].x = g->count;
                patches = previous;
            }
            break;
        }
        case N_REP: loop(g, n); break;
        case N_GROUP:
            at = emit(g, O_SAVE);
            g->code[at].arg = (unsigned short)(2 * n->group);
            generate(g, n->child);
            at = emit(g, O_SAVE);
            g->code[at].arg = (unsigned short)(2 * n->group + 1);
            break;
        default: g->error = REG_BADPAT; break;
    }
}

int regcomp(regex_t *regex, const char *pattern, int flags)
{
    if (!regex || !pattern) { return REG_BADPAT; }
    *regex = (regex_t){0};
    struct parser p = {.at = (const unsigned char *)pattern, .flags = flags};
    struct generator g = {0};
    p.nodes = buffer_alloc(MAX_NODES * sizeof(*p.nodes));
    p.sets = buffer_alloc(MAX_SETS * sizeof(*p.sets));
    g.code = buffer_alloc(MAX_CODE * sizeof(*g.code));
    int status = REG_ESPACE;
    if (p.nodes && p.sets && g.code) {
        int root = alternation(&p);
        if (!p.error && *p.at) { fail(&p, ere(&p) ? REG_BADPAT : REG_EPAREN); }
        status = p.error;
        if (!status && root >= 0) {
            g.nodes = p.nodes;
            int at = emit(&g, O_SAVE);
            generate(&g, root);
            at = emit(&g, O_SAVE);
            g.code[at].arg = 1;
            emit(&g, O_MATCH);
            status = g.error;
        }
    }
    if (!status) {
        size_t code_bytes = (size_t)g.count * sizeof(struct inst), set_bytes = (size_t)p.set_count * 32;
        size_t bytes = sizeof(struct program) + code_bytes + set_bytes;
        struct program *program = buffer_alloc(bytes);
        if (!program) {
            status = REG_ESPACE;
        } else {
            program->bytes = bytes;
            program->count = g.count;
            program->nsub = p.groups;
            program->nregs = 2 * (p.groups + 1) + g.loops;
            program->flags = flags;
            program->backrefs = p.backrefs;
            program->code = (struct inst *)(program + 1);
            program->sets = (unsigned char (*)[32])((unsigned char *)program->code + code_bytes);
            memcpy(program->code, g.code, code_bytes);
            if (set_bytes) { memcpy(program->sets, p.sets, set_bytes); }
            program->anchored = g.count > 1 && g.code[1].op == O_BOL && !(flags & REG_NEWLINE);
            regex->re_nsub = (size_t)p.groups;
            regex->program = program;
        }
    }
    buffer_free(p.nodes, MAX_NODES * sizeof(*p.nodes));
    buffer_free(p.sets, MAX_SETS * sizeof(*p.sets));
    buffer_free(g.code, MAX_CODE * sizeof(*g.code));
    return status;
}

/* Matching ------------------------------------------------------------- */

struct frame {
    int pc, reg;
    long value; /* the position of a thread, or the saved register value */
};
struct machine {
    const struct program *p;
    const unsigned char *text;
    long length;
    int eflags;
    long *regs, *best, best_end;
    unsigned char *visited;
    size_t visited_bytes;
    struct frame *stack;
    size_t top, capacity;
    uint64_t steps;
    int error;
};

static bool push(struct machine *m, int pc, int reg, long value)
{
    if (m->top == m->capacity) {
        size_t capacity = m->capacity ? 2 * m->capacity : 256;
        struct frame *grown =
            capacity * sizeof(*grown) <= MAX_STACK_BYTES ? buffer_alloc(capacity * sizeof(*grown)) : NULL;
        if (!grown) {
            m->error = REG_ESPACE;
            return false;
        }
        if (m->top) { memcpy(grown, m->stack, m->top * sizeof(*grown)); }
        buffer_free(m->stack, m->capacity * sizeof(*grown));
        m->stack = grown;
        m->capacity = capacity;
    }
    m->stack[m->top++] = (struct frame){pc, reg, value};
    return true;
}

static bool set_register(struct machine *m, int reg, long value)
{
    if (!push(m, 0, reg, m->regs[reg])) { return false; }
    m->regs[reg] = value;
    return true;
}

static bool is_bol(const struct machine *m, long pos)
{
    if (!pos) { return !(m->eflags & REG_NOTBOL); }
    return (m->p->flags & REG_NEWLINE) && m->text[pos - 1] == '\n';
}
static bool is_eol(const struct machine *m, long pos)
{
    if (pos == m->length) { return !(m->eflags & REG_NOTEOL); }
    return (m->p->flags & REG_NEWLINE) && m->text[pos] == '\n';
}

/* Runs one start position; records the longest match in best. */
static void run(struct machine *m, long start)
{
    const struct program *p = m->p;
    const struct inst *code = p->code;
    bool icase = (p->flags & REG_ICASE) != 0, lines = (p->flags & REG_NEWLINE) != 0;
    m->top = 0;
    if (!push(m, 0, -1, start)) { return; }
    while (m->top && !m->error) {
        struct frame f = m->stack[--m->top];
        if (f.reg >= 0) {
            m->regs[f.reg] = f.value;
            continue;
        }
        int pc = f.pc;
        long pos = f.value;
        for (;;) {
            if (m->visited) {
                size_t bit = (size_t)pc * (size_t)(m->length + 1) + (size_t)pos;
                if (m->visited[bit >> 3] >> (bit & 7) & 1) { break; }
                m->visited[bit >> 3] |= (unsigned char)(1u << (bit & 7));
            } else if (++m->steps > STEP_BUDGET) {
                m->error = REG_ESPACE;
                return;
            }
            const struct inst *in = &code[pc];
            int ch = pos < m->length ? m->text[pos] : -1;
            bool ok = true;
            switch (in->op) {
                case O_CHAR:
                    ok = ch >= 0 && (icase ? lower(ch) : ch) == in->ch;
                    ++pos;
                    ++pc;
                    break;
                case O_ANY:
                    ok = ch >= 0 && !(lines && ch == '\n');
                    ++pos;
                    ++pc;
                    break;
                case O_SET:
                    ok = ch >= 0 && (p->sets[in->arg][ch >> 3] >> (ch & 7) & 1);
                    ++pos;
                    ++pc;
                    break;
                case O_BOL:
                    ok = is_bol(m, pos);
                    ++pc;
                    break;
                case O_EOL:
                    ok = is_eol(m, pos);
                    ++pc;
                    break;
                case O_JMP: pc = in->x; break;
                case O_SPLIT:
                    ok = push(m, in->y, -1, pos);
                    pc = in->x;
                    break;
                case O_SAVE:
                    ok = set_register(m, in->arg, pos);
                    ++pc;
                    break;
                case O_LOOPSET:
                    ok = set_register(m, 2 * (p->nsub + 1) + in->arg, pos);
                    ++pc;
                    break;
                case O_LOOPCHK:
                    ok = m->regs[2 * (p->nsub + 1) + in->arg] != pos;
                    ++pc;
                    break;
                case O_BREF: {
                    long so = m->regs[2 * in->arg], eo = m->regs[2 * in->arg + 1];
                    ok = so >= 0 && eo >= so && pos + (eo - so) <= m->length;
                    for (long i = 0; ok && i < eo - so; ++i) {
                        int a = m->text[so + i], b = m->text[pos + i];
                        ok = icase ? lower(a) == lower(b) : a == b;
                    }
                    pos += eo - so;
                    ++pc;
                    break;
                }
                case O_MATCH:
                    if (pos > m->best_end) {
                        m->best_end = pos;
                        memcpy(m->best, m->regs, (size_t)(2 * (p->nsub + 1)) * sizeof(long));
                        if (pos == m->length) { m->top = 0; }
                    }
                    ok = false;
                    break;
                default: m->error = REG_BADPAT; return;
            }
            if (!ok) { break; }
        }
    }
}

int regexec(const regex_t *regex, const char *text, size_t count, regmatch_t matches[], int eflags)
{
    if (!regex || !regex->program || !text) { return REG_BADPAT; }
    const struct program *p = regex->program;
    struct machine m = {.p = p, .text = (const unsigned char *)text, .eflags = eflags};
    while (m.text[m.length]) { ++m.length; }
    m.regs = malloc((size_t)p->nregs * sizeof(long));
    m.best = malloc((size_t)(2 * (p->nsub + 1)) * sizeof(long));
    if (!p->backrefs) {
        size_t bits = (size_t)p->count * (size_t)(m.length + 1);
        m.visited_bytes = bits / 8 + 1;
        m.visited = buffer_alloc(m.visited_bytes);
    }
    int status = REG_NOMATCH;
    if (!m.regs || !m.best || (!p->backrefs && !m.visited)) {
        status = REG_ESPACE;
    } else {
        for (long start = 0; start <= m.length; ++start) {
            if (start && p->anchored) { break; }
            for (int i = 0; i < p->nregs; ++i) { m.regs[i] = -1; }
            m.best_end = -1;
            run(&m, start);
            if (m.error) {
                status = m.error;
                break;
            }
            if (m.best_end >= 0) {
                status = 0;
                break;
            }
        }
    }
    if (!status && !(p->flags & REG_NOSUB) && matches) {
        for (size_t i = 0; i < count; ++i) {
            bool set = (long)i <= p->nsub && m.best[2 * i] >= 0 && m.best[2 * i + 1] >= 0;
            matches[i] = set ? (regmatch_t){m.best[2 * i], m.best[2 * i + 1]} : (regmatch_t){-1, -1};
        }
    }
    free(m.regs);
    free(m.best);
    buffer_free(m.visited, m.visited_bytes);
    buffer_free(m.stack, m.capacity * sizeof(*m.stack));
    return status;
}

size_t regerror(int status, const regex_t *regex, char *out, size_t capacity)
{
    (void)regex;
    static const char *const messages[] = {
        "success",
        "no match",
        "invalid regular expression",
        "out of memory or too complex",
        "invalid collating element",
        "invalid character class",
        "trailing backslash",
        "invalid back reference",
        "unmatched [",
        "unmatched ( or \\(",
        "unmatched \\{",
        "invalid repetition count",
        "invalid range end",
        "invalid repetition"};
    const char *msg = status >= 0 && status <= REG_BADRPT ? messages[status] : "unknown error";
    size_t needed = 1;
    while (msg[needed - 1]) { ++needed; }
    if (capacity && out) {
        size_t n = needed < capacity ? needed : capacity;
        memcpy(out, msg, n - 1);
        out[n - 1] = 0;
    }
    return needed;
}

void regfree(regex_t *regex)
{
    if (regex) {
        struct program *program = regex->program;
        if (program) { buffer_free(program, program->bytes); }
        *regex = (regex_t){0};
    }
}
