/* ucdecl engine (task 706); see cdecl.h. Self-contained, with static
 * storage and bounded recursion (the OurOS user stack is 16 KiB). */
#include "cdecl.h"

enum { DECLS = 128, DERIVS = 256, DEPTH = 24, REGION = 1024, BASE = 96, STARS = 16 };
enum { Q_CONST = 1, Q_VOLATILE = 2, Q_RESTRICT = 4 };
enum token {
    T_END,
    T_WORD,
    T_NUMBER,
    T_LPAREN,
    T_RPAREN,
    T_LBRACKET,
    T_RBRACKET,
    T_STAR,
    T_COMMA,
    T_SEMI,
    T_ELLIPSIS,
    T_BAD
};

/* Derivations run from the name outward: '*' pointer, '[' array, '('
 * function, linked by next. */
struct derivation {
    char kind;
    unsigned char qualifiers;
    bool listed, variadic;
    const char *size;
    unsigned size_bytes;
    int first_param, next;
};

struct declaration {
    const char *name, *storage;
    unsigned name_bytes, base_bytes;
    unsigned char qualifiers;
    int first, next_param;
    char base[BASE];
};

struct parser {
    const char *text;
    size_t bytes, at;
    enum token type;
    const char *word;
    size_t word_bytes;
    const char *error;
    unsigned depth, decls, derivs;
    struct declaration decl[DECLS];
    struct derivation deriv[DERIVS];
};

static struct parser parser;

static bool fail(struct parser *p, const char *message)
{
    if (!p->error) { p->error = message; }
    return false;
}

static bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static bool digit(char c) { return c >= '0' && c <= '9'; }

static void advance(struct parser *p)
{
    while (p->at < p->bytes &&
           (p->text[p->at] == ' ' || p->text[p->at] == '\t' || p->text[p->at] == '\r' || p->text[p->at] == '\n')) {
        ++p->at;
    }
    p->word = p->text + p->at;
    p->word_bytes = 1;
    if (p->at >= p->bytes) {
        p->type = T_END;
        p->word_bytes = 0;
        return;
    }
    char c = p->text[p->at];
    if (letter(c) || digit(c)) {
        size_t start = p->at;
        while (p->at < p->bytes && (letter(p->text[p->at]) || digit(p->text[p->at]))) { ++p->at; }
        p->type = letter(c) ? T_WORD : T_NUMBER;
        p->word_bytes = p->at - start;
        return;
    }
    if (c == '.' && p->at + 2 < p->bytes && p->text[p->at + 1] == '.' && p->text[p->at + 2] == '.') {
        p->at += 3;
        p->type = T_ELLIPSIS;
        p->word_bytes = 3;
        return;
    }
    static const char singles[] = "()[]*,;";
    static const enum token types[] = {T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET, T_STAR, T_COMMA, T_SEMI};
    p->type = T_BAD;
    for (unsigned i = 0; singles[i]; ++i) {
        if (c == singles[i]) { p->type = types[i]; }
    }
    ++p->at;
}

/* The token after the current one, without moving. */
static enum token peek(struct parser *p, const char **word, size_t *bytes)
{
    size_t at = p->at, saved_bytes = p->word_bytes;
    enum token saved_type = p->type;
    const char *saved_word = p->word;
    advance(p);
    enum token type = p->type;
    *word = p->word;
    *bytes = p->word_bytes;
    p->at = at;
    p->type = saved_type;
    p->word = saved_word;
    p->word_bytes = saved_bytes;
    return type;
}

static bool same(const char *text, size_t bytes, const char *word)
{
    size_t i = 0;
    for (; i < bytes; ++i) {
        if (text[i] != word[i]) { return false; }
    }
    return !word[i];
}

static bool is(const struct parser *p, const char *word)
{ return p->type == T_WORD && same(p->word, p->word_bytes, word); }

static int find(const char *text, size_t bytes, const char *const *words, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        if (same(text, bytes, words[i])) { return (int)i; }
    }
    return -1;
}

static const char *const storage_words[] = {"static", "extern", "register", "auto", "typedef"};
static const char *const qualifier_words[] = {"const", "volatile", "restrict"};
static const char *const type_words[] = {"void",   "char",   "short",    "int",   "long", "float",
                                         "double", "signed", "unsigned", "_Bool", "bool", "_Complex"};
static const char *const tag_words[] = {"struct", "union", "enum"};
static const char *const english_words[] = {"declare", "as", "pointer", "to", "array", "of", "function", "returning"};

static const char *storage(const char *text, size_t bytes)
{
    int i = find(text, bytes, storage_words, 5);
    return i < 0 ? 0 : storage_words[i];
}
static unsigned qualifier(const char *text, size_t bytes)
{
    int i = find(text, bytes, qualifier_words, 3);
    return i < 0 ? 0 : 1u << i;
}
static bool type_word(const char *text, size_t bytes) { return find(text, bytes, type_words, 12) >= 0; }
static bool tag_word(const char *text, size_t bytes) { return find(text, bytes, tag_words, 3) >= 0; }
/* Words that cannot be names: C keywords here and cdecl's English. */
static bool reserved(const char *text, size_t bytes)
{
    return storage(text, bytes) || qualifier(text, bytes) || type_word(text, bytes) || tag_word(text, bytes) ||
        find(text, bytes, english_words, 8) >= 0;
}

static int new_derivation(struct parser *p, char kind)
{
    if (p->derivs == DERIVS) { return fail(p, "declaration too long"), -1; }
    struct derivation *d = &p->deriv[p->derivs];
    *d = (struct derivation){.kind = kind, .first_param = -1, .next = -1};
    return (int)p->derivs++;
}

static int new_declaration(struct parser *p)
{
    if (p->decls == DECLS) { return fail(p, "declaration too long"), -1; }
    struct declaration *d = &p->decl[p->decls];
    *d = (struct declaration){.first = -1, .next_param = -1};
    return (int)p->decls++;
}

static void link(struct parser *p, int *head, int *tail, int i)
{
    if (*tail < 0) {
        *head = i;
    } else {
        p->deriv[*tail].next = i;
    }
    *tail = i;
}

static bool append_base(struct parser *p, struct declaration *d, const char *word, size_t bytes)
{
    if (d->base_bytes + 1 + bytes >= BASE) { return fail(p, "type name too long"); }
    if (d->base_bytes) { d->base[d->base_bytes++] = ' '; }
    for (size_t i = 0; i < bytes; ++i) { d->base[d->base_bytes++] = word[i]; }
    return true;
}

static bool enter(struct parser *p) { return ++p->depth <= DEPTH || fail(p, "declaration nested too deeply"); }

/* The base type: qualifiers, then type keywords, a tagged type or one
 * typedef name. In English it ends at the first other word. */
static bool base_type(struct parser *p, struct declaration *d, bool english)
{
    bool typedef_name = false;
    while (p->type == T_WORD) {
        const char *w = p->word;
        size_t n = p->word_bytes;
        unsigned q = qualifier(w, n);
        const char *s = english ? 0 : storage(w, n);
        if (s) {
            if (d->storage) { return fail(p, "two storage classes"); }
            d->storage = s;
        } else if (q) {
            d->qualifiers |= (unsigned char)q;
        } else if (type_word(w, n)) {
            if (typedef_name) { return fail(p, "a typedef name mixed with type keywords"); }
            if (!append_base(p, d, w, n)) { return false; }
        } else if (tag_word(w, n)) {
            if (d->base_bytes) { return fail(p, "a tagged type mixed with others"); }
            if (!append_base(p, d, w, n)) { return false; }
            advance(p);
            if (p->type != T_WORD || reserved(p->word, p->word_bytes)) { return fail(p, "tag name expected"); }
            if (!append_base(p, d, p->word, p->word_bytes)) { return false; }
            typedef_name = true;
        } else if (!d->base_bytes && !reserved(w, n)) {
            if (!append_base(p, d, w, n)) { return false; }
            typedef_name = true;
        } else {
            break;
        }
        advance(p);
    }
    return d->base_bytes || fail(p, "type expected");
}

static int c_declaration(struct parser *p);

/* A parameter list after '('; consumes the ')'. */
static bool c_parameters(struct parser *p, int at)
{
    if (p->type == T_RPAREN) {
        advance(p);
        return true;
    }
    p->deriv[at].listed = true;
    int last = -1;
    for (;;) {
        if (p->type == T_ELLIPSIS) {
            if (last < 0) { return fail(p, "'...' needs a parameter before it"); }
            p->deriv[at].variadic = true;
            advance(p);
            if (p->type != T_RPAREN) { return fail(p, "')' expected after '...'"); }
            break;
        }
        int k = c_declaration(p);
        if (k < 0) { return false; }
        if (last < 0) {
            p->deriv[at].first_param = k;
        } else {
            p->decl[last].next_param = k;
        }
        last = k;
        if (p->type == T_COMMA) {
            advance(p);
            continue;
        }
        if (p->type != T_RPAREN) { return fail(p, "',' or ')' expected"); }
        break;
    }
    advance(p);
    return true;
}

/* '(' starts a nested declarator unless parameters follow it. */
static bool grouping(struct parser *p)
{
    const char *word;
    size_t bytes;
    enum token next = peek(p, &word, &bytes);
    return next == T_STAR || next == T_LPAREN || next == T_LBRACKET || (next == T_WORD && !reserved(word, bytes));
}

static bool c_declarator(struct parser *p, struct declaration *d, int *head, int *tail)
{
    if (!enter(p)) { return false; }
    unsigned char stars[STARS];
    unsigned n = 0;
    while (p->type == T_STAR) {
        advance(p);
        unsigned char q = 0;
        for (unsigned b; p->type == T_WORD && (b = qualifier(p->word, p->word_bytes)); advance(p)) {
            q |= (unsigned char)b;
        }
        if (n == STARS) { return fail(p, "too many pointers"); }
        stars[n++] = q;
    }
    if (p->type == T_LPAREN && grouping(p)) {
        advance(p);
        if (!c_declarator(p, d, head, tail)) { return false; }
        if (p->type != T_RPAREN) { return fail(p, "')' expected"); }
        advance(p);
    } else if (p->type == T_WORD && !reserved(p->word, p->word_bytes) && !d->name) {
        d->name = p->word;
        d->name_bytes = (unsigned)p->word_bytes;
        advance(p);
    }
    for (;;) {
        int i;
        if (p->type == T_LBRACKET) {
            if ((i = new_derivation(p, '[')) < 0) { return false; }
            advance(p);
            if (p->type == T_NUMBER || (p->type == T_WORD && !reserved(p->word, p->word_bytes))) {
                p->deriv[i].size = p->word;
                p->deriv[i].size_bytes = (unsigned)p->word_bytes;
                advance(p);
            }
            if (p->type != T_RBRACKET) { return fail(p, "']' expected"); }
            advance(p);
        } else if (p->type == T_LPAREN) {
            if ((i = new_derivation(p, '(')) < 0) { return false; }
            advance(p);
            if (!c_parameters(p, i)) { return false; }
        } else {
            break;
        }
        link(p, head, tail, i);
    }
    while (n) {
        int i = new_derivation(p, '*');
        if (i < 0) { return false; }
        p->deriv[i].qualifiers = stars[--n];
        link(p, head, tail, i);
    }
    --p->depth;
    return true;
}

static int c_declaration(struct parser *p)
{
    if (!enter(p)) { return -1; }
    int k = new_declaration(p), tail = -1;
    if (k < 0 || !base_type(p, &p->decl[k], false) || !c_declarator(p, &p->decl[k], &p->decl[k].first, &tail)) {
        return -1;
    }
    --p->depth;
    return k;
}

static int e_declaration(struct parser *p, bool top);

static bool e_parameters(struct parser *p, int at)
{
    if (p->type == T_RPAREN) {
        advance(p);
        return true;
    }
    p->deriv[at].listed = true;
    int last = -1;
    for (;;) {
        if (p->type == T_ELLIPSIS) {
            if (last < 0) { return fail(p, "'...' needs a parameter before it"); }
            p->deriv[at].variadic = true;
            advance(p);
            if (p->type != T_RPAREN) { return fail(p, "')' expected after '...'"); }
            break;
        }
        int k = e_declaration(p, false);
        if (k < 0) { return false; }
        if (last < 0) {
            p->deriv[at].first_param = k;
        } else {
            p->decl[last].next_param = k;
        }
        last = k;
        if (p->type == T_COMMA) {
            advance(p);
            continue;
        }
        if (p->type != T_RPAREN) { return fail(p, "',' or ')' expected"); }
        break;
    }
    advance(p);
    return true;
}

static bool expect_word(struct parser *p, const char *word, const char *message)
{
    if (!is(p, word)) { return fail(p, message); }
    advance(p);
    return true;
}

static int e_declaration(struct parser *p, bool top)
{
    if (!enter(p)) { return -1; }
    int k = new_declaration(p), tail = -1;
    if (k < 0) { return -1; }
    struct declaration *d = &p->decl[k];
    const char *word;
    size_t bytes;
    if (top && is(p, "declare")) {
        advance(p);
        if (p->type != T_WORD || reserved(p->word, p->word_bytes)) { return fail(p, "name expected"), -1; }
        d->name = p->word;
        d->name_bytes = (unsigned)p->word_bytes;
        advance(p);
        if (!expect_word(p, "as", "'as' expected")) { return -1; }
    } else if (!top && p->type == T_WORD && !reserved(p->word, p->word_bytes) && peek(p, &word, &bytes) == T_WORD &&
               same(word, bytes, "as")) {
        d->name = p->word;
        d->name_bytes = (unsigned)p->word_bytes;
        advance(p);
        advance(p);
    }
    if (p->type == T_WORD && (d->storage = storage(p->word, p->word_bytes))) { advance(p); }
    for (;;) {
        unsigned char q = 0;
        for (unsigned b; p->type == T_WORD && (b = qualifier(p->word, p->word_bytes)); advance(p)) {
            q |= (unsigned char)b;
        }
        int i;
        if (is(p, "pointer")) {
            advance(p);
            if (!expect_word(p, "to", "'to' expected after 'pointer'") || (i = new_derivation(p, '*')) < 0) {
                return -1;
            }
            p->deriv[i].qualifiers = q;
        } else if (q) {
            d->qualifiers = q;
            if (!base_type(p, d, true)) { return -1; }
            break;
        } else if (is(p, "array")) {
            advance(p);
            if ((i = new_derivation(p, '[')) < 0) { return -1; }
            if (!is(p, "of")) {
                if (p->type != T_NUMBER && (p->type != T_WORD || reserved(p->word, p->word_bytes))) {
                    return fail(p, "array size or 'of' expected"), -1;
                }
                p->deriv[i].size = p->word;
                p->deriv[i].size_bytes = (unsigned)p->word_bytes;
                advance(p);
            }
            if (!expect_word(p, "of", "'of' expected after 'array'")) { return -1; }
        } else if (is(p, "function")) {
            advance(p);
            if ((i = new_derivation(p, '(')) < 0) { return -1; }
            if (p->type == T_LPAREN) {
                advance(p);
                if (!e_parameters(p, i)) { return -1; }
            }
            if (!expect_word(p, "returning", "'returning' expected after 'function'")) { return -1; }
        } else {
            if (!base_type(p, d, true)) { return -1; }
            break;
        }
        link(p, &d->first, &tail, i);
    }
    --p->depth;
    return k;
}

static bool is_void(const struct declaration *d) { return same(d->base, d->base_bytes, "void") && d->first < 0; }

/* cdecl's rules, for the declaration and its parameters. */
static bool validate(struct parser *p, int k)
{
    const struct declaration *d = &p->decl[k];
    for (int i = d->first; i >= 0; i = p->deriv[i].next) {
        const struct derivation *v = &p->deriv[i];
        char next = v->next >= 0 ? p->deriv[v->next].kind : 0;
        if (v->kind == '(' && next == '[') { return fail(p, "function returning array is not allowed"); }
        if (v->kind == '(' && next == '(') { return fail(p, "function returning function is not allowed"); }
        if (v->kind == '[' && next == '(') { return fail(p, "array of functions is not allowed"); }
        if (v->kind == '[' && !next && same(d->base, d->base_bytes, "void")) {
            return fail(p, "array of void is not allowed");
        }
        if (v->kind != '(') { continue; }
        for (int q = v->first_param; q >= 0; q = p->decl[q].next_param) {
            const struct declaration *param = &p->decl[q];
            if (is_void(param) &&
                (param->name || param->qualifiers || param->storage || q != v->first_param || param->next_param >= 0 ||
                 v->variadic)) {
                return fail(p, "void must be the only parameter");
            }
            if (!validate(p, q)) { return false; }
        }
    }
    return true;
}

struct out {
    cd_write write;
    void *context;
    bool failed;
};

static void put(struct out *o, const char *data, size_t bytes)
{
    if (!o->failed && bytes && !o->write(o->context, data, bytes)) { o->failed = true; }
}
static void puts_(struct out *o, const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    put(o, s, n);
}
static void put_qualifiers(struct out *o, unsigned q)
{
    for (unsigned i = 0; i < 3; ++i) {
        if (q & 1u << i) {
            puts_(o, qualifier_words[i]);
            puts_(o, " ");
        }
    }
}

static void english(struct out *o, const struct parser *p, int k, bool top)
{
    const struct declaration *d = &p->decl[k];
    if (top && d->name) {
        puts_(o, "declare ");
        put(o, d->name, d->name_bytes);
        puts_(o, " as ");
    }
    if (d->storage) {
        puts_(o, d->storage);
        puts_(o, " ");
    }
    for (int i = d->first; i >= 0; i = p->deriv[i].next) {
        const struct derivation *v = &p->deriv[i];
        if (v->kind == '*') {
            put_qualifiers(o, v->qualifiers);
            puts_(o, "pointer to ");
        } else if (v->kind == '[') {
            puts_(o, "array ");
            if (v->size) {
                put(o, v->size, v->size_bytes);
                puts_(o, " ");
            }
            puts_(o, "of ");
        } else {
            puts_(o, "function ");
            if (v->listed) {
                puts_(o, "(");
                for (int q = v->first_param; q >= 0; q = p->decl[q].next_param) {
                    if (p->decl[q].name) {
                        put(o, p->decl[q].name, p->decl[q].name_bytes);
                        puts_(o, " as ");
                    }
                    english(o, p, q, false);
                    if (p->decl[q].next_param >= 0 || v->variadic) { puts_(o, ", "); }
                }
                if (v->variadic) { puts_(o, "..."); }
                puts_(o, ") ");
            }
            puts_(o, "returning ");
        }
    }
    put_qualifiers(o, d->qualifiers);
    put(o, d->base, d->base_bytes);
}

/* Text built from the middle of a region outward. */
struct region {
    char *data;
    unsigned lo, hi;
    bool full;
};
static char regions[DEPTH + 2][REGION];

static void prepend(struct region *r, const char *s, size_t n)
{
    if (r->full || n > r->lo) {
        r->full = true;
        return;
    }
    r->lo -= (unsigned)n;
    for (size_t i = 0; i < n; ++i) { r->data[r->lo + i] = s[i]; }
}
static void append(struct region *r, const char *s, size_t n)
{
    if (r->full || n > REGION - r->hi) {
        r->full = true;
        return;
    }
    for (size_t i = 0; i < n; ++i) { r->data[r->hi + i] = s[i]; }
    r->hi += (unsigned)n;
}
static void prepend_text(struct region *r, const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    prepend(r, s, n);
}
static void append_text(struct region *r, const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    append(r, s, n);
}

/* The C declaration k into region number level. */
static bool c_text(const struct parser *p, int k, unsigned level, struct region *r)
{
    const struct declaration *d = &p->decl[k];
    *r = (struct region){.data = regions[level], .lo = REGION / 2, .hi = REGION / 2};
    if (d->name) { append(r, d->name, d->name_bytes); }
    char previous = 0;
    for (int i = d->first; i >= 0; i = p->deriv[i].next) {
        const struct derivation *v = &p->deriv[i];
        if (v->kind == '*') {
            if (v->qualifiers) {
                if (r->hi > r->lo) { prepend_text(r, " "); }
                bool first = true;
                for (unsigned b = 3; b-- > 0;) {
                    if (!(v->qualifiers & 1u << b)) { continue; }
                    if (!first) { prepend_text(r, " "); }
                    prepend_text(r, qualifier_words[b]);
                    first = false;
                }
            }
            prepend_text(r, "*");
        } else {
            if (previous == '*') {
                prepend_text(r, "(");
                append_text(r, ")");
            }
            if (v->kind == '[') {
                append_text(r, "[");
                if (v->size) { append(r, v->size, v->size_bytes); }
                append_text(r, "]");
            } else {
                append_text(r, "(");
                if (level + 1 >= DEPTH + 2) { return false; }
                for (int q = v->first_param; q >= 0; q = p->decl[q].next_param) {
                    struct region child;
                    if (!c_text(p, q, level + 1, &child)) { return false; }
                    append(r, child.data + child.lo, child.hi - child.lo);
                    if (p->decl[q].next_param >= 0 || v->variadic) { append_text(r, ", "); }
                }
                if (v->variadic) { append_text(r, "..."); }
                append_text(r, ")");
            }
        }
        previous = v->kind;
    }
    if (r->hi > r->lo) { prepend_text(r, " "); }
    prepend(r, d->base, d->base_bytes);
    for (unsigned b = 3; b-- > 0;) {
        if (d->qualifiers & 1u << b) {
            prepend_text(r, " ");
            prepend_text(r, qualifier_words[b]);
        }
    }
    if (d->storage) {
        prepend_text(r, " ");
        prepend_text(r, d->storage);
    }
    return !r->full;
}

static struct parser *begin(const char *text, size_t bytes)
{
    struct parser *p = &parser;
    p->text = text;
    p->bytes = bytes;
    p->at = 0;
    p->error = 0;
    p->depth = p->decls = p->derivs = 0;
    advance(p);
    return p;
}

static bool finish(struct parser *p, int k, bool to_english, cd_write write, void *context, const char **error)
{
    if (k >= 0 && p->type != T_END) { (void)fail(p, p->type == T_BAD ? "unexpected character" : "unexpected text"); }
    if (k < 0 || p->error || !validate(p, k)) {
        *error = p->error ? p->error : "syntax error";
        return false;
    }
    struct out o = {write, context, false};
    if (to_english) {
        english(&o, p, k, true);
    } else {
        struct region r;
        if (!c_text(p, k, 0, &r)) {
            *error = "declaration too long";
            return false;
        }
        put(&o, r.data + r.lo, r.hi - r.lo);
    }
    if (o.failed) { *error = "output failed"; }
    return !o.failed;
}

bool cd_explain(const char *c, size_t bytes, cd_write write, void *context, const char **error)
{
    struct parser *p = begin(c, bytes);
    int k = c_declaration(p);
    if (k >= 0 && p->type == T_SEMI) { advance(p); }
    return finish(p, k, true, write, context, error);
}

bool cd_declare(const char *english_text, size_t bytes, cd_write write, void *context, const char **error)
{
    struct parser *p = begin(english_text, bytes);
    return finish(p, e_declaration(p, true), false, write, context, error);
}

bool cd_command(const char *line, size_t bytes, cd_write write, void *context, const char **error)
{
    size_t at = 0;
    while (at < bytes && (line[at] == ' ' || line[at] == '\t')) { ++at; }
    while (bytes > at && (line[bytes - 1] == ' ' || line[bytes - 1] == '\t' || line[bytes - 1] == '\r')) { --bytes; }
    const char *rest = line + at;
    size_t n = bytes - at;
    bool ok;
    if (n > 8 && same(rest, 8, "explain ")) {
        ok = cd_explain(rest + 8, n - 8, write, context, error);
    } else if (n > 8 && same(rest, 8, "declare ")) {
        ok = cd_declare(rest, n, write, context, error);
    } else {
        *error = "commands are 'explain C' and 'declare NAME as ...'";
        return false;
    }
    if (ok && !write(context, "\n", 1)) {
        *error = "output failed";
        return false;
    }
    return ok;
}
